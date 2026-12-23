//===- AArch64.cpp --------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "../COFFLinkerContext.h"
#include "../InputFiles.h"
#include "../Symbols.h"
#include "../Target.h"
#include "lld/Common/Memory.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/Support/ARMWinEH.h"
#include "llvm/Support/Endian.h"

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

namespace {
class AArch64 final : public Target {
public:
  AArch64();
  RelocSite getSite(const SectionChunk &sc, size_t i,
                    const RelocRow &row) const override;
  bool readsAt(const SectionChunk &sc, size_t i,
               unsigned &width) const override;
  bool getPageOffset(const SectionChunk &sc, const coff_relocation &rel,
                     int64_t &offset, uint64_t &size,
                     uint64_t &range) const override;
  bool holdsTests(const SectionChunk &sc, size_t i) const override;
  void writePadding(uint8_t *loc, unsigned size, uint32_t index) const override;

protected:
  unsigned encode(const FormPiece &c, unsigned &in, const Site &s,
                  const FormOut *o, unsigned off) const override;
  unsigned getGuard(Site &s, FormOut &o, const FormRow &f,
                    SmallVector<uint8_t, 12> &unwind) const override;
  unsigned getEntry(COFFLinkerContext &ctx, unsigned kind, const Site &s,
                    FormOut &o, ArrayRef<uint8_t> unwind) const override;
};

// The operand pieces. A word is its bits, what the mask above them keeps of
// word x of the site, the registers that y's four pairs of bits name, and
// the field it reaches with. The rest are whole instructions: movz of a
// constant or movn of its complement, in the register of word x; add t, tp,
// #C of a place of 12 bits, shifted or not; an access at the sum of two
// registers as one at the register it keeps plus a constant, in units of
// its size, or with the register that its object says holds the thread
// pointer in that one's place; an add or an access through a
// load's register, with its target's offset in the page added to its own,
// or the adr or literal load that does the work of the three it ends; a
// jump, as its object has it or the opposite one, in its long form over the
// b after it; a b that a test which names nothing takes as far as it went;
// and the next relocations of the site, applied as their object states
// them. Fold is a pair's literal load, by its kind. Last is the site's last
// instruction with the base of its first, the register it keeps, in place of
// its own.
// W is the first.
enum Arm64Op : uint8_t {
  W,
  Movz,
  TlsAdd,
  Access,
  Onto,
  Offset,
  Br,
  B,
  Movk,
  Fold,
  Last
};
// A form's registers: the site's, and a base site's base and thread
// pointer, which of a site that reads two registers are the one it writes
// and the one it keeps.
enum : uint8_t { R = 1, BASE = 2, TPR = 3 };
constexpr FormPiece word(uint32_t bits, uint32_t keeps = 0, uint8_t x = 0) {
  return op(W, 4, uint64_t(keeps) << 32 | bits, x);
}
// A word with registers in its low bits, at bit 5, at bit 16 and at bit 10.
constexpr FormPiece insn(uint32_t bits, uint8_t d = 0, uint8_t n = 0,
                         uint8_t m = 0, uint8_t t2 = 0) {
  return op(W, 4, bits, 0, d | n << 2 | m << 4 | t2 << 6);
}
} // namespace

// clang-format off
static constexpr uint32_t nop = 0xd503201f, adrp = 0x90000000,
                          addImm = 0x91000000, ldr = 0xf9400000,
                          jump = 0x14000000;
static constexpr uint16_t page = IMAGE_REL_ARM64_PAGEBASE_REL21,
                          lo12a = IMAGE_REL_ARM64_PAGEOFFSET_12A,
                          lo12l = IMAGE_REL_ARM64_PAGEOFFSET_12L,
                          b26 = IMAGE_REL_ARM64_BRANCH26,
                          b14 = IMAGE_REL_ARM64_BRANCH14,
                          b19 = IMAGE_REL_ARM64_BRANCH19,
                          adr = IMAGE_REL_ARM64_REL21,
                          literal = IMAGE_REL_LLVM_LDR_LITERAL,
                          nb = IMAGE_REL_ARM64_ADDR32NB;
// An adr, and the literal loads by Arm64AccessKind and FoldKind: ldr Wt, Xt
// and ldrsw, none fourth, ldr St, Dt and Qt.
static constexpr uint32_t folds[] = {0x10000000, 0x18000000, 0x58000000,
                                     0x98000000, 0,          0x1c000000,
                                     0x5c000000, 0x9c000000};
static constexpr uint64_t
    load = on(FormClass::Load) | on(FormClass::Read),
    pairLoads = on(FormClass::PairLoad) | on(FormClass::PairX),
    pairs = on(FormClass::PairAdd) | pairLoads,
    uses = on(FormClass::Use) | on(FormClass::UseCall) |
           on(FormClass::UseJump) | on(FormClass::UseOffset),
    indexes = on(FormClass::IndexAdd) | on(FormClass::Index1) |
              on(FormClass::Index2) | on(FormClass::Index4) |
              on(FormClass::Index8) | on(FormClass::Index16) |
              on(FormClass::IndexLoad) | on(FormClass::IndexReg),
    dead = on(FormClass::Page) | on(FormClass::Read) | on(FormClass::Branch) |
           on(FormClass::Jmp) |
           on(FormClass::Test) | on(FormClass::Record) | uses | indexes;
static constexpr uint8_t
    applied = bit(Mode::Apply), direct = bit(Mode::Direct),
    indirect = bit(Mode::Indirect), constant = bit(Mode::Const),
    paged = bit(Mode::Page), waits = applied | direct | indirect | paged,
    gated = FormRow::Gated, tests = FormRow::Gated | FormRow::Tests;
// classes, modes, flags, reach, code, more, align
static constexpr FormRow arm64Rows[] = {
  // The load of a pointer, ldr Xd, [Xn, #lo12], is add Xd, Xn, #lo12 of
  // what the pointer names, or movz of a constant it holds, with a movk of
  // what sixteen bits do not hold, and such an add is the load of a pointer
  // the other way. A page reaches any image.
  {load, direct, 0, 0, {word(addImm, 0x3ff).reach(lo12a)}},
  {load, constant, 0, 17, {op(Movz, 4)}},
  {load, constant, 0, 32, {op(Movz, 4), op(Movk, 4)}},
  {on(FormClass::Address), indirect, 0, 0, {word(ldr, 0x3ff).reach(lo12l)}},
  {on(FormClass::Page), direct | indirect, 0, 0, {word(0, ~0u).reach(page)}},
  // blr and br are bl and b, which reach 128 MiB either way, and a test
  // that always jumps is b. An add or an access through a load's register
  // keeps its instruction.
  {on(FormClass::UseCall), direct, 0, 28, {word(0x94000000).reach(b26)}},
  {on(FormClass::UseJump), direct, 0, 28, {word(jump).reach(b26)}},
  {on(FormClass::Test), direct, 0, 28, {op(B, 4)}},
  {on(FormClass::UseOffset), direct, FormRow::InPage, 0, {op(Offset, 4)}},
  // An instruction nothing needs goes, or is a nop.
  {dead, bit(Mode::Dead), 0, 0, {fill(FormPad::Nops)}},
  // A constant that the load after its adrp cannot hold is in both, whatever
  // their registers: the adrp is movz of its low twelve bits, and the load
  // the add of the rest to the adrp's register.
  {on(FormClass::Page), constant, 0, 32, {op(Movz, 4, 0xfff)}},
  {on(FormClass::Load), indirect, 0, 0, {op(TlsAdd, 4)}},
  // The add of a zero part of an offset goes, or both adds of an offset
  // whose parts are both zero, and the instruction after, which alone reads
  // what they wrote, reads the first's base instead.
  {on(FormClass::Field), bit(Mode::Dead), 0, 0, {fill(FormPad::Nops), op(Last, 4)}},
  // A jump reaches as its field does. Out of reach a conditional one is the
  // opposite branch over a b, as the compiler's own such pair is in its
  // object.
  {on(FormClass::Jmp), applied, 0, FormRow::ByField, {op(Br, 4)}},
  {on(FormClass::Jmp), applied, 0, 28, {op(Br, 4, 1), word(jump).reach(b26)}},
  // An adrp and the instruction that alone reads it are one site, and one
  // instruction where that reaches what the two did: an adr, or a literal
  // load, which counts words; else both stay, the second taking the low
  // twelve bits of what the adrp names, since it has no relocation of its
  // own. The add is the address or,
  // where a writer has it, the load of the word that holds it; the load of
  // a pointer is the add of what it names, or a constant, which needs no
  // page, or goes where nothing reads it.
  {on(FormClass::PairAdd), applied, 0, 21, {fill(FormPad::Nops), word(0x10000000, 0x1f, 1).reach(adr)}},
  {on(FormClass::PairLoad), applied, 0, 21, {fill(FormPad::Nops), op(Fold, 4)}, 0, 2},
  {on(FormClass::PairX), applied, 0, 21, {fill(FormPad::Nops), word(0x58000000, 0x1f, 1).reach(literal)}, 0, 2},
  {on(FormClass::PairAdd), applied, 0, 0, {word(adrp, 0x1f).reach(page), word(0, ~0u, 1).reach(lo12a)}},
  {pairLoads, applied, 0, 0, {word(adrp, 0x1f).reach(page), word(0, ~0u, 1).reach(lo12l)}},
  {on(FormClass::PairAdd), indirect, 0, 21, {fill(FormPad::Nops), word(0x58000000, 0x1f, 1).reach(literal)}, 0, 2},
  {on(FormClass::PairAdd), indirect, 0, 0, {word(0, ~0u).reach(page), word(ldr, 0x3ff, 1).reach(lo12l)}},
  {on(FormClass::PairX), direct, 0, 21, {fill(FormPad::Nops), word(0x10000000, 0x1f, 1).reach(adr)}},
  {on(FormClass::PairX), direct, 0, 0, {word(0, ~0u).reach(page), word(addImm, 0x3ff, 1).reach(lo12a)}},
  {on(FormClass::PairX), constant, 0, 17, {fill(FormPad::Nops), op(Movz, 4, 0, 1)}},
  {on(FormClass::PairX), constant, 0, 32, {op(Movz, 4, 0, 1), op(Movk, 4, 0, 1)}},
  {on(FormClass::PairX), bit(Mode::Dead), 0, 0, {fill(FormPad::Nops)}},
  // A pointer's load whose sites count their offsets in a page is the adrp
  // of that page alone, and goes whole with the one site directly after it
  // that reaches its target from where it runs, in a megabyte less what
  // the site adds.
  {on(FormClass::PairX), paged, 0, 21, {fill(FormPad::Nops)}, 15},
  {on(FormClass::PairX), paged, 0, 0, {word(0, ~0u).reach(page), fill(FormPad::Nops)}},
  // A page that first has DLLs loaded is a branch to its guard, which ends
  // with the page's own instruction. One that its type lets the link
  // resize holds the tests of its gates before it instead; the parts of a
  // guard lie 40 bytes apart and the tests 12 or 16, so a test's branch is
  // up to 296 bytes farther than the distance from the page, for the eight
  // gates a site so tests. The instruction that is one site with the page
  // stays behind the branch.
  {pairs, waits, tests, 16, {each(FormClass::GateTest), own()}, 9},
  {pairs, waits, tests, 28, {each(FormClass::GateFar), own()}, 9},
  {on(FormClass::PairAdd), applied, gated, 28, {word(jump).reach(b26, To::Guard), word(0, ~0u, 1).reach(lo12a)}, 3},
  {pairLoads, applied, gated, 28, {word(jump).reach(b26, To::Guard), word(0, ~0u, 1).reach(lo12l)}, 3},
  {on(FormClass::PairAdd), indirect, gated, 28, {word(jump).reach(b26, To::Guard), word(ldr, 0x3ff, 1).reach(lo12l)}, 3},
  {on(FormClass::PairX), direct, gated, 28, {word(jump).reach(b26, To::Guard), word(addImm, 0x3ff, 1).reach(lo12a)}, 3},
  {on(FormClass::PairX), paged, gated, 28, {word(jump).reach(b26, To::Guard), fill(FormPad::Nops)}, 3},
  {on(FormClass::Page), anyMode, gated, 28, {word(jump).reach(b26, To::Guard)}},
  // The base of the image's thread-locals. The image's place is loaded and
  // added to the thread pointer: by a literal load where that reaches the
  // place word, which lies an instruction before where the layout counts a
  // distance from, and else through the word's page. A place the link
  // knows is the one add of it. An executable whose thread-locals are wide
  // loads its word of the thread's block, and keeps the three instructions
  // that decode it, which load the image's key past its place word.
  {on(FormClass::Tls), direct, 0, 21, {fill(FormPad::Nops), insn(0x58000000, BASE).reach(literal), insn(0x8b000000, BASE, TPR, BASE)}, 3},
  {on(FormClass::Tls), direct, 0, 0, {insn(adrp, BASE).reach(page), insn(ldr, BASE, BASE).reach(lo12l), insn(0x8b000000, BASE, TPR, BASE), fill(FormPad::Nops)}},
  {on(FormClass::Tls), constant, 0, 25, {op(TlsAdd, 4), fill(FormPad::Nops)}},
  {on(FormClass::Tls), indirect, 0, 0, {insn(ldr | TP_H / 8 << 10, BASE, TPR), word(0, ~0u, 3).reach(page, To::Target, TP_KEY_AT), word(0, ~0u, 4).reach(lo12l, To::Target, TP_KEY_AT), tail(4, 4), fill(FormPad::Nops)}},
  // The chain that reaches a thread-local through its record, of a record
  // of the image's own. The load of the record's first word is the adrp of
  // the place word, which the step that loads the place then reads at its
  // offset in that page, as one ldr whatever else it loaded. The load of a
  // place among the image's thread-locals is movz of it. A step that adds
  // the place, and an add or an access at such a place, hold the constant
  // beside the register they keep; and the choice between two bases is the
  // mov of the one kept.
  {on(FormClass::Record), direct, 0, 0, {word(adrp, 0x1f).reach(page)}},
  {on(FormClass::Record), constant, 0, 17, {op(Movz, 4)}},
  // One that sixteen bits do not hold takes a movk of the rest, so the load
  // of a place always has a form, and nothing reads the record for it.
  {on(FormClass::Record), constant, 0, 32, {op(Movz, 4), op(Movk, 4)}},
  {on(FormClass::IndexLoad), direct, 0, 0, {word(ldr, 0x3ff).reach(lo12l)}},
  {on(FormClass::IndexAdd), constant, FormRow::Shifts, 0, {op(TlsAdd, 4)}},
  {on(FormClass::Index1), constant, 0, 13, {op(Access, 4)}},
  {on(FormClass::Index2), constant, 0, 14, {op(Access, 4)}, 0, 1},
  {on(FormClass::Index4), constant, 0, 15, {op(Access, 4)}, 0, 2},
  {on(FormClass::Index8), constant, 0, 16, {op(Access, 4)}, 0, 3},
  {on(FormClass::Index16), constant, 0, 17, {op(Access, 4)}, 0, 4},
  {on(FormClass::IndexReg), direct, 0, 0, {insn(0xaa0003e0, BASE, 0, TPR)}},
  // Of another image's record the load of such a place reads the word that
  // the fill computes, in the page the load of the record's pointer then
  // gives, and an add or an access at it counts from the thread pointer.
  {on(FormClass::Record), indirect, FormRow::InPage, 0, {word(ldr, 0x3ff).reach(lo12l)}},
  {indexes & ~(on(FormClass::IndexLoad) | on(FormClass::IndexReg)), direct, 0, 0, {op(Onto, 4)}},
  // What a page that holds its tests runs for each gate: the gate's load
  // into the page's own register, which the page overwrites, and a branch,
  // where the gate still holds its thunk and so has bit 0 set, into that
  // gate's part of the guard past the part's own test: a tbnz, or out of
  // its reach a tbz over a b.
  {on(FormClass::GateTest), anyMode, 0, 0, {insn(adrp, R).reach(page, To::Slot), insn(ldr, R, R).reach(lo12l, To::Slot), insn(0x37000000, R).reach(b14, To::Part, 12)}},
  {on(FormClass::GateFar), anyMode, 0, 0, {insn(adrp, R).reach(page, To::Slot), insn(ldr, R, R).reach(lo12l, To::Slot), insn(0x36000040, R), word(jump).reach(b26, To::Part, 12)}},
  // A guard runs, for each gate,
  //   adrp r, gate; ldr r, [r, :lo12:gate]; tbz r, #0, next
  //   adrp r, site; add r, r, :lo12:site; stp x30, r, [sp, #-16]!
  //   bl ensure; ldr x30, [sp], #16
  // since a gate that holds its thunk has bit 0 set. The call overwrites
  // x30, which lies saved under the site's address: an unwinder that meets
  // the call resumes at the site with x30 restored, as if the site's
  // function had made no call. The runtime learns which DLL to load from a
  // word before each gate's part, 32 bytes before where it returns: the
  // distance of the list of what that DLL's loading binds. Nothing runs
  // into a word: the first lies before the guard's entry, and each other
  // behind a jump over it. Then come the page's own instruction and a
  // branch back past it. The guard runs in the frame of the site's
  // function, so outside its calls it unwinds as that function does at the
  // site.
  {on(FormClass::GuardPart), anyMode, 0, 0, {word(0).reach(IMAGE_REL_ARM64_REL32, To::List), insn(adrp, R).reach(page, To::Slot), insn(ldr, R, R).reach(lo12l, To::Slot)}},
  {on(FormClass::GuardPart), anyMode, FormRow::NotLast, 0, {insn(0x36000100, R)}},
  {on(FormClass::GuardPart), anyMode, FormRow::Last, 0, {insn(0x360000c0, R)}},
  {on(FormClass::GuardPart), anyMode, 0, 0, {insn(adrp, R).reach(page, To::Site), insn(addImm, R, R).reach(lo12a, To::Site), insn(0xa9bf03fe, 0, 0, 0, R), mark(Saved), word(0x94000000).reach(b26, To::Ensure), word(0xf84107fe), mark(Body)}},
  {on(FormClass::GuardPart), anyMode, FormRow::NotLast, 0, {word(0x14000002)}},
  {on(FormClass::Guard), anyMode, 0, 0, {mark(Body), each(FormClass::GuardPart), word(0, ~0u).reach(page), word(jump).reach(b26, To::Site, 4)}},
  // A function table entry is where its code begins and its unwind
  // information, or holds that packed.
  {on(FormClass::Entry), anyMode, 0, 0, {word(0).reach(nb, To::Begin), word(0).reach(nb, To::Info)}},
  {on(FormClass::EntryPacked), anyMode, 0, 0, {word(0).reach(nb, To::Begin), imm(4)}},
  // What stands for an overridable default: b to the replacement, or the
  // load of the import's entry that holds it into x16 and br x16, behind
  // mov x1, x2 where a middle argument is dropped, which both conventions
  // pass alike.
  {on(FormClass::Override), direct, 0, 0, {word(jump).reach(b26)}},
  {on(FormClass::Override), indirect, 0, 0, {word(adrp | 16).reach(page), word(ldr | 16 << 5 | 16).reach(lo12l), word(0xd61f0200)}},
  {on(FormClass::OverrideMove) | on(FormClass::OverrideMoveSysV), anyMode, 0, 0, {word(0xaa0203e1)}},
  // A KCFI type's thunks, the check's target in x15 and the dispatch's in
  // x9, each part with its own literals after it: the 8 bytes before the
  // entry, the expected word, and the page mask. adrp, add x16 of the start;
  // sub x16, t, x16; movz, movk x17 of the extent; cmp; b.hs past the part;
  // ldr x17 of the back; ldr x16, [t, x17]; ldr x17 of the word; cmp; b.ne
  // to the trap; then ret, or mov x16, x9; br x16. Any other target: ldr
  // x17 of the mask; tst; b.eq to the trap; the compare; then the check
  // through its pointer, or the dispatch's way to it.
  {on(FormClass::TypeIn), bit(getThunkMode(1, false)), 0, 0, {word(adrp | 16).reach(page, To::Begin), word(addImm | 16 << 5 | 16).reach(lo12a, To::Begin), word(0xcb1001f0), word(0xd2a00011).reach(IMAGE_REL_LLVM_MOVW_UABS_G1, To::End), word(0xf2800011).reach(IMAGE_REL_LLVM_MOVW_UABS_G0_NC, To::End), word(0xeb11021f), word(0x54000162), word(0x580000d1)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, false)), 0, 0, {word(0xf87169f0), word(0x580000d1), word(0xeb11021f), word(0x54000001).reach(b19, To::Thunk), word(0xd65f03c0), imm(8, To::Back), imm(8)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, false)), 0, 0, {word(0x58000131), word(0xea1101ff), word(0x54000000).reach(b19, To::Thunk), word(0x58000111), word(0xf87169f0), word(0x58000111), word(0xeb11021f), word(0x54000001).reach(b19, To::Thunk)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, false)), 0, 0, {word(0x14000007), imm(8, To::Skip), imm(8, To::Back), imm(8)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, false)), 0, 0, {word(adrp | 16).reach(page, To::Begin), word(addImm | 16 << 5 | 16).reach(lo12a, To::Begin), word(0xcb100130), word(0xd2a00011).reach(IMAGE_REL_LLVM_MOVW_UABS_G1, To::End), word(0xf2800011).reach(IMAGE_REL_LLVM_MOVW_UABS_G0_NC, To::End), word(0xeb11021f), word(0x54000182), word(0x580000f1)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, false)), 0, 0, {word(0xf8716930), word(0x580000f1), word(0xeb11021f), word(0x54000001).reach(b19, To::Thunk), word(0xaa0903f0), word(0xd61f0200), imm(8, To::Back), imm(8)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, false)), 0, 0, {word(0x58000131), word(0xea11013f), word(0x54000000).reach(b19, To::Thunk), word(0x58000111), word(0xf8716930), word(0x58000111), word(0xeb11021f), word(0x54000001).reach(b19, To::Thunk)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, false)), 0, 0, {word(0x14000007), imm(8, To::Skip), imm(8, To::Back), imm(8)}},
  // The thread-pointer variants clear the type's tag before the compare, and
  // for a target in the range add the offset of its entry passed the thread
  // pointer where the tag (bit 7 of the byte at the entry - 1) is set and
  // the prefix's byte at the entry - 10 states the offset: ldrb, tbz; ldrb,
  // tbz; ldrsw, add. The check answers the target in x0, its other path
  // calling the check function with a frame.
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {word(adrp | 16).reach(page, To::Begin), word(addImm | 16 << 5 | 16).reach(lo12a, To::Begin), word(0xcb1001f0), word(0xd2a00011).reach(IMAGE_REL_LLVM_MOVW_UABS_G1, To::End), word(0xf2800011).reach(IMAGE_REL_LLVM_MOVW_UABS_G0_NC, To::End), word(0xeb11021f), word(0x540002e2), word(0x58000251)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {word(0xf87169e0), word(0x9240f810), word(0x58000231), word(0xeb11021f), word(0x54000001).reach(b19, To::Thunk), word(0xb6f80140), word(0x58000171), word(0xd1000a31)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {word(0x387169f0), word(0x360800d0), word(0x580000f1), word(0xd1002231), word(0xb8b169f0), word(0x8b1001e0), word(0xd65f03c0), word(0xaa0f03e0)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {word(0xd65f03c0), imm(8, To::Back), imm(8)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, true)), 0, 0, {word(0x58000151), word(0xea1101ff), word(0x54000000).reach(b19, To::Thunk), word(0x58000131), word(0xf87169e0), word(0x9240f810), word(0x58000111), word(0xeb11021f)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, true)), 0, 0, {word(0x54000001).reach(b19, To::Thunk), word(0x14000007), imm(8, To::Skip), imm(8, To::Back), imm(8)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {word(adrp | 16).reach(page, To::Begin), word(addImm | 16 << 5 | 16).reach(lo12a, To::Begin), word(0xcb100130), word(0xd2a00011).reach(IMAGE_REL_LLVM_MOVW_UABS_G1, To::End), word(0xf2800011).reach(IMAGE_REL_LLVM_MOVW_UABS_G0_NC, To::End), word(0xeb11021f), word(0x54000342), word(0x580002b1)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {word(0xf8716930), word(0x9240fa10), word(0x58000291), word(0xeb11021f), word(0x54000001).reach(b19, To::Thunk), word(0x580001f1), word(0x91001e31), word(0x38716930)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {word(0x36380150), word(0x58000171), word(0xd1000a31), word(0x38716930), word(0x360800d0), word(0x580000f1), word(0xd1002231), word(0xb8b16930)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {word(0x8b100130), word(0xd61f0200), word(0xaa0903f0), word(0xd61f0200), imm(8, To::Back), imm(8)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, true)), 0, 0, {word(0x58000151), word(0xea11013f), word(0x54000000).reach(b19, To::Thunk), word(0x58000131), word(0xf8716930), word(0x9240fa10), word(0x58000111), word(0xeb11021f)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, true)), 0, 0, {word(0x54000001).reach(b19, To::Thunk), word(0x14000007), imm(8, To::Skip), imm(8, To::Back), imm(8)}},
  // The part that follows a target's compare outside the range: for each
  // DLL of ours that the image imports and whose code holds the type, cmp t
  // with the start and the end that its pair of import entries holds, which
  // one ldp loads, b.lo and b.hs past the part, and else transfer as in the
  // range; then the guard function.
  {on(FormClass::TypeImported), bit(getThunkMode(1, false)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(addImm | 16 << 5 | 16).reach(lo12a, To::Slot), word(0xa9404610), word(0xeb1001ff), word(0x54000083), word(0xeb1101ff), word(0x54000042), word(0xd65f03c0)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, false)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(addImm | 16 << 5 | 16).reach(lo12a, To::Slot), word(0xa9404610), word(0xeb10013f), word(0x540000a3), word(0xeb11013f), word(0x54000062), word(0xaa0903f0)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, false)), 0, 0, {word(0xd61f0200)}},
  {on(FormClass::TypeImported), bit(getThunkMode(1, true)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(addImm | 16 << 5 | 16).reach(lo12a, To::Slot), word(0xa9404610), word(0xeb1001ff), word(0x54000263), word(0xeb1101ff), word(0x54000222), word(0xaa0f03e0)}},
  {on(FormClass::TypeImported), bit(getThunkMode(1, true)), 0, 0, {word(0x580001b1), word(0x91001e31), word(0x387169f0), word(0x36380130), word(0x58000131), word(0xd1000a31), word(0x387169f0), word(0x360800b0)}},
  {on(FormClass::TypeImported), bit(getThunkMode(1, true)), 0, 0, {word(0x580000b1), word(0xd1002231), word(0xb8b169f0), word(0x8b100000), word(0xd65f03c0), imm(8, To::Back)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, true)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(addImm | 16 << 5 | 16).reach(lo12a, To::Slot), word(0xa9404610), word(0xeb10013f), word(0x54000283), word(0xeb11013f), word(0x54000242), word(0x580001f1)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, true)), 0, 0, {word(0x91001e31), word(0x38716930), word(0x36380150), word(0x58000171), word(0xd1000a31), word(0x38716930), word(0x360800d0), word(0x580000f1)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, true)), 0, 0, {word(0xd1002231), word(0xb8b16930), word(0x8b100130), word(0xd61f0200), word(0xaa0903f0), word(0xd61f0200), imm(8, To::Back)}},
  {on(FormClass::TypeTail), bit(getThunkMode(1, false)), 0, 0, {word(adrp | 16).reach(page), word(ldr | 16 << 5 | 16).reach(lo12l), word(0xd61f0200)}},
  {on(FormClass::TypeTail), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {word(jump).reach(b26)}},
  {on(FormClass::TypeTail), bit(getThunkMode(1, true)), 0, 0, {word(0xa9bf7bfd), word(0x910003fd), word(adrp | 16).reach(page), word(ldr | 16 << 5 | 16).reach(lo12l), word(0xd63f0200), word(0xaa0f03e0), word(0xa8c17bfd), word(0xd65f03c0)}},
  // A __vfn check's other form: ldr x17 of the back; add #4; ldr w16, [x15,
  // x17]; ldr w17 of the marker's start; cmp; b.ne to the trap; the same
  // with sub #4 and the word; then the check, which a target in the range
  // passes too.
  {on(FormClass::TypeVfnOther), anyMode, 0, 0, {word(0x580001f1), word(0x91001231), word(0xb87169f0), word(0x180001d1), word(0x6b11021f), word(0x54000001).reach(b19, To::Thunk), word(0x58000131), word(0xd1001231)}},
  {on(FormClass::TypeVfnOther), anyMode, 0, 0, {word(0xb87169f0), word(0x18000131), word(0x6b11021f), word(0x54000001).reach(b19, To::Thunk), word(adrp | 16).reach(page), word(ldr | 16 << 5 | 16).reach(lo12l), word(0xd61f0200), imm(8, To::Back)}},
  {on(FormClass::TypeVfnOther), anyMode, 0, 0, {imm(4, To::Info), imm(4)}},
  // Where a type may reach code without a prefix of ours, what a mismatch
  // reaches compares the target with the word of each cell the type lists,
  // which the loader or the image's fill writes, and with each function of
  // the image it lists, and on a match transfers as in the range: adrp x16; ldr or add x16; cmp t, x16; b.ne; ret, or br
  // x16, which then holds the target. In an image that holds code of other
  // producers whose address it takes, which lies past the range and the
  // granted exports, it then tests that code's span as the range is tested
  // and traps outside it.
  {on(FormClass::TypeOpen), bit(getThunkMode(1, false)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(ldr | 16 << 5 | 16).reach(lo12l, To::Slot), word(0xeb1001ff), word(0x54000041), word(0xd65f03c0)}},
  {on(FormClass::TypeOpen), bit(getThunkMode(1, true)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(ldr | 16 << 5 | 16).reach(lo12l, To::Slot), word(0xeb1001ff), word(0x54000061), word(0xaa0f03e0), word(0xd65f03c0)}},
  {on(FormClass::TypeOpen), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(ldr | 16 << 5 | 16).reach(lo12l, To::Slot), word(0xeb10013f), word(0x54000041), word(0xd61f0200)}},
  {on(FormClass::TypeOpenHere), bit(getThunkMode(1, false)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(addImm | 16 << 5 | 16).reach(lo12a, To::Slot), word(0xeb1001ff), word(0x54000041), word(0xd65f03c0)}},
  {on(FormClass::TypeOpenHere), bit(getThunkMode(1, true)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(addImm | 16 << 5 | 16).reach(lo12a, To::Slot), word(0xeb1001ff), word(0x54000061), word(0xaa0f03e0), word(0xd65f03c0)}},
  {on(FormClass::TypeOpenHere), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {word(adrp | 16).reach(page, To::Slot), word(addImm | 16 << 5 | 16).reach(lo12a, To::Slot), word(0xeb10013f), word(0x54000041), word(0xd61f0200)}},
  {on(FormClass::TypeBound), bit(getThunkMode(1, false)) | bit(getThunkMode(1, true)), 0, 0, {word(adrp | 16).reach(page, To::Begin), word(addImm | 16 << 5 | 16).reach(lo12a, To::Begin), word(0xcb1001f0), word(0xd2a00011).reach(IMAGE_REL_LLVM_MOVW_UABS_G1, To::End), word(0xf2800011).reach(IMAGE_REL_LLVM_MOVW_UABS_G0_NC, To::End), word(0xeb11021f), word(0x54000002).reach(b19, To::Thunk)}},
  {on(FormClass::TypeBound), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {word(adrp | 16).reach(page, To::Begin), word(addImm | 16 << 5 | 16).reach(lo12a, To::Begin), word(0xcb100130), word(0xd2a00011).reach(IMAGE_REL_LLVM_MOVW_UABS_G1, To::End), word(0xf2800011).reach(IMAGE_REL_LLVM_MOVW_UABS_G0_NC, To::End), word(0xeb11021f), word(0x54000002).reach(b19, To::Thunk)}},
  // Before an open type's mismatch gives a target the guard function, one of
  // ours fails fast: ldr x17 of the mask; tst; b.eq past the part, where no
  // prefix is readable; ldr x17 of the back; ldr w16, [t, x17]; ldr w17 of
  // the marker's end; cmp; b.eq to the trap; b past the part.
  {on(FormClass::TypeMarker), bit(getThunkMode(1, false)) | bit(getThunkMode(1, true)), 0, 0, {word(0x58000131), word(0xea1101ff), word(0x54000180), word(0x58000111), word(0xb87169f0), word(0x18000111), word(0x6b11021f), word(0x54000000).reach(b19, To::Thunk)}},
  {on(FormClass::TypeMarker), bit(getThunkMode(1, false)) | bit(getThunkMode(1, true)), 0, 0, {word(0x14000006), imm(8, To::Skip), imm(8, To::Back), imm(4, To::Constant)}},
  {on(FormClass::TypeMarker), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {word(0x58000131), word(0xea11013f), word(0x54000180), word(0x58000111), word(0xb8716930), word(0x18000111), word(0x6b11021f), word(0x54000000).reach(b19, To::Thunk)}},
  {on(FormClass::TypeMarker), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {word(0x14000006), imm(8, To::Skip), imm(8, To::Back), imm(4, To::Constant)}},
  // mov w0, FAST_FAIL_GUARD_ICALL_CHECK_FAILURE_XFG; brk #0xf003.
  {on(FormClass::TypeTrap), anyMode, 0, 0, {word(0x52800800), word(0xd43e0060)}},
  // stp x29, x30; mov x29, sp; mov x15, x9; the check through its pointer;
  // mov x16, x15, which it keeps; ldp x29, x30; br x16.
  {on(FormClass::TypeGuardBr), anyMode, 0, 0, {word(0xa9bf7bfd), word(0x910003fd), word(0xaa0903ef), word(adrp | 16).reach(page), word(ldr | 16 << 5 | 16).reach(lo12l), word(0xd63f0200), word(0xaa0f03f0), word(0xa8c17bfd)}},
  {on(FormClass::TypeGuardBr), anyMode, 0, 0, {word(0xd61f0200)}},
};
// clang-format on
static_assert(areSound(arm64Rows));

// An add or an access takes its target's offset in the page its load's
// adrp gives, cbz and cbnz are a test and its jump in one, and a branch
// counts its distance from itself. A guard begins past its first word. A
// base site in register 31 has no form: its forms name the base where 31 is
// sp or the zero register, which hold no base.
AArch64::AArch64() {
  machine = IMAGE_FILE_MACHINE_ARM64;
  symbolicRel = IMAGE_REL_ARM64_ADDR64;
  rvaRel = nb;
  bindsWhole = testIsJump = true;
  reachFrom = codeAlign = guardEntry = 4;
  oneWidth = true;
  maxBaseReg = 30;
  viaPointer = ":got:{0}";
  setRows(arm64Rows);
}

// An object of another producer states nothing of its instructions: its
// page or page offset is a site where its instruction is proved one of
// these, each with no offset: an adrp, add Xd, Xn, #0, and the load of a
// whole pointer, ldr Xd, [Xn].
static constexpr struct {
  RelocSite site;
  uint32_t mask, value;
} proofs[] = {{RelocSite::Page, 0xffffffe0, 0x90000000},
              {RelocSite::Address, 0xfffffc00, 0x91000000},
              {RelocSite::Load, 0xfffffc00, 0xf9400000}};

// A typed object's types state the instruction at each site, so there a
// native page offset is at an instruction that the link only gives its
// value, and a page is a site where its field holds no addend, or where it
// is that of the word of a thread-local's offset, which has none to add to. A
// page that is one site with the instruction after it is the site its own type
// states that instruction is.
RelocSite AArch64::getSite(const SectionChunk &sc, size_t i,
                           const RelocRow &row) const {
  const coff_relocation &rel = sc.getRelocs()[i];
  ArrayRef<uint8_t> data = sc.getContents();
  if (isPairSite(machine, rel.Type)) {
    FoldKind k = getFoldKind(rel.Type);
    return k == FoldKind::Add    ? RelocSite::Address
           : k == FoldKind::Read ? RelocSite::Read
                                 : RelocSite::Load;
  }
  bool page = row.Site == RelocSite::Page;
  if (!page && (rel.Type >> 15 || row.Part != RelocPart::Lo12 ||
                row.Site == RelocSite::Field))
    return row.Site;
  if (rel.VirtualAddress + 4 > data.size())
    return RelocSite::Field;
  if (sc.file->typed)
    return page && (row.has(RelocFlag::Got) ||
                    !readRelocField(RelocField::Adr21,
                                    data.drop_front(rel.VirtualAddress)))
               ? RelocSite::Page
               : RelocSite::Field;
  uint32_t insn = read32le(data.data() + rel.VirtualAddress),
           next = rel.VirtualAddress + 8 > data.size()
                      ? 0
                      : read32le(data.data() + rel.VirtualAddress + 4);
  // Such an object calls through a pointer by loading it and branching to
  // the register at once, which takes no address.
  for (const auto &proof : proofs)
    if (proof.site == row.Site && (insn & proof.mask) == proof.value &&
        (row.Site != RelocSite::Load || !sc.getPair(rel)))
      return row.Site == RelocSite::Load && (next & 0xffdffc1f) == 0xd61f0000 &&
                     (next >> 5 & 31) == (insn & 31)
                 ? RelocSite::Call
                 : row.Site;
  return RelocSite::Field;
}

// A store in another producer's object has opc 0 of a general register and
// an even opc of a vector one.
static constexpr struct {
  uint32_t mask, value;
} stores[] = {{0x04c00000, 0}, {0x04400000, 0x04000000}};

// An add takes the address. A load or store reads the bytes of its
// register, but a store, which a typed object's type states.
bool AArch64::readsAt(const SectionChunk &sc, size_t i, unsigned &width) const {
  const coff_relocation &rel = sc.getRelocs()[i];
  width = 0;
  // A pair's add takes the address, and its load reads a word or a
  // doubleword.
  if (isPairSite(machine, rel.Type)) {
    FoldKind k = getFoldKind(rel.Type);
    width =
        k == FoldKind::Add     ? 0
        : k == FoldKind::LoadQ ? 16
        : k == FoldKind::LoadX || k == FoldKind::Read || k == FoldKind::LoadD
            ? 8
            : 4;
    return true;
  }
  if (getRelocRow(machine, rel.Type)->Field != RelocField::Imm12Ldr ||
      rel.VirtualAddress + 4 > sc.getContents().size())
    return true;
  uint32_t insn = read32le(sc.getContents().data() + rel.VirtualAddress);
  width = 1u << COFF::detail::getLdrScale(insn);
  bool store =
      sc.file->typed && rel.Type == IMAGE_REL_LLVM_PAGEOFFSET_12L_STORE;
  for (const auto &proof : stores)
    store |= !sc.file->typed && (insn & proof.mask) == proof.value;
  return !store;
}

// The field that holds the offset of an add or an access from the register
// a load set: an add's immediate, or a load or store's scaled one, or that
// of a pair. The load of a record's word reaches the word itself.
static RelocField getOffsetField(const RelocRow &row, uint16_t type) {
  return row.Form != FormClass::UseOffset ? RelocField::None
         : row.Use == FusedUse::Add       ? RelocField::Imm12
         : getArm64AccessKind(type) == Arm64AccessKind::Pair
             ? RelocField::Pair7
             : RelocField::Imm12Ldr;
}

// A pair's signed field of seven bits holds an offset in a page only where
// the offset of its target in the page is known to be small.
bool AArch64::getPageOffset(const SectionChunk &sc, const coff_relocation &rel,
                            int64_t &offset, uint64_t &size,
                            uint64_t &range) const {
  const RelocRow *row = getRelocRow(IMAGE_FILE_MACHINE_ARM64, rel.Type);
  RelocField field = getOffsetField(*row, rel.Type);
  if (field == RelocField::None)
    return false;
  ArrayRef<uint8_t> insn = sc.getContents().slice(rel.VirtualAddress, 4);
  uint32_t word = read32le(insn.data());
  size = field == RelocField::Imm12
             ? 1
             : 1ull << (field == RelocField::Pair7
                            ? COFF::detail::getPairScale(word)
                            : COFF::detail::getLdrScale(word));
  offset = readRelocField(field, insn);
  range = (field == RelocField::Pair7 ? 63 : 4095) * size;
  return true;
}

void AArch64::writePadding(uint8_t *loc, unsigned size, uint32_t) const {
  for (unsigned at = 0; at + 4 <= size; at += 4)
    write32le(loc + at, nop);
}

bool AArch64::holdsTests(const SectionChunk &sc, size_t i) const {
  return sc.getAux()->relocs[i].gates <= 8;
}

unsigned AArch64::encode(const FormPiece &c, unsigned &in, const Site &s,
                         const FormOut *o, unsigned off) const {
  if (!o)
    return c.n;
  uint8_t *out = o->buf + off;
  uint32_t insn = c.bits;
  if (c.kind == PieceKind::Op) {
    // A word: its bits, what its mask keeps of the site's, its registers
    // and its field.
    static const uint8_t slots[] = {0, 5, 16, 10};
    if (c.bits >> 32)
      insn |= read32le(s.old.data() + 4 * c.x) & c.bits >> 32;
    for (unsigned k = 0; k != 4; ++k)
      if (unsigned sel = c.y >> 2 * k & 3)
        insn |= s.reg[sel - 1] << slots[k];
    write32le(out, insn);
    if (c.type)
      apply(c, s, *o, off);
    return 4;
  }
  const Relocation *r = &s.sc->getAux()->relocs[s.i];
  uint64_t to = getFixupRVA(o->to[To::Target]), p = o->p + off;
  int64_t v = o->to[To::Constant].addend;
  uint16_t type = 0;
  switch (unsigned(c.kind) - unsigned(PieceKind::Op)) {
  case Movz:
    insn = (0xd2800000 ^ (v < 0 ? 0x40000000 : 0)) |
           ((v < 0 ? ~v : v) & (c.bits ? c.bits : 0xffff)) << 5 |
           (read32le(s.old.data() + 4 * c.x) & 31);
    break;
  case Movk:
    insn = 0xf2a00000 | uint32_t(v >> 16 & 0xffff) << 5 |
           (read32le(s.old.data() + 4 * c.x) & 31);
    break;
  case TlsAdd:
    insn = addImm | (v > 0xfff) << 22 |
           uint32_t(v > 0xfff ? v >> 12 : v) << 10 | s.reg[2] << 5 | s.reg[1];
    break;
  case Access: {
    // The size, the kind of register and the operation stay; the offset is
    // an unsigned one of twelve bits.
    uint32_t own = read32le(s.old.data());
    insn = (own & 0xffc0001f) | 1 << 24 |
           uint32_t(v >> COFF::detail::getLdrScale(own)) << 10 | s.reg[2] << 5;
    break;
  }
  case Onto: {
    unsigned at = r->second ? 16 : 5;
    insn = (read32le(s.old.data()) & ~(31u << at)) |
           (*s.sc->file->getSiteFact(*s.sc, s.i, SiteFactThreadPointer) & 31)
               << at;
    break;
  }
  case Offset: {
    RelocField field = getOffsetField(*s.row, s.type);
    uint32_t own = read32le(s.old.data() + s.before);
    v = readRelocField(field, s.old);
    // A site directly after a pointer's load that went whole with its page
    // does the work of the three: an adr of what it added its offset to, or
    // a literal load of what it read there. So does an access that reads a
    // copy apart from its register, where a literal load reaches it, and
    // else stays.
    int64_t d = int64_t(to + v - p);
    if ((r->second && isInt<21>(d) && !(d & 3)) ||
        (s.i > 1 && r[-2].is(Mode::Page) && !r[-2].rung &&
         r[-2].offset + 8 == r->offset)) {
      bool adds = s.row->Use == FusedUse::Add;
      insn =
          folds[adds ? 0 : unsigned(getArm64AccessKind(s.type))] | (own & 31);
      type = adds ? adr : literal;
      to += v;
      break;
    }
    if (r->second) {
      write32le(out, own);
      return 4;
    }
    // The register holds the page of what the pointer names, or that page
    // plus an offset, which the sum then lies in.
    write32le(out, own);
    v += to & 0xfff;
    writeRelocField(field, {out, 4}, r->biased ? v & 0xfff : v);
    return 4;
  }
  case Br: {
    // The branch its object has where the form is the object's, and else the
    // opposite one, whose bit getArm64InvertBit names: a cb<cc> below EQ
    // then swaps its registers, or takes its immediate one higher from an
    // even condition and one lower from an odd one. A pair's branch is the
    // instruction before its b, and the wide form's jumps over the b.
    unsigned m = s.type - IMAGE_REL_LLVM_JUMP;
    Jump j = getJump(m);
    bool wide = c.bits;
    insn = read32le(s.old.data());
    if (wide != j.Over && j.Shape != JumpShape::Jmp) {
      insn ^= 1u << getArm64InvertBit(j.Shape);
      if (j.Shape == JumpShape::CmpReg && j.Cond < 6)
        insn = (insn & ~0x1f001fu) | (insn >> 16 & 31) | (insn & 31) << 16;
      else if (j.Shape == JumpShape::CmpImm && j.Cond < 6)
        insn += j.Cond & 1 ? -(1u << 15) : 1u << 15;
    }
    type = IMAGE_REL_LLVM_JUMP + (m & ~JumpOver);
    if (wide)
      to = p + 8;
    break;
  }
  case Last:
    insn = (read32le(s.old.end() - 4) & ~(31u << 5)) | s.reg[2] << 5;
    break;
  case Fold:
    // A pair's literal load, by its kind, into its load's register.
    insn = folds[unsigned(getFoldKind(s.type))] |
           (read32le(s.old.data() + 4) & 31);
    type = literal;
    break;
  case B:
    // A test that names nothing jumps as far as it did.
    insn = jump |
           (r->sym ? 0
                   : SignExtend32<19>(read32le(s.old.data() + s.before) >> 5) &
                         0x3ffffff);
    type = r->sym ? b26 : 0;
    break;
  }
  write32le(out, insn);
  if (type && !applyValue(machine, out, type, to, p))
    reportRange(s, type, o->to[To::Target].sym);
  return 4;
}

// The bytes of an unwind code, as Windows counts them.
static unsigned getUnwindCodeSize(uint8_t c) {
  static const uint8_t wide[32] = {4, 1, 2, 1, 1, 1, 1, 3, 1, 1, 1,
                                   1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
                                   1, 1, 2, 3, 4, 5, 1, 1, 1, 1};
  return c < 0xc0 ? 1 : c < 0xe0 ? 2 : wide[c - 0xe0];
}

// Moves i past at most n of the codes from i, stopping at their end, and
// returns the instructions those stand for: a custom code stands for none.
static unsigned walkUnwound(ArrayRef<uint8_t> codes, size_t &i,
                            unsigned n = ~0u) {
  unsigned insns = 0;
  for (; n && i < codes.size() && (codes[i] & 0xfe) != 0xe4; --n) {
    insns += codes[i] < 0xe8 || codes[i] >= 0xf8;
    i += getUnwindCodeSize(codes[i]);
  }
  return insns;
}

// A page in a prologue or an epilogue holds no tests: the unwind codes there
// count their instructions, so it takes the last of its forms, the branch
// to its guard. What unwinds the guard is what unwinds the site, as code
// that runs past its function's prologue is unwound, from the function table
// entry that begins last at or before it: of an entry's packed unwind data,
// the data of such code, which is its own with another flag, since its
// canonical prologue and epilogue hold no instruction that names a symbol;
// of another's, the unwind codes that Windows runs at the site: the
// prologue's less those of the instructions not yet run, an epilogue's less
// those it has run, and else all of them; none where no entry covers the
// site, which is then in a leaf. A guard can have none where the entry's
// unwind data is neither in the object nor packed.
unsigned AArch64::getGuard(Site &s, FormOut &o, const FormRow &,
                           SmallVector<uint8_t, 12> &unwind) const {
  uint32_t offset = s.sc->getRelocs()[s.i].VirtualAddress;
  unwind.assign(4, 0);
  const SectionChunk *pdata = nullptr, *xdata = nullptr;
  uint32_t entry = 0, begin = 0;
  for (Chunk *c : s.sc->file->getChunks()) {
    auto *p = dyn_cast_or_null<SectionChunk>(c);
    if (!p || !p->getSectionName().starts_with(".pdata"))
      continue;
    ArrayRef<uint8_t> d = p->getContents();
    for (const coff_relocation &rel : p->getRelocs()) {
      auto *f = dyn_cast_or_null<DefinedRegular>(p->getRelocTarget(rel));
      uint32_t at = rel.VirtualAddress;
      if (at % 8 || at + 8 > d.size() || !f || f->getChunk() != s.sc)
        continue;
      uint32_t start = f->getValue() + read32le(&d[at]);
      if (start > offset || (pdata && start < begin))
        continue;
      pdata = p;
      entry = at;
      begin = start;
    }
  }
  if (!pdata)
    return FormClass::Guard;
  uint32_t info = read32le(&pdata->getContents()[entry + 4]),
           k = (offset - begin) / 4;
  for (const coff_relocation &u : pdata->getRelocs())
    if (auto *x = dyn_cast_or_null<DefinedRegular>(
            u.VirtualAddress == entry + 4 ? pdata->getRelocTarget(u)
                                          : nullptr)) {
      xdata = x->getChunk();
      info += x->getValue();
    }
  if (!xdata) {
    // Flag 2 states code that has neither prologue nor epilogue.
    if (k < (info >> 2 & 0x7ff))
      write32le(unwind.data(), (info & ~0x1fffu) | 2);
    return (info & 3) == 1 || (info & 3) == 2 ? unsigned(FormClass::Guard)
                                              : unsigned(Fault::Unwind);
  }
  if (info + 8 > xdata->getSize())
    return Fault::Unwind;
  ArrayRef<uint8_t> x = xdata->getContents().drop_front(info);
  ARM::WinEH::ExceptionDataRecord h(
      reinterpret_cast<const support::ulittle32_t *>(x.data()), true);
  uint32_t length = h.FunctionLengthInBytesAArch64() / 4;
  if (k >= length)
    return FormClass::Guard;
  ArrayRef<uint8_t> all = h.UnwindByteCode();
  if (all.end() > x.end())
    return Fault::Unwind;
  ArrayRef<support::ulittle32_t> scopes;
  if (!h.E())
    scopes = h.EpilogueScopes();
  size_t from = 0, end = 0;
  unsigned prologue = walkUnwound(all, end);
  if (k < prologue) {
    walkUnwound(all, from, prologue - k);
    s.edge = true;
  }
  // An epilogue is its codes' instructions and the return. The one that a
  // header states ends the function.
  for (size_t i = 0; !s.edge && i != (h.E() ? 1 : scopes.size()); ++i) {
    ARM::WinEH::EpilogueScope scope(h.E() ? support::ulittle32_t(0)
                                          : scopes[i]);
    size_t index =
        h.E() ? h.EpilogueCount() : scope.EpilogueStartIndexAArch64();
    end = index;
    uint32_t run = walkUnwound(all, end) + 1,
             at = h.E() ? length - run : scope.EpilogueStartOffset();
    if (k < at || k >= at + run)
      continue;
    from = index;
    walkUnwound(all, from, k - at);
    s.edge = true;
  }
  end = from;
  while (end < all.size() && all[end] != 0xe4)
    end += getUnwindCodeSize(all[end]);
  unwind.append(all.begin() + from, all.begin() + std::min(end, all.size()));
  return FormClass::Guard;
}

// A stretch outside the guard's calls unwinds as the site's function does
// at the site: by that function's packed data, as code with neither
// prologue nor epilogue, or by its codes there. A call and the load after
// it unwind to the site as the address the call saved beside x30. Unwind
// information of more than 31 words of codes counts them in a second header
// word.
unsigned AArch64::getEntry(COFFLinkerContext &ctx, unsigned kind, const Site &s,
                           FormOut &o, ArrayRef<uint8_t> unwind) const {
  static const uint8_t pushed[] = {0xd2, 0xc1, 0xec, 0xd2, 0xc0, 0x01};
  uint32_t packed = read32le(unwind.data()),
           words = (o.to[To::End].addend - o.to[To::Begin].addend) / 4;
  if (kind == Body && packed) {
    o.to[To::Constant].addend = packed | words << 2;
    return FormClass::EntryPacked;
  }
  ArrayRef<uint8_t> codes =
      kind == Body ? unwind.drop_front(4) : ArrayRef(pushed);
  SmallVector<uint8_t, 32> v(8, 0);
  v.push_back(0xe5);
  v.append(codes.begin(), codes.end());
  v.push_back(0xe4);
  v.resize(alignTo(v.size(), 4), 0xe3);
  uint32_t n = v.size() / 4 - 2, skip = n < 32 ? 4 : 0;
  write32le(v.data() + skip, words | (n < 32 ? n << 27 : 0));
  if (n >= 32)
    write32le(v.data() + 4, n << 16);
  o.to[To::Info].chunk = getBlob(
      ctx, ".xdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
      ArrayRef<uint8_t>(v).drop_front(skip), {}, 4);
  return FormClass::Entry;
}

static AArch64 aarch64Target;

Target &lld::coff::getTarget(MachineTypes machine) {
  return machine == IMAGE_FILE_MACHINE_AMD64 ? getX86_64Target()
                                             : aarch64Target;
}
