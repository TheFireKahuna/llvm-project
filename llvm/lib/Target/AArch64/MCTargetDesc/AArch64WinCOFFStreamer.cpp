//===-- AArch64WinCOFFStreamer.cpp - ARM Target WinCOFF Streamer ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "AArch64WinCOFFStreamer.h"
#include "AArch64FixupKinds.h"
#include "AArch64MCAsmInfo.h"
#include "AArch64MCTargetDesc.h"
#include "TargetInfo/AArch64TargetInfo.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAssembler.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstBuilder.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCValue.h"
#include "llvm/MC/MCWin64EH.h"
#include "llvm/MC/MCWinCOFFObjectWriter.h"
#include "llvm/MC/MCWinCOFFStreamer.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/SaveAndRestore.h"

using namespace llvm;

namespace {

class AArch64WinCOFFStreamer : public MCWinCOFFStreamer {
  Win64EH::ARM64UnwindEmitter EHStreamer;

  FusedSiteForm getFusedSiteForm(const MCInst &Inst, const MCSubtargetInfo &STI,
                                 const PendingMarker &Site,
                                 unsigned RegOp) override;

public:
  AArch64WinCOFFStreamer(MCContext &C, std::unique_ptr<MCAsmBackend> AB,
                         std::unique_ptr<MCCodeEmitter> CE,
                         std::unique_ptr<MCObjectWriter> OW)
      : MCWinCOFFStreamer(C, std::move(AB), std::move(CE), std::move(OW)) {
    if (C.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment())
      MCII.reset(getTheAArch64leTarget().createMCInstrInfo());
  }

  void emitInstruction(const MCInst &Inst, const MCSubtargetInfo &STI) override;
  void emitValueImpl(const MCExpr *Value, unsigned Size, SMLoc Loc) override;
  void emitWinEHHandlerData(SMLoc Loc) override;
  void emitWindowsUnwindTables() override;
  void emitWindowsUnwindTables(WinEH::FrameInfo *Frame) override;
  void finishImpl() override;
};

// The specifier of the add of each part of an offset that the linker may fold
// with the next instruction, and its relocation type.
static constexpr std::pair<uint16_t, uint16_t> FoldableParts[] = {
    {AArch64::S_SECREL_HI12, COFF::IMAGE_REL_ARM64_SECREL_HIGH12A},
    {AArch64::S_SECREL_LO12, COFF::IMAGE_REL_ARM64_SECREL_LOW12A},
    {AArch64::S_TPREL_HI12, COFF::IMAGE_REL_LLVM_TPOFF_HIGH12A},
    {AArch64::S_TPREL_LO12_NC, COFF::IMAGE_REL_LLVM_TPOFF_LOW12A_NC},
    {AArch64::S_DTPREL_LO12, COFF::IMAGE_REL_LLVM_DTPOFF_LOW12A},
    {AArch64::S_TPREL_LO12, COFF::IMAGE_REL_LLVM_TPOFF_LOW12A}};

// The add and the loads that the linker may make one adr or one literal load
// with the adrp before them, numbered as COFF::FoldKind numbers them, and the
// loads as COFF::Arm64AccessKind does; no instruction is the fourth.
static constexpr unsigned LiteralForms[] = {AArch64::ADDXri,
                                            AArch64::LDRWui,
                                            AArch64::LDRXui,
                                            AArch64::LDRSWui,
                                            AArch64::INSTRUCTION_LIST_END,
                                            AArch64::LDRSui,
                                            AArch64::LDRDui,
                                            AArch64::LDRQui};

// The marker states of an access how it holds its offset, of a record's word
// which word it loads, of a test cbz or cbnz, of a br whether the linker may
// delete it, which it may where no unwind frame covers it, and of an index
// its form, read from the emitted word where the opcode does not tell; and of
// an access or an add whether it directly follows the fused read of its
// register.
MCWinCOFFStreamer::FusedSiteForm
AArch64WinCOFFStreamer::getFusedSiteForm(const MCInst &Inst,
                                         const MCSubtargetInfo &STI,
                                         const PendingMarker &Site,
                                         unsigned RegOp) {
  FusedSiteForm Form{Site.Type};
  unsigned Opcode = Inst.getOpcode();
  // A record chain's step states all it has to.
  if (COFF::getRelocFamily(Site.Type) == COFF::IMAGE_REL_LLVM_TLS_STEP)
    return Form;
  // A guard's test loads its byte for the cbz or cbnz after it.
  if (Site.Index > 0 && (Site.Index & COFF::SiteFactGuardTest)) {
    if (Opcode == AArch64::LDRBBroX && !Inst.getOperand(3).getImm() &&
        !Inst.getOperand(4).getImm())
      GuardTested = Inst.getOperand(0).getReg();
    else
      getContext().reportError(
          Site.Loc, "a guard's test is not a load of its byte at a register");
  }
  SmallString<4> Code;
  SmallVector<MCFixup, 1> Fixups;
  getAssembler().getEmitter().encodeInstruction(Inst, Code, Fixups, STI);
  uint32_t Word = support::endian::read32le(Code.data()),
           Top = Word & 0xffc00000;
  // The site directly follows the read of its register, which is one
  // instruction with its adrp, with no label among the three but the site's
  // marker's: only the adrp before the site gives the site its register.
  bool Own = Follows && !Labeled &&
             Prev.Type == COFF::IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD +
                              unsigned(COFF::FoldKind::Read) &&
             Prev.Reg == Inst.getOperand(RegOp).getReg();
  switch (Site.Use) {
  case COFF::FusedUse::Jump:
    if (!getCurrentWinFrameInfo())
      Form.Type = COFF::IMAGE_REL_LLVM_FUSED_JUMP_TAIL;
    break;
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
    // A load with a literal form; or an ldp or stp at a signed offset, but
    // stgp, whose offset counts tag granules.
    unsigned Load = find(LiteralForms, Opcode) - std::begin(LiteralForms);
    COFF::Arm64AccessKind Kind =
        Load && Load < std::size(LiteralForms) ? COFF::Arm64AccessKind(Load)
        : (Word & 0x3b800000) == 0x29000000 && Top != 0x69000000
            ? COFF::Arm64AccessKind::Pair
            : COFF::Arm64AccessKind::Scaled;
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
    }
    // A load or store at a register plus a 64-bit register, of the size
    // ldr's scale reads, but a prefetch; one at a register sign-extended or
    // shifted, bit 15 or 12, stays as it is.
    if ((Word & 0x3b206c00) == 0x38206800 && Top != 0xf8800000)
      Kind = Word & 0x9000 ? COFF::Arm64IndexKind::MemExtended
                           : COFF::Arm64IndexKind(
                                 unsigned(COFF::Arm64IndexKind::Mem1) +
                                 COFF::detail::getLdrScale(Word));
    // Register 31 is zero where an instruction reads two registers and the
    // stack pointer beside an immediate, so no constant takes the place of
    // the other register there.
    if (Kind <= COFF::Arm64IndexKind::Mem16 &&
        ((Word >> 16 & 31) == 31 ||
         (Kind == COFF::Arm64IndexKind::Add && (Word >> 5 & 31) == 31)))
      Kind = COFF::Arm64IndexKind::Register;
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
  SaveAndRestore Line(LineLabel, true);
  // A pair is this streamer's to state.
  COFF::FusedUse Use = COFF::FusedUse::None;
  unsigned RegOp = 0;
  beginInstruction();
  // The cbz or cbnz of a guard's test directly follows it, and alone reads
  // the byte.
  if (MCRegister Byte = std::exchange(GuardTested, MCRegister());
      Byte && (!Follows || Labeled ||
               (Inst.getOpcode() != AArch64::CBZW &&
                Inst.getOpcode() != AArch64::CBNZW) ||
               Inst.getOperand(0).getReg() != Byte))
    getContext().reportError(Inst.getLoc(),
                             "a guard's test is not directly before the cbz "
                             "or cbnz that alone reads it");
  scope_exit Emitted([&] {
    if (!MCII)
      return;
    MCFragment *F = getCurrentFragment();
    ArrayRef<char> Code = F->getContents();
    uint32_t Word =
        Code.size() < 4 ? 0 : support::endian::read32le(Code.end() - 4);
    // An adr, a 64-bit literal ldr and an adrp with an offset that the low
    // parts after it hold reach an import's address through the linker's
    // word of it: the word's adrp and ldr into their register, then an adr's
    // add of its offset. Only code written by hand reaches an import so, as
    // the compiler reaches one through its pointer.
    unsigned Opcode = Inst.getOpcode();
    MCValue Target;
    bool Names =
        (Opcode == AArch64::ADR || Opcode == AArch64::LDRXl ||
         Opcode == AArch64::ADRP) &&
        Inst.getOperand(1).isExpr() &&
        !isa<MCSpecifierExpr>(Inst.getOperand(1).getExpr()) &&
        Inst.getOperand(1).getExpr()->evaluateAsRelocatable(Target, nullptr) &&
        Target.getAddSym() && !Target.getSubSym();
    int64_t Offset = Opcode == AArch64::LDRXl ? 0 : Target.getConstant();
    if (Names && Inst.getLoc().isValid() && !F->getFixups().empty() &&
        F->getFixups().back().getOffset() + 4 == Code.size() &&
        (Opcode == AArch64::ADRP ? Offset > 0 && Offset < 4096
                                 : isUInt<12>(Offset))) {
      MCRegister Reg = Inst.getOperand(0).getReg();
      SmallString<12> Words;
      SmallVector<MCFixup, 1> Fixups;
      MCCodeEmitter &Emitter = getAssembler().getEmitter();
      Emitter.encodeInstruction(
          MCInstBuilder(AArch64::ADRP).addReg(Reg).addImm(0), Words, Fixups,
          STI);
      Emitter.encodeInstruction(
          MCInstBuilder(AArch64::LDRXui).addReg(Reg).addReg(Reg).addImm(0),
          Words, Fixups, STI);
      Emitter.encodeInstruction(MCInstBuilder(AArch64::ADDXri)
                                    .addReg(Reg)
                                    .addReg(Reg)
                                    .addImm(Offset)
                                    .addImm(0),
                                Words, Fixups, STI);
      SiteFormPiece Pieces[] = {
          {COFF::SiteFormWordInsn, COFF::IMAGE_REL_ARM64_PAGEBASE_REL21,
           StringRef(Words).substr(0, 4)},
          {COFF::SiteFormWordInsn, COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L,
           StringRef(Words).substr(4, 4)},
          {COFF::SiteFormBytes, 0, StringRef(Words).substr(8, 4)}};
      MCSymbol *At = getContext().createTempSymbol();
      getAssembler().registerSymbol(*At);
      At->setFragment(F);
      At->setOffset(F->getFixups().back().getOffset());
      getWriter().SiteFacts.push_back(
          {At, COFF::SiteFactForm,
           addSiteForm(ArrayRef(Pieces).take_front(
               Opcode == AArch64::ADR && Offset ? 3 : 2))});
    }
    // The part of an offset that the instruction holds.
    const MCSpecifierExpr *Part = nullptr;
    for (const MCOperand &MO : Inst)
      if (MO.isExpr() && !Part)
        Part = dyn_cast<MCSpecifierExpr>(MO.getExpr());
    // The instruction directly after an adrp or such an add, with nothing
    // between them, which held the address's other part.
    bool Got = Prev.Type == COFF::IMAGE_REL_LLVM_GOTTPOFF_PAGE21;
    bool After = Follows && F == BeginFrag &&
                 (Prev.Type == COFF::IMAGE_REL_ARM64_PAGEBASE_REL21 || Got ||
                  COFF::getFoldType(Prev.Type) != Prev.Type);
    MCFixup *High = After ? &Prev.Frag->getFixups()[Prev.Fixup] : nullptr;
    uint32_t First = After ? support::endian::read32le(
                                 Prev.Frag->getContents().data() +
                                 High->getOffset())
                           : 0;
    bool Fold = false;
    // The instructions of a thread-local base site, all but its last still
    // to come, are the site's, which its own type states whole.
    bool InSite = SiteInsts > 1;
    uint16_t Stated = 0;
    // The instruction's own field, at its start, where it holds a part of
    // the address whose other part the one before held.
    MCFixup *Low = !F->getFixups().empty() &&
                           F->getFixups().back().getOffset() + 4 == Code.size()
                       ? &F->getFixups().back()
                       : nullptr;
    MCValue A, B;
    bool Same =
        After && Low &&
        High->getValue()->evaluateAsRelocatable(A, getAssemblerPtr()) &&
        Low->getValue()->evaluateAsRelocatable(B, getAssemblerPtr()) &&
        A.getAddSym() &&
        A.getAddSym() == B.getAddSym() && !A.getSubSym() && !B.getSubSym() &&
        A.getConstant() == B.getConstant();
    if (After && (Prev.Type == COFF::IMAGE_REL_ARM64_PAGEBASE_REL21 || Got)) {
      // add Xd, Xn, #lo12, or a load with a literal form from [Xn, #lo12],
      // of the address whose page the adrp of Xn holds, where it writes Xn or
      // assembly stated that it alone reads Xn: the two are one site, which
      // may be one adr or literal load and which the adrp's type states
      // whole, a load of a pointer that its type states a fused read as one.
      // A label between them is a way to the second alone, whose place in
      // its fragment the first's going would change. The adrp of the word of
      // a thread-local's offset is one site with the load of that word alone,
      // which adds nothing to it, and an address's with no such load.
      uint32_t Reg = First & 31;
      unsigned Kind =
          find(LiteralForms, Inst.getOpcode()) - std::begin(LiteralForms);
      bool GotLow = Part && Part->getSpecifier() == AArch64::S_GOTTPREL_LO12_NC;
      bool Writes = (Word & 31) == Reg && Kind < unsigned(COFF::FoldKind::Read);
      Fold = !InSite && !Labeled && Same && Reg != 31 &&
             Kind < std::size(LiteralForms) && (Word >> 5 & 31) == Reg &&
             (Writes || Prev.OnlyNextReads) &&
             (Kind || !Inst.getOperand(3).getImm()) && Got == GotLow &&
             (!Got ||
              (Kind == unsigned(COFF::FoldKind::LoadX) && !A.getConstant()));
      Stated = Got ? unsigned(COFF::IMAGE_REL_LLVM_GOTTPOFF_PAGE21_FOLD)
                   : COFF::IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD +
                         (Kind == unsigned(COFF::FoldKind::LoadX) && Fold &&
                                  COFF::getRelocFamily(
                                      getCOFFSiteType(Low->getKind())) ==
                                      COFF::IMAGE_REL_LLVM_FUSED_READ
                              ? unsigned(COFF::FoldKind::Read)
                              : Kind);
    } else if (After) {
      // After the add of a part of an offset into Xd, an instruction that
      // reads Xd as its base and alone reads what the add wrote, as
      // COFF::getFoldType states, and that nothing jumps to: an add, or an
      // access at Xd that does not write Xd back, that reads Xd as nothing
      // else and writes it, or that assembly states alone reads it. After a
      // high part it is an add or an access at an unsigned offset that holds
      // the low part of the same offset.
      bool High = Prev.Type == COFF::IMAGE_REL_ARM64_SECREL_HIGH12A ||
                  Prev.Type == COFF::IMAGE_REL_LLVM_TPOFF_HIGH12A;
      bool Lone = Prev.Type == COFF::IMAGE_REL_LLVM_DTPOFF_LOW12A ||
                  Prev.Type == COFF::IMAGE_REL_LLVM_TPOFF_LOW12A;
      uint32_t Reg = First & 31;
      bool IsAdd = (Word & 0xffc003e0) == (0x91000000 | Reg << 5);
      bool IsAccess = (Word & 0x3b0003e0) == (0x39000000 | Reg << 5);
      // The other accesses with their base at bits 5-9 and no write-back: of
      // a register at an unscaled or unprivileged offset or at a register, an
      // atomic, a pair, an exclusive or ordered access, an RCpc one at an
      // offset, and a vector structure's.
      static constexpr std::pair<uint32_t, uint32_t> Accesses[] = {
          {0x3b200400, 0x38000000}, {0x3b200c00, 0x38200800},
          {0x3b200c00, 0x38200000}, {0x3a800000, 0x28000000},
          {0x3f000000, 0x08000000}, {0x3f200c00, 0x19000000},
          {0xbfbf0000, 0x0c000000}, {0xbf9f0000, 0x0d000000}};
      bool Reaches = IsAccess;
      for (auto [Mask, Bits] : Accesses)
        Reaches |= (Word & (Mask | 0x3e0)) == (Bits | Reg << 5);
      // How many operands read Xd, and whether one writes it.
      const MCRegisterInfo &MRI = *getContext().getRegisterInfo();
      MCRegister X = MRI.getRegClass(AArch64::GPR64RegClassID).getRegister(Reg);
      unsigned Reads = 0, Defs = MCII->get(Inst.getOpcode()).getNumDefs();
      bool Writes = false;
      for (unsigned I = 0, E = Inst.getNumOperands(); I != E; ++I) {
        const MCOperand &MO = Inst.getOperand(I);
        if (!MO.isReg() || !MRI.regsOverlap(X, MO.getReg()))
          continue;
        Writes |= I < Defs;
        Reads += I >= Defs;
      }
      unsigned LowPart =
          !High ? 0
          : Prev.Type == COFF::IMAGE_REL_ARM64_SECREL_HIGH12A
              ? unsigned(AArch64::S_SECREL_LO12)
              : unsigned(AArch64::S_TPREL_LO12_NC);
      Fold = (First & 0xffc00000) == (High ? 0x91400000u : 0x91000000u) &&
             Reg != 31 && !Labeled &&
             (High ? IsAdd || IsAccess : Reaches || (Lone && IsAdd)) &&
             Reads == 1 && (Writes || Prev.OnlyNextReads) &&
             (!LowPart || (Part && Part->getSpecifier() == LowPart && Same));
      Stated = COFF::getFoldType(Prev.Type);
    }
    auto Held = Prev;
    if (Fold) {
      *High = MCFixup::create(High->getOffset(), High->getValue(), Stated,
                              High->isPCRel());
      if (COFF::isPairSite(COFF::IMAGE_FILE_MACHINE_ARM64, Stated))
        *Low = MCFixup::create(
            Low->getOffset(), MCConstantExpr::create(0, getContext()), FK_NONE);
    }
    // The markers follow the instruction's own fixups.
    size_t Fields = F->getFixups().size();
    checkFused(Inst, STI, Use, RegOp);
    finishInstruction(Inst, Fold, Fold ? Held.Frag : nullptr);
    // The next instruction pairs with a pair by its first instruction's
    // fixup, and with an adrp or the add of a part of an offset by its own.
    if (Fold) {
      Prev.Frag = Held.Frag;
      Prev.Fixup = Held.Fixup;
      Prev.Type = Stated;
    }
    // An adrp holds the page of an address, or that of the word of a
    // thread-local's offset.
    uint16_t Type = Inst.getOpcode() != AArch64::ADRP ? 0
                    : Part && Part->getSpecifier() == AArch64::S_GOTTPREL_PAGE
                        ? COFF::IMAGE_REL_LLVM_GOTTPOFF_PAGE21
                        : COFF::IMAGE_REL_ARM64_PAGEBASE_REL21;
    if (Inst.getOpcode() == AArch64::ADDXri && Part)
      for (auto [Spec, PartType] : FoldableParts)
        if (Part->getSpecifier() == Spec)
          Type = PartType;
    if (Type && Fields) {
      Prev.Frag = F;
      Prev.Fixup = Fields - 1;
      Prev.Type = Type;
    }
  });
  if (MCII) {
    // A fused read is a 64-bit ldr of a pointer.
    for (const MCOperand &MO : Inst) {
      auto *SE =
          MO.isExpr() ? dyn_cast<MCSpecifierExpr>(MO.getExpr()) : nullptr;
      if (!SE || SE->getSpecifier() != AArch64::S_FUSED_LO12)
        continue;
      if (Inst.getOpcode() != AArch64::LDRXui ||
          !isa<MCSymbolRefExpr>(SE->getSubExpr()))
        getContext().reportError(Inst.getLoc(),
                                 "fused read is not a 64-bit ldr of a pointer");
    }
    Use = AArch64_MC::getFusedUse(Inst, RegOp);
    selectFusedIndex(Inst, Use, RegOp);
  }

  // On Windows Itanium and NT-POSIX the relocation type of a b states whether
  // the linker may delete it, which it may where no unwind frame covers it,
  // and an instruction of a thread-local base's site is the site's.
  // A b that assembly states the branch before it jumps over is one branch
  // with it.
  unsigned Over = MCII ? takeJumpOver() : 0;
  unsigned Flags =
      (Inst.getOpcode() == AArch64::B && !getCurrentWinFrameInfo() &&
               STI.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment()
           ? AArch64::TailBranchFlag
           : 0) |
      (SiteInsts > 1 ? AArch64::InSiteFlag : 0) |
      (Inst.getOpcode() == AArch64::B ? Over << AArch64::JumpOverShift : 0);
  if (Flags) {
    MCInst Flagged(Inst);
    Flagged.setFlags(Flags);
    return MCWinCOFFStreamer::emitInstruction(Flagged, STI);
  }
  MCWinCOFFStreamer::emitInstruction(Inst, STI);
}

void AArch64WinCOFFStreamer::emitValueImpl(const MCExpr *Value, unsigned Size,
                                           SMLoc Loc) {
  // A compressed jump table's entry is a distance in instructions of one or
  // two bytes. One the assembler cannot fold, across an instruction the
  // linker may resize, is a relocation of the distance and the shift; the
  // distance is not negative, so either shift states it.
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
  if (MCII) {
    Win64EH::pinFrameSections(*this);
    getWriter().stateResizableCode();
  }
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
