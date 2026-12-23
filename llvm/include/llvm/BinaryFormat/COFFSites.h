//===- llvm/BinaryFormat/COFFSites.h - COFF relocation sites ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What an object LLVM writes for Windows Itanium or NT-POSIX states of a
// relocation's site beyond its row: the operands a family's number packs, the
// extent of every site and the values of its SiteFacts. M is a number less its
// family's first.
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
#include <initializer_list>
#include <optional>

namespace llvm {
namespace COFF {

constexpr bool isRel32Insn(uint16_t Type) {
  return getRelocFamily(Type) == IMAGE_REL_LLVM_REL32_INSN;
}

/// What the number of an AMD64 family, or of a TLS_STEP on either machine,
/// states of its instruction, each in bits of M. A register is not among them
/// but for an ADDR32_REG, whose instructions hold theirs in no one place: any
/// other is read from the site's bytes, at the place the family and these fix
/// (getSiteReg).
enum class SiteField : uint8_t {
  Rex2,      ///< The prefix is REX2, a byte longer than REX.
  Prefix,    ///< The bytes of the prefix before the opcode: 0, REX 1, REX2 2.
  High,      ///< The register is r8 to r15, so a call through it has a prefix.
  FlagsDead, ///< The flags are dead at the instruction.
  Narrow16,  ///< A lea of 16 bits, behind its prefix, and not of 32.
  Add,       ///< A GOTTPOFF32 that is an add, and no mov.
  Reg,       ///< The register, by its encoding.
  RegFree,   ///< The instruction writes all of its register and reads none.
  Before,    ///< The bytes before the field, standalone prefixes included.
  After,     ///< The bytes of the immediate after the field.
  Stack,     ///< The stack pointer is used.
  Read,      ///< What is read there, as getRel32ReadCode numbers it.
  Store,     ///< A store, and no load.
  Width,     ///< The log2 of the bytes of the accumulator moved.
  Length,    ///< The instruction's bytes.
  Dest,      ///< The register that the load of a record's word writes.
  Word,      ///< The record's word: 0, 8 or 12.
  Indexed,   ///< Only fused indexes read the register.
  Form,      ///< The object's SiteForms entry that is the direct form.
  Step,      ///< The step of a record's chain (getTlsStep).
  Arm,       ///< The arm whose register an ARM64 select writes: 1 or 2.
};
struct SiteBits {
  SiteField Field;
  uint8_t Shift, Bits;
};
struct SiteLayout {
  uint16_t Family;
  SiteBits Fields[5];
};
/// A 64-bit lea, load or add relative to rip, and the mov of a 64-bit
/// address, are a REX or REX2 prefix, an opcode and the byte that holds the
/// register; a load for the call after it and a mov or add of a thread-local's
/// offset word have REX. A lea of 16 or 32 bits has the prefixes its
/// register needs. An ADDR32_REG takes the low 32 bits of its address, or in
/// an image limited to the low 2 GB the whole of it, into or against a
/// register and ends with its field; its SiteFactForm is the same operation
/// reading the address from the linker's word, as an ADDR32_PUSH's is the
/// push of that word. An ADDR64_MOFFS is a mov of al, ax, eax or rax from or
/// to a 64-bit absolute address; its SiteFactForm is the mov through a
/// register that the linker's word of the address is loaded into. A
/// REL32_INSN is any other instruction with a field relative to rip, and an
/// ADDR32_INSN one with a memory operand's absolute displacement, whose read
/// is unstated where the address is moved; its SiteFactForm loads the
/// linker's word of the address into a register free there, which the
/// instruction then adds to its operand. An ADDR32_IMM's field is its last
/// four bytes. A FUSED_WORD is the load of a record's word, of 64 bits for
/// word 0 and 32 otherwise. A FUSED_ACCESS or FUSED_INDEX is at its
/// instruction's first byte; its form is NoSiteForm for none, or for the
/// entry of the marker's SiteFactForm. A TLS_STEP states its step, and on
/// AMD64 its instruction's length, on ARM64 a select's arm; its direct form is
/// its marker's SiteFactForm.
// clang-format off
inline constexpr SiteLayout SiteLayouts[] = {
    {IMAGE_REL_LLVM_LEA,           {{SiteField::Rex2, 0, 1}, {SiteField::FlagsDead, 1, 1}}},
    {IMAGE_REL_LLVM_MEM_LOAD,      {{SiteField::Rex2, 0, 1}, {SiteField::High, 1, 1}}},
    {IMAGE_REL_LLVM_FUSED_READ,    {{SiteField::Rex2, 0, 1}, {SiteField::High, 1, 1}}},
    {IMAGE_REL_LLVM_MEM_LOAD_CALL, {{SiteField::Rex2, 0, 1}, {SiteField::High, 1, 1}}},
    {IMAGE_REL_LLVM_MEM_LOAD_OFF,  {{SiteField::Rex2, 0, 1}, {SiteField::FlagsDead, 1, 1}}},
    {IMAGE_REL_LLVM_ADDR64_REG,    {{SiteField::Rex2, 0, 1}, {SiteField::FlagsDead, 1, 1}}},
    {IMAGE_REL_LLVM_GOTTPOFF32,    {{SiteField::Add, 0, 1}}},
    {IMAGE_REL_LLVM_LEA_NARROW,    {{SiteField::Prefix, 0, 2}, {SiteField::FlagsDead, 2, 1}, {SiteField::Narrow16, 3, 1}}},
    {IMAGE_REL_LLVM_ADDR32_REG,    {{SiteField::Reg, 0, 5}, {SiteField::Rex2, 5, 1}, {SiteField::FlagsDead, 6, 1}, {SiteField::RegFree, 7, 1}, {SiteField::Before, 8, 4}}},
    {IMAGE_REL_LLVM_ADDR64_MOFFS,  {{SiteField::Store, 0, 1}, {SiteField::Width, 1, 2}, {SiteField::FlagsDead, 3, 1}}},
    {IMAGE_REL_LLVM_REL32_INSN,    {{SiteField::Read, 0, 4}, {SiteField::Stack, 4, 1}, {SiteField::After, 5, 2}, {SiteField::Before, 7, 4}}},
    {IMAGE_REL_LLVM_ADDR32_INSN,   {{SiteField::Read, 0, 4}, {SiteField::Stack, 4, 1}, {SiteField::After, 5, 2}, {SiteField::Before, 7, 4}}},
    {IMAGE_REL_LLVM_ADDR32_IMM,    {{SiteField::Stack, 0, 1}, {SiteField::Before, 1, 4}}},
    {IMAGE_REL_LLVM_FUSED_WORD,    {{SiteField::Length, 0, 2}, {SiteField::Dest, 2, 4}, {SiteField::Word, 6, 2}, {SiteField::Indexed, 8, 1}}},
    {IMAGE_REL_LLVM_FUSED_ACCESS,  {{SiteField::Length, 0, 4}, {SiteField::Form, 4, 9}}},
    {IMAGE_REL_LLVM_FUSED_INDEX,   {{SiteField::Length, 0, 4}, {SiteField::Form, 4, 9}}},
    {IMAGE_REL_LLVM_TLS_STEP,      {{SiteField::Length, 0, 4}, {SiteField::Arm, 0, 2}, {SiteField::Step, 4, 3}}},
};
// clang-format on
enum : uint16_t { NoSiteForm = 511 };

/// How the bits of a field number its value: an immediate of 4 bytes is 3, a
/// record's word its index, and the load of one has 2 bytes at the least.
constexpr unsigned getSiteCode(uint16_t Family, SiteField F, unsigned V,
                               bool Decode) {
  if (F == SiteField::After)
    return Decode ? (V == 3 ? 4 : V) : (V == 4 ? 3 : V);
  if (F == SiteField::Word)
    return Decode ? (V == 2 ? 12 : V * 8) : (V == 12 ? 2 : V / 8);
  if (F == SiteField::Length && Family == IMAGE_REL_LLVM_FUSED_WORD)
    return Decode ? V + 2 : V - 2;
  return V;
}
/// What the AMD64 type \p Type states of \p F, 0 where its family states
/// none.
constexpr unsigned getSiteField(uint16_t Type, SiteField F) {
  uint16_t Family = getRelocFamily(Type);
  for (const SiteLayout &L : SiteLayouts)
    for (const SiteBits &B : L.Fields)
      if (L.Family == Family && B.Bits && B.Field == F)
        return getSiteCode(
            Family, F, (Type - Family) >> B.Shift & ((1u << B.Bits) - 1), true);
  return 0;
}
/// \p Type stating \p V of \p F, or itself where its family states none.
constexpr uint16_t withSiteField(uint16_t Type, SiteField F, unsigned V) {
  uint16_t Family = getRelocFamily(Type);
  for (const SiteLayout &L : SiteLayouts)
    for (const SiteBits &B : L.Fields)
      if (L.Family == Family && B.Bits && B.Field == F)
        return Family +
               (((Type - Family) & ~(((1u << B.Bits) - 1) << B.Shift)) |
                getSiteCode(Family, F, V, false) << B.Shift);
  return Type;
}
/// The type of \p Family that states each of \p Values.
struct SiteValue {
  SiteField Field;
  unsigned Value;
};
constexpr uint16_t makeSite(uint16_t Family,
                            std::initializer_list<SiteValue> Values) {
  for (const SiteValue &V : Values)
    Family = withSiteField(Family, V.Field, V.Value);
  return Family;
}

/// The register, by its encoding, that the AMD64 instruction of \p Type
/// writes or compares, \p Before being the site's bytes up to its field. An
/// ADDR32_REG states it. The mov of a 64-bit address has it in its opcode,
/// the last of those bytes, and any other in the ModRM byte there, each with
/// its high bits in the prefix before the opcode.
inline unsigned getSiteReg(uint16_t Type, ArrayRef<uint8_t> Before) {
  uint16_t Family = getRelocFamily(Type);
  if (Family == IMAGE_REL_LLVM_ADDR32_REG)
    return getSiteField(Type, SiteField::Reg);
  bool InOpcode = Family == IMAGE_REL_LLVM_ADDR64_REG,
       Rex2 = getSiteField(Type, SiteField::Rex2) ||
              getSiteField(Type, SiteField::Prefix) == 2,
       Rex = Family != IMAGE_REL_LLVM_LEA_NARROW ||
             getSiteField(Type, SiteField::Prefix);
  size_t N = Before.size();
  unsigned Low = Before[N - 1], P = Rex ? Before[N - (InOpcode ? 2 : 3)] : 0;
  return InOpcode ? (Low & 7) | (P & 1) << 3 | (Rex2 ? (P >> 4 & 1) << 4 : 0)
                  : (Low >> 3 & 7) | (P >> 2 & 1) << 3 |
                        (Rex2 ? (P >> 6 & 1) << 4 : 0);
}

/// What a jump tests, which fixes how it inverts and the forms a linker gives
/// it: on AMD64 a jmp, a jcc, and an instruction with a distance of one byte
/// only; on ARM64 a b, a b.cond, a bc.cond, a cbz or cbnz, a tbz or tbnz, a
/// cb<cc> of two registers (cbb<cc> and cbh<cc> too) and one of a register
/// and an immediate.
enum class JumpShape : uint8_t {
  Jmp,
  Flags,
  FlagsHinted,
  Reg,
  Bit,
  CmpReg,
  CmpImm,
  Count,
};
/// M of a JUMP, the type of every direct jump, also a span's operand: the
/// condition in bits 0-3, the shape from JumpShapeShift and the flags below.
/// The condition is a jcc's, a b.cond's or a bc.cond's, a cb<cc>'s three
/// bits, the nz bit of a Reg or a Bit, and for a Count its instruction:
/// loopne, loope, loop, jrcxz, jecxz, then the three loops that count in
/// ecx. Each of Tail, FlagsDead and NoInverse is of one shape, so they share
/// a bit.
enum : unsigned {
  JumpShapeShift = 4,
  /// A conditional and the jmp or b directly after it, which it jumps over to
  /// the instruction after that, are one jump of the opposite condition; the
  /// type at the jmp or b states the conditional.
  JumpOver = 1 << 7,
  /// A Jmp the linker may delete where its target follows.
  JumpTail = 1 << 8,
  /// A Count whose long form may be the dec or the test of its count and a
  /// jcc, the flags they write being dead at the target and after it.
  JumpFlagsDead = 1 << 8,
  /// A CmpImm whose immediate is at its range's edge, so that no CmpImm is
  /// its inverse: its long form is a branch to a b.
  JumpNoInverse = 1 << 8,
  /// An AMD64 jump whose field is a byte. A span states it by its kind.
  JumpShort = 1 << 9,
};
/// Inverts: a conditional of the opposite condition, whose long form is a
/// branch over a jmp or b, is its inverse.
struct Jump {
  JumpShape Shape;
  uint8_t Cond;
  bool Over, Flag, Short, Inverts;
};
constexpr unsigned makeJump(JumpShape Shape, unsigned Cond,
                            unsigned Flags = 0) {
  return Cond | unsigned(Shape) << JumpShapeShift | Flags;
}
constexpr Jump getJump(unsigned M) {
  JumpShape Shape = JumpShape(M >> JumpShapeShift & 7);
  return {Shape,
          uint8_t(M & 15),
          bool(M & JumpOver),
          bool(M & JumpTail),
          bool(M & JumpShort),
          Shape != JumpShape::Jmp && Shape != JumpShape::Count &&
              !(M & JumpNoInverse)};
}
/// The field of a jump of M \p M: on AMD64 by its width, on ARM64 by its
/// shape, a pair's being its b's.
constexpr RelocField getJumpField(uint16_t Machine, unsigned M) {
  Jump J = getJump(M);
  if (Machine == IMAGE_FILE_MACHINE_AMD64)
    return J.Short ? RelocField::S8 : RelocField::S32;
  if (J.Over || J.Shape == JumpShape::Jmp)
    return RelocField::Br26;
  return J.Shape == JumpShape::Bit      ? RelocField::Br14
         : J.Shape >= JumpShape::CmpReg ? RelocField::Br9
                                        : RelocField::Br19;
}
/// The field of relocation \p Type of row \p Row: a JUMP's by its number,
/// the row stating its machine's widest.
constexpr RelocField getRelocField(const RelocRow &Row, uint16_t Type) {
  return Row.Type != IMAGE_REL_LLVM_JUMP
             ? Row.Field
             : getJumpField(Row.Field == RelocField::S32
                                ? IMAGE_FILE_MACHINE_AMD64
                                : IMAGE_FILE_MACHINE_ARM64,
                            Type - Row.Type);
}
/// The bit of an ARM64 conditional branch of \p Shape that inverts it: the
/// lowest of a b.cond's or a bc.cond's condition, bit 24 of a cbz, cbnz, tbz
/// or tbnz, and the lowest of a cb<cc>'s condition, at bit 21. The inverse of
/// a cb<cc> of two registers below EQ swaps its registers too (GT, GE, HI and
/// HS to LE, LT, LS and LO), and that of one with an immediate takes it one
/// higher from GT and HI and one lower from LT and LO.
constexpr unsigned getArm64InvertBit(JumpShape Shape) {
  return Shape == JumpShape::Reg || Shape == JumpShape::Bit ? 24
         : Shape >= JumpShape::CmpReg                       ? 21
                                                            : 0;
}
/// The type of the field of a span of data of \p Kind (isDataSpan) on
/// \p Machine: the last three count bytes on AMD64 and instructions on ARM64.
constexpr uint16_t getSpanType(uint16_t Machine, unsigned Kind) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  constexpr uint16_t Types[] = {
      IMAGE_REL_LLVM_SSPAN8,     IMAGE_REL_LLVM_SSPAN16,
      IMAGE_REL_LLVM_SSPAN32,    IMAGE_REL_LLVM_SSPAN64,
      IMAGE_REL_LLVM_SSPAN_ULEB, IMAGE_REL_LLVM_SSPAN_SLEB,
      IMAGE_REL_LLVM_USPAN8_W,   IMAGE_REL_LLVM_USPAN16_W,
      IMAGE_REL_LLVM_SSPAN_WORDS18};
  constexpr uint16_t Bytes[] = {IMAGE_REL_LLVM_USPAN8, IMAGE_REL_LLVM_USPAN16,
                                IMAGE_REL_LLVM_SSPAN_EPILOGV2};
  return !AMD64 && Kind == SpanPacked    ? IMAGE_REL_LLVM_USPAN_PACKED
         : AMD64 && Kind == SpanData + 2 ? IMAGE_REL_AMD64_SSPAN32
         : AMD64 && Kind >= SpanData + 6 ? Bytes[Kind - SpanData - 6]
                                         : Types[Kind - SpanData];
}
/// The bytes from the field's end to where a PC-relative value counts from.
constexpr unsigned getRelocK(const RelocRow &Row, uint16_t Type) {
  return isRel32Insn(Type) ? getSiteField(Type, SiteField::After) : Row.K;
}

/// The kind of the span that states a field of \p Type, or -1 where none
/// does. Below SpanData it is that of a PC-relative field of an instruction
/// but a jump's: on AMD64 one of 32 bits by the bytes after it, on ARM64 a
/// bl, an adr or a literal load.
inline int getSpanKind(uint16_t Machine, uint16_t Type) {
  for (unsigned Kind = SpanData; Kind != SpanAddend32; ++Kind)
    if (getSpanType(Machine, Kind) == Type)
      return Kind;
  const RelocRow *Row = getRelocRow(Machine, Type);
  if (!Row)
    return -1;
  if (Machine == IMAGE_FILE_MACHINE_AMD64)
    return Row->Field == RelocField::S32 && Row->Expr == RelocExpr::PCEnd
               ? int(SpanRel32 + getRelocK(*Row, Type))
               : -1;
  return Type == IMAGE_REL_ARM64_BRANCH26      ? 0
         : Type == IMAGE_REL_LLVM_USPAN_PACKED ? int(SpanPacked)
         : Type == IMAGE_REL_ARM64_REL21       ? 3
         : Type == IMAGE_REL_LLVM_LDR_LITERAL  ? 5
                                               : -1;
}
/// The field of a span of \p Kind and \p Operand on \p Machine. ARM64's
/// kinds below SpanData count from their instruction.
inline RelocField getSpanField(uint16_t Machine, unsigned Kind,
                               unsigned Operand) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  if (Kind == SpanAddend32)
    return RelocField::S32;
  if (Kind >= SpanData)
    return getRelocRow(Machine, getSpanType(Machine, Kind))->Field;
  if (Kind == SpanJump32 || (AMD64 && Kind == SpanJump8))
    return getJumpField(Machine, Operand | (Kind == SpanJump8 ? JumpShort : 0));
  if (AMD64)
    return RelocField::S32;
  return Kind == SpanPacked ? RelocField::Packed
         : Kind == SpanBack ? RelocField::Back16
         : Kind == 3        ? RelocField::Adr21
         : Kind == 5        ? RelocField::Br19
                            : RelocField::Br26;
}

/// The code of a read of \p Bytes bytes, or of an unfixed width for 0: 0 is
/// no read, N < 8 one of 1 << (N - 1) bytes, 8 one of 10, and 15 one of a
/// width not fixed.
enum : uint16_t { Rel32ReadsUnstated = 15, Rel32Reads10 = 8 };
inline unsigned getRel32ReadCode(unsigned Bytes) {
  if (Bytes == 10)
    return Rel32Reads10;
  return isPowerOf2_32(Bytes) && Bytes <= 64 ? countr_zero(Bytes) + 1
                                             : Rel32ReadsUnstated;
}
/// The type of an instruction with a field relative to rip, or of \p Family
/// one with an absolute displacement, that has \p Before bytes before the
/// field and an immediate of \p After after it.
constexpr uint16_t makeRel32Insn(unsigned Before, unsigned After,
                                 unsigned ReadCode, bool Stack,
                                 uint16_t Family = IMAGE_REL_LLVM_REL32_INSN) {
  return makeSite(Family, {{SiteField::Before, Before},
                           {SiteField::After, After},
                           {SiteField::Read, ReadCode},
                           {SiteField::Stack, Stack}});
}
/// The bytes that a read of \p Code reads, 0 where it fixes none.
constexpr unsigned getRel32ReadBytes(unsigned Code) {
  return Code == Rel32Reads10          ? 10
         : Code && Code < Rel32Reads10 ? 1u << (Code - 1)
                                       : 0;
}

/// The instruction overwrites all of its register and reads none of it, so
/// code before it may use the register. A 16-bit lea keeps the rest, and an
/// operation against a register reads it.
constexpr bool isSiteRegFree(uint16_t Type) {
  switch (getRelocFamily(Type)) {
  case IMAGE_REL_LLVM_LEA:
  case IMAGE_REL_LLVM_MEM_LOAD:
  case IMAGE_REL_LLVM_FUSED_READ:
  case IMAGE_REL_LLVM_MEM_LOAD_OFF:
  case IMAGE_REL_LLVM_ADDR64_REG:
    return true;
  case IMAGE_REL_LLVM_LEA_NARROW:
    return !getSiteField(Type, SiteField::Narrow16);
  default:
    return getSiteField(Type, SiteField::RegFree);
  }
}

/// Whether the guard of the AMD64 site of \p Type gives the value the site
/// takes into its register: a load, a lea or an operation that takes an
/// address into a register, each overwriting all of it.
constexpr bool isValueSite(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return (Family == IMAGE_REL_LLVM_MEM_LOAD || Family == IMAGE_REL_LLVM_LEA ||
          Family == IMAGE_REL_LLVM_ADDR32_REG ||
          Family == IMAGE_REL_LLVM_ADDR64_REG) &&
         isSiteRegFree(Type);
}

/// An absolute address in an AMD64 instruction whose form the number states.
constexpr bool isAbsoluteSite(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return Family == IMAGE_REL_LLVM_ADDR32_INSN ||
         Family == IMAGE_REL_LLVM_ADDR32_IMM ||
         Family == IMAGE_REL_LLVM_ADDR32_REG ||
         Family == IMAGE_REL_LLVM_ADDR32_PUSH ||
         Family == IMAGE_REL_LLVM_ADDR64_REG ||
         Family == IMAGE_REL_LLVM_ADDR64_MOFFS;
}

/// The _FOLD type of the ARM64 add of a part of an offset at \p Type, or
/// \p Type: the next instruction reads the add's register as its base and
/// alone reads what the add wrote, so a linker may delete the add of a zero
/// part and give its base to that instruction.
constexpr uint16_t getFoldType(uint16_t Type) {
  constexpr uint16_t Parts[] = {
      IMAGE_REL_ARM64_SECREL_HIGH12A, IMAGE_REL_ARM64_SECREL_LOW12A,
      IMAGE_REL_LLVM_TPOFF_HIGH12A,   IMAGE_REL_LLVM_TPOFF_LOW12A_NC,
      IMAGE_REL_LLVM_DTPOFF_LOW12A,   IMAGE_REL_LLVM_TPOFF_LOW12A};
  for (uint16_t I = 0; I != std::size(Parts); ++I)
    if (Parts[I] == Type)
      return IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD + I;
  return Type;
}

/// M of an ARM64 PAGEBASE_REL21_FOLD: the instruction directly after its
/// adrp, which alone reads the adrp's register, and writes it or is the last
/// to read it. An add of the same address's low 12 bits makes the two one
/// adr, and a load there with a literal form one literal load, numbered as
/// Arm64AccessKind numbers the loads. Read is a doubleword's load that is a
/// fused read. The second instruction has no relocation of its own.
enum class FoldKind : uint8_t {
  Add,
  LoadW,
  LoadX,
  LoadSW,
  Read,
  LoadS,
  LoadD,
  LoadQ
};
/// Whether \p Type is at the adrp of such a pair, which is one site with the
/// instruction after it: an address's, or the word's of a thread-local's
/// offset from the thread pointer, whose load is a doubleword's.
constexpr bool isPairSite(uint16_t Machine, uint16_t Type) {
  return Machine == IMAGE_FILE_MACHINE_ARM64 &&
         (getRelocFamily(Type) == IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD ||
          Type == IMAGE_REL_LLVM_GOTTPOFF_PAGE21_FOLD);
}
constexpr FoldKind getFoldKind(uint16_t Type) {
  return Type == IMAGE_REL_LLVM_GOTTPOFF_PAGE21_FOLD
             ? FoldKind::LoadX
             : FoldKind(Type - IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD);
}
/// A TLS_BASE's index: bits 0-4 the base, 5-9 the thread pointer; on AMD64
/// bit 10 a displacement byte in the second load (23 bytes, not 22), on ARM64
/// bits 10-14 the key's temporary.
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

/// The index of the TLS_BASE at the base site \p Bytes begin with, or nothing
/// where they are not the wide form the linker rewrites: AMD64 mov t,[rip+P];
/// mov t,[tp+t]; ror t,17; xor t,[rip+K]. ARM64 adrp and ldr of P into t;
/// ldr t,[tp,t]; adrp and ldr of K into k; eor t,k,t,ror #17, each adrp and
/// ldr with its relocation among \p Relocs, at offsets from the site.
LLVM_ABI std::optional<uint32_t> getTlsBaseIndex(uint16_t Machine,
                                                 ArrayRef<uint8_t> Bytes,
                                                 ArrayRef<relocation> Relocs);

/// The type of the load of a record's word at offset \p Word that a
/// FUSED_WORD marks. ARM64's M is the word's index, plus 3 where only fused
/// indexes read its register.
constexpr uint16_t makeFusedWord(uint16_t Machine, unsigned Word, bool Indexed,
                                 unsigned Dest = 0, unsigned Length = 4) {
  if (Machine != IMAGE_FILE_MACHINE_AMD64)
    return IMAGE_REL_LLVM_FUSED_WORD + (Word == 12 ? 2 : Word == 8) +
           3 * Indexed;
  return makeSite(IMAGE_REL_LLVM_FUSED_WORD, {{SiteField::Word, Word},
                                              {SiteField::Indexed, Indexed},
                                              {SiteField::Dest, Dest},
                                              {SiteField::Length, Length}});
}

/// The word that a FUSED_WORD of \p Type loads, and whether only fused
/// indexes read its register.
struct FusedWord {
  uint8_t Word;
  bool Indexed;
};
constexpr FusedWord getFusedWord(uint16_t Machine, uint16_t Type) {
  unsigned M = Type - IMAGE_REL_LLVM_FUSED_WORD;
  if (Machine != IMAGE_FILE_MACHINE_AMD64)
    return {uint8_t(M % 3 == 2 ? 12 : M % 3 * 8), M >= 3};
  return {uint8_t(getSiteField(Type, SiteField::Word)),
          bool(getSiteField(Type, SiteField::Indexed))};
}

/// How the access an ARM64 FUSED_ACCESS marks holds its offset, in M's low
/// three bits: an unsigned immediate scaled by the size, the six loads with
/// a literal form apart; or an ldp or stp's signed 7-bit one. Arm64OwnSite:
/// the instruction before is a fused read of the same pointer into its
/// register, the one before that the adrp of that register which the read
/// reads through, and nothing jumps to the read or to the site: the site
/// alone reads that adrp, as a fused add that states the same does.
enum class Arm64AccessKind : uint8_t {
  Scaled,
  LoadW,
  LoadX,
  LoadSW,
  Pair,
  LoadS,
  LoadD,
  LoadQ
};
constexpr Arm64AccessKind getArm64AccessKind(uint16_t Type) {
  return Arm64AccessKind((Type - IMAGE_REL_LLVM_FUSED_ACCESS) & 7);
}
enum : uint16_t { Arm64OwnSite = 8 };
constexpr bool isArm64OwnSite(uint16_t Type) {
  return Type == IMAGE_REL_LLVM_FUSED_ADD_OWN ||
         (getRelocFamily(Type) == IMAGE_REL_LLVM_FUSED_ACCESS &&
          ((Type - IMAGE_REL_LLVM_FUSED_ACCESS) & Arm64OwnSite));
}

/// Whether the site of \p Type, a pair's fused read before it, is with that
/// pair one adr or one literal load: an add, or a load with a literal form,
/// that states the read is its own.
constexpr bool hasArm64OwnFold(uint16_t Type) {
  return Type == IMAGE_REL_LLVM_FUSED_ADD_OWN ||
         (isArm64OwnSite(Type) &&
          getArm64AccessKind(Type) != Arm64AccessKind::Scaled &&
          getArm64AccessKind(Type) != Arm64AccessKind::Pair);
}

/// M of an ARM64 FUSED_INDEX: an unshifted 64-bit add of two registers; an
/// access at a register plus an unextended one, of 1 to 16 bytes; one at an
/// extended or shifted register, which stays; a 64-bit ldr at an unsigned
/// offset; a read in no memory operand; an ldp.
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

/// What a TLS_STEP does in a record chain: load the place (and on ARM64 the
/// form), form the base, load the wide word (and rotate it, where one
/// instruction does both), rotate, decode with the key (and rotate, on ARM64),
/// test the form, select the base.
enum class ChainStep : uint8_t {
  None,
  Place,
  Base,
  Wide,
  Rotate,
  Decode,
  Form,
  Select,
};

/// What a step of bits 4-6 of a TLS_STEP's M fixes: the value it reads, as
/// SiteFactIndex's word numbers it, in its first register source where
/// ViaFirst and else its second or only one; the ARM64 Arm64IndexKind of its
/// instruction; and whether it has a direct form. A select's first source is
/// the wide word and its second the base.
struct TlsStep {
  ChainStep Step;
  uint8_t Reads;
  bool ViaFirst;
  Arm64IndexKind Kind;
  bool Direct;
};
constexpr TlsStep getTlsStep(uint16_t Machine, unsigned Step) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  const TlsStep Steps[] = {
      {ChainStep::Place, 0, false, Arm64IndexKind::LoadPair, true},
      {ChainStep::Base, SiteFactIndexPlace, false, Arm64IndexKind::Add, true},
      {ChainStep::Wide, SiteFactIndexPlace, false, Arm64IndexKind::Mem8, true},
      {ChainStep::Rotate, SiteFactIndexWide, false, Arm64IndexKind::Register,
       false},
      {ChainStep::Decode, SiteFactIndexWide, AMD64, Arm64IndexKind::Register,
       false},
      {ChainStep::Form, uint8_t(AMD64 ? 0 : SiteFactIndexForm), false,
       Arm64IndexKind::Register, false},
      {ChainStep::Select, SiteFactIndexWide, false, Arm64IndexKind::Register,
       true}};
  return Steps[Step];
}
// A wide executable's place, which an 8-byte load's scaled immediate takes.
static_assert(TP_H % 8 == 0 && TP_H < 32768);

/// SiteFactIndex at an access: the record's word, 0, 8 or 12,
/// SiteFactViaFirst and SiteFactGuardTest. At a TLS_STEP, getTlsStepSite gives
/// what the type states: the value its step reads and the arms of a select, the
/// first on AMD64, whose cmov writes it, and on ARM64 as the number says.
struct IndexSite {
  uint8_t Word;
  bool ViaFirst;
  ChainStep Step;
  bool FirstArm, SecondArm, GuardTest = false;
};
constexpr IndexSite getIndexSite(uint64_t Fact) {
  return {uint8_t(Fact & 15),
          bool(Fact & SiteFactViaFirst),
          ChainStep::None,
          false,
          false,
          bool(Fact & SiteFactGuardTest)};
}
constexpr IndexSite getTlsStepSite(uint16_t Machine, uint16_t Type) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  TlsStep S = getTlsStep(Machine, getSiteField(Type, SiteField::Step));
  unsigned Arm = AMD64 ? 1 : getSiteField(Type, SiteField::Arm);
  return {S.Reads, S.ViaFirst, S.Step, bool(Arm & 1), bool(Arm & 2)};
}

/// M of a MEM_JUMP or MEM_JUMP_TAIL: bits 0-1 the prefixes before the jmp's
/// opcode. Above them a MEM_JUMP_TAIL has 0, or 1 plus the condition of a jcc
/// rel8 directly before the jmp that jumps over it alone, which nothing else
/// reaches: the two are the site, and may become one jcc of the opposite
/// condition. This returns that 0 or 1 plus the condition.
constexpr unsigned getJumpOver(uint16_t Type) {
  return getRelocFamily(Type) == IMAGE_REL_LLVM_MEM_JUMP_TAIL
             ? (Type - IMAGE_REL_LLVM_MEM_JUMP_TAIL) >> 2
             : 0;
}

/// The class of the forms a linker gives a site of \p Type: what its row
/// states, and the member's where the row states the first of several.
inline unsigned getFormClass(uint16_t Machine, uint16_t Type) {
  const RelocRow *R = getRelocRow(Machine, Type);
  if (!R)
    return FormClass::None;
  unsigned M = Type - R->Type;
  switch (R->Form) {
  case FormClass::Uleb:
    return R->Form + M;
  // A doubleword's load, a fused read's among them, has a pointer's forms,
  // and any other load the forms of a value's.
  case FormClass::PairAdd:
    return M == unsigned(FoldKind::Add) ? FormClass::PairAdd
           : M == unsigned(FoldKind::LoadX) || M == unsigned(FoldKind::Read)
               ? FormClass::PairX
               : FormClass::PairLoad;
  case FormClass::IndexAdd: {
    // By Arm64IndexKind, a TLS_STEP's by its step's.
    if (R->Type == IMAGE_REL_LLVM_TLS_STEP)
      M = unsigned(
          getTlsStep(Machine, getSiteField(Type, SiteField::Step)).Kind);
    constexpr uint8_t ByKind[] = {
        FormClass::IndexAdd, FormClass::Index1,    FormClass::Index2,
        FormClass::Index4,   FormClass::Index8,    FormClass::Index16,
        FormClass::Use,      FormClass::IndexLoad, FormClass::IndexReg,
        FormClass::IndexLoad};
    return ByKind[M];
  }
  default:
    return R->Form;
  }
}

/// The bytes of a site's instructions before its field, and from the field,
/// or from a marker, to their end.
struct SiteExtent {
  uint8_t Before = 0, After = 0;
};

/// The extent of the site of \p Type on \p Machine whose SymbolTableIndex is
/// \p Index. Three come back as their row has them: a native REL32, REL32_1
/// to _5 or ADDR32 in code and a TPOFF32, which begin at no stated byte, and
/// a ULEB or SLEB span, as assembled.
inline SiteExtent getSiteExtent(uint16_t Machine, uint16_t Type,
                                uint32_t Index = 0) {
  const RelocRow *R = getRelocRow(Machine, Type);
  if (!R)
    return {};
  SiteExtent E{R->Before, R->After};
  uint16_t Family = getRelocFamily(Type);
  // A conditional branch is at its b where it is a pair, as its object has it.
  if (Machine != IMAGE_FILE_MACHINE_AMD64) {
    if (Family == IMAGE_REL_LLVM_JUMP && getJump(Type - Family).Over)
      E.Before = 4;
    return E;
  }
  if (Family != IMAGE_REL_LLVM_ADDR32_REG)
    E.Before += getSiteField(Type, SiteField::Rex2);
  switch (Family) {
  // The prefixes before a jump's opcode, behind the jcc that jumps over it.
  case IMAGE_REL_LLVM_MEM_JUMP:
  case IMAGE_REL_LLVM_MEM_JUMP_TAIL:
    E.Before += ((Type - Family) & 3) + (getJumpOver(Type) ? 2 : 0);
    break;
  // 66 for 16 bits, then the prefix its register needs.
  case IMAGE_REL_LLVM_LEA_NARROW:
    E.Before += getSiteField(Type, SiteField::Narrow16) +
                getSiteField(Type, SiteField::Prefix);
    break;
  // A call through r8 to r11 has a REX prefix.
  case IMAGE_REL_LLVM_MEM_LOAD_CALL:
    E.After += getSiteField(Type, SiteField::High);
    break;
  // The opcode, of two bytes for a long jcc, behind the prefix of a count in
  // ecx or the two bytes of the jcc that a jmp is one jump with.
  case IMAGE_REL_LLVM_JUMP: {
    Jump J = getJump(Type - Family);
    E.Before = 1 + (!J.Short && J.Shape == JumpShape::Flags && !J.Over) +
               (J.Shape == JumpShape::Count && J.Cond >= 4) + 2 * J.Over;
    E.After = J.Short ? 1 : 4;
    break;
  }
  case IMAGE_REL_LLVM_REL32_INSN:
  case IMAGE_REL_LLVM_ADDR32_INSN:
  case IMAGE_REL_LLVM_ADDR32_IMM:
  case IMAGE_REL_LLVM_ADDR32_REG:
    E.Before = getSiteField(Type, SiteField::Before);
    E.After += getSiteField(Type, SiteField::After);
    break;
  // An operand-size or REX.W prefix for 16 and 64 bits.
  case IMAGE_REL_LLVM_ADDR64_MOFFS:
    E.Before += getSiteField(Type, SiteField::Width) & 1;
    break;
  case IMAGE_REL_LLVM_FUSED_ADD:
    E.After = Index & 15;
    break;
  case IMAGE_REL_LLVM_FUSED_WORD:
  case IMAGE_REL_LLVM_FUSED_ACCESS:
  case IMAGE_REL_LLVM_FUSED_INDEX:
  case IMAGE_REL_LLVM_TLS_STEP:
    E.After = getSiteField(Type, SiteField::Length);
    break;
  case IMAGE_REL_LLVM_TLS_BASE:
    E.After += getTlsBaseSite(Machine, Index).Long;
    break;
  default:
    break;
  }
  return E;
}

/// The bytes before the field of the AMD64 jump of M \p M, in its long form
/// where \p Long, written to \p Out; returns how many. A jump is the
/// instruction its number states: a jmp; a jcc of its condition, of the
/// opposite one for the jcc of a pair, which with the jmp it jumps over is
/// one jump; and a Count behind the prefix of a count in ecx. A Count's long
/// form is, where the flags are dead, the dec or the test of its count and a
/// jcc, and else itself over a jmp rel8 that passes a jmp rel32.
inline unsigned getJumpBytes(unsigned M, bool Long, uint8_t *Out) {
  Jump J = getJump(M);
  unsigned N = 0, Cond = J.Cond ^ J.Over;
  switch (J.Shape) {
  case JumpShape::Jmp:
    Out[N++] = Long ? 0xe9 : 0xeb;
    return N;
  case JumpShape::Count: {
    // loopne, loope, loop, jrcxz; then jecxz and the loops counting in ecx.
    bool Count32 = J.Cond >= 4, Loop = J.Cond != 3 && J.Cond != 4;
    if (Long && J.Flag) {
      if (!Count32)
        Out[N++] = 0x48;
      Out[N++] = Loop ? 0xff : 0x85;
      Out[N++] = 0xc9;
      Out[N++] = 0x0f;
      Out[N++] = Loop ? 0x85 : 0x84;
      return N;
    }
    if (Count32)
      Out[N++] = 0x67;
    Out[N++] = 0xe0 | (J.Cond < 4 ? J.Cond : J.Cond == 4 ? 3 : J.Cond - 5);
    if (Long)
      for (uint8_t B : {0x02, 0xeb, 0x05, 0xe9})
        Out[N++] = B;
    return N;
  }
  default:
    if (Long)
      Out[N++] = 0x0f;
    Out[N++] = (Long ? 0x80 : 0x70) | Cond;
    return N;
  }
}

/// Bits of an AMD64 MEM_LOAD or FUSED_READ field, which holds no addend: the
/// flags are dead at the load, so the linker may write a zero there with an
/// instruction that changes them, or run such code before it; and rcx, or rax
/// where the load writes rcx, is dead there, so a guard that keeps the flags
/// tests with it and saves nothing.
enum : uint32_t { LoadFlagsDead = 0x20, LoadHelperDead = 0x40 };

/// Code that changes the flags and the register may go before the AMD64
/// instruction of \p Type with field \p Field in a section the linker resizes.
/// The assembler ends a fragment with every such instruction; an ADDR32_REG
/// keeps its size.
constexpr bool mayPutCodeBefore(uint16_t Type, uint32_t Field) {
  uint16_t Family = getRelocFamily(Type);
  if (!isSiteRegFree(Type) || Family == IMAGE_REL_LLVM_ADDR32_REG)
    return false;
  if (Family == IMAGE_REL_LLVM_MEM_LOAD || Family == IMAGE_REL_LLVM_FUSED_READ)
    return Field & LoadFlagsDead;
  return getSiteField(Type, SiteField::FlagsDead);
}


/// SiteFactThreadPointer: bits 0-4 the register, bits 5-13 the SiteForms
/// entry that is the instruction with that register in the place of the one
/// its marker does not state, or NoSiteForm: none, or the entry a
/// SiteFactForm of the marker states plus 1 << 16.
struct ThreadPointerSite {
  uint8_t Reg;
  uint16_t Form;
};
constexpr ThreadPointerSite getThreadPointerSite(uint64_t Fact) {
  return {uint8_t(Fact & 31), uint16_t(Fact >> 5 & 511)};
}
constexpr uint64_t makeThreadPointerSite(const ThreadPointerSite &S) {
  return S.Reg | uint64_t(S.Form) << 5;
}

/// Whether the linker may resize the code at \p Type against \p Symbol in an
/// AMD64 or ARM64 object LLVM wrote for Windows Itanium or NT-POSIX: what its
/// row says, and also an AMD64 load of a pointer it binds, an AMD64 site whose
/// number says the flags are dead and that overwrites its register, and an
/// ARM64 load of the key through its import pointer. The
/// assembler ends a fragment at such code, and states spans of it.
inline bool relocationMayResizeCode(uint16_t Machine, uint16_t Type,
                                    StringRef Symbol = {}) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  uint16_t Family = getRelocFamily(Type);
  if (AMD64 && Family == IMAGE_REL_LLVM_MEM_LOAD)
    return isBoundPointerName(Symbol);
  if (AMD64 && getSiteField(Type, SiteField::FlagsDead) &&
      isSiteRegFree(Type) &&
      Family != IMAGE_REL_LLVM_ADDR32_REG)
    return true;
  if (!AMD64 && Family == IMAGE_REL_LLVM_FUSED_ACCESS)
    return Symbol.consume_front("__imp_") && Symbol == TP::Key;
  const RelocRow *R = getRelocRow(Machine, Type);
  return R && R->has(RelocFlag::Resizes);
}

/// Whether the code at \p Type is a site that the linker may resize, in a
/// section that it resizes: one that it may put code before, where \p Field
/// is what its field holds; one that reaches another section, as \p Away
/// says, and that a guard's call may go before; or one whose rewrite may
/// change its size, a jump among them only where it leaves its section. The
/// assembler ends a fragment with each, and the linker gives any other only
/// forms of the bytes it has.
inline bool isResizableSite(uint16_t Machine, uint16_t Type, uint32_t Field,
                            StringRef Symbol, bool Away) {
  return mayPutCodeBefore(Type, Field) ||
         (Away && hasRelocFlag(Machine, Type, RelocFlag::Waits)) ||
         (relocationMayResizeCode(Machine, Type, Symbol) &&
          (Away || getRelocFamily(Type) != IMAGE_REL_LLVM_JUMP));
}

} // namespace COFF
} // namespace llvm

#endif // LLVM_BINARYFORMAT_COFFSITES_H
