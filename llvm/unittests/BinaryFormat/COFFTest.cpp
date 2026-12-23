//===- COFFTest.cpp - COFF relocation rows and fields ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/Support/Endian.h"
#include "gtest/gtest.h"
#include <algorithm>

using namespace llvm;
using namespace llvm::COFF;
using support::endian::read32le;
using support::endian::write32le;

namespace {

TEST(COFFRelocTest, RowsByMachine) {
  // 0x10 is an AMD64 span and an ARM64 branch.
  const RelocRow *A = getRelocRow(IMAGE_FILE_MACHINE_AMD64, 0x10);
  const RelocRow *B = getRelocRow(IMAGE_FILE_MACHINE_ARM64, 0x10);
  ASSERT_TRUE(A && B);
  EXPECT_STREQ(A->Name, "IMAGE_REL_AMD64_SSPAN32");
  EXPECT_EQ(A->Field, RelocField::S32);
  EXPECT_STREQ(B->Name, "IMAGE_REL_ARM64_BRANCH14");
  EXPECT_EQ(B->Field, RelocField::Br14);
  // An LLVM type is a row only on the machines that have it.
  EXPECT_TRUE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_SSPAN32));
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_SSPAN32));
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_POWERPC, 1));
  const RelocRow *Mov =
      getRelocRow(IMAGE_FILE_MACHINE_ARMNT, IMAGE_REL_ARM_MOV32T);
  ASSERT_TRUE(Mov);
  EXPECT_STREQ(Mov->Name, "IMAGE_REL_ARM_MOV32T");
  // REL32_INSN states its K in its number.
  uint16_t Insn = makeRel32Insn(3, 1, getRel32ReadCode(8), false);
  const RelocRow *I = getRelocRow(IMAGE_FILE_MACHINE_AMD64, Insn);
  ASSERT_TRUE(I);
  EXPECT_EQ(I->Expr, RelocExpr::PCEnd);
  EXPECT_EQ(getRelocK(*I, Insn), 1u);
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, Insn));
}

TEST(COFFRelocTest, NamesAndMarkers) {
  EXPECT_EQ(getLLVMRelocName(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_LOGIMM),
            "IMAGE_REL_LLVM_LOGIMM");
  EXPECT_EQ(getLLVMRelocName(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_LOGIMM),
            "");
  EXPECT_EQ(
      getLLVMRelocType(IMAGE_FILE_MACHINE_AMD64, "IMAGE_REL_LLVM_TLS_BASE"),
      IMAGE_REL_LLVM_TLS_BASE);
  EXPECT_EQ(getLLVMRelocType(IMAGE_FILE_MACHINE_AMD64, "IMAGE_REL_AMD64_REL32"),
            0);
  // A marker is one number on every machine, which its row gives its use.
  for (uint16_t Machine : {IMAGE_FILE_MACHINE_AMD64, IMAGE_FILE_MACHINE_ARM64})
    for (FusedUse Use : {FusedUse::Add, FusedUse::Access, FusedUse::Index,
                         FusedUse::Test})
      EXPECT_EQ(getFusedMarkerUse(Machine, getFusedMarker(Use)), Use);
  // An AMD64 FUSED_COMPARE is the field of a compare, not a marker.
  EXPECT_EQ(getFusedMarkerUse(IMAGE_FILE_MACHINE_AMD64,
                              IMAGE_REL_LLVM_FUSED_COMPARE),
            FusedUse::None);
  // AMD64's add marker holds its lea in its index; ARM64's names the pointer.
  EXPECT_TRUE(relocationNamesNoSymbol(IMAGE_FILE_MACHINE_AMD64,
                                      IMAGE_REL_LLVM_FUSED_ADD));
  EXPECT_FALSE(relocationNamesNoSymbol(IMAGE_FILE_MACHINE_ARM64,
                                       IMAGE_REL_LLVM_FUSED_ADD));
  EXPECT_FALSE(relocationNamesNoSymbol(IMAGE_FILE_MACHINE_AMD64,
                                       IMAGE_REL_LLVM_FUSED_ACCESS));
}

// Writes V into a field of form F inside Insn and reads it back.
static int64_t roundTrip(RelocField F, uint32_t &Insn, int64_t V) {
  uint8_t Buf[8] = {};
  write32le(Buf, Insn);
  writeRelocField(F, Buf, V);
  Insn = read32le(Buf);
  return readRelocField(F, Buf);
}

TEST(COFFRelocTest, InstructionFields) {
  bool Aligned;
  // bl: the distance in words, the opcode kept.
  uint32_t Bl = 0x94000000;
  EXPECT_EQ(roundTrip(RelocField::Br26, Bl, -8), -8);
  EXPECT_EQ(Bl, 0x97fffffeu);
  EXPECT_TRUE(relocFieldFits(RelocField::Br26, (1 << 27) - 4, {}, Aligned));
  EXPECT_FALSE(relocFieldFits(RelocField::Br26, 1 << 27, {}, Aligned));
  EXPECT_TRUE(relocFieldFits(RelocField::Br26, 2, {}, Aligned));
  EXPECT_FALSE(Aligned);
  // b.eq and tbz keep their condition and register.
  uint32_t Bcc = 0x54000000;
  EXPECT_EQ(roundTrip(RelocField::Br19, Bcc, 4096), 4096);
  EXPECT_EQ(Bcc & 0xff00001f, 0x54000000u);
  uint32_t Tbz = 0x36000003;
  EXPECT_EQ(roundTrip(RelocField::Br14, Tbz, -32768), -32768);
  EXPECT_FALSE(relocFieldFits(RelocField::Br14, 32768, {}, Aligned));
  // adrp's split immediate.
  uint32_t Adrp = 0x90000010;
  EXPECT_EQ(roundTrip(RelocField::Adr21, Adrp, -3), -3);
  EXPECT_EQ(Adrp & 0x9f00001f, 0x90000010u);
  // ldr x0's offset counts doublewords; ldr q0's counts 16 bytes.
  uint32_t LdrX = 0xf9400000;
  EXPECT_EQ(roundTrip(RelocField::Imm12Ldr, LdrX, 0x7f8), 0x7f8);
  EXPECT_EQ((LdrX >> 10) & 0xfff, 0xffu);
  uint8_t LdrQ[4];
  write32le(LdrQ, 0x3dc00000);
  EXPECT_TRUE(relocFieldFits(RelocField::Imm12Ldr, 0xff0, LdrQ, Aligned));
  EXPECT_TRUE(Aligned);
  EXPECT_TRUE(relocFieldFits(RelocField::Imm12Ldr, 0x8, LdrQ, Aligned));
  EXPECT_FALSE(Aligned);
  // add's immediate and movk's.
  uint32_t Add = 0x91000000;
  EXPECT_EQ(roundTrip(RelocField::Imm12, Add, 0xabc), 0xabc);
  EXPECT_FALSE(relocFieldFits(RelocField::Imm12, 0x1000, {}, Aligned));
  uint32_t Movk = 0xf2a00000;
  EXPECT_EQ(roundTrip(RelocField::Movw16, Movk, 0xbeef), 0xbeef);
  // and x0, x0, #0xff: a bitmask immediate, which states no addend.
  uint8_t And[4];
  write32le(And, 0x92400000);
  EXPECT_TRUE(relocFieldFits(RelocField::LogImm, 0xff, And, Aligned));
  EXPECT_FALSE(relocFieldFits(RelocField::LogImm, 0, And, Aligned));
  writeRelocField(RelocField::LogImm, And, 0xff);
  EXPECT_EQ(read32le(And), 0x92401c00u);
  EXPECT_EQ(readRelocField(RelocField::LogImm, And), 0);
}

TEST(COFFRelocTest, DataFields) {
  bool Aligned;
  uint8_t B[8] = {0xff, 0xee, 0xdd, 0xcc, 0xbb, 0xaa, 0x99, 0x88};
  EXPECT_EQ(readRelocField(RelocField::S8, B), -1);
  EXPECT_EQ(readRelocField(RelocField::U8, B), 0xff);
  EXPECT_EQ(readRelocField(RelocField::S16, B), int16_t(0xeeff));
  EXPECT_EQ(readRelocField(RelocField::S32, B), int32_t(0xccddeeff));
  EXPECT_EQ(readRelocField(RelocField::S64, B), int64_t(0x8899aabbccddeeff));
  EXPECT_FALSE(relocFieldFits(RelocField::U16, -1, {}, Aligned));
  EXPECT_TRUE(relocFieldFits(RelocField::S16, -32768, {}, Aligned));
  // A word-scaled span counts instructions, in the low 18 bits of an unwind
  // record's word.
  uint32_t Word = 0xfffc0000;
  EXPECT_EQ(roundTrip(RelocField::Words18, Word, 0x40000), 0x40000);
  EXPECT_EQ(Word, 0xfffd0000u);
  EXPECT_FALSE(relocFieldFits(RelocField::Words18, 1 << 20, {}, Aligned));
  // A version-2 epilogue offset: the low byte, then the second byte's top
  // four bits, keeping its low four.
  uint8_t Epi[2] = {0, 0x0a};
  writeRelocField(RelocField::Epilog, Epi, 0xfed);
  EXPECT_EQ(Epi[0], 0xed);
  EXPECT_EQ(Epi[1], 0xfa);
  EXPECT_EQ(readRelocField(RelocField::Epilog, Epi), 0xfed);
  EXPECT_FALSE(relocFieldFits(RelocField::Epilog, 0x1000, {}, Aligned));
  // A LEB128 keeps its assembled length.
  uint8_t Leb[3] = {0x80, 0x80, 0x00};
  EXPECT_TRUE(relocFieldFits(RelocField::ULEB, (1 << 21) - 1, Leb, Aligned));
  EXPECT_FALSE(relocFieldFits(RelocField::ULEB, 1 << 21, Leb, Aligned));
  writeRelocField(RelocField::SLEB, Leb, -2);
  EXPECT_EQ(readRelocField(RelocField::SLEB, Leb), -2);
  EXPECT_EQ(Leb[2] & 0x80, 0);
}

// A jump through a pointer states the prefix bytes before its opcode, of
// which it may have none. Only AMD64 has the type.
TEST(COFFRelocTest, JumpPrefixes) {
  uint16_t Jump = IMAGE_REL_LLVM_MEM_JUMP_TAIL + 3;
  ASSERT_TRUE(getRelocRow(IMAGE_FILE_MACHINE_AMD64, Jump));
  EXPECT_STREQ(getRelocRow(IMAGE_FILE_MACHINE_AMD64, Jump)->Name,
               "IMAGE_REL_LLVM_MEM_JUMP_TAIL");
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Jump).Before, 5);
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_AMD64,
                           IMAGE_REL_LLVM_MEM_JUMP_TAIL + 4));
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, Jump));
}

// The bytes a jump's number states before its field, short and long: a jmp,
// a jcc, the jcc of a pair as one jcc of the opposite condition, and a loop
// that counts in ecx, which out of reach is its dec and a jnz where the flags
// are dead and else itself over two jmps.
TEST(COFFRelocTest, JumpBytes) {
  struct {
    unsigned M;
    bool Long;
    std::vector<uint8_t> Bytes;
  } Jumps[] = {
      {makeJump(JumpShape::Jmp, 0, JumpTail), false, {0xeb}},
      {makeJump(JumpShape::Jmp, 0), true, {0xe9}},
      {makeJump(JumpShape::Flags, 5), false, {0x75}},
      {makeJump(JumpShape::Flags, 5), true, {0x0f, 0x85}},
      {makeJump(JumpShape::Flags, 5, JumpOver), false, {0x74}},
      {makeJump(JumpShape::Count, 2, JumpFlagsDead), true,
       {0x48, 0xff, 0xc9, 0x0f, 0x85}},
      {makeJump(JumpShape::Count, 4, JumpFlagsDead), true,
       {0x85, 0xc9, 0x0f, 0x84}},
      {makeJump(JumpShape::Count, 4), false, {0x67, 0xe3}},
      {makeJump(JumpShape::Count, 7), true,
       {0x67, 0xe2, 0x02, 0xeb, 0x05, 0xe9}},
  };
  for (const auto &J : Jumps) {
    uint8_t Out[8];
    unsigned N = getJumpBytes(J.M, J.Long, Out);
    EXPECT_EQ(std::vector<uint8_t>(Out, Out + N), J.Bytes) << J.M;
  }
}

// A family is one type of many numbers: each has the family's row and name,
// and the number less the family's first states operands of the site.
TEST(COFFRelocTest, Families) {
  uint16_t Load =
      withSiteField(IMAGE_REL_LLVM_MEM_LOAD, SiteField::Rex2, 1);
  const RelocRow *Row = getRelocRow(IMAGE_FILE_MACHINE_AMD64, Load);
  ASSERT_TRUE(Row);
  EXPECT_EQ(Row->Type, IMAGE_REL_LLVM_MEM_LOAD);
  EXPECT_EQ(Row->Site, RelocSite::Load);
  EXPECT_EQ(getRelocFamily(Load), IMAGE_REL_LLVM_MEM_LOAD);
  EXPECT_EQ(getLLVMRelocName(IMAGE_FILE_MACHINE_AMD64, Load),
            "IMAGE_REL_LLVM_MEM_LOAD");
  EXPECT_TRUE(getSiteField(Load, SiteField::Rex2));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Load).Before, 4);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Load).After, 4);
  // The register is read from the site: mov x(%rip), %r17 behind REX2, and
  // mov x(%rip), %r9 behind REX.
  const uint8_t R17[] = {0xd5, 0x48, 0x8b, 0x0d}, R9[] = {0x4c, 0x8b, 0x0d};
  EXPECT_EQ(getSiteReg(Load, R17), 17u);
  EXPECT_EQ(getSiteReg(IMAGE_REL_LLVM_MEM_LOAD, R9), 9u);
  // A field is set whatever it held, and a family states only its own.
  EXPECT_EQ(withSiteField(Load, SiteField::Rex2, 0), IMAGE_REL_LLVM_MEM_LOAD);
  EXPECT_EQ(withSiteField(Load, SiteField::Stack, 1), Load);
  EXPECT_EQ(getSiteField(Load, SiteField::Stack), 0u);
  // A number past a family's last is no type, and ARM64 has the families
  // its rows name.
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_AMD64,
                           IMAGE_REL_LLVM_ADDR64_REG + 4));
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_MEM_LOAD));
  EXPECT_TRUE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_FUSED_READ));
  EXPECT_FALSE(
      getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_FUSED_READ + 1));
  // The call through one of r8 to r15 is a byte longer.
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64,
                          withSiteField(IMAGE_REL_LLVM_MEM_LOAD_CALL,
                                        SiteField::High, 1))
                .After,
            7);
  // A lea's number may say that the flags are dead after it.
  uint16_t Lea = withSiteField(IMAGE_REL_LLVM_LEA, SiteField::FlagsDead, 1);
  EXPECT_TRUE(getSiteField(Lea, SiteField::FlagsDead));
  EXPECT_FALSE(getSiteField(Lea, SiteField::Rex2));
  EXPECT_TRUE(relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, Lea));
  EXPECT_FALSE(
      relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_LEA));
  // A jump states its shape and condition, and its field follows from its
  // width on AMD64 and from its shape on ARM64, a pair's being its b's.
  unsigned Jne = makeJump(JumpShape::Flags, 5);
  EXPECT_EQ(getJump(Jne).Shape, JumpShape::Flags);
  EXPECT_EQ(getJump(Jne).Cond, 5);
  EXPECT_EQ(
      getSiteExtent(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_JUMP + Jne).Before,
      2);
  EXPECT_EQ(getJumpField(IMAGE_FILE_MACHINE_AMD64, Jne | JumpShort),
            RelocField::S8);
  EXPECT_EQ(getJumpField(IMAGE_FILE_MACHINE_ARM64, makeJump(JumpShape::Bit, 1)),
            RelocField::Br14);
  EXPECT_EQ(getJumpField(IMAGE_FILE_MACHINE_ARM64,
                         makeJump(JumpShape::CmpImm, 0, JumpNoInverse)),
            RelocField::Br9);
  EXPECT_EQ(getJumpField(IMAGE_FILE_MACHINE_ARM64,
                         makeJump(JumpShape::Reg, 0, JumpOver)),
            RelocField::Br26);
  EXPECT_FALSE(
      getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_JUMP + JumpShort));
  // REL32_INSN: the bytes before and after, the read and the stack pointer.
  uint16_t Insn = makeRel32Insn(4, 4, getRel32ReadCode(16), true);
  EXPECT_EQ(getSiteField(Insn, SiteField::Before), 4u);
  EXPECT_EQ(getSiteField(Insn, SiteField::After), 4u);
  EXPECT_EQ(getRel32ReadBytes(getSiteField(Insn, SiteField::Read)), 16u);
  EXPECT_TRUE(getSiteField(Insn, SiteField::Stack));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Insn).After, 8);
  EXPECT_FALSE(
      getSiteField(makeRel32Insn(2, 0, 0, false), SiteField::Read));
  unsigned Read = getSiteField(
      makeRel32Insn(2, 0, getRel32ReadCode(0), false), SiteField::Read);
  EXPECT_TRUE(Read);
  EXPECT_EQ(getRel32ReadBytes(Read), 0u);
  EXPECT_EQ(getRel32ReadBytes(getRel32ReadCode(10)), 10u);
  // The index of a base site states its registers.
  TlsBaseSite Base = getTlsBaseSite(IMAGE_FILE_MACHINE_AMD64,
                                    makeTlsBaseIndex(3, 14, 1));
  EXPECT_EQ(Base.Base, 3);
  EXPECT_EQ(Base.ThreadPointer, 14);
  EXPECT_TRUE(Base.Long);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_TLS_BASE,
                          makeTlsBaseIndex(3, 14, 1))
                .After,
            23);
  EXPECT_EQ(getTlsBaseSite(IMAGE_FILE_MACHINE_ARM64,
                           makeTlsBaseIndex(0, 18, 9))
                .Key,
            9);
  // The load of a record's word.
  uint16_t Word = makeFusedWord(IMAGE_FILE_MACHINE_AMD64, 12, true, 9, 4);
  EXPECT_EQ(getSiteField(Word, SiteField::Word), 12u);
  EXPECT_TRUE(getSiteField(Word, SiteField::Indexed));
  EXPECT_EQ(getSiteField(Word, SiteField::Dest), 9u);
  EXPECT_EQ(getSiteField(Word, SiteField::Length), 4u);
  EXPECT_EQ(makeFusedWord(IMAGE_FILE_MACHINE_ARM64, 8, true),
            IMAGE_REL_LLVM_FUSED_WORD + 4);
  EXPECT_TRUE(getRelocRow(
      IMAGE_FILE_MACHINE_ARM64,
      makeFusedWord(IMAGE_FILE_MACHINE_ARM64, 12, true)));
  // The add of a part of an offset that the next instruction alone reads.
  EXPECT_EQ(getFoldType(IMAGE_REL_ARM64_SECREL_HIGH12A),
            IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD);
  EXPECT_EQ(getFoldType(IMAGE_REL_ARM64_SECREL_LOW12L),
            IMAGE_REL_ARM64_SECREL_LOW12L);
  EXPECT_TRUE(relocationMayResizeCode(IMAGE_FILE_MACHINE_ARM64,
                                      IMAGE_REL_LLVM_TPOFF_HIGH12A_FOLD));
  EXPECT_FALSE(relocationMayResizeCode(IMAGE_FILE_MACHINE_ARM64,
                                       IMAGE_REL_LLVM_TPOFF_HIGH12A));
}

// What a TLS_STEP's number states of a record chain, and a fused index's fact
// of a record's word.
TEST(COFFRelocTest, TlsSteps) {
  // An ARM64 select that writes its second arm's register.
  uint16_t Select = makeSite(IMAGE_REL_LLVM_TLS_STEP,
                             {{SiteField::Step, 6}, {SiteField::Arm, 2}});
  IndexSite S = getTlsStepSite(IMAGE_FILE_MACHINE_ARM64, Select);
  EXPECT_EQ(S.Step, ChainStep::Select);
  EXPECT_EQ(S.Word, SiteFactIndexWide);
  EXPECT_FALSE(S.FirstArm);
  EXPECT_TRUE(S.SecondArm);
  EXPECT_EQ(getFormClass(IMAGE_FILE_MACHINE_ARM64, Select),
            FormClass::IndexReg);
  // On AMD64 a select writes its first arm's register; the number states its
  // length.
  Select = makeSite(IMAGE_REL_LLVM_TLS_STEP,
                    {{SiteField::Step, 6}, {SiteField::Length, 4}});
  S = getTlsStepSite(IMAGE_FILE_MACHINE_AMD64, Select);
  EXPECT_TRUE(S.FirstArm);
  EXPECT_FALSE(S.SecondArm);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Select).After, 4);
  // The decode reads the wide word in its first source on AMD64 alone, and
  // ARM64's wide load has an 8-byte access's forms.
  uint16_t Decode = makeSite(IMAGE_REL_LLVM_TLS_STEP, {{SiteField::Step, 4}});
  EXPECT_TRUE(getTlsStepSite(IMAGE_FILE_MACHINE_AMD64, Decode).ViaFirst);
  EXPECT_FALSE(getTlsStepSite(IMAGE_FILE_MACHINE_ARM64, Decode).ViaFirst);
  EXPECT_EQ(
      getFormClass(IMAGE_FILE_MACHINE_ARM64,
                   makeSite(IMAGE_REL_LLVM_TLS_STEP, {{SiteField::Step, 2}})),
      FormClass::Index8);
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_AMD64,
                           IMAGE_REL_LLVM_TLS_STEP + (7 << 4)));
  IndexSite Offset = getIndexSite(8 | SiteFactViaFirst);
  EXPECT_EQ(Offset.Step, ChainStep::None);
  EXPECT_EQ(Offset.Word, 8);
  EXPECT_TRUE(Offset.ViaFirst);
  ThreadPointerSite T = getThreadPointerSite(makeThreadPointerSite({14, 300}));
  EXPECT_EQ(T.Reg, 14);
  EXPECT_EQ(T.Form, 300);
}

// A fused access's number states its length and its direct form's entry.
TEST(COFFRelocTest, X86FusedSites) {
  uint16_t Type = makeSite(IMAGE_REL_LLVM_FUSED_ACCESS,
                           {{SiteField::Length, 4}, {SiteField::Form, 3}});
  EXPECT_EQ(getSiteField(Type, SiteField::Length), 4u);
  EXPECT_EQ(getSiteField(Type, SiteField::Form), 3u);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Type).After, 4);
  Type = makeSite(IMAGE_REL_LLVM_FUSED_INDEX,
                  {{SiteField::Length, 15}, {SiteField::Form, NoSiteForm}});
  EXPECT_EQ(getSiteField(Type, SiteField::Form), NoSiteForm);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Type).After, 15);
}

// A lea of 16 or 32 bits states its width and the bytes of its prefix.
TEST(COFFRelocTest, NarrowLea) {
  // lea x(%rip), %r9w behind an operand-size prefix and REX.
  uint16_t Lea32 = makeSite(IMAGE_REL_LLVM_LEA_NARROW,
                            {{SiteField::FlagsDead, 1}}),
           Lea = makeSite(Lea32,
                          {{SiteField::Narrow16, 1}, {SiteField::Prefix, 1}});
  const uint8_t R9w[] = {0x66, 0x44, 0x8d, 0x0d}, Eax[] = {0x8d, 0x05};
  const RelocRow *Row = getRelocRow(IMAGE_FILE_MACHINE_AMD64, Lea);
  ASSERT_TRUE(Row);
  EXPECT_EQ(Row->Site, RelocSite::Address);
  EXPECT_EQ(getSiteReg(Lea, R9w), 9u);
  EXPECT_TRUE(getSiteField(Lea, SiteField::FlagsDead));
  EXPECT_FALSE(isSiteRegFree(Lea));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Lea).Before, 4);
  // lea x(%rip), %eax is two bytes before its field, and behind REX2 four.
  EXPECT_EQ(getSiteReg(IMAGE_REL_LLVM_LEA_NARROW, Eax), 0u);
  EXPECT_EQ(
      getSiteExtent(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_LEA_NARROW).Before,
      2);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64,
                          withSiteField(IMAGE_REL_LLVM_LEA_NARROW,
                                        SiteField::Prefix, 2))
                .Before,
            4);
  // The flags are stated in any section. Code goes before a lea of 32 bits
  // where the linker moves its section's code, and before none of 16, which
  // leaves the rest of its register as it was.
  EXPECT_FALSE(relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, Lea));
  EXPECT_TRUE(isSiteRegFree(Lea32));
  EXPECT_TRUE(mayPutCodeBefore(Lea32, 0));
  EXPECT_FALSE(mayPutCodeBefore(Lea, 0));
  // A load states the flags in its field, which holds no addend.
  EXPECT_TRUE(mayPutCodeBefore(IMAGE_REL_LLVM_MEM_LOAD, LoadFlagsDead));
  EXPECT_FALSE(mayPutCodeBefore(IMAGE_REL_LLVM_MEM_LOAD, 0));
  EXPECT_TRUE(relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, Lea32));
  EXPECT_FALSE(relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64,
                                       IMAGE_REL_LLVM_LEA_NARROW));
}

// A 32-bit absolute address in an instruction states the instruction.
TEST(COFFRelocTest, Addr32Sites) {
  // The displacement of a memory operand, as a field relative to rip is.
  uint16_t Insn = makeRel32Insn(3, 4, getRel32ReadCode(4), false,
                                IMAGE_REL_LLVM_ADDR32_INSN);
  EXPECT_EQ(getRelocFamily(Insn), IMAGE_REL_LLVM_ADDR32_INSN);
  EXPECT_TRUE(isAbsoluteSite(Insn));
  EXPECT_FALSE(isRel32Insn(Insn));
  EXPECT_EQ(getSiteField(Insn, SiteField::Before), 3u);
  EXPECT_EQ(getSiteField(Insn, SiteField::After), 4u);
  EXPECT_EQ(getRel32ReadBytes(getSiteField(Insn, SiteField::Read)), 4u);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Insn).After, 8);
  const RelocRow *Row = getRelocRow(IMAGE_FILE_MACHINE_AMD64, Insn);
  ASSERT_TRUE(Row);
  EXPECT_EQ(Row->Expr, RelocExpr::VA);
  EXPECT_EQ(getRelocK(*Row, Insn), 0u);
  // An immediate.
  uint16_t Imm = makeSite(IMAGE_REL_LLVM_ADDR32_IMM,
                          {{SiteField::Before, 1}, {SiteField::Stack, 1}});
  EXPECT_TRUE(getSiteField(Imm, SiteField::Stack));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Imm).Before, 1);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Imm).After, 4);
  // mov $x, %ecx states its register, that it writes all of it, and the
  // byte before its field; its load form is a SiteForm.
  uint16_t Mov = makeSite(IMAGE_REL_LLVM_ADDR32_REG,
                          {{SiteField::Reg, 1},
                           {SiteField::RegFree, 1},
                           {SiteField::Before, 1}});
  EXPECT_EQ(getSiteReg(Mov, {}), 1u);
  EXPECT_TRUE(isSiteRegFree(Mov));
  EXPECT_FALSE(isSiteRegFree(
      withSiteField(IMAGE_REL_LLVM_ADDR32_REG, SiteField::Before, 2)));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Mov).Before, 1);
  // It keeps its size in every section.
  uint16_t MovDead = withSiteField(Mov, SiteField::FlagsDead, 1);
  EXPECT_FALSE(relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, MovDead));
  EXPECT_FALSE(mayPutCodeBefore(MovDead, 0));
  // movabs $x, %r9, which the linker may write as a load or a lea.
  uint16_t Abs = IMAGE_REL_LLVM_ADDR64_REG,
           AbsDead = withSiteField(Abs, SiteField::FlagsDead, 1);
  const uint8_t R9[] = {0x49, 0xb9};
  EXPECT_TRUE(isAbsoluteSite(Abs));
  EXPECT_TRUE(isSiteRegFree(Abs));
  EXPECT_EQ(getSiteReg(Abs, R9), 9u);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Abs).Before, 2);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Abs).After, 8);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64,
                          withSiteField(Abs, SiteField::Rex2, 1))
                .Before,
            3);
  EXPECT_TRUE(mayPutCodeBefore(AbsDead, 0));
  EXPECT_FALSE(mayPutCodeBefore(Abs, 0));
  EXPECT_TRUE(relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, Abs));
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, Mov));
  // push $x, and movabs %eax, x: a store, of four bytes, behind no prefix;
  // that of rax has REX.W before its opcode.
  uint16_t Push = IMAGE_REL_LLVM_ADDR32_PUSH;
  EXPECT_TRUE(isAbsoluteSite(Push));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Push).Before, 1);
  uint16_t Moffs = makeSite(IMAGE_REL_LLVM_ADDR64_MOFFS,
                            {{SiteField::Width, 2}, {SiteField::Store, 1}});
  EXPECT_TRUE(isAbsoluteSite(Moffs));
  EXPECT_FALSE(getSiteField(Moffs, SiteField::FlagsDead));
  EXPECT_FALSE(
      mayPutCodeBefore(withSiteField(Moffs, SiteField::FlagsDead, 1), 0));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Moffs).Before, 1);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64,
                          withSiteField(Moffs, SiteField::Width, 3))
                .Before,
            2);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Moffs).After, 8);
}

// An ldp's offset is seven signed bits scaled by its registers' size.
TEST(COFFRelocTest, PairField) {
  bool Aligned;
  uint32_t Ldp = 0xa9400000; // ldp x0, x0, [x0]
  EXPECT_EQ(roundTrip(RelocField::Pair7, Ldp, -16), -16);
  EXPECT_EQ(Ldp, 0xa97f0000u);
  uint8_t Buf[4];
  write32le(Buf, 0xa9400000);
  EXPECT_TRUE(relocFieldFits(RelocField::Pair7, 504, Buf, Aligned));
  EXPECT_FALSE(relocFieldFits(RelocField::Pair7, 512, Buf, Aligned));
  EXPECT_TRUE(relocFieldFits(RelocField::Pair7, 4, Buf, Aligned));
  EXPECT_FALSE(Aligned);
}

} // namespace
