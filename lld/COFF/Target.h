//===- Target.h -------------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The code the link writes. A machine states it as one table of rows, each
// the pieces of one form, and one function runs a row: to measure it, to
// write it at a site, or to make it bytes of the link's own with their
// relocations. Nothing outside a target reads or writes an instruction's
// bytes.
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_TARGET_H
#define LLD_COFF_TARGET_H

#include "Binding.h"
#include "llvm/BinaryFormat/COFFRelocField.h"

namespace lld::coff {
// What a piece of a form is: bytes as they stand; the site's own bytes up to
// N before its field, its next N or with no N its rest, or N from X before
// its end; a field; a value of N bytes; the place of the bytes that a form
// has over its code; the rows of class X, once for each gate the site waits
// on; the form that the site has where it waits on nothing; the start of a
// stretch of code that unwinds as kind X does; and from Op on a machine's
// own pieces, which encode operands.
enum class PieceKind : uint8_t {
  End,
  Lit,
  Head,
  Keep,
  Tail,
  Field,
  Imm,
  Fill,
  Each,
  Own,
  Mark,
  Op
};
// What a field reaches or a value is. Of the site: its target, the constant
// it holds in place of one, its guard, and the site itself. Of a gate: its
// thunk, its cell, what loads its DLL, the list that names what the loading
// binds, and its part of the site's guard. Of the code a piece is in: the
// bytes from a gate's test to that gate's place in the next run of rows,
// those back from there, and those of all the gates' calls. Of a function
// table entry: where its code begins and ends and its unwind information.
namespace To {
enum : uint8_t {
  Target,
  Constant,
  Guard,
  Site,
  Thunk,
  Slot,
  Ensure,
  List,
  Part,
  Skip,
  Back,
  Calls,
  Begin,
  End,
  Info,
  Count
};
} // namespace To
// What the bytes a form has over its code are: no-operations; after a jump,
// breakpoints where it is a jmp, which nothing runs past, and else
// no-operations; prefixes of the instruction after them; the one prefix
// that a call takes; or, of a dead read, overrides of the next instruction.
enum class FormPad : uint8_t { Nops, Jump, Prefixes, CallPrefix, Overrides };

// How a stretch of code the link makes unwinds: as the function of the site
// it serves does at the site, or to the site, as the address a call saved
// beside x30.
enum : uint8_t { Body = 1, Saved };

// One piece of a form. n is its bytes where its kind fixes them, and x and y
// what the kind says. A field is of relocation type type, the site's own
// with no type, reaches to plus add, and is the n bytes from here or, with
// no n, the bytes already written that begin x back.
struct FormPiece {
  PieceKind kind = PieceKind::End;
  uint8_t n = 0, x = 0, y = 0;
  uint16_t type = 0;
  uint8_t to = To::Target;
  int32_t add = 0;
  uint64_t bits = 0;

  // The piece with a field of its own, where its kind holds one.
  constexpr FormPiece reach(uint16_t type, uint8_t to = To::Target,
                            int32_t add = 0) const {
    FormPiece p = *this;
    p.type = type;
    p.to = to;
    p.add = add;
    return p;
  }
  bool operator==(const FormPiece &o) const {
    return kind == o.kind && n == o.n && x == o.x && y == o.y &&
           type == o.type && to == o.to && add == o.add && bits == o.bits;
  }
};
constexpr FormPiece lit(uint64_t bits, uint8_t n = 1) {
  return {PieceKind::Lit, n, 0, 0, 0, To::Target, 0, bits};
}
constexpr FormPiece head(uint8_t n) { return {PieceKind::Head, n}; }
constexpr FormPiece keep(uint8_t n) { return {PieceKind::Keep, n}; }
constexpr FormPiece tail(uint8_t n, uint8_t from) {
  return {PieceKind::Tail, n, from};
}
constexpr FormPiece field(uint16_t type, uint8_t n, uint8_t to = To::Target,
                          int32_t add = 0, uint8_t back = 0) {
  return {PieceKind::Field, n, back, 0, type, to, add};
}
constexpr FormPiece imm(uint8_t n, uint8_t to = To::Constant, int32_t add = 0) {
  return {PieceKind::Imm, n, 0, 0, 0, to, add};
}
constexpr FormPiece fill(FormPad pad) {
  return {PieceKind::Fill, 0, uint8_t(pad)};
}
constexpr FormPiece each(uint8_t cls) { return {PieceKind::Each, 0, cls}; }
constexpr FormPiece own() { return {PieceKind::Own}; }
constexpr FormPiece mark(uint8_t kind) { return {PieceKind::Mark, 0, kind}; }
constexpr FormPiece op(unsigned kind, uint8_t n, uint64_t bits = 0,
                       uint8_t x = 0, uint8_t y = 0) {
  FormPiece p = {PieceKind(unsigned(PieceKind::Op) + kind), n, x, y};
  p.bits = bits;
  return p;
}

// The code that an object states for a site in place of what it compiled,
// which the assembler encoded, as the pieces the link's own forms are of.
struct SiteForm {
  llvm::SmallVector<FormPiece, 4> pieces;
  uint32_t size = 0;
  // The modes it serves, a bit each: direct where its field reaches the
  // target, indirect where that reaches the word that holds the target's
  // address, and a constant's where it holds a value.
  uint8_t modes = 0;
  // Where the form holds a field of 32 bits that is its target's value and
  // no distance to it, or -1, and what the field adds to the value.
  int32_t absolute = -1;
  int64_t added = 0;
};

namespace FormClass = llvm::COFF::FormClass;
constexpr uint64_t on(unsigned cls) { return uint64_t(1) << cls; }
constexpr uint8_t anyMode = 0xff;
// The variant of a KCFI type's thunk, as the mode that selects its rows:
// where it takes the target, as the dispatch, the check or a variadic call's
// dispatch does, and whether it takes the target's thread-pointer entry.
constexpr Mode getThunkMode(unsigned where, bool tp) {
  return Mode(where + 3 * tp);
}

// Why a site that waits can have no guard, numbered past the classes: it has
// no room for the call of one, it uses the stack pointer, its flags are live
// and it waits on more gates than a guard tests so, or its function's unwind
// data is none a guard can extend.
namespace Fault {
enum : uint8_t { NoRoom = 64, Stack, Gates, Unwind };
} // namespace Fault

// One form: what it is a form of, by class and mode, and its reach and
// code. The rows of a class in a mode are a site's ladder, the smallest
// first, and those of code the link makes are its parts in order. reach is
// the bits of the signed distance or constant the form holds, 0 where it
// holds none and ByField where the site's own field fixes it; more the bits
// of what its instruction may add to a distance; align the low bits of a
// distance or constant that it does not hold.
struct FormRow {
  static constexpr uint8_t ByField = 0xff;
  enum : uint16_t {
    // For a site that waits on gates, and for no other.
    Gated = 1,
    // Fills its site's bytes in any section.
    Keeps = 2,
    // Holds its gates' tests, and so grows with them.
    Tests = 4,
    // Its code is what the site's object states.
    Stated = 8,
    // For the last gate only, and for any other only.
    Last = 16,
    NotLast = 32,
    // Holds a constant of twelve bits, or one of twelve above twelve zeros.
    Shifts = 64,
    // Reaches its target in the page that the register it reads holds, so
    // the load that sets the register must give it that page.
    InPage = 128,
    // For a site that waits where its code may grow and whose guard gives
    // no value of its own, and for no other.
    Waits = 256,
    // Holds a constant that is not negative, in place of an instruction that
    // writes all of its register and reads none.
    Unsigned = 512,
    // Changes the flags, which only a site whose object says code that does
    // may go before it lets.
    Clobbers = 1024,
    // For a guard of a load whose object does not state its helper register
    // dead, which it saves, and for one whose object does.
    Saves = 2048,
    Frees = 4096
  };
  uint64_t classes;
  uint8_t modes;
  uint16_t flags;
  uint8_t reach;
  FormPiece code[8];
  uint8_t more = 0, align = 0;
};

// Whether the runner can run each row of a table: a row is for some class
// and mode, its pieces end once, the site's bytes up to its field are the
// first it reads, at most two places take its spare bytes, and it is not for
// the last gate only and for the others only.
template <size_t N> constexpr bool areSound(const FormRow (&rows)[N]) {
  for (const FormRow &f : rows) {
    unsigned fills = 0;
    bool ended = false;
    for (const FormPiece &c : f.code) {
      if ((ended && c.kind != PieceKind::End) ||
          (c.kind == PieceKind::Head && &c != f.code))
        return false;
      ended |= c.kind == PieceKind::End;
      fills += c.kind == PieceKind::Fill;
    }
    if (!f.classes || !f.modes || fills > 2 ||
        (f.flags & FormRow::Last && f.flags & FormRow::NotLast))
      return false;
  }
  return true;
}

// A site as its forms read it: its relocation and type's row, its class and
// ladder, whether it keeps the bytes it had whatever form it takes, those
// bytes and how many lie before its field, the gates it waits on, the
// registers that operand pieces take, the code its object states for it in
// its mode, and whether it lies at a prologue's or epilogue's edge, which a
// guard's reading of its unwind information finds.
struct Site {
  const SectionChunk *sc;
  size_t i;
  const llvm::COFF::RelocRow *row;
  uint16_t type;
  Mode mode;
  uint8_t cls, numGates;
  bool keeps;
  ArrayRef<uint8_t> rungs, old;
  unsigned before = 0;
  uint8_t reg[3] = {};
  const SiteForm *form = nullptr;
  bool edge = false;
};

// The JUMP number of the jump that jump site s becomes: the one its type
// states, a jmp where the test before it decided that it is taken, and of a
// jump through a pointer that the scan made direct a jmp, or the opposite
// conditional of the pair it ends.
unsigned getFormJump(const Site &s);

// Where a form is written: the buffer and the RVA of its first byte, the
// bytes it has over its code and those of its code, what each To is, as a
// symbol or a chunk plus an addend or the addend alone, and the gates.
// Fields become fixups where there is a list for them, and the stretches
// that unwind alike are noted where there is one for those.
struct FormOut {
  uint8_t *buf;
  uint64_t p, imageBase;
  unsigned spare, total;
  const DelayGate *gates;
  Fixup to[To::Count];
  llvm::SmallVectorImpl<Fixup> *fixups;
  SmallVector<std::pair<uint32_t, uint8_t>, 8> *marks;
};

class Target {
public:
  // Site i of sc, which the scan gave r, or is to give a mode. Its bytes are
  // read only where its class has forms.
  Site getSite(const SectionChunk &sc, size_t i, const Relocation &r) const;

  // The bytes a site takes at a rung of its ladder, and the bits of the
  // distance it reaches there.
  unsigned getSize(const Site &s, unsigned rung) const;
  unsigned getReach(const Site &s, unsigned rung) const;
  // Whether a site whose bytes begin at RVA begin reaches to at a rung, or
  // there holds to where it is a constant.
  bool reaches(const Site &s, unsigned rung, uint64_t begin, int64_t to,
               bool constant) const;

  // Where the field that a site's form at a rung writes lies in the site.
  unsigned getFieldOffset(const Site &s, unsigned rung) const;

  // Whether a site that waits on nothing can take the mode, against the
  // constant v where the mode is Mode::Const: the bytes its type states the
  // site to be lie in its section, it has a form for the mode, one that fits
  // it where it keeps its size, the constant fits that form, a base site's
  // registers are ones it takes, and the code an object states for it does
  // what the mode asks.
  bool hasForm(Site s, Mode mode, int64_t v = 0) const;

  // Whether a site of the class in the mode reaches its target in the page
  // that the register it reads holds.
  bool readsPage(unsigned cls, Mode mode) const;

  // Writes a site in the form its rung states, in the size bytes at loc,
  // whose RVA is p. to is the RVA of what the site reaches. False where the
  // site has no form that fits it.
  bool write(uint8_t *loc, const Site &s, uint64_t to, uint64_t p,
             unsigned size) const;

  // Makes what site i of sc, which waits on the DLLs of gates, runs before
  // it reads or takes its address, and returns what the site then reaches,
  // which is what it reached before where it runs all of that itself; null,
  // with the reason reported, where the site can have none.
  Symbol *makeGuard(COFFLinkerContext &ctx, const SectionChunk &sc, size_t i,
                    ArrayRef<DelayGate> gates) const;

  // A type's prefix as the image's key lays it out: the marker's pattern, the
  // type, and the patchable units of no-operations that run to the entry.
  SmallVector<uint8_t, 32> getTypePrefix(const COFFLinkerContext &ctx,
                                         uint32_t type) const;

  // Makes what stands for a function in place of its code, which its caller
  // places, its sym the entry: prefix, what lies before the entry, which is
  // on 16 bytes, then the rows of class move, where it names one, and the
  // jump to target, a definition or an import whose entry holds it, where it
  // names one.
  Blob *makeOverrideThunk(COFFLinkerContext &ctx, ArrayRef<uint8_t> prefix,
                          unsigned move, Symbol *target) const;

  // What stands for an overridable default of type, which reaches to past
  // drops arguments dropped: a thunk with the type's prefix that moves the
  // argument after a dropped one into its place, one for each of the three.
  Defined *getStandThunk(COFFLinkerContext &ctx, std::optional<uint32_t> type,
                         uint8_t drops, Defined *to) const;

  // Makes the function table entry of code's part from from to its end, a
  // KCFI thunk's that makes a frame to call the check: on x86-64 for a target
  // in r11 or for a thread-pointer check, on ARM64 a frame record of 16
  // bytes. The code before it moves no stack and unwinds as a leaf.
  void addFrameEntry(COFFLinkerContext &ctx, Blob *code, uint32_t from,
                     bool r11) const;

  // How the function of site i of sc unwinds at the site, as a guard's
  // stretch there does, interned; empty where as a leaf. A range extension
  // thunk that the site reaches unwinds so.
  StringRef getUnwindAt(const SectionChunk &sc, size_t i) const;
  // Makes the function table entry of code from from to its end, which
  // unwinds by unwind, as getUnwindAt gives it.
  Blob *makeUnwindEntry(COFFLinkerContext &ctx, Chunk *code, uint32_t from,
                        StringRef unwind) const;

  // Makes x's stub, whose calls reach the body that Windows chooses: a copy
  // of what file's compiler wrote before x from __cfi_<x>, its type prefix,
  // then a branch to body that the kernel rewrites. x's name is then the
  // stub's, and its section's symbol the body.
  void makeChosenStub(COFFLinkerContext &ctx, DefinedRegular *x, ObjFile *file,
                      DefinedRegular *body) const;

  // Whether site i of sc can hold the tests of its gates itself.
  virtual bool holdsTests(const SectionChunk &sc, size_t i) const = 0;

  // Fills the size bytes at loc, padding that the ALIGN of index asks for,
  // with instructions that do nothing.
  virtual void writePadding(uint8_t *loc, unsigned size,
                            uint32_t index) const = 0;

  // The kind of site that relocation i of sc is, whose type's row is row.
  // Most types state it. A type that every producer writes for more than one
  // instruction is the kind its row says only where the instruction is the
  // one that kind means.
  virtual llvm::COFF::RelocSite getSite(const SectionChunk &sc, size_t i,
                                        const llvm::COFF::RelocRow &row) const {
    return row.Site;
  }

  // The offset that the site at rel in sc adds to the register a pointer's
  // load set, with the bytes it accesses there, 1 where it only adds, and
  // the largest offset its field holds. False where its field can hold no
  // offset in a page.
  virtual bool getPageOffset(const SectionChunk &sc,
                             const llvm::object::coff_relocation &rel,
                             int64_t &offset, uint64_t &size,
                             uint64_t &range) const {
    return false;
  }

  // Whether the instruction at relocation i of sc takes its target's address
  // or reads memory there, and not only writes it: in width the bytes it
  // reads, 0 where it takes the address or reads no stated width.
  virtual bool readsAt(const SectionChunk &sc, size_t i,
                       unsigned &width) const {
    width = 0;
    return true;
  }

  virtual ~Target() = default;

  uint16_t machine = llvm::COFF::IMAGE_FILE_MACHINE_AMD64;
  // The types of a field that holds an address and of one that holds an RVA.
  uint16_t symbolicRel = llvm::COFF::IMAGE_REL_AMD64_ADDR64,
           rvaRel = llvm::COFF::IMAGE_REL_AMD64_ADDR32NB;
  std::vector<FormRow> rows;
  // Whether the machine forms an address in two instructions, a page and an
  // offset in it, so that the two change only together, and a site that adds
  // to or reads through the register a pointer's load set takes, in its
  // direct form, an offset in the page that the load's own page gave.
  bool bindsWhole = false;
  // Whether a test of a pointer is itself the jump that reads it, its field
  // stated by the relocation before it; else the jump is the relocation
  // after it.
  bool testIsJump = false;
  // The bytes before a form's end that its distance counts from: none where
  // the machine counts from an instruction's end, and an instruction where
  // it counts from the instruction itself.
  uint8_t reachFrom = 0;
  // How assembly names a pointer to the symbol {0}.
  const char *viaPointer = "{0}@GOTPCREL(%rip)";
  // The alignment of code, in bytes.
  uint8_t codeAlign = 1;
  // Whether every instruction is of one size, so that a narrower form in a
  // site that keeps its size is fewer instructions where it reaches.
  bool oneWidth = false;

  // The rows of classes in turn as bytes of the link's own, with their
  // relocations, taking the fields of outs, one for all or one each.
  Blob *makeBlob(COFFLinkerContext &ctx, ArrayRef<unsigned> classes,
                 const Site &s, ArrayRef<FormOut> outs, StringRef section,
                 uint32_t characteristics, uint32_t align) const;
  // Writes the rows of a class in order, for the last gate or not, into o's
  // buffer off into what is written, or measures them where there is no o,
  // and returns their bytes.
  unsigned runRows(unsigned cls, const Site &s, const FormOut *o, unsigned off,
                   bool last) const;

protected:
  // Takes the machine's rows, behind those every machine has, and numbers
  // each class's.
  void setRows(ArrayRef<FormRow> own);

  ArrayRef<uint8_t> getRungs(unsigned cls, Mode mode, unsigned gated) const {
    const Rungs &l = ladders[cls][size_t(mode)][gated];
    return ArrayRef(order).slice(l.first, l.count);
  }
  const FormRow *getRow(const Site &s, unsigned rung) const;
  // The bytes of row k's code at a site, which most rows fix.
  unsigned getCodeSize(size_t k, const Site &s) const;
  ArrayRef<FormPiece> getCode(const FormRow &f, const Site &s) const;

  // Writes the pieces of code off into o's buffer, or measures them where
  // there is no o, and returns their bytes.
  unsigned run(ArrayRef<FormPiece> code, const Site &s, const FormOut *o,
               unsigned off) const;
  // Gives the field of c, off into what is written, its value, or lists it.
  void apply(const FormPiece &c, const Site &s, const FormOut &o,
             unsigned off) const;
  // Reports a field of type in what site s is written as that does not
  // hold the value that reaches sym.
  void reportRange(const Site &s, uint16_t type, Symbol *sym) const;

  // The bytes of the operand piece c, written off into o's buffer where
  // there is an o; it may take the bytes of the site from in on.
  virtual unsigned encode(const FormPiece &c, unsigned &in, const Site &s,
                          const FormOut *o, unsigned off) const = 0;
  // The class of the guard of a site in form f, None where it needs none and
  // a Fault where it can have none, having given the guard's rows their
  // registers and values.
  virtual unsigned getGuard(Site &s, FormOut &o, const FormRow &f,
                            SmallVector<uint8_t, 12> &unwind) const = 0;
  // The class of the function table entry of a stretch of a guard that
  // unwinds as kind, from To::Begin to To::End, having given o what the
  // entry's fields reach or hold.
  virtual unsigned getEntry(COFFLinkerContext &ctx, unsigned kind,
                            const Site &s, FormOut &o,
                            ArrayRef<uint8_t> unwind) const = 0;

  // The bytes of the paddings that are bytes, by FormPad; the highest
  // register that the forms of a base site take; and where a guard begins in
  // its bytes.
  uint8_t padBytes[5] = {}, maxBaseReg = 31, guardEntry = 0;
  // The bytes from one gate's part of a guard to the next.
  unsigned partSize = 0;
  // Whether a guard lies with the image's code and not by its site.
  bool guardInText = false;

private:
  struct Rungs {
    uint16_t first;
    uint8_t count;
  };
  // Each class's rows in each mode, for a site that waits on nothing, for
  // one that waits, and for one a guard that only waits may serve; and a
  // row's bytes where no site changes them.
  Rungs ladders[64][8][3] = {};
  // The classes that have a row, for each of those sites.
  uint64_t formed[3] = {};
  std::vector<uint8_t> order, sizes;
};

Target &getTarget(llvm::COFF::MachineTypes machine);
Target &getX86_64Target();
} // namespace lld::coff

#endif
