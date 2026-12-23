//===- Bind.cpp -----------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Who provides each name. A symbol's class says it for most: a definition is
// here, and an import is in the cell its DLL's writer fills. The rest are the
// names whose needs part ways, each of which states what a site with each
// need names in its place. The names are settled from what the inputs state
// of each and from the images loaded with this one, and once it is known
// what is live, so is what the image shows those images.
//
//===----------------------------------------------------------------------===//

#include "Binding.h"
#include "COFFLinkerContext.h"
#include "InputFiles.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "Target.h"
#include "lld/Common/CommonLinkerContext.h"
#include "lld/Common/Memory.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/Object/Archive.h"
#include "llvm/Support/CRC.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/SHA256.h"
#include "llvm/Support/xxhash.h"
#include <map>

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

Facet lld::coff::bind(const SymbolTable &symtab, Symbol *sym, Need need) {
  Facet f;
  for (;;) {
    // The link's own pointer to a definition stands for the definition, but
    // where it is a cell of its own; an import's stub, and an entity that the
    // automatic import made an import of, for the import's entry.
    if (auto *li = dyn_cast<DefinedLocalImport>(sym); li && !li->split)
      sym = li->getChunk()->getTarget();
    if (auto *thunk = dyn_cast<DefinedImportThunk>(sym))
      sym = thunk->wrappedSym;
    if (auto *imp = dyn_cast<DefinedImportData>(sym))
      sym = imp->file->impSym;
    if (!sym->split)
      break;
    // A name whose needs part ways states what stands for it to each need,
    // and what provides its address serves a need that it states nothing
    // for. A body that Windows selects is reached by branches that it
    // rewrites.
    const SymbolAux &s = symtab.getAux(sym);
    Symbol *own = need == Need::Address ? nullptr : s.to[size_t(need)];
    Symbol *to = own ? own : s.to[0];
    f.gated |= s.gated && !own;
    if (need == Need::Body && s.selected)
      f.writer = WordWriter::Kernel;
    // The link's own pointer in a name's place is a cell that the image's
    // fill writes, which a transfer that cannot read it reaches through the
    // stub of what provides the address, or the name itself.
    if (isa<DefinedLocalImport>(to)) {
      auto *from = dyn_cast<DefinedImportData>(s.to[0]);
      f.cell = to;
      f.stub = !own                           ? nullptr
               : from && from->file->thunkSym ? from->file->thunkSym
                                              : sym;
      f.writer = WordWriter::Fill;
      return f;
    }
    if (to == sym)
      break;
    sym = to;
  }
  // What another image provides is in its import's entry, and a call or jump
  // reaches it through the import's stub. A site that takes the address or
  // reads the entry waits for the DLL whose own address it is.
  if (auto *imp = dyn_cast<DefinedImportData>(sym)) {
    f.cell = imp;
    f.stub = imp->file->thunkSym;
    f.writer = imp->file->getWriter();
    f.gated = imp->file->ownAddress && need != Need::Body;
  } else if (auto *d = dyn_cast<Defined>(sym)) {
    f.here = d;
  } else if (auto *u = dyn_cast<Undefined>(sym)) {
    f.here = u->getDefinedWeakAlias();
  }
  return f;
}

void lld::coff::split(SymbolTable &symtab, Symbol *sym, Symbol *address,
                      Symbol *body, Symbol *value) {
  sym->split = true;
  SymbolAux &aux = symtab.symAux[sym];
  aux.to[size_t(Need::Address)] = address;
  aux.to[size_t(Need::Body)] = body;
  aux.to[size_t(Need::Value)] = value;
  // A reference to where the name lies, by its section's symbol or a label,
  // is one to the name. Bitcode's names have no section of their own yet.
  auto *reg = dyn_cast<DefinedRegular>(sym);
  if (!reg || address == sym || !isa<ObjFile>(reg->getFile()))
    return;
  SmallVector<Defined *, 0> &apart = reg->getChunk()->allocateAux().apart;
  if (!llvm::is_contained(apart, reg))
    apart.push_back(reg);
}

const SymbolAux &SymbolTable::getAux(Symbol *sym) const {
  static const SymbolAux none;
  auto it = sym ? symAux.find(sym) : symAux.end();
  return it == symAux.end() ? none : it->second;
}

bool lld::coff::isPointer(const SymbolTable &symtab, Symbol *sym) {
  // An entity that the automatic import made an import of is the entity, and
  // no pointer to it.
  auto *imp = dyn_cast<DefinedImportData>(sym);
  return isa<DefinedLocalImport>(sym) ||
         (sym->split && symtab.getAux(sym).pointerCell) ||
         (imp && imp->file->impSym == imp);
}

uint64_t lld::coff::getConstant(const COFFLinkerContext &ctx,
                                const Symbol *sym) {
  if (auto *abs = dyn_cast_or_null<DefinedAbsolute>(sym))
    return abs->getVA();
  auto *reg = dyn_cast_or_null<DefinedRegular>(sym);
  const SectionAux *at = reg ? reg->getChunk()->getAux() : nullptr;
  return at && at->tlsOffset ? *at->tlsOffset + reg->getValue() : 0;
}

std::optional<uint64_t>
lld::coff::getLoaderTlsStart(const COFFLinkerContext &ctx, uint64_t rva) {
  Chunk *first = ctx.tlsLoader[0];
  uint64_t bound = ctx.tlsEnd ? cast<Defined>(ctx.tlsEnd)->getRVA()
                   : first    ? ctx.tlsLoader[1]->getRVA()
                              : 0;
  if (!first || rva < first->getRVA() || rva >= bound)
    return std::nullopt;
  return first->getRVA();
}

Scope lld::coff::getScope(SymbolTable &symtab, Symbol *sym) {
  // A function that the program may replace is bound as the program's
  // replacements say.
  const SymbolAux &e = symtab.getAux(sym);
  if (!(e.init >= 0 || e.function || e.descriptor || e.variable) ||
      e.slot >= 0 || e.replacement)
    return Scope::None;
  // A thread-local's record is as visible as its variable.
  COFFLinkerContext &ctx = symtab.ctx;
  Symbol *var = e.variable ? e.variable : sym;
  uint16_t bits = var->visibility << 8;
  InputFile *file = var->getFile();
  if (getSymbolVisibility(bits) == SymbolVisibilityHidden ||
      ctx.driver.versionOf(var->getName()) == ELF::VER_NDX_LOCAL ||
      (file && ctx.config.excludedLibs.contains(file->parentName)))
    return Scope::Local;
  // A vague entity is weak, so the kinds of -Bsymbolic that bind what is not
  // weak bind none, and a unique one stays one in the program under each.
  BsymbolicKind kind = ctx.config.bsymbolic;
  return getSymbolVisibility(bits) == SymbolVisibilityDefault &&
                 ((bits & SymbolUnique) || !ctx.config.dll ||
                  !isBoundBySymbolic(kind, kind == BsymbolicKind::All,
                                     e.function, /*isWeak=*/true) ||
                  ctx.driver.isListed(var->getName()))
             ? Scope::Preemptible
             : Scope::Bound;
}

// The checksum of a constant's bytes, which the image that compares it
// computes alike, whatever its object states.
static uint32_t getCheckSum(const SectionChunk *c) {
  JamCRC crc(/*Init=*/0);
  crc.update(c->getContents());
  return crc.getCRC();
}

// What the image states of the vague entity sym, which it defines at d, to
// the images loaded with it: its visibility, how it is initialized, whether
// an object states that or the link derived it, whether it is a function,
// and the size and alignment that two copies of one definition share; of a
// constant, the checksum of its bytes, which a copy read in place of
// another image's instance must have; and whether a DLL reaches it so that
// another image's instance can stand for its own. Of a type_info object
// whose name word says that other images may hold the type's, the size is
// the length of the blob that the word names, the type's name, a NUL and
// what states the type's layout, and that layout is its shape. Nothing of a
// name that lies in another's section, nor of a type_info object that says
// no other image holds its type's.
static std::optional<COFFLinkImage::Entity>
describe(SymbolTable &symtab, Symbol *sym, DefinedRegular *d,
         const SymbolAux &fact, Scope scope) {
  SectionChunk *c = d->getChunk();
  auto *obj = dyn_cast<ObjFile>(d->getFile());
  // A function's entry may be an alias of the name that its group has.
  if (!obj || (c->sym && c->sym != d &&
               !(fact.function && c->sym->getValue() == d->getValue())))
    return std::nullopt;
  Symbol *var = fact.variable ? fact.variable : sym;
  COFFLinkImage::Entity e;
  e.Name = sym->getName();
  e.Flags = scope == Scope::Local
                ? uint16_t(LinkImageHidden)
                : getLinkImageVisibility(var->visibility << 8);
  // A thread-local is reached through its record, which no cell stands for.
  if (symtab.ctx.config.dll && !fact.variable && scope == Scope::Preemptible)
    e.Flags |= LinkImageEntityPreemptible;
  if (fact.descriptor) {
    StringRef type = e.Name.drop_front(strlen("_ZTI"));
    auto *name =
        dyn_cast_or_null<DefinedRegular>(symtab.find(("_ZTS" + type).str()));
    ArrayRef<uint8_t> ti = c->getContents().drop_front(d->getValue());
    if (!name || ti.size() < 16 || !(ti[15] & 0x80))
      return std::nullopt;
    // The length is in bits 48 to 62 of the name word, or where it does not
    // fit them in the word before the name.
    ArrayRef<uint8_t> blob = name->getChunk()->getContents();
    uint64_t at = name->getValue(), size = read16le(ti.data() + 14) & 0x7fff;
    if (size == 0x7fff && at >= 8 && at <= blob.size())
      size = read64le(blob.data() + at - 8);
    if (at > blob.size() || blob.size() - at < size)
      return std::nullopt;
    StringRef shape = toStringRef(blob.slice(at, size));
    if (!shape.consume_front(type) || !shape.consume_front(StringRef("", 1)))
      return std::nullopt;
    e.Flags |= LinkImageEntityDescriptor;
    e.Size = size;
    e.Shape = shape;
    return e;
  }
  bool function = c->getOutputCharacteristics() & IMAGE_SCN_CNT_CODE;
  e.Flags |= (fact.init < 0 ? 0 : fact.init << LinkImageEntityInitShift) |
             (obj->typed ? 0 : LinkImageEntityForeign) |
             (function ? LinkImageEntityFunction : 0);
  // A typed object states by its COMDAT's selection that every copy of a
  // variable has one size. Of one that states no such thing, a weak
  // definition that another may differ from, no size is compared, here as
  // among the objects of one link.
  if (function || (obj->typed && c->selection != IMAGE_COMDAT_SELECT_SAME_SIZE))
    return e;
  // Another assembler may pad a section, so the size is then the one its
  // symbol states.
  const coff_aux_section_definition *def =
      obj->typed ? nullptr
                 : findSectionDef(obj->getCOFFObj(), c->getSectionNumber());
  e.Size = def ? uint32_t(def->Length) : c->getSize();
  e.Log2Align = Log2_32(c->getAlignment());
  if (fact.init == LinkFactConstantImmutable) {
    e.Flags |= LinkImageEntityCheckSum;
    e.CheckSum = getCheckSum(c);
  }
  return e;
}

// Whether x, the copy of the entity name that from holds, and y, the one of
// by, whose copy stands for both, are one definition: they have one shape,
// and where another producer made one of them, the bytes that both state.
// Reports the two where they are not.
static bool isOneDefinition(COFFLinkerContext &ctx, StringRef name,
                            const COFFLinkImage::Entity &x, const Twine &from,
                            const COFFLinkImage::Entity &y, const Twine &by) {
  if (x.sameShape(y) && !((x.Flags | y.Flags) & LinkImageEntityForeign &&
                          x.Flags & y.Flags & LinkImageEntityCheckSum &&
                          x.CheckSum != y.CheckSum))
    return true;
  std::string is[2];
  for (size_t i = 0; i != 2; ++i) {
    const COFFLinkImage::Entity &e = i ? y : x;
    if (e.Flags & LinkImageEntityFunction)
      is[i] = "a function";
    else if (e.Flags & LinkImageEntityDescriptor)
      is[i] =
          "a type whose layout hashes to " + utohexstr(xxh3_64bits(e.Shape));
    else
      is[i] =
          (Twine(e.Size) + " bytes aligned to " + Twine(1 << e.Log2Align) +
           (e.Flags >> LinkImageEntityInitShift & 2 ? " under a guard" : ""))
              .str();
  }
  Err(ctx) << maybeDemangleSymbol(ctx, name) << " is " << is[0] << " in "
           << from << " and " << is[1] << " in " << by
           << ", whose copy the program shares, or has other bytes; the two "
              "are not one definition";
  return false;
}

void LoadedImage::index() {
  kept.clear();
  for (const COFFLinkImage::Entity &e : stated.Kept)
    if (e.getVisibility() != LinkImageHidden)
      kept[e.Name] = &e;
}

namespace {
// Who keeps a vague entity among the images that a process loads with the
// link's.
struct Keepers {
  // Their copies, in the order in which the process reaches the images.
  SmallVector<Copy, 4> copies;
  // The copy whose instance the program shares, where one is: that of an
  // image which keeps its own whatever else is loaded, an executable's, as a
  // copy relocation makes an ELF executable own it, or a protected copy; and
  // else the first of an image that loads with the link's and that
  // -ignore-offers does not name.
  Copy owner;
  // Two copies that each keep an instance of their own, which splits the
  // entity: two such copies, or one in an image that loads only at a first
  // call beside a copy that is bound before then.
  Copy split[2];
};
} // namespace

// Looks name up as ELF's scope does: in each image that the process loads,
// in the order in which it reaches them.
static Keepers findKeepers(const COFFLinkerContext &ctx, StringRef name) {
  Keepers k;
  Copy shared;
  for (LoadedImage *image : ctx.loaded) {
    const COFFLinkImage::Entity *e = image->kept.lookup(name);
    if (!e || (e->Flags & LinkImageEntityOverride))
      continue;
    Copy copy = {image, e};
    k.copies.push_back(copy);
    bool late = image->order >= ctx.lateImages;
    if (e->getVisibility() != LinkImageProtected && !image->stated.Executable) {
      if (!shared.image && !late && !image->ignored)
        shared = copy;
    } else if (!k.owner.image) {
      k.owner = copy;
      if (late && k.copies[0].image->order < ctx.lateImages) {
        k.split[0] = k.copies[0];
        k.split[1] = copy;
      }
    } else if (!k.split[0].image) {
      k.split[0] = k.owner;
      k.split[1] = copy;
    }
  }
  if (!k.owner.image)
    k.owner = shared;
  return k;
}

// Settles which images a process loads with the one the link makes, and the
// order in which it reaches them, as ELF's scope has it: breadth first over
// what each imports as it loads, and then those that only a load at a first
// call reaches. The link's image imports from the DLLs of its imports, taken
// by name, so that the order of the inputs changes nothing: with live from
// those that something still refers to, and before that is known from all of
// them and from every DLL whose own library is an input, as an ELF link
// needs each shared object it is given. Returns the link's image.
static LoadedImage &orderImages(COFFLinkerContext &ctx, bool live) {
  LoadedImage &self = ctx.getImage(ctx.driver.getImportName(false));
  self.stated.Executable = !ctx.config.dll;
  std::map<StringRef, LoadedImage *> dlls;
  for (LoadedImage &image : ctx.images) {
    image.order = LoadedImage::NotLoaded;
    if (!live && image.by == LoadedImage::Own && &image != &self)
      dlls[image.key] = &image;
  }
  for (const ImportFile *file : ctx.importFileInstances)
    if (file->image && (file->referenced || !live))
      dlls[file->image->key] = file->image;
  self.imports.clear();
  for (auto &[key, image] : dlls)
    self.imports.push_back({image, image->delayed});
  self.order = 0;
  ctx.loaded.assign(1, &self);
  // What loads with the image, breadth first; once that is all, the walk
  // begins again for what a first call loads, and whatever those import.
  ctx.lateImages = 0;
  for (size_t i = 0; i != ctx.loaded.size() || !ctx.lateImages; ++i) {
    if (i == ctx.loaded.size()) {
      ctx.lateImages = i;
      i = 0;
    }
    for (auto import : ctx.loaded[i]->imports) {
      LoadedImage *image = import.getPointer();
      if ((import.getInt() && !ctx.lateImages) ||
          image->order != LoadedImage::NotLoaded)
        continue;
      image->order = ctx.loaded.size();
      ctx.loaded.push_back(image);
    }
  }
  return self;
}

void lld::coff::bindNames(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  const Configuration &config = ctx.config;
  bool hybrid = ctx.hybridSymtab || symtab.isEC();
  bool again = std::exchange(ctx.namesBound, true);
  orderImages(ctx, /*live=*/false);
  // Where the names were bound before, how the needs of each part is decided
  // afresh, since LTO's objects define what bitcode did, but where the link
  // made something for the name.
  if (again)
    ctx.forEachSymtab([](SymbolTable &table) {
      for (auto &[sym, aux] : table.symAux)
        sym->split = aux.kept;
    });

  // An executable is first in the scope of the images loaded with it, so its
  // definition of a function that one of them keeps, which no fact of its
  // own states, replaces that one by name.
  for (const LoadedImage *image :
       ArrayRef(ctx.loaded).drop_front(config.dll ? ctx.loaded.size() : 1))
    for (const COFFLinkImage::Entity &e : image->stated.Kept) {
      if (!(e.Flags & LinkImageEntityFunction) ||
          (e.Flags & LinkImageEntityOverride) ||
          e.getVisibility() == LinkImageHidden)
        continue;
      Symbol *sym = symtab.find(e.Name);
      if (!isa_and_nonnull<DefinedRegular>(sym) ||
          getScope(symtab, sym) != Scope::None ||
          symtab.getAux(sym).replacement)
        continue;
      SymbolAux &fact = symtab.symAux[sym];
      fact.function = fact.byName = symtab.byName = true;
    }

  // A definition that replaces an overridable default in a DLL is an offer,
  // and the DLL's own sites reach what the program chose, through its import
  // of the default, unless the definition is hidden or protected and so the
  // image's alone. An executable's replacement of a default that an input
  // states stays in the image, and LTO keeps it, as ELF keeps a definition of
  // a name that a shared object it links defines.
  for (Symbol *sym : symtab.replacements) {
    if (!ctx.typedImage || hybrid || !isa<DefinedRegular>(sym) ||
        getSymbolVisibility(sym->visibility << 8) != SymbolVisibilityDefault)
      continue;
    if (!config.dll) {
      if (symtab.findOverrideSlot(sym->getName()) >= 0)
        symtab.addGCRoot(sym->getName());
      continue;
    }
    auto *imp =
        dyn_cast_or_null<DefinedImportData>(symtab.impSymbol(sym->getName()));
    // The definition may have taken the place of the import's stub, which
    // then takes no name.
    if (imp && imp->file->thunkSym == sym)
      imp->file->thunkSym = make<DefinedImportThunk>(
          ctx, sym->getName(), imp, imp->file->makeImportThunk());
    if (imp && imp->file->getWriter() == WordWriter::Loader)
      split(symtab, sym, imp, imp);
  }

  // Each vague entity that the image defines is looked up among the images
  // loaded with it, and is provided by the one that owns it: an image that
  // the link's imports from as it loads, whose instance the loader then
  // binds. A default replaced by name keeps its own definition, as ELF's
  // scope reaches an importer before what it imports; and a DLL binds its
  // host's instance as it starts, by name. With no owner an executable's
  // instance is its own, and a DLL's is found only as it starts.
  //
  // What provides the address need not provide the rest. A function's copies
  // are one definition, so its calls stay with the image's own; a constant's
  // bytes are the image's own where they are proved the owner's; and a
  // variable leaves the image with the section that defines it and those
  // that go with that, each listed with the import that provides what its
  // group defines, as are the objects that hold them. A variable that is not
  // its group's leader leaves only with the group.
  DenseMap<const SectionChunk *, DefinedImportData *> moving;
  SmallSetVector<ObjFile *, 4> left;
  SmallVector<std::pair<DefinedRegular *, DefinedImportData *>, 0> members;
  for (size_t i = 0; i != symtab.symAux.size(); ++i) {
    auto &[sym, fact] = *(symtab.symAux.begin() + i);
    Scope scope = fact.scope = getScope(symtab, sym);
    if (scope == Scope::None)
      continue;
    StringRef name = sym->getName();
    // An importer calls the function that initializes a DLL's thread-local
    // in a thread, so LTO keeps it.
    Symbol *init =
        config.dll && scope != Scope::Local && fact.init == LinkFactTLSDynamic
            ? symtab.find(getSpecialName(
                  "_ZTH", (fact.variable ? fact.variable : sym)->getName()))
            : nullptr;
    if (init)
      init->isUsedInRegularObj = true;
    auto *d = dyn_cast_or_null<DefinedRegular>(
        (fact.variable ? fact.variable : sym)->getDefined());
    auto *obj = d ? dyn_cast<ObjFile>(d->getFile()) : nullptr;

    Copy owner;
    if (scope == Scope::Preemptible && !fact.byName)
      owner = findKeepers(ctx, name).owner;
    bool owned = owner.image && !owner.image->stated.Executable &&
                 owner.image->order < ctx.lateImages && !owner.image->delayed &&
                 !owner.image->ignored;
    // An image of two machines' code binds through thunks and a second
    // import address table, which no sharing accounts for: neither taking
    // another image's instance nor a DLL showing its own.
    if (hybrid && (owned || (d && config.dll && scope != Scope::Local))) {
      Err(ctx) << sym->getFile() << ": " << toString(ctx, *sym)
               << " is a vague entity, which an ARM64EC or ARM64X image "
                  "cannot share with another; give it hidden visibility";
      continue;
    }
    if (!owned) {
      if (!d)
        continue;
      // A default replaced by name runs its body past its check where
      // nothing can replace it for the image: in an executable, which is
      // first in the scope, and where the image does not share it; and else
      // its own entry, past whose check its calls reach the program's
      // choice.
      bool found = scope == Scope::Preemptible && config.dll;
      Symbol *runs = d;
      if (fact.byName)
        runs = dyn_cast_or_null<Defined>(symtab.find(
            ((found ? LinkOverrideOwnPrefix : LinkOverrideBodyPrefix) + name)
                .str()));
      if (fact.byName && !found && runs && !hybrid)
        split(symtab, d, d, runs);
      // A DLL's pointer to the entity is one of its own, which a check
      // already reads, and which holds its instance until its fill finds the
      // one that the program shares. A type_info object and a thread-local
      // are reached through no such pointer. A function whose resolver
      // chooses its body keeps its calls on the resolver's cell, __imp_X, so
      // its address takes a cell of another name.
      const SymbolAux &own = symtab.getAux(d);
      bool chosen =
          own.resolver.first && !isa_and_nonnull<DefinedLocalImport>(own.to[0]);
      if (!found || fact.descriptor || fact.variable || (d->split && !chosen))
        continue;
      split(symtab, d,
            symtab.addLocalImport("__imp_" + name + (chosen ? "$address" : ""),
                                  d, FillWord::VagueCell),
            chosen ? own.to[size_t(Need::Body)]
            : runs ? runs
                   : d,
            fact.function || fact.init == LinkFactConstantImmutable ? d
                                                                    : nullptr);
      symtab.symAux[d].kept = true;
      continue;
    }

    // The copy and the instance that stands for it are one definition.
    std::optional<COFFLinkImage::Entity> ours;
    if (obj && !fact.function)
      ours = describe(symtab, sym, d, fact, scope);
    if (ours && !isOneDefinition(ctx, name, *ours, toString(obj), *owner.entity,
                                 owner.image->stated.Name))
      continue;
    DefinedImportData *imp = symtab.findImport(
        "__imp_" + name, "its owner's instance", owner.image->stated.Name,
        owner.entity->Flags & LinkImageEntityFunction);
    if (!imp)
      continue;
    // A DLL passes on the instance that it takes: it exports the name, and
    // the export forwards to the DLL that keeps the instance.
    if (config.dll && !sym->isExported)
      ctx.driver.addExport(symtab, name, sym);
    // The definition may have taken the place of the import's stub.
    if (d && imp->file->thunkSym == d)
      imp->file->thunkSym = nullptr;

    // The import's own symbol stands for a name that nothing defines any
    // longer, or only a weak reference's default does; and for a variable
    // of bitcode that is initialized as the image starts, which then is not
    // compiled, nor is what its COMDAT holds with it. A variable with a
    // constant for its initializer is compiled, since only an object states
    // which reads are of a value alone.
    bool variable = !fact.function && !fact.variable;
    if (isa<Undefined>(sym) || (d && !obj && variable &&
                                fact.init > int8_t(LinkFactConstantMutable))) {
      symtab.handleMinGWAutomaticImport(sym, name);
    } else if (d && obj && variable && d->getChunk()->isCOMDAT() &&
               d->getChunk()->sym != d) {
      members.push_back({d, imp});
    } else if (d && obj && variable) {
      left.insert(obj);
      moving[d->getChunk()] = imp;
      for (SectionChunk &child : d->getChunk()->children())
        moving[&child] = imp;
    } else if (d) {
      // Of a thread-local the record is what the DLL provides, and the
      // variable leaves: the code that initializes it in each thread reaches
      // it through the record and stays. Bitcode's constant is compiled, and
      // its sites are bound as an object's.
      // A function's calls stay on its own body, or on its resolver's cell
      // where one chooses it.
      split(symtab, sym, imp,
            !fact.function        ? nullptr
            : fact.resolver.first ? fact.to[size_t(Need::Body)]
                                  : d);
      if (obj && fact.variable)
        moving[d->getChunk()] = nullptr;
    }
  }

  for (auto [d, imp] : members)
    if (!moving.lookup(d->getChunk()))
      Err(ctx) << d->getFile() << ": " << toString(ctx, *d)
               << " is provided by " << imp->getDLLName()
               << ", which does not provide the vague entity whose COMDAT "
                  "group defines it; give both the visibility they have in "
                  "that DLL";

  // Every name that a section which leaves defines becomes the DLL's
  // import, as a name that nothing defines does: a group moves whole or not
  // at all. The link makes the import where the DLL's library states that
  // the DLL keeps the name and another DLL's stands in its place.
  uint16_t addr64 = getTarget(symtab.machine).symbolicRel;
  for (ObjFile *file : left)
    for (Symbol *s : file->getSymbols()) {
      auto *d = dyn_cast_or_null<DefinedRegular>(s);
      DefinedImportData *group =
          d && d->getFile() == file && d->getCOFFSymbol().isExternal()
              ? moving.lookup(d->getChunk())
              : nullptr;
      if (!group)
        continue;
      StringRef dll = group->getDLLName();
      const COFFLinkImage::Entity *theirs = group->file->getKept(d->getName());
      DefinedImportData *imp = symtab.findImport(
          "__imp_" + d->getName(), "the instance that " + dll + " keeps",
          theirs ? dll : StringRef());
      if (!imp || !imp->getDLLName().equals_insensitive(dll)) {
        Err(ctx) << file << ": " << group->getName().substr(strlen("__imp_"))
                 << " is provided by " << dll << ", but " << toString(ctx, *d)
                 << ", which its COMDAT group also defines, is "
                 << (imp ? "provided by " + imp->getDLLName().str() : "not")
                 << "; give both the visibility they have in " << dll;
        continue;
      }
      // A section of constants with the checksum that the DLL states of its
      // own serves the sites that only read the value where each of its
      // words holds what the DLL's does: the address of what the loader
      // binds as the image loads, with nothing added, or a value that is no
      // address. It stays under a name of its own, without what goes with
      // it, where such a site keeps it.
      SectionChunk *c = d->getChunk();
      bool serves = c->sym == d && theirs &&
                    symtab.getAux(d).init == LinkFactConstantImmutable &&
                    (theirs->Flags & LinkImageEntityCheckSum) &&
                    !(c->header->Characteristics & IMAGE_SCN_MEM_WRITE) &&
                    theirs->CheckSum == getCheckSum(c);
      for (size_t k = 0; serves && k != c->getRelocs().size(); ++k) {
        const coff_relocation &r = c->getRelocs()[k];
        Symbol *to = c->getRelocTarget(r);
        serves = r.Type == addr64 && to &&
                 uint64_t(r.VirtualAddress) + 8 <= c->getSize() &&
                 !read64le(c->getContents().data() + r.VirtualAddress);
        Facet f = serves ? bind(symtab, to, Need::Address) : Facet();
        serves = serves && (isa<DefinedAbsolute>(to) ||
                            (isa_and_nonnull<DefinedImportData>(f.cell) &&
                             f.writer == WordWriter::Loader));
      }
      auto *copy = serves ? make<DefinedRegular>(*d) : nullptr;
      if (copy)
        c->sym = copy;
      symtab.handleMinGWAutomaticImport(s, s->getName());
      if (copy) {
        split(symtab, imp, imp, nullptr, copy);
        symtab.symAux[imp].kept = true;
      }
    }
  // Such a section is no part of the image, whatever refers to it, but for
  // one whose copy serves the sites that read the value.
  for (auto &[c, imp] : moving) {
    if (c->sym && imp && symtab.getAux(imp).to[size_t(Need::Value)] == c->sym)
      continue;
    const_cast<SectionChunk *>(c)->allocateAux().preempted = true;
    const_cast<SectionChunk *>(c)->live = false;
  }
}

namespace {
// What stands for an overridable default in a table of definitions by slot.
struct Stand {
  // The slot whose definition the default reaches: its own, or the nearest
  // of those it forwards to that has one; none where none has.
  int slot = -1;
  // What the table names for the default: that definition, or a thunk to it.
  Defined *entry = nullptr;
  // What a call of the default reaches. A call checks no type, so that is
  // the definition unless the thunk moves an argument.
  Defined *callee = nullptr;
  bool moves = false;
};
} // namespace

// What stands for the default of slot where the definitions in by replace
// defaults. The definition stands for it where no argument is dropped on the
// way to it, or only the last and the two have one type; else the thunk to
// it with the default's type prefix does. key is the executable's type prefix
// key, where it states one.
static Stand getStand(SymbolTable &symtab, ArrayRef<Defined *> by, int slot,
                      StringRef key) {
  COFFLinkerContext &ctx = symtab.ctx;
  ArrayRef<COFFLinkOverrides::Default> defaults = symtab.overrides.Slots;
  const COFFLinkOverrides::Default &d = defaults[slot];
  Stand stand;
  uint8_t drops = 0;
  for (stand.slot = slot; stand.slot >= 0 && !by[stand.slot];
       stand.slot = defaults[stand.slot].Forward)
    drops = std::max(drops, defaults[stand.slot].Drops);
  if (stand.slot < 0)
    return stand;
  stand.entry = stand.callee = by[stand.slot];
  if (!drops || (drops == 1 && !d.TypeId))
    return stand;

  if (d.TypeId && !key.empty() && key != symtab.overrides.PrefixKey)
    Err(ctx) << "the type prefix of overridable default " << d.Name
             << " is of the variant " << symtab.overrides.PrefixKey
             << ", and the executable's of " << key;
  stand.entry = getTarget(ctx.config.machine)
                    .getStandThunk(ctx, d.TypeId, drops, stand.entry);
  stand.moves = drops == 2;
  if (stand.moves)
    stand.callee = stand.entry;
  return stand;
}

void lld::coff::bindDefaults(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  const Configuration &config = ctx.config;
  bool hybrid = ctx.hybridSymtab || symtab.isEC();
  // The image's type prefix key: the prefixes' marker in hexadecimal and the
  // number of patchable units that follow every type ID.
  auto stated = config.mustMatch.find("_WIN_ITANIUM_KCFI_PREFIX");
  StringRef key =
      stated == config.mustMatch.end() ? StringRef() : stated->second.first;
  auto [marker, units] = key.split('.');
  uint32_t m;
  unsigned n;
  if (!marker.getAsInteger(16, m) && !units.getAsInteger(10, n))
    ctx.typePrefix = {m, n};

  // The overridable defaults that have a slot, each of which a program may
  // replace for every image: by an executable's definition, or by the offer
  // of the first DLL that loads with it and has one, which the executable
  // takes through an import. One that is hidden or protected replaces the
  // default for its image alone.
  // An image of two machines' code has none, and its first definition that
  // is a default or replaces one is told.
  bool overrides = ctx.typedImage && !hybrid;
  if (ctx.typedImage && hybrid)
    for (auto &[sym, fact] : symtab.symAux)
      if (isa<Defined>(sym) &&
          (fact.slot >= 0 || fact.replacement || fact.byName)) {
        Err(ctx) << sym->getFile() << ": " << toString(ctx, *sym)
                 << " is an overridable default or replaces one, which an "
                    "ARM64EC or ARM64X image has no slot for";
        break;
      }
  ArrayRef<COFFLinkOverrides::Default> defaults;
  ArrayRef<Symbol *> replacements;
  ArrayRef<LoadedImage *> offering;
  if (overrides) {
    defaults = symtab.overrides.Slots;
    replacements = symtab.replacements;
    if (!config.dll)
      offering = ArrayRef(ctx.loaded).slice(1, ctx.lateImages - 1);
    if (symtab.overrides.PrefixKey.empty())
      symtab.overrides.PrefixKey = key;
  }
  std::array<Defined *, LinkFactMaxOverrideSlot + 1> own = {}, winners = {};
  bool states = llvm::any_of(ctx.images, [](const LoadedImage &image) {
    return image.by != LoadedImage::Unstated;
  });
  for (Symbol *sym : replacements) {
    auto *b = dyn_cast<DefinedRegular>(sym);
    if (!b)
      continue;
    int slot = symtab.findOverrideSlot(b->getName());
    bool alone =
        getSymbolVisibility(b->visibility << 8) != SymbolVisibilityDefault;
    if (slot >= 0 && alone)
      own[slot] = b;
    else if (slot >= 0 && !config.dll)
      winners[slot] = b;
    if (slot >= 0 || alone || config.dll)
      continue;
    // A replacement whose default no input states would leave the images
    // that share a runtime with the default, unless it is another name of
    // one that has a slot.
    bool named = false;
    for (const COFFLinkOverrides::Default &d : defaults) {
      Symbol *s = d.Name.empty() ? nullptr : symtab.find(d.Name);
      auto *other =
          dyn_cast_or_null<DefinedRegular>(s ? s->getDefined() : nullptr);
      named |= other && other->getChunk() == b->getChunk() &&
               other->getValue() == b->getValue();
    }
    if (states && !named)
      Err(ctx) << b->getFile() << ": " << toString(ctx, *b)
               << " replaces an overridable default whose slot no input "
                  "states; link the import library of the DLL that defines "
                  "the default";
  }
  for (size_t slot = 0; slot != defaults.size(); ++slot)
    for (const LoadedImage *image : offering) {
      const COFFLinkImage::Entity *e = image->kept.lookup(defaults[slot].Name);
      if (winners[slot] || !e || !(e->Flags & LinkImageEntityOverride) ||
          image->ignored)
        continue;
      winners[slot] =
          symtab.findImport("__imp_" + Twine(LinkOverrideOfferPrefix) + e->Name,
                            "the replacement it offers", image->stated.Name);
      symtab.symAux[winners[slot]].demand |= Demand::Cell;
    }

  // The executable states what stands for each default in its anchor, from
  // which the writer writes its table, and its own sites of a default reach
  // that. A DLL that defines a default reaches it through its check word
  // and its address word, which its fill writes from that table: a site that
  // takes the address reads the address word, and a call runs the default's
  // own entry. A DLL that imports a default calls one that forwards through
  // a second import of it.
  uint16_t addr64 = getTarget(config.machine).symbolicRel;
  SmallVector<Fixup, 8> entries;
  uint8_t calls[LinkFactMaxOverrideSlot + 1] = {};
  uint32_t replaced = 0, taken = 0, count = 0;
  for (size_t k = 0; k != defaults.size(); ++k) {
    const COFFLinkOverrides::Default &d = defaults[k];
    if (d.Name.empty())
      continue;
    // A default forwards to one that has a slot, and to itself by no path.
    int to = d.Forward;
    for (size_t steps = 0;
         to >= 0 && !defaults[to].Name.empty() && steps != defaults.size();
         ++steps)
      to = defaults[to].Forward;
    if (to >= 0) {
      Err(ctx) << "overridable default " << d.Name << " forwards to "
               << (defaults[to].Name.empty()
                       ? ("slot " + Twine(to) + ", which no default has").str()
                       : "itself");
      continue;
    }
    // The anchor's entry of the default is what stands for it in the
    // program, and the slot whose target a call of it reaches is that
    // definition's own, unless a thunk moves an argument.
    Stand program = getStand(symtab, winners, k, key);
    bool replacedHere = program.slot == int(k);
    bool fills =
        config.dll || isa_and_nonnull<DefinedImportData>(program.entry);
    if (program.entry) {
      replaced |= uint32_t(replacedHere) << k;
      taken |= uint32_t(isa<DefinedImportData>(program.entry)) << k;
      calls[k] = program.moves ? k : program.slot;
      count = k + 1;
      entries.push_back(
          {uint32_t(OverrideAnchorHeaderSize + 8 * k), addr64, program.entry});
    }
    // The executable's import of the default takes the address that its
    // table gives the default and calls what a call of it reaches. A DLL's
    // calls of one that forwards read a second import of it.
    Symbol *word = symtab.impSymbol(d.Name);
    auto *imp = dyn_cast_or_null<DefinedImportData>(word);
    if (imp && program.entry)
      split(symtab, imp, replacedHere ? program.entry : imp, program.callee);
    else if (imp && config.dll &&
             imp->file->getWriter() == WordWriter::Loader && d.Forward >= 0)
      split(symtab, imp, imp,
            symtab.findImport("__imp_" + Twine(LinkOverrideCallPrefix) + d.Name,
                              "what its calls reach", imp->file->dllName,
                              /*code=*/true, d.Name));

    // The image's own default, which a weak external's default may define.
    // Its check word holds from the start what replaces it for the image
    // alone, and in an executable, which has no cells, what its table names.
    Symbol *named = symtab.find(d.Name);
    auto *x =
        dyn_cast_or_null<DefinedRegular>(named ? named->getDefined() : nullptr);
    if (!x || symtab.getAux(named).slot != int(k) ||
        symtab.getAux(named).replacement)
      continue;
    symtab.symAux[x].slot = k;
    auto *check = dyn_cast_or_null<DefinedLocalImport>(word);
    Stand alone = getStand(symtab, own, k, key);
    Defined *holds = alone.entry ? alone.entry
                     : fills     ? nullptr
                                 : program.entry;
    if (check && holds)
      check->getChunk()->setTarget(holds);
    if (!fills) {
      // An executable's own calls of its default reach what replaces it,
      // and with nothing there its body past the check.
      Symbol *runs = holds ? holds : program.callee;
      if (!runs)
        runs = symtab.find((LinkOverrideBodyPrefix + d.Name).str());
      if (isa_and_nonnull<Defined>(runs))
        split(symtab, x, x, runs);
      continue;
    }
    // Else its fill writes the check word and the address word from the
    // executable's table, and its calls run its own entry.
    if (check && !holds)
      symtab.symAux[check].words.push_back(
          {check->getChunk(), 0, check, 0, FillWord::CheckCell});
    Symbol *entry = symtab.find((LinkOverrideOwnPrefix + d.Name).str());
    split(symtab, x,
          symtab.addLocalImport("__imp_" + d.Name + "$address", x,
                                FillWord::AddressCell),
          isa_and_nonnull<Defined>(entry) ? entry : x, x);
  }
  // An executable that replaces a default, by slot or by name, has an
  // anchor: magic, format and count, the slots that a definition replaces,
  // the offer table and its count of entries replaced by name, which the
  // writer fills in, the slots that an offer fills, the entries, and the
  // call slots.
  if (overrides && (count || (!config.dll && symtab.byName))) {
    if (config.dosStub)
      Err(ctx) << "/stub: the executable replaces an overridable default, and "
                  "its override table takes the place of the DOS stub";
    SmallVector<uint8_t, 0> anchor(
        alignTo(OverrideAnchorHeaderSize + 9 * count, 8));
    write32le(anchor.data(), OverrideTableMagic);
    write16le(anchor.data() + 4, OverrideTableFormat);
    write16le(anchor.data() + 6, count);
    write32le(anchor.data() + 8, replaced);
    write32le(anchor.data() + 20, taken);
    memcpy(anchor.data() + OverrideAnchorHeaderSize + 8 * count, calls, count);
    ctx.overrideAnchor =
        getBlob(ctx, OverrideAnchorSection,
                IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, anchor,
                entries, 8);
  }
}

void lld::coff::bindChosenBodies(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  const Configuration &config = ctx.config;
  // The functions whose calls reach a body that is chosen as the image
  // starts. Windows chooses by a function-override record, whose diagram it
  // walks as it maps the image: the record's default body is then what a
  // branch the kernel rewrites holds, and the function's address is a stub
  // that branches there. The compiler's stub states the body and the
  // diagram, whose candidates are in the section that goes with the
  // diagram's. An object of another producer names the function in its
  // records' sections, and the link makes the stub, which the function's
  // name then is; the records of a function the image does not define are
  // another image's.
  struct Record {
    DefinedRegular *x;
    SectionChunk *bdd, *rvas;
    Symbol *stub;
  };
  SmallVector<Record, 0> records;
  for (Symbol *sym : symtab.indirect) {
    const SymbolAux &fact = symtab.getAux(sym);
    auto *x = dyn_cast_or_null<DefinedRegular>(fact.selects.first);
    auto *diagram = dyn_cast_or_null<DefinedRegular>(fact.selects.second);
    if (!x || !diagram || !isa<Defined>(sym) ||
        config.disabledFunctionOverrides.contains(x->getName()))
      continue;
    SectionChunk *rvas = nullptr;
    for (SectionChunk &c : diagram->getChunk()->children())
      rvas = &c;
    records.push_back({x, diagram->getChunk(), rvas, sym});
  }
  for (SectionChunk *bdd : ctx.overrideRecords) {
    StringRef name = bdd->getSectionName();
    if (!name.consume_back("_$fo_bdd$") ||
        config.disabledFunctionOverrides.contains(name))
      continue;
    SectionChunk *rvas = nullptr;
    for (SectionChunk *c : ctx.overrideRecords) {
      StringRef of = c->getSectionName();
      if (c->file == bdd->file && of.consume_back("_$fo_rvas$") && of == name)
        rvas = c;
    }
    Symbol *sym = symtab.find(name);
    if (auto *x = dyn_cast_or_null<DefinedRegular>(sym))
      records.push_back({x, bdd, rvas, nullptr});
    else if (isa_and_nonnull<Defined>(sym))
      Warn(ctx) << bdd->file << ": function override " << name << ": " << name
                << " is "
                << (isa<DefinedImportThunk>(sym) ? "an import"
                    : isa<DefinedAbsolute>(sym)  ? "absolute"
                    : isa<DefinedCommon>(sym)    ? "a common symbol"
                                                 : "linker-defined")
                << "; ignoring the record";
  }
  MachineTypes machine = config.machine;
  for (const Record &record : records) {
    // The link's stub takes the function's name, and the body one of its
    // own.
    DefinedRegular *body =
        record.stub ? record.x : make<DefinedRegular>(*record.x);
    if (!symtab.getAux(body).selected) {
      // Windows refuses every record of an image whose diagram does not
      // walk its candidates.
      Selection sel = {body, record.bdd->getContents()};
      if (record.rvas)
        llvm::append_range(sel.candidates, record.rvas->symbols());
      Expected<ArrayRef<coff_bdd_dynamic_relocation>> nodes =
          getBDDNodes(sel.diagram, sel.candidates.size());
      std::string fault = nodes ? "" : toString(nodes.takeError());
      if (machine != AMD64 && machine != ARM64)
        fault = "not supported on this machine";
      else if (!record.rvas)
        fault = ("needs " + record.x->getName() + "_$fo_rvas$").str();
      else if (sel.candidates.empty())
        fault = "no candidate";
      else if (!llvm::all_of(sel.candidates, IsaAndPresentPred<Defined>))
        fault = "undefined candidate";
      if (!fault.empty()) {
        Err(ctx) << record.bdd->file << ": function override "
                 << record.x->getName() << ": " << fault;
        continue;
      }
      sel.diagram = sel.diagram.take_front(sizeof(coff_bdd_info) +
                                           sizeof(coff_bdd_dynamic_relocation) *
                                               nodes->size());
      // The body never folds, so that no branch is two records' site; and a
      // branch to it is a field that the kernel rewrites.
      body->getChunk()->keepDistinct = true;
      split(symtab, body, body, body, body);
      symtab.symAux[body].selected = true;
      ctx.selections.push_back(std::move(sel));
    }
    if (record.stub) {
      split(symtab, record.stub, record.stub, body);
      continue;
    }
    // Of another producer's function the link makes the stub.
    Symbol *function = record.x;
    getTarget(machine).makeChosenStub(ctx, record.x, record.bdd->file, body);
    ctx.selections.back().stub = cast<Defined>(function);
    split(symtab, function, function, body, body);
    symtab.symAux[function].names.push_back(body);
  }
  // A live default body keeps the bodies its candidates bind to, a candidate
  // that is itself selected its default body.
  for (Selection &sel : ctx.selections)
    for (Symbol *candidate : sel.candidates)
      symtab.symAux[sel.body].names.push_back(
          sel.bodies.emplace_back(bind(symtab, candidate, Need::Body).here));
}

void lld::coff::bindCellCopies(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  MachineTypes machine = ctx.config.machine;
  // A function of a DLL that the loader binds as the image loads, which the
  // DLL exports with its cell, is called through a copy of the cell: a word
  // of the image's own, which the import's calls and its stub read, that its
  // fill writes with what the cell holds once the DLL's initialization, which
  // its fill begins, has begun. Until then, and where the DLL as loaded has
  // no such cell, which the fill looks for by name, the copy holds a stub of
  // its own through the import's entry, which reaches the DLL's. An import
  // that the link makes here is not looked at.
  size_t numImports = ctx.hybridSymtab ? 0 : ctx.importFileInstances.size();
  for (size_t i = 0; i != numImports; ++i) {
    ImportFile *file = ctx.importFileInstances[i];
    auto *imp = dyn_cast_or_null<DefinedImportData>(file->impSym);
    if (!imp || !file->thunkSym || imp->split ||
        file->getWriter() != WordWriter::Loader)
      continue;
    DefinedImportData *cell = symtab.findImport(
        imp->getName() + "$cell", "the cell of " + file->externalName);
    if (!cell || !cell->getDLLName().equals_insensitive(file->dllName))
      continue;
    cell->file->weak = true;
    // The stub is in the image only where something names the copy.
    Blob *start =
        getTarget(machine).makeOverrideThunk(ctx, {}, FormClass::None, imp);
    DefinedLocalImport *copy =
        symtab.addLocalImport(imp->getName() + "$cell$val",
                              cast<Defined>(start->sym), FillWord::Copy, cell);
    SymbolAux &made = symtab.symAux[copy];
    made.blob = start;
    made.names = {cell, imp};
    made.rank = 2;
    split(symtab, imp, imp, copy);
    symtab.symAux[file->thunkSym].names.push_back(copy);
    cast<ImportThunkChunk>(cast<DefinedImportThunk>(file->thunkSym)->getChunk())
        ->setPointer(copy);
  }
}

void lld::coff::placeThreadLocals(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  const Configuration &config = ctx.config;
  // What /export:X,THREAD_DATA exports is the offset of a thread-local.
  for (Symbol *x : symtab.threadData)
    if (auto *d = dyn_cast<DefinedRegular>(x); !d || !isTlsChunk(d->getChunk()))
      Err(ctx) << "/export:" << x->getName()
               << ",THREAD_DATA names no thread-local variable";
  // An object of no model whose _tls_used stands in place of the directory
  // of the model leaves the image's fill and the runtime's founding out of
  // its callbacks.
  if (auto *d = dyn_cast_or_null<DefinedRegular>(symtab.find("_tls_used"));
      d && !symtab.tlsDirectory.empty() && !d->getFile()->tlsModel)
    Err(ctx) << d->getFile()
             << ": defines _tls_used, which stands in place of the TLS "
                "directory of the image's thread-local model, in "
             << symtab.tlsDirectory;
  // Each copy of a thread-local lies in its object's template, so copies of
  // two models are an error whichever the link keeps.
  MapVector<DefinedRegular *, SmallVector<InputFile *, 2>> copies;
  for (auto [leader, file] : symtab.tlsCopies) {
    SmallVector<InputFile *, 2> &files = copies[leader];
    if (files.empty())
      files.push_back(leader->getFile());
    files.push_back(file);
  }
  for (auto &[leader, files] : copies) {
    bool models[2] = {};
    for (InputFile *f : files)
      models[f->tlsModel] = true;
    if (!models[0] || !models[1])
      continue;
    COFFSyncStream e = Err(ctx);
    e << "thread-local " << leader << " has copies of two models";
    for (StringRef which : {"image's", "loader's"}) {
      e << "\n>>> in the " << which << " template:";
      for (InputFile *f : files)
        if (f->tlsModel == (which == "image's"))
          e << " " << f;
    }
  }
  // The template is every live section of it of the objects that state the
  // model, in the order of their names, each aligned, at the offset that the
  // sites of its variables then hold. The image has them in that order.
  for (Chunk *c : ctx.driver.getChunks())
    if (auto *sc = dyn_cast<SectionChunk>(c);
        ctx.typedImage && sc && sc->live && sc->file->tlsModel &&
        isTlsChunk(sc))
      ctx.tlsTemplate.push_back(sc);
  llvm::stable_sort(ctx.tlsTemplate,
                    [](const SectionChunk *a, const SectionChunk *b) {
                      return a->getSectionName() < b->getSectionName();
                    });
  for (SectionChunk *sc : ctx.tlsTemplate) {
    ctx.tlsSize = alignTo(ctx.tlsSize, sc->getAlignment());
    sc->allocateAux().tlsOffset = ctx.tlsSize;
    ctx.tlsSize += sc->getSize();
  }
  bool owned = !config.tlsModel.empty(), wide = ctx.tlsSize > TP_BLOCK;
  Symbol *stated = symtab.find(TP::Place);
  if (isa_and_nonnull<Defined>(stated) && !owned)
    Err(ctx) << TP::Place
             << " is defined in an image where no object states the owned "
                "thread-local model, which has no place";
  // The runtime states its own place. An executable's thread-locals of up
  // to a block lie in its block past the wide area where they fit it, and
  // else in its slot of the first plane.
  if (auto *d = dyn_cast_or_null<DefinedAbsolute>(stated)) {
    ctx.tlsPlace = d->getVA();
    if (wide)
      Err(ctx) << TP::Place << ": the runtime's thread-locals exceed "
               << TP_BLOCK << " bytes; it has " << ctx.tlsSize;
  } else if (!config.dll && !ctx.tlsTemplate.empty() && !wide) {
    ctx.tlsPlace =
        ctx.tlsSize <= TP_BLOCK - TP_EXE_PLACE ? TP_EXE_PLACE : TP_PLANE;
  }
  // An image with thread-locals has the word whatever names it: a DLL holds
  // it, since the runtime is told of it, and an executable where its
  // template holds a word that the fill writes (provide).
  Symbol *word = symtab.find(TP::RegisterImport);
  if (!word && owned && ctx.tlsSize)
    word = symtab.addUndefined(TP::RegisterImport);
  if (!owned || symtab.isEC() || !word || isa<Defined>(word))
    return;
  // An instruction adds a place that fits it: 31 bits on x86-64, and on
  // AArch64 12, shifted by 12 or not.
  uint64_t place = ctx.tlsPlace.value_or(0);
  bool fits = config.machine == AMD64
                  ? isUInt<31>(place)
                  : !(place & ~0xfffull) || !(place & ~0xfff000ull);
  if (wide)
    ctx.tlsForm = config.dll ? TlsForm::Wide : TlsForm::ExeWide;
  else
    ctx.tlsForm = ctx.tlsPlace && fits ? TlsForm::Place : TlsForm::Direct;
  bool exe = ctx.tlsForm == TlsForm::ExeWide, asks = !exe && !ctx.tlsPlace;
  // The place word is three: the place, whether the thread-locals are wide,
  // and for wide ones the key their words are decoded with. The image holds
  // it where a site or a record names it, its thread-locals are wide, or it
  // is a DLL with thread-locals, which the runtime is told of. A place the
  // link knows is in it from the start, and any other the fill asks the
  // runtime for, as it asks for a wide DLL's key; a wide executable's place
  // is that of its word in a thread's block, and its key the runtime writes,
  // which finds the word at a fixed place in the section of what an image
  // writes as it starts.
  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  SmallVector<uint8_t, TP_PLACE_WORD_SIZE> bytes(TP_PLACE_WORD_SIZE);
  write64le(bytes.data() + TP_PLACE_AT,
            exe ? TP_H : ctx.tlsPlace.value_or(TP_UNFILLED));
  write64le(bytes.data() + TP_FORM_AT, wide ? TP_FORM_WIDE : TP_FORM_DIRECT);
  write64le(bytes.data() + TP_KEY_AT, wide ? TP_UNFILLED : 0);
  SymbolAux &made = symtab.symAux[word];
  made.blob =
      make<Blob>(ctx, asks || exe ? ".sealed" : ".rdata", rdata, bytes, 8);
  made.rank = 0;
  replaceSymbol<DefinedSynthetic>(word, TP::RegisterImport, made.blob);
  ctx.tlsPlaceWord = word;
  ctx.tlsKeyWord = make<DefinedSynthetic>("__llvm_tls_key_word", made.blob, TP_KEY_AT);
  ctx.tlsPlaceValue = make<DefinedAbsolute>(ctx, "__llvm_tls_place", exe ? TP_H : place);
  ctx.tlsKey = symtab.find(StringRef(TP::KeyImport).drop_back(4));
  // What the fill asks the runtime for: the place, which a function of the
  // runtime answers, through its import or, in an image that holds the
  // runtime, a pointer of the image's own; and a wide DLL's key, which a
  // word of it holds. The same function registers the executable again,
  // which the runtime registered with its template as linked, once the fill
  // has written the template's words, and answers its place.
  bool registers = asks || !config.dll;
  StringRef pointer = StringRef(TP::RegisterImport).drop_back(5);
  Defined *gives =
      registers ? symtab.findImport(pointer, "the image's place") : nullptr;
  if (auto *own = dyn_cast_or_null<Defined>(symtab.find(TP::Register));
      registers && !gives && own)
    gives = symtab.addLocalImport(pointer, own);
  if (gives)
    made.words.push_back({made.blob, TP_PLACE_AT, gives, 0, FillWord::Init});
  else if (registers)
    made.fault = "the image's thread-locals need the thread-local runtime's "
                 "__tp_register, which places and registers them; link the "
                 "runtime's import library";
  if (wide && !exe && isa_and_nonnull<DefinedImportData>(ctx.tlsKey))
    made.words.push_back(
        {made.blob, TP_KEY_AT, ctx.tlsKey, 0, FillWord::Value});
  else if (wide && !exe)
    made.fault =
        "the image's wide thread-locals need its key, which the thread-local "
        "runtime's __tp_key gives; link the runtime's import library";
  for (const Word &w : made.words)
    made.names.push_back(w.target);
  split(symtab, word, word);
  if (wide || (config.dll && ctx.tlsSize))
    made.demand |= Demand::Cell;
}

void lld::coff::makeThreadLocalRecords(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  Symbol *word = ctx.tlsPlaceWord;
  if (!word)
    return;
  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  // A thread-local's record is the address of the image's place word and
  // the places of the variable and of its guard among the image's
  // thread-locals. The image holds it where a site, or a pointer that one
  // reads, still names it, and where the image exports it.
  uint16_t addr64 = getTarget(ctx.config.machine).symbolicRel;
  uint16_t secrel = ctx.config.machine == ARM64 ? IMAGE_REL_ARM64_SECREL
                                                : IMAGE_REL_AMD64_SECREL;
  for (auto [sym, stated] : symtab.tlsRecords) {
    SymbolAux &rec = symtab.symAux[sym];
    auto *record = dyn_cast<DefinedSynthetic>(sym);
    auto *variable = dyn_cast_or_null<DefinedRegular>(
        rec.variable ? rec.variable->getDefined() : nullptr);
    if (!record || !variable || !variable->getChunk()->live)
      continue;
    // Its bytes are fixups that the writer resolves as it resolves any.
    rec.blob = static_cast<Blob *>(record->getChunk());
    rec.blob->data.assign(TP_RECORD_SIZE, 0);
    const std::pair<Symbol *, uint32_t> parts[] = {
        {rec.variable, TP_RECORD_OFFSET_AT}, {rec.guard, TP_RECORD_GUARD_AT}};
    for (auto [part, at] : parts) {
      auto *d =
          dyn_cast_or_null<DefinedRegular>(part ? part->getDefined() : nullptr);
      const SectionAux *lies = d ? d->getChunk()->getAux() : nullptr;
      if (lies && lies->tlsOffset)
        rec.blob->fixups.push_back({at, secrel, d});
      else if (d && !d->getFile()->tlsModel && isTlsChunk(d->getChunk()))
        Err(ctx) << "thread-local model mismatch: " << d
                 << "\n>>> defined in the loader's template by " << d->getFile()
                 << "\n>>> reached through its record " << record << " by "
                 << stated;
      else
        Err(ctx) << "thread-local record " << record << ": "
                 << (part ? toString(ctx, *part)
                          : "the guard of " + toString(ctx, *rec.variable) +
                                ", which no object states,")
                 << " is not in the thread-local data of the image";
    }
    rec.blob->fixups.push_back({TP_RECORD_PLACE_AT, addr64, word});
    rec.names.push_back(word);
    split(symtab, record, record);
    if (sym->isExported)
      rec.demand |= Demand::Cell;
    // A GOTTPOFF reads its thread-local's offset from the thread pointer
    // from a word, where the link does not know it: in a DLL whose
    // thread-locals lie at one place from a thread's pointer, the sum of
    // that place and the variable's place in them, which the image's fill
    // computes through a pointer to the variable's record, which keeps the
    // record.
    if (ctx.tlsForm != TlsForm::Direct)
      continue;
    DefinedLocalImport *pointer =
        symtab.addLocalImport("__imp_" + record->getName(), record);
    Blob *offset =
        make<Blob>(ctx, ".sealed", rdata, SmallVector<uint8_t, 8>(8, 0xf1), 8);
    Symbol *tpoff = make<DefinedSynthetic>(
        saver().save(rec.variable->getName() + "$tpoff"), offset);
    symtab.symAux[rec.variable].tpoff = tpoff;
    SymbolAux &holds = symtab.symAux[tpoff];
    holds.blob = offset;
    holds.words = {
        {offset, 0, pointer, TP_RECORD_OFFSET_AT, FillWord::TlsOffset}};
    holds.names.push_back(pointer);
  }
  // Another image's thread-local is reached through its record, and where
  // that image's library states its thread-locals lie at one place from a
  // thread's pointer, by the sum of that place and the variable's, or the
  // guard's, place in it: two words, the variable's first and on one page,
  // that the image's fill computes through the record. They stand for the
  // variable and the guard to the sites that read the record's pointer, and
  // for the variable to a GOTTPOFF that names it; and the image holds them
  // where one reads them. Of any other image's thread-local no word gives
  // the offset.
  for (ImportFile *file : ctx.importFileInstances) {
    StringRef name = file->impSym ? file->impSym->getName() : "";
    if (!isTlsRecordPointerName(name))
      continue;
    StringRef var = name.drop_front(strlen("__imp_")).drop_back(4);
    auto *x = dyn_cast_or_null<Undefined>(file->symtab.find(var));
    if (!file->image || !file->image->stated.Direct) {
      if (x && x->isUsedInTypedObj)
        Err(ctx) << "GOTTPOFF relocation against " << var
                 << ", a thread-local of " << file->dllName
                 << ", whose thread-locals are at no fixed offset from the "
                    "thread pointer; reach it through its record "
                 << var << "$tls";
      continue;
    }
    Blob *pair = make<Blob>(ctx, ".sealed", rdata,
                            SmallVector<uint8_t, 16>(16, 0xf1), 16);
    SymbolAux &words = file->symtab.symAux[file->impSym];
    words.variable = make<DefinedSynthetic>(
        saver().save(name.drop_back(4) + "$tpoff"), pair);
    words.guard = make<DefinedSynthetic>(
        saver().save(name.drop_back(4) + "$guard$tpoff"), pair, 8);
    SymbolAux &holds = file->symtab.symAux[words.variable];
    holds.blob = pair;
    holds.words = {
        {pair, 0, file->impSym, TP_RECORD_OFFSET_AT, FillWord::TlsOffset},
        {pair, 8, file->impSym, TP_RECORD_GUARD_AT, FillWord::TlsOffset}};
    holds.names.push_back(file->impSym);
    file->symtab.symAux[words.guard].names.push_back(words.variable);
    if (x)
      file->symtab.symAux[x].tpoff = words.variable;
  }
}

void lld::coff::showEntities(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  const Configuration &config = ctx.config;
  if (!ctx.typedImage || ctx.hybridSymtab || symtab.isEC())
    return;
  // What an older release of the DLL exported was there before, whatever
  // the DLL was named: the release whose import library -offers-baseline
  // names, or the one whose library the link is about to replace, which is
  // read into memory so that its file is free.
  std::optional<StringSet<>> baseline;
  LibraryRecords was;
  StringRef named = config.offersBaseline;
  std::string path = named.empty() ? ctx.driver.getImplibPath() : named.str();
  if (config.dll) {
    ErrorOr<std::unique_ptr<MemoryBuffer>> mb =
        MemoryBuffer::getFile(path, /*IsText=*/false,
                              /*RequiresNullTerminator=*/false,
                              /*IsVolatile=*/true);
    Expected<std::unique_ptr<Archive>> lib =
        mb ? Archive::create(ctx.driver.takeBuffer(std::move(*mb)))
           : errorCodeToError(mb.getError());
    if (!lib && !named.empty()) {
      Err(ctx) << "-offers-baseline: " << path << ": " << lib.takeError();
    } else if (!lib) {
      Log(ctx) << "no import library at " << path << " (" << lib.takeError()
               << "), so no vague entity is marked as added since a previous "
                  "release; name the oldest that images may have been linked "
                  "against with -offers-baseline";
    } else {
      baseline.emplace();
      for (const Archive::Symbol &sym : (*lib)->symbols()) {
        StringRef name = sym.getName();
        if (name.consume_front("__imp_"))
          baseline->insert(name);
        if (name != LinkRecordsMemberSymbol)
          continue;
        if (Error e = readLinkRecords(
                CHECK(CHECK(sym.getMember(), path).getMemoryBufferRef(), path),
                was)) {
          Err(ctx) << path << ": link records: " << std::move(e);
          was.images.clear();
        }
      }
    }
  }
  was.images.resize(1);

  // What the image keeps of each vague entity. It has an entity where its
  // definition is live and nothing took another image's instance for it,
  // and passes on the instance of one that it took, which its export of the
  // name forwards to.
  LoadedImage &self = orderImages(ctx, /*live=*/true);
  ctx.self = &self;
  std::vector<COFFLinkImage::Entity> &kept = self.stated.Kept;
  kept.clear();
  bool offers = false;
  for (size_t i = 0; i != symtab.symAux.size(); ++i) {
    auto &[sym, fact] = *(symtab.symAux.begin() + i);
    Scope scope = fact.scope;
    if (scope == Scope::None)
      continue;
    Symbol *var = fact.variable ? fact.variable : sym;
    bool passedOn =
        isa<DefinedImportData>(sym) ||
        (sym->split && isa_and_nonnull<DefinedImportData>(fact.to[0]));
    auto *d = dyn_cast_or_null<DefinedRegular>(var->getDefined());
    bool keeps = !passedOn && d && d->getChunk()->live &&
                 (d->getChunk()->isCOMDAT() || fact.byName);
    if (!keeps && !passedOn)
      continue;
    bool shows = config.dll && scope != Scope::Local;
    offers |= shows;
    // An importer calls the function that initializes a thread-local in a
    // thread in this image, whoever keeps the variable, so a DLL exports it.
    auto *init = dyn_cast_or_null<DefinedRegular>(
        shows && fact.init == LinkFactTLSDynamic
            ? symtab.find(getSpecialName("_ZTH", var->getName()))
            : nullptr);
    if (init && !init->isExported)
      ctx.driver.addExport(symtab, init->getName(), init);
    if (!keeps)
      continue;
    // A DLL exports each entity that it keeps, for another image to take in
    // place of its own.
    auto *def = dyn_cast<Defined>(sym);
    if (shows && def && !sym->isExported)
      ctx.driver.addExport(symtab, sym->getName(), sym);
    std::optional<COFFLinkImage::Entity> e =
        describe(symtab, sym, d, fact, scope);
    if (!e)
      continue;
    // An image linked against the older release may keep an instance of its
    // own of what the DLL has since come to keep, which the author learns.
    if (baseline && scope != Scope::Local && !baseline->contains(e->Name)) {
      e->Flags |= LinkImageEntityAddition;
      Warn(ctx) << self.stated.Name << " offers " << toString(ctx, *sym)
                << ", which its baseline does not export: an image linked "
                   "against the baseline may keep an instance of its own, "
                   "which this DLL takes as it starts where it keeps the "
                   "entity preemptible";
    }
    kept.push_back(*e);
    if (scope == Scope::Local || !def || !def->getChunk())
      continue;
    // The table in which other images' fills find what this one keeps lists
    // the entity at its instance, or at the pointer through which the image
    // reaches it, a thread-local's instance being its record; an
    // executable's replacement by name is one that the anchor counts. And
    // the fill gives the word of a type_info object that holds its name the
    // name that the program shares.
    COFFLinkImage::Entity entry = *e;
    Symbol *at = sym;
    if (sym->split && isa_and_nonnull<DefinedLocalImport>(fact.to[0])) {
      at = fact.to[0];
      entry.Flags |= LinkImageEntityIndirect;
    }
    if (fact.byName && !config.dll)
      entry.Flags |= LinkImageEntityOverride;
    if (at != sym || fact.variable)
      symtab.symAux[at].demand |= Demand::Cell;
    ctx.offers.push_back({entry, at});
    if (fact.descriptor && (e->Flags & LinkImageEntityPreemptible))
      ctx.words[size_t(WordWriter::Fill)].push_back(
          {d->getChunk(), uint32_t(d->getValue() + 8), sym, 0,
           FillWord::NameCell});
  }
  // What a DLL exports of a replacement, whose own sites reach the program's
  // choice, it also offers under a name of its own, which its import library
  // does not list, and which an executable's link may take for the program.
  for (Symbol *sym : symtab.replacements) {
    if (!sym->split ||
        !isa_and_nonnull<DefinedImportData>(symtab.getAux(sym).to[0]) ||
        !sym->isExported)
      continue;
    Export *offer = ctx.driver.addExport(
        symtab, saver().save(LinkOverrideOfferPrefix + sym->getName()), sym);
    if (!offer)
      continue;
    offer->isPrivate = true;
    kept.push_back({sym->getName(), LinkImageDefault | LinkImageEntityFunction |
                                        LinkImageEntityOverride});
  }
  llvm::sort(kept,
             [](const COFFLinkImage::Entity &a,
                const COFFLinkImage::Entity &b) { return a.Name < b.Name; });
  self.stated.Allowed = config.allowedDuplicates;
  self.index();

  // The DLL's epoch is the older release's while it keeps nothing new, and
  // else the first 64 bits of the SHA-256 digest of that release's epoch and
  // of the names it gained, which with no older release are all it keeps.
  // It is an export of data that the DLL offers, which a function stands
  // for where it offers no data. An export of a thread-local's record is
  // one of a variable that an importer reaches through it.
  Symbol *anchor = nullptr;
  bool data = false, record = false;
  for (const Export &e : symtab.exports) {
    record |= bool(symtab.getAux(e.sym).variable);
    if (e.forwardTo.empty() && isa_and_nonnull<DefinedRegular>(e.sym) &&
        symtab.getAux(e.sym).scope != Scope::None &&
        (!anchor || (!data && e.data))) {
      anchor = e.sym;
      data = e.data;
    }
  }
  if (config.dll && config.offersEpoch) {
    uint64_t epoch = was.images[0].Epoch;
    SHA256 hash;
    uint8_t before[8];
    write64le(before, epoch);
    hash.update(before);
    bool gained = !epoch;
    for (const COFFLinkImage::Entity &e : self.stated.Kept) {
      if (baseline && !(e.Flags & LinkImageEntityAddition))
        continue;
      hash.update(e.Name);
      hash.update(ArrayRef<uint8_t>{0});
      gained = true;
    }
    if (gained)
      epoch = support::endian::read64be(hash.final().data());
    if (!anchor)
      Warn(ctx) << "-offers-epoch: the DLL offers no vague entity, whose "
                   "export its epoch would name";
    else if (Export *named = ctx.driver.addExport(
                 symtab,
                 saver().save(LinkOffersEpochPrefix +
                              utohexstr(epoch, /*LowerCase=*/true, 16)),
                 anchor)) {
      named->data = true;
      self.stated.Epoch = epoch;
    }
  }
  // A DLL that offers an entity, its own or another's, imports the epoch of
  // each image that it imports from as it loads and that has one, which a
  // release of that image that keeps more renames: the DLL then fails to
  // load beside it.
  if (offers)
    for (auto import : self.imports) {
      const COFFLinkImage &image = import.getPointer()->stated;
      if (import.getInt() || !image.Epoch)
        continue;
      DefinedImportData *imp =
          symtab.findImport("__imp_" + Twine(LinkOffersEpochPrefix) +
                                utohexstr(image.Epoch, /*LowerCase=*/true, 16),
                            "its epoch", image.Name);
      if (imp)
        symtab.symAux[imp].demand |= Demand::Cell;
    }

  // An importer adds a variable's place to a thread's pointer where the
  // image's library states that the image's thread-locals lie at one place
  // from it. An image linked against the older release's library does so
  // too where that states it, and would fail to load beside an image whose
  // thread-locals no longer do.
  self.stated.Direct = record && (ctx.tlsForm == TlsForm::Direct ||
                                  ctx.tlsForm == TlsForm::Place);
  if (record && was.images[0].Direct && ctx.tlsForm == TlsForm::Wide)
    Err(ctx) << "the image's thread-locals are " << ctx.tlsSize
             << " bytes, more than the " << TP_BLOCK
             << " that lie at one place from a thread's pointer, where " << path
             << " states that they do: an image linked against that library "
                "adds a thread-local's place to the pointer, and would fail "
                "to load beside this one; relink those images and remove or "
                "rename the library";
}

void lld::coff::joinEntities(COFFLinkerContext &ctx) {
  SymbolTable &symtab = ctx.symtab;
  const Configuration &config = ctx.config;
  if (!ctx.self)
    return;
  // Each entity that an image loaded with the link's keeps, once, at the
  // first image that does. Two copies that each keep their own instance split
  // it, which is reported unless its author stated the split; a DLL's copy
  // that -Bsymbolic binds, or a hidden one, is a split that its author
  // stated. Every other copy is joined to the owner where the two are one
  // definition, and two images that each keep a type_info object compare it
  // by name.
  StringSet<> allowed;
  for (const LoadedImage *image : ctx.loaded)
    allowed.insert_range(image->stated.Allowed);
  for (const LoadedImage *image : ctx.loaded)
    for (const COFFLinkImage::Entity &e : image->stated.Kept) {
      StringRef name = e.Name;
      if (e.getVisibility() == LinkImageHidden ||
          (e.Flags & LinkImageEntityOverride))
        continue;
      Keepers k = findKeepers(ctx, name);
      if (k.copies[0].image != image)
        continue;
      const Copy &one = k.split[0], &other = k.split[1];
      if (one.image && !(one.entity->Flags & LinkImageEntityDescriptor) &&
          !allowed.contains(name) &&
          !allowed.contains(("@" + one.image->key).str()) &&
          !allowed.contains(("@" + other.image->key).str())) {
        Err(ctx) << maybeDemangleSymbol(ctx, name) << " is kept by "
                 << one.image->stated.Name << " and by "
                 << other.image->stated.Name
                 << ", each with an instance of its own; link one against "
                    "the other's import library, give it hidden visibility, "
                    "or link the two jointly, or accept the split with "
                    "-allow-vague-duplicate:"
                 << name;
        continue;
      }
      const Copy &owner = k.owner;
      if (!owner.image)
        continue;
      for (const Copy &copy : k.copies) {
        bool joins = copy.entity->getVisibility() == LinkImageProtected ||
                     copy.image->stated.Executable ||
                     (copy.entity->Flags & LinkImageEntityPreemptible);
        if (joins &&
            !isOneDefinition(ctx, name, *copy.entity, copy.image->stated.Name,
                             *owner.entity, owner.image->stated.Name))
          break;
      }
      // Of an entity that the executable does not keep and two images loaded
      // with it do, it imports the owner's instance, so that its table names
      // the import's entry, which the loader binds before any DLL's fill
      // reads it. Its own sites reach that instance too; with none, an import
      // under a name of its own leaves the executable's hidden copy the
      // entity's.
      if (config.dll || k.copies.size() < 2 || owner.image == ctx.self ||
          owner.image->order >= ctx.lateImages)
        continue;
      bool imports = isa_and_nonnull<DefinedImportData>(symtab.impSymbol(name));
      DefinedImportData *imp = symtab.findImport(
          imports ? "__imp_" + name : "__imp___llvm_owner$" + name,
          "its owner's instance", owner.image->stated.Name,
          imports && (owner.entity->Flags & LinkImageEntityFunction),
          imports ? "" : name);
      COFFLinkImage::Entity entry = *owner.entity;
      entry.Flags |= LinkImageEntityIndirect;
      symtab.symAux[imp].demand |= Demand::Cell;
      ctx.offers.push_back({entry, imp});
    }
}

void lld::coff::nameImages(COFFLinkerContext &ctx) {
  // Only the fill of a DLL with a cell of an entity reads the DLL's entry
  // for itself.
  if (!ctx.self ||
      (ctx.config.dll &&
       llvm::none_of(ctx.words[size_t(WordWriter::Fill)], [](const Word &w) {
         return w.kind == FillWord::VagueCell || w.kind == FillWord::NameCell;
       })))
    return;
  // A fill binds only among images that state what it knows of them. So an
  // executable's table names each image that its link saw loaded with it,
  // and a DLL's the DLL, by its file's name, with a digest of the image's
  // record, as its library writes it, and of what it imports from: the
  // executable's is of the record that its link read, so a DLL whose record
  // has changed since finds no entry for itself there.
  ArrayRef<LoadedImage *> names =
      ctx.config.dll ? ArrayRef(ctx.loaded).take_front(1)
                     : ArrayRef(ctx.loaded).slice(1, ctx.lateImages - 1);
  for (const LoadedImage *image : names) {
    if (!ctx.config.dll && image->stated.Kept.empty() && image->imports.empty())
      continue;
    SmallString<0> states;
    raw_svector_ostream os(states);
    writeCOFFLinkImages(os, image->stated);
    for (auto import : image->imports)
      os << import.getPointer()->key << ' ' << unsigned(import.getInt())
         << '\0';
    ctx.offers.push_back({{image->key, LinkImageEntityImage, 0, 0,
                           uint32_t(xxh3_64bits(states))},
                          nullptr});
  }
}
