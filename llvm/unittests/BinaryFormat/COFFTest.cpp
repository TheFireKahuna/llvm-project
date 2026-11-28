//===- COFFTest.cpp - COFF relocation rows and fields ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/Support/Endian.h"
#include "gtest/gtest.h"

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
  // REL32_INSN states its K in its low bits.
  const RelocRow *I =
      getRelocRow(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_REL32_INSN | 0x31);
  ASSERT_TRUE(I);
  EXPECT_EQ(I->Expr, RelocExpr::PCEnd);
  EXPECT_FALSE(
      getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_REL32_INSN | 0x31));
}

TEST(COFFRelocTest, NamesAndMarkers) {
  EXPECT_EQ(getLLVMRelocName(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_LOGIMM),
            "IMAGE_REL_LLVM_LOGIMM");
  EXPECT_EQ(getLLVMRelocName(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_LOGIMM),
            "");
  EXPECT_EQ(getLLVMRelocType(IMAGE_FILE_MACHINE_AMD64, "IMAGE_REL_LLVM_ALIGN"),
            IMAGE_REL_LLVM_ALIGN);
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

// A counted type is four numbers, each with its own name and the prefix bytes
// before its opcode: a load has REX.W at the least, REX2 one byte more; a
// jump through a pointer may have none. Only AMD64 counts them.
TEST(COFFRelocTest, CountedTypes) {
  const RelocRow *Load =
      getRelocRow(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_MEM_LOAD);
  const RelocRow *Rex2 =
      getRelocRow(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_MEM_LOAD_P1);
  ASSERT_TRUE(Load && Rex2);
  EXPECT_EQ(Load->Prefixes, 1);
  EXPECT_EQ(Rex2->Prefixes, 2);
  EXPECT_STREQ(Rex2->Name, "IMAGE_REL_LLVM_MEM_LOAD_P1");
  EXPECT_EQ(Rex2->Flags, Load->Flags);
  const RelocRow *Jump =
      getRelocRow(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_MEM_JUMP_TAIL_P3);
  ASSERT_TRUE(Jump);
  EXPECT_EQ(Jump->Prefixes, 3);
  EXPECT_EQ(getCountedForm(IMAGE_REL_LLVM_MEM_JUMP_TAIL_P3),
            IMAGE_REL_LLVM_MEM_JUMP_TAIL);
  EXPECT_EQ(getCountedForm(IMAGE_REL_LLVM_LEA_NARROW),
            IMAGE_REL_LLVM_LEA_NARROW);
  EXPECT_EQ(getLLVMRelocType(IMAGE_FILE_MACHINE_AMD64,
                             "IMAGE_REL_LLVM_FUSED_READ_P1"),
            IMAGE_REL_LLVM_FUSED_READ_P1);
  EXPECT_TRUE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_FUSED_READ));
  EXPECT_FALSE(
      getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_FUSED_READ_P1));
}

} // namespace
