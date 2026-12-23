//===-- X86WinCOFFStreamer.cpp - X86 Target WinCOFF Streamer ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "TargetInfo/X86TargetInfo.h"
#include "X86BaseInfo.h"
#include "X86EncodingOptimization.h"
#include "X86FixupKinds.h"
#include "X86MCAsmInfo.h"
#include "X86MCTargetDesc.h"
#include "X86TargetStreamer.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAssembler.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCValue.h"
#include "llvm/MC/MCWin64EH.h"
#include "llvm/MC/MCWinCOFFObjectWriter.h"
#include "llvm/MC/MCWinCOFFStreamer.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/SaveAndRestore.h"

using namespace llvm;

namespace {
class X86WinCOFFStreamer : public MCWinCOFFStreamer {
  Win64EH::UnwindEmitter EHStreamer;

  // The prefix-only instructions that end where the last instruction ended,
  // -1u where a label is among them.
  unsigned PrefixRun = 0;
  bool mayDeleteJump();
  using MCWinCOFFStreamer::addSiteForm;
  unsigned addSiteForm(const MCInst &I, uint64_t Piece, int64_t Disp,
                       const MCSubtargetInfo &STI);
  MCInst getMemInst(unsigned Opcode, MCRegister Reg, MCRegister Base,
                    unsigned Flags) const;
  FusedSiteForm getFusedSiteForm(const MCInst &Inst, const MCSubtargetInfo &STI,
                                 const PendingMarker &Site,
                                 unsigned RegOp) override;

public:
  X86WinCOFFStreamer(MCContext &C, std::unique_ptr<MCAsmBackend> AB,
                     std::unique_ptr<MCCodeEmitter> CE,
                     std::unique_ptr<MCObjectWriter> OW)
      : MCWinCOFFStreamer(C, std::move(AB), std::move(CE), std::move(OW)) {
    if (C.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment() &&
        C.getTargetTriple().isX86_64())
      MCII.reset(getTheX86_64Target().createMCInstrInfo());
  }

  void reset() override {
    PrefixRun = 0;
    MCWinCOFFStreamer::reset();
  }
  void emitInstruction(const MCInst &Inst, const MCSubtargetInfo &STI) override;
  void emitWinEHHandlerData(SMLoc Loc) override;
  void emitWindowsUnwindTables(WinEH::FrameInfo *Frame) override;
  void emitWindowsUnwindTables() override;
  void emitCVFPOData(const MCSymbol *ProcSym, SMLoc Loc) override;
  void finishImpl() override;
};

// The SiteForms entry of \p I as the emitter encodes it: its bytes up to its
// first fixup's 32-bit field, that field as \p Piece with \p Disp and the
// count of the bytes after it, or with SiteFormBytes all its bytes; ~0u where
// it has none.
unsigned X86WinCOFFStreamer::addSiteForm(const MCInst &I, uint64_t Piece,
                                         int64_t Disp,
                                         const MCSubtargetInfo &STI) {
  SmallString<16> Code;
  SmallVector<MCFixup, 2> Fixups;
  getAssembler().getEmitter().encodeInstruction(I, Code, Fixups, STI);
  bool Whole = Piece == COFF::SiteFormBytes;
  if (Code.size() > 15 || (!Whole && Fixups.empty()))
    return ~0u;
  unsigned Head = Whole ? Code.size() : Fixups[0].getOffset();
  unsigned Tail = Whole ? 0 : Code.size() - Head - 4;
  SiteFormPiece Pieces[] = {
      {COFF::SiteFormBytes, 0, StringRef(Code.data(), Head)},
      {Piece, Disp, {}},
      {COFF::SiteFormTail, Tail, {}}};
  return addSiteForm(ArrayRef(Pieces).take_front(Whole ? 1 : Tail ? 3 : 2));
}

// The instruction \p Opcode with register \p Reg and a memory operand at
// \p Base, a field where that is rip.
MCInst X86WinCOFFStreamer::getMemInst(unsigned Opcode, MCRegister Reg,
                                      MCRegister Base, unsigned Flags) const {
  MCInst I;
  I.setOpcode(Opcode);
  I.setFlags(Flags);
  const MCInstrDesc &Desc = MCII->get(Opcode);
  bool RegLast = X86II::getMemoryOperandIdx(Desc) == 0;
  unsigned Regs = Desc.getNumOperands() - X86::AddrNumOperands;
  // An operation that writes its register reads it too.
  for (unsigned N = RegLast ? 0 : Regs; N; --N)
    I.addOperand(MCOperand::createReg(Reg));
  I.addOperand(MCOperand::createReg(Base));
  I.addOperand(MCOperand::createImm(1));
  I.addOperand(MCOperand::createReg(MCRegister()));
  I.addOperand(Base == X86::RIP ? MCOperand::createExpr(
                                      MCConstantExpr::create(0, getContext()))
                                : MCOperand::createImm(0));
  I.addOperand(MCOperand::createReg(MCRegister()));
  for (unsigned N = RegLast ? Regs : 0; N; --N)
    I.addOperand(MCOperand::createReg(Reg));
  return I;
}

// A test's marker states its length, four bytes behind REX2. An access's, an
// index's or a record chain step's states its length and its direct form, as
// the emitter encodes the instruction at rip, or at the register the marker
// does not state, and with the thread pointer in that register's place; that
// of a choice between two registers is the move of the second. A step has a
// direct form where its step says, which its marker's SiteFactForm states.
MCWinCOFFStreamer::FusedSiteForm X86WinCOFFStreamer::getFusedSiteForm(
    const MCInst &Inst, const MCSubtargetInfo &STI, const PendingMarker &Site,
    unsigned RegOp) {
  FusedSiteForm Form{Site.Type};
  unsigned Opcode = Inst.getOpcode();
  if (Site.ThreadPointer >= 0)
    Form.ThreadPointerBits = uint64_t(COFF::NoSiteForm) << 5;
  const MCRegisterInfo &MRI = *getContext().getRegisterInfo();
  SmallString<16> Code;
  SmallVector<MCFixup, 2> Fixups;
  getAssembler().getEmitter().encodeInstruction(Inst, Code, Fixups, STI);
  if (Site.Use == COFF::FusedUse::Test) {
    Form.Type = Code.size() == 4 ? COFF::IMAGE_REL_LLVM_FUSED_TEST_P1
                                 : COFF::IMAGE_REL_LLVM_FUSED_TEST;
    return Form;
  }
  // An add's index states the lea's length and the constant.
  if (Site.Use == COFF::FusedUse::Add) {
    int64_t Addend = Inst.getOperand(1 + X86::AddrDisp).getImm();
    Form.Number = Code.size() | (uint32_t(Addend) << 1 ^ uint32_t(Addend >> 63))
                                    << 4;
    return Form;
  }
  if (Site.Use != COFF::FusedUse::Access && Site.Use != COFF::FusedUse::Index)
    return Form;
  // A guard's test compares its byte with zero for the je or jne after it.
  if (Site.Index > 0 && (Site.Index & COFF::SiteFactGuardTest)) {
    if (Opcode == X86::CMP8mi &&
        Inst.getOperand(X86::AddrNumOperands).isImm() &&
        !Inst.getOperand(X86::AddrNumOperands).getImm())
      GuardTested = X86::EFLAGS;
    else
      getContext().reportError(
          Site.Loc, "a guard's test is not a compare of its byte with zero");
  }

  // An instruction whose memory operand does not hold the register as one
  // of two general registers of one width states its length alone. A
  // marker's type is its family's first number, or a step's with its step.
  bool Step = COFF::getRelocFamily(Site.Type) == COFF::IMAGE_REL_LLVM_TLS_STEP;
  Form.Type = COFF::makeSite(Site.Type,
                             {{COFF::SiteField::Length, unsigned(Code.size())},
                              {COFF::SiteField::Form, COFF::NoSiteForm}});
  if (Step &&
      !COFF::getTlsStep(COFF::IMAGE_FILE_MACHINE_AMD64,
                        COFF::getSiteField(Site.Type, COFF::SiteField::Step))
           .Direct)
    return Form;
  int Mem = X86II::getMemoryOperandIdx(MCII->get(Opcode));
  // A choice between two registers states the move of its second operand to
  // its first.
  if (Opcode == X86::CMOV64rr && Step) {
    MCInst Move;
    Move.setOpcode(X86::MOV64rr);
    Move.addOperand(Inst.getOperand(0));
    Move.addOperand(Inst.getOperand(2));
    unsigned Entry = addSiteForm(Move, COFF::SiteFormBytes, 0, STI);
    if (Entry != ~0u)
      Form.FormFacts.push_back(Entry);
  }
  if (Mem < 0)
    return Form;
  bool First = RegOp == Mem + X86::AddrBaseReg;
  if ((!First && RegOp != Mem + X86::AddrIndexReg) ||
      !Inst.getOperand(Mem + X86::AddrDisp).isImm() ||
      Inst.getOperand(Mem + X86::AddrSegmentReg).getReg())
    return Form;
  MCRegister Base = Inst.getOperand(Mem + X86::AddrBaseReg).getReg();
  MCRegister Index = Inst.getOperand(Mem + X86::AddrIndexReg).getReg();
  int64_t Disp = Inst.getOperand(Mem + X86::AddrDisp).getImm();
  const MCRegisterClass &GR64 = MRI.getRegClass(X86::GR64RegClassID);
  const MCRegisterClass &GR32 = MRI.getRegClass(X86::GR32RegClassID);
  bool Is32 = GR32.contains(Base);
  const MCRegisterClass &Class = Is32 ? GR32 : GR64;
  if (!Class.contains(Base) || Base == X86::RIP || Base == X86::EIP ||
      (Index && (!Class.contains(Index) ||
                 Inst.getOperand(Mem + X86::AddrScaleAmt).getImm() != 1)))
    return Form;

  // The load of one word of a record, which the linker writes anew.
  unsigned Dest = MRI.getEncodingValue(Inst.getOperand(0).getReg());
  unsigned Word = Opcode == X86::MOV64rm ? 8 : Opcode == X86::MOV32rm ? 4 : 0;
  if (Site.Use == COFF::FusedUse::Access && !Index && !Is32 && Mem == 1 &&
      Site.Pointer && COFF::isTlsRecordPointerName(Site.Pointer->getName()) &&
      Word && COFF::getTlsRecordWordSize(Disp) == Word && Dest < 16 &&
      Code.size() >= 2 && Code.size() <= 5) {
    Form.Type = COFF::makeFusedWord(COFF::IMAGE_FILE_MACHINE_AMD64, Disp,
                                    Site.IndexedRead, Dest, Code.size());
    return Form;
  }

  MCInst Direct(Inst);
  Direct.getOperand(Mem + X86::AddrDisp) =
      MCOperand::createExpr(MCConstantExpr::create(0, getContext()));
  Direct.getOperand(Mem + X86::AddrBaseReg)
      .setReg(!Index  ? (Is32 ? X86::EIP : X86::RIP)
              : First ? Index
                      : Base);
  Direct.getOperand(Mem + X86::AddrIndexReg).setReg(MCRegister());
  // An entry past the number's room is the marker's SiteFactForm.
  unsigned Entry = addSiteForm(
      Direct, Index ? COFF::SiteFormAbs32 : COFF::SiteFormPCRel32, Disp, STI);
  Form.Type = COFF::withSiteField(Form.Type, COFF::SiteField::Form,
                                  std::min(Entry, unsigned(COFF::NoSiteForm)));
  if (Entry != ~0u && (Step || Entry >= COFF::NoSiteForm))
    Form.FormFacts.push_back(Entry);
  if (Index && Site.ThreadPointer >= 0) {
    MCRegister Tp;
    for (MCPhysReg Reg : Class)
      if (!Tp && MRI.getEncodingValue(Reg) == unsigned(Site.ThreadPointer))
        Tp = Reg;
    MCInst Onto(Inst);
    Onto.getOperand(Mem + (First ? X86::AddrIndexReg : X86::AddrBaseReg))
        .setReg(Tp);
    Entry = Tp ? addSiteForm(Onto, COFF::SiteFormBytes, 0, STI) : ~0u;
    Form.ThreadPointerBits =
        uint64_t(std::min(Entry, unsigned(COFF::NoSiteForm))) << 5;
    if (Entry != ~0u && Entry >= COFF::NoSiteForm)
      Form.FormFacts.push_back(Entry | 1 << 16);
  }
  return Form;
}

// A jmp may be deleted outside an unwind frame, and where it ends an
// epilogue whose unwinder is right with the jmp gone: version 2's, whose
// distances are relocations, and version 1's where the epilogue is one
// instruction that leaves the frame whole, `leave` or the stack adjustment
// of a frame without a push.
bool X86WinCOFFStreamer::mayDeleteJump() {
  const WinEH::FrameInfo *Frame = getCurrentWinFrameInfo();
  if (!Frame)
    return true;
  if (Frame->EpilogMap.empty() || Frame->Version > 2)
    return false;
  const WinEH::FrameInfo::Epilog &Epilog = Frame->EpilogMap.back().second;
  const MCFragment *F = getCurrentFragment();
  if (!isInEpilogCFI() && (Epilog.End->getFragment() != F ||
                           Epilog.End->getOffset() != getCurFragSize()))
    return false;
  if (Frame->Version == 2)
    return true;
  if (Epilog.Start->getFragment() == F &&
      Epilog.Start->getOffset() + 1 == getCurFragSize() &&
      F->getContents()[Epilog.Start->getOffset()] == '\xc9')
    return true;
  for (const WinEH::FrameInfo *I = Frame; I; I = I->ChainedParent)
    for (const WinEH::Instruction &Code : I->Instructions)
      if (Code.Operation == Win64EH::UOP_PushNonVol)
        return false;
  return true;
}

void X86WinCOFFStreamer::emitInstruction(const MCInst &Inst,
                                         const MCSubtargetInfo &STI) {
  if (!MCII)
    return X86_MC::emitInstruction(*this, Inst, STI);
  SaveAndRestore Line(LineLabel, true);
  unsigned Opcode = Inst.getOpcode();
  MCAsmBackend &Backend = getAssembler().getBackend();
  // The linker rewrites a marked instruction from the form its marker states,
  // and an absolute address taken into or against a register, or pushed,
  // which COFF has no 8-bit relocation for, from the forms stated of it; so
  // one the assembler could yet lengthen takes its long form now.
  MCValue Value;
  if (Backend.mayNeedRelaxation(Opcode, Inst.getOperands(), STI) &&
      ((!Markers.empty() && Opcode != X86::JMP_1 && Opcode != X86::JCC_1) ||
       (X86_MC::getAddr32Op(X86::getOpcodeForLongImmediateForm(Opcode)) &&
        Inst.getOperand(Inst.getNumOperands() - 1)
            .getExpr()
            ->evaluateAsRelocatable(Value, nullptr) &&
        Value.getAddSym() && !Value.getSubSym()))) {
    MCInst Long(Inst);
    Backend.relaxInstruction(Long, STI);
    return emitInstruction(Long, STI);
  }
  MCContext &Ctx = getContext();
  const MCInstrDesc &Desc = MCII->get(Opcode);
  beginInstruction();
  MCFragment *Frag = getCurrentFragment();
  size_t Begin = getCurFragSize();
  // The bytes that may prefix it: the prefix-only instructions directly
  // before it in its fragment, unknown where a label is among them or after
  // bytes that no instruction stated.
  unsigned Run = Labeled && PrefixRun ? -1u : PrefixRun;
  unsigned Prefixes = Follows ? Run : Begin || Run ? -1u : 0;
  if (Prefixes > Begin)
    Prefixes = -1u;
  // Whether a prefix that a direct jump may not drop is among them, and a
  // segment override but CS.
  bool KeptPrefix = false, Segment = false;
  for (char Byte :
       Frag->getContents().take_back(Prefixes == -1u ? 0 : Prefixes)) {
    KeptPrefix |= is_contained(X86::KeptPrefixes, uint8_t(Byte));
    Segment |= is_contained({0x26, 0x36, 0x3e, 0x64, 0x65}, uint8_t(Byte));
  }
  uint32_t DeadAt = std::exchange(Dead, 0);
  // The je or jne of a guard's test directly follows it, and alone reads it.
  bool Guarded = bool(std::exchange(GuardTested, MCRegister()));
  if (Guarded && (!Follows || Labeled || Opcode != X86::JCC_1 ||
                  (Inst.getOperand(1).getImm() != X86::COND_E &&
                   Inst.getOperand(1).getImm() != X86::COND_NE)))
    Ctx.reportError(Inst.getLoc(), "a guard's test is not directly before "
                                   "the je or jne that alone reads it");

  unsigned Flags = Inst.getFlags();
  // A fused site is one unit to padding, which goes before its marker. The
  // je or jne of a fused test or of a guard's, which keeps its relocation,
  // and the call of a load for one are its second instruction.
  uint16_t PrevFamily = COFF::getRelocFamily(Prev.Type);
  unsigned Part =
      Follows && (Guarded || is_contained({COFF::IMAGE_REL_LLVM_FUSED_TEST,
                                           COFF::IMAGE_REL_LLVM_FUSED_TEST_P1,
                                           COFF::IMAGE_REL_LLVM_FUSED_COMPARE,
                                           COFF::IMAGE_REL_LLVM_MEM_LOAD_CALL},
                                          PrevFamily))
          ? X86_MC::FSP_Last
          : X86_MC::FSP_None;
  unsigned RegOp;
  COFF::FusedUse Use = X86::getFusedUse(Inst, Desc, RegOp);
  selectFusedIndex(Inst, Use, RegOp);
  // A marked site is one instruction, and with its jcc two for a test.
  if (const PendingMarker *Site = getFusedSite(); Site && Use == Site->Use)
    Part = X86_MC::FSP_First |
           (Use == COFF::FusedUse::Test ||
                    (Site->Index > 0 && (Site->Index & COFF::SiteFactGuardTest))
                ? 0
                : X86_MC::FSP_Last);
  // The compare of a pointer with zero that its specifier states a fused
  // test, and the 64-bit load of one for a call, begin a site of two. The
  // object writer reports a specifier on any other form.
  bool IsCmp = Opcode == X86::CMP64mi8;
  const MCOperand *Disp =
      IsCmp || Opcode == X86::MOV64rm ? &Inst.getOperand(!IsCmp + X86::AddrDisp)
                                      : nullptr;
  auto *Pointer = Disp && Disp->isExpr()
                      ? dyn_cast<MCSymbolRefExpr>(Disp->getExpr())
                      : nullptr;
  if (Pointer && Pointer->getSpecifier() ==
                     (IsCmp ? X86::S_COFF_FUSED : X86::S_COFF_LOAD_CALL))
    Part = X86_MC::FSP_First;

  if (Prefixes)
    Flags |=
        (Prefixes <= 15 ? Prefixes << X86::IP_PREFIX_BYTES_SHIFT
                        : unsigned(X86::IP_AFTER_UNKNOWN)) |
        (KeptPrefix ? unsigned(X86::IP_PREFIX_KEPT) : 0) |
        (Prefixes == 1 && Frag->getContents().back() == '\x67'
             ? unsigned(X86::IP_AFTER_ADDR32)
             : 0);
  if ((Opcode == X86::JMP_1 || Opcode == X86::JMP64m) &&
      STI.hasFeature(X86::Is64Bit) && mayDeleteJump())
    Flags |= X86::IP_TAIL_JUMP;
  // A jmp that assembly states the jcc before it jumps over is one jump with
  // it, as one through a pointer is where no unwind frame covers it.
  if (unsigned Over = takeJumpOver();
      Over && (!Desc.isIndirectBranch() || !getCurrentWinFrameInfo()))
    Flags |= (COFF::getJump(Over).Cond + 1) << X86::IP_JUMP_OVER_SHIFT;
  // The flags that assembly states dead at an instruction are its site's to
  // state where the linker may rewrite it: at an absolute address, or at a
  // symbol of another section than a field relative to rip; and outside a
  // thread-local base's site.
  bool RipRel = false;
  const MCSymbol *Reaches = nullptr;
  for (const MCOperand &MO : Inst) {
    RipRel |= MO.isReg() && MO.getReg() == X86::RIP;
    if (MO.isExpr() && MO.getExpr()->evaluateAsRelocatable(Value, nullptr) &&
        !Value.getSubSym() &&
        (!Value.getSpecifier() || Value.getSpecifier() == X86::S_COFF_FUSED))
      Reaches = Value.getAddSym();
  }
  // So are rcx, or rax where the instruction writes rcx, which a guard that
  // keeps the flags tests with.
  bool Rewrites = !SiteInsts && Reaches &&
                  !(RipRel && Reaches->isInSection() &&
                    &Reaches->getSection() == getCurrentSectionOnly());
  if (Rewrites && (DeadAt >> 16 & 1))
    Flags |= X86::IP_FLAGS_DEAD;
  if (Rewrites && Inst.getNumOperands() && Inst.getOperand(0).isReg() &&
      (DeadAt >> (Inst.getOperand(0).getReg() == X86::RCX ? 0 : 1) & 1))
    Flags |= X86::IP_HELPER_DEAD;
  if (Flags == Inst.getFlags()) {
    X86_MC::emitInstruction(*this, Inst, STI, Part);
  } else {
    MCInst Flagged(Inst);
    Flagged.setFlags(Flags);
    X86_MC::emitInstruction(*this, Flagged, STI, Part);
  }

  MCFragment *After = getCurrentFragment();
  size_t End = getCurFragSize();
  bool IsPrefix = X86II::isPrefix(Desc.TSFlags);
  // The field of a fused read holds twice the length of the instruction seen
  // to follow it, its prefix-only instructions included, plus one where it
  // transfers control or may fuse with a branch, unless a segment override
  // but CS is among them or on it, which the linker's CS overrides would
  // contradict, or it is a fused site or a thread-local base's, whose bytes
  // the linker may change.
  if (PrevFamily == COFF::IMAGE_REL_LLVM_FUSED_READ && !IsPrefix && Follows &&
      Prefixes != -1u && !Segment && After == Frag && !SiteInsts &&
      !(Pointer && Pointer->getSpecifier() == X86::S_COFF_FUSED) &&
      X86_MC::determinePaddingPrefix(Inst, *MCII, STI) == X86::CS_Encoding) {
    bool Transfers = Desc.isBranch() || Desc.isCall() || Desc.isReturn() ||
                     X86::classifyFirstOpcodeInMacroFusion(Opcode) !=
                         X86::FirstMacroFusionInstKind::Invalid;
    // The read's site was ended already, and its field stays the linker's.
    MCFixup &Field = Prev.Frag->getFixups()[Prev.Fixup];
    bool Relaxable = Field.isLinkerRelaxable();
    Field = MCFixup::create(
        Field.getOffset(),
        MCBinaryExpr::createAdd(
            Field.getValue(),
            MCConstantExpr::create((Prefixes + End - Begin) << 1 | Transfers,
                                   Ctx),
            Ctx, Field.getLoc()),
        Field.getKind(), Field.isPCRel());
    if (Relaxable)
      Field.setLinkerRelaxable();
  }
  // The markers are fixups where the instruction begins, past any padding.
  // The instruction's site is its first fixup after them. That of a fused
  // read the next instruction completes. The forms of an absolute address are
  // stated here, with those through a register that assembly states free
  // there.
  MCFragment *In = Frag->getSize() > Begin ? Frag : After;
  size_t Site = checkFused(Inst, STI, Use, RegOp);
  uint16_t Type = Site < In->getFixups().size()
                      ? getCOFFSiteType(In->getFixups()[Site].getKind())
                      : 0;
  uint16_t Family = COFF::getRelocFamily(Type);
  MCValue Target;
  bool Named =
      Type &&
      In->getFixups()[Site].getValue()->evaluateAsRelocatable(Target,
                                                              nullptr) &&
      Target.getAddSym() && !Target.getSubSym() && !Target.getSpecifier() &&
      (COFF::isAbsoluteSite(Type) ||
       !(Target.getAddSym()->isInSection() &&
         &Target.getAddSym()->getSection() == In->getParent()));
  // Where the linker cannot give the instruction its absolute address, it
  // writes one of the forms the instruction's row says it has, reading the
  // address from the linker's word of it: a 64-bit mov's load and lea; the
  // operation on the word, or its push; or the load of the word into a
  // register that assembly states dead at the site, but the stack pointer,
  // which moves, and the instruction through that register with the rest of
  // the address. A mov of al to rax is then that of its width through the
  // register; any other adds the register to its memory operand, as its base
  // or index, where that has one register at most, of 64 bits, and no
  // segment's base.
  if (Named && COFF::hasRelocFlag(COFF::IMAGE_FILE_MACHINE_AMD64, Type,
                                  COFF::RelocFlag::Forms)) {
    MCRegister Reg = Inst.getOperand(0).isReg() ? Inst.getOperand(0).getReg()
                     : Desc.implicit_uses().empty()
                         ? MCRegister()
                         : MCRegister(Desc.implicit_uses()[0]);
    unsigned Rex2 = Inst.getFlags() & X86::IP_USE_REX2;
    int64_t Disp = Target.getConstant();
    int Mem = X86II::getMemoryOperandIdx(Desc);
    unsigned Free = Prefixes || !isInt<32>(Disp) ? 0 : DeadAt & 0xFFEF;
    MCRegister Temp;
    const MCRegisterInfo &MRI = *Ctx.getRegisterInfo();
    for (MCPhysReg R : MRI.getRegClass(X86::GR64RegClassID))
      if (Free && !Temp && MRI.getEncodingValue(R) == countr_zero(Free))
        Temp = R;
    bool Through =
        Temp &&
        (Family == COFF::IMAGE_REL_LLVM_ADDR64_MOFFS ||
         (Family == COFF::IMAGE_REL_LLVM_ADDR32_INSN && Mem >= 0 &&
          !Inst.getOperand(Mem + X86::AddrSegmentReg).getReg() &&
          !(Inst.getOperand(Mem + X86::AddrBaseReg).getReg() &&
            Inst.getOperand(Mem + X86::AddrIndexReg).getReg()) &&
          !X86_MC::is32BitMemOperand(Inst, Mem)));
    unsigned Forms[] = {~0u, ~0u};
    if (Family == COFF::IMAGE_REL_LLVM_ADDR64_REG) {
      Forms[0] = addSiteForm(getMemInst(X86::MOV64rm, Reg, X86::RIP, Rex2),
                             COFF::SiteFormWordPCRel32, Disp, STI);
      Forms[1] = addSiteForm(getMemInst(X86::LEA64r, Reg, X86::RIP, Rex2),
                             COFF::SiteFormPCRel32, Disp, STI);
    } else if (Family == COFF::IMAGE_REL_LLVM_ADDR32_REG ||
               Family == COFF::IMAGE_REL_LLVM_ADDR32_PUSH) {
      Forms[0] = addSiteForm(
          getMemInst(X86_MC::getAddr32Op(Opcode)->Load, Reg, X86::RIP, Rex2),
          COFF::SiteFormWordPCRel32, Disp, STI);
    } else if (Through) {
      MCInst Then(Inst);
      unsigned Tail = 0;
      if (Family == COFF::IMAGE_REL_LLVM_ADDR64_MOFFS) {
        static constexpr unsigned Loads[] = {X86::MOV8rm, X86::MOV16rm,
                                             X86::MOV32rm, X86::MOV64rm};
        static constexpr unsigned Stores[] = {X86::MOV8mr, X86::MOV16mr,
                                              X86::MOV32mr, X86::MOV64mr};
        unsigned Log2 = COFF::getSiteField(Type, COFF::SiteField::Width);
        Then = Desc.mayStore()
                   ? getMemInst(Stores[Log2], Desc.implicit_uses()[0], Temp, 0)
                   : getMemInst(Loads[Log2], Desc.implicit_defs()[0], Temp, 0);
      } else {
        Then.getOperand(Mem + (Then.getOperand(Mem + X86::AddrBaseReg).getReg()
                                   ? X86::AddrIndexReg
                                   : X86::AddrBaseReg))
            .setReg(Temp);
        Tail = COFF::getSiteField(Type, COFF::SiteField::After);
      }
      Then.getOperand(X86II::getMemoryOperandIdx(MCII->get(Then.getOpcode())) +
                      X86::AddrDisp) = MCOperand::createImm(Disp);
      SmallString<24> Code;
      SmallVector<MCFixup, 2> Fixups;
      MCCodeEmitter &Emitter = getAssembler().getEmitter();
      Emitter.encodeInstruction(getMemInst(X86::MOV64rm, Temp, X86::RIP, 0),
                                Code, Fixups, STI);
      size_t Load = Code.size();
      Emitter.encodeInstruction(Then, Code, Fixups, STI);
      SiteFormPiece Pieces[] = {
          {COFF::SiteFormWordInsn, COFF::IMAGE_REL_AMD64_REL32,
           StringRef(Code.data(), Load)},
          {COFF::SiteFormBytes, 0,
           StringRef(Code).slice(Load, Code.size() - Tail)},
          {COFF::SiteFormTail, Tail, {}}};
      Forms[0] = addSiteForm(ArrayRef(Pieces).take_front(Tail ? 3 : 2));
    }
    MCSymbol *At = nullptr;
    for (unsigned Form : Forms) {
      if (Form == ~0u)
        continue;
      if (!At) {
        At = Ctx.createTempSymbol();
        getAssembler().registerSymbol(*At);
        At->setFragment(In);
        At->setOffset(In->getFixups()[Site].getOffset());
      }
      getWriter().SiteFacts.push_back({At, COFF::SiteFactForm, Form});
    }
  }
  // A site of two instructions ends with its second. A prefix-only
  // instruction is part of the next, which pairs with the one before it.
  auto Before = Prev;
  finishInstruction(Inst, Part & X86_MC::FSP_Last, Frag);
  if (IsPrefix && Follows)
    Prev = Before;
  PrefixRun = !IsPrefix ? 0 : Prefixes == -1u ? Prefixes : Prefixes + 1;
}

void X86WinCOFFStreamer::emitWinEHHandlerData(SMLoc Loc) {
  MCStreamer::emitWinEHHandlerData(Loc);

  // We have to emit the unwind info now, because this directive
  // actually switches to the .xdata section.
  if (WinEH::FrameInfo *CurFrame = getCurrentWinFrameInfo()) {
    // Handlers are always associated with the parent frame.
    CurFrame = CurFrame->ChainedParent ? CurFrame->ChainedParent : CurFrame;
    EHStreamer.EmitUnwindInfo(*this, CurFrame, /* HandlerData = */ true);
  }
}

void X86WinCOFFStreamer::emitWindowsUnwindTables(WinEH::FrameInfo *Frame) {
  EHStreamer.EmitUnwindInfo(*this, Frame, /* HandlerData = */ false);
}

void X86WinCOFFStreamer::emitWindowsUnwindTables() {
  if (!getNumWinFrameInfos())
    return;
  EHStreamer.Emit(*this);
}

void X86WinCOFFStreamer::emitCVFPOData(const MCSymbol *ProcSym, SMLoc Loc) {
  X86TargetStreamer *XTS =
      static_cast<X86TargetStreamer *>(getTargetStreamer());
  XTS->emitFPOData(ProcSym, Loc);
}

void X86WinCOFFStreamer::finishImpl() {
  if (MCII) {
    Win64EH::pinFrameSections(*this);
    getWriter().stateResizableCode();
  }
  emitFrames();
  emitWindowsUnwindTables();

  MCWinCOFFStreamer::finishImpl();
}
} // namespace

MCStreamer *
llvm::createX86WinCOFFStreamer(MCContext &C, std::unique_ptr<MCAsmBackend> &&AB,
                               std::unique_ptr<MCObjectWriter> &&OW,
                               std::unique_ptr<MCCodeEmitter> &&CE) {
  return new X86WinCOFFStreamer(C, std::move(AB), std::move(CE), std::move(OW));
}
