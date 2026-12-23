//===- InputFiles.cpp -----------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "InputFiles.h"
#include "COFFLinkerContext.h"
#include "Chunks.h"
#include "Config.h"
#include "DebugTypes.h"
#include "Driver.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "lld/Common/DWARF.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/DebugInfo/CodeView/DebugSubsectionRecord.h"
#include "llvm/DebugInfo/CodeView/SymbolDeserializer.h"
#include "llvm/DebugInfo/CodeView/SymbolRecord.h"
#include "llvm/DebugInfo/CodeView/TypeDeserializer.h"
#include "llvm/DebugInfo/PDB/Native/NativeSession.h"
#include "llvm/DebugInfo/PDB/Native/PDBFile.h"
#include "llvm/IR/Mangler.h"
#include "llvm/LTO/LTO.h"
#include "llvm/Object/Binary.h"
#include "llvm/Object/COFF.h"
#include "llvm/Object/COFFImportFile.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/DataExtractor.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/Path.h"
#include "llvm/TargetParser/Triple.h"
#include <cstring>
#include <optional>
#include <utility>

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::codeview;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

// We set SectionChunk pointers in the SparseChunks vector to this value
// temporarily to mark comdat sections as having an unknown resolution. As we
// walk the object file's symbol table, once we visit either a leader symbol or
// an associative section definition together with the parent comdat's leader,
// we set the pointer to either nullptr (to mark the section as discarded) or a
// valid SectionChunk for that section.
static SectionChunk *const pendingComdat = reinterpret_cast<SectionChunk *>(1);

using llvm::Triple;
using llvm::support::ulittle32_t;

// Returns the last element of a path, which is supposed to be a filename.
static StringRef getBasename(StringRef path) {
  return sys::path::filename(path, sys::path::Style::windows);
}

// Returns a string in the format of "foo.obj" or "foo.obj(bar.lib)".
std::string lld::toString(const coff::InputFile *file) {
  if (!file)
    return "<internal>";
  if (file->parentName.empty())
    return std::string(file->getName());

  return (getBasename(file->parentName) + "(" + getBasename(file->getName()) +
          ")")
      .str();
}

const COFFSyncStream &coff::operator<<(const COFFSyncStream &s,
                                       const InputFile *f) {
  return s << toString(f);
}

// Whether a weak alias's default is a definition, not a weak reference's
// undefined or zero default.
static bool isDefinition(Symbol *s) {
  auto *abs = dyn_cast_or_null<DefinedAbsolute>(s);
  return isa_and_nonnull<Defined>(s) && !(abs && abs->getVA() == 0);
}

// Makes source, if undefined, a weak alias to target. An anti-dependency
// binds only a symbol that has no alias, and yields to any other alias; among
// the others the first whose default is a definition wins, as ELF linkers
// choose the first weak definition.
static void addWeakAlias(Symbol *source, Symbol *target,
                         Symbol::WeakKind kind = Symbol::Alias) {
  auto *u = dyn_cast<Undefined>(source);
  if (!u)
    return;
  bool replaces = kind != Symbol::AntiDependency &&
                  (u->isAntiDep() ||
                   (!isDefinition(u->weakAlias) && isDefinition(target)));
  if (!u->weakAlias || replaces)
    u->setWeakAlias(target, kind);
}

// link.exe takes a weak external with a section number as a definition.
static bool isDefinedWeakExternal(COFFSymbolRef sym) {
  return sym.isWeakExternal() && sym.getSectionNumber() != IMAGE_SYM_UNDEFINED;
}

static bool ignoredSymbolName(StringRef name) {
  return name == "@feat.00" || name == "@comp.id";
}

static coff_symbol_generic *cloneSymbol(COFFSymbolRef sym) {
  if (sym.isBigObj()) {
    auto *copy = make<coff_symbol32>(
        *reinterpret_cast<const coff_symbol32 *>(sym.getRawPtr()));
    return reinterpret_cast<coff_symbol_generic *>(copy);
  } else {
    auto *copy = make<coff_symbol16>(
        *reinterpret_cast<const coff_symbol16 *>(sym.getRawPtr()));
    return reinterpret_cast<coff_symbol_generic *>(copy);
  }
}

// Skip importing DllMain thunks from import libraries.
static bool fixupDllMain(COFFLinkerContext &ctx, llvm::object::Archive *file,
                         const Archive::Symbol &sym, bool &skipDllMain) {
  const Archive::Child &c =
      CHECK(sym.getMember(), file->getFileName() +
                                 ": could not get the member for symbol " +
                                 toCOFFString(ctx, sym));
  MemoryBufferRef mb =
      CHECK(c.getMemoryBufferRef(),
            file->getFileName() +
                ": could not get the buffer for a child buffer of the archive");
  if (identify_magic(mb.getBuffer()) == file_magic::coff_import_library) {
    if (ctx.config.warnImportedDllMain) {
      // We won't place DllMain symbols in the symbol table if they are
      // coming from a import library. This message can be ignored with the flag
      // '/ignore:importeddllmain'
      Warn(ctx)
          << file->getFileName()
          << ": skipping imported DllMain symbol [importeddllmain]\nNOTE: this "
             "might be a mistake when the DLL/library was produced.";
    }
    skipDllMain = true;
    return true;
  }
  return false;
}

ArchiveFile::ArchiveFile(COFFLinkerContext &ctx, MemoryBufferRef m,
                         std::unique_ptr<Archive> &f)
    : InputFile(ctx.symtab, ArchiveKind, m) {
  file.swap(f);
}

std::string lld::coff::getSpecialName(StringRef kind, StringRef var) {
  bool mangled = var.consume_front("_Z");
  return (kind + (mangled ? Twine() : Twine(var.size())) + var).str();
}

Error lld::coff::readLinkRecords(MemoryBufferRef mb, LibraryRecords &lib) {
  Expected<std::unique_ptr<COFFObjectFile>> obj = COFFObjectFile::create(mb);
  if (!obj)
    return obj.takeError();
  bool seen[2] = {};
  for (const SectionRef &sec : (*obj)->sections()) {
    Expected<StringRef> name = sec.getName();
    if (!name)
      return name.takeError();
    if (*name != ".llvm_link_records")
      continue;
    Expected<StringRef> contents = sec.getContents();
    if (!contents)
      return contents.takeError();
    uint64_t flags;
    if (Error e = readCOFFLinkRecords(
            *contents, flags, [&](uint64_t kind, StringRef payload) -> Error {
              bool isImages = kind == LinkRecordImages;
              if (kind == LinkRecordImageCode)
                return readCOFFLinkImageCode(payload, lib.code);
              if (!isImages && kind != LinkRecordOverrides)
                return kind & LinkRecordCritical
                           ? createStringError("unknown critical kind " +
                                               Twine(kind))
                           : Error::success();
              if (std::exchange(seen[isImages], true))
                return createStringError("two groups of kind " + Twine(kind));
              if (isImages)
                return readCOFFLinkImages(payload, lib.images);
              return readCOFFLinkOverrides(payload, lib.overrides);
            }))
      return e;
  }
  // An image is stated once, under one name.
  StringSet<> names;
  for (const COFFLinkImage &image : lib.images)
    if (!names.insert(image.Name.lower()).second)
      return createStringError("two images named " + image.Name);
  return Error::success();
}

void ArchiveFile::parse() {
  COFFLinkerContext &ctx = symtab.ctx;
  SymbolTable *archiveSymtab = &symtab;

  // Try to read symbols from ECSYMBOLS section on ARM64EC.
  if (ctx.symtab.isEC()) {
    iterator_range<Archive::symbol_iterator> symbols =
        CHECK(file->ec_symbols(), this);
    if (!symbols.empty()) {
      for (const Archive::Symbol &sym : symbols)
        ctx.symtab.addLazyArchive(this, sym);

      // Read both EC and native symbols on ARM64X.
      archiveSymtab = &*ctx.hybridSymtab;
    } else {
      // If the ECSYMBOLS section is missing in the archive, the archive could
      // be either a native-only ARM64 or x86_64 archive. Check the machine type
      // of the object containing a symbol to determine which symbol table to
      // use.
      Archive::symbol_iterator sym = file->symbol_begin();
      if (sym != file->symbol_end()) {
        MachineTypes machine = IMAGE_FILE_MACHINE_UNKNOWN;
        Archive::Child child =
            CHECK(sym->getMember(),
                  file->getFileName() +
                      ": could not get the buffer for a child of the archive");
        MemoryBufferRef mb = CHECK(
            child.getMemoryBufferRef(),
            file->getFileName() +
                ": could not get the buffer for a child buffer of the archive");
        switch (identify_magic(mb.getBuffer())) {
        case file_magic::coff_object: {
          std::unique_ptr<COFFObjectFile> obj =
              CHECK(COFFObjectFile::create(mb),
                    check(child.getName()) + ":" + ": not a valid COFF file");
          machine = MachineTypes(obj->getMachine());
          break;
        }
        case file_magic::coff_import_library:
          machine = MachineTypes(COFFImportFile(mb).getMachine());
          break;
        case file_magic::bitcode: {
          std::unique_ptr<lto::InputFile> obj =
              check(lto::InputFile::create(mb));
          machine = BitcodeFile::getMachineType(obj.get());
          break;
        }
        default:
          break;
        }
        archiveSymtab = &ctx.getSymtab(machine);
      }
    }
  }

  bool skipDllMain = false;
  StringRef mangledDllMain, impMangledDllMain;

  // The calls below will fail if we haven't set the machine type yet. Instead
  // of failing, it is preferable to skip this "imported DllMain" check if we
  // don't know the machine type at this point.
  if (!file->isEmpty() && ctx.config.machine != IMAGE_FILE_MACHINE_UNKNOWN) {
    mangledDllMain = archiveSymtab->mangle("DllMain");
    impMangledDllMain = uniqueSaver().save("__imp_" + mangledDllMain);
  }

  // Read the symbol table to construct Lazy objects.
  for (const Archive::Symbol &sym : file->symbols()) {
    // If an import library provides the DllMain symbol, skip importing it, as
    // we should be using our own DllMain, not another DLL's DllMain.
    if (!mangledDllMain.empty() && (sym.getName() == mangledDllMain ||
                                    sym.getName() == impMangledDllMain)) {
      if (skipDllMain || fixupDllMain(ctx, file.get(), sym, skipDllMain))
        continue;
    }
    // An import library's link records are a member that nothing loads,
    // which the link reads in place, once.
    if (sym.getName() == LinkRecordsMemberSymbol) {
      LibraryRecords lib;
      if (Error e = readLinkRecords(
              CHECK(CHECK(sym.getMember(), this).getMemoryBufferRef(), this),
              lib)) {
        Err(ctx) << getName() << ": link records: " << std::move(e);
        continue;
      }
      for (auto [slot, d] : enumerate(lib.overrides.Slots))
        if (!d.Name.empty())
          archiveSymtab->addOverrideDefault(slot, d, lib.overrides.PrefixKey,
                                            getName());
      // The link holds one statement of each image: a library's statement of
      // its own DLL, its first, with the DLL's code types, stands before
      // another's, and of those the first read. An image imports from images
      // that its library lists.
      SmallVector<LoadedImage *, 8> listed;
      for (const COFFLinkImage &stated : lib.images)
        listed.push_back(&ctx.getImage(stated.Name));
      for (size_t i = 0; i != listed.size(); ++i) {
        LoadedImage &image = *listed[i];
        auto by = i ? LoadedImage::Restated : LoadedImage::Own;
        if (image.by >= by)
          continue;
        image.by = by;
        image.imports.clear();
        image.stated = std::move(lib.images[i]);
        for (uint32_t import : std::exchange(image.stated.Imports, {}))
          image.imports.push_back({listed[import / 2], bool(import % 2)});
        image.index();
        if (!i) {
          image.code = std::move(lib.code);
          image.library = this;
        }
      }
      continue;
    }
    archiveSymtab->addLazyArchive(this, sym);
  }
}

void ArchiveFile::addMember(const Archive::Symbol &sym) {
  const Archive::Child &c =
      CHECK(sym.getMember(), "could not get the member for symbol " +
                                 toCOFFString(symtab.ctx, sym));

  // Return an empty buffer if we have already returned the same buffer.
  // FIXME: Remove this once we resolve all defineds before all undefineds in
  //        ObjFile::initializeSymbols().
  if (!seen.insert(c.getChildOffset()).second)
    return;

  symtab.ctx.driver.enqueueArchiveMember(c, sym, getName());
}

void ArchiveFile::dropMember(const Archive::Symbol &sym) {
  seen.insert(CHECK(sym.getMember(), this).getChildOffset());
}

bool ArchiveFile::load(StringRef name) {
  std::optional<Archive::Child> c = CHECK(file->findSym(name), this);
  if (!c || !seen.insert(c->getChildOffset()).second)
    return false;
  symtab.ctx.driver.addArchiveBuffer(CHECK(c->getMemoryBufferRef(), this), name,
                                     getName(), c->getChildOffset(), false);
  return true;
}

void ArchiveFile::addAllMembers(bool lazy) {
  COFFLinkerContext &ctx = symtab.ctx;
  Error err = Error::success();

  // Thin archives refer to .o files, so --reproduces needs the .o files too.
  bool addToTar = file->isThin() && ctx.driver.tar;

  for (const Archive::Child &c : file->children(err)) {
    if (!seen.insert(c.getChildOffset()).second)
      continue;
    MemoryBufferRef mbref =
        CHECK(c.getMemoryBufferRef(),
              file->getFileName() +
                  ": could not get the buffer for a child of the archive");
    if (addToTar) {
      ctx.driver.tar->append(relativeToRoot(check(c.getFullName())),
                             mbref.getBuffer());
    }
    if (file->isThin())
      ctx.driver.addThinArchiveBuffer(mbref, "<whole-archive>", lazy);
    else
      ctx.driver.addArchiveBuffer(mbref, "<whole-archive>", getName(),
                                  c.getChildOffset(), lazy);
  }
  if (err)
    Fatal(ctx) << file->getFileName()
               << ": Archive::children failed: " << toString(std::move(err));
}

ObjFile::ObjFile(SymbolTable &symtab, COFFObjectFile *coffObj, bool lazy)
    : InputFile(symtab, ObjectKind, coffObj->getMemoryBufferRef(), lazy),
      coffObj(coffObj) {}

std::unique_ptr<COFFObjectFile>
ObjFile::createCOFFObject(COFFLinkerContext &ctx, MemoryBufferRef m) {
  // Parse a memory buffer as a COFF file.
  Expected<std::unique_ptr<Binary>> bin = createBinary(m);
  if (!bin)
    Fatal(ctx) << "Could not parse " << m.getBufferIdentifier();

  std::unique_ptr<COFFObjectFile> obj(dyn_cast<COFFObjectFile>(bin->release()));
  if (!obj.get())
    Fatal(ctx) << m.getBufferIdentifier() << " is not a COFF file";

  return obj;
}

ObjFile *ObjFile::create(COFFLinkerContext &ctx, COFFObjectFile *coffObj,
                         bool lazy) {
  return make<ObjFile>(ctx.getSymtab(MachineTypes(coffObj->getMachine())),
                       coffObj, lazy);
}

void ObjFile::parseLazy() {
  // Native object file.
  uint32_t numSymbols = coffObj->getNumberOfSymbols();
  for (uint32_t i = 0; i < numSymbols; ++i) {
    COFFSymbolRef coffSym = check(coffObj->getSymbol(i));
    if (coffSym.isUndefined() ||
        !(coffSym.isExternal() || isDefinedWeakExternal(coffSym)))
      continue;
    StringRef name = check(coffObj->getSymbolName(coffSym));
    if (coffSym.isAbsolute() && ignoredSymbolName(name))
      continue;
    symtab.addLazyObject(this, name);
    if (!lazy)
      return;
    i += coffSym.getNumberOfAuxSymbols();
  }
}

struct ECMapEntry {
  ulittle32_t src;
  ulittle32_t dst;
  ulittle32_t type;
};

void ObjFile::initializeECThunks() {
  for (SectionChunk *chunk : hybmpChunks) {
    if (chunk->getContents().size() % sizeof(ECMapEntry)) {
      Err(symtab.ctx) << "Invalid .hybmp chunk size "
                      << chunk->getContents().size();
      continue;
    }

    const uint8_t *end =
        chunk->getContents().data() + chunk->getContents().size();
    for (const uint8_t *iter = chunk->getContents().data(); iter != end;
         iter += sizeof(ECMapEntry)) {
      auto entry = reinterpret_cast<const ECMapEntry *>(iter);
      switch (entry->type) {
      case Arm64ECThunkType::Entry:
        symtab.addEntryThunk(getSymbol(entry->src), getSymbol(entry->dst));
        break;
      case Arm64ECThunkType::Exit:
        symtab.addExitThunk(getSymbol(entry->src), getSymbol(entry->dst));
        break;
      case Arm64ECThunkType::GuestExit:
        break;
      default:
        Warn(symtab.ctx) << "Ignoring unknown EC thunk type " << entry->type;
      }
    }
  }
}

void ObjFile::parse() {
  // Read section and symbol tables.
  initializeChunks();
  initializeSymbols();
  initializeFlags();
  initializeDependencies();
  initializeECThunks();

  // An object of another producer takes part in vague linkage only in an
  // image with a typed object.
  if (!typed && symtab.ctx.typedImage)
    addForeignEntities();

  // Link records name symbols by index, so they are read last, before the
  // section table goes. Only a typed object states them.
  if (typed)
    if (Error e = readLinkRecordGroups())
      Err(symtab.ctx) << this << ": .llvm_link_records: " << std::move(e);

  // Free the memory used by sparseChunks now that the records are read.
  decltype(sparseChunks)().swap(sparseChunks);
}

Error ObjFile::readLinkRecordGroups() {
  ArrayRef<uint8_t> contents;
  if (linkRecordsSec)
    cantFail(coffObj->getSectionContents(linkRecordsSec, contents));
  // The payload of each group by its kind. A reader steps over a kind it
  // does not know, but one that marks itself as changing what the object
  // means, and over an import library's. A typed object has one Symbols
  // group.
  uint64_t flags;
  StringRef group[LinkRecordSiteForms + 1];
  bool symbolGroup = false;
  if (Error e = readCOFFLinkRecords(
          toStringRef(contents), flags,
          [&](uint64_t kind, StringRef payload) -> Error {
            if (kind == LinkRecordSymbols && std::exchange(symbolGroup, true))
              return createStringError("two Symbols groups");
            if (kind < std::size(group) && kind != LinkRecordContracts)
              group[kind] = payload;
            else if (kind & LinkRecordCritical)
              return createStringError("unknown critical kind " + Twine(kind));
            return Error::success();
          }))
    return e;
  if (!symbolGroup)
    return createStringError("no Symbols group");
  // The sites' facts name relocations among the entries that the spans add,
  // and the spans the sections that the link may resize.
  uint16_t machine = getMachineType();
  if (Error e = readLinkFacts(group[LinkRecordSymbols], symbols))
    return e;
  if (Error e = readSiteForms(group[LinkRecordSiteForms], machine))
    return e;
  if (Error e = readSections(group[LinkRecordSections]))
    return e;
  if (Error e = readSpans(group[LinkRecordSpans], machine))
    return e;
  return readSiteFacts(group[LinkRecordSiteFacts]);
}

// The forms: counted entries, each counted pieces, each a tag and its
// operand. Bytes are literals of up to eight. An instruction of a form of
// several comes with the type of the relocation that its last bytes take.
// A field that counts from the form's end is its relocation's, which counts
// from the field's own, plus the bytes between the two, known once the form
// is read. A form that reaches no word of its target reaches the target.
Error ObjFile::readSiteForms(StringRef forms, uint16_t machine) {
  bool amd64 = machine == AMD64;
  uint16_t rel = amd64 ? IMAGE_REL_AMD64_REL32 : IMAGE_REL_ARM64_REL32,
           addr = amd64 ? IMAGE_REL_AMD64_ADDR32 : IMAGE_REL_ARM64_ADDR32;
  Error e = readCOFFSiteForms(
      forms, [&] { siteForms.emplace_back(); },
      [&](uint64_t tag, uint16_t type, StringRef bytes, int64_t d) -> Error {
        SiteForm &form = siteForms.back();
        for (size_t at = 0; at < bytes.size(); at += 8) {
          size_t n = std::min<size_t>(8, bytes.size() - at);
          support::ulittle64_t v(0);
          memcpy(&v, bytes.data() + at, n);
          form.pieces.push_back(lit(v, n));
        }
        form.size += bytes.size();
        if (tag == SiteFormWordInsn) {
          form.modes |= bit(Mode::Indirect);
          if (const RelocRow *row = getRelocRow(machine, type);
              row && getRelocFieldSize(row->Field) <= bytes.size())
            form.pieces.push_back(
                field(type, 0, To::Target, 0, getRelocFieldSize(row->Field)));
        } else if (tag == SiteFormTail) {
          form.pieces.push_back(tail(d, d));
          form.size += d;
        } else if (tag == SiteFormAbs32) {
          form.absolute = form.size;
          form.added = d;
          form.pieces.push_back(field(addr, 4, To::Target, d));
          form.size += 4;
          form.modes |= bit(Mode::Const);
        } else if (tag != SiteFormBytes) {
          form.size += 4;
          form.pieces.push_back(
              field(rel, 4, To::Target,
                    (tag == SiteFormPCRel32 ? d : 0) + form.size));
          if (tag == SiteFormWordPCRel32)
            form.modes |= bit(Mode::Indirect);
        }
        return Error::success();
      });
  // A field that counts from the form's end counts, as its relocation does,
  // from the field's own.
  for (SiteForm &form : siteForms) {
    if (!(form.modes & bit(Mode::Indirect)))
      form.modes |= bit(Mode::Direct);
    for (FormPiece &piece : form.pieces)
      if (piece.kind == PieceKind::Field && piece.type == rel && piece.n)
        piece.add -= form.size;
  }
  return e;
}

// The sections that the link may resize: a count and their symbols. Then a
// count and the sections with loops that a cache line is to keep: the
// section's symbol, the places it is barred from plus sixteen times a count,
// and that many loops for the layout to bar it by.
Error ObjFile::readSections(StringRef sections) {
  return readCOFFLinkSections(
      sections,
      [&](uint64_t symbol) -> Error {
        if (!getSectionNumber(symbol))
          return createStringError("resizable section " + Twine(symbol) +
                                   ", which the file does not have");
        if (SectionChunk *sc = getSectionChunk(symbol))
          sc->resizable = true;
        return Error::success();
      },
      [&](uint64_t symbol, unsigned barred, StringRef loops) -> Error {
        // A section barred from all four places has none to begin at.
        if (!getSectionNumber(symbol) || barred == 15)
          return createStringError("section " + Twine(symbol) +
                                   " barred from places " + Twine(barred) +
                                   " of a line");
        if (SectionChunk *sc = getSectionChunk(symbol)) {
          SectionAux &aux = sc->allocateAux();
          aux.stated = aux.barred = barred;
          aux.loops = loops;
        }
        return Error::success();
      });
}

// The spans: lists to the group's end, each the symbols of the section that
// holds its fields and of the one they measure, none for the same, a count
// and that many spans. What the layout sizes is a site: every jump of a
// section to a point of it, a LEB128 in a table that the link may resize,
// and the padding that a section's own list states. Each joins its section's
// relocations as the link's own entry, in the order of the fields, so that
// every walk of a section's sites meets it. The offset of the target of a
// field another list states with no other is kept.
Error ObjFile::readSpans(StringRef spans, uint16_t machine) {
  bool amd64 = machine == AMD64;
  MapVector<SectionChunk *, std::vector<coff_relocation>> sited;
  SectionChunk *fields = nullptr, *target = nullptr;
  ArrayRef<uint8_t> contents;
  bool code = false;
  Error e = readCOFFLinkSpans(
      spans, machine,
      [&](uint64_t holds, uint64_t measured) -> Error {
        for (uint64_t symbol : {holds, measured ? measured : holds})
          if (!getSectionNumber(symbol))
            return createStringError("spans of section " + Twine(symbol) +
                                     ", which the file does not have");
        fields = getSectionChunk(holds);
        target = measured ? getSectionChunk(measured) : fields;
        contents = fields ? fields->getContents() : ArrayRef<uint8_t>();
        code = fields && (fields->header->Characteristics & IMAGE_SCN_CNT_CODE);
        if (fields && target)
          spanLists.push_back({fields, target});
        return Error::success();
      },
      [&](uint64_t offset, unsigned kind, int64_t operand) -> Error {
        if (!fields || !target)
          return Error::success();
        uint64_t size = contents.size();
        uint16_t type = kind >= SpanData && kind != SpanAddend32
                            ? getSpanType(machine, kind)
                            : 0;
        // A jump is one its machine has, whole in its section, to a point of
        // that section, which the link may resize.
        bool jump = kind == SpanJump32 || (amd64 && kind == SpanJump8);
        uint16_t jumpType = IMAGE_REL_LLVM_JUMP + (operand & 511) +
                            (kind == SpanJump8 ? JumpShort : 0);
        SiteExtent site = getSiteExtent(machine, jumpType);
        RelocField field = kind == SpanAddend32
                               ? RelocField::None
                               : getSpanField(machine, kind, operand);
        // A span's field lies whole in its section, and a span of data
        // measures from a point of the section it measures. Padding may begin
        // at the section's end, and its operand states how it is made.
        bool pad = kind == SpanPad && fields == target;
        const char *fault = nullptr;
        if ((pad ? offset > size : offset >= size) ||
            getRelocFieldSize(field) > size - offset ||
            (isDataSpan(machine, kind) && !pad &&
             uint64_t(operand) > target->getSize()))
          fault = "a span is outside its section";
        else if (jump &&
                 (uint64_t(operand) >= 512 || fields != target ||
                  !fields->resizable || !getRelocRow(machine, jumpType) ||
                  offset < site.Before || offset + site.After > size))
          fault = "a span states a jump that its section cannot hold";
        else if (kind == SpanAddend32 && fields != target)
          fields->allocateAux().spanAddends[offset] = operand;
        else if (kind == SpanPad &&
                 (uint64_t(operand) >= OwnEntry || !fields->resizable))
          fault = "a span states padding that its section cannot redo";
        if (fault)
          return createStringError(fault);
        // A field of data counts from the point its operand states, one of an
        // ARM64 instruction from the instruction, and one of an x86-64
        // instruction from the instruction's end, which lies as many bytes
        // past the field as its kind says.
        static const uint8_t after[] = {0, 0, 1, 2, 0, 4};
        uint32_t from = isDataSpan(machine, kind) ? operand
                        : amd64
                            ? offset + getRelocFieldSize(field) + after[kind]
                            : offset;
        int64_t to = from;
        if (field != RelocField::None)
          to += readRelocField(field, contents.drop_front(offset));
        if (jump && (to < 0 || to > int64_t(size)))
          return createStringError(
              "a span states a jump that its section cannot hold");
        // A jump's own entry holds the point it reaches, and the layout writes
        // no distance of its span; padding's holds its operand.
        uint16_t entry =
            jump                                  ? jumpType
            : kind == SpanPad && fields == target ? IMAGE_REL_LLVM_SPAN_PAD
            : (type == IMAGE_REL_LLVM_SSPAN_ULEB ||
               type == IMAGE_REL_LLVM_SSPAN_SLEB) &&
                    fields->resizable && !code
                ? IMAGE_REL_LLVM_SPAN_LEB + (type == IMAGE_REL_LLVM_SSPAN_SLEB)
                : 0;
        uint64_t point = jump ? to : kind == SpanPad ? operand : 0;
        if (entry)
          sited[fields].push_back({ulittle32_t(offset),
                                   ulittle32_t(OwnEntry | uint32_t(point)),
                                   ulittle16_t(entry)});
        spanLists.back().spans.push_back({uint32_t(offset), from, uint32_t(to),
                                          uint8_t(kind),
                                          jump ? RelocField::None : field});
        return Error::success();
      });
  llvm::stable_sort(spanLists, [](const SpanList &a, const SpanList &b) {
    return a.fields->getSectionNumber() < b.fields->getSectionNumber();
  });
  for (size_t i = 0, j = 0; i != spanLists.size(); i = j) {
    while (j != spanLists.size() && spanLists[j].fields == spanLists[i].fields)
      ++j;
    spanLists[i].fields->allocateAux().spans =
        ArrayRef(spanLists).slice(i, j - i);
  }
  auto byOffset = [](const coff_relocation &a, const coff_relocation &b) {
    return a.VirtualAddress < b.VirtualAddress;
  };
  for (auto &[chunk, added] : sited) {
    llvm::stable_sort(added, byOffset);
    ArrayRef<coff_relocation> own = chunk->getRelocs();
    size_t size = own.size() + added.size();
    MutableArrayRef<coff_relocation> all(
        bAlloc().Allocate<coff_relocation>(size), size);
    std::merge(own.begin(), own.end(), added.begin(), added.end(), all.begin(),
               byOffset);
    chunk->setRelocs(all);
  }
  return e;
}

// A fact names its section by the section's symbol, and its relocation by its
// place in the object's table, among whose entries the section's spans put
// the link's own. Where the assembler did not check the fused types against
// the instructions, only the fact of a value-only load, which rests on no
// fused type, stands. A discarded section's facts are dropped.
Error ObjFile::readSiteFacts(StringRef facts) {
  uint64_t symbol = UINT64_MAX;
  uint32_t sec = 0, i = 0, object = 0;
  size_t numRelocs = 0;
  ArrayRef<coff_relocation> rels;
  if (Error e = readCOFFSiteFacts(
          facts,
          [&](uint64_t index, uint64_t reloc, uint64_t fact,
              uint64_t value) -> Error {
            if (index != symbol) {
              symbol = index;
              sec = i = object = 0;
              numRelocs = 0;
              rels = {};
              sec = getSectionNumber(index);
              if (sec)
                numRelocs = coffObj->getRelocations(getSection(sec)).size();
              if (SectionChunk *chunk = sparseChunks[sec];
                  chunk && chunk != pendingComdat)
                rels = chunk->getRelocs();
            }
            if (reloc >= numRelocs)
              return createStringError(
                  "site fact of relocation " + Twine(reloc) +
                  " of the section of symbol " + Twine(index) +
                  ", which the file does not have");
            if (rels.empty() || !isUInt<32>(fact))
              return Error::success();
            if (reloc < object)
              i = object = 0;
            for (; isOwnEntry(rels[i]) || object != reloc; ++i)
              object += !isOwnEntry(rels[i]);
            siteFacts.push_back({sec, i, uint32_t(fact), value});
            return Error::success();
          }))
    return e;
  llvm::stable_sort(siteFacts, [](const RelocFact &a, const RelocFact &b) {
    return std::tie(a.section, a.reloc) < std::tie(b.section, b.reloc);
  });
  for (size_t at = 0, end = 0; at != siteFacts.size(); at = end) {
    while (end != siteFacts.size() &&
           siteFacts[end].section == siteFacts[at].section)
      ++end;
    sparseChunks[siteFacts[at].section]->allocateAux().facts =
        ArrayRef(siteFacts).slice(at, end - at);
  }
  return Error::success();
}

uint32_t ObjFile::getSectionNumber(uint64_t index, bool any) const {
  if (index >= coffObj->getNumberOfSymbols())
    return 0;
  COFFSymbolRef sym = check(coffObj->getSymbol(index));
  int32_t number = sym.getSectionNumber();
  return (any || sym.isSectionDefinition()) && number > 0 &&
                 uint32_t(number) <= coffObj->getNumberOfSections()
             ? number
             : 0;
}

SectionChunk *ObjFile::getSectionChunk(uint64_t index, bool any) const {
  SectionChunk *sc = sparseChunks[getSectionNumber(index, any)];
  return sc == pendingComdat ? nullptr : sc;
}

ArrayRef<RelocFact> ObjFile::getSiteFacts(const SectionChunk &sc,
                                          uint32_t reloc) const {
  const SectionAux *aux = sc.getAux();
  if (!aux)
    return {};
  auto first = llvm::partition_point(
      aux->facts, [&](const RelocFact &f) { return f.reloc < reloc; });
  auto last = std::find_if(first, aux->facts.end(), [&](const RelocFact &f) {
    return f.reloc != reloc;
  });
  return ArrayRef(first, last);
}

std::optional<uint64_t> ObjFile::getSiteFact(const SectionChunk &sc,
                                             uint32_t reloc, uint32_t fact,
                                             unsigned which) const {
  for (const RelocFact &f : getSiteFacts(sc, reloc))
    if (f.fact == fact && !which--)
      return f.value;
  return std::nullopt;
}

const SiteForm *ObjFile::getSiteForm(const SectionChunk &sc, uint32_t reloc,
                                     bool direct) const {
  // An x86-64 access through the register a pointer's load set names its
  // form in its type's number where the number has the room, and any other
  // site names its forms in facts, the first two of which the site uses.
  uint16_t type = sc.getRelocs()[reloc].Type, family = getRelocFamily(type);
  bool marker =
      sc.getMachine() == AMD64 && (family == IMAGE_REL_LLVM_FUSED_ACCESS ||
                                   family == IMAGE_REL_LLVM_FUSED_INDEX);
  uint64_t entry = marker ? getSiteField(type, SiteField::Form) : NoSiteForm;
  std::optional<uint64_t> tp;
  uint64_t forms[2] = {NoSiteForm, NoSiteForm};
  unsigned numForms = 0;
  for (const RelocFact &f : getSiteFacts(sc, reloc)) {
    if (f.fact == SiteFactThreadPointer && !tp)
      tp = f.value;
    else if (f.fact == SiteFactForm && numForms != 2)
      forms[numForms++] = f.value;
  }
  // Such a marker that states the register which holds the thread pointer
  // has, as its direct form, its instruction with that register: the entry
  // that fact names, or the form fact that has bit 16 set.
  if (marker && direct && tp) {
    uint64_t onto = getThreadPointerSite(*tp).Form;
    if (onto != NoSiteForm)
      entry = onto;
    else
      for (uint64_t form : forms)
        if (form >> 16)
          return (form & 0xffff) < siteForms.size() ? &siteForms[form & 0xffff]
                                                    : nullptr;
  }
  if (entry == NoSiteForm)
    entry = forms[!marker && direct];
  return entry < siteForms.size() ? &siteForms[entry] : nullptr;
}

// The objects of other producers read before the first typed file take part
// in vague linkage from then on.
void InputFile::setTyped() {
  if (!symtab.ctx.typedImage)
    for (ObjFile *f : symtab.ctx.objFileInstances)
      f->addForeignEntities();
  typed = symtab.ctx.typedImage = true;
}

Error InputFile::readLinkFacts(StringRef facts, ArrayRef<Symbol *> symbols) {
  // The tags that the link knows, each with the fewest and the most operands
  // it has, what they state, for a report, the bound of its last operand,
  // or 0 where every operand is a symbol of the file, and the flag that it
  // sets of its symbol, where that is all it does.
  static const struct {
    uint64_t tag;
    uint8_t fewest, most;
    const char *states;
    uint64_t bound;
    bool SymbolAux::*flag = nullptr;
  } known[] = {
      {LinkFactTypePrefix, 1, 1, "type prefix",
       LinkFactVfnType | LinkFactThreadPointerEntry},
      {LinkFactInit, 1, 1, "initialization", LinkFactTLSDynamic},
      {LinkFactDescriptor, 0, 0, "type_info", 0, &SymbolAux::descriptor},
      {LinkFactAddressSignificant, 0, 0, "address significance", 0,
       &SymbolAux::function},
      {LinkFactTlsRecord, 0, 1, "guard", 0},
      {LinkFactOverridable, 0, 4, "overridable default", UINT64_MAX},
      {LinkFactOverridableByName, 0, 0, "overridable default", 0},
      {LinkFactIFunc, 1, 2, "indirect function", 0},
      {LinkFactSelected, 2, 2, "indirect function", 0},
      {LinkFactTypeTaken, 1, 1, "KCFI type", UINT32_MAX},
      {LinkFactTypeOpen, 1, 1, "KCFI type", UINT64_MAX},
      {LinkFactTypeFlow, 2, UINT8_MAX, "KCFI type", UINT32_MAX},
  };
  SmallVector<uint64_t, 4> ops;
  return readCOFFLinkFacts(
      facts, [&](uint64_t index, uint64_t tag, StringRef operands) -> Error {
        const auto *row =
            llvm::find_if(known, [&](const auto &k) { return k.tag == tag; });
        if (row == std::end(known)) {
          if (tag & LinkRecordCritical)
            return createStringError("unknown critical tag " + Twine(tag));
          return Error::success();
        }
        if (index >= symbols.size())
          return createStringError("fact of symbol " + Twine(index) +
                                   ", which the file does not have");
        ops.clear();
        DataExtractor data(operands, /*IsLittleEndian=*/true);
        DataExtractor::Cursor c(0);
        while (c && !data.eof(c))
          ops.push_back(data.getULEB128(c));
        if (!c)
          return c.takeError();
        // The name of a type's extent states the type; a flow from it is led by
        // a precise key. A KCFI type's fact is keyed where it is of an open
        // type, never where it is of a taken one, and where a flow's operands
        // are odd in count.
        Symbol *sym = symbols[index];
        TypeName t = sym ? COFF::parseKCFITypeName(sym->getName()) : TypeName();
        bool keyed = t.Form == TypeName::Extent;
        size_t n = ops.size();
        bool counted = n >= row->fewest && n <= row->most;
        bool valid =
            counted && (row->bound ? !n || ops.back() <= row->bound
                                   : llvm::all_of(ops, [&](uint64_t op) {
                                       return op < symbols.size();
                                     }));
        // A default states its slot, one more than the slot it forwards to or
        // 0, what the forward drops, and the type ID of its type prefix where
        // it has one, whose key is the image's own. A replacement states none.
        if (tag == LinkFactOverridable && n)
          valid &= n >= 3 && ops[0] <= LinkFactMaxOverrideSlot &&
                   ops[1] <= LinkFactMaxOverrideSlot + 1 &&
                   ops[1] != ops[0] + 1 && ops[2] <= 2 &&
                   (n == 3 || isUInt<32>(ops[3]));
        if (tag == LinkFactTypeTaken || tag == LinkFactTypeOpen ||
            tag == LinkFactTypeFlow)
          valid &= keyed == (tag == LinkFactTypeOpen ||
                             (tag == LinkFactTypeFlow && n % 2));
        // A fact out of range ends the reading, so that the link enters no fact
        // after it.
        if (!valid)
          return createStringError(
              Twine(row->states) + " of symbol " + Twine(index) +
              (counted ? Twine(" is out of range")
                       : " has " + Twine(n) + " operands"));
        if (!sym)
          return Error::success();
        if (row->flag)
          symtab.symAux[sym].*row->flag = true;
        switch (tag) {
        case LinkFactTypePrefix:
          symtab.symAux[sym].prefix = ops[0];
          prefixed = true;
          break;
        case LinkFactTypeTaken:
        case LinkFactTypeOpen:
        case LinkFactTypeFlow: {
          // Only what the link compiled states these, after LTO.
          if (!isa<ObjFile>(this))
            break;
          using TypeFlow = COFFLinkerContext::TypeFlow;
          TypeFlow flow = {
              keyed ? nullptr : sym, keyed ? ops[0] : 0, TypeFlow::Taken, {}};
          if (tag == LinkFactTypeOpen)
            flow.when = TypeFlow::Open;
          else if (tag == LinkFactTypeFlow && keyed)
            flow.when = TypeFlow::Keyed;
          else if (tag == LinkFactTypeFlow)
            flow.when = sym->getFile() == this ? TypeFlow::Referenced
                                               : TypeFlow::Resolved;
          flow.types.assign(ops.begin() + (keyed && tag == LinkFactTypeFlow),
                            ops.end());
          if (tag == LinkFactTypeOpen)
            flow.types.push_back(t.Id);
          symtab.ctx.typeFlows.push_back(std::move(flow));
          break;
        }
        case LinkFactInit: {
          // Every copy of a variable states the one entity, which takes the
          // most that one of them states. Images share a thread-local by its
          // record, which is then the entity.
          Symbol *record = symtab.getAux(sym).record;
          int8_t &init = symtab.symAux[record ? record : sym].init;
          init = std::max<int8_t>(init, ops[0]);
          break;
        }
        case LinkFactTlsRecord:
          // Bitcode's guard is named again by the object that LTO makes of it,
          // and no unit names a variable that LTO made local.
          if (symtab.find(sym->getName()) == sym)
            symtab.addTlsRecord(
                sym,
                !ops.empty() && isa<ObjFile>(this) ? symbols[ops[0]] : nullptr,
                this);
          break;
        case LinkFactOverridable:
        case LinkFactOverridableByName: {
          SymbolAux &e = symtab.symAux[sym];
          auto *d = dyn_cast<DefinedRegular>(sym);
          if (tag == LinkFactOverridable && ops.empty()) {
            // A strong definition replaces the default.
            if (!d || d->getFile() != this || d->isWeak)
              break;
            if (!e.replacement)
              symtab.replacements.push_back(sym);
            e.function = e.replacement = true;
            break;
          }
          // A default replaced by name is a function that images share, as a
          // vague one is, whose copies differ.
          e.function = e.byName = tag == LinkFactOverridableByName;
          symtab.byName |= e.byName;
          if (!ops.empty()) {
            COFFLinkOverrides::Default stated = {
                sym->getName(), int8_t(ops[1] - 1), uint8_t(ops[2])};
            if (ops.size() > 3)
              stated.TypeId = uint32_t(ops[3]);
            symtab.addOverrideDefault(ops[0], stated, "", toString(this));
            e.slot = ops[0];
          }
          // Its section holds its check, which reads its word and takes its own
          // address as compiled, whatever then provides its name.
          if (auto *obj = dyn_cast<ObjFile>(this))
            if (SectionChunk *sc = obj->getSectionChunk(index, /*any=*/true))
              sc->allocateAux().checked = sym;
          break;
        }
        case LinkFactIFunc:
        case LinkFactSelected: {
          // A function whose calls reach what its resolver returns states the
          // resolver and the body that serves until then, where it has one; one
          // whose body Windows selects, the body its stub branches to and the
          // diagram.
          SymbolAux &e = symtab.symAux[sym];
          if (!e.resolver.first && !e.selects.first)
            symtab.indirect.push_back(sym);
          (tag == LinkFactIFunc ? e.resolver : e.selects) = {
              symbols[ops[0]], ops.size() > 1 ? symbols[ops[1]] : nullptr};
          break;
        }
        }
        return Error::success();
      });
}

const coff_section *ObjFile::getSection(uint32_t i) {
  auto sec = coffObj->getSection(i);
  if (!sec)
    Fatal(symtab.ctx) << "getSection failed: #" << i << ": " << sec.takeError();
  return *sec;
}

void ObjFile::initializeChunks() {
  uint32_t numSections = coffObj->getNumberOfSections();
  sparseChunks.resize(numSections + 1);
  for (uint32_t i = 1; i < numSections + 1; ++i) {
    const coff_section *sec = getSection(i);
    if (sec->Characteristics & IMAGE_SCN_LNK_COMDAT)
      sparseChunks[i] = pendingComdat;
    else
      sparseChunks[i] = readSection(i, "");
  }
}

SectionChunk *ObjFile::readSection(uint32_t sectionNumber,
                                   StringRef leaderName) {
  const coff_section *sec = getSection(sectionNumber);

  StringRef name;
  if (Expected<StringRef> e = coffObj->getSectionName(sec))
    name = *e;
  else
    Fatal(symtab.ctx) << "getSectionName failed: #" << sectionNumber << ": "
                      << e.takeError();
  callbacks |= name.starts_with(".CRT$XL") && sec->NumberOfRelocations;

  if (name == ".drectve") {
    ArrayRef<uint8_t> data;
    cantFail(coffObj->getSectionContents(sec, data));
    directives = StringRef((const char *)data.data(), data.size());
    return nullptr;
  }

  if (name == ".llvm_addrsig") {
    addrsigSec = sec;
    return nullptr;
  }

  if (name == ".unqRlcs")
    unqRlcsSec = sec;

  if (name == ".llvm_link_records") {
    linkRecordsSec = sec;
    return nullptr;
  }

  if (name == ".llvm.call-graph-profile") {
    callgraphSec = sec;
    return nullptr;
  }

  if (symtab.ctx.config.discardSection.contains(name))
    return nullptr;

  // Object files may have DWARF debug info or MS CodeView debug info
  // (or both).
  //
  // DWARF sections don't need any special handling from the perspective
  // of the linker; they are just a data section containing relocations.
  // We can just link them to complete debug info.
  //
  // CodeView needs linker support. We need to interpret debug info,
  // and then write it to a separate .pdb file.

  // Ignore DWARF debug info unless requested to be included.
  if (!symtab.ctx.config.includeDwarfChunks && name.starts_with(".debug_"))
    return nullptr;

  if (sec->Characteristics & llvm::COFF::IMAGE_SCN_LNK_REMOVE)
    return nullptr;
  SectionChunk *c;
  if (isArm64EC(getMachineType()))
    c = make<SectionChunkEC>(this, sec);
  else
    c = make<SectionChunk>(this, sec);
  for (const coff_relocation &rel : c->getRelocs())
    if (rel.SymbolTableIndex >= coffObj->getNumberOfSymbols() &&
        !relocationNamesNoSymbol(c->getMachine(), rel.Type))
      Err(symtab.ctx) << this << ": relocation in " << name
                      << " has invalid symbol index "
                      << Twine(rel.SymbolTableIndex);

  // CodeView sections are stored to a different vector because they are not
  // linked in the regular manner.
  if (c->isCodeView())
    debugChunks.push_back(c);
  else if (name == ".gfids$y")
    guardFidChunks.push_back(c);
  else if (name == ".giats$y")
    guardIATChunks.push_back(c);
  else if (name == ".gljmp$y")
    guardLJmpChunks.push_back(c);
  else if (name == ".gehcont$y")
    guardEHContChunks.push_back(c);
  else if (name == ".sxdata")
    sxDataChunks.push_back(c);
  // A function-override record, a COMDAT, names a decision diagram and the
  // bodies that it selects among, which the link never lays out nor holds
  // live. A typed object's stub states its own; those of any other object
  // are read by name where the link is asked to.
  else if ((typed || symtab.ctx.config.functionOverride) &&
           (name.ends_with("_$fo_bdd$") || name.ends_with("_$fo_rvas$"))) {
    c->live = false;
    if (!typed)
      symtab.ctx.overrideRecords.push_back(c);
  } else if (isArm64EC(getMachineType()) && name == ".hybmp$x")
    hybmpChunks.push_back(c);
  else if (symtab.ctx.config.tailMerge && sec->NumberOfRelocations == 0 &&
           name == ".rdata" && leaderName.starts_with("??_C@"))
    // COFF sections that look like string literal sections (i.e. no
    // relocations, in .rdata, leader symbol name matches the MSVC name mangling
    // for string literals) are subject to string tail merging.
    MergeChunk::addSection(symtab.ctx, c);
  else if (name == ".rsrc" || name.starts_with(".rsrc$"))
    resourceChunks.push_back(c);
  else if (!(sec->Characteristics & llvm::COFF::IMAGE_SCN_LNK_INFO))
    chunks.push_back(c);

  return c;
}

void ObjFile::includeResourceChunks() {
  chunks.insert(chunks.end(), resourceChunks.begin(), resourceChunks.end());
}

void ObjFile::readAssociativeDefinition(COFFSymbolRef sym,
                                        uint32_t parentIndex) {
  SectionChunk *parent = sparseChunks[parentIndex];
  int32_t sectionNumber = sym.getSectionNumber();

  auto diag = [&]() {
    StringRef name = check(coffObj->getSymbolName(sym));

    StringRef parentName;
    const coff_section *parentSec = getSection(parentIndex);
    if (Expected<StringRef> e = coffObj->getSectionName(parentSec))
      parentName = *e;
    Err(symtab.ctx) << toString(this) << ": associative comdat " << name
                    << " (sec " << sectionNumber
                    << ") has invalid reference to section " << parentName
                    << " (sec " << parentIndex << ")";
  };

  if (parent == pendingComdat) {
    // This can happen if an associative comdat refers to another associative
    // comdat that appears after it (invalid per COFF spec) or to a section
    // without any symbols.
    diag();
    return;
  }

  // Check whether the parent is prevailing. If it is, so are we, and we read
  // the section; otherwise mark it as discarded.
  if (parent) {
    SectionChunk *c = readSection(sectionNumber, "");
    sparseChunks[sectionNumber] = c;
    if (c) {
      c->selection = IMAGE_COMDAT_SELECT_ASSOCIATIVE;
      parent->addAssociative(c);
    }
  } else {
    sparseChunks[sectionNumber] = nullptr;
  }
}

void ObjFile::recordPrevailingSymbolForMingw(
    COFFSymbolRef sym, DenseMap<StringRef, uint32_t> &prevailingSectionMap) {
  // For comdat symbols in executable sections, where this is the copy
  // of the section chunk we actually include instead of discarding it,
  // add the symbol to a map to allow using it for implicitly
  // associating .[px]data$<func> sections to it.
  // Use the suffix from the .text$<func> instead of the leader symbol
  // name, for cases where the names differ (i386 mangling/decorations,
  // cases where the leader is a weak symbol named .weak.func.default*).
  int32_t sectionNumber = sym.getSectionNumber();
  SectionChunk *sc = sparseChunks[sectionNumber];
  if (sc && sc->getOutputCharacteristics() & IMAGE_SCN_MEM_EXECUTE) {
    StringRef name = sc->getSectionName().split('$').second;
    prevailingSectionMap[name] = sectionNumber;
  }
}

void ObjFile::maybeAssociateSEHForMingw(
    COFFSymbolRef sym,
    const DenseMap<StringRef, uint32_t> &prevailingSectionMap) {
  StringRef name = check(coffObj->getSymbolName(sym));
  if (name.consume_front(".pdata$") || name.consume_front(".xdata$") ||
      name.consume_front(".eh_frame$")) {
    // For MinGW, treat .[px]data$<func> and .eh_frame$<func> as implicitly
    // associative to the symbol <func>.
    auto parentSym = prevailingSectionMap.find(name);
    if (parentSym != prevailingSectionMap.end())
      readAssociativeDefinition(sym, parentSym->second);
  }
}

Symbol *ObjFile::createRegular(COFFSymbolRef sym) {
  SectionChunk *sc = sparseChunks[sym.getSectionNumber()];
  // A name other than its own in a compiler's cell for an address, of an
  // object whose sites the link may read the cell for, keeps the cell: one
  // that is neither its section's nor a label, which reach it as its own does.
  if (sc && sc->sym && (typed || getMachineType() == ARM64) &&
      !sym.isSection() && sym.getStorageClass() != IMAGE_SYM_CLASS_LABEL &&
      sc->sym->getName().starts_with(".refptr."))
    sc->allocateAux().named = true;
  if (sym.isExternal() || isDefinedWeakExternal(sym)) {
    StringRef name = check(coffObj->getSymbolName(sym));
    if (sc)
      return symtab.addRegular(this, name, sym.getGeneric(), sc,
                               sym.getValue());
    // For MinGW symbols named .weak.* that point to a discarded section,
    // don't create an Undefined symbol. If nothing ever refers to the symbol,
    // everything should be fine. If something actually refers to the symbol
    // (e.g. the undefined weak alias), linking will fail due to undefined
    // references at the end.
    if (symtab.ctx.config.mingw && name.starts_with(".weak."))
      return nullptr;
    return symtab.addUndefined(name, this, false);
  }
  if (sc) {
    const coff_symbol_generic *symGen = sym.getGeneric();
    if (sym.isSection()) {
      auto *customSymGen = cloneSymbol(sym);
      customSymGen->Value = 0;
      symGen = customSymGen;
    }
    return make<DefinedRegular>(this, /*Name*/ "", /*IsCOMDAT*/ false,
                                /*IsExternal*/ false, symGen, sc);
  }
  return nullptr;
}

// Merges what bits, a symbol of file, states of the name that s is into what
// the link knows of the name. Every mention states a visibility, of which the
// more constraining holds. A definition also states whether the source marks
// it for export, which any may, and whether it is link-once and unique, which
// hold where every definition says so.
static void stateVisibility(InputFile *file, Symbol *s, uint16_t bits,
                            bool isDefinition) {
  uint16_t was = s->visibility << 8;
  uint16_t flags = (isDefinition ? bits : was) & SymbolDefinitionFlags;
  uint16_t now = isDefinition && s->definitionSeen
                     ? mergeSymbolDefinitions(was, bits)
                     : mergeSymbolVisibility(was, bits) | flags;
  s->visibility = now >> 8;
  s->definitionSeen |= isDefinition;
  // A definition whose name states an export of its own: X$so<K> or X$ap<K>
  // for an address inside X, and f@V or f@@V for a version of f.
  if (isDefinition && (bits & SymbolNamedExport))
    file->symtab.namedExports.push_back(s);
  // As on ELF, a name hidden anywhere is hidden, though that undoes a mark.
  uint16_t clash = SymbolExported | SymbolVisibilityHidden;
  if ((now & (SymbolExported | SymbolVisibilityMask)) == clash &&
      (was & (SymbolExported | SymbolVisibilityMask)) != clash)
    Warn(file->symtab.ctx)
        << file << ": " << s->getName()
        << " is marked for export in one object and hidden in another; it "
           "is not exported";
}

// Reads what sym, a symbol that s resolves, states of its name where the
// object is typed.
static void readVisibility(ObjFile *file, COFFSymbolRef sym, Symbol *s) {
  if (!file->typed || !s || (!sym.isExternal() && !sym.isWeakExternal()))
    return;
  uint16_t bits = sym.getVisibilityBits();
  if (!sym.hasValidVisibility()) {
    Err(file->symtab.ctx)
        << file << ": " << s->getName()
        << " states a visibility or an export that its symbol "
           "cannot";
    return;
  }
  // A weak external is a reference unless it states what only a definition
  // does.
  stateVisibility(file, s, bits,
                  sym.isWeakExternal() ? bits & SymbolDefinitionFlags
                                       : !sym.isUndefined());
}

// An object of another producer states no facts, so its vague entities are
// those its symbols show: each external COMDAT definition that the link may
// choose among, by a name that takes part, a function only where its address
// matters to the object.
SmallVector<Symbol *, 0> ObjFile::getAddrsigSymbols() {
  SmallVector<Symbol *, 0> listed;
  ArrayRef<uint8_t> contents;
  if (addrsigSec)
    cantFail(coffObj->getSectionContents(addrsigSec, contents));
  for (const uint8_t *cur = contents.begin(); cur != contents.end();) {
    unsigned size;
    const char *err = nullptr;
    uint64_t i = decodeULEB128(cur, &size, contents.end(), &err);
    if (err)
      Fatal(symtab.ctx) << this
                        << ": could not decode addrsig section: " << err;
    if (i >= symbols.size())
      Fatal(symtab.ctx) << this << ": invalid symbol index in addrsig section";
    listed.push_back(symbols[i]);
    cur += size;
  }
  return listed;
}

SmallVector<Symbol *, 0>
ObjFile::getListedSymbols(ArrayRef<SectionChunk *> lists) {
  SmallVector<Symbol *, 0> listed;
  for (SectionChunk *sc : lists)
    for (size_t i = 0; i + 4 <= sc->getContents().size(); i += 4)
      if (uint32_t index = read32le(sc->getContents().data() + i);
          index < symbols.size())
        listed.push_back(symbols[index]);
  return listed;
}

void ObjFile::addForeignEntities() {
  // The functions whose address the object takes, where it has a table.
  bool listsTaken = addrsigSec || (hasGuardCF() && !guardFidChunks.empty());
  SmallPtrSet<Symbol *, 8> taken;
  for (Symbol *s : getAddrsigSymbols())
    taken.insert(s);
  for (Symbol *s : getListedSymbols(guardFidChunks))
    taken.insert(s);

  // The tables list every function whose address the object takes where
  // nothing that they miss takes one: in a guarded object of cl.exe's x86-64
  // C or C++ compiler, which has no inline assembly, and in one whose
  // CodeView states that no function of it has any.
  bool states = false, inlineAsm = false;
  for (SectionChunk *c :
       listsTaken ? ArrayRef(debugChunks) : ArrayRef<SectionChunk *>()) {
    DebugSubsectionArray subsections;
    BinaryStreamReader reader(c->getSectionName() == ".debug$S"
                                  ? c->consumeDebugMagic()
                                  : ArrayRef<uint8_t>(),
                              llvm::endianness::little);
    if (Error e = reader.readArray(subsections, reader.getLength())) {
      consumeError(std::move(e));
      inlineAsm = true;
    }
    // A record that does not read is taken to hide inline assembly, so that
    // the tables vouch for nothing.
    for (const DebugSubsectionRecord &ss : subsections) {
      CVSymbolArray records = ss.kind() == DebugSubsectionKind::Symbols
                                  ? CVSymbolArray(ss.getRecordData())
                                  : CVSymbolArray();
      for (auto it = records.begin(&inlineAsm); it != records.end(); ++it) {
        states |= it->kind() == SymbolKind::S_COMPILE3;
        if (it->kind() != SymbolKind::S_FRAMEPROC)
          continue;
        Expected<FrameProcSym> frame =
            SymbolDeserializer::deserializeAs<FrameProcSym>(*it);
        if (!frame)
          consumeError(frame.takeError());
        inlineAsm |= !frame || (frame->Flags &
                                FrameProcedureOptions::HasInlineAssembly) !=
                                   FrameProcedureOptions::None;
      }
    }
  }
  if ((hasGuardCF() && getMachineType() == AMD64 &&
       (compId >> 16 == 0x104 || compId >> 16 == 0x105)) ||
      (states && !inlineAsm))
    addressTakes = taken;
  // cl /Gu lists each site that takes an address: a section's number, a
  // count, and as many offsets. One that it cuts short lists none.
  ArrayRef<uint8_t> sites;
  if (unqRlcsSec) {
    cantFail(coffObj->getSectionContents(unqRlcsSec, sites));
    addressSites.emplace();
  }
  for (size_t at = 0; addressSites && at + 8 <= sites.size();) {
    uint32_t sec = read32le(&sites[at]), n = read32le(&sites[at + 4]);
    for (at += 8; n && at + 4 <= sites.size(); --n, at += 4)
      addressSites->insert({sec, read32le(&sites[at])});
    if (n)
      addressSites.reset();
  }

  // What the object's code names, each of which it may access directly.
  SmallPtrSet<Symbol *, 16> named;
  for (Chunk *c : chunks)
    if (auto *sc = dyn_cast<SectionChunk>(c);
        sc && (sc->header->Characteristics & IMAGE_SCN_CNT_CODE))
      for (const coff_relocation &r : sc->getRelocs())
        if (r.SymbolTableIndex < symbols.size())
          named.insert(symbols[r.SymbolTableIndex]);

  for (auto [i, s] : llvm::enumerate(symbols)) {
    auto *d = dyn_cast_or_null<DefinedRegular>(s);
    if (!d || !d->isCOMDAT ||
        !(isVagueEntityName(d->getName()) || d->getName().starts_with("_ZGV")))
      continue;
    COFFSymbolRef sym = check(coffObj->getSymbol(i));
    SectionChunk *c = d->getChunk();
    if (!c || sym.isUndefined() || !sym.isExternal() ||
        c->selection == IMAGE_COMDAT_SELECT_NODUPLICATES)
      continue;
    // A thread-local variable has no address that another image could take,
    // and the object reaches its own image's instance, which the image
    // therefore keeps. Other images share it by the record that a typed
    // object states.
    uint32_t chars = c->header->Characteristics;
    if (isTlsChunk(c)) {
      stateVisibility(this, d, SymbolVisibilityProtected, false);
    } else if (chars & IMAGE_SCN_CNT_CODE) {
      if (!listsTaken || taken.count(d))
        symtab.symAux[d].function = true;
    } else {
      // A variable whose guard has a COMDAT of its own, as a guard has in
      // an object of another producer, is initialized under the guard.
      auto *guard = dyn_cast_or_null<DefinedRegular>(
          symtab.find(getSpecialName("_ZGV", d->getName())));
      int8_t init = guard && guard->isCOMDAT      ? LinkFactDynamicGuarded
                    : chars & IMAGE_SCN_MEM_WRITE ? LinkFactConstantMutable
                                                  : LinkFactConstantImmutable;
      int8_t &e = symtab.symAux[d].init;
      e = std::max(e, init);
      // Code that names the variable or its guard accesses its own image's
      // instance, which the image therefore keeps.
      if (named.count(d) || (guard && named.count(guard)))
        stateVisibility(this, d, SymbolVisibilityProtected, false);
    }
  }
}

void ObjFile::initializeSymbols() {
  uint32_t numSymbols = coffObj->getNumberOfSymbols();
  symbols.resize(numSymbols);

  SmallVector<
      std::tuple<Symbol *, const coff_aux_weak_external *, Symbol::WeakKind>, 8>
      weakAliases;
  SmallVector<Symbol *, 0> imps, weakRefs;
  std::vector<uint32_t> pendingIndexes;
  pendingIndexes.reserve(numSymbols);

  DenseMap<StringRef, uint32_t> prevailingSectionMap;
  std::vector<const coff_aux_section_definition *> comdatDefs(
      coffObj->getNumberOfSections() + 1);
  COFFLinkerContext &ctx = symtab.ctx;

  for (uint32_t i = 0; i < numSymbols; ++i) {
    COFFSymbolRef coffSym = check(coffObj->getSymbol(i));
    bool prevailingComdat;
    if (coffSym.isUndefined()) {
      symbols[i] = createUndefined(coffSym, false);
      if (symbols[i]->getName().starts_with("__imp_"))
        imps.push_back(symbols[i]);
    } else if (coffSym.isWeakExternal() &&
               coffSym.getSectionNumber() == IMAGE_SYM_UNDEFINED) {
      auto aux = coffSym.getAux<coff_aux_weak_external>();
      if (aux->TagIndex >= numSymbols) {
        Err(ctx) << this << ": weak external "
                 << check(coffObj->getSymbolName(coffSym))
                 << " has invalid symbol index " << Twine(aux->TagIndex);
        symbols[i] = createUndefined(coffSym, false);
        i += coffSym.getNumberOfAuxSymbols();
        continue;
      }
      bool overrideLazy = true;

      // On ARM64EC, external function calls emit a pair of weak-dependency
      // aliases: func to #func and #func to the func guess exit thunk
      // (instead of a single undefined func symbol, which would be emitted on
      // other targets). Allow such aliases to be overridden by lazy archive
      // symbols, just as we would for undefined symbols.
      if (isArm64EC(getMachineType()) &&
          aux->Characteristics == IMAGE_WEAK_EXTERN_ANTI_DEPENDENCY) {
        COFFSymbolRef targetSym = check(coffObj->getSymbol(aux->TagIndex));
        if (!targetSym.isAnyUndefined()) {
          // If the target is defined, it may be either a guess exit thunk or
          // the actual implementation. If it's the latter, consider the alias
          // to be part of the implementation and override potential lazy
          // archive symbols.
          StringRef targetName = check(coffObj->getSymbolName(targetSym));
          StringRef name = check(coffObj->getSymbolName(coffSym));
          std::optional<std::string> mangledName =
              getArm64ECMangledFunctionName(name);
          overrideLazy = mangledName == targetName;
        } else {
          overrideLazy = false;
        }
      }

      // Weak externals bind as link.exe binds them, except GNU as's weak
      // definition (a NOLIBRARY one whose default is defined), which binds as
      // an ELF weak definition does. An earlier strong reference drops a
      // NOLIBRARY or LIBRARY default, and an ANTI_DEPENDENCY one sets none for
      // a name an earlier file mentioned.
      Symbol *prior = symtab.find(check(coffObj->getSymbolName(coffSym)));
      auto *priorUndef = dyn_cast_or_null<Undefined>(prior);
      static const Symbol::WeakKind kinds[] = {Symbol::Alias, Symbol::NoLibrary,
                                               Symbol::Library, Symbol::Alias,
                                               Symbol::AntiDependency};
      Symbol::WeakKind kind = aux->Characteristics < std::size(kinds)
                                  ? kinds[aux->Characteristics]
                                  : Symbol::Alias;
      if (kind == Symbol::NoLibrary &&
          check(coffObj->getSymbol(aux->TagIndex)).getSectionNumber() > 0) {
        kind = Symbol::WeakDefinition;
        if (prior && prior->isLazy())
          symtab.warnWeakDefinition(prior, prior->getFile(), this);
      }
      overrideLazy &= kind != Symbol::Library;
      // A bitcode file's weak reference defers the undefined symbol.
      bool sets = !priorUndef || priorUndef->weakAlias ||
                  (kind == Symbol::NoLibrary && prior->deferUndefined) ||
                  kind == Symbol::Alias || kind == Symbol::WeakDefinition;
      if (kind == Symbol::AntiDependency)
        sets = !prior || prior->isLazy() || symtab.isEC();
      symbols[i] = createUndefined(coffSym, overrideLazy);
      if (sets)
        weakAliases.emplace_back(symbols[i], aux, kind);
      if (kind == Symbol::NoLibrary || kind == Symbol::Library)
        weakRefs.push_back(symbols[i]);
    } else if (std::optional<Symbol *> optSym =
                   createDefined(coffSym, comdatDefs, prevailingComdat)) {
      symbols[i] = *optSym;
      if (ctx.config.mingw && prevailingComdat)
        recordPrevailingSymbolForMingw(coffSym, prevailingSectionMap);
    } else {
      // createDefined() returns std::nullopt if a symbol belongs to a section
      // that was pending at the point when the symbol was read. This can happen
      // in two cases:
      // 1) section definition symbol for a comdat leader;
      // 2) symbol belongs to a comdat section associated with another section.
      // In both of these cases, we can expect the section to be resolved by
      // the time we finish visiting the remaining symbols in the symbol
      // table. So we postpone the handling of this symbol until that time.
      pendingIndexes.push_back(i);
    }
    readVisibility(this, coffSym, symbols[i]);
    i += coffSym.getNumberOfAuxSymbols();
  }

  for (uint32_t i : pendingIndexes) {
    COFFSymbolRef sym = check(coffObj->getSymbol(i));
    if (const coff_aux_section_definition *def = sym.getSectionDefinition()) {
      if (def->Selection == IMAGE_COMDAT_SELECT_ASSOCIATIVE)
        readAssociativeDefinition(sym, def->getNumber(sym.isBigObj()));
      else if (ctx.config.mingw)
        maybeAssociateSEHForMingw(sym, prevailingSectionMap);
    }
    if (sparseChunks[sym.getSectionNumber()] == pendingComdat) {
      StringRef name = check(coffObj->getSymbolName(sym));
      Log(ctx) << "comdat section " << name
               << " without leader and unassociated, discarding";
      continue;
    }
    symbols[i] = createRegular(sym);
    readVisibility(this, sym, symbols[i]);
  }

  for (auto [sym, aux, kind] : weakAliases)
    addWeakAlias(sym, symbols[aux->TagIndex], kind);

  // Weakness belongs to the reference: an object reaches X through __imp_X,
  // so one that keeps no weak reference to X refers to X strongly.
  for (Symbol *imp : imps)
    if (!is_contained(weakRefs,
                      symtab.find(imp->getName().substr(strlen("__imp_")))))
      imp->keepsNoWeakDefault = true;
}

Symbol *ObjFile::createUndefined(COFFSymbolRef sym, bool overrideLazy) {
  StringRef name = check(coffObj->getSymbolName(sym));
  Symbol *s = symtab.addUndefined(name, this, overrideLazy);
  if (!sym.isWeakExternal())
    symtab.addStrongReference(s);

  // Add an anti-dependency alias for undefined AMD64 symbols on the ARM64EC
  // target.
  if (symtab.isEC() && getMachineType() == AMD64) {
    auto u = dyn_cast<Undefined>(s);
    if (u && !u->weakAlias) {
      if (std::optional<std::string> mangledName =
              getArm64ECMangledFunctionName(name)) {
        Symbol *m = symtab.addUndefined(saver().save(*mangledName), this,
                                        /*overrideLazy=*/false);
        u->setWeakAlias(m, Symbol::AntiDependency);
      }
    }
  }
  return s;
}

const coff_aux_section_definition *
lld::coff::findSectionDef(COFFObjectFile *obj, int32_t section) {
  uint32_t numSymbols = obj->getNumberOfSymbols();
  for (uint32_t i = 0; i < numSymbols; ++i) {
    COFFSymbolRef sym = check(obj->getSymbol(i));
    if (sym.getSectionNumber() != section)
      continue;
    if (const coff_aux_section_definition *def = sym.getSectionDefinition())
      return def;
  }
  return nullptr;
}

void ObjFile::handleComdatSelection(
    COFFSymbolRef sym, COMDATType &selection, bool &prevailing,
    DefinedRegular *leader,
    const llvm::object::coff_aux_section_definition *def) {
  if (prevailing)
    return;
  // There's already an existing comdat for this symbol: `Leader`.
  // Use the comdats's selection field to determine if the new
  // symbol in `Sym` should be discarded, produce a duplicate symbol
  // error, etc.

  SectionChunk *leaderChunk = leader->getChunk();
  COMDATType leaderSelection = leaderChunk->selection;
  COFFLinkerContext &ctx = symtab.ctx;
  if (isTlsChunk(leaderChunk))
    symtab.tlsCopies.push_back({leader, this});

  assert(leader->data && "Comdat leader without SectionChunk?");
  if (isa<BitcodeFile>(leader->file)) {
    // If the leader is only a LTO symbol, we don't know e.g. its final size
    // yet, so we can't do the full strict comdat selection checking yet. An
    // exact-match copy is compared with what LTO makes of the leader.
    if (selection == IMAGE_COMDAT_SELECT_EXACT_MATCH) {
      ArrayRef<uint8_t> bytes;
      cantFail(coffObj->getSectionContents(getSection(sym), bytes));
      symtab.exactMatchCopies.push_back({leader, this, bytes});
    }
    selection = leaderSelection = IMAGE_COMDAT_SELECT_ANY;
  }

  if ((selection == IMAGE_COMDAT_SELECT_ANY &&
       leaderSelection == IMAGE_COMDAT_SELECT_LARGEST) ||
      (selection == IMAGE_COMDAT_SELECT_LARGEST &&
       leaderSelection == IMAGE_COMDAT_SELECT_ANY)) {
    // cl.exe picks "any" for vftables when building with /GR- and
    // "largest" when building with /GR. To be able to link object files
    // compiled with each flag, "any" and "largest" are merged as "largest".
    leaderSelection = selection = IMAGE_COMDAT_SELECT_LARGEST;
  }

  // GCCs __declspec(selectany) doesn't actually pick "any" but "same size as".
  // Clang on the other hand picks "any". To be able to link two object files
  // with a __declspec(selectany) declaration, one compiled with gcc and the
  // other with clang, we merge them as proper "same size as". A typed
  // object states "same size as" of a variable that has one definition, which
  // a copy of another producer then shares.
  if ((ctx.config.mingw || ctx.typedImage) &&
      ((selection == IMAGE_COMDAT_SELECT_ANY &&
        leaderSelection == IMAGE_COMDAT_SELECT_SAME_SIZE) ||
       (selection == IMAGE_COMDAT_SELECT_SAME_SIZE &&
        leaderSelection == IMAGE_COMDAT_SELECT_ANY))) {
    leaderSelection = selection = IMAGE_COMDAT_SELECT_SAME_SIZE;
  }

  // Other than that, comdat selections must match.  This is a bit more
  // strict than link.exe which allows merging "any" and "largest" if "any"
  // is the first symbol the linker sees, and it allows merging "largest"
  // with everything (!) if "largest" is the first symbol the linker sees.
  // Making this symmetric independent of which selection is seen first
  // seems better though.
  // (This behavior matches ModuleLinker::getComdatResult().)
  if (selection != leaderSelection) {
    Log(ctx) << "conflicting comdat type for " << symtab.printSymbol(leader)
             << ": " << (int)leaderSelection << " in " << leader->getFile()
             << " and " << (int)selection << " in " << this;
    symtab.reportDuplicate(leader, this);
    return;
  }

  switch (selection) {
  case IMAGE_COMDAT_SELECT_NODUPLICATES:
    symtab.reportDuplicate(leader, this);
    break;

  case IMAGE_COMDAT_SELECT_ANY:
    // Nothing to do.
    break;

  case IMAGE_COMDAT_SELECT_SAME_SIZE:
    if (leaderChunk->getSize() != getSection(sym)->SizeOfRawData) {
      if (!ctx.config.mingw && !ctx.typedImage) {
        symtab.reportDuplicate(leader, this);
      } else {
        const coff_aux_section_definition *leaderDef = nullptr;
        if (leaderChunk->file)
          leaderDef = findSectionDef(leaderChunk->file->getCOFFObj(),
                                     leaderChunk->getSectionNumber());
        if (!leaderDef || leaderDef->Length != def->Length)
          symtab.reportDuplicate(leader, this);
      }
    }
    break;

  case IMAGE_COMDAT_SELECT_EXACT_MATCH: {
    SectionChunk newChunk(this, getSection(sym));
    // link.exe only compares section contents here and doesn't complain
    // if the two comdat sections have e.g. different alignment.
    // Match that.
    if (leaderChunk->getContents() != newChunk.getContents())
      symtab.reportDuplicate(leader, this, &newChunk, sym.getValue());
    break;
  }

  case IMAGE_COMDAT_SELECT_ASSOCIATIVE:
    // createDefined() is never called for IMAGE_COMDAT_SELECT_ASSOCIATIVE.
    // (This means lld-link doesn't produce duplicate symbol errors for
    // associative comdats while link.exe does, but associate comdats
    // are never extern in practice.)
    llvm_unreachable("createDefined not called for associative comdats");

  case IMAGE_COMDAT_SELECT_LARGEST:
    if (leaderChunk->getSize() < getSection(sym)->SizeOfRawData) {
      // Replace the existing comdat symbol with the new one.
      StringRef name = check(coffObj->getSymbolName(sym));
      // FIXME: This is incorrect: With /opt:noref, the previous sections
      // make it into the final executable as well. Correct handling would
      // be to undo reading of the whole old section that's being replaced,
      // or doing one pass that determines what the final largest comdat
      // is for all IMAGE_COMDAT_SELECT_LARGEST comdats and then reading
      // only the largest one.
      replaceSymbol<DefinedRegular>(leader, this, name, /*IsCOMDAT*/ true,
                                    /*IsExternal*/ true, sym.getGeneric(),
                                    nullptr);
      prevailing = true;
    }
    break;

  case IMAGE_COMDAT_SELECT_NEWEST:
    llvm_unreachable("should have been rejected earlier");
  }
}

std::optional<Symbol *> ObjFile::createDefined(
    COFFSymbolRef sym,
    std::vector<const coff_aux_section_definition *> &comdatDefs,
    bool &prevailing) {
  prevailing = false;
  auto getName = [&]() { return check(coffObj->getSymbolName(sym)); };

  if (sym.isCommon()) {
    auto *c = make<CommonChunk>(sym);
    chunks.push_back(c);
    return symtab.addCommon(this, getName(), sym.getValue(), sym.getGeneric(),
                            c);
  }

  COFFLinkerContext &ctx = symtab.ctx;
  if (sym.isAbsolute()) {
    StringRef name = getName();

    if (name == "@feat.00")
      feat00Flags = sym.getValue();
    else if (name == "@comp.id" && (compId = sym.getValue()) == LLVMCompId)
      setTyped();
    // Skip special symbols.
    if (ignoredSymbolName(name))
      return nullptr;

    if (sym.isExternal() || isDefinedWeakExternal(sym))
      return symtab.addAbsolute(name, sym);
    return make<DefinedAbsolute>(ctx, name, sym);
  }

  int32_t sectionNumber = sym.getSectionNumber();
  if (sectionNumber == llvm::COFF::IMAGE_SYM_DEBUG)
    return nullptr;

  if (sym.isEmptySectionDeclaration()) {
    // The symbol names the section of that name another object defines,
    // which the driver binds once every object is read.
    auto *symGen = cloneSymbol(sym);
    // Ignore the Value offset of these symbols, as it may be a bitmask.
    symGen->Value = 0;
    auto *d = make<DefinedRegular>(this, /*name=*/"", /*isCOMDAT=*/false,
                                   /*isExternal=*/false, symGen);
    ctx.sectionSymbols.push_back(d);
    return d;
  }

  if (llvm::COFF::isReservedSectionNumber(sectionNumber))
    Fatal(ctx) << toString(this) << ": " << getName()
               << " should not refer to special section "
               << Twine(sectionNumber);

  if ((uint32_t)sectionNumber >= sparseChunks.size())
    Fatal(ctx) << toString(this) << ": " << getName()
               << " should not refer to non-existent section "
               << Twine(sectionNumber);

  // Comdat handling.
  // A comdat symbol consists of two symbol table entries.
  // The first symbol entry has the name of the section (e.g. .text), fixed
  // values for the other fields, and one auxiliary record.
  // The second symbol entry has the name of the comdat symbol, called the
  // "comdat leader".
  // When this function is called for the first symbol entry of a comdat,
  // it sets comdatDefs and returns std::nullopt, and when it's called for the
  // second symbol entry it reads comdatDefs and then sets it back to nullptr.

  // Handle comdat leader.
  if (const coff_aux_section_definition *def = comdatDefs[sectionNumber]) {
    comdatDefs[sectionNumber] = nullptr;
    DefinedRegular *leader;

    if (sym.isExternal()) {
      std::tie(leader, prevailing) =
          symtab.addComdat(this, getName(), sym.getGeneric());
    } else {
      leader = make<DefinedRegular>(this, /*Name*/ "", /*IsCOMDAT*/ false,
                                    /*IsExternal*/ false, sym.getGeneric());
      prevailing = true;
    }

    if (def->Selection < (int)IMAGE_COMDAT_SELECT_NODUPLICATES ||
        // Intentionally ends at IMAGE_COMDAT_SELECT_LARGEST: link.exe
        // doesn't understand IMAGE_COMDAT_SELECT_NEWEST either.
        def->Selection > (int)IMAGE_COMDAT_SELECT_LARGEST) {
      Fatal(ctx) << "unknown comdat type "
                 << std::to_string((int)def->Selection) << " for " << getName()
                 << " in " << toString(this);
    }
    COMDATType selection = (COMDATType)def->Selection;

    if (leader->isCOMDAT)
      handleComdatSelection(sym, selection, prevailing, leader, def);

    if (prevailing) {
      SectionChunk *c = readSection(sectionNumber, getName());
      sparseChunks[sectionNumber] = c;
      if (!c)
        return nullptr;
      c->sym = cast<DefinedRegular>(leader);
      c->selection = selection;
      cast<DefinedRegular>(leader)->data = &c->repl;
    } else {
      sparseChunks[sectionNumber] = nullptr;
    }
    return leader;
  }

  // Prepare to handle the comdat leader symbol by setting the section's
  // ComdatDefs pointer if we encounter a non-associative comdat.
  if (sparseChunks[sectionNumber] == pendingComdat) {
    if (const coff_aux_section_definition *def = sym.getSectionDefinition()) {
      if (def->Selection != IMAGE_COMDAT_SELECT_ASSOCIATIVE)
        comdatDefs[sectionNumber] = def;
    }
    return std::nullopt;
  }

  return createRegular(sym);
}

MachineTypes ObjFile::getMachineType() const {
  return static_cast<MachineTypes>(coffObj->getMachine());
}

ArrayRef<uint8_t> ObjFile::getDebugSection(StringRef secName) {
  if (SectionChunk *sec = SectionChunk::findByName(debugChunks, secName))
    return sec->consumeDebugMagic();
  return {};
}

// OBJ files systematically store critical information in a .debug$S stream,
// even if the TU was compiled with no debug info. At least two records are
// always there. S_OBJNAME stores a 32-bit signature, which is loaded into the
// PCHSignature member. S_COMPILE3 stores compile-time cmd-line flags. This is
// currently used to initialize the hotPatchable member.
void ObjFile::initializeFlags() {
  ArrayRef<uint8_t> data = getDebugSection(".debug$S");
  if (data.empty())
    return;

  DebugSubsectionArray subsections;

  BinaryStreamReader reader(data, llvm::endianness::little);
  ExitOnError exitOnErr;
  exitOnErr(reader.readArray(subsections, data.size()));

  for (const DebugSubsectionRecord &ss : subsections) {
    if (ss.kind() != DebugSubsectionKind::Symbols)
      continue;

    unsigned offset = 0;

    // Only parse the first two records. We are only looking for S_OBJNAME
    // and S_COMPILE3, and they usually appear at the beginning of the
    // stream.
    for (unsigned i = 0; i < 2; ++i) {
      Expected<CVSymbol> sym = readSymbolFromStream(ss.getRecordData(), offset);
      if (!sym) {
        consumeError(sym.takeError());
        return;
      }
      if (sym->kind() == SymbolKind::S_COMPILE3) {
        auto cs =
            cantFail(SymbolDeserializer::deserializeAs<Compile3Sym>(sym.get()));
        hotPatchable =
            (cs.Flags & CompileSym3Flags::HotPatch) != CompileSym3Flags::None;
      }
      if (sym->kind() == SymbolKind::S_OBJNAME) {
        auto objName = cantFail(SymbolDeserializer::deserializeAs<ObjNameSym>(
            sym.get()));
        if (objName.Signature)
          pchSignature = objName.Signature;
      }
      offset += sym->length();
    }
  }
}

// Depending on the compilation flags, OBJs can refer to external files,
// necessary to merge this OBJ into the final PDB. We currently support two
// types of external files: Precomp/PCH OBJs, when compiling with /Yc and /Yu.
// And PDB type servers, when compiling with /Zi. This function extracts these
// dependencies and makes them available as a TpiSource interface (see
// DebugTypes.h). Both cases only happen with cl.exe: clang-cl produces regular
// output even with /Yc and /Yu and with /Zi.
void ObjFile::initializeDependencies() {
  COFFLinkerContext &ctx = symtab.ctx;
  if (!ctx.config.debug)
    return;

  bool isPCH = false;

  ArrayRef<uint8_t> data = getDebugSection(".debug$P");
  if (!data.empty())
    isPCH = true;
  else
    data = getDebugSection(".debug$T");

  // symbols but no types, make a plain, empty TpiSource anyway, because it
  // simplifies adding the symbols later.
  if (data.empty()) {
    if (!debugChunks.empty())
      debugTypesObj = makeTpiSource(ctx, this);
    return;
  }

  // Get the first type record. It will indicate if this object uses a type
  // server (/Zi) or a PCH file (/Yu).
  CVTypeArray types;
  BinaryStreamReader reader(data, llvm::endianness::little);
  cantFail(reader.readArray(types, reader.getLength()));
  CVTypeArray::Iterator firstType = types.begin();
  if (firstType == types.end())
    return;

  // Remember the .debug$T or .debug$P section.
  debugTypes = data;

  // This object file is a PCH file that others will depend on.
  if (isPCH) {
    debugTypesObj = makePrecompSource(ctx, this);
    return;
  }

  // This object file was compiled with /Zi. Enqueue the PDB dependency.
  if (firstType->kind() == LF_TYPESERVER2) {
    TypeServer2Record ts = cantFail(
        TypeDeserializer::deserializeAs<TypeServer2Record>(firstType->data()));
    debugTypesObj = makeUseTypeServerSource(ctx, this, ts);
    enqueuePdbFile(ts.getName(), this);
    return;
  }

  // This object was compiled with /Yu. It uses types from another object file
  // with a matching signature.
  if (firstType->kind() == LF_PRECOMP) {
    PrecompRecord precomp = cantFail(
        TypeDeserializer::deserializeAs<PrecompRecord>(firstType->data()));
    // We're better off trusting the LF_PRECOMP signature. In some cases the
    // S_OBJNAME record doesn't contain a valid PCH signature.
    if (precomp.Signature)
      pchSignature = precomp.Signature;
    debugTypesObj = makeUsePrecompSource(ctx, this, precomp);
    // Drop the LF_PRECOMP record from the input stream.
    debugTypes = debugTypes.drop_front(firstType->RecordData.size());
    return;
  }

  // This is a plain old object file.
  debugTypesObj = makeTpiSource(ctx, this);
}

// The casing of the PDB path stamped in the OBJ can differ from the actual path
// on disk. With this, we ensure to always use lowercase as a key for the
// pdbInputFileInstances map, at least on Windows.
static std::string normalizePdbPath(StringRef path) {
#if defined(_WIN32)
  return path.lower();
#else // LINUX
  return std::string(path);
#endif
}

// If existing, return the actual PDB path on disk.
static std::optional<std::string>
findPdbPath(StringRef pdbPath, ObjFile *dependentFile, StringRef outputPath) {
  // Ensure the file exists before anything else. In some cases, if the path
  // points to a removable device, Driver::enqueuePath() would fail with an
  // error (EAGAIN, "resource unavailable try again") which we want to skip
  // silently.
  if (llvm::sys::fs::exists(pdbPath))
    return normalizePdbPath(pdbPath);

  StringRef objPath = !dependentFile->parentName.empty()
                          ? dependentFile->parentName
                          : dependentFile->getName();

  // Currently, type server PDBs are only created by MSVC cl, which only runs
  // on Windows, so we can assume type server paths are Windows style.
  StringRef pdbName = sys::path::filename(pdbPath, sys::path::Style::windows);

  // Check if the PDB is in the same folder as the OBJ.
  SmallString<128> path;
  sys::path::append(path, sys::path::parent_path(objPath), pdbName);
  if (llvm::sys::fs::exists(path))
    return normalizePdbPath(path);

  // Check if the PDB is in the output folder.
  path.clear();
  sys::path::append(path, sys::path::parent_path(outputPath), pdbName);
  if (llvm::sys::fs::exists(path))
    return normalizePdbPath(path);

  return std::nullopt;
}

PDBInputFile::PDBInputFile(COFFLinkerContext &ctx, MemoryBufferRef m)
    : InputFile(ctx.symtab, PDBKind, m) {}

PDBInputFile::~PDBInputFile() = default;

PDBInputFile *PDBInputFile::findFromRecordPath(const COFFLinkerContext &ctx,
                                               StringRef path,
                                               ObjFile *fromFile) {
  auto p = findPdbPath(path.str(), fromFile, ctx.config.outputFile);
  if (!p)
    return nullptr;
  auto it = ctx.pdbInputFileInstances.find(*p);
  if (it != ctx.pdbInputFileInstances.end())
    return it->second;
  return nullptr;
}

void PDBInputFile::parse() {
  symtab.ctx.pdbInputFileInstances[mb.getBufferIdentifier().str()] = this;

  std::unique_ptr<pdb::IPDBSession> thisSession;
  Error E = pdb::NativeSession::createFromPdb(
      MemoryBuffer::getMemBuffer(mb, false), thisSession);
  if (E) {
    loadErrorStr.emplace(toString(std::move(E)));
    return; // fail silently at this point - the error will be handled later,
            // when merging the debug type stream
  }

  session.reset(static_cast<pdb::NativeSession *>(thisSession.release()));

  pdb::PDBFile &pdbFile = session->getPDBFile();
  auto expectedInfo = pdbFile.getPDBInfoStream();
  // All PDB Files should have an Info stream.
  if (!expectedInfo) {
    loadErrorStr.emplace(toString(expectedInfo.takeError()));
    return;
  }
  debugTypesObj = makeTypeServerSource(symtab.ctx, this);
}

// Used only for DWARF debug info, which is not common (except in MinGW
// environments). This returns an optional pair of file name and line
// number for where the variable was defined.
std::optional<std::pair<StringRef, uint32_t>>
ObjFile::getVariableLocation(StringRef var) {
  if (!dwarf) {
    dwarf = make<DWARFCache>(DWARFContext::create(*getCOFFObj()));
    if (!dwarf)
      return std::nullopt;
  }
  if (symtab.machine == I386)
    var.consume_front("_");
  std::optional<std::pair<std::string, unsigned>> ret =
      dwarf->getVariableLoc(var);
  if (!ret)
    return std::nullopt;
  return std::make_pair(saver().save(ret->first), ret->second);
}

// Used only for DWARF debug info, which is not common (except in MinGW
// environments).
std::optional<DILineInfo> ObjFile::getDILineInfo(uint32_t offset,
                                                 uint32_t sectionIndex) {
  if (!dwarf) {
    dwarf = make<DWARFCache>(DWARFContext::create(*getCOFFObj()));
    if (!dwarf)
      return std::nullopt;
  }

  return dwarf->getDILineInfo(offset, sectionIndex);
}

void ObjFile::enqueuePdbFile(StringRef path, ObjFile *fromFile) {
  auto p = findPdbPath(path.str(), fromFile, symtab.ctx.config.outputFile);
  if (!p)
    return;
  auto it = symtab.ctx.pdbInputFileInstances.emplace(*p, nullptr);
  if (!it.second)
    return; // already scheduled for load
  symtab.ctx.driver.enqueuePDB(*p);
}

ImportFile::ImportFile(COFFLinkerContext &ctx, MemoryBufferRef m)
    : InputFile(ctx.getSymtab(getMachineType(m)), ImportKind, m),
      live(!ctx.config.doGC), referenced(!ctx.config.doGC) {}

MachineTypes ImportFile::getMachineType(MemoryBufferRef m) {
  uint16_t machine =
      reinterpret_cast<const coff_import_header *>(m.getBufferStart())->Machine;
  return MachineTypes(machine);
}

bool ImportFile::isSameImport(const ImportFile *other) const {
  if (!externalName.empty())
    return other->externalName == externalName;
  return hdr->OrdinalHint == other->hdr->OrdinalHint;
}

ImportThunkChunk *ImportFile::makeImportThunk() {
  switch (hdr->Machine) {
  case AMD64:
    return make<ImportThunkChunkX64>(symtab.ctx, impSym);
  case I386:
    return make<ImportThunkChunkX86>(symtab.ctx, impSym);
  case ARM64:
    return make<ImportThunkChunkARM64>(symtab.ctx, impSym, ARM64);
  case ARMNT:
    return make<ImportThunkChunkARM>(symtab.ctx, impSym);
  }
  llvm_unreachable("unknown machine type");
}

const COFFLinkImage::Entity *ImportFile::getKept(StringRef name) const {
  const COFFLinkImage::Entity *e = image ? image->kept.lookup(name) : nullptr;
  return e && !(e->Flags & LinkImageEntityOverride) ? e : nullptr;
}

// The loader looks for an import in the DLL its name gives, and fails the
// image where it finds none. So the image's own fill binds what a DLL imports
// from the executable that loads it, whatever that is called: an import with
// no DLL's name, one whose library says it is an executable's, or with no
// such statement one of a file named as one.
bool ImportFile::isHost() const {
  return symtab.ctx.config.dll && (!image || (image->by == LoadedImage::Unstated
                                                  ? image->key.ends_with(".exe")
                                                  : image->stated.Executable));
}

WordWriter ImportFile::getWriter() const {
  if (weak || isHost())
    return WordWriter::Fill;
  return image && image->delayed ? WordWriter::Delay : WordWriter::Loader;
}

// For a typed object's reference, a definition in the link beats an import
// library's pointer, as an executable's definition beats a shared object's
// on ELF, but for a vague entity that the DLL's instance may stand for: not
// one of a DLL that loads at its first call, whose data nothing binds then
// and which binding would load as the image starts, nor of one that
// -ignore-offers names. No other image's definition is that of a hidden or
// protected symbol, so a weak reference to one that the link does not
// define keeps its default.
bool ImportFile::yieldsToDefinition(Symbol *imp) const {
  if (!imp || !imp->isUsedInTypedObj || symtab.isEC())
    return false;
  Symbol *x = symtab.find(imp->getName().substr(strlen("__imp_")));
  if (!x)
    return false;
  // The instance of a vague entity that the DLL states it keeps may stand
  // for the image's own, and in a DLL the default that its definition
  // replaces stands for the program's choice, which that definition is only
  // offered as, unless it is hidden or protected and so the DLL's alone.
  uint16_t visibility = getSymbolVisibility(x->visibility << 8);
  if ((image && !image->delayed && !image->ignored && getKept(x->getName()) &&
       getScope(symtab, x) == Scope::Preemptible) ||
      (symtab.ctx.config.dll && symtab.getAux(x).replacement &&
       visibility != SymbolVisibilityHidden &&
       visibility != SymbolVisibilityProtected))
    return false;
  auto *u = dyn_cast<Undefined>(x);
  return isa_and_nonnull<DefinedRegular>(u ? u->getDefinedWeakAlias() : x) ||
         (visibility != SymbolVisibilityDefault && !isa<DefinedImportData>(x));
}

void ImportFile::parse() {
  const auto *hdr =
      reinterpret_cast<const coff_import_header *>(mb.getBufferStart());

  // Check if the total size is valid.
  if (mb.getBufferSize() < sizeof(*hdr) ||
      mb.getBufferSize() != sizeof(*hdr) + hdr->SizeOfData)
    Fatal(symtab.ctx) << "broken import library";

  // Read names and create an __imp_ symbol.
  StringRef buf = mb.getBuffer().substr(sizeof(*hdr));
  auto split = buf.split('\0');
  buf = split.second;
  StringRef name;
  if (isArm64EC(hdr->Machine)) {
    if (std::optional<std::string> demangledName =
            getArm64ECDemangledFunctionName(split.first))
      name = saver().save(*demangledName);
  }
  if (name.empty())
    name = saver().save(split.first);
  StringRef impName = saver().save("__imp_" + name);
  dllName = buf.split('\0').first;
  StringRef extName;
  switch (hdr->getNameType()) {
  case IMPORT_ORDINAL:
    extName = "";
    break;
  case IMPORT_NAME:
    extName = name;
    break;
  case IMPORT_NAME_NOPREFIX:
    extName = ltrim1(name, "?@_");
    break;
  case IMPORT_NAME_UNDECORATE:
    extName = ltrim1(name, "?@_");
    extName = extName.substr(0, extName.find('@'));
    break;
  case IMPORT_NAME_EXPORTAS:
    extName = buf.substr(dllName.size() + 1).split('\0').first;
    break;
  }

  this->hdr = hdr;
  externalName = extName;

  if (!dllName.empty())
    image = &symtab.ctx.getImage(dllName);

  // The reference that loaded the import binds to the definition instead.
  if (Symbol *imp = symtab.find(impName); yieldsToDefinition(imp)) {
    if (imp->isLazy())
      replaceSymbol<Undefined>(imp, impName);
    live = false;
    return;
  }

  bool isCode = hdr->getType() == llvm::COFF::IMPORT_CODE;

  if (!symtab.isEC()) {
    impSym = symtab.addImportData(impName, this, location);
  } else {
    // In addition to the regular IAT, ARM64EC also contains an auxiliary IAT,
    // which holds addresses that are guaranteed to be callable directly from
    // ARM64 code. Function symbol naming is swapped: __imp_ symbols refer to
    // the auxiliary IAT, while __imp_aux_ symbols refer to the regular IAT. For
    // data imports, the naming is reversed.
    StringRef auxImpName = saver().save("__imp_aux_" + name);
    if (isCode) {
      impSym = symtab.addImportData(auxImpName, this, location);
      impECSym = symtab.addImportData(impName, this, auxLocation);
    } else {
      impSym = symtab.addImportData(impName, this, location);
      impECSym = symtab.addImportData(auxImpName, this, auxLocation);
    }
    if (!impECSym)
      return;

    StringRef auxImpCopyName = saver().save("__auximpcopy_" + name);
    auxImpCopySym = symtab.addImportData(auxImpCopyName, this, auxCopyLocation);
    if (!auxImpCopySym)
      return;
  }
  // If this was a duplicate, we logged an error but may continue;
  // in this case, impSym is nullptr.
  if (!impSym)
    return;

  // An import that only weak references name, one of them a typed object's,
  // is bound by the image as it starts, which leaves it null where its
  // provider lacks it, unless a strong reference names it too.
  Symbol *own = symtab.find(name);
  auto *x = dyn_cast_or_null<Undefined>(own);
  weak = x && x->weakAlias && x->isUsedInTypedObj &&
         !impSym->keepsNoWeakDefault &&
         (x->weakKind == Symbol::NoLibrary || x->weakKind == Symbol::Library);

  if (hdr->getType() == llvm::COFF::IMPORT_CONST)
    static_cast<void>(symtab.addImportData(name, this, location));

  // If type is function, we need to create a thunk which jump to an
  // address pointed by the __imp_ symbol. (This allows you to call
  // DLL functions just like regular non-DLL functions.) A vague function
  // that the image defines too keeps its name: only what takes its address
  // reaches the DLL's.
  if (isCode && !(isa_and_nonnull<DefinedRegular>(own) &&
                  getScope(symtab, own) == Scope::Preemptible)) {
    // A DLL's replacement of a default keeps the name, and its calls reach
    // the program's choice through a stub of none.
    if (!symtab.isEC() && symtab.getAux(own).replacement) {
      thunkSym =
          make<DefinedImportThunk>(symtab.ctx, name, impSym, makeImportThunk());
    } else if (!symtab.isEC()) {
      thunkSym = symtab.addImportThunk(name, impSym, makeImportThunk());
    } else {
      thunkSym = symtab.addImportThunk(
          name, impSym, make<ImportThunkChunkX64>(symtab.ctx, impSym));

      if (std::optional<std::string> mangledName =
              getArm64ECMangledFunctionName(name)) {
        StringRef auxThunkName = saver().save(*mangledName);
        auxThunkSym = symtab.addImportThunk(
            auxThunkName, impECSym,
            make<ImportThunkChunkARM64>(symtab.ctx, impECSym, ARM64EC));
      }

      StringRef impChkName = saver().save("__impchk_" + name);
      impchkThunk = make<ImportThunkChunkARM64EC>(this);
      impchkThunk->sym = symtab.addImportThunk(impChkName, impSym, impchkThunk);
      symtab.ctx.driver.pullArm64ECIcallHelper();
    }
  }
}

BitcodeFile::BitcodeFile(SymbolTable &symtab, MemoryBufferRef mb,
                         std::unique_ptr<lto::InputFile> &o, bool lazy)
    : InputFile(symtab, BitcodeKind, mb, lazy) {
  obj.swap(o);
}

BitcodeFile *BitcodeFile::create(COFFLinkerContext &ctx, MemoryBufferRef mb,
                                 StringRef archiveName,
                                 uint64_t offsetInArchive, bool lazy) {
  std::string path = mb.getBufferIdentifier().str();
  if (ctx.config.thinLTOIndexOnly)
    path = replaceThinLTOSuffix(mb.getBufferIdentifier(),
                                ctx.config.thinLTOObjectSuffixReplace.first,
                                ctx.config.thinLTOObjectSuffixReplace.second);

  // ThinLTO assumes that all MemoryBufferRefs given to it have a unique
  // name. If two archives define two members with the same name, this
  // causes a collision which result in only one of the objects being taken
  // into consideration at LTO time (which very likely causes undefined
  // symbols later in the link stage). So we append file offset to make
  // filename unique.
  MemoryBufferRef mbref(mb.getBuffer(),
                        saver().save(archiveName.empty()
                                         ? path
                                         : archiveName +
                                               sys::path::filename(path) +
                                               utostr(offsetInArchive)));

  std::unique_ptr<lto::InputFile> obj = check(lto::InputFile::create(mbref));
  obj->setArchivePathAndName(archiveName, mb.getBufferIdentifier());
  return make<BitcodeFile>(ctx.getSymtab(getMachineType(obj.get())), mb, obj,
                           lazy);
}

BitcodeFile::~BitcodeFile() = default;

void BitcodeFile::parse() {
  llvm::StringSaver &saver = lld::saver();
  if (Triple(obj->getTargetTriple()).isWindowsItaniumOrNTPOSIXEnvironment())
    setTyped();

  std::vector<std::pair<Symbol *, bool>> comdat(obj->getComdatTable().size());
  for (size_t i = 0; i != obj->getComdatTable().size(); ++i)
    // FIXME: Check nodeduplicate
    comdat[i] =
        symtab.addComdat(this, saver.save(obj->getComdatTable()[i].first));
  for (const lto::InputFile::Symbol &objSym : obj->symbols()) {
    StringRef symName = saver.save(objSym.getName());
    int comdatIndex = objSym.getComdatIndex();
    Symbol *sym;
    SectionChunk *fakeSC = nullptr;
    if (objSym.isExecutable())
      fakeSC = &symtab.ctx.ltoTextSectionChunk.chunk;
    else
      fakeSC = &symtab.ctx.ltoDataSectionChunk.chunk;
    if (objSym.isUndefined()) {
      sym = symtab.addUndefined(symName, this, false);
      if (objSym.isWeak())
        sym->deferUndefined = true;
      else
        symtab.addStrongReference(sym);
      // If one LTO object file references (i.e. has an undefined reference to)
      // a symbol with an __imp_ prefix, the LTO compilation itself sees it
      // as unprefixed but with a dllimport attribute instead, and doesn't
      // understand the relation to a concrete IR symbol with the __imp_ prefix.
      //
      // For such cases, mark the symbol as used in a regular object (i.e. the
      // symbol must be retained) so that the linker can associate the
      // references in the end. If the symbol is defined in an import library
      // or in a regular object file, this has no effect, but if it is defined
      // in another LTO object file, this makes sure it is kept, to fulfill
      // the reference when linking the output of the LTO compilation.
      if (symName.starts_with("__imp_"))
        sym->isUsedInRegularObj = true;
    } else if (objSym.isCommon()) {
      sym = symtab.addCommon(this, symName, objSym.getCommonSize());
    } else if (objSym.isWeak() && objSym.isIndirect()) {
      // Weak external, whose alias is set once every symbol is read.
      sym = symtab.addUndefined(symName, this, true);
    } else if (comdatIndex != -1) {
      if (symName == obj->getComdatTable()[comdatIndex].first) {
        sym = comdat[comdatIndex].first;
        if (cast<DefinedRegular>(sym)->data == nullptr)
          cast<DefinedRegular>(sym)->data = &fakeSC->repl;
      } else if (comdat[comdatIndex].second) {
        sym = symtab.addRegular(this, symName, nullptr, fakeSC);
      } else {
        sym = symtab.addUndefined(symName, this, false);
      }
    } else {
      sym =
          symtab.addRegular(this, symName, nullptr, fakeSC, 0, objSym.isWeak());
    }
    symbols.push_back(sym);
    callbacks |=
        !objSym.isUndefined() && objSym.getSectionName().starts_with(".CRT$XL");
    // Bitcode states of a name what the object made of it will.
    if (typed)
      stateVisibility(this, sym, objSym.getCOFFVisibilityBits(),
                      !objSym.isUndefined());
    if (objSym.isUsed())
      symtab.ctx.config.gcroot.push_back(sym);
  }

  // A weak external is bound once every symbol is read. A weak declaration
  // that names its alternate is a weak reference to it. An alias to a symbol
  // the table lists is a weak external, which LTO does not link: the link
  // binds it, and the references to it, to its target, which the object that
  // LTO generates defines. An alias to a local symbol, which the table does
  // not list, is a weak definition.
  for (auto [objSym, sym] : llvm::zip(obj->symbols(), symbols)) {
    if (!objSym.isWeak())
      continue;
    StringRef alt = objSym.getCOFFWeakExternalFallback();
    if (objSym.isUndefined() && !alt.empty()) {
      Symbol *alias = symtab.addUndefined(alt, this, false);
      if (auto *u = dyn_cast<Undefined>(sym))
        u->setWeakAlias(alias);
      alias->isUsedInRegularObj = true;
    } else if (!objSym.isIndirect()) {
      continue;
    } else if (Symbol *alias = symtab.find(alt)) {
      addWeakAlias(sym, alias);
      sym->isUsedInRegularObj = alias->isUsedInRegularObj = true;
    } else if (isa<Undefined>(sym)) {
      symtab.addRegular(this, sym->getName(), nullptr,
                        objSym.isExecutable()
                            ? &symtab.ctx.ltoTextSectionChunk.chunk
                            : &symtab.ctx.ltoDataSectionChunk.chunk,
                        0, true);
    }
  }
  directives = saver.save(obj->getCOFFLinkerOpts());

  // A link fact names a symbol by its index among all the symbols of the
  // bitcode, of which obj->symbols() holds the ones that take part in the
  // link.
  std::vector<Symbol *> named;
  for (int i : obj->getCOFFLinkFactSymbols())
    named.push_back(i < 0 ? nullptr : symbols[i]);
  if (Error e = readLinkFacts(obj->getCOFFLinkFacts(), named))
    Err(symtab.ctx) << this << ": link facts: " << std::move(e);
}

void BitcodeFile::parseLazy() {
  // The names may be in a symbol table that obj builds, which LTO frees with
  // obj, so the table keeps copies, as parse() does.
  for (const lto::InputFile::Symbol &sym : obj->symbols())
    if (!sym.isUndefined()) {
      symtab.addLazyObject(this, saver().save(sym.getName()));
      if (!lazy)
        return;
    }
}

MachineTypes BitcodeFile::getMachineType(const llvm::lto::InputFile *obj) {
  Triple t(obj->getTargetTriple());
  switch (t.getArch()) {
  case Triple::x86_64:
    return AMD64;
  case Triple::x86:
    return I386;
  case Triple::arm:
  case Triple::thumb:
    return ARMNT;
  case Triple::aarch64:
    return t.isWindowsArm64EC() ? ARM64EC : ARM64;
  default:
    return IMAGE_FILE_MACHINE_UNKNOWN;
  }
}

std::string lld::coff::replaceThinLTOSuffix(StringRef path, StringRef suffix,
                                            StringRef repl) {
  if (path.consume_back(suffix))
    return (path + repl).str();
  return std::string(path);
}

static bool isRVACode(COFFObjectFile *coffObj, uint64_t rva, InputFile *file) {
  for (size_t i = 1, e = coffObj->getNumberOfSections(); i <= e; i++) {
    const coff_section *sec = CHECK(coffObj->getSection(i), file);
    if (rva >= sec->VirtualAddress &&
        rva <= sec->VirtualAddress + sec->VirtualSize) {
      return (sec->Characteristics & COFF::IMAGE_SCN_CNT_CODE) != 0;
    }
  }
  return false;
}

void DLLFile::parse() {
  if (!coffObj->getPE32Header() && !coffObj->getPE32PlusHeader()) {
    Err(symtab.ctx) << toString(this) << " is not a PE-COFF executable";
    return;
  }

  for (const auto &exp : coffObj->export_directories()) {
    StringRef dllName, symbolName;
    uint32_t exportRVA;
    checkError(exp.getDllName(dllName));
    checkError(exp.getSymbolName(symbolName));
    checkError(exp.getExportRVA(exportRVA));

    if (symbolName.empty())
      continue;

    bool code = isRVACode(coffObj.get(), exportRVA, this);

    Symbol *s = make<Symbol>();
    s->dllName = dllName;
    s->symbolName = symbolName;
    s->importType = code ? ImportType::IMPORT_CODE : ImportType::IMPORT_DATA;
    s->nameType = ImportNameType::IMPORT_NAME;

    if (coffObj->getMachine() == I386) {
      s->symbolName = symbolName = saver().save("_" + symbolName);
      s->nameType = ImportNameType::IMPORT_NAME_NOPREFIX;
    }

    StringRef impName = saver().save("__imp_" + symbolName);
    symtab.addLazyDLLSymbol(this, s, impName);
    if (code)
      symtab.addLazyDLLSymbol(this, s, symbolName);
    if (symtab.isEC()) {
      StringRef impAuxName = saver().save("__imp_aux_" + symbolName);
      symtab.addLazyDLLSymbol(this, s, impAuxName);

      if (code) {
        std::optional<std::string> mangledName =
            getArm64ECMangledFunctionName(symbolName);
        if (mangledName)
          symtab.addLazyDLLSymbol(this, s, *mangledName);
      }
    }
  }
}

MachineTypes DLLFile::getMachineType() const {
  auto machine = static_cast<MachineTypes>(coffObj->getMachine());
  return machine == ARM64X ? ARM64 : machine;
}

ImportFile *ImportFile::create(COFFLinkerContext &ctx, MachineTypes machine,
                               StringRef name, StringRef dll, ImportType type,
                               ImportNameType nameType, StringRef exportAs,
                               uint16_t hint) {
  // +2 for NULs, and the name to import by and its NUL.
  size_t impSize = dll.size() + name.size() + 2 +
                   (exportAs.empty() ? 0 : exportAs.size() + 1);
  size_t size = sizeof(coff_import_header) + impSize;
  char *buf = bAlloc().Allocate<char>(size);
  memset(buf, 0, size);
  auto *imp = reinterpret_cast<coff_import_header *>(buf);
  imp->Sig2 = 0xFFFF;
  imp->Machine = static_cast<uint16_t>(machine);
  imp->SizeOfData = impSize;
  imp->OrdinalHint = hint;
  imp->TypeInfo = (nameType << 2) | type;

  // Write symbol name and DLL name.
  char *p = buf + sizeof(*imp);
  memcpy(p, name.data(), name.size());
  p += name.size() + 1;
  memcpy(p, dll.data(), dll.size());
  if (!exportAs.empty())
    memcpy(p + dll.size() + 1, exportAs.data(), exportAs.size());
  return make<ImportFile>(ctx, MemoryBufferRef(StringRef(buf, size), dll));
}

void DLLFile::makeImport(DLLFile::Symbol *s) {
  if (seen.insert(s->symbolName).second)
    symtab.ctx.driver.addFile(
        ImportFile::create(symtab.ctx, getMachineType(), s->symbolName,
                           s->dllName, s->importType, s->nameType));
}
