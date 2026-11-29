//===-- AArch64WinCOFFStreamer.cpp - ARM Target WinCOFF Streamer ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AArch64WinCOFFStreamer.h"
#include "AArch64MCAsmInfo.h"
#include "AArch64MCTargetDesc.h"
#include "TargetInfo/AArch64TargetInfo.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAssembler.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCValue.h"
#include "llvm/MC/MCWin64EH.h"
#include "llvm/MC/MCWinCOFFObjectWriter.h"
#include "llvm/MC/MCWinCOFFStreamer.h"
#include "llvm/MC/TargetRegistry.h"

using namespace llvm;

namespace {

class AArch64WinCOFFStreamer : public MCWinCOFFStreamer {
  Win64EH::ARM64UnwindEmitter EHStreamer;
  // An adrp, or the add of a part of a thread-local's offset, that its
  // section's last instruction is, which the linker may fold or delete with
  // the next: its fragment, word and relocation type, where its field is in
  // the fragment and where the next instruction begins, the symbol and
  // offset the add names, and whether assembly states that the next
  // instruction alone reads what the add writes.
  struct {
    MCFragment *Frag = nullptr;
    uint32_t Word = 0;
    uint16_t Type = 0;
    uint32_t Field = 0;
    const MCFragment *NextFrag = nullptr;
    size_t NextOffset = 0;
    const MCExpr *Part = nullptr;
    bool OnlyNextReads = false;
  } First;
  // The fused read that the last instruction is: where the next instruction
  // begins, the pointer it loads and the register it writes.
  struct {
    const MCFragment *Frag = nullptr;
    size_t Offset = 0;
    const MCSymbol *Pointer = nullptr;
    MCRegister Reg;
  } LastRead;

  FusedSiteForm getFusedSiteForm(const MCInst &Inst, const PendingMarker &Site,
                                 unsigned RegOp) override;
  // On ARM64 one instruction rotates a wide word and decodes it with the
  // key.
  bool isSecondChainStep(const MCInst &Inst, unsigned Code) const override {
    return Code == COFF::SiteFactIndexWide || Code == COFF::SiteFactIndexKey;
  }

public:
  AArch64WinCOFFStreamer(MCContext &C, std::unique_ptr<MCAsmBackend> AB,
                         std::unique_ptr<MCCodeEmitter> CE,
                         std::unique_ptr<MCObjectWriter> OW)
      : MCWinCOFFStreamer(C, std::move(AB), std::move(CE), std::move(OW)) {
    if (C.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment()) {
      MCII.reset(getTheAArch64leTarget().createMCInstrInfo());
      // The wide form: the place's adrp and ldr, the word's ldr, the key's
      // adrp and ldr, and the eor.
      TlsBaseInsts = 6;
      FusedForms[size_t(COFF::FusedUse::Call)] = "blr";
      FusedForms[size_t(COFF::FusedUse::Jump)] = "br";
      FusedForms[size_t(COFF::FusedUse::Access)] =
          "load or store with an offset that is a number";
      FusedForms[size_t(COFF::FusedUse::Index)] =
          "use of the word of a record that its fact states";
      FusedForms[size_t(COFF::FusedUse::Test)] =
          "cbz or cbnz of a 64-bit register";
      FusedForms[size_t(COFF::FusedUse::Add)] =
          "64-bit add of an unshifted immediate";
    }
  }

  void reset() override {
    First = {};
    LastRead = {};
    MCWinCOFFStreamer::reset();
  }
  void emitInstruction(const MCInst &Inst, const MCSubtargetInfo &STI) override;
  void emitValueImpl(const MCExpr *Value, unsigned Size, SMLoc Loc) override;
  void emitWinEHHandlerData(SMLoc Loc) override;
  void emitWindowsUnwindTables() override;
  void emitWindowsUnwindTables(WinEH::FrameInfo *Frame) override;
  void finishImpl() override;
};

// Whether \p Next, the instruction directly after the add \p Add of a part
// of a thread-local's offset whose relocation type is \p Type, reads the
// register the add writes as its base and alone reads what the add wrote,
// so that a linker may delete the add of a part that is zero: an add or a
// load into that register, or with \p OnlyNextReads any add or access that
// neither stores the register nor indexes by it. After a high part it is an
// add, or a load or store at an unsigned offset; after a low part a load or
// store at an unsigned or a register offset, or, where the offset has no
// high part, an add.
static bool readsPartAlone(uint16_t Type, uint32_t Add, uint32_t Next,
                           bool OnlyNextReads) {
  bool High = Type == COFF::IMAGE_REL_ARM64_SECREL_HIGH12A ||
              Type == COFF::IMAGE_REL_LLVM_TPOFF_HIGH12A;
  bool Lone = Type == COFF::IMAGE_REL_LLVM_DTPOFF_LOW12A ||
              Type == COFF::IMAGE_REL_LLVM_TPOFF_LOW12A;
  uint32_t Reg = Add & 31;
  if ((Add & 0xffc00000) != (High ? 0x91400000u : 0x91000000u) || Reg == 31)
    return false;
  bool IsAdd = (Next & 0xffc003e0) == (0x91000000 | Reg << 5);
  bool IsAccess = (Next & 0x3b0003e0) == (0x39000000 | Reg << 5);
  bool IsIndexed = (Next & 0x3b200fe0) == (0x38200800 | Reg << 5);
  if (High ? !IsAdd && !IsAccess
           : !IsAccess && !IsIndexed && !(Lone && IsAdd))
    return false;
  // A load or store of an integer register, which a zero in bits 22 and 23
  // makes a store; a prefetch loads nothing.
  uint32_t Opc = Next >> 22 & 3;
  bool Integer = !IsAdd && !(Next & 0x04000000);
  bool Load = Integer && Opc && !(Next >> 30 == 3 && Opc == 2);
  if ((Integer && !Opc && (Next & 31) == Reg) ||
      (IsIndexed && (Next >> 16 & 31) == Reg))
    return false;
  return ((IsAdd || Load) && (Next & 31) == Reg) || OnlyNextReads;
}

// The marker of an access states how the instruction holds its offset, of a
// record's word which word it loads, of a test whether it is cbz or cbnz, and
// of an index the instruction's form. An access or an add directly after the
// fused read of its pointer into the register it reads states so.
MCWinCOFFStreamer::FusedSiteForm
AArch64WinCOFFStreamer::getFusedSiteForm(const MCInst &Inst,
                                         const PendingMarker &Site,
                                         unsigned RegOp) {
  FusedSiteForm Form{Site.Type};
  unsigned Opcode = Inst.getOpcode();
  bool Own = Site.Pointer && LastRead.Pointer == Site.Pointer &&
             LastRead.Frag == getCurrentFragment() &&
             LastRead.Offset == getCurFragSize() &&
             LastRead.Reg == Inst.getOperand(RegOp).getReg();
  switch (Site.Use) {
  case COFF::FusedUse::Test:
    Form.Type = Opcode == AArch64::CBNZX ? COFF::IMAGE_REL_LLVM_FUSED_TEST_NZ
                                         : COFF::IMAGE_REL_LLVM_FUSED_TEST;
    break;
  case COFF::FusedUse::Add:
    Form.Type = Own ? COFF::IMAGE_REL_LLVM_FUSED_ADD_OWN
                    : COFF::IMAGE_REL_LLVM_FUSED_ADD;
    break;
  case COFF::FusedUse::Access: {
    // The offset of a load of a word is a number of words.
    int64_t Offset = (Opcode == AArch64::LDRXui || Opcode == AArch64::LDRWui) &&
                             Inst.getOperand(2).isImm()
                         ? Inst.getOperand(2).getImm() *
                               (Opcode == AArch64::LDRXui ? 8 : 4)
                         : -1;
    if (Site.Pointer && COFF::isTlsRecordPointerName(Site.Pointer->getName()) &&
        COFF::getTlsRecordWordSize(Offset) ==
            (Opcode == AArch64::LDRXui ? 8u : 4u)) {
      Form.Type = COFF::makeFusedWord(COFF::IMAGE_FILE_MACHINE_ARM64, Offset,
                                      Site.IndexedRead);
      break;
    }
    COFF::Arm64AccessKind Kind = COFF::Arm64AccessKind::Scaled;
    switch (Opcode) {
    case AArch64::LDRWui:
      Kind = COFF::Arm64AccessKind::LoadW;
      break;
    case AArch64::LDRXui:
      Kind = COFF::Arm64AccessKind::LoadX;
      break;
    case AArch64::LDRSWui:
      Kind = COFF::Arm64AccessKind::LoadSW;
      break;
    case AArch64::LDPWi:
    case AArch64::LDPXi:
    case AArch64::LDPSWi:
    case AArch64::LDPSi:
    case AArch64::LDPDi:
    case AArch64::LDPQi:
    case AArch64::STPWi:
    case AArch64::STPXi:
    case AArch64::STPSi:
    case AArch64::STPDi:
    case AArch64::STPQi:
      Kind = COFF::Arm64AccessKind::Pair;
      break;
    }
    Form.Type = COFF::IMAGE_REL_LLVM_FUSED_ACCESS +
                (unsigned(Kind) | (Own ? unsigned(COFF::Arm64OwnSite) : 0));
    break;
  }
  case COFF::FusedUse::Index: {
    COFF::Arm64IndexKind Kind = COFF::Arm64IndexKind::Register;
    switch (Opcode) {
    case AArch64::ADDXrr:
      Kind = COFF::Arm64IndexKind::Add;
      break;
    case AArch64::ADDXrs:
      if (!Inst.getOperand(3).getImm())
        Kind = COFF::Arm64IndexKind::Add;
      break;
    case AArch64::LDRXui:
      Kind = COFF::Arm64IndexKind::Load;
      break;
    case AArch64::LDPXi:
      Kind = COFF::Arm64IndexKind::LoadPair;
      break;
    case AArch64::LDRBBroX:
    case AArch64::LDRSBWroX:
    case AArch64::LDRSBXroX:
    case AArch64::LDRBroX:
    case AArch64::STRBBroX:
    case AArch64::STRBroX:
      Kind = COFF::Arm64IndexKind::Mem1;
      break;
    case AArch64::LDRHHroX:
    case AArch64::LDRSHWroX:
    case AArch64::LDRSHXroX:
    case AArch64::LDRHroX:
    case AArch64::STRHHroX:
    case AArch64::STRHroX:
      Kind = COFF::Arm64IndexKind::Mem2;
      break;
    case AArch64::LDRWroX:
    case AArch64::LDRSWroX:
    case AArch64::LDRSroX:
    case AArch64::STRWroX:
    case AArch64::STRSroX:
      Kind = COFF::Arm64IndexKind::Mem4;
      break;
    case AArch64::LDRXroX:
    case AArch64::LDRDroX:
    case AArch64::STRXroX:
    case AArch64::STRDroX:
      Kind = COFF::Arm64IndexKind::Mem8;
      break;
    case AArch64::LDRQroX:
    case AArch64::STRQroX:
      Kind = COFF::Arm64IndexKind::Mem16;
      break;
    // A select states which of its arms' registers it writes, if either.
    case AArch64::CSELXr:
      if (Inst.getOperand(0).getReg() == Inst.getOperand(1).getReg())
        Form.IndexBits = COFF::SiteFactIndexFirstArm;
      else if (Inst.getOperand(0).getReg() == Inst.getOperand(2).getReg())
        Form.IndexBits = COFF::SiteFactIndexSecondArm;
      break;
    }
    // A load or store at an extended or shifted register stays as it is.
    if (Kind >= COFF::Arm64IndexKind::Mem1 &&
        Kind <= COFF::Arm64IndexKind::Mem16 &&
        (Inst.getOperand(3).getImm() || Inst.getOperand(4).getImm()))
      Kind = COFF::Arm64IndexKind::MemExtended;
    Form.Type = COFF::IMAGE_REL_LLVM_FUSED_INDEX + unsigned(Kind);
    break;
  }
  default:
    break;
  }
  return Form;
}

void AArch64WinCOFFStreamer::emitInstruction(const MCInst &Inst,
                                             const MCSubtargetInfo &STI) {
  // A section that holds an instruction is aligned as one, wherever the
  // linker lays it.
  getCurrentSectionOnly()->ensureMinAlignment(Align(4));
  // The code emitter states the instructions that the linker may resize but
  // a pair, which the list states by its two words; a fused jump that
  // the linker may delete has no relocation of the emitter's.
  bool Tail = false;
  // What assembly stated of this instruction, and the pointer it loads as a
  // fused read.
  bool OnlyNext = std::exchange(OnlyNextReads, false);
  const MCSymbol *ReadOf = nullptr;
  scope_exit Emitted([&] {
    if (!MCII)
      return;
    MCFragment *F = getCurrentFragment();
    ArrayRef<char> Code = F->getContents();
    uint32_t Word =
        Code.size() < 4 ? 0 : support::endian::read32le(Code.end() - 4);
    // The part of an offset that the instruction holds: its specifier and
    // the symbol and offset it names.
    const MCSpecifierExpr *Part = nullptr;
    for (const MCOperand &MO : Inst)
      if (MO.isExpr() && !Part)
        Part = dyn_cast<MCSpecifierExpr>(MO.getExpr());
    // The instruction directly after an adrp or such an add, with nothing
    // between them.
    bool After = First.Frag && First.NextFrag == F && Code.size() >= 4 &&
                 First.NextOffset == Code.size() - 4;
    bool Fold = false;
    if (After && First.Type == COFF::IMAGE_REL_ARM64_PAGEBASE_REL21) {
      Fold = COFF::relocationMayResizeCode(
          COFF::IMAGE_FILE_MACHINE_ARM64, First.Type, {},
          First.Word | uint64_t(Word) << 32);
    } else if (After && readsPartAlone(First.Type, First.Word, Word,
                                       First.OnlyNextReads)) {
      // After a high part the instruction holds the low part of the same
      // offset.
      unsigned Low = First.Type == COFF::IMAGE_REL_ARM64_SECREL_HIGH12A
                         ? unsigned(AArch64::S_SECREL_LO12)
                     : First.Type == COFF::IMAGE_REL_LLVM_TPOFF_HIGH12A
                         ? unsigned(AArch64::S_TPREL_LO12_NC)
                         : 0;
      MCValue A, B;
      Fold = !Low || (Part && Part->getSpecifier() == Low &&
                      First.Part->evaluateAsRelocatable(A, nullptr) &&
                      Part->getSubExpr()->evaluateAsRelocatable(B, nullptr) &&
                      A.getAddSym() == B.getAddSym() && !A.getSubSym() &&
                      !B.getSubSym() && A.getConstant() == B.getConstant());
      if (Fold)
        getWriter().FoldedParts.insert({First.Frag, First.Field});
    }
    finishInstruction(Tail || Fold, Fold ? First.Frag : nullptr);
    First = {};
    LastRead = {};
    if (ReadOf)
      LastRead = {getCurrentFragment(), getCurFragSize(), ReadOf,
                  Inst.getOperand(0).getReg()};
    uint16_t Type = 0;
    if (Inst.getOpcode() == AArch64::ADRP)
      Type = COFF::IMAGE_REL_ARM64_PAGEBASE_REL21;
    else if (Inst.getOpcode() == AArch64::ADDXri && Part)
      switch (Part->getSpecifier()) {
      case AArch64::S_SECREL_HI12:
        Type = COFF::IMAGE_REL_ARM64_SECREL_HIGH12A;
        break;
      case AArch64::S_SECREL_LO12:
        Type = COFF::IMAGE_REL_ARM64_SECREL_LOW12A;
        break;
      case AArch64::S_TPREL_HI12:
        Type = COFF::IMAGE_REL_LLVM_TPOFF_HIGH12A;
        break;
      case AArch64::S_TPREL_LO12_NC:
        Type = COFF::IMAGE_REL_LLVM_TPOFF_LOW12A_NC;
        break;
      case AArch64::S_DTPREL_LO12:
        Type = COFF::IMAGE_REL_LLVM_DTPOFF_LOW12A;
        break;
      case AArch64::S_TPREL_LO12:
        Type = COFF::IMAGE_REL_LLVM_TPOFF_LOW12A;
        break;
      default:
        break;
      }
    if (Type && !F->getFixups().empty())
      First = {F,
               Word,
               Type,
               F->getFixups().back().getOffset(),
               getCurrentFragment(),
               getCurFragSize(),
               Part ? Part->getSubExpr() : nullptr,
               OnlyNext};
  });
  if (MCII) {
    // A 64-bit ldr of a pointer loads it, and is a fused read where its
    // relocation states so.
    const MCSymbol *Load = nullptr;
    bool Read = false;
    for (const MCOperand &MO : Inst) {
      auto *SE =
          MO.isExpr() ? dyn_cast<MCSpecifierExpr>(MO.getExpr()) : nullptr;
      if (!SE || (SE->getSpecifier() != AArch64::S_FUSED_LO12 &&
                  SE->getSpecifier() != AArch64::S_LO12))
        continue;
      auto *Pointer = dyn_cast<MCSymbolRefExpr>(SE->getSubExpr());
      Read = SE->getSpecifier() == AArch64::S_FUSED_LO12;
      if (Inst.getOpcode() == AArch64::LDRXui && Pointer)
        Load = &Pointer->getSymbol();
      else if (Read)
        getContext().reportError(Inst.getLoc(),
                                 "fused read is not a 64-bit ldr of a pointer");
    }
    // A br that no unwind frame covers may be deleted, as a b there may.
    unsigned RegOp;
    COFF::FusedUse Use = AArch64_MC::getFusedUse(Inst, RegOp);
    selectFusedIndex(Inst, Use, RegOp);
    Tail = FusedSite.Offset && FusedSite.Use == COFF::FusedUse::Jump &&
           Use == FusedSite.Use && !getCurrentWinFrameInfo();
    checkFused(Inst, Use, RegOp, Load, Read, Tail);
    if (Read)
      ReadOf = Load;
  }

  // On Windows Itanium and NT-POSIX the relocation type of a b states whether
  // the linker may delete it, which it may where no unwind frame covers it.
  if (Inst.getOpcode() == AArch64::B && !getCurrentWinFrameInfo() &&
      STI.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment()) {
    MCInst Tail(Inst);
    Tail.setFlags(AArch64::TailBranchFlag);
    return MCWinCOFFStreamer::emitInstruction(Tail, STI);
  }
  MCWinCOFFStreamer::emitInstruction(Inst, STI);
}

void AArch64WinCOFFStreamer::emitValueImpl(const MCExpr *Value, unsigned Size,
                                           SMLoc Loc) {
  // The entry of a compressed jump table is a distance in instructions, in
  // one or two bytes. On Windows Itanium and NT-POSIX one that the assembler
  // cannot fold, as across an instruction the linker may resize, is a
  // relocation that states the distance and the shift. The distance is not
  // negative, so either shift states it; the assembler parses the arithmetic
  // one.
  auto *Shift = dyn_cast<MCBinaryExpr>(Value);
  auto *By = Shift ? dyn_cast<MCConstantExpr>(Shift->getRHS()) : nullptr;
  int64_t Folded;
  if (MCII && Size <= 2 && By && By->getValue() == 2 &&
      (Shift->getOpcode() == MCBinaryExpr::LShr ||
       Shift->getOpcode() == MCBinaryExpr::AShr) &&
      !Value->evaluateAsAbsolute(Folded, getAssemblerPtr())) {
    visitUsedExpr(*Value);
    ensureHeadroom(Size);
    addFixup(Shift->getLHS(),
             getCOFFRelocFixupKind(Size == 1 ? COFF::IMAGE_REL_LLVM_USPAN8_W
                                             : COFF::IMAGE_REL_LLVM_USPAN16_W));
    return appendContents(Size, 0);
  }
  MCWinCOFFStreamer::emitValueImpl(Value, Size, Loc);
}

void AArch64WinCOFFStreamer::emitWinEHHandlerData(SMLoc Loc) {
  MCStreamer::emitWinEHHandlerData(Loc);

  // We have to emit the unwind info now, because this directive
  // actually switches to the .xdata section!
  EHStreamer.EmitUnwindInfo(*this, getCurrentWinFrameInfo(),
                            /* HandlerData = */ true);
}

void AArch64WinCOFFStreamer::emitWindowsUnwindTables(WinEH::FrameInfo *Frame) {
  EHStreamer.EmitUnwindInfo(*this, Frame, /* HandlerData = */ false);
}

void AArch64WinCOFFStreamer::emitWindowsUnwindTables() {
  if (!getNumWinFrameInfos())
    return;
  EHStreamer.Emit(*this);
}

void AArch64WinCOFFStreamer::finishImpl() {
  emitFrames();
  emitWindowsUnwindTables();

  MCWinCOFFStreamer::finishImpl();
}
} // end anonymous namespace

// Helper function to common out unwind code setup for those codes that can
// belong to both prolog and epilog.
// There are three types of Windows ARM64 SEH codes.  They can
// 1) take no operands: SEH_Nop, SEH_PrologEnd, SEH_EpilogStart, SEH_EpilogEnd
// 2) take an offset: SEH_StackAlloc, SEH_SaveFPLR, SEH_SaveFPLR_X
// 3) take a register and an offset/size: all others
void AArch64TargetWinCOFFStreamer::emitARM64WinUnwindCode(unsigned UnwindCode,
                                                          int Reg, int Offset) {
  auto &S = getStreamer();
  WinEH::FrameInfo *CurFrame = S.EnsureValidWinFrameInfo(SMLoc());
  if (!CurFrame)
    return;
  auto Inst = WinEH::Instruction(UnwindCode, /*Label=*/nullptr, Reg, Offset);
  if (S.isInEpilogCFI())
    S.getCurrentWinEpilog()->Instructions.push_back(Inst);
  else
    CurFrame->Instructions.push_back(Inst);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIAllocStack(unsigned Size) {
  unsigned Op = Win64EH::UOP_AllocSmall;
  if (Size >= 16384)
    Op = Win64EH::UOP_AllocLarge;
  else if (Size >= 512)
    Op = Win64EH::UOP_AllocMedium;
  emitARM64WinUnwindCode(Op, -1, Size);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveR19R20X(int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveR19R20X, -1, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveFPLR(int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveFPLR, -1, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveFPLRX(int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveFPLRX, -1, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveReg(unsigned Reg,
                                                          int Offset) {
  assert(Offset >= 0 && Offset <= 504 &&
        "Offset for save reg should be >= 0 && <= 504");
  emitARM64WinUnwindCode(Win64EH::UOP_SaveReg, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveRegX(unsigned Reg,
                                                           int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveRegX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveRegP(unsigned Reg,
                                                           int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveRegP, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveRegPX(unsigned Reg,
                                                            int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveRegPX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveLRPair(unsigned Reg,
                                                             int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveLRPair, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveFReg(unsigned Reg,
                                                           int Offset) {
  assert(Offset >= 0 && Offset <= 504 &&
        "Offset for save reg should be >= 0 && <= 504");
  emitARM64WinUnwindCode(Win64EH::UOP_SaveFReg, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveFRegX(unsigned Reg,
                                                            int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveFRegX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveFRegP(unsigned Reg,
                                                            int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveFRegP, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveFRegPX(unsigned Reg,
                                                             int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveFRegPX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISetFP() {
  emitARM64WinUnwindCode(Win64EH::UOP_SetFP, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIAddFP(unsigned Offset) {
  assert(Offset <= 2040 && "UOP_AddFP must have offset <= 2040");
  emitARM64WinUnwindCode(Win64EH::UOP_AddFP, -1, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFINop() {
  emitARM64WinUnwindCode(Win64EH::UOP_Nop, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveNext() {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveNext, -1, 0);
}

// The functions below handle opcodes that can end up in either a prolog or
// an epilog, but not both.
void AArch64TargetWinCOFFStreamer::emitARM64WinCFIPrologEnd() {
  auto &S = getStreamer();
  WinEH::FrameInfo *CurFrame = S.EnsureValidWinFrameInfo(SMLoc());
  if (!CurFrame)
    return;

  MCSymbol *Label = S.emitCFILabel();
  CurFrame->PrologEnd = Label;
  WinEH::Instruction Inst =
      WinEH::Instruction(Win64EH::UOP_End, /*Label=*/nullptr, -1, 0);
  auto it = CurFrame->Instructions.begin();
  CurFrame->Instructions.insert(it, Inst);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIEndC() {
  auto &S = getStreamer();
  WinEH::FrameInfo *CurFrame = S.EnsureValidWinFrameInfo(SMLoc());
  if (!CurFrame)
    return;
  bool InEpilogue = S.isInEpilogCFI();
  auto &Instructions = InEpilogue ? S.getCurrentWinEpilog()->Instructions
                                  : CurFrame->Instructions;
  if ((!InEpilogue && CurFrame->PrologEnd) ||
      llvm::any_of(Instructions, [](const WinEH::Instruction &I) {
        return I.Operation == Win64EH::UOP_EndC;
      })) {
    S.getContext().reportError(
        SMLoc(), ".seh_end_c must appear once in a prologue or epilogue");
    return;
  }
  emitARM64WinUnwindCode(Win64EH::UOP_EndC, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIEpilogStart() {
  getStreamer().emitWinCFIBeginEpilogue();
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIEpilogEnd() {
  auto &S = getStreamer();
  WinEH::FrameInfo *CurFrame = S.EnsureValidWinFrameInfo(SMLoc());
  if (!CurFrame)
    return;

  if (S.isInEpilogCFI()) {
    WinEH::Instruction Inst =
        WinEH::Instruction(Win64EH::UOP_End, /*Label=*/nullptr, -1, 0);
    S.getCurrentWinEpilog()->Instructions.push_back(Inst);
  }
  S.emitWinCFIEndEpilogue();
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFITrapFrame() {
  emitARM64WinUnwindCode(Win64EH::UOP_TrapFrame, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIMachineFrame() {
  emitARM64WinUnwindCode(Win64EH::UOP_PushMachFrame, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIContext() {
  emitARM64WinUnwindCode(Win64EH::UOP_Context, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIECContext() {
  emitARM64WinUnwindCode(Win64EH::UOP_ECContext, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIClearUnwoundToCall() {
  emitARM64WinUnwindCode(Win64EH::UOP_ClearUnwoundToCall, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIPACSignLR() {
  emitARM64WinUnwindCode(Win64EH::UOP_PACSignLR, -1, 0);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegI(unsigned Reg,
                                                              int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegI, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegIP(unsigned Reg,
                                                               int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegIP, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegD(unsigned Reg,
                                                              int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegD, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegDP(unsigned Reg,
                                                               int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegDP, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegQ(unsigned Reg,
                                                              int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegQ, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegQP(unsigned Reg,
                                                               int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegQP, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegIX(unsigned Reg,
                                                               int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegIX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegIPX(unsigned Reg,
                                                                int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegIPX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegDX(unsigned Reg,
                                                               int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegDX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegDPX(unsigned Reg,
                                                                int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegDPX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegQX(unsigned Reg,
                                                               int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegQX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveAnyRegQPX(unsigned Reg,
                                                                int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveAnyRegQPX, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFIAllocZ(int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_AllocZ, 0, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISaveZReg(unsigned Reg,
                                                           int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SaveZReg, Reg, Offset);
}

void AArch64TargetWinCOFFStreamer::emitARM64WinCFISavePReg(unsigned Reg,
                                                           int Offset) {
  emitARM64WinUnwindCode(Win64EH::UOP_SavePReg, Reg, Offset);
}

MCStreamer *
llvm::createAArch64WinCOFFStreamer(MCContext &Context,
                                   std::unique_ptr<MCAsmBackend> &&MAB,
                                   std::unique_ptr<MCObjectWriter> &&OW,
                                   std::unique_ptr<MCCodeEmitter> &&Emitter) {
  return new AArch64WinCOFFStreamer(Context, std::move(MAB), std::move(Emitter),
                                    std::move(OW));
}
