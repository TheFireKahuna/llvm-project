//===-- X86WinCOFFStreamer.cpp - X86 Target WinCOFF Streamer ----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "TargetInfo/X86TargetInfo.h"
#include "X86BaseInfo.h"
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

using namespace llvm;

namespace {
class X86WinCOFFStreamer : public MCWinCOFFStreamer {
  Win64EH::UnwindEmitter EHStreamer;

  // A field whose number, or for a load of a symbol whose value, the next
  // instruction completes. Bound: a load of a pointer the linker binds, done
  // once that instruction is emitted; Read: it is a fused read.
  struct PendingField {
    MCFragment *Frag = nullptr;
    size_t Fixup = 0;
    bool Bound = false, Read = false;
    // The bytes of the prefix-only instructions after a bound load.
    size_t Prefixes = 0;
  };
  // What the last instruction leaves for the next. Everything but the
  // containers is only set where MCII is.
  struct {
    const MCFragment *Frag = nullptr;
    size_t End = 0;
    // The bytes of the prefix-only instructions that end where it ended, -1u
    // where a label follows them, and whether one that a direct jump may not
    // drop is among them.
    unsigned PrefixRun = 0;
    bool PrefixKept = false;
    // A fused test whose je or jne is due.
    bool Test = false;
    // The register of a load of a pointer for the call due, and of one that
    // is no fused read.
    MCRegister CallLoad, Load;
    // The label of a jcc, and of a jcc just before a jmp through a pointer
    // that no frame covers, with that jmp's field.
    const MCSymbol *Jcc = nullptr, *Over = nullptr;
    unsigned JccCond = 0, OverCond = 0;
    MCFragment *OverFrag = nullptr;
    size_t OverFixup = 0;
    PendingField Field;
    // Where the last label is.
    const MCFragment *LabelFrag = nullptr;
    size_t LabelEnd = 0;
  } Last;
  SmallVector<MCSymbol *, 2> LabelsHere;
  // Fragments that end with the load for a call, with a jmp through a pointer
  // that a jcc jumps over, and with an instruction whose number states the
  // flags dead.
  SmallPtrSet<const MCFragment *, 0> CallLoads, OverJumps;
  SmallVector<MCFragment *, 0> FlagsSites;

  uint64_t getStays(const MCFragment &F) const;
  bool mayDeleteJump();
  unsigned addSiteForm(const MCInst &I, uint64_t Piece, int64_t Disp,
                       const MCSubtargetInfo &STI);
  unsigned addRipForm(unsigned Opcode, MCRegister Reg, unsigned Flags,
                      uint64_t Piece, const MCSubtargetInfo &STI);
  void stateAbsoluteForms(const MCInst &Inst, MCFragment &F,
                          const MCFixup &Field, const MCSubtargetInfo &STI);
  FusedSiteForm getFusedSiteForm(const MCInst &Inst, const MCSubtargetInfo &STI,
                                 const PendingMarker &Site,
                                 unsigned RegOp) override;

public:
  X86WinCOFFStreamer(MCContext &C, std::unique_ptr<MCAsmBackend> AB,
                     std::unique_ptr<MCCodeEmitter> CE,
                     std::unique_ptr<MCObjectWriter> OW)
      : MCWinCOFFStreamer(C, std::move(AB), std::move(CE), std::move(OW)) {
    if (C.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment() &&
        C.getTargetTriple().isX86_64()) {
      MCII.reset(getTheX86_64Target().createMCInstrInfo());
      // The wide form: two loads, the rotate and the key's xor.
      TlsBaseInsts = 4;
      FusedForms[size_t(COFF::FusedUse::Add)] =
          "lea of a constant directly after the load of a pointer";
      FusedForms[size_t(COFF::FusedUse::Access)] =
          "load or store through a register alone";
      FusedForms[size_t(COFF::FusedUse::Index)] =
          "use of the word of a record that its fact states";
      FusedForms[size_t(COFF::FusedUse::Test)] =
          "test of a 64-bit register against itself";
    }
  }

  void reset() override {
    Last = {};
    LabelsHere.clear();
    CallLoads.clear();
    OverJumps.clear();
    FlagsSites.clear();
    MCWinCOFFStreamer::reset();
  }
  void emitInstruction(const MCInst &Inst, const MCSubtargetInfo &STI) override;
  void emitLabel(MCSymbol *Symbol, SMLoc Loc = SMLoc()) override;
  void emitWinEHHandlerData(SMLoc Loc) override;
  void emitWindowsUnwindTables(WinEH::FrameInfo *Frame) override;
  void emitWindowsUnwindTables() override;
  void emitCVFPOData(const MCSymbol *ProcSym, SMLoc Loc) override;
  void finishImpl() override;
};

// Adds \p States to the value of \p Fixup, whose field states its site.
static void addToField(MCFixup &Fixup, uint64_t States, MCContext &Ctx) {
  Fixup =
      MCFixup::create(Fixup.getOffset(),
                      MCBinaryExpr::createAdd(
                          Fixup.getValue(), MCConstantExpr::create(States, Ctx),
                          Ctx, Fixup.getLoc()),
                      Fixup.getKind(), Fixup.isPCRel());
}

// The site family of the \p Size-byte field that ends \p F, or 0.
static uint16_t getEndFamily(const MCFragment &F, unsigned Size) {
  return !F.getFixups().empty() &&
                 F.getFixups().back().getOffset() + Size == F.getSize()
             ? X86::getSiteFamily(F.getFixups().back().getKind())
             : 0;
}

static bool isMemJump(const MCFragment &F) {
  uint16_t Family = getEndFamily(F, 4);
  return Family == COFF::IMAGE_REL_LLVM_MEM_JUMP ||
         Family == COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL;
}

// A jump's target where it is a symbol of another section than \p Sec, or
// of none; with \p SameName only one of another section of Sec's name.
static bool jumpsAway(const MCInst &Jump, const MCSection &Sec, bool SameName) {
  const MCOperand &To = Jump.getOperand(0);
  auto *Ref = To.isExpr() ? dyn_cast<MCSymbolRefExpr>(To.getExpr()) : nullptr;
  if (!Ref)
    return !SameName;
  const MCSymbol &S = Ref->getSymbol();
  return !S.isInSection() ||
         (&S.getSection() != &Sec &&
          (!SameName || S.getSection().getName() == Sec.getName()));
}

// The bytes of a fragment that stay in every link: a direct call takes five
// from a load and its call, a short jmp four from one through a pointer, a
// jcc over that jmp takes the jmp whole, and padding may go.
uint64_t X86WinCOFFStreamer::getStays(const MCFragment &F) const {
  if (F.getKind() == MCFragment::FT_Align ||
      F.getKind() == MCFragment::FT_BoundaryAlign)
    return F.getFixedSize();
  return F.getSize() - (CallLoads.contains(&F) ? 5
                        : isMemJump(F)         ? OverJumps.contains(&F) ? 6 : 4
                                               : 0);
}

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
  SmallString<24> Entry;
  raw_svector_ostream OS(Entry);
  encodeULEB128(1 + !Whole + bool(Tail), OS);
  encodeULEB128(COFF::SiteFormBytes, OS);
  encodeULEB128(Head, OS);
  OS << StringRef(Code.data(), Head);
  if (!Whole) {
    encodeULEB128(Piece, OS);
    encodeSLEB128(Disp, OS);
  }
  if (Tail) {
    encodeULEB128(COFF::SiteFormTail, OS);
    encodeULEB128(Tail, OS);
  }
  return getWriter().addSiteForm(Entry);
}

// The SiteForms entry of \p Opcode with register \p Reg and a memory operand
// relative to rip, whose field is a \p Piece.
unsigned X86WinCOFFStreamer::addRipForm(unsigned Opcode, MCRegister Reg,
                                        unsigned Flags, uint64_t Piece,
                                        const MCSubtargetInfo &STI) {
  MCInst I;
  I.setOpcode(Opcode);
  I.setFlags(Flags);
  bool RegLast = Opcode == X86::TEST32mr;
  // An operation that writes its register reads it too.
  for (unsigned N = RegLast ? 0 : MCII->get(Opcode).getNumOperands() - 5; N;
       --N)
    I.addOperand(MCOperand::createReg(Reg));
  I.addOperand(MCOperand::createReg(X86::RIP));
  I.addOperand(MCOperand::createImm(1));
  I.addOperand(MCOperand::createReg(MCRegister()));
  I.addOperand(MCOperand::createExpr(MCConstantExpr::create(0, getContext())));
  I.addOperand(MCOperand::createReg(MCRegister()));
  if (RegLast)
    I.addOperand(MCOperand::createReg(Reg));
  return addSiteForm(I, Piece, 0, STI);
}

// A test's marker states its length, four bytes behind REX2. An access's or
// an index's states its length and its direct form, as the emitter encodes
// the instruction at rip, or at the register the marker does not state, and
// with the thread pointer in that register's place.
MCWinCOFFStreamer::FusedSiteForm X86WinCOFFStreamer::getFusedSiteForm(
    const MCInst &Inst, const MCSubtargetInfo &STI, const PendingMarker &Site,
    unsigned RegOp) {
  FusedSiteForm Form{Site.Type};
  // The place is loaded by a 64-bit mov and the base formed by a lea; a wide
  // word is decoded by an xor.
  unsigned Opcode = Inst.getOpcode(), Value = Site.Index & 15;
  Form.SecondStep = Value == 0 ? Opcode != X86::MOV64rm
                    : Value == COFF::SiteFactIndexPlace
                        ? Opcode != X86::LEA64r
                        : is_contained({X86::XOR64rm, X86::XOR64rr,
                                        X86::XOR64rr_REV, X86::XOR64mr},
                                       Opcode);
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
  if (Site.Use != COFF::FusedUse::Access && Site.Use != COFF::FusedUse::Index)
    return Form;

  // An instruction whose memory operand does not hold the register as one
  // of two general registers of one width states its length alone.
  uint16_t Family = Site.Use == COFF::FusedUse::Access
                        ? COFF::IMAGE_REL_LLVM_FUSED_ACCESS
                        : COFF::IMAGE_REL_LLVM_FUSED_INDEX;
  Form.Type = COFF::makeX86FusedSite(Family, Code.size(), COFF::NoSiteForm);
  int Mem = X86II::getMemoryOperandIdx(MCII->get(Opcode));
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
  Form.Type = COFF::makeX86FusedSite(
      Family, Code.size(), std::min(Entry, unsigned(COFF::NoSiteForm)));
  if (Entry != ~0u && Entry >= COFF::NoSiteForm)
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

// States the forms the linker writes for \p Inst, which takes an absolute
// address into a register at \p Field of \p F, where the address is an
// import's: the operation reading it from the linker's word, and for a
// 64-bit mov also its lea.
void X86WinCOFFStreamer::stateAbsoluteForms(const MCInst &Inst, MCFragment &F,
                                            const MCFixup &Field,
                                            const MCSubtargetInfo &STI) {
  bool Abs32 = X86::getSiteFamily(Field.getKind()) ==
               COFF::IMAGE_REL_LLVM_ADDR32_REG;
  MCRegister Reg = Inst.getOperand(0).isReg() ? Inst.getOperand(0).getReg()
                                              : MCRegister(X86::EAX);
  unsigned Flags = Inst.getFlags() & X86::IP_USE_REX2;
  MCSymbol *At = getContext().createTempSymbol();
  getAssembler().registerSymbol(*At);
  At->setFragment(&F);
  At->setOffset(Field.getOffset());
  unsigned Forms[] = {
      addRipForm(Abs32 ? X86_MC::getAddr32Op(Inst.getOpcode())->Load
                       : unsigned(X86::MOV64rm),
                 Reg, Flags, COFF::SiteFormWordPCRel32, STI),
      Abs32 ? ~0u
            : addRipForm(X86::LEA64r, Reg, Flags, COFF::SiteFormPCRel32, STI)};
  for (unsigned Form : Forms)
    if (Form != ~0u)
      getWriter().SiteFacts.push_back({At, COFF::SiteFactForm, Form});
}

// A jcc over the jmp through a pointer directly after it, to the label
// directly after that, is a conditional tail call the other way round, which
// the jmp's field states. A label between the two is another way to the jmp.
void X86WinCOFFStreamer::emitLabel(MCSymbol *Symbol, SMLoc Loc) {
  if (MCII) {
    MCFragment *F = getCurrentFragment();
    size_t At = getCurFragSize();
    if (Symbol == Last.Over && F == Last.Frag && At == Last.End) {
      addToField(Last.OverFrag->getFixups()[Last.OverFixup],
                 COFF::JumpOverJcc | Last.OverCond << COFF::JumpOverCondShift,
                 getContext());
      OverJumps.insert(Last.OverFrag);
      Last.Over = nullptr;
    }
    Last.Jcc = nullptr;
    if (Last.LabelFrag != F || Last.LabelEnd != At)
      LabelsHere.clear();
    LabelsHere.push_back(Symbol);
    Last.LabelFrag = F;
    Last.LabelEnd = At;
    if (Last.PrefixRun)
      Last.PrefixRun = -1u;
    if (Last.CallLoad)
      getContext().reportError(Loc, "label between the load of a pointer for "
                                    "a call and the call");
  }
  MCWinCOFFStreamer::emitLabel(Symbol, Loc);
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
  unsigned Opcode = Inst.getOpcode();
  MCAsmBackend &Backend = getAssembler().getBackend();
  // The linker rewrites a marked instruction from the form its marker states,
  // so one the assembler could yet lengthen takes its long form now.
  if ((FusedSite.Offset || !DerivedSites.empty()) && Opcode != X86::JMP_1 &&
      Opcode != X86::JCC_1 &&
      Backend.mayNeedRelaxation(Opcode, Inst.getOperands(), STI)) {
    MCInst Long(Inst);
    Backend.relaxInstruction(Long, STI);
    return emitInstruction(Long, STI);
  }
  MCContext &Ctx = getContext();
  const MCInstrDesc &Desc = MCII->get(Opcode);
  MCFragment *Frag = getCurrentFragment();
  size_t Begin = getCurFragSize();
  bool Follows = Frag == Last.Frag && Begin == Last.End;
  // The bytes that may prefix it: the prefix-only instructions directly
  // before it, unknown after a label or bytes that no instruction stated.
  unsigned Prefixes = Follows                   ? Last.PrefixRun
                      : Begin || Last.PrefixRun ? -1u
                                                : 0;
  const MCSymbol *Over = Follows ? Last.Jcc : nullptr;
  unsigned OverCond = Last.JccCond;
  Last.Jcc = Last.Over = nullptr;

  // A test, compare, and, add or sub writes every flag and reads none, which
  // the number of the instruction before, or the field of a load, states. A
  // lea or load so stated ends its fragment, so a linker that moves the code
  // may put code before it; a label at its end moves to the next fragment.
  X86::FirstMacroFusionInstKind Fuses =
      X86::classifyFirstOpcodeInMacroFusion(Opcode);
  bool SetsFlags = is_contained({X86::FirstMacroFusionInstKind::Test,
                                 X86::FirstMacroFusionInstKind::Cmp,
                                 X86::FirstMacroFusionInstKind::And,
                                 X86::FirstMacroFusionInstKind::AddSub},
                                Fuses);
  if (MCFragment *F =
          Last.Field.Bound ? nullptr : std::exchange(Last.Field.Frag, nullptr);
      F && Follows && SetsFlags) {
    MCFixup &Field = F->getFixups()[Last.Field.Fixup];
    unsigned Kind = Field.getKind();
    uint16_t Family = X86::getSiteFamily(Kind);
    if (Family == COFF::IMAGE_REL_LLVM_MEM_LOAD)
      addToField(Field, COFF::LoadFlagsDead, Ctx);
    else
      Field = MCFixup::create(
          Field.getOffset(), Field.getValue(),
          X86::getSiteFixupKind(X86::getSiteType(Kind) | COFF::SiteFlagsDead),
          Field.isPCRel());
    if (COFF::isSiteRegFree(X86::getSiteType(Kind)) &&
        Family != COFF::IMAGE_REL_LLVM_ADDR32_REG && F == Frag) {
      bool Labelled = Last.LabelFrag == F && Last.LabelEnd == Begin;
      FlagsSites.push_back(F);
      endResizableCode();
      Frag = getCurrentFragment();
      Begin = getCurFragSize();
      Last.Frag = Frag;
      Last.End = Begin;
      if (Labelled) {
        for (MCSymbol *Label : LabelsHere)
          if (!Label->isVariable() && Label->getFragment() == F) {
            Label->setFragment(Frag);
            Label->setOffset(Begin);
          }
        Last.LabelFrag = Frag;
        Last.LabelEnd = Begin;
      }
    }
  }

  unsigned Flags = Inst.getFlags();
  // A fused site is one unit to padding, which goes before its marker.
  unsigned Part = X86_MC::FSP_None;
  // The je or jne that alone reads a fused test follows it and keeps its
  // relocation; the load for a call is followed by the call through it.
  if (Last.Test) {
    if (Opcode == X86::JCC_1 && Follows &&
        (Inst.getOperand(1).getImm() == X86::COND_E ||
         Inst.getOperand(1).getImm() == X86::COND_NE)) {
      Part = X86_MC::FSP_Last;
      Flags |= X86::IP_TEST_JUMP;
    } else {
      Ctx.reportError(Inst.getLoc(),
                      "fused test is not followed by a je or jne");
    }
    Last.Test = false;
  }
  if (Last.CallLoad) {
    if (Opcode == X86::CALL64r && Follows && !Inst.getFlags() &&
        Inst.getOperand(0).getReg() == Last.CallLoad)
      Part = X86_MC::FSP_Last;
    else
      Ctx.reportError(Inst.getLoc(), "load of a pointer for a call is not "
                                     "followed by the call through its "
                                     "register");
    Last.CallLoad = MCRegister();
  }
  unsigned RegOp;
  COFF::FusedUse Use = X86::getFusedUse(Inst, Desc, RegOp);
  selectFusedIndex(Inst, Use, RegOp);
  // A fused add is the lea of a constant to the register the load before it
  // wrote; its marker's index states the lea's length and the constant.
  if (Use == COFF::FusedUse::Add) {
    int64_t Addend = Inst.getOperand(1 + X86::AddrDisp).getImm();
    if (!Follows || Last.Load != Inst.getOperand(0).getReg()) {
      Use = COFF::FusedUse::None;
    } else if (FusedSite.Offset && FusedSite.Use == Use) {
      SmallString<16> Code;
      SmallVector<MCFixup, 1> Fixups;
      getAssembler().getEmitter().encodeInstruction(Inst, Code, Fixups, STI);
      MCObjectStreamer::emitRelocDirective(
          *FusedSite.Offset, "IMAGE_REL_LLVM_FUSED_ADD",
          MCConstantExpr::create(
              Code.size() | (uint32_t(Addend) << 1 ^ uint32_t(Addend >> 63))
                                << 4,
              Ctx),
          FusedSite.Loc);
    }
  }
  // A marked site is one instruction, and with its jcc two for a test.
  if (FusedSite.Offset && Use == FusedSite.Use) {
    Last.Test = Use == COFF::FusedUse::Test;
    Part = X86_MC::FSP_First | (Last.Test ? 0 : X86_MC::FSP_Last);
  }
  // The compare of a pointer through rip with zero, and the 64-bit load of
  // one: a fused test or read where its specifier says so, a load for a call,
  // and a load the linker may resize where it binds the pointer, which only
  // its name tells.
  bool IsCmp = (Opcode == X86::CMP64mi8 || Opcode == X86::CMP64mi32) &&
               Inst.getOperand(X86::AddrBaseReg).getReg() == X86::RIP &&
               !Inst.getOperand(X86::AddrSegmentReg).getReg() &&
               Inst.getOperand(X86::AddrNumOperands).isImm() &&
               !Inst.getOperand(X86::AddrNumOperands).getImm();
  bool IsLoad = Opcode == X86::MOV64rm;
  const MCOperand *Disp =
      IsCmp || IsLoad ? &Inst.getOperand(IsLoad + X86::AddrDisp) : nullptr;
  auto *Pointer = Disp && Disp->isExpr()
                      ? dyn_cast<MCSymbolRefExpr>(Disp->getExpr())
                      : nullptr;
  uint16_t Spec = Pointer ? Pointer->getSpecifier() : uint16_t(X86::S_None);
  bool IsTest = IsCmp && Pointer && Spec == X86::S_COFF_FUSED;
  IsLoad = IsLoad && Pointer;
  bool Read = IsLoad && Spec == X86::S_COFF_FUSED;
  bool Rip =
      IsLoad && Inst.getOperand(1 + X86::AddrBaseReg).getReg() == X86::RIP;
  MCRegister ForCall = IsLoad && Spec == X86::S_COFF_LOAD_CALL
                           ? Inst.getOperand(0).getReg()
                           : MCRegister();
  bool Stated =
      ForCall ||
      (Rip && COFF::isBoundPointerName(Pointer->getSymbol().getName()));
  const MCSymbol *Load =
      Read || (IsLoad && Spec == X86::S_None && Rip &&
               !Inst.getOperand(1 + X86::AddrSegmentReg).getReg())
          ? &Pointer->getSymbol()
          : nullptr;
  if (IsTest || ForCall) {
    Last.Test |= IsTest;
    Part = X86_MC::FSP_First;
  }
  if (Read || IsTest)
    MovingSections.insert(getCurrentSectionOnly());
  // A xor or sub of a register from itself reads nothing of it.
  if ((Opcode == X86::XOR32rr || Opcode == X86::XOR64rr ||
       Opcode == X86::SUB32rr || Opcode == X86::SUB64rr) &&
      Inst.getOperand(1).getReg() == Inst.getOperand(2).getReg())
    for (MCRegUnit Unit :
         Ctx.getRegisterInfo()->regunits(Inst.getOperand(1).getReg()))
      RunWrites.erase(static_cast<unsigned>(Unit));
  MCSymbol *Marker = checkFused(Inst, STI, Use, RegOp, Load, Read || IsTest);

  if (Prefixes)
    Flags |= (Prefixes <= 15 ? Prefixes << X86::IP_PREFIX_BYTES_SHIFT
                             : unsigned(X86::IP_AFTER_UNKNOWN)) |
             (Last.PrefixKept ? unsigned(X86::IP_PREFIX_KEPT) : 0);
  if ((Opcode == X86::JMP_1 || Opcode == X86::JMP64m) &&
      STI.hasFeature(X86::Is64Bit) && mayDeleteJump())
    Flags |= X86::IP_TAIL_JUMP;
  if (Flags == Inst.getFlags()) {
    X86_MC::emitInstruction(*this, Inst, STI, Part, Marker);
  } else {
    MCInst Flagged(Inst);
    Flagged.setFlags(Flags);
    X86_MC::emitInstruction(*this, Flagged, STI, Part, Marker);
  }

  MCFragment *After = getCurrentFragment();
  size_t End = getCurFragSize();
  bool IsPrefix = X86II::isPrefix(Desc.TSFlags);
  // The field of a fused read holds twice the length of the instruction seen
  // to follow it, plus one where that transfers control or may fuse with a
  // branch, unless its segment override is not CS, which the linker's CS
  // overrides would contradict. A bound load's field states the flags dead
  // where that instruction writes them all and reads none.
  if (Last.Field.Frag && Last.Field.Bound) {
    bool Kept = Follows && After == Frag &&
                !is_contained({X86::SS_PREFIX, X86::DS_PREFIX, X86::ES_PREFIX,
                               X86::FS_PREFIX, X86::GS_PREFIX},
                              Opcode);
    if (Kept && IsPrefix) {
      Last.Field.Prefixes += End - Begin;
    } else if (Kept) {
      bool Transfers = Desc.isBranch() || Desc.isCall() || Desc.isReturn() ||
                       Fuses != X86::FirstMacroFusionInstKind::Invalid;
      uint64_t States = 0;
      if (Last.Field.Read &&
          X86_MC::determinePaddingPrefix(Inst, *MCII, STI) == X86::CS_Encoding)
        States = (Last.Field.Prefixes + End - Begin) << 1 | Transfers;
      if (SetsFlags)
        States |= COFF::LoadFlagsDead;
      if (States)
        addToField(Last.Field.Frag->getFixups()[Last.Field.Fixup], States, Ctx);
    }
    if (!Kept || !IsPrefix)
      Last.Field.Frag = nullptr;
  }
  // A load of a pointer, and a lea, a load or an absolute address into a
  // register of a symbol this section does not define, whose number or field
  // the next instruction completes; and a mov of a 64-bit absolute address,
  // whose fragment ended with it.
  uint16_t Family = getEndFamily(*After, 4);
  size_t LastFixup = After->getFixups().size() - 1;
  bool Abs = Family == COFF::IMAGE_REL_LLVM_ADDR32_REG;
  MCValue Target;
  // Only a load the emitter typed MEM_LOAD has a field that holds no addend.
  if ((Read || Stated) && Family == COFF::IMAGE_REL_LLVM_MEM_LOAD)
    Last.Field = {After, LastFixup, true, Read};
  else if (After == Frag &&
           (Family == COFF::IMAGE_REL_LLVM_LEA ||
            Family == COFF::IMAGE_REL_LLVM_MEM_LOAD_OFF ||
            Family == COFF::IMAGE_REL_LLVM_LEA_NARROW || Abs ||
            Family == COFF::IMAGE_REL_LLVM_MEM_LOAD) &&
           After->getFixups().back().getValue()->evaluateAsRelocatable(
               Target, nullptr) &&
           Target.getAddSym() && !Target.getSubSym() &&
           !Target.getSpecifier() &&
           (Abs || !(Target.getAddSym()->isInSection() &&
                     &Target.getAddSym()->getSection() == After->getParent())))
    Last.Field = {After, LastFixup};
  else if (After != Frag &&
           getEndFamily(*Frag, 8) == COFF::IMAGE_REL_LLVM_ADDR64_REG)
    Last.Field = {Frag, Frag->getFixups().size() - 1};
  if (Family == COFF::IMAGE_REL_LLVM_ADDR32_REG)
    stateAbsoluteForms(Inst, *After, After->getFixups().back(), STI);
  else if (After != Frag &&
           getEndFamily(*Frag, 8) == COFF::IMAGE_REL_LLVM_ADDR64_REG)
    stateAbsoluteForms(Inst, *Frag, Frag->getFixups().back(), STI);
  // A site of several instructions ends with its last; the emitter states
  // the others the linker may resize but a load.
  if (ForCall)
    CallLoads.insert(After);
  finishInstruction(Stated || Read || (Part & X86_MC::FSP_Last), Frag);
  Last.Load = Load && !Read ? Inst.getOperand(0).getReg() : MCRegister();
  if (Opcode == X86::JCC_1 && Inst.getOperand(0).isExpr()) {
    if (auto *To = dyn_cast<MCSymbolRefExpr>(Inst.getOperand(0).getExpr())) {
      Last.Jcc = &To->getSymbol();
      Last.JccCond = Inst.getOperand(1).getImm();
    }
  } else if (Over && !getCurrentWinFrameInfo() && !Frag->getFixups().empty() &&
             X86::getSiteFamily(Frag->getFixups().back().getKind()) ==
                 COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL) {
    Last.Over = Over;
    Last.OverCond = OverCond;
    Last.OverFrag = Frag;
    Last.OverFixup = Frag->getFixups().size() - 1;
  }
  // A prefix-only instruction is one byte, which a direct jump may drop
  // unless it is fs, gs, an operand or address size, lock or rep.
  Last.PrefixKept =
      IsPrefix &&
      ((Prefixes && Last.PrefixKept) ||
       is_contained(X86::KeptPrefixes,
                    uint8_t(getCurFragSize()
                                ? getCurrentFragment()->getContents().back()
                                : 0)));
  Last.PrefixRun = !IsPrefix ? 0 : Prefixes == -1u ? Prefixes : Prefixes + 1;
  Last.Frag = getCurrentFragment();
  Last.End = getCurFragSize();
  Last.CallLoad = ForCall;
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
  if (Last.Test)
    getContext().reportError(SMLoc(),
                             "fused test is not followed by a je or jne");
  if (Last.CallLoad)
    getContext().reportError(SMLoc(), "load of a pointer for a call is not "
                                      "followed by the call through its "
                                      "register");
  // A section with no site that moves code the linker only compacts: it
  // writes a direct call over a load and its call, deletes a jmp to another
  // section at the section's end, and chooses the width of the jumps layout
  // leaves to it. Only those fragments are the linker's there; code goes
  // before a lea or load whose flags are dead only where the code moves.
  for (MCFragment *F : FlagsSites) {
    MCSection *Sec = F->getParent();
    if (MovingSections.contains(Sec))
      continue;
    F->setLinkerRelaxable(false);
    if (none_of(*Sec,
                [](const MCFragment &G) { return G.isLinkerRelaxable(); }))
      Sec->setFirstLinkerRelaxable(-1u);
  }
  // An instruction that layout relaxes into one taking an absolute address
  // into a register states its forms here, at its field in the long form,
  // which it takes where the address needs a relocation, as COFF has no 8-bit
  // absolute one.
  for (MCSection &Sec : getAssembler())
    for (MCFragment &F : Sec) {
      if (!MCII || F.getKind() != MCFragment::FT_Relaxable)
        continue;
      MCInst Long = F.getInst();
      const MCSubtargetInfo &STI = *F.getSubtargetInfo();
      getAssembler().getBackend().relaxInstruction(Long, STI);
      const MCOperand &Imm = Long.getOperand(Long.getNumOperands() - 1);
      MCValue Value;
      if (!X86_MC::getAddr32Op(Long.getOpcode()) || !Imm.isExpr() ||
          !Imm.getExpr()->evaluateAsRelocatable(Value, nullptr) ||
          !Value.getAddSym() || Value.getSubSym())
        continue;
      SmallString<16> Code;
      SmallVector<MCFixup, 1> Fixups;
      getAssembler().getEmitter().encodeInstruction(Long, Code, Fixups, STI);
      for (MCFixup Field : Fixups)
        if (X86::getSiteFamily(Field.getKind()) ==
            COFF::IMAGE_REL_LLVM_ADDR32_REG) {
          Field.setOffset(F.getFixedSize() + Field.getOffset());
          stateAbsoluteForms(Long, F, Field, STI);
        }
    }
  for (MCSection &Sec : getAssembler()) {
    if (!MCII || !Sec.isLinkerRelaxable() || MovingSections.contains(&Sec))
      continue;
    MCFragment *Last = nullptr;
    unsigned First = -1u;
    uint64_t After = 0;
    for (MCFragment &F : Sec) {
      F.setLinkerRelaxable(CallLoads.contains(&F));
      if (F.isLinkerRelaxable())
        First = std::min(First, F.getLayoutOrder());
      if (F.getKind() != MCFragment::FT_Data || F.getSize())
        Last = &F;
      After += getStays(F);
    }
    // A jump to another section of this name, and one through a pointer the
    // linker may bind, reach with 8 bits where the linker lays the target
    // near, so its width is the linker's where at most that reach stays
    // between it and the section's end.
    for (MCFragment &F : Sec) {
      After -= getStays(F);
      if (After > 127)
        continue;
      bool Far =
          F.getKind() == MCFragment::FT_Relaxable &&
                  (F.getOpcode() == X86::JMP_1 || F.getOpcode() == X86::JCC_1)
              ? jumpsAway(F.getInst(), Sec, true)
              : isMemJump(F);
      if (Far) {
        F.setLinkerRelaxable();
        First = std::min(First, F.getLayoutOrder());
      }
    }
    // The section ends with a tail jump to another section.
    bool Tail = Last && any_of(Last->getFixups(), [](const MCFixup &Fixup) {
                  uint16_t Family = X86::getSiteFamily(Fixup.getKind());
                  return Family == COFF::IMAGE_REL_LLVM_BRANCH_TAIL ||
                         Family == COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL;
                });
    if (Last && Last->getKind() == MCFragment::FT_Relaxable &&
        (Last->getInst().getFlags() & X86::IP_TAIL_JUMP))
      Tail = jumpsAway(Last->getInst(), Sec, false);
    if (Tail)
      Last->setLinkerRelaxable();
    Sec.setFirstLinkerRelaxable(Tail ? std::min(First, Last->getLayoutOrder())
                                     : First);
    // A jump to another section may yet be the linker's to narrow.
    getWriter().Spans[{&Sec, &Sec}];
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
