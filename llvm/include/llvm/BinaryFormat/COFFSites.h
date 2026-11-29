//===- llvm/BinaryFormat/COFFSites.h - COFF relocation sites ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What an object that LLVM writes for Windows Itanium or NT-POSIX states of
// the site of a relocation beyond its type's row: what the number of a family
// of types states of its instruction, the extent of every site, and the
// values of the facts the SiteFacts group of its link records holds.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_BINARYFORMAT_COFFSITES_H
#define LLVM_BINARYFORMAT_COFFSITES_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/bit.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/MathExtras.h"
#include <optional>

namespace llvm {
namespace COFF {

/// Returns true for the types of IMAGE_REL_LLVM_REL32_INSN.
constexpr bool isRel32Insn(uint16_t Type) {
  return getRelocFamily(Type) == IMAGE_REL_LLVM_REL32_INSN;
}

/// What the number of an AMD64 LEA, LEA_NARROW, MEM_LOAD, FUSED_READ,
/// MEM_LOAD_OFF, ADDR32_REG or ADDR64_REG states beside the register of its
/// instruction:
/// that its prefix is REX2, two bytes; for all of them but MEM_LOAD and
/// FUSED_READ, whose fields state it, that the instruction directly after
/// overwrites every flag and reads none; and for LEA_NARROW that the lea
/// writes 16 bits, not 32. A GOTTPOFF32's number states that its instruction
/// is an add, not a mov.
enum : uint16_t {
  SiteRex2 = 32,
  SiteFlagsDead = 64,
  SiteNarrow16 = 128,
  GotTpoffAdd = 16
};

/// Returns the register, by its encoding, that the instruction of an AMD64
/// LEA, LEA_NARROW, MEM_LOAD, FUSED_READ, MEM_LOAD_CALL, GOTTPOFF32,
/// MEM_LOAD_OFF, ADDR32_REG or ADDR64_REG relocation of \p Type writes or
/// compares.
constexpr unsigned getSiteReg(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  bool Low = Family == IMAGE_REL_LLVM_MEM_LOAD_CALL ||
             Family == IMAGE_REL_LLVM_GOTTPOFF32;
  return (Type - Family) & (Low ? 15 : 31);
}

/// Returns true if the instruction of such a relocation is behind REX2.
constexpr bool isSiteRex2(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return (Family == IMAGE_REL_LLVM_LEA || Family == IMAGE_REL_LLVM_MEM_LOAD ||
          Family == IMAGE_REL_LLVM_FUSED_READ ||
          Family == IMAGE_REL_LLVM_MEM_LOAD_OFF ||
          Family == IMAGE_REL_LLVM_LEA_NARROW ||
          Family == IMAGE_REL_LLVM_ADDR32_REG ||
          Family == IMAGE_REL_LLVM_ADDR64_REG) &&
         ((Type - Family) & SiteRex2);
}

/// Returns true if the number of an AMD64 LEA, LEA_NARROW, MEM_LOAD_OFF,
/// ADDR32_REG or ADDR64_REG relocation states that the instruction directly
/// after its own overwrites every flag and reads none, so that code which
/// changes the flags may run before it. The statement is of the flags alone,
/// in any section; an ADDR32_REG's instruction keeps its size in every one.
constexpr bool isSiteFlagsDead(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return (Family == IMAGE_REL_LLVM_LEA ||
          Family == IMAGE_REL_LLVM_MEM_LOAD_OFF ||
          Family == IMAGE_REL_LLVM_LEA_NARROW ||
          Family == IMAGE_REL_LLVM_ADDR32_REG ||
          Family == IMAGE_REL_LLVM_ADDR64_REG) &&
         ((Type - Family) & SiteFlagsDead);
}

/// Returns the bytes of the register that the lea of an AMD64 LEA_NARROW
/// relocation of \p Type writes, 2 or 4: the low bytes of its symbol's
/// address, which a load of that width from a word holding the address gives
/// too.
constexpr unsigned getNarrowLeaBytes(uint16_t Type) {
  return (Type - IMAGE_REL_LLVM_LEA_NARROW) & SiteNarrow16 ? 2 : 4;
}

/// Returns true if the instruction of an AMD64 GOTTPOFF32 relocation is an
/// add of the word to its register, and false for a mov of it.
constexpr bool isGotTpoffAdd(uint16_t Type) {
  return getRelocFamily(Type) == IMAGE_REL_LLVM_GOTTPOFF32 &&
         ((Type - IMAGE_REL_LLVM_GOTTPOFF32) & GotTpoffAdd);
}

/// What the number of an AMD64 BRANCH32, JUMP32 or JUMP8 states, less its
/// family's first: BranchOpJmp, BranchOpJcc plus a condition's four bits, or
/// BranchOpCall, which only BRANCH32 has. No number states 17 to 32.
enum : uint16_t { BranchOpJmp = 0, BranchOpJcc = 1, BranchOpCall = 33 };

/// The instruction of an AMD64 direct branch: a call, a jcc of condition
/// Cond, or else a jmp.
struct BranchOp {
  bool IsCall, IsJcc;
  uint8_t Cond;
};
constexpr BranchOp getBranchOp(uint16_t Type) {
  unsigned Op = Type - getRelocFamily(Type);
  bool IsJcc = Op >= BranchOpJcc && Op < BranchOpJcc + 16;
  return {Op == BranchOpCall, IsJcc, uint8_t(IsJcc ? Op - BranchOpJcc : 0)};
}

/// What the number of an AMD64 REL32_INSN states of its instruction, a field
/// relative to rip that no other type states, and that of an ADDR32_INSN of
/// its own, the 32-bit absolute displacement of a memory operand: the bytes
/// of the instruction before the field, prefix-only instructions written
/// directly before it included, in bits 7 to 10 of the number less the
/// family's first; the bytes of its immediate after the field, 0, 1, 2 or,
/// as 3, 4, in bits 5 and 6; in bit 4 that it uses the stack pointer; and in
/// bits 0 to 3 how it reads the memory: 0 not at all (it writes it, forms its
/// address, or calls or jumps through it), 1 to 7 as 1, 2, 4, 8, 16, 32 or 64
/// bytes, 8 as 10 bytes, and 15 as a width the instruction does not fix or,
/// for an ADDR32_INSN, at an address that a register moves.
struct Rel32Insn {
  uint8_t Before, After;
  /// Whether it reads the memory, and the bytes it reads where they are
  /// stated, else 0.
  bool Reads;
  uint8_t Width;
  bool Stack;
};
enum : uint16_t { Rel32ReadsUnstated = 15, Rel32Reads10 = 8 };
constexpr uint16_t makeRel32Insn(unsigned Before, unsigned After,
                                 unsigned ReadCode, bool Stack,
                                 uint16_t Family = IMAGE_REL_LLVM_REL32_INSN) {
  return Family +
         (Before << 7 | (After == 4 ? 3 : After) << 5 | Stack << 4 | ReadCode);
}
/// Returns the code that states a read of \p Bytes bytes, or for 0 of a
/// width the instruction does not fix.
inline unsigned getRel32ReadCode(unsigned Bytes) {
  if (Bytes == 10)
    return Rel32Reads10;
  return isPowerOf2_32(Bytes) && Bytes <= 64 ? countr_zero(Bytes) + 1
                                             : Rel32ReadsUnstated;
}
constexpr Rel32Insn getRel32Insn(uint16_t Type) {
  unsigned M = Type - getRelocFamily(Type), After = M >> 5 & 3;
  unsigned Code = M & 15;
  return {uint8_t(M >> 7 & 15), uint8_t(After == 3 ? 4 : After), Code != 0,
          uint8_t(Code == Rel32Reads10 ? 10
                  : Code && Code < Rel32Reads10 ? 1u << (Code - 1)
                                                : 0),
          bool(M >> 4 & 1)};
}

/// What the number of an AMD64 ADDR32_IMM states of its instruction, whose
/// 32-bit immediate, its last four bytes, is the field: the bytes of the
/// instruction before the field, prefix-only instructions written directly
/// before it included, in bits 1 to 4 of the number less the family's first,
/// and in bit 0 that it uses the stack pointer.
struct Addr32Imm {
  uint8_t Before;
  bool Stack;
};
constexpr uint16_t makeAddr32Imm(unsigned Before, bool Stack) {
  return IMAGE_REL_LLVM_ADDR32_IMM + (Before << 1 | Stack);
}
constexpr Addr32Imm getAddr32Imm(uint16_t Type) {
  unsigned M = Type - IMAGE_REL_LLVM_ADDR32_IMM;
  return {uint8_t(M >> 1 & 15), bool(M & 1)};
}

/// The operation of the instruction of an AMD64 ADDR32_REG relocation, which
/// takes the low 32 bits of its symbol's address as a value into a register
/// or against one: the eight of opcode 81 by their /n, a test, a mov to 32
/// bits, and a mov that sign-extends the 32 bits to 64. Each has a form that
/// reads the value from a word of memory instead and does the same.
enum Addr32RegOp : uint8_t {
  Addr32Add,
  Addr32Or,
  Addr32Adc,
  Addr32Sbb,
  Addr32And,
  Addr32Sub,
  Addr32Xor,
  Addr32Cmp,
  Addr32Test,
  Addr32Mov,
  Addr32MovSX,
};

/// How that instruction is encoded: Addr32Long with an opcode byte and a
/// ModRM byte before its immediate (81 /n, F7 /0, C7 /0); Addr32Short with
/// the opcode alone, a mov's holding the register (B8+r) and any other's
/// implying the first; and Addr32Lea as the lea of the absolute address, an
/// opcode, a ModRM and a SIB byte before a displacement that no register is
/// added to.
enum Addr32RegForm : uint8_t { Addr32Long, Addr32Short, Addr32Lea };

/// What the number of an AMD64 ADDR32_REG states, less the family's first:
/// the register in bits 0 to 4, SiteRex2 and SiteFlagsDead, and in bits 7 to
/// 11 a code of the operation and the encoding: 0 to 10 an Addr32RegOp in
/// its long form, 11 the short mov, 12 to 19 the short forms of the eight
/// operations of 81, 20 the short test, 21 the lea of 32 bits and 22 the lea
/// of 64. Before is the bytes of the instruction before the field, which is
/// its last four. FlagsDead is true where code that changes the flags may run
/// before the instruction: it overwrites every flag and reads none itself,
/// or its number says that the instruction after it does.
struct Addr32Reg {
  uint8_t Reg;
  bool Rex2;
  Addr32RegOp Op;
  Addr32RegForm Form;
  uint8_t Before;
  bool FlagsDead;
};
enum : uint16_t {
  Addr32RegCodeShift = 7,
  Addr32ShortMov = 11,
  Addr32ShortOps = 12,
  Addr32ShortTest = 20,
  Addr32Lea32 = 21,
  Addr32Lea64 = 22,
  Addr32RegCodes = 23
};
constexpr uint16_t makeAddr32Reg(Addr32RegOp Op, Addr32RegForm Form,
                                 unsigned Reg, bool Rex2) {
  unsigned Code = Op;
  if (Form == Addr32Lea)
    Code = Op == Addr32MovSX ? Addr32Lea64 : Addr32Lea32;
  else if (Form == Addr32Short)
    Code = Op == Addr32Mov    ? unsigned(Addr32ShortMov)
           : Op == Addr32Test ? unsigned(Addr32ShortTest)
                              : Addr32ShortOps + unsigned(Op);
  return IMAGE_REL_LLVM_ADDR32_REG +
         (Code << Addr32RegCodeShift | (Rex2 ? unsigned(SiteRex2) : 0) | Reg);
}
constexpr Addr32Reg getAddr32Reg(uint16_t Type) {
  unsigned M = Type - IMAGE_REL_LLVM_ADDR32_REG;
  unsigned Code = M >> Addr32RegCodeShift, Reg = M & 31;
  bool Rex2 = M & SiteRex2;
  Addr32RegForm Form = Code >= Addr32Lea32      ? Addr32Lea
                       : Code >= Addr32ShortMov ? Addr32Short
                                                : Addr32Long;
  Addr32RegOp Op = Code == Addr32Lea64       ? Addr32MovSX
                   : Code == Addr32Lea32     ? Addr32Mov
                   : Code == Addr32ShortTest ? Addr32Test
                   : Code >= Addr32ShortOps
                       ? Addr32RegOp(Code - Addr32ShortOps)
                   : Code == Addr32ShortMov ? Addr32Mov
                                            : Addr32RegOp(Code);
  unsigned Prefix = Rex2 ? 2 : Reg >= 8 || Op == Addr32MovSX;
  bool Overwrites = Op <= Addr32Test && Op != Addr32Adc && Op != Addr32Sbb;
  unsigned Head = Form == Addr32Long ? 2 : Form == Addr32Lea ? 3 : 1;
  return {uint8_t(Reg), Rex2, Op, Form, uint8_t(Prefix + Head),
          Overwrites || (M & SiteFlagsDead)};
}

/// Returns true if the instruction of an AMD64 LEA, LEA_NARROW, MEM_LOAD,
/// FUSED_READ, MEM_LOAD_OFF, ADDR32_REG or ADDR64_REG relocation of \p Type
/// overwrites the whole of its register and reads none of it, so that code
/// before it may use the register: a lea or a load of 64 or 32 bits and a
/// mov of an address. A lea of 16 bits keeps the rest of its register, and
/// an operation against a register reads it.
constexpr bool isSiteRegFree(uint16_t Type) {
  switch (getRelocFamily(Type)) {
  case IMAGE_REL_LLVM_LEA:
  case IMAGE_REL_LLVM_MEM_LOAD:
  case IMAGE_REL_LLVM_FUSED_READ:
  case IMAGE_REL_LLVM_MEM_LOAD_OFF:
  case IMAGE_REL_LLVM_ADDR64_REG:
    return true;
  case IMAGE_REL_LLVM_LEA_NARROW:
    return getNarrowLeaBytes(Type) == 4;
  case IMAGE_REL_LLVM_ADDR32_REG:
    return getAddr32Reg(Type).Op >= Addr32Mov;
  default:
    return false;
  }
}

/// Returns true for the types of an absolute address in an AMD64 instruction
/// whose form its number states: one of 32 bits as a displacement or an
/// immediate, and one of 64 as the immediate of a mov to a register
/// (ADDR64_REG, whose number is a 64-bit lea's).
constexpr bool isAbsoluteSite(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return Family == IMAGE_REL_LLVM_ADDR32_INSN ||
         Family == IMAGE_REL_LLVM_ADDR32_IMM ||
         Family == IMAGE_REL_LLVM_ADDR32_REG ||
         Family == IMAGE_REL_LLVM_ADDR64_REG;
}

/// Returns the bytes between the end of the field of a relocation of
/// \p Type, whose row is \p Row, and the point its PC-relative value counts
/// from.
constexpr unsigned getRelocK(const RelocRow &Row, uint16_t Type) {
  return isRel32Insn(Type) ? getRel32Insn(Type).After : Row.K;
}

/// Returns the type that states, of the ARM64 add of a part of a
/// thread-local's offset that a relocation of \p Type is at, that the
/// instruction directly after it reads the register the add writes as its
/// base and alone reads what the add wrote, so that a linker may delete the
/// add of a part that is zero and give its base to that instruction; or
/// \p Type for the type of no such add. After the add of a high part that
/// instruction is an add, or a load or store at an unsigned offset, whose
/// field holds the same addend; after the add of a low part it is a load or
/// store at an unsigned or a register offset, or, where the offset has no
/// high part, an add.
constexpr uint16_t getFoldType(uint16_t Type) {
  // The _FOLD types are numbered from SECREL_HIGH12A_FOLD in this order.
  constexpr uint16_t Parts[] = {
      IMAGE_REL_ARM64_SECREL_HIGH12A, IMAGE_REL_ARM64_SECREL_LOW12A,
      IMAGE_REL_LLVM_TPOFF_HIGH12A,   IMAGE_REL_LLVM_TPOFF_LOW12A_NC,
      IMAGE_REL_LLVM_DTPOFF_LOW12A,   IMAGE_REL_LLVM_TPOFF_LOW12A};
  for (uint16_t I = 0; I != std::size(Parts); ++I)
    if (Parts[I] == Type)
      return IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD + I;
  return Type;
}

/// The registers a TLS_BASE relocation's index states, by their encodings:
/// the base's in bits 0 to 4 and the thread pointer's in bits 5 to 9. On
/// AMD64 bit 10 says that the site's second load has a displacement byte, so
/// that the site is 23 bytes and not 22; on ARM64 bits 10 to 14 are the
/// key's temporary.
struct TlsBaseSite {
  uint8_t Base, ThreadPointer, Key;
  bool Long;
};
constexpr TlsBaseSite getTlsBaseSite(uint16_t Machine, uint32_t Index) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  return {uint8_t(Index & 31), uint8_t(Index >> 5 & 31),
          uint8_t(AMD64 ? 0 : Index >> 10 & 31), AMD64 && (Index >> 10 & 1)};
}
constexpr uint32_t makeTlsBaseIndex(unsigned Base, unsigned ThreadPointer,
                                    unsigned KeyOrLong) {
  return Base | ThreadPointer << 5 | KeyOrLong << 10;
}

/// Returns the index of the TLS_BASE relocation at a thread-local base site
/// of \p Machine that \p Bytes begin with, which states the site's registers
/// (getTlsBaseSite), or nothing where the bytes are no such site in the wide
/// DLL's form, which the linker rewrites trusting the type: AMD64
/// mov t, [rip+P]; mov t, [tp+t] (base and index either way, a zero
/// displacement where the base is rbp or r13); ror t, 17;
/// xor t, [rip+K]. ARM64 adrp and ldr of P into t, ldr t, [tp, t], adrp and
/// ldr of K into k, eor t, k, t, ror #17, each adrp and ldr with its
/// relocation among \p Relocs, whose offsets are from the site.
LLVM_ABI std::optional<uint32_t> getTlsBaseIndex(uint16_t Machine,
                                                 ArrayRef<uint8_t> Bytes,
                                                 ArrayRef<relocation> Relocs);

/// The load of one word of a thread-local variable's record that a
/// FUSED_WORD relocation marks: the word's offset in the record, 0, 8 or 12,
/// whether only fused indexes of the function's code read the register it
/// writes, and on AMD64 that register, one of the first sixteen, and the
/// instruction's length, 2 to 5 bytes. The load is of 64 bits for the word
/// at 0 and of 32 for the others. On AMD64 the number less the family's
/// first is the length less 2 in bits 0 and 1, the register in bits 2 to 5,
/// the word's index in bits 6 and 7 and the indexed bit in bit 8; on ARM64
/// it is the word's index, plus 3 where indexed.
struct FusedWord {
  uint8_t Word;
  bool Indexed;
  uint8_t Dest, Length;
};
constexpr uint16_t makeFusedWord(uint16_t Machine, unsigned Word, bool Indexed,
                                 unsigned Dest = 0, unsigned Length = 4) {
  unsigned W = Word == 12 ? 2 : Word == 8;
  return IMAGE_REL_LLVM_FUSED_WORD +
         (Machine == IMAGE_FILE_MACHINE_AMD64
              ? Indexed << 8 | W << 6 | Dest << 2 | (Length - 2)
              : W + 3 * Indexed);
}
constexpr FusedWord getFusedWord(uint16_t Machine, uint16_t Type) {
  unsigned M = Type - IMAGE_REL_LLVM_FUSED_WORD;
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  unsigned W = AMD64 ? M >> 6 & 3 : M % 3;
  return {uint8_t(W == 2 ? 12 : W * 8), AMD64 ? bool(M >> 8 & 1) : M >= 3,
          uint8_t(AMD64 ? M >> 2 & 15 : 0), uint8_t(AMD64 ? 2 + (M & 3) : 4)};
}

/// The instruction that an AMD64 FUSED_ACCESS or FUSED_INDEX relocation
/// marks, as its number states it. The marker stands at the instruction's
/// first byte. Its number less the family's first holds, from bit 0: in two
/// bits the bytes after the displacement, 0, 1, 2 or, as 3, 4; in two bits
/// the displacement, 0 for none, 1 for one byte, 2 for four, and 3 for an
/// instruction with no memory operand, whose length bits 4 to 7 then state;
/// in one bit that a SIB byte follows the ModRM byte; in six bits the head
/// code; and in two bits the form.
///
/// The head code states the legacy prefix bytes at the instruction's start
/// (F3, F2, 67, 66 and F0, which a rewrite copies), the extension prefix after
/// them and the opcode bytes after that, up to the ModRM byte:
///    0 to 14  no extension prefix: Legacy = C / 3, OpcodeBytes = 1 + C % 3
///   15 to 29  REX:  Legacy = (C - 15) / 3, OpcodeBytes = 1 + (C - 15) % 3
///   30 to 39  REX2: Legacy = (C - 30) / 2, an opcode byte of map (C - 30) % 2
///   40, 41    VEX2: Legacy = C - 40, one opcode byte
///   42, 43    VEX3 or XOP: Legacy = C - 42, one opcode byte
///   44 to 57  EVEX: Legacy = (C - 44) / 7, one opcode byte, and a one-byte
///             displacement counts 1 << (C - 44) % 7 bytes
///
/// The form states the extension prefix of the instruction rewritten to
/// address its memory without the register its marker's pointer loaded: 0 the
/// same prefix, its bits for that register cleared; 1 a shorter one, a REX
/// gone, a REX2 become a REX, a VEX3 become a VEX2; 2 a REX2 gone; and 3 that
/// the instruction has no such form and stays as it is.
struct X86MemSite {
  enum PrefixKind : uint8_t { NoPrefix, Rex, Rex2, Vex2, Vex3, Evex };
  enum FormKind : uint8_t { Same, Shorter, Gone, NoForm };
  /// False for an instruction with no memory operand, of which only Length
  /// is stated.
  bool HasMemory = false;
  uint8_t Length = 0;
  /// The legacy prefix bytes, which is also the extension prefix's offset.
  uint8_t Legacy = 0;
  PrefixKind Prefix = NoPrefix;
  /// The opcode bytes between the extension prefix and the ModRM byte, and
  /// for REX2 whether the opcode is of map 1, which 0F states without it.
  uint8_t OpcodeBytes = 1;
  bool Map1 = false;
  /// The offset of the ModRM byte.
  uint8_t ModRM = 0;
  bool HasSIB = false;
  /// The displacement's bytes, 0, 1 or 4, and the power of two it counts.
  uint8_t DispBytes = 0, DispScale = 0;
  /// The bytes after the displacement.
  uint8_t Tail = 0;
  FormKind Form = Same;

  /// The bytes of the extension prefix.
  constexpr unsigned getPrefixBytes() const {
    switch (Prefix) {
    case NoPrefix:
      return 0;
    case Rex:
      return 1;
    case Rex2:
    case Vex2:
      return 2;
    case Vex3:
      return 3;
    case Evex:
      return 4;
    }
    return 0;
  }
};
constexpr X86MemSite getX86MemSite(uint16_t Type) {
  unsigned M = Type - getRelocFamily(Type);
  X86MemSite S;
  if ((M >> 2 & 3) == 3) {
    S.Length = M >> 4 & 15;
    return S;
  }
  unsigned C = M >> 5 & 63;
  S.HasMemory = true;
  S.Tail = (M & 3) == 3 ? 4 : M & 3;
  S.DispBytes = (M >> 2 & 3) == 2 ? 4 : M >> 2 & 3;
  S.HasSIB = M >> 4 & 1;
  S.Form = X86MemSite::FormKind(M >> 11 & 3);
  if (C < 15) {
    S.Legacy = C / 3, S.OpcodeBytes = 1 + C % 3;
  } else if (C < 30) {
    S.Prefix = X86MemSite::Rex;
    S.Legacy = (C - 15) / 3, S.OpcodeBytes = 1 + (C - 15) % 3;
  } else if (C < 40) {
    S.Prefix = X86MemSite::Rex2;
    S.Legacy = (C - 30) / 2, S.Map1 = (C - 30) % 2;
  } else if (C < 42) {
    S.Prefix = X86MemSite::Vex2;
    S.Legacy = C - 40;
  } else if (C < 44) {
    S.Prefix = X86MemSite::Vex3;
    S.Legacy = C - 42;
  } else {
    S.Prefix = X86MemSite::Evex;
    S.Legacy = (C - 44) / 7, S.DispScale = (C - 44) % 7;
  }
  S.ModRM = S.Legacy + S.getPrefixBytes() + S.OpcodeBytes;
  S.Length = S.ModRM + 1 + S.HasSIB + S.DispBytes + S.Tail;
  return S;
}

/// Returns the type of family \p Family, FUSED_ACCESS or FUSED_INDEX, that
/// states \p S, or zero where no number states it.
constexpr uint16_t makeX86MemSite(uint16_t Family, const X86MemSite &S) {
  if (!S.HasMemory)
    return S.Length > 15 ? 0 : Family + (3 << 2 | S.Length << 4);
  unsigned C = 0;
  bool OneOpcode = S.OpcodeBytes == 1;
  switch (S.Prefix) {
  case X86MemSite::NoPrefix:
  case X86MemSite::Rex:
    if (S.Legacy > 4 || S.OpcodeBytes < 1 || S.OpcodeBytes > 3)
      return 0;
    C = (S.Prefix == X86MemSite::Rex ? 15 : 0) + S.Legacy * 3 +
        S.OpcodeBytes - 1;
    break;
  case X86MemSite::Rex2:
    if (S.Legacy > 4 || !OneOpcode)
      return 0;
    C = 30 + S.Legacy * 2 + S.Map1;
    break;
  case X86MemSite::Vex2:
  case X86MemSite::Vex3:
    if (S.Legacy > 1 || !OneOpcode)
      return 0;
    C = (S.Prefix == X86MemSite::Vex2 ? 40 : 42) + S.Legacy;
    break;
  case X86MemSite::Evex:
    if (S.Legacy > 1 || !OneOpcode || S.DispScale > 6)
      return 0;
    C = 44 + S.Legacy * 7 + S.DispScale;
    break;
  }
  if ((S.DispBytes != 0 && S.DispBytes != 1 && S.DispBytes != 4) ||
      S.Tail == 3 || S.Tail > 4)
    return 0;
  return Family + ((S.Tail == 4 ? 3 : S.Tail) |
                   (S.DispBytes == 4 ? 2 : S.DispBytes) << 2 | S.HasSIB << 4 |
                   C << 5 | S.Form << 11);
}

/// How the load or store that an ARM64 FUSED_ACCESS relocation marks holds
/// its offset, in the low three bits of the number less the family's first:
/// as an unsigned 12-bit immediate scaled by its size, which the three loads
/// that have a literal form state apart, a 32-bit ldr, a 64-bit ldr and an
/// ldrsw; or, for an ldp or stp, as a signed 7-bit one.
enum class Arm64AccessKind : uint8_t { Scaled, LoadW, LoadX, LoadSW, Pair };
constexpr Arm64AccessKind getArm64AccessKind(uint16_t Type) {
  return Arm64AccessKind((Type - IMAGE_REL_LLVM_FUSED_ACCESS) & 7);
}
enum : uint16_t { Arm64OwnSite = 8 };

/// Returns true if an ARM64 fused access or add of \p Type states that the
/// instruction directly before it is a fused read of the same pointer into
/// the register it reads.
constexpr bool isArm64OwnSite(uint16_t Type) {
  return Type == IMAGE_REL_LLVM_FUSED_ADD_OWN ||
         (getRelocFamily(Type) == IMAGE_REL_LLVM_FUSED_ACCESS &&
          ((Type - IMAGE_REL_LLVM_FUSED_ACCESS) & Arm64OwnSite));
}

/// The instruction that an ARM64 FUSED_INDEX relocation marks, the number
/// less the family's first: an unshifted 64-bit add of two registers; a load
/// or store at a register plus an unextended 64-bit register, of 1, 2, 4, 8
/// or 16 bytes; one at an extended or shifted register, which stays as it is;
/// a 64-bit ldr at the register plus an unsigned offset; an instruction
/// that reads the register in no memory operand; or an ldp at the register
/// plus an offset.
enum class Arm64IndexKind : uint8_t {
  Add,
  Mem1,
  Mem2,
  Mem4,
  Mem8,
  Mem16,
  MemExtended,
  Load,
  Register,
  LoadPair,
};
constexpr Arm64IndexKind getArm64IndexKind(uint16_t Type) {
  return Arm64IndexKind(Type - IMAGE_REL_LLVM_FUSED_INDEX);
}

/// The bytes of the instructions of a relocation's site before its field,
/// and from the field, or from a marker, which has
/// no field, to their end.
struct SiteExtent {
  uint8_t Before = 0, After = 0;
};

/// Returns the extent of the site of a relocation of \p Type on \p Machine
/// whose SymbolTableIndex is \p Index, which states it for a type that names
/// no symbol. A field of data has no bytes before it and its own after. Four
/// extents are not stated and come back as their row has them: of a native
/// REL32, REL32_1 to REL32_5 or ADDR32 in code and of a TPOFF32, whose
/// instructions begin at no stated byte; of ALIGN, whose padding its index
/// gives by its offset; and of a ULEB or SLEB span, which keeps the length
/// its bytes have.
inline SiteExtent getSiteExtent(uint16_t Machine, uint16_t Type,
                                uint32_t Index = 0) {
  const RelocRow *R = getRelocRow(Machine, Type);
  if (!R)
    return {};
  SiteExtent E{R->Before, R->After};
  if (Machine != IMAGE_FILE_MACHINE_AMD64)
    return E;
  switch (getRelocFamily(Type)) {
  // The prefix bytes before the opcode of a jump through a pointer.
  case IMAGE_REL_LLVM_MEM_JUMP:
  case IMAGE_REL_LLVM_MEM_JUMP_TAIL:
    E.Before += Type - getRelocFamily(Type);
    break;
  case IMAGE_REL_LLVM_LEA:
  case IMAGE_REL_LLVM_MEM_LOAD:
  case IMAGE_REL_LLVM_FUSED_READ:
  case IMAGE_REL_LLVM_MEM_LOAD_OFF:
  case IMAGE_REL_LLVM_ADDR64_REG:
    E.Before += isSiteRex2(Type);
    break;
  // An operand-size prefix where it writes 16 bits, and REX2 or, for one of
  // r8 to r15, REX.
  case IMAGE_REL_LLVM_LEA_NARROW:
    E.Before += (getNarrowLeaBytes(Type) == 2) +
                (isSiteRex2(Type) ? 2 : getSiteReg(Type) >= 8);
    break;
  // The call through one of r8 to r11 has a REX prefix.
  case IMAGE_REL_LLVM_MEM_LOAD_CALL:
    E.After += getSiteReg(Type) >= 8;
    break;
  case IMAGE_REL_LLVM_BRANCH32:
  case IMAGE_REL_LLVM_JUMP32:
    E.Before += getBranchOp(Type).IsJcc;
    break;
  case IMAGE_REL_LLVM_REL32_INSN:
  case IMAGE_REL_LLVM_ADDR32_INSN:
    E.Before = getRel32Insn(Type).Before;
    E.After = 4 + getRel32Insn(Type).After;
    break;
  case IMAGE_REL_LLVM_ADDR32_IMM:
    E.Before = getAddr32Imm(Type).Before;
    break;
  case IMAGE_REL_LLVM_ADDR32_REG:
    E.Before = getAddr32Reg(Type).Before;
    break;
  case IMAGE_REL_LLVM_FUSED_ADD:
    E.After = Index & 15;
    break;
  case IMAGE_REL_LLVM_FUSED_WORD:
    E.After = getFusedWord(Machine, Type).Length;
    break;
  case IMAGE_REL_LLVM_FUSED_ACCESS:
  case IMAGE_REL_LLVM_FUSED_INDEX:
    E.After = getX86MemSite(Type).Length;
    break;
  case IMAGE_REL_LLVM_TLS_BASE:
    E.After += getTlsBaseSite(Machine, Index).Long;
    break;
  default:
    break;
  }
  return E;
}

/// The field of an AMD64 MEM_LOAD or FUSED_READ relocation holds no addend.
/// This bit of it says, for a load of any symbol, that the flags are dead
/// at the load: the instruction directly after it overwrites them all and
/// reads none, so that the linker may write a zero in the load's place with
/// an instruction that changes them, or run code that changes them before
/// it.
enum : uint32_t { LoadFlagsDead = 0x20 };

/// Returns true if a linker may put code that changes the flags and the
/// site's register before the instruction of a relocation of the AMD64
/// \p Type whose field holds \p Field, in a section whose code it moves:
/// the flags are stated dead after the instruction, in its field for a
/// MEM_LOAD or FUSED_READ and in its number for any other, and the
/// instruction overwrites the whole of its register. The assembler ends a
/// fragment with every such instruction, so that it resolved no distance
/// across it. An ADDR32_REG keeps its size.
constexpr bool mayPutCodeBefore(uint16_t Type, uint32_t Field) {
  uint16_t Family = getRelocFamily(Type);
  if (!isSiteRegFree(Type) || Family == IMAGE_REL_LLVM_ADDR32_REG)
    return false;
  if (Family == IMAGE_REL_LLVM_MEM_LOAD ||
      Family == IMAGE_REL_LLVM_FUSED_READ)
    return Field & LoadFlagsDead;
  return isSiteFlagsDead(Type);
}

/// The field of an AMD64 MEM_JUMP_TAIL relocation holds no addend. Bit 0
/// of it says that a jcc with an 8-bit displacement directly before the jmp
/// jumps over it and that nothing else reaches the jmp, so that the linker
/// may write the two as one jcc, of the opposite condition, to the function
/// the pointer names. Bits 1 to 4 are then that jcc's condition as written.
enum : uint32_t { JumpOverJcc = 1, JumpOverCondShift = 1 };
constexpr unsigned getJumpOverCond(uint32_t Field) {
  return Field >> JumpOverCondShift & 15;
}

/// What the instruction at a FUSED_INDEX does in an owned-model record chain,
/// where its fact's word is none of a record's offsets at 8 and 12: it loads
/// the place through the place word's address, forms the base from the place
/// and the thread pointer, loads the wide word, rotates it, decodes it with
/// the key, tests the form, or selects the base from two of those values.
/// Second is the fact of a second marker of one pointer at an instruction,
/// whose first states the instruction.
enum class ChainStep : uint8_t {
  None,
  Place,
  Base,
  Wide,
  Rotate,
  Decode,
  Form,
  Select,
  Second,
};

/// What SiteFactIndex's value states beside its word and SiteFactViaFirst.
/// Bits 5 and 6 tell the steps that share a word apart. Bit 7 says on AMD64
/// that the register the instruction keeps, the one its marker does not
/// state, needs a SIB byte as a base, and on ARM64 that a select writes the
/// register of its first arm; bit 8 says on ARM64 that it writes its second
/// arm's.
enum : uint64_t {
  SiteFactIndexStepShift = 5,
  SiteFactIndexKeptSIB = 128,
  SiteFactIndexFirstArm = 128,
  SiteFactIndexSecondArm = 256,
};
struct IndexSite {
  /// The word of the record, 0, 8 or 12, or with a step what the register
  /// holds.
  uint8_t Word;
  bool ViaFirst;
  ChainStep Step;
  bool KeptSIB, FirstArm, SecondArm;
};
constexpr ChainStep getChainStep(unsigned Word, unsigned Refine) {
  if (Word > SiteFactIndexForm)
    return ChainStep::None;
  if (Refine == 3)
    return ChainStep::Second;
  if (Word == 0)
    return Refine ? ChainStep::Form : ChainStep::Place;
  if (Word == SiteFactIndexPlace)
    return Refine ? ChainStep::Wide : ChainStep::Base;
  if (Refine == 2)
    return ChainStep::Select;
  if (Word == SiteFactIndexBase)
    return ChainStep::Wide;
  if (Word == SiteFactIndexForm)
    return ChainStep::Form;
  return Refine ? ChainStep::Decode : ChainStep::Rotate;
}
constexpr IndexSite getIndexSite(uint64_t Fact) {
  unsigned Word = Fact & 15;
  return {uint8_t(Word), bool(Fact & SiteFactViaFirst),
          getChainStep(Word, Fact >> SiteFactIndexStepShift & 3),
          bool(Fact & SiteFactIndexKeptSIB), bool(Fact & SiteFactIndexFirstArm),
          bool(Fact & SiteFactIndexSecondArm)};
}

/// What SiteFactThreadPointer's value states above the register: in bits 5
/// and 6 the extension prefix of the instruction with that register in it,
/// and in bits 7 and 8 its displacement.
struct ThreadPointerSite {
  enum PrefixKind : uint8_t { SamePrefix, AddRex, WidenVex, NoForm };
  enum DispKind : uint8_t { SameDisp, AddDisp, DropDisp };
  uint8_t Reg;
  PrefixKind Prefix;
  DispKind Disp;
};
constexpr ThreadPointerSite getThreadPointerSite(uint64_t Fact) {
  return {uint8_t(Fact & 31), ThreadPointerSite::PrefixKind(Fact >> 5 & 3),
          ThreadPointerSite::DispKind(Fact >> 7 & 3)};
}
constexpr uint64_t makeThreadPointerSite(const ThreadPointerSite &S) {
  return S.Reg | uint64_t(S.Prefix) << 5 | uint64_t(S.Disp) << 7;
}

/// Returns true if the linker may change the size of the code at a relocation
/// of \p Type against \p Symbol in an object that LLVM writes for Windows
/// Itanium or NT-POSIX on \p Machine, AMD64 or ARM64: a jump whose width it
/// chooses or which it deletes, a call or jump through a pointer that it
/// binds, a 64-bit load of such a pointer, which it may write as a shorter
/// zero or constant, such a load with the call through its register, a fused
/// site, a test whose outcome it knows, a thread-local base, alignment
/// padding, an AMD64 lea of 64 or 32 bits or load with an offset whose number
/// says that the flags are dead after it, before which it may put code where
/// it moves the section's code, an AMD64 mov of a 64-bit absolute address
/// to a register, which it may write as the shorter load of the address
/// from a word or lea of it, an ARM64 adrp and
/// the instruction after it where it may fold the
/// two into one, an ARM64 load of the key through its import pointer, the
/// ARM64 add of a part of a thread-local's offset whose type says that the
/// instruction after it alone reads it, and a fused index. \p Pair holds
/// the adrp's word in its low half and the other's in its high half, which
/// folds where it is an add, at PAGEOFFSET_12A, or a load of a word, signed
/// word or doubleword into an integer register, at PAGEOFFSET_12L, of the
/// address into the adrp's register, its field the low 12 bits of the adrp's
/// addend, so that the two compute the symbol plus that addend. A load of
/// any other symbol keeps its size, and the linker resizes
/// code at no other relocation. The assembler resolves no distance across such
/// code where the linker moves it; in an AMD64 section that it only compacts,
/// it states the values that depend on the layout as spans.
inline bool relocationMayResizeCode(uint16_t Machine, uint16_t Type,
                                    StringRef Symbol = {}, uint64_t Pair = 0) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  uint16_t Family = getRelocFamily(Type);
  if (AMD64 && Family == IMAGE_REL_LLVM_MEM_LOAD)
    return isBoundPointerName(Symbol);
  if (AMD64 && isSiteFlagsDead(Type) && isSiteRegFree(Type) &&
      Family != IMAGE_REL_LLVM_ADDR32_REG)
    return true;
  if (Family == IMAGE_REL_LLVM_FUSED_INDEX)
    return true;
  if (!AMD64 && (Type == IMAGE_REL_ARM64_PAGEBASE_REL21 ||
                 Type == IMAGE_REL_ARM64_PAGEOFFSET_12A ||
                 Type == IMAGE_REL_ARM64_PAGEOFFSET_12L)) {
    // add Xd, Xd, #lo12; ldr Wd, ldrsw Xd or ldr Xd, [Xd, #lo12].
    uint32_t Adrp = Pair, Low = Pair >> 32, Reg = Adrp & 31;
    uint32_t Op = (Low & ~0x3ffc00u) ^ (Reg << 5 | Reg);
    bool Load = Op == 0xb9400000 || Op == 0xb9800000 || Op == 0xf9400000;
    uint32_t Lo12 = (Low >> 10 & 0xfff) << (Load ? Low >> 30 : 0);
    return (Adrp & 0x9f000000) == 0x90000000 && Reg != 31 &&
           Lo12 == ((Adrp >> 29 & 3) | (Adrp >> 3 & 0xffc)) &&
           ((Type != IMAGE_REL_ARM64_PAGEOFFSET_12L && Op == 0x91000000) ||
            (Type != IMAGE_REL_ARM64_PAGEOFFSET_12A && Load));
  }
  if (!AMD64 && Family == IMAGE_REL_LLVM_FUSED_ACCESS)
    return Symbol.consume_front("__imp_") && Symbol == TP::Key;
  const RelocRow *R = getRelocRow(Machine, Type);
  return R && R->has(RelocFlag::Resizes);
}

} // namespace COFF
} // namespace llvm

#endif // LLVM_BINARYFORMAT_COFFSITES_H
