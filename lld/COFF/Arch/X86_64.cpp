//===- X86_64.cpp ---------------------------------------------------------===//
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
#include "lld/Common/X86Instructions.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/Support/Endian.h"

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

namespace {
class X86_64 final : public Target {
public:
  X86_64();
  bool holdsTests(const SectionChunk &sc, size_t i) const override;
  RelocSite getSite(const SectionChunk &sc, size_t i,
                    const RelocRow &row) const override;
  bool readsAt(const SectionChunk &sc, size_t i,
               unsigned &width) const override;
  void writePadding(uint8_t *loc, unsigned size, uint32_t index) const override;

protected:
  unsigned encode(const FormPiece &c, unsigned &in, const Site &s,
                  const FormOut *o, unsigned off) const override;
  unsigned getGuard(Site &s, FormOut &o, const FormRow &f,
                    SmallVector<uint8_t, 12> &unwind) const override;
  unsigned getEntry(COFFLinkerContext &ctx, unsigned kind, const Site &s,
                    FormOut &o, ArrayRef<uint8_t> unwind) const override;
};

// The operand pieces. An instruction with a ModRM byte is its prefix, its
// opcode and that byte: x is its register, one of a form's or with 8 set an
// opcode's digit, and y's high nibble its other operand, which the registers
// that y's low bits name form: memory at rip; a register; memory at a
// register plus 32 bits, which rorx reads behind its own prefix and opcode;
// or at the sum of two and 8 bits. The next three bytes of the site, a
// load's prefix, opcode and ModRM, are those of the opcode with the load's
// register in the rm field. A jump is the bytes before its field of the one
// the site's type states, in its long form where bits is 1. And a byte takes
// a register's low three bits, at bit y, behind a prefix where they are an
// opcode's and name r8 to r15.
enum X86Op : uint8_t { ModRM, ToRm, JumpOp, RegOp };
enum : uint8_t { AtRip, Reg = 0x10, Mem = 0x20, Rorx = 0x30, Sum = 0x40 };
// A ModRM opcode of 32 bits, which takes no REX.W.
constexpr uint32_t W0 = 0x100;
// A form's registers: the site's and a guard's helper, or a base site's
// base and thread pointer.
enum : uint8_t { R, H, T = 1, TPR = 2 };
constexpr uint8_t ext(uint8_t digit) { return 8 | digit; }
constexpr FormPiece modrm(uint32_t opcode, uint8_t r, uint8_t form) {
  return op(ModRM, 0, opcode, r, form);
}
constexpr FormPiece reg(uint8_t bits, uint8_t r, uint8_t shift = 0) {
  return op(RegOp, 1, bits, r, shift);
}
constexpr FormPiece rel32(uint8_t to = To::Target, int32_t add = 0) {
  return field(IMAGE_REL_AMD64_REL32, 4, to, add);
}
constexpr FormPiece rel8() { return field(IMAGE_REL_LLVM_JUMP + JumpShort, 1); }
} // namespace

// clang-format off
static constexpr uint64_t
    load = on(FormClass::Load) | on(FormClass::Read),
    address = on(FormClass::Address),
    call = on(FormClass::Call) | on(FormClass::LoadCall),
    dead = on(FormClass::Jump) | on(FormClass::Jmp) | on(FormClass::Test) | on(FormClass::Use) |
           on(FormClass::Stated) | on(FormClass::Record),
    anyClass = ~uint64_t(0);
static constexpr uint8_t
    applied = bit(Mode::Apply), direct = bit(Mode::Direct),
    indirect = bit(Mode::Indirect), constant = bit(Mode::Const);
static constexpr uint16_t
    tests = FormRow::Gated | FormRow::Tests,
    waits = FormRow::Gated | FormRow::Waits,
    fills = FormRow::Gated | FormRow::Keeps;
// classes, modes, flags, reach, code, more
static constexpr FormRow x86Rows[] = {
  // A load of a pointer and the lea of what it points to are each other
  // but for an opcode: the prefixes, the other opcode, and the ModRM byte
  // before the field.
  {load, direct, 0, 32, {head(2), lit(0x8d), tail(1, 5), rel32()}},
  {address, indirect, 0, 32, {head(2), lit(0x8b), tail(1, 5), rel32()}},
  // The load of a pointer that holds a constant is, where the load writes
  // all of its register, the xor of it for a zero where the flags are dead,
  // or mov r32, imm32 of one from zero; and else mov r/m64, imm32 of it, as
  // is that of a thread-local's offset word, or add r/m64, imm32 where the
  // word is added; and a call through the register that follows the load
  // stays. A call through a pointer that holds zero calls zero through r11,
  // as it would have faulted, and through no other constant.
  {load, constant, FormRow::Unsigned | FormRow::Clobbers, 1, {modrm(0x31 | W0, R, Reg | R)}, 0, 1},
  {load, constant, FormRow::Unsigned, 32, {op(RegOp, 0, 0xb8, R), imm(4)}},
  {load, constant, 0, 32, {head(3), op(ToRm, 3, 0xc7), imm(4)}},
  {on(FormClass::LoadCall), constant, 0, 32, {head(3), op(ToRm, 3, 0xc7), imm(4), keep(0)}},
  {on(FormClass::Call), constant, FormRow::Keeps, 0, {lit(0xd3ff41db3145, 6), fill(FormPad::Nops)}},
  // A call through a pointer is call rel32. One spare byte is an addr32
  // prefix, which leaves the return address where it was; more are a
  // no-operation that the call returns to.
  {call, direct, 0, 32, {fill(FormPad::CallPrefix), lit(0xe8), rel32(), fill(FormPad::Nops)}},
  // A jump is the one it becomes (getFormJump), with a distance of a byte
  // or, out of that reach, in its long form: a direct one, and a jump
  // through a pointer that the scan made direct.
  {on(FormClass::Jmp), applied | direct, 0, 8, {op(JumpOp, 0), rel8(), fill(FormPad::Jump)}},
  {on(FormClass::Jmp), applied | direct, 0, 32, {op(JumpOp, 0, 1), rel32(), fill(FormPad::Jump)}},
  {on(FormClass::Jump), direct, 0, 8, {op(JumpOp, 0), rel8(), fill(FormPad::Jump)}},
  {on(FormClass::Jump), direct, 0, 32, {op(JumpOp, 0, 1), rel32(), fill(FormPad::Jump)}},
  // An instruction nothing needs goes, or is one no-operation.
  {on(FormClass::Read), bit(Mode::Dead), 0, 0, {fill(FormPad::Overrides)}},
  {dead, bit(Mode::Dead), 0, 0, {fill(FormPad::Nops)}},
  // The base of the image's thread-locals: mov t, [rip + place]; add t, tp.
  // Or lea t, [tp + C] of a place the link knows. Or, in an executable
  // whose thread-locals are wide, rorx t, [tp + H], 17 and the site's own
  // last instruction, the xor with the image's key, which lies 16 bytes
  // past what the site reaches. What a site that keeps its size has over
  // them goes before the last instruction.
  {on(FormClass::Tls), direct, 0, 32, {modrm(0x8b, T, AtRip), rel32(), fill(FormPad::Prefixes), modrm(0x03, T, Reg | TPR)}},
  {on(FormClass::Tls), constant, 0, 32, {fill(FormPad::Prefixes), modrm(0x8d, T, Mem | TPR), imm(4)}},
  {on(FormClass::Tls), indirect, 0, 32, {modrm(0, T, Rorx | TPR), lit(TP_H, 4), lit(17), fill(FormPad::Prefixes), tail(3, 7), rel32(To::Target, TP_KEY_AT)}, 5},
  // A site whose code its object states has that code.
  {on(FormClass::Stated), direct | indirect | constant, FormRow::Stated, 32, {}},
  // The load of a word of a thread-local's record of the image's own: the
  // lea of the place word, whose address the record's first word is, or
  // mov r32, imm32 of the place among the image's thread-locals that
  // another of its words states. Of another image's record, it is the load
  // of the word that the fill computes in that word's place.
  {on(FormClass::Record), direct, 0, 32, {modrm(0x8d, R, AtRip), rel32()}},
  {on(FormClass::Record), indirect, 0, 32, {modrm(0x8b, R, AtRip), rel32()}},
  {on(FormClass::Record), constant, 0, 32, {op(RegOp, 0, 0xb8, R), imm(4)}},
  // A site that first has DLLs loaded holds the tests of its gates before
  // its own code, where it is a load or lea that may grow, or calls a guard
  // that only waits and then runs as it is, where its code may grow and its
  // guard gives no value of its own; and else is the call of its guard.
  {load | address, anyMode, tests, 32, {each(FormClass::GateTest), own()}},
  {anyClass, anyMode, waits, 32, {lit(0xe8), rel32(To::Guard), own()}},
  {anyClass, anyMode, fills, 32, {lit(0xe8), rel32(To::Guard), fill(FormPad::Nops)}},
  // A gate holds its DLL's load thunk until the DLL has loaded, and the
  // stub that loads it keeps every register and the flags. Where the flags
  // are dead a gate's test is
  //   lea r, [thunk]; cmp [gate], r; jne +5; call ensure
  // and where they are live
  //   lea h, [thunk]; not h; mov r, [gate]; lea rcx, [r + h + 1]; jrcxz call
  // so that rcx is zero while the gate holds the thunk, with the calls out
  // of line, each jumping back to the next gate's test.
  {on(FormClass::GateTest), anyMode, 0, 0, {modrm(0x8d, R, AtRip), rel32(To::Thunk), modrm(0x39, R, AtRip), rel32(To::Slot), lit(0xe80575, 3), rel32(To::Ensure)}},
  {on(FormClass::GateLive), anyMode, 0, 0, {modrm(0x8d, H, AtRip), rel32(To::Thunk), modrm(0xf7, ext(2), Reg | H), modrm(0x8b, R, AtRip), rel32(To::Slot), modrm(0x8d, ext(1), Sum | R | H << 2), lit(0xe301, 2), imm(1, To::Skip)}},
  {on(FormClass::GateCall), anyMode, 0, 0, {lit(0xe8), rel32(To::Ensure), lit(0xeb), imm(1, To::Back)}},
  // A guard. A site that loads an address into a register it overwrites
  // has its tests, its own load and ret: with the flags dead on that
  // register, pushing nothing, so that it unwinds as any leaf; with them
  // live behind push h, h being rcx, or rax where the register is rcx, or
  // with no push where the site's object states h dead, as a leaf. Any
  // other instruction is run by the guard itself, past the same tests on
  // rax with rcx and rax saved, outside the range that its unwind data
  // covers, so that it unwinds as its function's own. The guard of a place
  // before an instruction runs none: it tests the same way and returns to
  // the instruction, which the stack is then whole for.
  {on(FormClass::Guard), anyMode, 0, 0, {each(FormClass::GateTest), own(), lit(0xc3)}},
  {on(FormClass::GuardValue), anyMode, FormRow::Saves, 0, {mark(FormClass::InfoValue), reg(0x50, H), each(FormClass::GateLive), own(), reg(0x58, H), lit(0xc3), each(FormClass::GateCall)}},
  {on(FormClass::GuardValue), anyMode, FormRow::Frees, 0, {each(FormClass::GateLive), own(), lit(0xc3), each(FormClass::GateCall)}},
  {on(FormClass::GuardInsn), anyMode, 0, 0, {mark(FormClass::InfoInsn), lit(0x5051, 2), each(FormClass::GateLive), lit(0xeb5958, 3), imm(1, To::Calls), each(FormClass::GateCall), mark(0)}},
  {on(FormClass::GuardInsn), anyMode, 0, 0, {own(), lit(0xc3)}},
  {on(FormClass::GuardWait), anyMode, 0, 0, {mark(FormClass::InfoWait), lit(0x5051, 2), each(FormClass::GateLive), lit(0xc35958, 3), each(FormClass::GateCall)}},
  // Their unwind information states the pushes, and that the epilogue, the
  // pops and the ret or jump, is followed by the calls; and a function
  // table entry is where its code begins and ends and that information.
  {on(FormClass::InfoValue), anyMode, 0, 0, {lit(0x060200030102, 6), imm(1, To::Calls, 2), lit(0x0106, 2), reg(0, H, 4), lit(0, 2)}},
  {on(FormClass::InfoInsn), anyMode, 0, 0, {lit(0x060400040202, 6), imm(1, To::Calls, 4), lit(0x1001000206, 5)}},
  {on(FormClass::InfoWait), anyMode, 0, 0, {lit(0x060300040202, 6), imm(1, To::Calls, 3), lit(0x1001000206, 5)}},
  {on(FormClass::Entry), anyMode, 0, 0, {field(IMAGE_REL_AMD64_ADDR32NB, 4, To::Begin), field(IMAGE_REL_AMD64_ADDR32NB, 4, To::End), field(IMAGE_REL_AMD64_ADDR32NB, 4, To::Info)}},
  // What stands for an overridable default: jmp to the replacement, or
  // through the import's entry that holds it, behind mov rdx, r8 or, by the
  // System V convention, mov rsi, rdx where a middle argument is dropped.
  {on(FormClass::Override), direct, 0, 0, {lit(0xe9), rel32()}},
  {on(FormClass::Override), indirect, 0, 0, {lit(0x25ff, 2), rel32()}},
  {on(FormClass::OverrideMove), anyMode, 0, 0, {lit(0xc2894c, 3)}},
  {on(FormClass::OverrideMoveSysV), anyMode, 0, 0, {lit(0xd68948, 3)}},
  // A KCFI type's thunks. lea r10, [rip + start]; mov r11, t (or neg r10;
  // add r10, r11 where R11 holds t); sub r11, r10; cmp against the extent;
  // jae past the compare; mov the expected word; cmp it with the 8 bytes
  // before the entry; jne to the trap; then jmp t, or ret. Any other target:
  // test the page offset; jz to the trap; the compare; then the guard
  // function: jmp through the dispatch's or the check's pointer, or for R11,
  // whose call's AL is in RAX, a call of the check with RCX kept.
  {on(FormClass::TypeIn), bit(getThunkMode(0, false)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xc38949, 3), lit(0xd3294d, 3), lit(0xfb8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x1673, 2), lit(0xbb49, 2)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, false)), 0, 0, {imm(8), lit(0x58394c, 3), imm(1, To::Back), lit(0x850f, 2), rel32(To::Thunk), lit(0xe0ff, 2)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, false)), 0, 0, {lit(0xa9), imm(4, To::Skip), lit(0x840f, 2), rel32(To::Thunk), lit(0xbb49, 2), imm(8), lit(0x58394c, 3), imm(1, To::Back)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, false)), 0, 0, {lit(0x850f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, false)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xcb8949, 3), lit(0xd3294d, 3), lit(0xfb8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x1573, 2), lit(0xbb49, 2)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, false)), 0, 0, {imm(8), lit(0x59394c, 3), imm(1, To::Back), lit(0x850f, 2), rel32(To::Thunk), lit(0xc3)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, false)), 0, 0, {lit(0xc1f7, 2), imm(4, To::Skip), lit(0x840f, 2), rel32(To::Thunk), lit(0xbb49, 2), imm(8), lit(0x59394c, 3), imm(1, To::Back)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, false)), 0, 0, {lit(0x850f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeIn), bit(getThunkMode(2, false)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xdaf749, 3), lit(0xda014d, 3), lit(0xfa8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x1773, 2), lit(0xba49, 2)}},
  {on(FormClass::TypeIn), bit(getThunkMode(2, false)), 0, 0, {imm(8), lit(0x53394d, 3), imm(1, To::Back), lit(0x850f, 2), rel32(To::Thunk), lit(0xe3ff41, 3)}},
  {on(FormClass::TypeOut), bit(getThunkMode(2, false)), 0, 0, {lit(0xc3f741, 3), imm(4, To::Skip), lit(0x840f, 2), rel32(To::Thunk), lit(0xba49, 2), imm(8), lit(0x53394d, 3), imm(1, To::Back)}},
  {on(FormClass::TypeOut), bit(getThunkMode(2, false)), 0, 0, {lit(0x850f, 2), rel32(To::Thunk)}},
  // The thread-pointer variants compare the marker's end, then the type with
  // its tag cleared (btr), and for a target in the range add the offset of
  // its entry passed the thread pointer where the tag is set and the prefix
  // states the offset: test byte [t + 7 - 8], 0x80; jz; test byte [t - 10],
  // 2; jz; movsxd, add; the check answers the target in RAX.
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xcb8949, 3), lit(0xd3294d, 3), lit(0xfb8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x3a73, 2), lit(0x7981, 2)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {imm(1, To::Back), imm(4), lit(0x850f, 2), rel32(To::Thunk), lit(0x598b44, 3), imm(1, To::Back, 4), lit(0x1ff3ba0f41, 5), lit(0xfb8141, 3)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {imm(4, To::Info), lit(0x850f, 2), rel32(To::Thunk), lit(0xc88948, 3), lit(0x41f6, 2), imm(1, To::Back, 7), lit(0x80), lit(0x0d74, 2)}},
  {on(FormClass::TypeIn), bit(getThunkMode(1, true)), 0, 0, {lit(0x41f6, 2), imm(1, To::Back, -2), lit(0x02), lit(0x0774, 2), lit(0x59634c, 3), imm(1, To::Back, -8), lit(0xd8014c, 3), lit(0xc3)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, true)), 0, 0, {lit(0xc1f7, 2), imm(4, To::Skip), lit(0x840f, 2), rel32(To::Thunk), lit(0x7981, 2), imm(1, To::Back), imm(4), lit(0x850f, 2)}},
  {on(FormClass::TypeOut), bit(getThunkMode(1, true)), 0, 0, {rel32(To::Thunk), lit(0x598b44, 3), imm(1, To::Back, 4), lit(0x1ff3ba0f41, 5), lit(0xfb8141, 3), imm(4, To::Info), lit(0x850f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xc38949, 3), lit(0xd3294d, 3), lit(0xfb8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x3873, 2), lit(0x7881, 2)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {imm(1, To::Back), imm(4), lit(0x850f, 2), rel32(To::Thunk), lit(0x588b44, 3), imm(1, To::Back, 4), lit(0x1ff3ba0f41, 5), lit(0xfb8141, 3)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {imm(4, To::Info), lit(0x850f, 2), rel32(To::Thunk), lit(0x40f6, 2), imm(1, To::Back, 7), lit(0x80), lit(0x0d74, 2), lit(0x40f6, 2)}},
  {on(FormClass::TypeIn), bit(getThunkMode(0, true)), 0, 0, {imm(1, To::Back, -2), lit(0x02), lit(0x0774, 2), lit(0x58634c, 3), imm(1, To::Back, -8), lit(0xd8014c, 3), lit(0xe0ff, 2)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, true)), 0, 0, {lit(0xa9), imm(4, To::Skip), lit(0x840f, 2), rel32(To::Thunk), lit(0x7881, 2), imm(1, To::Back), imm(4), lit(0x850f, 2)}},
  {on(FormClass::TypeOut), bit(getThunkMode(0, true)), 0, 0, {rel32(To::Thunk), lit(0x588b44, 3), imm(1, To::Back, 4), lit(0x1ff3ba0f41, 5), lit(0xfb8141, 3), imm(4, To::Info), lit(0x850f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeIn), bit(getThunkMode(2, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xdaf749, 3), lit(0xda014d, 3), lit(0xfa8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x3c73, 2), lit(0x7b8141, 3)}},
  {on(FormClass::TypeIn), bit(getThunkMode(2, true)), 0, 0, {imm(1, To::Back), imm(4), lit(0x850f, 2), rel32(To::Thunk), lit(0x538b45, 3), imm(1, To::Back, 4), lit(0x1ff2ba0f41, 5), lit(0xfa8141, 3)}},
  {on(FormClass::TypeIn), bit(getThunkMode(2, true)), 0, 0, {imm(4, To::Info), lit(0x850f, 2), rel32(To::Thunk), lit(0x43f641, 3), imm(1, To::Back, 7), lit(0x80), lit(0x0e74, 2), lit(0x43f641, 3)}},
  {on(FormClass::TypeIn), bit(getThunkMode(2, true)), 0, 0, {imm(1, To::Back, -2), lit(0x02), lit(0x0774, 2), lit(0x53634d, 3), imm(1, To::Back, -8), lit(0xd3014d, 3), lit(0xe3ff41, 3)}},
  {on(FormClass::TypeOut), bit(getThunkMode(2, true)), 0, 0, {lit(0xc3f741, 3), imm(4, To::Skip), lit(0x840f, 2), rel32(To::Thunk), lit(0x7b8141, 3), imm(1, To::Back), imm(4), lit(0x850f, 2)}},
  {on(FormClass::TypeOut), bit(getThunkMode(2, true)), 0, 0, {rel32(To::Thunk), lit(0x538b45, 3), imm(1, To::Back, 4), lit(0x1ff2ba0f41, 5), lit(0xfa8141, 3), imm(4, To::Info), lit(0x850f, 2), rel32(To::Thunk)}},
  // The part that follows a target's compare outside the range: for each
  // DLL of ours that the image imports and whose code holds the type, cmp t
  // with the start and the end its import entries hold, jb and jae past the
  // part, and else transfer as in the range; then the guard function.
  {on(FormClass::TypeImported), bit(getThunkMode(0, false)), 0, 0, {lit(0x053b48, 3), rel32(To::Slot), lit(0x0b72, 2), lit(0x053b48, 3), rel32(To::Ensure), lit(0x0273, 2), lit(0xe0ff, 2)}},
  {on(FormClass::TypeImported), bit(getThunkMode(1, false)), 0, 0, {lit(0x0d3b48, 3), rel32(To::Slot), lit(0x0a72, 2), lit(0x0d3b48, 3), rel32(To::Ensure), lit(0x0173, 2), lit(0xc3)}},
  {on(FormClass::TypeImported), bit(getThunkMode(2, false)), 0, 0, {lit(0x1d3b4c, 3), rel32(To::Slot), lit(0x0c72, 2), lit(0x1d3b4c, 3), rel32(To::Ensure), lit(0x0373, 2), lit(0xe3ff41, 3)}},
  {on(FormClass::TypeImported), bit(getThunkMode(1, true)), 0, 0, {lit(0x0d3b48, 3), rel32(To::Slot), lit(0x2072, 2), lit(0x0d3b48, 3), rel32(To::Ensure), lit(0x1773, 2), lit(0xc88948, 3), lit(0x41f6, 2)}},
  {on(FormClass::TypeImported), bit(getThunkMode(1, true)), 0, 0, {imm(1, To::Back, 7), lit(0x80), lit(0x0d74, 2), lit(0x41f6, 2), imm(1, To::Back, -2), lit(0x02), lit(0x0774, 2), lit(0x59634c, 3)}},
  {on(FormClass::TypeImported), bit(getThunkMode(1, true)), 0, 0, {imm(1, To::Back, -8), lit(0xd8014c, 3), lit(0xc3)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, true)), 0, 0, {lit(0x053b48, 3), rel32(To::Slot), lit(0x1e72, 2), lit(0x053b48, 3), rel32(To::Ensure), lit(0x1573, 2), lit(0x40f6, 2), imm(1, To::Back, 7)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, true)), 0, 0, {lit(0x80), lit(0x0d74, 2), lit(0x40f6, 2), imm(1, To::Back, -2), lit(0x02), lit(0x0774, 2), lit(0x58634c, 3), imm(1, To::Back, -8)}},
  {on(FormClass::TypeImported), bit(getThunkMode(0, true)), 0, 0, {lit(0xd8014c, 3), lit(0xe0ff, 2)}},
  {on(FormClass::TypeImported), bit(getThunkMode(2, true)), 0, 0, {lit(0x1d3b4c, 3), rel32(To::Slot), lit(0x2172, 2), lit(0x1d3b4c, 3), rel32(To::Ensure), lit(0x1873, 2), lit(0x43f641, 3), imm(1, To::Back, 7)}},
  {on(FormClass::TypeImported), bit(getThunkMode(2, true)), 0, 0, {lit(0x80), lit(0x0e74, 2), lit(0x43f641, 3), imm(1, To::Back, -2), lit(0x02), lit(0x0774, 2), lit(0x53634d, 3), imm(1, To::Back, -8)}},
  {on(FormClass::TypeImported), bit(getThunkMode(2, true)), 0, 0, {lit(0xd3014d, 3), lit(0xe3ff41, 3)}},
  {on(FormClass::TypeTail), bit(getThunkMode(0, false)) | bit(getThunkMode(1, false)) | bit(getThunkMode(0, true)), 0, 0, {lit(0x25ff, 2), rel32()}},
  {on(FormClass::TypeTail), bit(getThunkMode(2, false)) | bit(getThunkMode(2, true)), 0, 0, {lit(0x534151, 3), lit(0x28ec8348, 4), lit(0xd9894c, 3), lit(0x15ff, 2), rel32(), lit(0x28c48348, 4), lit(0x595b41, 3), lit(0xe3ff41, 3)}},
  {on(FormClass::TypeTail), bit(getThunkMode(1, true)), 0, 0, {lit(0x28ec8348, 4), lit(0x15ff, 2), rel32(), lit(0x28c48348, 4), lit(0xc88948, 3), lit(0xc3)}},
  // A __vfn check's other form: the marker's start at the entry - 12, the
  // word at - 20; then the check, which a target in the range passes too.
  {on(FormClass::TypeVfnOther), anyMode, 0, 0, {lit(0xbb41, 2), imm(4, To::Info), lit(0x593944, 3), imm(1, To::Back, 4), lit(0x850f, 2), rel32(To::Thunk), lit(0xbb41, 2), imm(4)}},
  {on(FormClass::TypeVfnOther), anyMode, 0, 0, {lit(0x593944, 3), imm(1, To::Back, -4), lit(0x850f, 2), rel32(To::Thunk), lit(0x25ff, 2), rel32()}},
  // Where a type may reach code without a prefix of ours, what a mismatch
  // reaches compares the target with the word of each cell the type lists,
  // which the loader or the image's fill writes, and with each function of
  // the image it lists, by its address, and on a match transfers as in the
  // range, the jump straight to the function: cmp t, [cell]; jne; or lea
  // r10, f; cmp t, r10; je f. In an image that
  // holds code of other producers whose address it takes, which lies past
  // the range and the granted exports, it then tests that code's span as
  // the range is tested and traps outside it.
  {on(FormClass::TypeOpen), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {lit(0x053b48, 3), rel32(To::Slot), lit(0x0275, 2), lit(0xe0ff, 2)}},
  {on(FormClass::TypeOpen), bit(getThunkMode(1, false)), 0, 0, {lit(0x0d3b48, 3), rel32(To::Slot), lit(0x0175, 2), lit(0xc3)}},
  {on(FormClass::TypeOpen), bit(getThunkMode(1, true)), 0, 0, {lit(0x0d3b48, 3), rel32(To::Slot), lit(0x0475, 2), lit(0xc88948, 3), lit(0xc3)}},
  {on(FormClass::TypeOpen), bit(getThunkMode(2, false)) | bit(getThunkMode(2, true)), 0, 0, {lit(0x1d3b4c, 3), rel32(To::Slot), lit(0x0375, 2), lit(0xe3ff41, 3)}},
  {on(FormClass::TypeOpenHere), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Slot), lit(0xd0394c, 3), lit(0x840f, 2), rel32(To::Slot)}},
  {on(FormClass::TypeOpenHere), bit(getThunkMode(1, false)), 0, 0, {lit(0x158d4c, 3), rel32(To::Slot), lit(0xd1394c, 3), lit(0x0175, 2), lit(0xc3)}},
  {on(FormClass::TypeOpenHere), bit(getThunkMode(1, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Slot), lit(0xd1394c, 3), lit(0x0475, 2), lit(0xc88948, 3), lit(0xc3)}},
  {on(FormClass::TypeOpenHere), bit(getThunkMode(2, false)) | bit(getThunkMode(2, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Slot), lit(0xd3394d, 3), lit(0x840f, 2), rel32(To::Slot)}},
  // Before an open type's mismatch gives a target the guard function, one of
  // ours fails fast: test the page offset, jz past the part, where no prefix
  // is readable; cmp dword [t - 8 - P], the marker's end; je to the trap.
  {on(FormClass::TypeMarker), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {lit(0xa9), imm(4, To::Skip), lit(0x0d74, 2), lit(0x7881, 2), imm(1, To::Back), imm(4, To::Constant), lit(0x840f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeMarker), bit(getThunkMode(1, false)) | bit(getThunkMode(1, true)), 0, 0, {lit(0xc1f7, 2), imm(4, To::Skip), lit(0x0d74, 2), lit(0x7981, 2), imm(1, To::Back), imm(4, To::Constant), lit(0x840f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeMarker), bit(getThunkMode(2, false)) | bit(getThunkMode(2, true)), 0, 0, {lit(0xc3f741, 3), imm(4, To::Skip), lit(0x0e74, 2), lit(0x7b8141, 3), imm(1, To::Back), imm(4, To::Constant), lit(0x840f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeBound), bit(getThunkMode(0, false)) | bit(getThunkMode(0, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xc38949, 3), lit(0xd3294d, 3), lit(0xfb8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x830f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeBound), bit(getThunkMode(1, false)) | bit(getThunkMode(1, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xcb8949, 3), lit(0xd3294d, 3), lit(0xfb8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x830f, 2), rel32(To::Thunk)}},
  {on(FormClass::TypeBound), bit(getThunkMode(2, false)) | bit(getThunkMode(2, true)), 0, 0, {lit(0x158d4c, 3), rel32(To::Begin), lit(0xdaf749, 3), lit(0xda014d, 3), lit(0xfa8149, 3), field(IMAGE_REL_AMD64_ADDR32, 4, To::End), lit(0x830f, 2), rel32(To::Thunk)}},
  // mov ecx, FAST_FAIL_GUARD_ICALL_CHECK_FAILURE_XFG; int 29h.
  {on(FormClass::TypeTrap), anyMode, 0, 0, {lit(0x40b9, 5), lit(0x29cd, 2)}},
};
// clang-format on
static_assert(areSound(x86Rows));

// Nothing runs past a jmp, where breakpoints are; a prefix that changes
// nothing is a segment's; a call's is addr32, which leaves the return address
// where it was. The forms of a base site are written for the sixteen registers
// that a REX prefix names.
X86_64::X86_64() {
  setRows(x86Rows);
  padBytes[size_t(FormPad::Jump)] = 0xcc;
  padBytes[size_t(FormPad::Prefixes)] = 0x2e;
  padBytes[size_t(FormPad::CallPrefix)] = 0x67;
  padBytes[size_t(FormPad::Overrides)] = 0x2e;
  maxBaseReg = 15;
  guardInText = true;
}

// The tests write the flags and the site's register before the site writes
// that itself, and the stack pointer is no register to test with.
bool X86_64::holdsTests(const SectionChunk &sc, size_t i) const {
  const coff_relocation &rel = sc.getRelocs()[i];
  uint16_t family = getRelocFamily(rel.Type);
  ArrayRef<uint8_t> code = sc.getContents();
  return (family == IMAGE_REL_LLVM_MEM_LOAD || family == IMAGE_REL_LLVM_LEA) &&
         getSiteReg(rel.Type, code.take_front(rel.VirtualAddress)) != 4 &&
         mayPutCodeBefore(rel.Type, read32le(code.data() + rel.VirtualAddress));
}

// In an image with typed objects, another producer's REL32 in code is a
// call, a jump or a conditional jump where the opcode that its field ends is
// one: E8, E9, or 0F 80 to 8F. The field of a RIP-relative operand follows a
// ModRM byte of mod 00 and r/m 101, never one of those.
RelocSite X86_64::getSite(const SectionChunk &sc, size_t i,
                          const RelocRow &row) const {
  ArrayRef<uint8_t> code =
      sc.getContents().take_front(sc.getRelocs()[i].VirtualAddress);
  if (sc.file->typed || !sc.file->symtab.ctx.typedImage || code.empty() ||
      sc.getRelocs()[i].Type != IMAGE_REL_AMD64_REL32 ||
      !(sc.getOutputCharacteristics() & IMAGE_SCN_CNT_CODE))
    return row.Site;
  uint8_t op = code.back();
  return op == 0xe8 || op == 0xe9 ||
                 ((op & 0xf0) == 0x80 && code.size() > 1 &&
                  code[code.size() - 2] == 0x0f)
             ? RelocSite::Branch
             : row.Site;
}

// An instruction whose type states what it reads reads those bytes, or
// none, and any other takes its target's address.
bool X86_64::readsAt(const SectionChunk &sc, size_t i, unsigned &width) const {
  uint16_t type = sc.getRelocs()[i].Type;
  unsigned read = isRel32Insn(type) ? getSiteField(type, SiteField::Read) : 0;
  width = getRel32ReadBytes(read);
  return !isRel32Insn(type) || read;
}

unsigned X86_64::encode(const FormPiece &c, unsigned &in, const Site &s,
                        const FormOut *o, unsigned off) const {
  unsigned n = 0;
  uint8_t b[8];
  switch (unsigned(c.kind) - unsigned(PieceKind::Op)) {
  case ModRM: {
    // A REX prefix has W and the high bit of the register, of an index and
    // of a base. A register from r16 on takes REX2, whose second byte has
    // those and each one's bit above. rorx has a VEX prefix, which holds
    // the same bits inverted, and its opcode. A register whose number in a
    // ModRM byte is rsp's is a base only behind a SIB byte.
    unsigned form = c.y & 0xf0, r = c.x & 8 ? c.x & 7 : s.reg[c.x],
             base = form ? s.reg[c.y & 3] : 0,
             index = form == Sum ? s.reg[c.y >> 2 & 3] : 0;
    uint8_t low = (r >> 3 & 1) << 2 | (index >> 3 & 1) << 1 | (base >> 3 & 1),
            high = (r >> 4 & 1) << 6 | (index >> 4 & 1) << 5 |
                   (base >> 4 & 1) << 4;
    if (form == Rorx) {
      b[n++] = 0xc4;
      b[n++] = (~r & 8) << 4 | 0x40 | (~base & 8) << 2 | 0x03;
      b[n++] = 0xfb;
      b[n++] = 0xf0;
    } else {
      // Of 32 bits, with no REX that would name nothing.
      uint8_t w = c.bits & W0 ? 0 : 0x08;
      if (high)
        b[n++] = 0xd5;
      if (high || low || w)
        b[n++] = (high ? w | high : 0x40 | w) | low;
      b[n++] = uint8_t(c.bits);
    }
    b[n++] = (form == Reg   ? 0xc0
              : form == Sum ? 0x40
              : form        ? 0x80
                            : 0) |
             (r & 7) << 3 |
             (form == Sum ? 4
              : form      ? base & 7
                          : 5);
    if (form == Sum)
      b[n++] = (index & 7) << 3 | (base & 7);
    else if (form >= Mem && (base & 7) == 4)
      b[n++] = 0x24;
    break;
  }
  case ToRm:
    // The register moves from the reg field to the rm field and, in REX or
    // the second byte of REX2, from the R bits to the B bits. Of an add, which
    // its type states, the opcode is the add of an immediate, whose digit is
    // the mov's.
    n = 3;
    if (o) {
      b[0] = s.before == 4 ? 0x08 | (s.old[in] >> 2 & 0x11)
                           : 0x48 | (s.old[in] >> 2 & 1);
      b[1] = getSiteField(s.type, SiteField::Add) ? 0x81 : c.bits;
      b[2] = 0xc0 | (s.old[in + 2] >> 3 & 7);
    }
    in += 3;
    break;
  case JumpOp:
    n = getJumpBytes(getFormJump(s), c.bits, b);
    break;
  case RegOp:
    // One of r8 to r15 in an opcode's low bits is named behind REX.B, and
    // one from r16 on behind REX2's B4 and B3.
    if (s.reg[c.x] > 15 && !c.y) {
      b[n++] = 0xd5;
      b[n++] = 0x10 | (s.reg[c.x] >> 3 & 1);
    } else if (s.reg[c.x] > 7 && !c.y) {
      b[n++] = 0x41;
    }
    b[n++] = c.bits | (s.reg[c.x] & 7) << c.y;
    break;
  }
  if (o)
    memcpy(o->buf + off, b, n);
  return n;
}

void X86_64::writePadding(uint8_t *loc, unsigned size, uint32_t index) const {
  // Bits 5 to 8 of the index are the longest no-operation of the padding.
  x86::writeNops(loc, size, std::max(index >> 5 & 15, 1u));
}

// A site that holds its tests calls what loads each DLL itself. The tests
// of any guard stand apart from the site, whose size they leave: on the
// site's register where the site overwrites it, and with the flags dead
// where its object says code that changes them may run before it.
unsigned X86_64::getGuard(Site &s, FormOut &o, const FormRow &f,
                          SmallVector<uint8_t, 12> &) const {
  if (f.flags & FormRow::Tests)
    return FormClass::None;
  uint16_t family = getRelocFamily(s.type);
  bool waits = f.flags & FormRow::Waits, value = isValueSite(s.type),
       leaf = value &&
              (family == IMAGE_REL_LLVM_MEM_LOAD || family == IMAGE_REL_LLVM_LEA
                   ? mayPutCodeBefore(s.type, read32le(s.old.data() + s.before))
                   : getSiteField(s.type, SiteField::FlagsDead));
  s.reg[R] = value ? s.reg[R] : 0;
  s.reg[H] = s.reg[R] == 1 ? 0 : 1;
  o.to[To::Calls].addend =
      s.numGates * runRows(FormClass::GateCall, s, nullptr, 0, false);
  return !waits && (value ? s.reg[R] == 4
                          : getSiteField(s.type, SiteField::Stack))
             ? unsigned(Fault::Stack)
         : s.numGates > 5 && !leaf ? Fault::Gates
         : waits                   ? FormClass::GuardWait
         : leaf                    ? FormClass::Guard
         : value                   ? FormClass::GuardValue
                                   : FormClass::GuardInsn;
}

unsigned X86_64::getEntry(COFFLinkerContext &ctx, unsigned kind, const Site &s,
                          FormOut &o, ArrayRef<uint8_t>) const {
  o.to[To::Info].chunk =
      makeBlob(ctx, kind, s, o, ".xdata",
               IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, 4);
  return FormClass::Entry;
}

static X86_64 x86_64;
Target &lld::coff::getX86_64Target() { return x86_64; }
