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

/// What the number of an AMD64 family states of its instruction, each in
/// bits of M. A register is not among them but for an ADDR32_REG, whose
/// instructions hold theirs in no one place: any other is read from the
/// site's bytes, at the place the family and these fix (getSiteReg).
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
/// entry of the marker's SiteFactForm.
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

/// M of a BRANCH32, JUMP32 or JUMP8: a jmp, a jcc plus its condition, or a
/// call, which only BRANCH32 has. 17 to 32 state nothing.
enum : uint16_t { BranchOpJmp = 0, BranchOpJcc = 1, BranchOpCall = 33 };
struct BranchOp {
  bool IsCall, IsJcc;
  uint8_t Cond;
};
/// The operand of a SpanJump32 span is an op plus the machine's count of ops
/// times a width: 0, the linker's and long in the object; 1, the linker's
/// and short in it; 2, final, short. An instruction with a one-byte distance
/// only is never long, and counts 0 the linker's and 1 final. AMD64's ops are
/// BRANCH32's jmp and jcc, then from SpanOpJccOverJmp a jcc rel8 over the
/// jmp, by its condition, which the two are one jump of; from SpanOpLoop
/// loopne, loope, loop, jrcxz, jecxz and the three loops that count in ecx;
/// and from SpanOpLoopDead loop, jrcxz, jecxz and the loop that counts in
/// ecx where the flags that dec or test writes are dead at the target and
/// after the instruction. ARM64's are b.cond by its condition, cbz, cbnz, tbz
/// and tbnz, each short in the object, and from SpanOpPair the same of the
/// compiler's pair, long in it: a branch of the opposite condition over a b,
/// which the two are one branch of. M of a SPAN_JUMP, the linker's own entry
/// for a jump its section's spans state, which no object holds, is that
/// operand.
enum : unsigned {
  SpanOpJccOverJmp = 17,
  SpanOpLoop = 34,
  SpanOpLoopDead = 42,
  SpanOpsAMD64 = 46,
  SpanOpTest = 18,
  SpanOpPair = 20,
  SpanOpsARM64 = 42,
};
struct SpanJump {
  uint8_t Op;
  bool Stated, Short;
};
constexpr SpanJump getSpanJump(uint16_t Machine, unsigned Operand) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  unsigned Ops = AMD64 ? SpanOpsAMD64 : SpanOpsARM64;
  unsigned Op = Operand % Ops, Width = Operand / Ops;
  bool Narrow = AMD64 && Op >= SpanOpLoop;
  return {uint8_t(Op), Narrow ? !Width : Width < 2, Narrow || Width != 0};
}
/// An AMD64 loop, jrcxz or jecxz that counts in ecx, behind its prefix.
constexpr bool isSpanOpCount32(unsigned Op) {
  return (Op >= SpanOpLoop + 4 && Op < SpanOpLoopDead) ||
         Op >= SpanOpLoopDead + 2;
}
/// The type of the field of a span of \p Kind, SpanData or more, on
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
  return AMD64 && Kind == SpanData + 2   ? IMAGE_REL_AMD64_SSPAN32
         : AMD64 && Kind >= SpanData + 6 ? Bytes[Kind - SpanData - 6]
                                         : Types[Kind - SpanData];
}
/// The kind of the span that states a field of \p Type, or 0 where none
/// does.
constexpr unsigned getSpanKind(uint16_t Machine, uint16_t Type) {
  for (unsigned Kind = SpanData; Kind != SpanAddend32; ++Kind)
    if (getSpanType(Machine, Kind) == Type)
      return Kind;
  return 0;
}
/// The field of a span of \p Kind and \p Operand on \p Machine. ARM64's
/// kinds below SpanData are a bl, a b, an adr at 3 and a literal load at 5,
/// each counting from its instruction. A compiler's pair holds its distance
/// in its b, where its span is.
inline RelocField getSpanField(uint16_t Machine, unsigned Kind,
                               unsigned Operand) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  if (Kind == SpanAddend32)
    return RelocField::S32;
  if (Kind >= SpanData)
    return getRelocRow(Machine, getSpanType(Machine, Kind))->Field;
  SpanJump J = getSpanJump(Machine, Operand);
  if (AMD64)
    return Kind == SpanRel8 || (Kind == SpanJump32 && J.Short)
               ? RelocField::S8
               : RelocField::S32;
  if (Kind == SpanJump32)
    return J.Op >= SpanOpPair   ? RelocField::Br26
           : J.Op < SpanOpTest ? RelocField::Br19
                               : RelocField::Br14;
  return Kind == 3 ? RelocField::Adr21
         : Kind == 5 ? RelocField::Br19
                     : RelocField::Br26;
}
/// One of the linker's own entries for a field that a span states, which
/// names no symbol: a jump, or SPAN_LEB and SPAN_LEB + 1, a ULEB128 and an
/// SLEB128 of a table.
constexpr bool isSpanSite(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return Family == IMAGE_REL_LLVM_SPAN_JUMP ||
         Family == IMAGE_REL_LLVM_SPAN_LEB;
}

constexpr BranchOp getBranchOp(uint16_t Type) {
  unsigned Op = Type - getRelocFamily(Type);
  if (getRelocFamily(Type) == IMAGE_REL_LLVM_SPAN_JUMP)
    Op %= SpanOpsAMD64;
  bool IsJcc = Op >= BranchOpJcc && Op < BranchOpJcc + 16;
  return {Op == BranchOpCall, IsJcc, uint8_t(IsJcc ? Op - BranchOpJcc : 0)};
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

/// The bytes from the field's end to where a PC-relative value counts from.
constexpr unsigned getRelocK(const RelocRow &Row, uint16_t Type) {
  return isRel32Insn(Type) ? getSiteField(Type, SiteField::After) : Row.K;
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
/// adrp, which alone reads the adrp's register and writes it. An add of the
/// same address's low 12 bits makes the two one adr, and a load there of a
/// word, a doubleword or a sign-extended word one literal load, numbered as
/// Arm64AccessKind numbers the loads.
enum class FoldKind : uint8_t { Add, LoadW, LoadX, LoadSW };
constexpr FoldKind getFoldKind(uint16_t Type) {
  return FoldKind(Type - IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD);
}
/// Whether \p Type is at the adrp of such a pair, which is one site with the
/// instruction after it: that one's relocation follows the adrp's.
constexpr bool isPairSite(uint16_t Machine, uint16_t Type) {
  return Machine == IMAGE_FILE_MACHINE_ARM64 &&
         getRelocFamily(Type) == IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD;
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
/// three bits: an unsigned immediate scaled by the size, the three loads with
/// a literal form apart; or an ldp or stp's signed 7-bit one. Arm64OwnSite:
/// the instruction before is a fused read of the same pointer into its
/// register, the one before that the adrp of that register which the read
/// reads through, and nothing jumps to the read or to the site: the site
/// alone reads that adrp, as a fused add that states the same does.
enum class Arm64AccessKind : uint8_t { Scaled, LoadW, LoadX, LoadSW, Pair };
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
constexpr Arm64IndexKind getArm64IndexKind(uint16_t Type) {
  return Arm64IndexKind(Type - IMAGE_REL_LLVM_FUSED_INDEX);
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
/// states; the member's, where the row states the first of several; and a
/// jump's by its op, none where its section's spans state its width final.
inline unsigned getFormClass(uint16_t Machine, uint16_t Type) {
  const RelocRow *R = getRelocRow(Machine, Type);
  if (!R)
    return FormClass::None;
  unsigned M = Type - R->Type;
  bool Span = R->Type == IMAGE_REL_LLVM_SPAN_JUMP;
  SpanJump J = Span ? getSpanJump(Machine, M) : SpanJump{uint8_t(M), true, false};
  switch (R->Form) {
  case FormClass::Uleb:
  case FormClass::PairAdd:
    return R->Form + M;
  case FormClass::IndexAdd: {
    // By Arm64IndexKind.
    constexpr uint8_t ByKind[] = {
        FormClass::IndexAdd, FormClass::Index1,    FormClass::Index2,
        FormClass::Index4,   FormClass::Index8,    FormClass::Index16,
        FormClass::Use,      FormClass::IndexLoad, FormClass::IndexReg,
        FormClass::IndexLoad};
    return ByKind[M];
  }
  case FormClass::Jump:
    return getJumpOver(Type) ? FormClass::JumpOver : FormClass::Jump;
  case FormClass::Span19:
    return !J.Stated                          ? FormClass::None
           : J.Op % SpanOpPair < SpanOpTest ? FormClass::Span19
                                            : FormClass::Span14;
  case FormClass::Jmp:
    return !J.Stated                  ? FormClass::None
           : J.Op == BranchOpJmp      ? FormClass::Jmp
           : J.Op < SpanOpJccOverJmp ? FormClass::Jcc
           : J.Op < SpanOpLoop       ? FormClass::Over
           : J.Op < SpanOpLoopDead
               ? FormClass::Loop
               : FormClass::Dec64 + (J.Op - SpanOpLoopDead);
  default:
    return R->Form;
  }
}

/// The bytes of a site's instructions before its field, and from the field,
/// or from a marker, to their end; and the fewest and the most bytes the site
/// takes in any link, whatever mode the linker gives it.
struct SiteExtent {
  uint8_t Before = 0, After = 0, Shortest = 0, Longest = 0;
};

/// The extent of the site of \p Type on \p Machine whose SymbolTableIndex is
/// \p Index. Four come back as their row has them: a native REL32, REL32_1 to
/// _5 or ADDR32 in code and a TPOFF32, which begin at no stated byte; ALIGN,
/// whose padding its index gives; a ULEB or SLEB span, as assembled. Where
/// the number does not fix the form the linker writes, Shortest and Longest
/// bound it: an access's, an index's and a record word's direct form, a
/// thread-local base's least form and a load's zero.
inline SiteExtent getSiteExtent(uint16_t Machine, uint16_t Type,
                                uint32_t Index = 0) {
  const RelocRow *R = getRelocRow(Machine, Type);
  if (!R)
    return {};
  SiteExtent E{R->Before, R->After, uint8_t(R->Before + R->After),
               uint8_t(R->Before + R->After)};
  if (Machine != IMAGE_FILE_MACHINE_AMD64) {
    // An ARM64 site that its row lets the linker resize goes whole where it
    // is one instruction, and leaves one where it is more.
    if (R->has(RelocFlag::Resizes))
      E.Shortest = E.After > 4 ? 4 : 0;
    // An ARM64 branch of a short reach is one instruction, or the opposite
    // branch over a b, which a compiler's pair is in its object: its span is
    // at the b.
    if (getRelocFamily(Type) == IMAGE_REL_LLVM_SPAN_JUMP) {
      E.Before = getSpanJump(Machine, Type - IMAGE_REL_LLVM_SPAN_JUMP).Op >=
                         SpanOpPair
                     ? 4
                     : 0;
      E.Shortest = 4;
      E.Longest = 8;
    }
    return E;
  }
  if (getRelocFamily(Type) != IMAGE_REL_LLVM_ADDR32_REG)
    E.Before += getSiteField(Type, SiteField::Rex2);
  unsigned Shortest = ~0u, Longest = 0;
  switch (getRelocFamily(Type)) {
  // The prefixes before a jump's opcode, behind the jcc that jumps over
  // it. A tail jump at its section's end may go, and one with its jcc is at
  // the least a jcc.
  case IMAGE_REL_LLVM_MEM_JUMP:
  case IMAGE_REL_LLVM_MEM_JUMP_TAIL:
    E.Before += ((Type - getRelocFamily(Type)) & 3) +
                (getJumpOver(Type) ? 2 : 0);
    Shortest = getRelocFamily(Type) == IMAGE_REL_LLVM_MEM_JUMP ||
                       getJumpOver(Type)
                   ? 2
                   : 0;
    break;
  // 66 for 16 bits, then the prefix its register needs.
  case IMAGE_REL_LLVM_LEA_NARROW:
    E.Before += getSiteField(Type, SiteField::Narrow16) +
                getSiteField(Type, SiteField::Prefix);
    break;
  // A call through r8 to r11 has a REX prefix; the two may be one call.
  case IMAGE_REL_LLVM_MEM_LOAD_CALL:
    E.After += getSiteField(Type, SiteField::High);
    Shortest = 5;
    break;
  case IMAGE_REL_LLVM_BRANCH32:
  case IMAGE_REL_LLVM_JUMP32:
    E.Before += getBranchOp(Type).IsJcc;
    if (getRelocFamily(Type) == IMAGE_REL_LLVM_JUMP32)
      Shortest = 2;
    break;
  case IMAGE_REL_LLVM_JUMP8:
    Longest = 5 + getBranchOp(Type).IsJcc;
    break;
  // The opcode, of two bytes for a long jcc, behind the prefix of a count
  // in ecx or the two bytes of the jcc that a jmp is one jump with. An
  // instruction with a one-byte distance only is, out of reach, the dec or
  // the test of its count and a jcc, or itself, a jmp rel8 and a jmp rel32.
  case IMAGE_REL_LLVM_SPAN_JUMP: {
    SpanJump J = getSpanJump(Machine, Type - IMAGE_REL_LLVM_SPAN_JUMP);
    bool Over = J.Op >= SpanOpJccOverJmp && J.Op < BranchOpCall;
    E.Before = 1 + (!J.Short && getBranchOp(Type).IsJcc) +
               isSpanOpCount32(J.Op) + 2 * Over;
    E.After = J.Short ? 1 : 4;
    if (J.Op >= SpanOpLoop) {
      Longest = J.Op >= SpanOpLoopDead && isSpanOpCount32(J.Op)
                    ? 8
                    : 9 + isSpanOpCount32(J.Op);
    } else {
      Shortest = 2;
      Longest = J.Op == BranchOpJmp ? 5 : 6;
    }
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
    Shortest = 0;
    break;
  // A record word's value is a mov of an immediate.
  case IMAGE_REL_LLVM_FUSED_WORD:
    E.After = getSiteField(Type, SiteField::Length);
    Longest = 7;
    break;
  // An access relative to rip drops a SIB byte and a REX or REX2 prefix
  // where it may, and has a 32-bit displacement; an index may also gain a
  // SIB byte, a REX prefix and a displacement byte.
  case IMAGE_REL_LLVM_FUSED_ACCESS:
    E.After = getSiteField(Type, SiteField::Length);
    Shortest = E.After > 3 ? E.After - 3 : 0;
    Longest = E.After + 4;
    break;
  case IMAGE_REL_LLVM_FUSED_INDEX:
    E.After = getSiteField(Type, SiteField::Length);
    Shortest = 0;
    Longest = E.After + 6;
    break;
  case IMAGE_REL_LLVM_TLS_BASE:
    E.After += getTlsBaseSite(Machine, Index).Long;
    Shortest = 0;
    break;
  case IMAGE_REL_LLVM_FUSED_READ:
  case IMAGE_REL_LLVM_FUSED_TEST:
  case IMAGE_REL_LLVM_FUSED_TEST_P1:
  case IMAGE_REL_LLVM_FUSED_COMPARE:
  case IMAGE_REL_LLVM_BRANCH_TAIL:
    Shortest = 0;
    break;
  case IMAGE_REL_LLVM_MEM_CALL:
    Shortest = 5;
    break;
  // xor of the register, where the flags are dead and the pointer zero.
  case IMAGE_REL_LLVM_MEM_LOAD:
    Shortest = 2;
    break;
  // The call of what the instruction after it waits for.
  case IMAGE_REL_LLVM_INSERT:
    Longest = 5;
    break;
  default:
    break;
  }
  unsigned Size = E.Before + E.After;
  E.Shortest = Shortest < Size ? Shortest : Size;
  E.Longest = Longest > Size ? Longest : Size;
  return E;
}

/// A bit of an AMD64 MEM_LOAD or FUSED_READ field, which holds no addend: the
/// flags are dead at the load, so the linker may write a zero there with an
/// instruction that changes them, or run such code before it.
enum : uint32_t { LoadFlagsDead = 0x20 };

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


/// What a FUSED_INDEX does in an owned-model record chain where its word is
/// no record offset: load the place, form the base, load the wide word,
/// rotate, decode with the key, test the form, select the base; Second is a
/// second marker of one pointer at an instruction.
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

/// SiteFactIndex beside its word and SiteFactViaFirst: bits 5-6 refine the
/// step (1 second step of a value, 2 select, 3 second marker); on ARM64 bits
/// 7 and 8 say a select writes its first or its second arm's register.
enum : uint64_t {
  SiteFactIndexStepShift = 5,
  SiteFactIndexFirstArm = 128,
  SiteFactIndexSecondArm = 256,
};
struct IndexSite {
  /// The record's word, 0, 8 or 12, or with a step what the register holds.
  uint8_t Word;
  bool ViaFirst;
  ChainStep Step;
  bool FirstArm, SecondArm;
};
constexpr IndexSite getIndexSite(uint64_t Fact) {
  unsigned Word = Fact & 15, Refine = Fact >> SiteFactIndexStepShift & 3;
  ChainStep Step = Word > SiteFactIndexForm ? ChainStep::None
                   : Refine == 3            ? ChainStep::Second
                   : Word == 0 ? (Refine ? ChainStep::Form : ChainStep::Place)
                   : Word == SiteFactIndexPlace
                       ? (Refine ? ChainStep::Wide : ChainStep::Base)
                   : Refine == 2               ? ChainStep::Select
                   : Word == SiteFactIndexBase ? ChainStep::Wide
                   : Word == SiteFactIndexForm ? ChainStep::Form
                   : Refine                    ? ChainStep::Decode
                                               : ChainStep::Rotate;
  return {uint8_t(Word),
          bool(Fact & SiteFactViaFirst),
          Step,
          bool(Fact & SiteFactIndexFirstArm),
          bool(Fact & SiteFactIndexSecondArm)};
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

} // namespace COFF
} // namespace llvm

#endif // LLVM_BINARYFORMAT_COFFSITES_H
