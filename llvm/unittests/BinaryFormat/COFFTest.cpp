//===- COFFTest.cpp - COFF relocation rows and fields ---------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/BinaryFormat/COFFX86Sites.h"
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
// before its opcode: a jump through a pointer may have none. Only AMD64
// counts them.
TEST(COFFRelocTest, CountedTypes) {
  const RelocRow *Jump =
      getRelocRow(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_MEM_JUMP_TAIL_P3);
  ASSERT_TRUE(Jump);
  EXPECT_EQ(Jump->Prefixes, 3);
  EXPECT_STREQ(Jump->Name, "IMAGE_REL_LLVM_MEM_JUMP_TAIL_P3");
  EXPECT_EQ(getCountedForm(IMAGE_REL_LLVM_MEM_JUMP_TAIL_P3),
            IMAGE_REL_LLVM_MEM_JUMP_TAIL);
  EXPECT_EQ(getCountedForm(IMAGE_REL_LLVM_LEA_NARROW),
            IMAGE_REL_LLVM_LEA_NARROW);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64,
                          IMAGE_REL_LLVM_MEM_JUMP_TAIL_P3)
                .Before,
            5);
  EXPECT_FALSE(
      getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_MEM_JUMP_TAIL_P3));
}

// A family is one type of many numbers: each has the family's row and name,
// and the number less the family's first states operands of the site.
TEST(COFFRelocTest, Families) {
  uint16_t Load = IMAGE_REL_LLVM_MEM_LOAD + (SiteRex2 | 17);
  const RelocRow *Row = getRelocRow(IMAGE_FILE_MACHINE_AMD64, Load);
  ASSERT_TRUE(Row);
  EXPECT_EQ(Row->Type, IMAGE_REL_LLVM_MEM_LOAD);
  EXPECT_EQ(Row->Site, RelocSite::Load);
  EXPECT_EQ(getRelocFamily(Load), IMAGE_REL_LLVM_MEM_LOAD);
  EXPECT_EQ(getLLVMRelocName(IMAGE_FILE_MACHINE_AMD64, Load),
            "IMAGE_REL_LLVM_MEM_LOAD");
  EXPECT_EQ(getSiteReg(Load), 17u);
  EXPECT_TRUE(isSiteRex2(Load));
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Load).Before, 4);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Load).After, 4);
  // A number past a family's last is no type, and ARM64 has the families
  // its rows name.
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_AMD64,
                           IMAGE_REL_LLVM_MEM_LOAD_CALL + 16));
  EXPECT_FALSE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_MEM_LOAD));
  EXPECT_TRUE(getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_FUSED_READ));
  EXPECT_FALSE(
      getRelocRow(IMAGE_FILE_MACHINE_ARM64, IMAGE_REL_LLVM_FUSED_READ + 1));
  // The call through one of r8 to r11 is a byte longer.
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64,
                          IMAGE_REL_LLVM_MEM_LOAD_CALL + 9)
                .After,
            7);
  // A lea's number may say that the flags are dead after it.
  uint16_t Lea = IMAGE_REL_LLVM_LEA + (SiteFlagsDead | 3);
  EXPECT_TRUE(isSiteFlagsDead(Lea));
  EXPECT_FALSE(isSiteRex2(Lea));
  EXPECT_EQ(getSiteReg(Lea), 3u);
  EXPECT_TRUE(relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, Lea));
  EXPECT_FALSE(
      relocationMayResizeCode(IMAGE_FILE_MACHINE_AMD64, IMAGE_REL_LLVM_LEA));
  // A jump states whether it is a jmp, a jcc and of which condition, or a
  // call.
  BranchOp Jne = getBranchOp(IMAGE_REL_LLVM_JUMP32 + BranchOpJcc + 5);
  EXPECT_TRUE(Jne.IsJcc);
  EXPECT_EQ(Jne.Cond, 5);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64,
                          IMAGE_REL_LLVM_JUMP32 + BranchOpJcc + 5)
                .Before,
            2);
  EXPECT_TRUE(getBranchOp(IMAGE_REL_LLVM_BRANCH32 + BranchOpCall).IsCall);
  EXPECT_FALSE(getBranchOp(IMAGE_REL_LLVM_JUMP8).IsJcc);
  // REL32_INSN: the bytes before and after, the read and the stack pointer.
  uint16_t Insn = makeRel32Insn(4, 4, getRel32ReadCode(16), true);
  Rel32Insn R = getRel32Insn(Insn);
  EXPECT_EQ(R.Before, 4);
  EXPECT_EQ(R.After, 4);
  EXPECT_TRUE(R.Reads);
  EXPECT_EQ(R.Width, 16);
  EXPECT_TRUE(R.Stack);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Insn).After, 8);
  EXPECT_FALSE(getRel32Insn(makeRel32Insn(2, 0, 0, false)).Reads);
  R = getRel32Insn(makeRel32Insn(2, 0, getRel32ReadCode(0), false));
  EXPECT_TRUE(R.Reads);
  EXPECT_EQ(R.Width, 0);
  R = getRel32Insn(makeRel32Insn(2, 0, getRel32ReadCode(10), false));
  EXPECT_EQ(R.Width, 10);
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
  FusedWord Word =
      getFusedWord(IMAGE_FILE_MACHINE_AMD64,
                   makeFusedWord(IMAGE_FILE_MACHINE_AMD64, 12, true, 9, 4));
  EXPECT_EQ(Word.Word, 12);
  EXPECT_TRUE(Word.Indexed);
  EXPECT_EQ(Word.Dest, 9);
  EXPECT_EQ(Word.Length, 4);
  Word = getFusedWord(IMAGE_FILE_MACHINE_ARM64,
                      makeFusedWord(IMAGE_FILE_MACHINE_ARM64, 8, true));
  EXPECT_EQ(Word.Word, 8);
  EXPECT_TRUE(Word.Indexed);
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

// What a fused index's fact states of a record chain.
TEST(COFFRelocTest, IndexFacts) {
  EXPECT_EQ(getIndexSite(0).Step, ChainStep::Place);
  EXPECT_EQ(getIndexSite(0 | 1 << SiteFactIndexStepShift).Step,
            ChainStep::Form);
  EXPECT_EQ(getIndexSite(SiteFactIndexPlace).Step, ChainStep::Base);
  EXPECT_EQ(getIndexSite(SiteFactIndexBase | 2 << SiteFactIndexStepShift).Step,
            ChainStep::Select);
  EXPECT_EQ(getIndexSite(SiteFactIndexWide).Step, ChainStep::Rotate);
  EXPECT_EQ(getIndexSite(SiteFactIndexKey | 1 << SiteFactIndexStepShift).Step,
            ChainStep::Decode);
  EXPECT_EQ(getIndexSite(SiteFactIndexWide | 3 << SiteFactIndexStepShift).Step,
            ChainStep::Second);
  IndexSite Offset = getIndexSite(8 | SiteFactViaFirst | SiteFactIndexKeptSIB);
  EXPECT_EQ(Offset.Step, ChainStep::None);
  EXPECT_EQ(Offset.Word, 8);
  EXPECT_TRUE(Offset.ViaFirst);
  EXPECT_TRUE(Offset.KeptSIB);
  ThreadPointerSite T = getThreadPointerSite(makeThreadPointerSite(
      {14, ThreadPointerSite::AddRex, ThreadPointerSite::DropDisp}));
  EXPECT_EQ(T.Reg, 14);
  EXPECT_EQ(T.Prefix, ThreadPointerSite::AddRex);
  EXPECT_EQ(T.Disp, ThreadPointerSite::DropDisp);
}

// Describes the instruction of Length bytes whose ModRM byte is at ModRM.
static X86MemSite makeSite(unsigned Length, unsigned Legacy,
                           X86MemSite::PrefixKind Prefix, unsigned ModRM,
                           bool HasSIB, unsigned DispBytes,
                           X86MemSite::FormKind Form) {
  X86MemSite S;
  S.HasMemory = true;
  S.Length = Length;
  S.Legacy = Legacy;
  S.Prefix = Prefix;
  S.ModRM = ModRM;
  S.OpcodeBytes = ModRM - Legacy - S.getPrefixBytes();
  S.HasSIB = HasSIB;
  S.DispBytes = DispBytes;
  S.Tail = Length - ModRM - 1 - HasSIB - DispBytes;
  S.Form = Form;
  // The number states it and gives it back.
  X86MemSite Back =
      getX86MemSite(makeX86MemSite(IMAGE_REL_LLVM_FUSED_ACCESS, S));
  EXPECT_EQ(Back.Length, S.Length);
  EXPECT_EQ(Back.ModRM, S.ModRM);
  EXPECT_EQ(Back.Prefix, S.Prefix);
  EXPECT_EQ(Back.Form, S.Form);
  return Back;
}

// The rewrites of an instruction that reads memory through a register, from
// what its marker's number states.
TEST(COFFRelocTest, X86MemSites) {
  uint8_t Out[MaxX86SiteSize];
  unsigned Field = 0;
  auto Is = [&](unsigned Size, std::initializer_list<uint8_t> Want) {
    return Size == Want.size() && std::equal(Want.begin(), Want.end(), Out);
  };
  // mov (%r9), %eax: the REX byte that only named the base goes.
  const uint8_t Mov[] = {0x41, 0x8b, 0x01};
  X86MemSite S =
      makeSite(3, 0, X86MemSite::Rex, 2, false, 0, X86MemSite::Shorter);
  EXPECT_TRUE(
      Is(writeX86RipForm(S, Mov, Out, Field), {0x8b, 0x05, 0, 0, 0, 0}));
  EXPECT_EQ(Field, 2u);
  EXPECT_EQ(getX86RipFormSize(S), 6u);
  // mov 8(%r9), %rax: the byte stays for its W bit.
  const uint8_t MovQ[] = {0x49, 0x8b, 0x41, 0x08};
  S = makeSite(4, 0, X86MemSite::Rex, 2, false, 1, X86MemSite::Same);
  EXPECT_TRUE(
      Is(writeX86RipForm(S, MovQ, Out, Field), {0x48, 0x8b, 0x05, 0, 0, 0, 0}));
  EXPECT_EQ(readX86MemDisp(S, MovQ), 8);
  // mov (%r9d), %edx: the address-size prefix stays.
  const uint8_t Mov32[] = {0x67, 0x41, 0x8b, 0x11};
  S = makeSite(4, 1, X86MemSite::Rex, 3, false, 0, X86MemSite::Shorter);
  EXPECT_TRUE(Is(writeX86RipForm(S, Mov32, Out, Field),
                 {0x67, 0x8b, 0x15, 0, 0, 0, 0}));
  EXPECT_EQ(Field, 3u);
  // vmovsd (%r9), %xmm0: three VEX bytes become two.
  const uint8_t Vex[] = {0xc4, 0xc1, 0x7b, 0x10, 0x01};
  S = makeSite(5, 0, X86MemSite::Vex3, 4, false, 0, X86MemSite::Shorter);
  EXPECT_TRUE(Is(writeX86RipForm(S, Vex, Out, Field),
                 {0xc5, 0xfb, 0x10, 0x05, 0, 0, 0, 0}));
  // cmpl $5, 4(%rax): the immediate follows the displacement.
  const uint8_t Cmp[] = {0x83, 0x78, 0x04, 0x05};
  S = makeSite(4, 0, X86MemSite::NoPrefix, 1, false, 1, X86MemSite::Same);
  EXPECT_TRUE(
      Is(writeX86RipForm(S, Cmp, Out, Field), {0x83, 0x3d, 0, 0, 0, 0, 0x05}));
  // A type that states no form gives none.
  S.Form = X86MemSite::NoForm;
  EXPECT_EQ(writeX86RipForm(S, Cmp, Out, Field), 0u);
  // mov (%rax,%r9), %rax, keeping the second register as the base.
  const uint8_t Index[] = {0x4a, 0x8b, 0x04, 0x08};
  S = makeSite(4, 0, X86MemSite::Rex, 2, true, 0, X86MemSite::Same);
  EXPECT_TRUE(Is(writeX86BaseForm(S, Index, false, false, Out, Field),
                 {0x49, 0x8b, 0x81, 0, 0, 0, 0}));
  EXPECT_EQ(Field, 3u);
  // mov (%rax,%rcx), %eax with r14 in the place of the first register.
  const uint8_t Plain[] = {0x8b, 0x04, 0x08};
  S = makeSite(3, 0, X86MemSite::NoPrefix, 1, true, 0, X86MemSite::Same);
  ThreadPointerSite T{14, ThreadPointerSite::AddRex,
                      ThreadPointerSite::SameDisp};
  EXPECT_TRUE(
      Is(writeX86OntoForm(S, Plain, true, T, Out), {0x41, 0x8b, 0x04, 0x0e}));
  EXPECT_EQ(getX86OntoFormSize(S, T), 4u);
  // An instruction with no memory operand states its length.
  X86MemSite Reg;
  Reg.Length = 4;
  uint16_t Type = makeX86MemSite(IMAGE_REL_LLVM_FUSED_INDEX, Reg);
  EXPECT_FALSE(getX86MemSite(Type).HasMemory);
  EXPECT_EQ(getSiteExtent(IMAGE_FILE_MACHINE_AMD64, Type).After, 4);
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
