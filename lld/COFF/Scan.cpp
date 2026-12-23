//===- Scan.cpp -----------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The one walk over relocations. A relocation's type says what kind of site
// it is, the binding of its symbol says whether the link knows what the site
// needs, and the two give the site's mode, its target and what the image
// must hold for it. Every later stage reads those and no relocation table.
//
//===----------------------------------------------------------------------===//

#include "Binding.h"
#include "COFFLinkerContext.h"
#include "DLL.h"
#include "InputFiles.h"
#include "MarkLive.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "Target.h"
#include "lld/Common/BranchToBranch.h"
#include "lld/Common/Memory.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/Parallel.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/TimeProfiler.h"

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace lld;
using namespace lld::coff;

namespace {
// A kind of site as its type states it; and the use or the load of a place
// that a thread-local's record states.
using Kind = RelocSite;
constexpr unsigned OffsetSite = unsigned(Kind::None) + 1,
                   OffsetWordSite = OffsetSite + 1;

template <typename... K> constexpr uint32_t in(K... k) {
  return ((uint32_t(1) << unsigned(k)) | ...);
}

// Who provides the value, a bit each.
namespace By {
enum : uint16_t {
  Here = 1,
  Const = 2,
  Writer = 4,
  DelayStub = 8,
  Known = Here | Const,
  Late = Writer | DelayStub
};
} // namespace By

// What the site then names: what it named, the definition, the cell, the
// stub, or the variable or guard whose place a record's word states.
enum class Reach : uint8_t { Sym, Here, Cell, Stub, Recorded };

// What a row may ask of a site besides its kind and provider.
namespace Fact {
enum : uint16_t {
  Typed = 1,     // its object states its sites
  Import = 2,    // it names an import's own entry
  Code = 4,      // it is in code
  HasStub = 8,   // the provider has a stub
  Unbound = 16,  // nothing binds its word
  Indexed = 32,  // only stated sites read the register it loads
  OnThread = 64, // its object states the thread pointer's register there
  Away = 128,    // another image provides its definition's address
  Added = 256,   // its field adds to what it names
  Delayed = 512, // the loading of a DLL gives its definition's words
  // Its object, of another producer, states nothing to show that it does not
  // take the address of a function that another image or the fill gives, in
  // an x86-64 REL32 in code that is no branch, or in any other field, which
  // has no room for a load of the address; or it accesses the function's
  // bytes, in an x86-64 REL32_1 to _5, which an immediate follows.
  Takes = 1024,
  Holds = 2048,
  Reads = 8192,
  // Its object, under -ignore-function-address-equality, takes the address
  // of an imported function's stub, or of the image's own definition of the
  // name.
  Stubbed = 4096
};
} // namespace Fact

// For a site of one of sites, provided by who, with all of needs and none of
// lacks: its mode, what it reaches, what the image holds for it beyond that,
// a diagnostic with the formatv fields {0} its place, {1} its symbol, {2} the
// provider, {3} its object, {4} its pointer in assembly, {5} its section and
// {6} the file that names its object to -ignore-function-address-equality,
// and whether the image holds the cell that its start-up adjusts it from.
struct Outcome {
  uint32_t sites;
  uint16_t who;
  Mode mode;
  Reach to;
  uint8_t demand;
  uint16_t needs = 0, lacks = 0;
  const char *report = nullptr;
  bool warns = false;
  bool adjusts = false;
};
} // namespace

// The sites compiled to read through a pointer, those that wait for a DLL's
// loading, and those that need the body or only the contents.
static constexpr uint32_t throughSites = in(Kind::Load, Kind::Read, Kind::Call,
                                            Kind::Jump, Kind::Test, Kind::Use),
                          waitingSites =
                              in(Kind::Address, Kind::Load, Kind::Page),
                          bodySites = in(Kind::Call, Kind::Jump, Kind::Branch,
                                         Kind::CallField, Kind::Opaque),
                          valueSites = in(Kind::Field, Kind::Base, Kind::None);

static constexpr char
    loadAdded[] = "{0} reaches {1}, which another image provides, through a "
                  "pointer that the link adds a load of; declare it "
                  "dllimport, or in assembly use __imp_{1}",
    localCode[] = "{3}: {1} is provided by {2}, but was compiled as local; "
                  "mark it dllimport, or compile with "
                  "-fno-direct-access-external-data; in assembly, use "
                  "__imp_{1}",
    localData[] = "{3}: {1} is provided by {2}, but needs a runtime pseudo "
                  "relocation; declare it dllimport, or refer to __imp_{1}",
    localEntity[] = "{3}: {1} is provided by {2}, but is referenced as if it "
                    "were local; recompile, or give it hidden visibility",
    takesAddress[] = "{0} may take the address of {1}, which {2} provides, "
                     "and its object states nothing that shows it does not; "
                     "declare {1} dllimport, or in assembly use __imp_{1}, or "
                     "give the object this image's address of {1}, which "
                     "does not compare equal to the function's, with "
                     "-ignore-function-address-equality:{6}",
    holdsAddress[] = "{0} holds the address of {1}, which {2} provides, in a "
                     "field with no room for a load of it: it holds this "
                     "image's address of {1}, which does not compare equal to "
                     "the function's",
    readsCode[] = "{0} accesses the bytes of {1}, which {2} provides, in a "
                  "memory operand with an immediate: it accesses this "
                  "image's code for {1}, not the function's",
    noAddress[] = "{0} needs an address for {1}, which {2} provides and this "
                  "image has none of; call it, or use __imp_{1}, in assembly "
                  "{4}",
    stubInCode[] = "{0} holds the address of {1}, imported from {2}, in a "
                   "section of code, where no word is bound: it holds the "
                   "address of this image's stub, which does not compare "
                   "equal to the function's",
    wordInCode[] = "{0} holds the address of {1}, imported from {2}, which "
                   "the loader writes only in a whole word of data",
    noBase[] = "{0}: the site has no form for an image whose thread-locals "
               "are not a wide DLL's",
    noModel[] = "{0} in an object that does not state the owned thread-local "
                "model",
    untypedBase[] = "{3}: IMAGE_REL_LLVM_TLS_BASE relocation in {5} of an "
                    "object that LLVM did not make for Windows Itanium or "
                    "NT-POSIX",
    noOffset[] = "{0} reaches {1}, a thread-local of the image, whose place "
                 "the link does not know and which has no record that gives "
                 "it, or whose offset from the thread pointer the site cannot "
                 "hold";

// What the link makes of each kind of site, for each provider, in the order
// of preference: a site takes the first row whose facts it has and whose
// form fits it, and one that no row serves stays as compiled.
static constexpr uint8_t taken = Demand::Read | Demand::AddressTaken,
                         formed = bit(Mode::Direct) | bit(Mode::Indirect) |
                                  bit(Mode::Const) | bit(Mode::Dead);
// clang-format off
// sites, who, mode, to, demand, needs, lacks, report, warns, adjusts
static constexpr Outcome outcomes[] = {
  {in(Kind::Opaque), 0xffff, Mode::Apply, Reach::Sym, 0, Fact::Takes, 0, takesAddress},
  {in(Kind::Opaque), By::Known, Mode::Apply, Reach::Here, 0, Fact::Holds, 0, holdsAddress, true},
  {in(Kind::Opaque), By::Late, Mode::Apply, Reach::Stub, Demand::Cell, Fact::Holds, 0, holdsAddress, true},
  {in(Kind::Opaque), By::Known, Mode::Apply, Reach::Here, 0, Fact::Reads, 0, readsCode, true},
  {in(Kind::Opaque), By::Late, Mode::Apply, Reach::Stub, Demand::Cell, Fact::Reads, 0, readsCode, true},
  {in(Kind::Address, Kind::Word), By::Late, Mode::Apply, Reach::Stub, 0, Fact::HasStub | Fact::Stubbed, Fact::Away},
  {in(Kind::Address, Kind::Word), By::Late, Mode::Apply, Reach::Here, 0, Fact::Stubbed},
  {in(Kind::Address, Kind::Load, Kind::Call, Kind::Jump), By::Here, Mode::Direct, Reach::Here, 0},
  {in(Kind::Use), By::Here, Mode::Direct, Reach::Here, 0, 0, Fact::Delayed},
  {in(Kind::Read), By::Here, Mode::Dead, Reach::Here, 0, 0, Fact::Delayed},
  {in(Kind::Load, Kind::Read, Kind::Call, Kind::Jump, Kind::Use), By::Const, Mode::Const, Reach::Here, 0},
  {in(Kind::Field, Kind::Word, Kind::Address, Kind::Branch, Kind::CallField, Kind::Opaque, Kind::None), By::Known, Mode::Apply, Reach::Here, 0},
  {in(Kind::Load, Kind::Call, Kind::Jump), By::Known, Mode::Apply, Reach::Sym, Demand::Read},
  {in(Kind::Field), By::Late, Mode::Indirect, Reach::Cell, Demand::Read, 0, 0, loadAdded, true},
  {in(Kind::Address), By::Late, Mode::Indirect, Reach::Cell, taken},
  {in(Kind::Field, Kind::Address, Kind::Opaque), By::Late, Mode::Apply, Reach::Sym, 0, Fact::Away, Fact::Typed, localData},
  {in(Kind::Field, Kind::Address), By::Late, Mode::Apply, Reach::Sym, 0, Fact::Import, Fact::Typed, nullptr, false, true},
  {in(Kind::Field, Kind::Address), By::Late, Mode::Apply, Reach::Sym, 0, Fact::Away, 0, localEntity},
  {in(Kind::Field, Kind::Address), By::Late, Mode::Apply, Reach::Sym, 0, Fact::Import | Fact::Code, 0, localCode},
  {in(Kind::Field, Kind::Address), By::Late, Mode::Apply, Reach::Sym, 0, Fact::Import, 0, localData},
  {in(Kind::Field, Kind::Address), By::Late, Mode::Apply, Reach::Sym, 0, 0, 0, noAddress},
  {in(Kind::Word), By::Late, Mode::Apply, Reach::Stub, 0, Fact::HasStub | Fact::Code, 0, stubInCode, true},
  {in(Kind::Word), By::Late, Mode::Apply, Reach::Stub, 0, Fact::HasStub | Fact::Unbound},
  {in(Kind::Word), By::Late, Mode::Apply, Reach::Cell, 0, Fact::Code, 0, wordInCode},
  {in(Kind::Word), By::Late, Mode::Word, Reach::Cell, 0},
  {in(Kind::Use), By::DelayStub, Mode::Direct, Reach::Stub, 0},
  {in(Kind::Load), By::Late, Mode::Apply, Reach::Cell, taken},
  {in(Kind::Call, Kind::Jump), By::Late, Mode::Apply, Reach::Cell, Demand::Read},
  {in(Kind::Read, Kind::Test, Kind::Use), By::Late, Mode::Apply, Reach::Cell, 0},
  {in(Kind::Branch), By::Writer, Mode::Apply, Reach::Sym, 0, Fact::Typed | Fact::Added, 0, noAddress},
  {in(Kind::Branch, Kind::CallField), By::Late, Mode::Apply, Reach::Stub, 0},
  {in(Kind::Opaque), By::Late, Mode::Apply, Reach::Stub, Demand::Cell},
  {in(OffsetWordSite), By::Here, Mode::Dead, Reach::Recorded, 0, Fact::Indexed},
  {in(OffsetSite, OffsetWordSite), By::Here, Mode::Const, Reach::Recorded, 0},
  {in(OffsetWordSite), By::Writer, Mode::Indirect, Reach::Recorded, Demand::Read, Fact::Indexed},
  {in(OffsetSite), By::Writer, Mode::Direct, Reach::Recorded, 0, Fact::OnThread},
  {in(OffsetSite), By::Known | By::Writer, Mode::None, Reach::Recorded, 0},
  {~0u, 0xffff, Mode::Apply, Reach::Sym, 0},
};

// The mode of each step of the chain through a thread-local's record, and
// with no step that of the site that forms the base of the image's
// thread-locals, by TlsForm.
static constexpr Mode chainModes[8][5] = {
  {Mode::Apply, Mode::Apply, Mode::Direct, Mode::Const, Mode::Indirect},
  {Mode::Apply, Mode::Direct, Mode::Direct, Mode::Dead, Mode::Dead},
  {Mode::Apply, Mode::Dead, Mode::None, Mode::Const, Mode::Dead},
  {Mode::Apply, Mode::None, Mode::Dead, Mode::Dead, Mode::Const},
  {Mode::Apply, Mode::None, Mode::Dead, Mode::Dead, Mode::None},
  {Mode::Apply, Mode::None, Mode::Dead, Mode::Dead, Mode::None},
  {Mode::Dead, Mode::Dead, Mode::Dead, Mode::Dead, Mode::Dead},
  {Mode::Direct, Mode::Direct, Mode::Direct, Mode::Direct, Mode::Direct}};
static_assert(unsigned(ChainStep::Select) == 7 &&
              unsigned(TlsForm::ExeWide) == 4);
// clang-format on

// Whether site s, which reaches to, can take mode: any mode but those that
// change its code, and those where it does not stay as compiled and has the
// form.
static bool fits(const COFFLinkerContext &ctx, const Target &target,
                 const Site &s, Mode mode, Symbol *to, bool stays) {
  return !(bit(mode) & formed) ||
         (!stays &&
          target.hasForm(s, mode,
                         mode == Mode::Const ? getConstant(ctx, to) : 0));
}

// What relocation i of sc, which names sym and whose type's row is row, needs
// of it, and in site the kind of site it is.
static Need getNeed(const SectionChunk &sc, size_t i, const RelocRow *row,
                    Symbol *sym, const Target &target, RelocSite &site) {
  // A field of another producer's unwind data names code that it describes.
  // Of any other such field nothing says what its instruction does with the
  // value, so it gets the one that every use is served by: this image's own
  // address of the name.
  site = sc.getOutputCharacteristics() & IMAGE_SCN_MEM_DISCARDABLE
             ? RelocSite::Opaque
         : row ? target.getSite(sc, i, *row)
               : RelocSite::Field;
  if (site == RelocSite::Field && !sc.file->typed)
    site = sc.getSectionName().starts_with(".pdata") ||
                   sc.getSectionName().starts_with(".xdata")
               ? RelocSite::CallField
               : RelocSite::Opaque;
  if ((throughSites >> unsigned(site) & 1) && sym &&
      !isPointer(sc.file->symtab, sym))
    site = RelocSite::Field;
  // A site that its object states to read through the pointer only the
  // value of what that names, or an access that alone reads it so, is
  // served by any copy of it, which a symbol whose needs part ways may have.
  uint32_t is = in(unsigned(site));
  auto *own = dyn_cast_or_null<DefinedLocalImport>(sym);
  if ((is & throughSites) && sym &&
      (own ? own->getChunk()->getTarget()->split : sym->split) &&
      (sc.file->getSiteFact(sc, i, SiteFactValueOnly) ||
       sc.file->getSiteFact(sc, i, SiteFactValueOnlyAccess)))
    return Need::Value;
  if ((row && (row->Use == FusedUse::Call || row->Use == FusedUse::Jump)) ||
      (is & bodySites))
    return Need::Body;
  return is & valueSites ? Need::Value : Need::Address;
}

Symbol *lld::coff::getBound(const SectionChunk &sc, const coff_relocation &r) {
  // What a site needs matters only of a symbol whose needs part ways; the
  // link's own pointer to a definition reaches the definition; and anything
  // else is what the relocation names, an import's stub and entry among it,
  // which keep their import as they always did.
  Symbol *sym = sc.getRelocTarget(r);
  if (!sym || !(isa<DefinedLocalImport>(sym) || sym->split))
    return sym;
  RelocSite site;
  Facet f = bind(sc.file->symtab, sym,
                 getNeed(sc, &r - sc.getRelocs().begin(),
                         getRelocRow(sc.getMachine(), r.Type), sym,
                         getTarget(sc.getMachine()), site));
  return f.here ? f.here : f.cell;
}

// Where relocation rel of sc is and what its type is, for a diagnostic.
static std::string getPlace(const SectionChunk &sc, const coff_relocation &rel,
                            const RelocRow *row) {
  return (Twine(toString(sc.file)) + ": " + sc.getSectionName() + "+0x" +
          utohexstr(rel.VirtualAddress, true) + ": " +
          (row ? row->Name : "relocation"))
      .str();
}

// Gives r the mode, in the form the layout starts from, the smallest, and
// what it then reaches.
static void setMode(Relocation &r, Mode mode, Symbol *sym) {
  r.mode = uint8_t(mode);
  r.rung = 0;
  r.sym = sym;
}

namespace {
// The sites of one symbol in a function's code that the link decides as one:
// the loads of a pointer whose register only stated sites read, and those
// sites; and, where the machine forms an address from a page, the symbol's
// pages and the instructions that take an offset in one. Each is the index of
// its section among the function's and of its relocation.
// What one object's scan found, merged in input order.
struct Found {
  // What the image must hold for the sites that reach each symbol, a Demand
  // bit each, and none of a symbol that a site only names.
  MapVector<Symbol *, uint8_t> demand;
  Words words[numWriters];
  // Each section that the scan decided something of, with its relocations.
  std::vector<std::pair<SectionChunk *, SmallVector<Relocation, 0>>> relocs;
  // The sites, each a section and the index of its relocation, that reach an
  // address inside what another image provides.
  std::vector<std::pair<SectionChunk *, uint32_t>> interior;
  // The sites that first have a DLL loaded.
  std::vector<std::pair<SectionChunk *, uint32_t>> guarded;
  // The fields, each a section and its offset, of the references to a
  // place by which a name is reached, which add nothing to the name.
  std::vector<std::pair<SectionChunk *, uint32_t>> placed;
  // The groups of sites that share the page of what they reach.
  std::vector<PageGroup> shared;
  // Where an image loads DLLs at their first call, the words of data, each
  // a section and its offset, that hold the address of a place in another
  // section, with that section.
  std::vector<std::tuple<SectionChunk *, uint32_t, SectionChunk *>> addressed;
  // The thread-locals that a site of the other model reaches, each with
  // whether it reaches it from the thread pointer.
  std::vector<std::pair<DefinedRegular *, bool>> crossed;
  // Whether a site adds a constant offset to the thread pointer.
  bool tpOff = false;
};

struct Group {
  SmallVector<std::pair<uint32_t, uint32_t>, 4> loads, uses, pages, lows;
  // A page of the symbol is no instruction the link can give another page.
  bool fixed = false;
  // An instruction that takes an offset in a page of the symbol takes an
  // address, or reads a word, that a DLL's loading gives.
  bool waits = false;
  // The symbol is the pointer to a thread-local's record; and a site of the
  // record's chain stays as compiled, so that all do.
  bool record = false, broken = false;
  // The symbol's offset from the thread pointer, of a thread-local of an
  // image whose place the link knows.
  Symbol *offset = nullptr;
};
} // namespace

// Scans the parts of a function's code, or sections of data. A register's
// value crosses from a function's section to those associative to it and no
// further, so the sites of a pointer in them are one group, which the scan
// settles once it has given each site the row it prefers.
static void scanFunction(ArrayRef<SectionChunk *> parts, Found &found) {
  ObjFile *file = parts[0]->file;
  COFFLinkerContext &ctx = file->symtab.ctx;
  MachineTypes machine = parts[0]->getMachine();
  const Target &target = getTarget(machine);
  // The image's thread-locals are more than a thread's block holds.
  bool wide = ctx.tlsForm == TlsForm::Wide || ctx.tlsForm == TlsForm::ExeWide;
  // Whether an object of another producer, in an image with typed objects,
  // keeps one address of a function that another image provides in every
  // field; or, where -ignore-function-address-equality names it, its own or
  // its archive's file, or names none, gives it its stub's, as link.exe does.
  const StringSet<> &stubs = ctx.config.ignoreFunctionAddressEquality;
  bool foreign = !file->typed && ctx.typedImage,
       equal = foreign && !stubs.count("") &&
               (stubs.empty() ||
                (!stubs.count(sys::path::filename(file->getName()).lower()) &&
                 !stubs.count(sys::path::filename(file->parentName).lower())));
  SmallVector<SmallVector<Relocation, 0>, 2> outs(parts.size());
  SmallMapVector<Symbol *, Group, 4> groups;
  for (uint32_t p = 0; p != parts.size(); ++p) {
    SectionChunk &sc = *parts[p];
    ArrayRef<coff_relocation> rels = sc.getRelocs();
    SmallVector<Relocation, 0> &out = outs[p];
    uint32_t flags = sc.getOutputCharacteristics();
    StringRef section = sc.getSectionName().split('$').first;
    // The words of a section of initializers are not the program's to write,
    // whatever its object says of it.
    bool code = flags & IMAGE_SCN_CNT_CODE,
         writable = (flags & IMAGE_SCN_MEM_WRITE) && section != ".CRT";
    // What the jump after a test of known outcome becomes; and where the site
    // that a form last replaced whole ends, the fields of the instructions it
    // had going with it.
    Mode pending = Mode::Apply;
    uint32_t written = 0, writtenFrom = 0;
    bool ordered = true;
    // The section's words of DLLs that load at their first call, which join
    // the image's once the section is known to end their run; and whether it
    // holds a word that the loader binds in place.
    Words delays;
    bool inPlace = false;
    const SectionAux *own = sc.getAux();
    const RelocRow *row = nullptr;
    for (uint32_t i = 0, e = rels.size(); i != e; ++i) {
      const coff_relocation &rel = rels[i];
      // A reference by its section's symbol, or by a label, to where a name
      // lies whose needs part ways is one by the name, from which its field
      // then adds nothing.
      Symbol *const stated = sc.getRelocTarget(rel);
      Symbol *sym = stated;
      auto *place = dyn_cast_or_null<DefinedRegular>(stated);
      const SectionAux *holds = place && !place->getCOFFSymbol().isExternal()
                                    ? place->getChunk()->getAux()
                                    : nullptr;
      if (holds && !holds->apart.empty() &&
          (place->getCOFFSymbol().isSectionDefinition() ||
           place->getCOFFSymbol().getStorageClass() == IMAGE_SYM_CLASS_LABEL))
        for (Defined *x : holds->apart)
          if (x->split && cast<DefinedRegular>(x)->getValue() ==
                              place->getValue() + sc.getAddend(rel))
            sym = x;
      bool placed = sym != stated;
      if (placed)
        found.placed.push_back({&sc, rel.VirtualAddress});
      const RelocRow *prev = row;
      row = getRelocRow(machine, rel.Type);
      found.tpOff |= row && row->Expr == RelocExpr::TpOff;
      // Only its own model's code reaches a thread-local: the image's
      // template from the thread pointer, the loader's through _tls_index.
      if (auto *tl = dyn_cast_or_null<DefinedRegular>(stated);
          tl && row &&
          (row->Expr == RelocExpr::SecRel || row->Expr == RelocExpr::TpOff)) {
        const SectionAux *at = tl->getChunk()->getAux();
        bool image = at && at->tlsOffset,
             fromTP = row->Expr == RelocExpr::TpOff || file->tlsModel;
        if ((image || isTlsChunk(tl->getChunk())) && image != fromTP)
          found.crossed.push_back({tl, fromTP});
      }
      // A thread-local's address in static data would be its template's,
      // and no thread's: only the TLS directory names a template, by the
      // bounds of the loader's. A foreign object keeps link.exe's leave.
      if (auto *tl = dyn_cast_or_null<DefinedRegular>(stated);
          tl && !code && file->typed && row &&
          (row->Expr == RelocExpr::VA || row->Expr == RelocExpr::RVA ||
           row->Expr == RelocExpr::PC) &&
          isTlsChunk(tl->getChunk()) && tl->getName() != "_tls_start" &&
          tl->getName() != "_tls_end")
        Err(ctx) << file << ": " << sc.getSectionName()
                 << " holds the address of thread-local " << tl
                 << ", which differs in each thread";
      // Code of the owned model reaches its thread-locals in the image's
      // template, never through the loader's index.
      if (code && file->tlsModel && stated && stated->getName() == "_tls_index")
        Err(ctx) << file << ": code of the "
                 << ctx.config.tlsModel.split('.').first
                 << " thread-local model names _tls_index; its thread-locals "
                    "are in the image's template";
      if (!code && !ctx.config.delayLoads.empty() && place && !place->split &&
          place->getChunk() != &sc && row && row->Site == RelocSite::Word)
        found.addressed.push_back({&sc, rel.VirtualAddress, place->getChunk()});
      ordered &= !i || rels[i - 1].VirtualAddress <= rel.VirtualAddress;
      Relocation r = {rel.VirtualAddress, rel.Type, 0, 0, 0, 0, 0, sym};
      // A page and the instruction that alone reads it are one site, at the
      // page, as an address or a load is one instruction elsewhere.
      bool pair = isPairSite(machine, rel.Type), grouped = false,
           isJump = false;
      SiteExtent extent =
          getSiteExtent(machine, rel.Type, rel.SymbolTableIndex);
      if (rel.VirtualAddress < written) {
        // A field of the site's own instructions lies inside it; a site that
        // runs past it is one that a rewrite of either would break.
        if (rel.VirtualAddress + extent.After > written)
          Err(ctx) << file << ": " << sc.getSectionName()
                   << ": the rewrites at 0x" << utohexstr(writtenFrom)
                   << " and 0x" << utohexstr(rel.VirtualAddress) << " overlap";
        r.mode = uint8_t(Mode::None);
      } else if (pending != Mode::Apply) {
        r.mode = uint8_t(pending);
        pending = Mode::Apply;
      } else if (sym ? sym->split || !isa<Defined>(sym) ||
                           isa<DefinedLocalImport>(sym) ||
                           isa<DefinedImportData>(sym) ||
                           isa<DefinedImportThunk>(sym) ||
                           (row && (row->has(RelocFlag::Got) ||
                                    (row->Expr == RelocExpr::TpOff &&
                                     row->has(RelocFlag::Resizes))))
                     : row && (row->Site == RelocSite::Use ||
                               row->Site == RelocSite::Base)) {
        // Most relocations name a definition that every site is applied to
        // alike, and need no row; but a GOTTPOFF reads what stands for its
        // symbol's offset from the thread pointer, and the link may take
        // away the add of a part of that offset.
        RelocSite site;
        Need need = getNeed(sc, i, row, sym, target, site);
        bool through = throughSites >> unsigned(site) & 1;
        int64_t addend = placed ? 0 : sc.getAddend(rel);
        // A site that adds to an address names a place in the bytes of what
        // the name stands for, which a stub standing for a function's address
        // does not hold. An import's places have names of their own.
        if (addend && need == Need::Address &&
            !isa_and_nonnull<DefinedImportData>(sym))
          need = Need::Value;
        Facet f = sym ? bind(file->symtab, sym, need) : Facet();
        // Windows rewrites, of the sites that reach a body it selects, the
        // branches whose field is the widest its machine's have, which is
        // the field it writes, and the calls and jumps through a pointer that
        // the link makes direct. Data that describes code describes the body,
        // as does a branch that adds to it; any other site, an ARM64
        // conditional branch among them, reaches the function's stub, which
        // branches to the selection.
        if (f.writer == WordWriter::Kernel && site != RelocSite::Call &&
            site != RelocSite::Jump &&
            (site != RelocSite::Branch ||
             getRelocField(*row, rel.Type) !=
                 (machine == AMD64 ? RelocField::S32 : RelocField::Br26)))
          f = bind(file->symtab, sym,
                   (flags & IMAGE_SCN_MEM_DISCARDABLE) ||
                           site == RelocSite::CallField || addend
                       ? Need::Value
                       : Need::Address);
        auto *reg = dyn_cast_or_null<DefinedRegular>(f.here);
        const SectionAux *where = reg ? reg->getChunk()->getAux() : nullptr;
        auto *imp = dyn_cast_or_null<DefinedImportData>(f.cell);
        // Where a page gives the address, it is the page that waits, and an
        // instruction that takes an offset in it waits for nothing itself.
        // Any other site in code that takes an address or reads memory waits
        // for its import's DLL, or for those that give the words of its
        // target's section their values, where its object states where its
        // instruction begins: a definition in a section whose words the
        // loading of DLLs gives waits on those DLLs where the site takes the
        // address or reads one of the words, and on none where it reads
        // elsewhere in the section or only writes.
        unsigned width;
        bool low = row && row->Part == RelocPart::Lo12 &&
                   row->Expr == RelocExpr::RVA,
             waits = f.gated && code;
        unsigned gates =
            waits && !reg &&
            (!low || (site == RelocSite::Load && target.readsAt(sc, i, width)));
        if (waits && reg && target.readsAt(sc, i, width)) {
          uint32_t at = reg->getValue() + addend;
          const uint32_t *word =
              llvm::lower_bound(where->delayWords, at > 7 ? at - 7 : 0);
          if (!width || (word != where->delayWords.end() && *word < at + width))
            gates = where->delayDlls.size();
        }
        // An x86-64 instruction whose type states where it begins and that
        // reads a word of what names no pointer waits as a load does; one
        // that calls or jumps through the word waits for nothing, since
        // until the DLL has loaded the word holds the stub that loads it.
        bool calls = row && (row->Site == RelocSite::Call ||
                             row->Site == RelocSite::Jump),
             reads = site == RelocSite::Field && row && row->Before && !calls;
        if (waits &&
            ((((waitingSites >> unsigned(site) & 1) || reads) && !low) ||
             pair || isRel32Insn(rel.Type)))
          r.gates = gates;
        // The link cannot guard any other field of an instruction that reads
        // such a value, an ARM64 word in code of a definition's, nor an ARM64
        // branch into a section whose words the loading of DLLs gives, which
        // holds no code; nor another producer's field there that its types,
        // or on x86-64 the opcode before it, do not state.
        else if ((waits &&
                  (site == RelocSite::Field ||
                   (site == RelocSite::Word && target.bindsWhole && reg)) &&
                  file->typed && !low && !calls) ||
                 (code && where && !where->delayDlls.empty() &&
                  (site == RelocSite::Opaque ||
                   (target.bindsWhole && site == RelocSite::Branch))))
          Err(ctx) << getPlace(sc, rel, row) << " reaches " << sym
                   << ", whose value the loading of a delay-loaded DLL "
                      "gives, in an instruction "
                   << (target.bindsWhole
                           ? "that does not compute its address from a page"
                           : "whose start its object does not state")
                   << ", which the link cannot guard";
        // A site that reads the register which the pointer to a record set,
        // the image's own or one whose places the fill computes, is, in an
        // object that states the model, the step of the record's chain that
        // its type states, or reads the word of the record that its fact or
        // type states.
        bool tls = site == RelocSite::Use && sym && file->tlsModel &&
                   ctx.tlsPlaceWord,
             loads = getRelocFamily(rel.Type) == IMAGE_REL_LLVM_FUSED_WORD,
             index = row && row->Use == FusedUse::Index;
        const SymbolAux &record =
            file->symtab.getAux(tls ? (f.here ? f.here : f.cell) : nullptr);
        IndexSite at =
            getRelocFamily(rel.Type) == IMAGE_REL_LLVM_TLS_STEP
                ? getTlsStepSite(machine, rel.Type)
                : getIndexSite(
                      tls && index
                          ? file->getSiteFact(sc, i, SiteFactIndex).value_or(15)
                          : 15);
        FusedWord word =
            loads ? getFusedWord(machine, rel.Type) : FusedWord{at.Word, true};
        Symbol *part = word.Word == 12 ? record.guard : record.variable;
        Symbol *held = part && getTlsRecordWordSize(word.Word) == 4
                           ? part->getDefined()
                           : nullptr;
        // A site that names a pointer for the pointer's own sake has the
        // image hold it. A step of a record's chain, the load of its place
        // word, which is the chain's place, the key's own marker, and the
        // site that forms the base of the image's thread-locals are each
        // decided by the form of the image's thread-locals. The use or load
        // of a place that the record states is decided by who provides it.
        // The check of an overridable default and its own entry read its
        // word and take its own address as compiled, whatever provides it.
        StringRef name = own && own->checked && sym ? sym->getName() : "";
        bool checks = !name.empty() && (sym == own->checked ||
                                        (isa<DefinedLocalImport>(sym) &&
                                         name.consume_front("__imp_") &&
                                         name == own->checked->getName()));
        bool named = (site != RelocSite::Page && !through && sym &&
                      isPointer(file->symtab, sym)) ||
                     checks;
        ChainStep step = !record.variable             ? ChainStep::None
                         : at.Step != ChainStep::None ? at.Step
                         : loads && !word.Word        ? ChainStep::Place
                                                      : ChainStep::None;
        bool chained =
            !named && (step != ChainStep::None || site == RelocSite::Base);
        unsigned kind = !record.variable || step != ChainStep::None || !held
                            ? unsigned(site)
                        : loads ? OffsetWordSite
                                : OffsetSite;
        // Every site of a record's chain stays as compiled where one does,
        // but for the loads and uses of the record's words at 8 and 12,
        // which may stay as compiled while the rest of the chain goes.
        bool chain = record.variable &&
                     (imp || (kind != OffsetSite && kind != OffsetWordSite));
        // A choice between two registers keeps the one that holds the base
        // of the image's form: its second, the base, but where the image's
        // own chain keeps the wide word, its first; and has nothing left to
        // do where that is the register it writes.
        bool chooses = at.Step == ChainStep::Select;
        r.second = chooses ? !(wide && !imp) : at.ViaFirst;
        // What provides the value: the image, the link as a constant, as is
        // the zero of a name nothing defines, or a writer, through its stub
        // where a transfer can reach that at once. A chain that reaches
        // another image's thread-local has the steps of a place the link
        // knows, which is zero, and any other those of the image's form.
        bool known = f.here || f.isZero(),
             here = f.here && !isa<DefinedAbsolute>(f.here),
             imported =
                 imp && !named &&
                 (step != ChainStep::None || kind > unsigned(Kind::None));
        uint16_t who = !sym     ? 0
                       : !known ? need == Need::Body && f.stub &&
                                          f.writer == WordWriter::Delay
                                      ? By::DelayStub
                                      : By::Writer
                       : here   ? By::Here
                                : By::Const;
        // A test of a value the link knows is always taken or never: of a
        // pointer, or of a record's guard that is the byte holding 1 in every
        // thread. One that is its own jump is then that jump, or goes.
        // Another goes with the jump that alone reads it, the relocation
        // after it, where that jump begins where the test ends and has the
        // form for its outcome.
        bool guard = at.GuardTest && word.Word == 12 && held &&
                     held->getName() == TlsSetName;
        Mode jump = Mode::Apply;
        if (site == RelocSite::Test && known && target.testIsJump) {
          jump = (f.here && !isAbsoluteZero(f.here)) ==
                         (rel.Type == IMAGE_REL_LLVM_FUSED_TEST_NZ)
                     ? Mode::Direct
                     : Mode::Dead;
        } else if (((site == RelocSite::Test && known) || guard) &&
                   i + 1 != e) {
          const coff_relocation &next = rels[i + 1];
          const RelocRow *after = getRelocRow(machine, next.Type);
          Mode taken =
              (guard || (f.here && !isAbsoluteZero(f.here))) ==
                      (getRelocFamily(next.Type) == IMAGE_REL_LLVM_JUMP &&
                       getJump(next.Type - IMAGE_REL_LLVM_JUMP).Cond & 1)
                  ? Mode::Direct
                  : Mode::Dead;
          if (after && after->Site == RelocSite::Branch &&
              next.VirtualAddress - getSiteExtent(machine, next.Type).Before ==
                  rel.VirtualAddress + getSiteExtent(machine, rel.Type).After &&
              target.hasForm(
                  target.getSite(sc, i + 1, {next.VirtualAddress, next.Type}),
                  taken))
            jump = taken;
        }
        // A jump into its own section stays through the pointer: inside its
        // function's range a direct jump ends no epilogue. And an instruction
        // that holds what it reaches in a field of 32 bits holds an address
        // only in an image whose addresses all fit one, which an image that
        // is not large-address-aware says it is. The place of a thread-local
        // variable in its template is none.
        const SiteForm *form = kind == unsigned(Kind::Use) && here
                                   ? file->getSiteForm(sc, i, false)
                                   : nullptr;
        bool local = where && where->tlsOffset,
             stays =
                 (site == RelocSite::Jump && reg && reg->getChunk() == &sc) ||
                 (form && form->absolute >= 0 &&
                  (ctx.config.largeAddressAware || local));
        // The add of a constant to the register that the load before it set
        // goes into that load once it forms the address itself.
        bool folds =
            !sym && row->Use == FusedUse::Add && !out.empty() &&
            out.back().is(Mode::Direct) && !out.back().gates &&
            (prev->Site == RelocSite::Load || prev->Site == RelocSite::Read);
        bool unbound =
            f.writer == WordWriter::Delay &&
            (!f.gated || addend || section == ".tls" ||
             (writable && (rel.VirtualAddress % 8 || sc.getAlignment() < 8)));
        // The image's own definition of what another image provides: a site
        // that cannot follow it there is told as one of an import.
        bool away = sym && sym->split && imp && sym != imp;
        // A site of another producer's object that names a function whose
        // address another image or the fill gives; and whether it may take
        // that address, but for one that the object's tables show takes
        // none: they list each site that takes an address, or each function
        // whose address the object takes.
        auto *def = dyn_cast_or_null<DefinedRegular>(sym);
        bool fn = foreign &&
                  (f.stub || (def && def->split && def->getChunk() &&
                              (def->getChunk()->getOutputCharacteristics() &
                               IMAGE_SCN_CNT_CODE) &&
                              bind(file->symtab, sym, Need::Address).cell));
        bool takes =
            fn && equal && site == RelocSite::Opaque &&
            !(flags & IMAGE_SCN_MEM_DISCARDABLE) &&
            (file->addressSites
                 ? file->addressSites->count(
                       {sc.getSectionNumber(), rel.VirtualAddress})
                 : !file->addressTakes || file->addressTakes->count(stated) ||
                       check(
                           file->getCOFFObj()->getSymbol(rel.SymbolTableIndex))
                               .getComplexType() != IMAGE_SYM_DTYPE_FUNCTION);
        uint16_t facts =
            (file->typed ? Fact::Typed : 0) |
            (isa_and_nonnull<DefinedImportData>(sym) || away ? Fact::Import
                                                             : 0) |
            (away ? Fact::Away : 0) | (code ? Fact::Code : 0) |
            (f.stub ? Fact::HasStub : 0) | (unbound ? Fact::Unbound : 0) |
            (word.Indexed ? Fact::Indexed : 0) | (addend ? Fact::Added : 0) |
            (where && !where->delayDlls.empty() ? Fact::Delayed : 0) |
            (!takes ? 0
             : !code || machine != AMD64 || rel.Type < IMAGE_REL_AMD64_REL32 ||
                     rel.Type > IMAGE_REL_AMD64_REL32_5
                 ? Fact::Holds
             : rel.Type == IMAGE_REL_AMD64_REL32 ? Fact::Takes
                                                 : Fact::Reads) |
            (fn && !equal ? Fact::Stubbed : 0) |
            (kind == OffsetSite && imp &&
                     file->getSiteFact(sc, i, SiteFactThreadPointer)
                 ? Fact::OnThread
                 : 0);
        // A page takes no row: its function's sites of its symbol settle it.
        if (site != RelocSite::Page) {
          Site s = target.getSite(
              sc, i, {rel.VirtualAddress, rel.Type, 0, 0, 0, r.second});
          Outcome o = {0, 0, Mode::Apply, Reach::Sym, 0};
          r.sym = sym;
          if (named) {
            o.demand = Demand::Cell | (code && !file->typed ? Demand::Read : 0);
          } else if (row->has(RelocFlag::Got)) {
            // The offset is a constant that the link writes in where it knows
            // the image's place, which the template's layout then fixed, and
            // else the word of it that the image's fill computes.
            Symbol *&known = groups[sym].offset;
            if (local && ctx.tlsPlace && !known)
              known = makeThreadLocal<DefinedAbsolute>(
                  ctx, "", *ctx.tlsPlace + getConstant(ctx, reg));
            Symbol *to = known ? known : file->symtab.getAux(sym).tpoff;
            Mode mode = isa_and_nonnull<DefinedAbsolute>(to) ? Mode::Const
                                                             : Mode::Apply;
            // A constant that the site cannot hold is its low twelve bits
            // in the site's page and the rest added there, which an add of
            // twelve bits shifted by twelve holds.
            if (mode == Mode::Const && !fits(ctx, target, s, mode, to, stays) &&
                isUInt<24>(getConstant(ctx, to)))
              mode = Mode::Indirect;
            if (to && fits(ctx, target, s, mode, to, stays)) {
              o.mode = mode;
              r.sym = to;
              o.demand = mode == Mode::Apply ? Demand::Read : 0;
            } else if (reg) {
              o.report = noOffset;
            }
          } else if (row->Expr == RelocExpr::TpOff) {
            // The site adds the offset or a part of it as compiled, or goes
            // where that is zero.
          } else if (folds && site == RelocSite::Use) {
            if (fits(ctx, target, s, Mode::Dead, sym, stays))
              o.mode = Mode::Dead;
          } else if ((site == RelocSite::Test || guard) && sym &&
                     jump != Mode::Apply) {
            // A test whose outcome the link knows is the jump that outcome
            // takes where it is its own jump, and else goes and gives the
            // outcome to the jump after it.
            bool own = target.testIsJump && !guard;
            Mode mode = own ? jump : Mode::Dead;
            if (fits(ctx, target, s, mode, f.here ? f.here : sym, stays)) {
              o.mode = mode;
              r.sym = f.here ? f.here : sym;
              isJump = own;
              pending = own ? Mode::Apply : jump;
            }
          } else if (chained) {
            // A step that forms the place names the place word, and one
            // that holds the place the link knows names that; a base whose
            // model its object does not own, a place word that other sites
            // read too, and a step with no form stay as compiled. A choice
            // that writes the register the image keeps goes.
            TlsForm image = imported ? TlsForm::Place : ctx.tlsForm;
            Mode mode = (step == ChainStep::None && !file->tlsModel) ||
                                (step == ChainStep::Place && !word.Indexed)
                            ? Mode::Apply
                        : chooses && (r.second ? at.SecondArm : at.FirstArm) &&
                                fits(ctx, target, s, Mode::Dead, sym, stays)
                            ? Mode::Dead
                            : chainModes[unsigned(step)][unsigned(image)];
            Symbol *to =
                mode == Mode::Const ? (imported ? nullptr : ctx.tlsPlaceValue)
                : step <= ChainStep::Place &&
                        (mode == Mode::Direct || mode == Mode::Indirect)
                    ? ctx.tlsPlaceWord
                    : sym;
            if (fits(ctx, target, s, mode, to, stays)) {
              o.mode = mode;
              r.sym = to;
              o.demand = to == ctx.tlsPlaceWord ? Demand::Cell : 0;
            }
            if (step == ChainStep::None && !file->tlsModel)
              o.report = file->typed ? noModel : untypedBase;
            else if (step == ChainStep::None && o.mode == Mode::Apply &&
                     image != TlsForm::None && image != TlsForm::Wide)
              o.report = noBase;
          } else if (sym) {
            // Any other site that names something takes the first row it has
            // the facts and a form for, of those for its kind and its
            // provider.
            Symbol *reach[] = {sym, f.here ? f.here : sym, f.cell,
                               f.stub ? f.stub : sym, held};
            const Outcome *line = outcomes;
            while (!((line->sites >> kind & 1) && (line->who & who) &&
                     (facts & line->needs) == line->needs &&
                     !(facts & line->lacks) &&
                     fits(ctx, target, s, line->mode, reach[size_t(line->to)],
                          stays)))
              ++line;
            o = *line;
            r.sym = reach[size_t(o.to)];
            // A site that holds the stub's address, as a guard table counts
            // one, makes the stub a target that an indirect call may reach.
            // A field of an unwind record that its type states is only
            // called names the record's language handler.
            if (o.to == Reach::Stub)
              o.demand |=
                  Demand::Stub |
                  (row && row->has(RelocFlag::Address) &&
                           isGuardCFAddressTakingSection(sc.getSectionName())
                       ? Demand::AddressTaken
                       : 0);
            if (row && row->Site == RelocSite::CallField && section == ".xdata")
              o.demand |= Demand::Handler;
            // A branch to a body that Windows selects is the field it
            // rewrites, which keeps its size.
            if (f.writer == WordWriter::Kernel && !addend &&
                site == RelocSite::Branch)
              o.mode = Mode::Word;
          }
          // The loader writes an address and no more, so an address inside
          // what a DLL provides is a name of its own there, and the site
          // names it only once that is found. Of any other word, the link's
          // own pointer to a definition is what its writer fills, and the
          // field holds the definition's address.
          bool interior = addend && f.writer != WordWriter::Fill &&
                          (o.mode == Mode::Word || o.mode == Mode::Indirect);
          auto *ownCell = o.mode == Mode::Word && !interior
                              ? dyn_cast_or_null<DefinedLocalImport>(f.cell)
                              : nullptr;
          r.mode = uint8_t(ownCell ? Mode::Apply : o.mode);
          // A call or jump through a pointer that the link makes direct to a
          // body that Windows selects is a field it rewrites too, in the form
          // with the widest field, which no layout narrows; the word is that
          // field wherever the form puts it.
          if (f.writer == WordWriter::Kernel && !addend && r.is(Mode::Direct)) {
            Site direct = target.getSite(sc, i, r);
            r.rung = direct.rungs.size() - 1;
            found.words[size_t(WordWriter::Kernel)].push_back(
                {&sc,
                 rel.VirtualAddress - direct.before +
                     target.getFieldOffset(direct, r.rung),
                 f.here});
          }
          // What an object that states no sites reads of a pointer is
          // unknown, so the pointer stays where its name says; and what the
          // link makes only for the sites that name it is named by one that
          // stays.
          uint8_t demand =
              interior
                  ? 0
                  : o.demand | (((o.demand & Demand::Read) && !file->typed) ||
                                        (!r.is(Mode::Dead) && r.sym &&
                                         r.sym == f.here && r.sym->split)
                                    ? Demand::Cell
                                    : 0);
          if (o.report) {
            std::string name = sym ? toString(ctx, *sym) : "";
            COFFSyncStream(ctx, o.warns ? DiagLevel::Warn : DiagLevel::Err)
                << formatv(false, o.report, getPlace(sc, rel, row), name,
                           imp ? imp->getDLLName() : "the program",
                           toString(file),
                           formatv(false, target.viaPointer, name).str(),
                           sc.getSectionName(),
                           sys::path::filename(file->parentName.empty()
                                                   ? file->getName()
                                                   : file->parentName));
          }
          if (o.adjusts)
            found.demand[f.cell] |= Demand::Cell;
          if (interior) {
            found.interior.push_back({&sc, i});
          } else if (o.mode == Mode::Word) {
            // A word the program can write is exchanged for the address by
            // what loads the DLL at its first call; one it cannot is bound
            // by the loader in a run. A word that the fill computes from the
            // image's own pointer to an entity holds the address of the
            // image's own instance until then, as the pointer does, so that
            // a fill which finds no other writes nothing.
            Words &into = f.writer == WordWriter::Delay
                              ? delays
                              : found.words[size_t(f.writer)];
            into.push_back({&sc, rel.VirtualAddress, f.cell ? f.cell : f.here,
                            addend,
                            uint8_t(f.writer == WordWriter::Delay && writable
                                        ? DelayWord::Exchange
                                        : DelayWord::Run)});
            inPlace |= f.writer == WordWriter::Loader;
            if (ownCell)
              r.sym = ownCell->getChunk()->getTarget();
            else
              r.rung = uint8_t(f.writer);
          }
          if (demand)
            found.demand[r.sym] |= demand;
        }
        // The sites of a symbol that the function's others settle: a load
        // that only stated sites read and those sites; a page and the
        // instructions that take an offset in it, which wait for a DLL where
        // one of them takes the address of a section whose words the DLL's
        // loading gives, reads one of those words, or reads the whole of an
        // import's entry for the function's address; and a page that is no
        // site, which is one the link gives no other.
        if (low ||
            (sym && row &&
             (row->Site == RelocSite::Read || row->Site == RelocSite::Page ||
              row->Use != FusedUse::None))) {
          Group &g = groups[sym];
          grouped = true;
          if (site == RelocSite::Read) {
            g.loads.push_back({p, i});
          } else if (row->Use != FusedUse::None) {
            g.uses.push_back({p, i});
            g.record |= bool(record.variable);
            g.broken |= chain && r.is(Mode::Apply);
          }
          if (site == RelocSite::Page)
            g.pages.push_back({p, i});
          else if (low)
            g.lows.push_back({p, i});
          g.fixed |= row->Site == RelocSite::Page && site != RelocSite::Page &&
                     !low && !pair;
          g.waits |= low && gates;
        }
      }
      // A site that adds a thread-local's offset in the image's template, or
      // a part of it, to the thread pointer or to a base, and whose type
      // states that the instruction after it alone reads what it writes, goes
      // where that part is zero, and that instruction takes its base. The add
      // of a low part directly after the add of its high part that went so
      // goes with it, as one site with the instruction after both, which
      // takes the first's base. The offset is the variable's in the template,
      // which no layout of code changes.
      auto *tl = dyn_cast_or_null<DefinedRegular>(r.sym);
      bool tp = row && row->Expr == RelocExpr::TpOff;
      const SectionAux *lies =
          tl && code && sc.resizable && row &&
                  (row->Expr == RelocExpr::SecRel || (tp && ctx.tlsPlace)) &&
                  row->has(RelocFlag::Resizes) && r.is(Mode::Apply)
              ? tl->getChunk()->getAux()
              : nullptr;
      if (lies && lies->tlsOffset) {
        uint64_t v = (tp ? *ctx.tlsPlace : 0) + getConstant(ctx, tl) +
                     (placed ? 0 : sc.getAddend(rel));
        if (row->Part == RelocPart::Hi12)
          v >>= 12;
        else if (row->Part == RelocPart::Lo12)
          v &= 0xfff;
        bool after = !out.empty() && out.back().is(Mode::Dead) &&
                     out.back().offset + 4 == r.offset;
        Relocation *high =
            after && row->Part == RelocPart::Lo12 &&
                    getRelocRow(machine, out.back().type)->Part ==
                        RelocPart::Hi12
                ? &out.back()
                : nullptr;
        if (!v && (!after || high) &&
            target.hasForm(target.getSite(sc, i, r), Mode::Dead)) {
          r.mode = uint8_t(high ? Mode::None : Mode::Dead);
          if (high)
            high->type = IMAGE_REL_LLVM_TLS_PARTS;
        }
      }
      if (rel.VirtualAddress >= written &&
          (pair || (!sym && !r.is(Mode::Apply)))) {
        writtenFrom = rel.VirtualAddress - extent.Before;
        written = rel.VirtualAddress + extent.After;
      }
      // A section keeps its relocations from the first the scan decides, or
      // all of them where its code may change size.
      if (out.empty()) {
        if (r.is(Mode::Apply) && r.sym == stated && !r.gates && !grouped &&
            !sc.resizable)
          continue;
        out.reserve(e);
        for (uint32_t j = 0; j != i; ++j)
          out.push_back({rels[j].VirtualAddress, rels[j].Type, 0, 0, 0, 0, 0,
                         sc.getRelocTarget(rels[j])});
      }
      if (r.gates)
        found.guarded.push_back({&sc, i});
      // A test that is its own jump goes where the relocation before it at
      // its place says, which then writes nothing; with none, it keeps its
      // distance.
      if (isJump) {
        bool stated = i && rels[i - 1].VirtualAddress == rel.VirtualAddress &&
                      prev->Site == RelocSite::Branch;
        r.sym = stated ? out[i - 1].sym : nullptr;
        if (stated)
          setMode(out[i - 1], Mode::None, r.sym);
      }
      out.push_back(r);
    }
    if (!ordered && sc.resizable)
      Err(ctx) << file << ": the relocations of " << sc.getSectionName()
               << ", which the link may resize, are not in order";
    // The loader counts a run of a DLL that loads at its first call up to a
    // zero word. A section that ends with such a run and also holds a word
    // bound as the image loads is followed by what continues that word's
    // run, and by no zero, so its words of the first kind hold their stubs.
    uint32_t pad = 0;
    const Word *last = nullptr;
    for (const Word &w : delays)
      if (!last || w.offset > last->offset)
        last = &w;
    if (last && inPlace && !writable)
      getRunTail(sc, last->offset + 8, pad);
    if (!pad) {
      llvm::append_range(found.words[size_t(WordWriter::Delay)], delays);
      continue;
    }
    Warn(ctx) << file << ": the address of "
              << maybeDemangleSymbol(
                     ctx, last->target->getName().substr(strlen("__imp_")))
              << ", delay-loaded from "
              << cast<DefinedImportData>(last->target)->getDLLName()
              << ", which loads at its first call, at offset 0x"
              << utohexstr(last->offset) << " of " << sc.getSectionName()
              << " stays its stub's: the section holds an import that the "
                 "loader binds in place, and no zero word after its last "
                 "address of such a function";
    for (Relocation &r : out) {
      if (!r.is(Mode::Word) || WordWriter(r.rung) != WordWriter::Delay)
        continue;
      setMode(r, Mode::Apply, cast<DefinedImportData>(r.sym)->file->thunkSym);
      found.demand[r.sym] |= Demand::Stub;
    }
  }

  // The key that decodes a wide image's word is read for the chains of the
  // function's records, so its group is settled after theirs: by whether the
  // function has such chains, whether each went whole, and whether a site of
  // one took a form.
  SmallVector<std::pair<Symbol *, Group *>, 4> order;
  for (auto &[ptr, g] : groups)
    order.insert(ptr && ptr == ctx.tlsKey ? order.end() : order.begin(),
                 {ptr, &g});
  bool chains = false, whole = true, relaxed = false;
  ArrayRef<std::pair<uint32_t, uint32_t>> none;
  for (auto [ptr, group] : order) {
    Group &g = *group;
    bool imported = isa_and_nonnull<DefinedImportData>(ptr),
         key = ptr && ptr == ctx.tlsKey;
    // The use of the place of a variable or its guard that has no form of
    // its own reads it from the register that the load of the record's word
    // stating it set, which then holds it.
    SmallPtrSet<Symbol *, 2> read;
    for (auto [p, i] : g.record ? ArrayRef(g.uses) : none) {
      relaxed |= !imported && !outs[p][i].is(Mode::Apply);
      if (outs[p][i].is(Mode::None) && outs[p][i].sym != ptr)
        read.insert(outs[p][i].sym);
    }
    chains |= g.record;
    whole &= !g.broken;
    // Each site of the symbol in turn. A load of a record's word that such a
    // use reads holds the place as a constant where it has the form, and
    // else stays as compiled, which the rest of the chain need not. Where
    // every chain of the function went, a site of the key reads the image's
    // own key word where the image's thread-locals are wide and a chain keeps
    // its decode, which on x86-64 is the site's own instruction where the
    // chain's marker lies beside the key's; any other goes, or writes nothing
    // at an instruction that its chain's marker decides. Where every use of a
    // place in another image's thread-locals adds it to the thread pointer,
    // nothing reads the base its chain forms, and the steps that form it go.
    // A chain that one step keeps as compiled keeps every step so. Then what
    // the sites need of the register: the value, where one reads it as
    // compiled; else the page of what they reach, where those that count
    // their offsets in a page all reach one thing.
    bool kept = false, apart = false, own = true;
    Symbol *page = nullptr;
    SmallVector<std::pair<uint32_t, uint32_t>, 4> paged;
    for (auto [p, i] : g.uses) {
      Relocation &r = outs[p][i];
      if (r.is(Mode::Dead) && read.count(r.sym)) {
        bool constant = target.hasForm(target.getSite(*parts[p], i, r),
                                       Mode::Const, getConstant(ctx, r.sym));
        setMode(r, constant ? Mode::Const : Mode::Apply,
                constant ? r.sym : ptr);
      } else if (key && chains && whole && r.is(Mode::Apply)) {
        bool decode = false, stays = relaxed && wide;
        for (uint32_t j : {i - 1, i + 1})
          if (j < outs[p].size() && outs[p][j].offset == r.offset &&
              getRelocFamily(outs[p][j].type) == IMAGE_REL_LLVM_TLS_STEP) {
            decode = true;
            stays = outs[p][j].is(Mode::None);
          }
        Mode mode = stays ? Mode::Direct : decode ? Mode::None : Mode::Dead;
        if (fits(ctx, target, target.getSite(*parts[p], i, r), mode, r.sym,
                 false)) {
          setMode(r, mode, stays ? ctx.tlsKeyWord : r.sym);
          if (stays)
            found.demand[ctx.tlsPlaceWord] |= Demand::Cell;
        }
      } else if (g.record && imported && read.empty() &&
                 (r.is(Mode::Const) || (r.is(Mode::Direct) && r.sym == ptr))) {
        setMode(r, Mode::Dead, r.sym);
      }
      if (g.broken && !r.is(Mode::Apply))
        setMode(r, Mode::Apply, ptr);
      kept |= r.is(Mode::Apply);
      if (!target.readsPage(getFormClass(machine, r.type), r.getMode()))
        continue;
      apart |= page && page != r.sym;
      page = r.sym;
      paged.push_back({p, i});
      own &= !r.is(Mode::Direct) || isArm64OwnSite(r.type);
    }
    // Those sites take the page from their load only where it can give one,
    // and where each load may go or holds a constant, so that it can form the
    // address instead. Whether each site then holds its offset from the page,
    // the layout decides.
    apart |= kept;
    for (auto [p, i] : page && !apart ? ArrayRef(g.loads) : none) {
      const Relocation &r = outs[p][i];
      apart |= !(r.is(Mode::Dead) || r.is(Mode::Const)) ||
               !target.hasForm(target.getSite(*parts[p], i, r), Mode::Page);
    }
    // An access that alone reads a copy's value through a load that stays
    // reads the copy itself where a literal load reaches it, its register
    // where none does; any other stays as compiled.
    for (auto [p, i] : apart ? ArrayRef(paged) : none) {
      Relocation &r = outs[p][i];
      Arm64AccessKind kind = getArm64AccessKind(r.type);
      r.second =
          r.sym != ptr && kind != Arm64AccessKind::Scaled &&
          kind != Arm64AccessKind::Pair &&
          parts[p]->file->getSiteFact(*parts[p], i, SiteFactValueOnlyAccess);
      if (!r.second)
        setMode(r, Mode::Apply, ptr);
      kept = true;
    }
    PageGroup *shared = nullptr;
    if (page && !apart)
      shared = &found.shared.emplace_back(PageGroup{ptr, page, {}, {}});
    for (auto [p, i] : shared ? ArrayRef(paged) : none)
      shared->uses.push_back({parts[p], i});
    // Where every site that reads the loads' registers reads it as another
    // pointer, a cell that holds what they need, the loads, and the pages
    // and low parts that only form them, read that one: no site reads the
    // register for this pointer's own sake.
    Symbol *via = nullptr;
    bool moves = !g.uses.empty() && !g.record;
    for (auto [p, i] : moves ? ArrayRef(g.lows) : none)
      moves &= is_contained(g.loads, std::pair(p, i));
    for (auto [p, i] : moves ? ArrayRef(g.uses) : none) {
      const Relocation &r = outs[p][i];
      moves &= r.is(Mode::Apply) && r.sym && r.sym != ptr &&
               (!via || via == r.sym) && isPointer(file->symtab, r.sym);
      via = r.sym;
    }
    for (auto [p, i] : moves ? ArrayRef(g.loads) : none)
      outs[p][i].sym = via;
    for (auto [p, i] : moves ? ArrayRef(g.pages) : none)
      outs[p][i].sym = via;
    ptr = moves ? via : ptr;
    // A load gives its register what the sites reading it need: nothing,
    // where it may go; the page of what they reach; and else the value, what
    // the link knows
    // or what it reads from the pointer, which the image then holds. A load
    // that gives a page goes whole with the site directly after it where
    // that site reaches its target from where it runs, which it may where
    // every site of the pointer reads the load before it alone: else another
    // may read this one's register.
    for (auto [p, i] : g.loads) {
      Relocation &r = outs[p][i];
      const SectionChunk &sc = *parts[p];
      if (r.is(Mode::Const))
        continue;
      Mode mode =
          page && !apart ? Mode::Page
          : !kept && target.hasForm(target.getSite(sc, i, r), Mode::Dead)
              ? Mode::Dead
          : r.is(Mode::Dead) ? Mode::Direct
                             : Mode::Apply;
      setMode(r, mode, mode != Mode::Page ? r.sym : page);
      if (uint8_t demand = r.is(Mode::Apply)                    ? Demand::Read
                           : r.is(Mode::Direct) && r.sym->split ? Demand::Cell
                                                                : 0)
        found.demand[r.sym] |= demand;
      if (!r.is(Mode::Page))
        continue;
      shared->loads.push_back({parts[p], i});
      const Relocation *next =
          i + 2 < outs[p].size() ? &outs[p][i + 2] : nullptr;
      r.rung = !target.getSite(sc, i, r).keeps &&
               !(own && next && next->offset == r.offset + 8 &&
                 next->is(Mode::Direct) && hasArm64OwnFold(next->type) &&
                 sc.getRelocs()[i + 2].SymbolTableIndex ==
                     sc.getRelocs()[i].SymbolTableIndex);
    }
    // The instructions that take an offset in a page of the symbol take
    // their forms only where all of them reach one thing, any page being one
    // that any of them may read; and its page is that of what they reach, a
    // page nothing reads going. A load that is dead, and one of a constant,
    // read no page.
    Mode all = Mode::None;
    Symbol *reached = ptr;
    bool agree = true;
    for (auto [p, i] : g.lows)
      if (const Relocation &r = outs[p][i];
          !r.is(Mode::Dead) && !r.is(Mode::Const)) {
        agree &= all == Mode::None || (r.is(all) && r.sym == reached);
        all = r.getMode();
        reached = r.sym;
      }
    if (!agree || (g.fixed && all != Mode::None && all != Mode::Apply)) {
      all = Mode::Apply;
      reached = ptr;
      for (auto [p, i] : g.lows)
        if (Relocation &r = outs[p][i];
            !r.is(Mode::Apply) && !r.is(Mode::Dead) && !r.is(Mode::Const)) {
          setMode(r, Mode::Apply, ptr);
          found.demand[ptr] |= Demand::Read;
        }
    }
    // A page that no instruction of its function takes an offset in is read
    // where the link does not see, so it stays as compiled, and the image
    // holds what it names.
    if (g.lows.empty() && !g.pages.empty()) {
      all = Mode::Apply;
      found.demand[ptr] |= Demand::Cell;
    }
    // The page of a constant that its loads add the rest of holds the
    // constant's low bits.
    bool split =
        all == Mode::Indirect && isa_and_nonnull<DefinedAbsolute>(reached);
    for (auto [p, i] : g.pages) {
      Relocation &r = outs[p][i];
      setMode(r,
              all == Mode::None ? Mode::Dead
              : split           ? Mode::Const
                                : all,
              reached);
      // A page that no low part reads may be read where the link does not
      // see, so it keeps the gate it waits on.
      r.gates = g.waits || g.lows.empty() ? r.gates : 0;
    }
  }

  for (uint32_t p = 0; p != parts.size(); ++p)
    if (!outs[p].empty())
      found.relocs.push_back({parts[p], std::move(outs[p])});
}

// Whether the scan decides anything of sc in the pass over code, or in the
// one over data. Debug information describes the image and asks nothing of
// it: its fields are applied as they are, and keep no cell or stub.
static bool isScanned(const SectionChunk &sc, bool code) {
  return sc.live && !sc.isCodeView() && !sc.isDWARF() &&
         bool(sc.getOutputCharacteristics() & IMAGE_SCN_CNT_CODE) == code;
}

// Scans the live sections of file that are code, or those that are not: all
// of them, or those among only, which joined the image after the rest.
static void scanObject(ObjFile &file, bool code, Found &found,
                       const SmallPtrSetImpl<SectionChunk *> *only) {
  // Where an object keeps its functions' cold parts in one section of their
  // own, a register crosses between any two of its sections that are no
  // COMDAT's, and they are one function.
  bool joins = false;
  for (Chunk *c : code ? file.getChunks() : ArrayRef<Chunk *>())
    if (auto *sc = dyn_cast<SectionChunk>(c))
      joins |= !sc->isCOMDAT() && sc->getSectionName() == ".text$split";
  // A function's code is a section and those associative to it, which may
  // stay where the link left the section itself out; a section of data is
  // one of its own.
  SmallVector<SectionChunk *, 2> parts, joined;
  for (Chunk *c : file.getChunks()) {
    auto *sc = dyn_cast<SectionChunk>(c);
    if (!sc || (only && !only->count(sc)) ||
        (code && sc->selection == IMAGE_COMDAT_SELECT_ASSOCIATIVE))
      continue;
    SmallVector<SectionChunk *, 2> &into =
        joins && !sc->isCOMDAT() ? joined : parts;
    if (isScanned(*sc, code))
      into.push_back(sc);
    for (SectionChunk &child : sc->children())
      if (code && isScanned(child, true))
        into.push_back(&child);
    if (!parts.empty())
      scanFunction(parts, found);
    parts.clear();
  }
  if (!joined.empty())
    scanFunction(joined, found);
}

// Tells an object that states no sites, or with no object the roots, that
// the image defines what it took for an import and still reads through the
// link's own pointer: once for each pointer, and not of a pointer to the
// default of a weak reference or of one the image's start-up writes.
static void reportLocalImport(COFFLinkerContext &ctx, const InputFile *file,
                              Symbol *sym) {
  auto *li = dyn_cast<DefinedLocalImport>(sym);
  if (!li || !li->getChunk()->reported ||
      !ctx.config.warnLocallyDefinedImported ||
      ctx.symtab.getAux(sym).isMade() ||
      !ctx.localImportsReported.insert({file, sym}).second)
    return;
  Defined *to = li->getChunk()->getTarget();
  Warn(ctx) << (file ? toString(file) : "<root>")
            << ": locally defined symbol imported: " << to << " (defined in "
            << toString(to->getFile()) << ") [LNK4217]";
}

// Scans every object: all of its live sections, or those among only. Those
// of data go first, since what a word holds decides how code may read it.
static void scanObjects(COFFLinkerContext &ctx,
                        const SmallPtrSetImpl<SectionChunk *> *only) {
  ArrayRef<ObjFile *> files = ctx.objFileInstances;
  std::vector<std::pair<SectionChunk *, uint32_t>> interior;
  std::vector<std::tuple<SectionChunk *, uint32_t, SectionChunk *>> addressed;
  DenseSet<Symbol *> crossed;
  // A wide executable's thread-locals lie at no constant offset from the
  // thread pointer, which the link reports once, with their size.
  bool tpOff = false;
  for (bool code : {false, true}) {
    std::vector<Found> found(files.size());
    parallelFor(0, files.size(),
                [&](size_t i) { scanObject(*files[i], code, found[i], only); });
    // In input order, so that what the image holds depends on no thread.
    for (size_t k = 0; k != files.size(); ++k) {
      Found &f = found[k];
      for (auto [sym, bits] : f.demand) {
        files[k]->symtab.symAux[sym].demand |= bits | Demand::Named;
        if ((bits & Demand::Read) && !files[k]->typed)
          reportLocalImport(ctx, files[k], sym);
      }
      ctx.callbacks |= files[k]->callbacks;
      if (f.tpOff && ctx.tlsForm == TlsForm::ExeWide && !tpOff) {
        tpOff = true;
        Err(ctx) << "TPOFF relocations need a thread-local place, which an "
                    "executable has only for thread-locals of up to "
                 << TP_BLOCK << " bytes; it has " << ctx.tlsSize;
      }
      for (auto [tl, fromTP] : f.crossed)
        if (crossed.insert(tl).second)
          Err(ctx) << "thread-local model mismatch: " << tl
                   << "\n>>> defined in the "
                   << (fromTP ? "loader's" : "image's") << " template by "
                   << tl->getFile() << "\n>>> reached "
                   << (fromTP ? "from the thread pointer"
                              : "through _tls_index")
                   << " by " << files[k];
      for (size_t w = 0; w != numWriters; ++w)
        llvm::append_range(ctx.words[w], f.words[w]);
      // A section's record is made here, since another thread may read the
      // records of its object while the scan runs.
      for (auto &[sc, relocs] : f.relocs) {
        SectionAux &s = sc->allocateAux();
        s.relocs = std::move(relocs);
        if (!sc->resizable)
          continue;
        s.resize = std::make_unique<Resize>();
        s.resize->relocDeltas.assign(s.relocs.size(), 0);
        s.resize->size = sc->getContents().size();
        ctx.resized.push_back(sc);
      }
      llvm::append_range(ctx.guarded, f.guarded);
      for (auto [sc, offset] : f.placed)
        sc->allocateAux().spanAddends[offset] = 0;
      llvm::append_range(ctx.pageGroups, f.shared);
      llvm::append_range(interior, f.interior);
      llvm::append_range(addressed, f.addressed);
    }
    // A section that holds the address of a function of a DLL that loads at
    // its first call is bound only once that DLL has loaded, and so is one
    // that holds the address of such a section, from which code reaches the
    // first. What code reads of either it reads behind the DLLs' gates, so a
    // name that such a section defines parts its address from the rest.
    if (code || only || ctx.words[size_t(WordWriter::Delay)].empty())
      continue;
    StringMap<const ImportFile *> dlls;
    for (const Word &w : ctx.words[size_t(WordWriter::Delay)]) {
      SectionAux &bound = cast<SectionChunk>(w.chunk)->allocateAux();
      const ImportFile *file = cast<DefinedImportData>(w.target)->file;
      file = dlls.try_emplace(StringRef(file->dllName).lower(), file)
                 .first->second;
      if (!llvm::is_contained(bound.delayDlls, file))
        bound.delayDlls.push_back(file);
      bound.delayWords.push_back(w.offset);
    }
    // Each section passes its DLLs to the sections of data whose words hold
    // its address, and so its word there, once, until none gains one.
    BitVector passed(addressed.size());
    bool grew;
    do {
      grew = false;
      for (size_t k = 0; k != addressed.size(); ++k) {
        auto [sc, offset, place] = addressed[k];
        const SectionAux *from = place->getAux();
        if (!from || from->delayDlls.empty())
          continue;
        SectionAux &bound = sc->allocateAux();
        if (!passed[k])
          bound.delayWords.push_back(offset);
        passed.set(k);
        for (const ImportFile *file : from->delayDlls)
          if (!llvm::is_contained(bound.delayDlls, file)) {
            bound.delayDlls.push_back(file);
            grew = true;
          }
      }
    } while (grew);
    for (ObjFile *obj : files) {
      for (SectionAux &bound : obj->sectionAux)
        llvm::sort(bound.delayWords);
      // A weak alias of such a name is a copy of it, which another object may
      // hold, and which parts the same way unless it follows its default.
      for (Symbol *s : obj->getSymbols())
        if (auto *d = dyn_cast_or_null<DefinedRegular>(s);
            d && (d->getChunk()->file == obj || !d->split) &&
            d->getChunk()->getAux() &&
            !d->getChunk()->getAux()->delayDlls.empty()) {
          split(obj->symtab, d, d, d);
          obj->symtab.symAux[d].gated = true;
        }
    }
  }
  // An address inside what a DLL provides is the address of the name the
  // DLL exports for that offset, which the site then names. With no such
  // name, a word of data holds the address of data plus the offset, which
  // the image's fill writes from the import's entry. The name may have to be
  // read from its library, which only one thread does.
  for (auto [sc, i] : interior) {
    const coff_relocation &rel = sc->getRelocs()[i];
    Relocation &r = sc->getAux()->relocs[i];
    auto *imp = cast<DefinedImportData>(r.sym);
    StringRef name = imp->getName().substr(strlen("__imp_"));
    int64_t addend = sc->getAddend(rel);
    DefinedImportData *inner = nullptr;
    for (const char *kind : {"$so", "$ap"})
      if (!inner && addend >= 0 &&
          (inner = sc->file->symtab.findImport(imp->getName() + kind +
                                                   Twine(addend),
                                               "an address inside " + name)) &&
          !inner->getDLLName().equals_insensitive(imp->getDLLName()))
        inner = nullptr;
    r.sym = inner ? inner : imp;
    // An import named only through addresses inside it is not in the image;
    // its symbol lies at the first of them, for the map and debug records.
    if (inner && !imp->file->location) {
      imp->file->location = sc;
      imp->file->offset = r.offset;
    }
    if (r.is(Mode::Word) &&
        (inner || imp->file->hdr->getType() != IMPORT_CODE)) {
      r.rung = uint8_t(inner ? inner->file->getWriter() : WordWriter::Fill);
      ctx.words[r.rung].push_back({sc, r.offset, r.sym, inner ? 0 : addend});
    } else if (inner) {
      sc->file->symtab.symAux[inner].demand |= Demand::Read;
    } else {
      Err(ctx) << getPlace(*sc, rel, getRelocRow(sc->getMachine(), rel.Type))
               << " addresses " << name << "+" << addend << ", but "
               << imp->getDLLName() << " exports neither " << name << "$so"
               << addend << " nor " << name << "$ap" << addend;
    }
  }
  // An import that a word of data names keeps its lookup and its name, and
  // the fill reads the pointer of one that it computes a word from.
  for (size_t w = 0; w != numWriters; ++w)
    for (const Word &word : ctx.words[w])
      ctx.symtab.symAux[word.target].demand |=
          Demand::InWord | (w == size_t(WordWriter::Fill) ? Demand::Read : 0);
}

bool lld::coff::scanRelocations(COFFLinkerContext &ctx) {
  // A section that ICF folded away passes the places its loops bar to the
  // one that stands for it, which then begins where neither's loops cross a
  // line, while a place is left that serves both.
  for (ObjFile *file : ctx.objFileInstances)
    for (size_t i = 0; i != file->sectionAux.size(); ++i) {
      uint8_t barred = file->sectionAux[i].barred;
      SectionChunk *to = file->sectionAux[i].sc->repl;
      if (!barred || to == file->sectionAux[i].sc)
        continue;
      SectionAux &kept = to->allocateAux();
      if ((kept.barred | barred) != 15)
        kept.stated = kept.barred = kept.barred | barred;
    }
  // An image that holds code of two machines binds as its objects were
  // compiled, and holds no word that the loader binds in place: the first
  // word of a typed object that holds the address of an import is told.
  if (ctx.hybridSymtab || isArm64EC(ctx.config.machine)) {
    for (ObjFile *file : ctx.objFileInstances)
      for (Chunk *c : file->typed ? file->getChunks() : ArrayRef<Chunk *>()) {
        auto *sc = dyn_cast<SectionChunk>(c);
        if (!sc || !sc->live || sc->isCodeView() || sc->isDWARF())
          continue;
        for (const coff_relocation &rel : sc->getRelocs()) {
          Symbol *sym = sc->getRelocTarget(rel);
          const RelocRow *row = getRelocRow(sc->getMachine(), rel.Type);
          if (!sym || isPointer(file->symtab, sym) || !row ||
              row->Site != RelocSite::Word ||
              !bind(file->symtab, sym, Need::Address).cell)
            continue;
          Err(ctx) << file << ": " << sc->getSectionName()
                   << " holds the address of an import, __imp_" << sym
                   << ", in a word of data, which the loader binds in place "
                      "only in an x64 or ARM64 image";
          return false;
        }
      }
    // Nor does it hold the fill, which binds a typed image's import from the
    // executable and its weak imports.
    for (ImportFile *file : ctx.importFileInstances)
      if (ctx.typedImage && file->referenced &&
          file->getWriter() == WordWriter::Fill) {
        Err(ctx) << file << ": " << file->externalName << " is "
                 << (file->weak ? "a weak import"
                                : "an import from the executable")
                 << ", which the image binds as it starts only in an x64 or "
                    "ARM64 image";
        return false;
      }
    return false;
  }
  if (!ctx.scanDecides)
    return false;
  llvm::TimeTraceScope timeScope("Scan relocations");
  const Configuration &config = ctx.config;
  // A function of a DLL that loads at its first call keeps the DLL's own
  // address in the image, behind a gate, where an object may take that
  // address. Elsewhere, and in an image that cannot keep it, the address is
  // the stub's, as link.exe has it, at the cost of no gate: an image with no
  // typed object, which loads no address from an import's entry; one whose
  // delay-load tables the loader's unprotected path binds, a word a call;
  // one that unloads such DLLs, and so restores the tables; and a DLL the
  // user names.
  auto *unload = dyn_cast_or_null<Defined>(
      ctx.symtab.findUnderscore("__FUnloadDelayLoadedDLL2"));
  bool owns = ctx.typedImage && ctx.symtab.delayResolve &&
              getDelayIatPlacement(ctx) != DelayIatPlacement::Data &&
              !(config.delayUnload && unload && unload->isLive());
  for (ImportFile *file : ctx.importFileInstances)
    if (owns && file->addressTaken && file->thunkSym && file->referenced &&
        file->getWriter() == WordWriter::Delay &&
        !config.delayNoCanonical.contains(StringRef(file->dllName).lower()))
      file->ownAddress = true;
  scanObjects(ctx, nullptr);
  for (Symbol *root : config.gcroot)
    reportLocalImport(ctx, nullptr, root);
  // What binds a DLL's functions for a site that waits on them is part of
  // the image only where a site or a word does, and what it brings into the
  // image has sites of its own. So is the runtime's entry that computes the
  // words only the image can: it runs before the entry the image was linked
  // with, which it jumps to, and where the image has callbacks that the
  // loader runs before any entry, as the first of them.
  SmallVector<Symbol *, 4> late;
  // An entry that binds imports by name holds the search for them, which no
  // other image needs but a DLL that reaches a vague entity, its own or
  // another image's, through a pointer that takes the instance the program
  // shares, or holds the name word of a type_info object that does.
  bool searches = false, cells = false;
  for (const auto &[entity, at] : ctx.offers)
    searches |= config.dll && (entity.Flags & LinkImageEntityPreemptible);
  for (ImportFile *file : ctx.importFileInstances) {
    bool wanted = (file->symtab.getAux(file->impSym).demand |
                   file->symtab.getAux(file->thunkSym).demand) &
                  ~Demand::Named;
    const COFFLinkImage::Entity *kept =
        wanted && config.dll && file->impSym
            ? file->getKept(file->impSym->getName().substr(strlen("__imp_")))
            : nullptr;
    searches |= (kept && (kept->Flags & LinkImageEntityPreemptible)) ||
                (wanted && file->getWriter() == WordWriter::Fill);
    // A DLL's import of an overridable default is a cell of its fill.
    cells |= wanted && config.dll && file->getWriter() == WordWriter::Loader &&
             file->symtab.findOverrideSlot(file->externalName) >= 0;
    if (wanted && file->weak && file->image && file->image->delayed)
      Err(ctx) << "/delayload:" << file->dllName
               << ": only weak references name " << file->externalName
               << ", which this would make a dependency; refer to it "
                  "strongly";
  }
  // So would an export of an import that only weak references name.
  for (Export &e : ctx.symtab.exports) {
    Symbol *s = e.sym;
    if (auto *thunk = dyn_cast_or_null<DefinedImportThunk>(s))
      s = thunk->wrappedSym;
    if (auto *imp = dyn_cast_or_null<DefinedImportData>(s);
        imp && imp->file->weak)
      Err(ctx) << "/export:" << e.name << ": only weak references name "
               << imp->getExternalName() << ", imported from "
               << imp->getDLLName()
               << ", which this would make a dependency; refer to it "
                  "strongly";
  }
  bool fills =
      searches || cells || !ctx.words[size_t(WordWriter::Fill)].empty();
  // So are the words of what the link makes for a name that a site names.
  for (auto &[sym, aux] : ctx.symtab.symAux)
    fills |= !aux.words.empty() && aux.demand;
  bool callbacks =
      fills && (ctx.callbacks ||
                (!config.dll && isa_and_nonnull<Defined>(
                                    ctx.symtab.findUnderscore("_tls_used"))));
  std::string name = std::string(config.dll ? "__llvm_fill_dll"
                                            : "__llvm_fill_exe") +
                     (searches ? "_imports" : ""),
              tls = searches ? "__llvm_fill_imports_tls" : "__llvm_fill_tls";
  auto *fill = dyn_cast_or_null<DefinedRegular>(ctx.symtab.find(name));
  auto *callback = dyn_cast_or_null<DefinedRegular>(ctx.symtab.find(tls));
  Symbol *entry =
      config.noEntry ? ctx.symtab.find("__llvm_fill_true") : ctx.symtab.entry;
  StringRef missing = !fill                             ? StringRef(name)
                      : callbacks && !callback          ? StringRef(tls)
                      : isa_and_nonnull<Defined>(entry) ? ""
                                                        : "__llvm_fill_true";
  if (fills && !missing.empty()) {
    Err(ctx) << "the image binds or computes words as it starts, which needs "
                "the runtime's "
             << missing << "; link the builtins library";
    fills = false;
  } else if (fills) {
    // The fill opens read-only memory, so nothing but the loader calls it.
    for (ObjFile *obj : ctx.objFileInstances)
      if (obj != fill->getFile() && llvm::is_contained(obj->getSymbols(), fill))
        Err(ctx) << obj << ": refers to " << fill->getName()
                 << ", which the loader calls, and nothing else may name";
    ctx.symtab.find("__llvm_fill_target")
        ->replaceKeepingName(entry, sizeof(SymbolUnion));
    ctx.symtab.entry = fill;
    ctx.config.noEntry = false;
    late.push_back(fill);
    if (callbacks)
      late.push_back(callback);
  }
  // A callback that the image does not run as its first is none of its
  // callbacks, though a link that collects no garbage keeps every section.
  for (const char *other : {"__llvm_fill_tls", "__llvm_fill_imports_tls"}) {
    auto *d = dyn_cast_or_null<DefinedRegular>(ctx.symtab.find(other));
    if (d && !(fills && callbacks && d == callback))
      for (SectionChunk &c : d->getChunk()->children())
        c.live = false;
  }
  if (!ctx.guarded.empty() || !ctx.delayGates.empty() ||
      !ctx.words[size_t(WordWriter::Delay)].empty()) {
    if (isa<Defined>(ctx.symtab.delayResolve))
      late.push_back(ctx.symtab.delayResolve);
    else
      Err(ctx) << "the address of a delay-loaded function is its DLL's own, "
                  "which needs "
               << ctx.symtab.delayResolve->getName()
               << "; link the builtins library, or keep the thunk's with "
                  "/delay:nocanonical:<dll>";
  }
  SmallVector<SectionChunk *, 8> added;
  if (!late.empty())
    markLive(ctx, late, &added);
  if (!added.empty()) {
    SmallPtrSet<SectionChunk *, 8> only(added.begin(), added.end());
    scanObjects(ctx, &only);
  }
  // A direct call or jump of typed code whose destination begins with an
  // unconditional jump that its object states goes where that jump goes, as
  // on lld/ELF; a jump that Windows rewrites to the body it selects ends the
  // way, and a branch whose field it could rewrite takes that body as such a
  // field, any other stays. The jumps are found first and the branches
  // retargeted in object order, so that a cycle ends at one place in every
  // link. An ARM64 branch keeps what it reached, which it reaches again where
  // its new destination lies out of its reach.
  DenseMap<std::pair<const SectionChunk *, uint64_t>, Relocation *> jumps;
  SmallVector<std::pair<SectionChunk *, size_t>, 0> branches;
  for (ObjFile *file : ctx.objFileInstances)
    for (Chunk *c : file->typed ? file->getChunks() : ArrayRef<Chunk *>()) {
      auto *sc = dyn_cast<SectionChunk>(c);
      SectionAux *s = sc && sc->live ? sc->getAux() : nullptr;
      for (size_t i = 0; s && i != s->relocs.size(); ++i) {
        Relocation &r = s->relocs[i];
        const coff_relocation &rel = sc->getRelocs()[i];
        const RelocRow *row = getRelocRow(sc->getMachine(), r.type);
        auto *d = dyn_cast_or_null<DefinedRegular>(r.sym);
        bool rewritten =
            r.is(Mode::Word) && WordWriter(r.rung) == WordWriter::Kernel;
        if (!row || row->Site != RelocSite::Branch ||
            !(r.is(Mode::Apply) || rewritten) || !d || isOwnEntry(rel) ||
            sc->getAddend(rel))
          continue;
        // An x86-64 jump of a byte that keeps its size reaches no farther.
        bool fixed = sc->getMachine() == AMD64 &&
                     getRelocField(*row, r.type) != RelocField::S32 &&
                     getTarget(AMD64).getSite(*sc, i, r).keeps;
        if (r.is(Mode::Apply) && !file->symtab.getAux(d).selected && !fixed)
          branches.push_back({sc, i});
        // A jump in code that may be written is no way to follow.
        if (getRelocFamily(r.type) == IMAGE_REL_LLVM_JUMP &&
            getJump(r.type - IMAGE_REL_LLVM_JUMP).Shape == JumpShape::Jmp &&
            (sc->getOutputCharacteristics() &
             (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_WRITE)) ==
                IMAGE_SCN_MEM_EXECUTE)
          jumps.try_emplace(
              {sc, r.offset - getSiteExtent(sc->getMachine(), r.type,
                                            rel.SymbolTableIndex)
                                  .Before},
              &r);
      }
    }
  auto jumpAt = [&](Relocation &r, uint64_t) {
    auto *d = cast<DefinedRegular>(r.sym);
    return std::make_pair(
        r.is(Mode::Word) ? nullptr
                         : jumps.lookup({d->getChunk()->repl, d->getValue()}),
        uint64_t(0));
  };
  for (auto &branch : branches) {
    SectionChunk *sc = branch.first;
    Relocation &r = sc->getAux()->relocs[branch.second];
    bool amd64 = sc->getMachine() == AMD64;
    redirectBranchToBranch(r, 0, jumpAt, [&](Relocation &, Relocation &to) {
      if (to.is(Mode::Word)) {
        if (getRelocField(*getRelocRow(sc->getMachine(), r.type), r.type) !=
            (amd64 ? RelocField::S32 : RelocField::Br26))
          return;
        r.mode = uint8_t(Mode::Word);
        r.rung = uint8_t(WordWriter::Kernel);
        ctx.words[size_t(WordWriter::Kernel)].push_back(
            {sc, r.offset, to.sym, 0});
      } else if (!amd64) {
        ctx.retargets.try_emplace(&r, r.sym);
      }
      r.sym = to.sym;
    });
  }
  return true;
}
