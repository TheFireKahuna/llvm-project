//===- Binding.h ------------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// How a reference gets its symbol's value. A site, an instruction or a word
// that a relocation names, wants its symbol's address, its body or its
// contents, and was compiled to hold that value itself or to read it from a
// pointer. The link knows a value, or knows who writes it once the image is
// loaded. A site that holds what the link knows is applied; one that reads
// through a pointer what the link knows takes its direct form; one that holds
// what the link does not know reads a cell, calls a stub, or is itself the
// word its writer writes.
//
// The stages follow lld/ELF's. Binding says who provides each name. The scan
// gives every relocation a mode and a target and records what the image must
// hold for it. Providing makes those cells, stubs and words. Layout chooses
// each site's size. Writing encodes the sites and lists each writer's words.
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_BINDING_H
#define LLD_COFF_BINDING_H

#include "lld/Common/LLVM.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/PointerIntPair.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/Object/COFF.h"
#include <memory>
#include <optional>
#include <vector>

namespace lld::coff {
class ArchiveFile;
class Blob;
class Chunk;
class COFFLinkerContext;
class Defined;
class DefinedRegular;
class ImportFile;
class InputFile;
class ObjFile;
class OutputSection;
class SectionChunk;
class Symbol;
class SymbolTable;

//===----------------------------------------------------------------------===//
// Binding: who provides a name.
//===----------------------------------------------------------------------===//

// Who gives a word its value, and so when the value is known: the link, or
// what writes the image once it is mapped. The order is that of the words'
// tables in the image.
enum class WordWriter : uint8_t { Link, Loader, Delay, Fill, Kernel };
constexpr size_t numWriters = 5;

// What a site wants of the entity it names: its address, which every image
// must agree on; its body, to run or to enter; or its contents, which any
// identical copy gives.
enum class Need : uint8_t { Address, Body, Value };

// How the image gets what a site needs: the definition, where the link knows
// it, or else the cell that a writer fills with it. Neither is the constant
// zero of a name that nothing defines.
struct Facet {
  Defined *here = nullptr;
  Symbol *cell = nullptr;
  // The code through which a call or jump reaches what the cell names, where
  // the provider is another image.
  Symbol *stub = nullptr;
  WordWriter writer = WordWriter::Link;
  // What the site reaches holds its value only once a DLL is loaded, which a
  // site that reads it or takes its address first ensures.
  bool gated = false;

  bool isZero() const { return !here && !cell; }
};

// What the image gives a site that names sym, an entity or a pointer to one,
// and needs that of it. Valid from the end of symbol resolution on, before
// and after LTO.
Facet bind(const SymbolTable &symtab, Symbol *sym, Need need);

// Whether sym is a pointer to an entity, which a site may read or may name
// for the pointer's own sake.
bool isPointer(const SymbolTable &symtab, Symbol *sym);

// States that sym's needs part ways: what a site that needs its address names
// in its place, sym itself, another definition, an import, or a pointer of
// the link's own that the image's fill writes; and what one that needs its
// body or its contents does, where that is not what provides the address.
void split(SymbolTable &symtab, Symbol *sym, Symbol *address,
           Symbol *body = nullptr, Symbol *value = nullptr);

// Settles what each name is to the image once resolution has: the names the
// image exports for what its objects state of them, and the vague entities
// and the replacements of overridable defaults whose needs part ways, from
// the facts the inputs state and the images the link imports from. Runs
// before LTO where the link has bitcode, which is told what the image exports
// and keeps, and once LTO's objects have replaced the bitcode.
void bindNames(COFFLinkerContext &ctx);

// Each settles, once every object is one that the link can lay out, and in
// this order before liveness, what a site reaches that the names alone do not
// state: what stands for each overridable default that has a slot; the body
// of each function that Windows selects; the copy of the cell through which
// another image's function whose resolver chooses its body is called.
void bindDefaults(COFFLinkerContext &ctx);
void bindChosenBodies(COFFLinkerContext &ctx);
void bindCellCopies(COFFLinkerContext &ctx);

// A name the link defines for a KCFI type, in the grammar that the compiler
// names them by.
using TypeName = llvm::COFF::KCFITypeName;

// How the code of an image whose objects own their thread-locals' model
// reaches them: through the place and key that the runtime gives a DLL of
// more than a block of them (Wide) or an executable of as many (ExeWide),
// through the place it gives a smaller DLL (Direct), or at a place from the
// thread pointer that the link knows and an instruction can add (Place).
enum class TlsForm : uint8_t { None, Wide, Direct, Place, ExeWide };

// Lays out the thread-local template of an image with typed objects, once it
// is known what is live; settles the form of the image's own thread-locals
// from the template's size, and their place from the thread pointer where the
// link knows that; and makes the word of that place.
void placeThreadLocals(COFFLinkerContext &ctx);

// Makes, once the place word is, the records through which other images
// reach the image's thread-locals, and the words that hold the offsets from
// the thread pointer that the link does not know.
void makeThreadLocalRecords(COFFLinkerContext &ctx);

// The constant that a site holds in place of sym: the value of an absolute
// symbol, the place among the image's thread-locals of one that lies in
// their template, and zero of any other.
uint64_t getConstant(const COFFLinkerContext &ctx, const Symbol *sym);
// The start of the loader's thread-local template where it holds rva, which
// a section-relative value counts from, as link.exe counts one: from the
// template's first chunk up to its last group, or to the end the link
// defines.
std::optional<uint64_t> getLoaderTlsStart(const COFFLinkerContext &ctx,
                                          uint64_t rva);

// How far the image shares what sym names with the images loaded with it. A
// vague entity, which the inputs state as a variable, a function whose
// address matters, a type_info object or a thread-local's record, is the
// image's alone where it is hidden or a version script or --exclude-libs
// makes it local; else the image shows it, and another image's instance may
// stand for the image's own where its visibility is the default and it is
// unique or no -Bsymbolic or dynamic list binds it in a DLL: ELF's rule for a
// symbol that another object may preempt. Any other name is none.
enum class Scope : uint8_t { None, Local, Bound, Preemptible };
Scope getScope(SymbolTable &symtab, Symbol *sym);

// Settles, once it is known what is live, what the image keeps of the vague
// entities and so what it shows the images loaded with it: the instances a
// DLL exports for importers to take in place of their own, those of other
// images that it passes on, the entries of the table in which the fills of
// other images find its instances, and what its import library states of it.
void showEntities(COFFLinkerContext &ctx);

// Once the image shows its entities: reports the entities that two images
// loaded together each keep an instance of, checks that the copies joined to
// an owner are one definition with it, and has an executable import the
// owner's instance where two images loaded with it keep one.
void joinEntities(COFFLinkerContext &ctx);

// Names, once what the image's fill computes is known, the images among
// which the fill binds, each with a digest of its record.
void nameImages(COFFLinkerContext &ctx);

// An image that a process loads with the one the link makes, and that one
// itself. The link holds one of each name, however many libraries state it.
struct LoadedImage {
  // What its library states of it: its name, what it keeps of the vague
  // entities, and what it states of itself; of an image that no library
  // states, its name alone. The images it imports from are in imports.
  llvm::object::COFFLinkImage stated;
  // The images it imports from, each with whether it loads that one only at
  // a first call.
  llvm::SmallVector<llvm::PointerIntPair<LoadedImage *, 1, bool>, 4> imports;
  // Whose statement that is: its own library's, which stands before
  // another's.
  enum : uint8_t { Unstated, Restated, Own } by = Unstated;
  // The library that states it as its own, whose members import from it.
  ArchiveFile *library = nullptr;
  // Its name in lower case, by which the link holds it; and whether the
  // link loads it only at a first call and whether -ignore-offers names it.
  StringRef key;
  bool delayed = false, ignored = false;
  // Where a process that loads the link's image reaches this one, the link's
  // own being 0, and NotLoaded where it reaches it not at all.
  enum : uint32_t { NotLoaded = ~0u };
  uint32_t order = NotLoaded;
  // The KCFI types that its code range holds, each with how many of its
  // functions lie there.
  std::vector<std::pair<uint32_t, uint32_t>> code;
  // What it keeps, by name, but for what is hidden, which is no one else's;
  // index() lists it once the image's statement is known.
  llvm::DenseMap<StringRef, const llvm::object::COFFLinkImage::Entity *> kept;
  void index();
};

// An image's copy of a vague entity: the image, and what it states of the
// copy.
struct Copy {
  LoadedImage *image = nullptr;
  const llvm::object::COFFLinkImage::Entity *entity = nullptr;
};

//===----------------------------------------------------------------------===//
// The scan: what each site does.
//===----------------------------------------------------------------------===//

// What the link does at a relocation.
enum class Mode : uint8_t {
  // Writes the field as its type says.
  Apply,
  // Writes nothing: a marker, or a field that another site's form covers.
  None,
  // The instruction goes: nothing reads what it computed.
  Dead,
  // A site compiled to read a pointer holds the value itself.
  Direct,
  // A site compiled to hold the value reads it from a cell.
  Indirect,
  // The value is a constant the instruction takes as an immediate.
  Const,
  // The field is the word that its writer fills.
  Word,
  // A site compiled to read a pointer gives its register the page of what
  // the pointer names, in which the sites that read the register count
  // their offsets.
  Page,
};

constexpr uint8_t bit(Mode mode) { return 1 << unsigned(mode); }

// A relocation as the link applies it. A section keeps these only where the
// scan decided something of it.
struct Relocation {
  uint32_t offset;
  uint16_t type;
  uint8_t mode : 3;
  // The encoding layout chose of the site's forms, smallest first; of a
  // word, its WordWriter.
  uint8_t rung : 3;
  // The site's offset is counted in the page of its target plus the least
  // offset of its group, which is that of the target plus its own: its field
  // holds the low 12 bits of the sum.
  uint8_t biased : 1;
  // Of an instruction that reads two registers, one of which its form no
  // longer reads: the one it keeps is the second. Of an access, that it
  // reads its target itself where it can, and its register where not.
  uint8_t second : 1;
  // The DLLs that the site first has loaded, since what it reads or takes
  // the address of holds its value only once they are.
  uint8_t gates;
  Symbol *sym;

  Mode getMode() const { return Mode(mode); }
  bool is(Mode m) const { return mode == uint8_t(m); }
};

// The sites of one pointer in a function whose accesses may count their
// offsets in a page that the pointer's loads give: the pointer, what they
// reach, the loads and the accesses, each a section and the index of its
// relocation. The layout decides, once it has placed what they reach, whether
// the loads give that page, the page of the target plus the least offset, or
// the address itself, the accesses then staying as compiled.
struct PageGroup {
  Symbol *ptr, *page;
  llvm::SmallVector<std::pair<SectionChunk *, uint32_t>, 2> loads, uses;
};

// What the image must hold for the sites that stay late, by the symbol that
// names it. The scan only ever adds to these, and so may layout.
namespace Demand {
enum : uint8_t {
  // A site names the pointer for its own sake, so the image holds it where
  // its symbol says.
  Cell = 1,
  // A site reads the whole pointer and nothing beside it, which any word
  // that holds the value serves.
  Read = 2,
  // A site transfers to the import's stub.
  Stub = 4,
  // A site may take the function's address.
  AddressTaken = 8,
  // A word of data holds the address, which its writer writes there: the
  // import is the image's, with no pointer of its own for it.
  InWord = 16,
  // A site names the symbol, so the image holds what the link makes for it.
  Named = 32,
  // An unwind record names the function as its language handler, which the
  // unwinder calls unchecked, so no indirect call needs to reach it.
  Handler = 64,
};
} // namespace Demand

// A word of the image that holds an address: a field of a section, a cell
// that code reads, an entry of a table. Its writer lists it, and the link
// writes what that writer expects to find.
struct Word {
  Chunk *chunk;
  uint32_t offset;
  Symbol *target;
  int64_t addend;
  // The writer's own kind of word, as its table states it.
  uint8_t kind = 0;
  // Set by the placement: the word begins a run of adjacent words that one
  // entry of the writer's table covers.
  bool startsRun = false;
  // On the first word of a run that a zero word ends: the words between the
  // run's last and that zero, which hold no import's address.
  uint32_t tail = 0;

  uint64_t getRVA() const;
};
using Words = std::vector<Word>;

// The kinds of a word that the image's own fill computes as it starts, as
// the low six bits of its entry in the list state them: the address a source
// holds plus an offset, the word at that address, what the function there
// returns, an import bound by name, a cell that is looked up in the
// program's tables, a thread-local's offset from the thread pointer, what a
// resolver returns, called as ELF calls one, and another image's cell, once
// that image's initialization, which its fill begins, has begun. A
// cell's use is in the three bits above its kind, in the order the fill
// computes the cells: the pointer through which a DLL reaches a vague
// entity, its own or an import's entry, which takes the instance that the
// program shares; the word of a type_info object that holds its name, which
// takes that of the instance the program shares; and of an overridable
// default, what a call of it reaches, its address in every image, or what
// its own check transfers to, each by its slot in the executable's table. A
// cell's target is the cell: the link's own pointer, an import's entry,
// which has no chunk until the import tables are made, or a type_info
// object.
namespace FillWord {
enum : uint8_t {
  Address,
  Value,
  Init,
  Import,
  Cell,
  TlsOffset,
  Resolver,
  Copy,
  VagueCell = Cell,
  NameCell = Cell | 1 << 3,
  CallCell = Cell | 2 << 3,
  AddressCell = Cell | 3 << 3,
  CheckCell = Cell | 4 << 3
};
} // namespace FillWord

// A function whose body Windows selects as it maps the image, from a decision
// diagram over the processor's capabilities: the body that runs where it
// selects none, the diagram, and the bodies that the diagram's leaves select.
struct Selection {
  Defined *body;
  ArrayRef<uint8_t> diagram;
  SmallVector<Symbol *, 4> candidates;
  // What a call of each candidate reaches; and the stub that the link made
  // in the function's name, where it made one.
  SmallVector<Defined *, 4> bodies;
  Defined *stub = nullptr;
};

// The kinds of a word that holds the address of a function of a DLL loaded at
// its first call: one of a run, which the loader binds as it does the DLL's
// own table, or a word the program can write, which the helper exchanges for
// the address only while it still holds the stub.
namespace DelayWord {
enum : uint8_t { Run, Exchange };
} // namespace DelayWord

// The symbol a site of sc reaches as the image binds it, for what keeps a
// definition alive and for what makes two sections equal.
Symbol *getBound(const SectionChunk &sc,
                 const llvm::object::coff_relocation &r);

// Gives each relocation of each live section its mode and target: those of
// data first, since what a word holds decides how code may read it. False
// where the link has no site to decide, and so nothing to provide.
bool scanRelocations(COFFLinkerContext &ctx);

// Makes what the scan's sites need: marks the cells and stubs that are read,
// lists the late words, and brings in the fill where a word needs it.
void provide(COFFLinkerContext &ctx);

//===----------------------------------------------------------------------===//
// Layout: the size of each site.
//===----------------------------------------------------------------------===//

// The layout of a section whose sites change size: the bytes removed up to
// and at each relocation, less those added. A symbol's place in the section
// is mapped when it is read, so the pass that the linkers share is given no
// anchors to move.
struct Resize {
  struct Anchor {
    uint32_t offset;
    void apply(uint32_t) const {}
  };
  llvm::SmallVector<int32_t, 0> relocDeltas;
  llvm::ArrayRef<Anchor> anchors;
  uint32_t size;
  // Whether the deltas are those of a layout, and not yet the object's.
  bool laidOut = false;
  // Whether the layout is final: every site that may grow reaches a point of
  // its own section, so no address changes it.
  bool settled = false;
  // Of a table, one more than the count of code layouts at which its fields
  // were last decided.
  uint32_t decided = 0;
  // Whether the jump that ended the section went, so that control runs on
  // into the chunk laid out after it.
  bool fallsThrough = false;
};

// A section's relocations hold, beside its object's, the link's own entries
// for what its spans state that the layout sizes: each jump, a LEB128 of a
// table and padding, whose symbol index has this bit and, in the bits below,
// of a jump the point of the section it reaches, as an offset in the object,
// and of padding its span's operand.
constexpr uint32_t OwnEntry = 1u << 31;
inline bool isOwnEntry(const llvm::object::coff_relocation &rel) {
  return rel.SymbolTableIndex & OwnEntry;
}

// A span an object states, decoded once: where its field lies in its
// section, its SpanKind, and the two points of the measured section, as
// offsets in its object, from where the field's distance counts to where it
// reaches. Its field is None where the layout writes no distance there: a
// jump, which is a site, and padding or an addend, whose operand from holds.
struct Span {
  uint32_t offset, from, to;
  uint8_t kind;
  llvm::COFF::RelocField field;

  bool operator==(const Span &o) const {
    return offset == o.offset && from == o.from && to == o.to &&
           kind == o.kind && field == o.field;
  }
};

// A list of the spans an object states: fields of one section, each of which
// holds the distance between two points of another, or of the same.
struct SpanList {
  SectionChunk *fields, *target;
  llvm::SmallVector<Span, 0> spans;
};

// A fact that an object's link records state of the site of one relocation
// of one section, by section number and relocation index.
struct RelocFact {
  uint32_t section;
  uint32_t reloc;
  uint32_t fact;
  uint64_t value;
};

// What the link knows of a section beyond its header, for each section that
// it knows more of. The section's object holds it, and the section holds its
// index; a reference to it stays valid as the object gains others.
struct SectionAux {
  SectionChunk *sc;
  // What the object's link records state of the section: the facts of its
  // sites, in the order of their relocations; the lists of spans whose fields
  // it holds; and by a field's offset, what it adds to its target, where it
  // holds other than that: a field relocated against a section the link may
  // resize that holds none of its target's offset, an ARM64 instruction's,
  // which its span states, and one that reaches a place by the name that
  // lies there, which adds nothing.
  llvm::ArrayRef<RelocFact> facts;
  llvm::ArrayRef<SpanList> spans;
  llvm::DenseMap<uint32_t, int64_t> spanAddends;
  // The loops of the section that a cache line is to keep, as the records
  // list them: for each the distance from the last one's start times 32,
  // plus its size less one.
  llvm::StringRef loops;
  // The places within a 64-byte line, 0, 16, 32 and 48 bytes into it as bits
  // 0 to 3, at which the section may not begin: those the object states, and
  // those of the last layout, in which a loop that a line is to keep would
  // cross one.
  uint8_t stated : 4;
  uint8_t barred : 4;
  // The section is of a vague entity whose instance the image takes from
  // another, and leaves the image whatever refers to it.
  bool preempted = false;
  // The section is an unwind record that the layout folded into another
  // whose bytes were the same, which brings it back once they differ.
  bool folded = false;
  // A name other than its own lies in a compiler's cell for an address, which
  // then stays the pointer.
  bool named = false;
  // The record that ICF folded the section into, where the layout folded
  // that record into another: the section follows it back.
  SectionChunk *foldedFrom = nullptr;
  // The overridable default whose check and own entry the section holds,
  // which read the default's word and take its own address as compiled.
  Symbol *checked = nullptr;
  // The names that lie in the section and whose needs part ways from the
  // place where they lie, which a reference by the section's symbol or by a
  // label to that place makes as one by the name does.
  llvm::SmallVector<Defined *, 0> apart;
  // Where the section lies in the image's own thread-local template.
  std::optional<uint64_t> tlsOffset;
  // The entry of a listed function with a type prefix that the section
  // holds, which no page's first bytes may hold, or 0.
  uint32_t typeEntry = 0;
  // Of a section of data whose words are bound only once DLLs that load at
  // their first call have: the DLLs, each by one of its imports, and the
  // offsets of the words, in order.
  llvm::SmallVector<const ImportFile *, 1> delayDlls;
  llvm::SmallVector<uint32_t, 2> delayWords;
  // What follows a section that holds words in runs, wherever it lies: the
  // zero word that ends its last run, and the end of the pages its group
  // fills.
  llvm::SmallVector<Chunk *, 1> pads;
  // Each relocation's mode and target, where the scan decided something of
  // the section, and its layout where its sites may change size.
  llvm::SmallVector<Relocation, 0> relocs;
  std::unique_ptr<Resize> resize;

  explicit SectionAux(SectionChunk *sc) : sc(sc), stated(0), barred(0) {}
};

// Settles, before any section is laid out, which sites that wait on DLLs
// hold the tests of their gates and which call a guard instead: a site holds
// them unless a field that its section's spans state, and that cannot be
// made wider, would then not hold its value in some layout. A jump of one
// byte's distance that the tests would put out of reach becomes one whose
// width the layout chooses.
void limitGrowth(COFFLinkerContext &ctx);

// The jump that ends resizable section sc and goes to a function's entry,
// which goes where the section of that entry is laid directly after sc.
Relocation *getEndJump(const SectionChunk &sc);

// Deletes the jump that ends a section the link may resize where the chunk
// laid out after it begins at the jump's target. The chunks' order decides
// it, before any section is resized.
void dropEndJumps(COFFLinkerContext &ctx);

// Chooses each site's encoding at the addresses of the last pass, a site
// only ever growing, and returns whether a section's size changed.
bool relaxOnce(COFFLinkerContext &ctx);

// Folds each unwind record whose bytes, once the code it measures is laid
// out, are another's: two functions that differ may unwind alike, which
// only the layout shows where a record holds distances in code. Called
// again after a later layout, it brings back a record that the layout
// parted from the one it was folded into. Returns whether it changed which
// records the image holds.
bool foldTables(COFFLinkerContext &ctx);

// Gives each ARM64 packed unwind word that the layout made longer than its
// length field holds the full record that Windows builds from it, placed in
// rdata. Returns whether it made one.
bool expandPacked(COFFLinkerContext &ctx, OutputSection *rdata);

// Where the byte at offset o of sc's object lies in the section as laid out.
// A point at padding the link redoes lies after it, or with end before it,
// as the end of what precedes the padding does.
uint32_t mapOffset(const SectionChunk &sc, uint32_t o, bool end = false);

// The RVA of the point addend bytes past sym in its object.
uint64_t getPointRVA(Defined &sym, int64_t addend);

// Writes sc, a section the scan kept relocations of, with each site in the
// form its mode and rung state.
void writeScanned(const SectionChunk &sc, uint8_t *buf);

// Gives the fields of sc that its object's spans state the distances of the
// layout, where the section they measure was resized.
void writeSpans(const SectionChunk &sc, uint8_t *buf, uint32_t begin = 0,
                uint32_t end = UINT32_MAX);

//===----------------------------------------------------------------------===//
// Words and blobs: what the link itself puts in the image.
//===----------------------------------------------------------------------===//

// Whether c holds a word that moves it to its writer's section, and which.
const char *getWordSection(const COFFLinkerContext &ctx, const Chunk *c);

// The words from offset o of sc, where a run ends, to the first zero word
// that no relocation writes, at which the loader stops counting the run.
// Where sc holds none, pad is the zero bytes that must follow sc for one.
uint32_t getRunTail(const SectionChunk &sc, uint32_t o, uint32_t &pad);

// Orders each writer's words as their chunks will lie, those that move by
// provider, and marks the runs. Runs once the order of the providers is
// known and before chunks are placed.
void formRuns(COFFLinkerContext &ctx);

// Gives each cell of the image's fill that is an import's own pointer the
// place where that came to: in an import address table, or in a word of data
// that the loader binds. Runs once the import tables are placed.
void placeCells(COFFLinkerContext &ctx);

// Checks each word against its writer's rule in the image as laid out. The
// loader makes the import address table directory, from RVA begin to end,
// writable while it binds, and nothing else.
void checkWords(COFFLinkerContext &ctx, uint64_t begin, uint64_t end);

// Tells the image's own fill of its words: writes its list, once every word
// has its address.
void writeFillList(COFFLinkerContext &ctx);

// The function-override record of the image's dynamic value relocations:
// for each live selection its default body, its candidates and the fields of
// the branches to it that the kernel rewrites, then the diagrams, each once.
// Its size follows the addresses of the branches, so it is made again with
// each layout.
std::vector<uint8_t> makeSelections(const COFFLinkerContext &ctx);

// Makes the table in which the fills of other images find what this one
// keeps of the entities that images share, once the import tables and the
// export table hold their names; null for an image that has none.
Blob *makeOfferTable(COFFLinkerContext &ctx);

// What the image holds for a DLL that loads at its first call and whose
// functions' addresses are the DLL's own, so that a site which takes one can
// first have the DLL loaded: slot, a word that holds thunk, the load thunk of
// one of the DLL's functions, until the loader binds the DLL; and ensure, the
// stub that has it bind them, which preserves every register and the flags.
struct DelayGate {
  Symbol *slot, *thunk, *ensure;
  // What the DLL's functions' addresses lie in, which the runtime binds.
  // An x86-64 image's ensure is the DLL's own and knows its list; an AArch64
  // one's is the runtime's, which the caller hands the list.
  Chunk *list;
};

// What the link knows of a symbol beyond its class, for each symbol that it
// knows more of. The symbol's table holds it, and a reference to it stays
// valid as the table learns of other symbols.
struct SymbolAux {
  // Where the symbol's needs part ways: what a site names in its place, by
  // its Need. What provides the address, which every image agrees on, also
  // serves a need that names nothing: the symbol itself, another definition,
  // an import, or a pointer of the link's own, which is then a cell that the
  // image's fill writes.
  Symbol *to[3] = {};
  // What the symbol's address names holds its value only once DLLs that load
  // at their first call have.
  bool gated = false;
  // Those are the parts of what the link made for a name, which stay when
  // names are bound again.
  bool kept = false;
  // The symbol is a word that a compiler made to hold the address of a name
  // the image defines, which a site reads as it does the link's own pointer
  // to that name.
  bool pointerCell = false;
  // What the image must hold for the sites that reach the symbol, a Demand
  // bit each.
  uint8_t demand = 0;
  // How far the image shares the symbol, as the last binding of its names
  // found it.
  Scope scope = Scope::None;

  // What the link facts of the inputs and the objects of other producers
  // state of the symbol that every copy and reference resolves to. Of a
  // thread-local variable's record: the variable, and the guard that an
  // object names. Images share the variable by its record, which is then the
  // entity.
  Symbol *variable = nullptr;
  Symbol *guard = nullptr;
  // Of a thread-local variable that has one: its record.
  Symbol *record = nullptr;
  // Of a thread-local variable whose offset from the thread pointer the link
  // does not know: the word of it that the image's fill computes through the
  // variable's record, which a GOTTPOFF that names the variable reads.
  Symbol *tpoff = nullptr;
  // The greatest llvm::COFF::LinkFactInitKind that a copy of a variable
  // states, which makes it a vague entity, or -1.
  int8_t init = -1;
  // The slot of an overridable default that an object of the image defines,
  // or -1.
  int8_t slot = -1;
  // The llvm::COFF::LinkFactPrefixWord words before the marker of the
  // function's type prefix, or -1 where it has none.
  int8_t prefix = -1;
  // A vague function whose address is significant.
  bool function = false;
  // A type_info object.
  bool descriptor = false;
  // A strong definition that replaces an overridable default; also a
  // function.
  bool replacement = false;
  // A weak definition that a definition elsewhere replaces by name.
  bool byName = false;
  // Windows selects the body that a call of the symbol reaches as it maps
  // the image, so a branch to it is a field that the kernel rewrites.
  bool selected = false;
  // Of a function whose calls reach what its resolver returns: the resolver,
  // and the body that serves until the image's fill has run it.
  std::pair<Symbol *, Symbol *> resolver;
  // Of a function whose stub branches to a body that Windows selects: that
  // body, and the diagram that selects among the others.
  std::pair<Symbol *, Symbol *> selects;

  // What the link makes for the name, which the image holds only where
  // something still names it once the relocations are scanned: its bytes,
  // where they are none that the name's own chunk has; the words of it that
  // the image's fill writes; and what it names in turn, which the image then
  // holds too.
  Blob *blob = nullptr;
  llvm::SmallVector<Word, 0> words;
  llvm::SmallVector<Symbol *, 0> names;
  // Where it lies among the rest: first what the runtime looks for at a
  // fixed place, then what a function returns, then what an import holds,
  // then all else, each in the order of the names.
  uint8_t rank = 3;
  // What the image lacks for it, reported where the image holds it.
  const char *fault = nullptr;
  bool isMade() const {
    return blob || !words.empty() || !names.empty() || fault;
  }

  // Of a site's target whose value the loading of DLLs gives, the gates of
  // those DLLs; of a guard made for such a site, the same, and the target it
  // was made for.
  llvm::SmallVector<DelayGate, 0> gates;
  Symbol *guarded = nullptr;
  // The DLL whose gate the symbol names, where an object refers to it.
  const ImportFile *gateOf = nullptr;
  // Where the entry of the table that other images' fills search, of the
  // instance the symbol is or of the pointer that it is to one, lies in it.
  uint32_t offerEntry = 0;
};

// A relocation of bytes the link wrote, against a symbol or a chunk.
struct Fixup {
  uint32_t offset;
  uint16_t type;
  Symbol *sym = nullptr;
  Chunk *chunk = nullptr;
  int64_t addend = 0;

  bool operator==(const Fixup &o) const {
    return offset == o.offset && type == o.type && sym == o.sym &&
           chunk == o.chunk && addend == o.addend;
  }
};

// The bytes with those fixups in the section, held once however many ask
// for them, and placed where the section's name says.
Blob *getBlob(COFFLinkerContext &ctx, StringRef section,
              uint32_t characteristics, ArrayRef<uint8_t> bytes,
              ArrayRef<Fixup> fixups, uint32_t align);

// The gate of the DLL that provides file, made when first asked for.
const DelayGate &getDelayGate(COFFLinkerContext &ctx, const ImportFile *file);
} // namespace lld::coff

#endif
