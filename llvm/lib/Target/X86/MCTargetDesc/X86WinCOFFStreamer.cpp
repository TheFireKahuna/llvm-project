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
#include "llvm/ADT/SaveAndRestore.h"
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

  // The field of a load of a pointer the linker binds, whose value the next
  // instruction completes; Read: it is a fused read.
  struct PendingField {
    MCFragment *Frag = nullptr;
    size_t Fixup = 0;
    bool Read = false;
    // The bytes of the prefix-only instructions after the load.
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
  } Last;
  // A site whose flags, and for a form through a register of its choice its
  // registers, the instructions from it on decide (see emitInstruction); with
  // Label, the flags after a label of assembly; with Loop, the flags after an
  // instruction with a one-byte distance only, or at its target.
  struct Scan {
    MCFragment *Frag;
    size_t Fixup;
    // Where the next instruction of its path begins, or the label ahead of
    // the jump it follows there.
    const MCFragment *At;
    size_t End;
    const MCSymbol *To = nullptr;
    unsigned Left = 32;
    bool Followed = false;
    // Of the flags that dec writes (bit 0) and CF (bit 1), those it has seen
    // neither read nor written, and those written first.
    uint8_t FlagsOpen = 3, FlagsDead = 0;
    // Of the 16 registers by their encoding, those it has seen neither read
    // nor written whole, and those written whole first.
    uint16_t Open = 0, Dead = 0;
    // The site's instruction, where its form needs such a register.
    MCInst Inst;
    const MCSubtargetInfo *STI = nullptr;
    const MCSymbol *Label = nullptr;
    int Loop = -1;
  };
  SmallVector<Scan, 0> Scans;
  // The flags proved dead after a label of assembly, and of an instruction
  // with a one-byte distance only whose wide form may write some, what the
  // scans after it and at its target still have to prove: its fragment, its
  // op where they are dead, those flags and the scans left.
  DenseMap<const MCSymbol *, uint8_t> LabelFlags;
  struct LoopProof {
    MCFragment *Frag;
    unsigned DeadOp;
    uint8_t Flags, Left;
    bool Dead;
  };
  SmallVector<LoopProof, 0> LoopProofs;

  bool mayDeleteJump();
  using MCWinCOFFStreamer::addSiteForm;
  unsigned addSiteForm(const MCInst &I, uint64_t Piece, int64_t Disp,
                       const MCSubtargetInfo &STI, unsigned *Size = nullptr);
  MCInst getMemInst(unsigned Opcode, MCRegister Reg, MCRegister Base,
                    unsigned Flags) const;
  void stateAbsoluteForms(const MCInst &Inst, MCFragment &F,
                          const MCFixup &Field, const MCSubtargetInfo &STI,
                          MCRegister Temp = MCRegister());
  void finishScan(const Scan &S);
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
    Scans.clear();
    LabelFlags.clear();
    LoopProofs.clear();
    MCWinCOFFStreamer::reset();
  }
  void emitInstruction(const MCInst &Inst, const MCSubtargetInfo &STI) override;
  void emitLabel(MCSymbol *Symbol, SMLoc Loc = SMLoc()) override;
  void emitCodeAlignment(Align Alignment, const MCSubtargetInfo &STI,
                         unsigned MaxBytesToEmit = 0) override;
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

// The SiteForms entry of \p I as the emitter encodes it: its bytes up to its
// first fixup's 32-bit field, that field as \p Piece with \p Disp and the
// count of the bytes after it, or with SiteFormBytes all its bytes; ~0u where
// it has none.
unsigned X86WinCOFFStreamer::addSiteForm(const MCInst &I, uint64_t Piece,
                                         int64_t Disp,
                                         const MCSubtargetInfo &STI,
                                         unsigned *Size) {
  SmallString<16> Code;
  SmallVector<MCFixup, 2> Fixups;
  getAssembler().getEmitter().encodeInstruction(I, Code, Fixups, STI);
  if (Size)
    *Size = Code.size();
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

// States the forms the linker writes for \p Inst where it cannot give it its
// absolute address, which \p Field of \p F holds: the operation reading the
// address from the linker's word, or pushing that word, and for a 64-bit mov
// also its lea; or the load of the word of the address's symbol into \p Temp,
// a register free at the site, and the instruction through \p Temp with the
// rest of the address.
void X86WinCOFFStreamer::stateAbsoluteForms(const MCInst &Inst, MCFragment &F,
                                            const MCFixup &Field,
                                            const MCSubtargetInfo &STI,
                                            MCRegister Temp) {
  uint16_t Type = X86::getSiteType(Field.getKind());
  const MCInstrDesc &Desc = MCII->get(Inst.getOpcode());
  MCValue Target;
  if (!Field.getValue()->evaluateAsRelocatable(Target, nullptr) ||
      !Target.getAddSym() || Target.getSubSym())
    return;
  MCRegister Reg = Inst.getOperand(0).isReg() ? Inst.getOperand(0).getReg()
                   : Desc.implicit_uses().empty()
                       ? MCRegister()
                       : MCRegister(Desc.implicit_uses()[0]);
  unsigned Flags = Inst.getFlags() & X86::IP_USE_REX2;
  MCSymbol *At = getContext().createTempSymbol();
  getAssembler().registerSymbol(*At);
  At->setFragment(&F);
  At->setOffset(Field.getOffset());
  unsigned Forms[] = {~0u, ~0u}, Sizes[] = {0, 0};
  if (COFF::getRelocFamily(Type) == COFF::IMAGE_REL_LLVM_ADDR64_REG) {
    Forms[0] = addSiteForm(getMemInst(X86::MOV64rm, Reg, X86::RIP, Flags),
                           COFF::SiteFormWordPCRel32, Target.getConstant(),
                           STI, &Sizes[0]);
    Forms[1] = addSiteForm(getMemInst(X86::LEA64r, Reg, X86::RIP, Flags),
                           COFF::SiteFormPCRel32, Target.getConstant(), STI,
                           &Sizes[1]);
  } else if (!Temp) {
    Forms[0] = addSiteForm(
        getMemInst(X86_MC::getAddr32Op(Inst.getOpcode())->Load, Reg, X86::RIP,
                   Flags),
        COFF::SiteFormWordPCRel32, Target.getConstant(), STI, &Sizes[0]);
  } else {
    // A mov of al to rax is that of its width through the register; any
    // other adds the register to its memory operand, as its base or index.
    MCInst Then(Inst);
    unsigned Tail = 0;
    if (COFF::getRelocFamily(Type) == COFF::IMAGE_REL_LLVM_ADDR64_MOFFS) {
      static constexpr unsigned Loads[] = {X86::MOV8rm, X86::MOV16rm,
                                           X86::MOV32rm, X86::MOV64rm};
      static constexpr unsigned Stores[] = {X86::MOV8mr, X86::MOV16mr,
                                            X86::MOV32mr, X86::MOV64mr};
      unsigned Log2 = (Type - COFF::IMAGE_REL_LLVM_ADDR64_MOFFS) >> 1 & 3;
      Then = Desc.mayStore()
                 ? getMemInst(Stores[Log2], Desc.implicit_uses()[0], Temp, 0)
                 : getMemInst(Loads[Log2], Desc.implicit_defs()[0], Temp, 0);
    } else {
      int Mem = X86II::getMemoryOperandIdx(Desc);
      Then.getOperand(Mem + (Then.getOperand(Mem + X86::AddrBaseReg).getReg()
                                 ? X86::AddrIndexReg
                                 : X86::AddrBaseReg))
          .setReg(Temp);
      Tail = COFF::getRel32Insn(Type).After;
    }
    Then.getOperand(X86II::getMemoryOperandIdx(MCII->get(Then.getOpcode())) +
                    X86::AddrDisp) = MCOperand::createImm(Target.getConstant());
    SmallString<24> Code;
    SmallVector<MCFixup, 2> Fixups;
    MCCodeEmitter &Emitter = getAssembler().getEmitter();
    Emitter.encodeInstruction(getMemInst(X86::MOV64rm, Temp, X86::RIP, 0), Code,
                              Fixups, STI);
    size_t Load = Code.size();
    Emitter.encodeInstruction(Then, Code, Fixups, STI);
    SiteFormPiece Pieces[] = {
        {COFF::SiteFormWordInsn, COFF::IMAGE_REL_AMD64_REL32,
         StringRef(Code.data(), Load)},
        {COFF::SiteFormBytes, 0,
         StringRef(Code).slice(Load, Code.size() - Tail)},
        {COFF::SiteFormTail, Tail, {}}};
    Forms[0] = addSiteForm(ArrayRef(Pieces).take_front(Tail ? 3 : 2));
    Sizes[0] = Code.size();
  }
  // The linker writes the instruction as it is or in one of its forms, so
  // the fragment the instruction ends is one whose size the linker chooses,
  // by as much as the forms differ from it.
  COFF::SiteExtent Site =
      COFF::getSiteExtent(COFF::IMAGE_FILE_MACHINE_AMD64, Type);
  unsigned Own = Site.Before + Site.After, Least = Own, Most = Own;
  for (unsigned I = 0; I != 2; ++I) {
    if (Forms[I] == ~0u)
      continue;
    getWriter().SiteFacts.push_back({At, COFF::SiteFactForm, Forms[I]});
    Least = std::min(Least, Sizes[I]);
    Most = std::max(Most, Sizes[I]);
  }
  F.setLinkerSizes(F.getLinkerGoes() + Own - Least,
                   F.getLinkerGrows() + Most - Own);
}

// A jcc over the jmp directly after it, to the label directly after that,
// is one jump with it, the other way round: a conditional tail call where
// the jmp is through a pointer, which the jmp's type states. A label between
// the two is another way to the jmp. A scan that follows a jump to the label
// goes on from it in its section, and the flags after a label of assembly
// are scanned for a jump with a one-byte distance only to come.
void X86WinCOFFStreamer::emitLabel(MCSymbol *Symbol, SMLoc Loc) {
  if (MCII && !LineLabel) {
    MCFragment *F = getCurrentFragment();
    size_t At = getCurFragSize();
    for (Scan &S : Scans)
      if (S.To == Symbol) {
        S.To = nullptr;
        S.At = F;
        S.End = At;
        if (F->getParent() != S.Frag->getParent())
          S.Left = 0;
      }
    if (Loc.isValid() && F->getParent()->isText()) {
      Scans.push_back({F, 0, F, At});
      Scans.back().Label = Symbol;
    }
    if (Symbol == Last.Over && F == Last.Frag && At == Last.End) {
      if (Last.OverFrag->getKind() != MCFragment::FT_Relaxable) {
        MCFixup &Jump = Last.OverFrag->getFixups()[Last.OverFixup];
        Jump = MCFixup::create(Jump.getOffset(), Jump.getValue(),
                               Jump.getKind() + 4 * (1 + Last.OverCond),
                               Jump.isPCRel());
      }
      getWriter().SpanJumpOps[Last.OverFrag] =
          COFF::SpanOpJccOverJmp + Last.OverCond;
      Last.Over = nullptr;
    }
    Last.Jcc = nullptr;
    if (Last.PrefixRun)
      Last.PrefixRun = -1u;
    if (Last.CallLoad)
      getContext().reportError(Loc, "label between the load of a pointer for "
                                    "a call and the call");
  }
  MCWinCOFFStreamer::emitLabel(Symbol, Loc);
}

// Padding is of no-operations, which a scan passes over.
void X86WinCOFFStreamer::emitCodeAlignment(Align Alignment,
                                           const MCSubtargetInfo &STI,
                                           unsigned MaxBytesToEmit) {
  const MCFragment *F = getCurrentFragment();
  size_t At = getCurFragSize();
  MCWinCOFFStreamer::emitCodeAlignment(Alignment, STI, MaxBytesToEmit);
  for (Scan &S : Scans)
    if (S.At == F && S.End == At) {
      S.At = getCurrentFragment();
      S.End = getCurFragSize();
    }
}

// States what a scan proved: the flags dead after a label, or after an
// instruction with a one-byte distance only and at its target, which then
// takes the op of its wide form that writes them; or the flags dead at its
// site, and a form through a register free there.
void X86WinCOFFStreamer::finishScan(const Scan &S) {
  if (S.Label) {
    if (S.FlagsDead)
      LabelFlags[S.Label] = S.FlagsDead;
    return;
  }
  if (S.Loop >= 0) {
    LoopProof &P = LoopProofs[S.Loop];
    P.Dead &= (S.FlagsDead & P.Flags) == P.Flags;
    if (!--P.Left && P.Dead)
      getWriter().SpanJumpOps[P.Frag] = P.DeadOp;
    return;
  }
  MCFixup &Field = S.Frag->getFixups()[S.Fixup];
  uint16_t Type = X86::getSiteType(Field.getKind());
  uint16_t Family = COFF::getRelocFamily(Type);
  bool FlagsDead = S.FlagsDead == 3;
  if (FlagsDead && (Family == COFF::IMAGE_REL_LLVM_MEM_LOAD ||
                    Family == COFF::IMAGE_REL_LLVM_FUSED_READ))
    addToField(Field, COFF::LoadFlagsDead, getContext());
  else if (FlagsDead)
    Field = MCFixup::create(
        Field.getOffset(), Field.getValue(),
        X86::getSiteFixupKind(
            Type | (Family == COFF::IMAGE_REL_LLVM_ADDR64_MOFFS
                        ? unsigned(COFF::MoffsFlagsDead)
                        : unsigned(COFF::SiteFlagsDead))),
        Field.isPCRel());
  // The stack pointer moves, and is no register to load.
  unsigned Free = S.Dead & ~(1u << 4);
  if (!Free || !S.Inst.getOpcode())
    return;
  const MCRegisterInfo &MRI = *getContext().getRegisterInfo();
  MCRegister Temp;
  for (MCPhysReg Reg : MRI.getRegClass(X86::GR64RegClassID))
    if (!Temp && MRI.getEncodingValue(Reg) == countr_zero(Free))
      Temp = Reg;
  stateAbsoluteForms(S.Inst, *S.Frag, Field, *S.STI, Temp);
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
      (((FusedSite.Offset || !DerivedSites.empty()) && Opcode != X86::JMP_1 &&
        Opcode != X86::JCC_1) ||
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
  // A xor or sub of a register from itself reads nothing of it.
  if ((Opcode == X86::XOR32rr || Opcode == X86::XOR64rr ||
       Opcode == X86::SUB32rr || Opcode == X86::SUB64rr) &&
      Inst.getOperand(1).getReg() == Inst.getOperand(2).getReg())
    for (MCRegUnit Unit :
         Ctx.getRegisterInfo()->regunits(Inst.getOperand(1).getReg()))
      RunWrites.erase(static_cast<unsigned>(Unit));
  MCSymbol *Marker = checkFused(Inst, STI, Use, RegOp, Load, Read || IsTest);

  // What the instruction does to a scan of what is dead at a site before it,
  // or at its own. It reads the flags, or writes every one and reads none as
  // an operation of arithmetic or logic, a test, a multiply or a divide, a
  // bit count or scan, a cmpxchg or xadd, and a shift by a count that is not
  // 0 do; an inc or dec writes all but CF; a rotate, a bit test, and a shift
  // by cl or by 0 leave some. A fused test or compare proves nothing, since
  // the linker may delete it. Of the 16 registers it reads some and writes
  // some whole, a write of 32 bits clearing the rest.
  uint64_t TSFlags = Desc.TSFlags;
  uint8_t Op = X86II::getBaseOpcodeFor(TSFlags);
  unsigned Form = TSFlags & X86II::FormMask;
  bool ReadsFlags = is_contained(Reads, MCRegister(X86::EFLAGS));
  bool Shift = (Op == 0xC0 || Op == 0xC1 || Op == 0xD0 || Op == 0xD1) &&
               ((Form >= X86II::MRM4r && Form <= X86II::MRM7r) ||
                (Form >= X86II::MRM4m && Form <= X86II::MRM7m)) &&
               (Op >= 0xD0 ||
                (Inst.getOperand(Inst.getNumOperands() - 1).isImm() &&
                 Inst.getOperand(Inst.getNumOperands() - 1).getImm() &
                     (TSFlags & X86II::REX_W ? 63 : 31)));
  bool WritesFlags =
      !ReadsFlags && Desc.hasImplicitDefOfPhysReg(X86::EFLAGS) &&
      (TSFlags & X86II::EncodingMask) == X86II::LEGACY &&
      ((TSFlags & X86II::OpMapMask) == X86II::OB
           ? (Op < 0x40 && (Op & 7) < 6) || (Op >= 0x80 && Op <= 0x85) ||
                 is_contained({0x69, 0x6B, 0xA8, 0xA9, 0xF6, 0xF7}, Op) ||
                 Shift
           : (TSFlags & X86II::OpMapMask) == X86II::TB &&
                 is_contained({0xAF, 0xB0, 0xB1, 0xB8, 0xBC, 0xBD, 0xC0, 0xC1},
                              Op));
  bool IncDec =
      !ReadsFlags && (TSFlags & X86II::EncodingMask) == X86II::LEGACY &&
      (TSFlags & X86II::OpMapMask) == X86II::OB && (Op == 0xFE || Op == 0xFF) &&
      (Form == X86II::MRM0r || Form == X86II::MRM1r || Form == X86II::MRM0m ||
       Form == X86II::MRM1m);
  const MCRegisterInfo &MRI = *Ctx.getRegisterInfo();
  uint16_t ReadRegs = 0, WholeRegs = 0;
  for (bool Writing : {false, true})
    for (MCRegister Reg : Writing ? Writes : Reads) {
      MCRegister Reg64 = getX86SubSuperRegister(Reg, 64);
      unsigned Bit = Reg64 && MRI.getEncodingValue(Reg64) < 16
                         ? 1u << MRI.getEncodingValue(Reg64)
                         : 0;
      if (!Writing)
        ReadRegs |= Bit;
      else if (Reg64 == Reg || getX86SubSuperRegister(Reg, 32) == Reg)
        WholeRegs |= Bit;
    }
  // A call or return ends the path, and proves the flags dead by the calling
  // convention where the compiler emitted it, as does a tail jump: one
  // through a pointer, or to a symbol that is no label of the function's. A
  // jmp to a label ahead is followed once; any other transfer ends the path.
  auto *Jump = (Opcode == X86::JMP_1 || Opcode == X86::JMP_4) &&
                       Inst.getOperand(0).isExpr()
                   ? dyn_cast<MCSymbolRefExpr>(Inst.getOperand(0).getExpr())
                   : nullptr;
  bool Calls =
      !Inst.getLoc().isValid() &&
      (Desc.isCall() || Desc.isReturn() ||
       (Jump && !Jump->getSymbol().isTemporary()) ||
       (Opcode == X86::JMP64m &&
        Inst.getOperand(X86::AddrBaseReg).getReg() == X86::RIP));
  const MCSymbol *Ahead = Jump && Jump->getSymbol().isTemporary() &&
                                  Jump->getSymbol().isUndefined()
                              ? &Jump->getSymbol()
                              : nullptr;
  bool Stops = Desc.isBranch() || Desc.isCall() || Desc.isReturn() ||
               Desc.isBarrier() || Desc.isTrap() || Last.Test;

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
  // overrides would contradict.
  if (Last.Field.Frag) {
    bool Kept = Follows && After == Frag &&
                !is_contained({X86::SS_PREFIX, X86::DS_PREFIX, X86::ES_PREFIX,
                               X86::FS_PREFIX, X86::GS_PREFIX},
                              Opcode);
    if (Kept && IsPrefix) {
      Last.Field.Prefixes += End - Begin;
    } else if (Kept && Last.Field.Read &&
               X86_MC::determinePaddingPrefix(Inst, *MCII, STI) ==
                   X86::CS_Encoding) {
      bool Transfers = Desc.isBranch() || Desc.isCall() || Desc.isReturn() ||
                       X86::classifyFirstOpcodeInMacroFusion(Opcode) !=
                           X86::FirstMacroFusionInstKind::Invalid;
      addToField(Last.Field.Frag->getFixups()[Last.Field.Fixup],
                 (Last.Field.Prefixes + End - Begin) << 1 | Transfers, Ctx);
    }
    if (!Kept || !IsPrefix)
      Last.Field.Frag = nullptr;
  }
  // The instruction's site is its first fixup. That of the load of a pointer
  // the linker binds the next instruction completes. A scan decides the
  // flags at it, but for a call's or in a thread-local base, which keep
  // their forms, and at a lea or load of a symbol this section does not
  // define or an absolute address of one, and a register free there where
  // its form loads the address into one; a lea or load into a register it
  // overwrites ends its fragment for code before it. The forms of any other
  // absolute address are stated here.
  MCFragment *In = Frag->getSize() > Begin ? Frag : After;
  size_t From = In == Frag ? Begin : 0;
  size_t Site = partition_point(In->getFixups(),
                                [&](const MCFixup &F) {
                                  return F.getOffset() < From;
                                }) -
                In->getFixups().begin();
  uint16_t Type = Site < In->getFixups().size()
                      ? X86::getSiteType(In->getFixups()[Site].getKind())
                      : 0;
  uint16_t Family = COFF::getRelocFamily(Type);
  // An instruction that holds a symbol's field and uses the stack pointer
  // runs nowhere but where it is. The place before it is stated, so that
  // the linker may put there the call of what the instruction waits for.
  bool Stack = Family == COFF::IMAGE_REL_LLVM_ADDR32_IMM
                   ? COFF::getAddr32Imm(Type).Stack
                   : (COFF::isRel32Insn(Type) ||
                      Family == COFF::IMAGE_REL_LLVM_ADDR32_INSN) &&
                         COFF::getRel32Insn(Type).Stack;
  if (Stack) {
    MCSymbol *At = Ctx.createTempSymbol();
    getAssembler().registerSymbol(*At);
    At->setFragment(In);
    At->setOffset(From);
    MCObjectStreamer::emitRelocDirective(*MCSymbolRefExpr::create(At, Ctx),
                                         "IMAGE_REL_LLVM_INSERT",
                                         MCConstantExpr::create(0, Ctx),
                                         Inst.getLoc());
  }
  MCValue Target;
  bool Bound = (Read || Stated) && Family == COFF::IMAGE_REL_LLVM_MEM_LOAD;
  bool Named =
      Type &&
      In->getFixups()[Site].getValue()->evaluateAsRelocatable(Target,
                                                              nullptr) &&
      Target.getAddSym() && !Target.getSubSym() && !Target.getSpecifier() &&
      (COFF::isAbsoluteSite(Type) ||
       !(Target.getAddSym()->isInSection() &&
         &Target.getAddSym()->getSection() == In->getParent()));
  bool Decided =
      !SiteInsts &&
      ((Bound && !ForCall) ||
       (Named && is_contained({COFF::IMAGE_REL_LLVM_LEA,
                               COFF::IMAGE_REL_LLVM_MEM_LOAD,
                               COFF::IMAGE_REL_LLVM_MEM_LOAD_OFF,
                               COFF::IMAGE_REL_LLVM_LEA_NARROW,
                               COFF::IMAGE_REL_LLVM_ADDR32_REG,
                               COFF::IMAGE_REL_LLVM_ADDR64_REG,
                               COFF::IMAGE_REL_LLVM_ADDR64_MOFFS},
                              Family)));
  bool Split = Decided && !Bound && COFF::isSiteRegFree(Type) &&
               Family != COFF::IMAGE_REL_LLVM_ADDR32_REG &&
               Family != COFF::IMAGE_REL_LLVM_ADDR64_REG &&
               !(Part & X86_MC::FSP_Last);
  // Of a memory operand at the address, one register at most is added to it,
  // of 64 bits, with no segment's base.
  int Mem = X86II::getMemoryOperandIdx(Desc);
  bool Temp =
      Named && !Prefixes && isInt<32>(Target.getConstant()) &&
      (Family == COFF::IMAGE_REL_LLVM_ADDR64_MOFFS ||
       (Family == COFF::IMAGE_REL_LLVM_ADDR32_INSN && Mem >= 0 &&
        !Inst.getOperand(Mem + X86::AddrSegmentReg).getReg() &&
        !(Inst.getOperand(Mem + X86::AddrBaseReg).getReg() &&
          Inst.getOperand(Mem + X86::AddrIndexReg).getReg()) &&
        !X86_MC::is32BitMemOperand(Inst, Mem)));
  if (Bound)
    Last.Field = {In, Site, Read};
  if (Decided || Temp) {
    Scans.push_back({In, Site, Frag, Begin});
    Scans.back().FlagsOpen = Decided ? 3 : 0;
    Scans.back().Open = Temp ? 0xFFFF : 0;
    if (Temp) {
      Scans.back().Inst = Inst;
      Scans.back().STI = &STI;
    }
  }
  // An instruction that states forms of other sizes, now or once a register
  // is found free for one, ends its fragment for the linker.
  bool Formed = Family == COFF::IMAGE_REL_LLVM_ADDR32_REG ||
                Family == COFF::IMAGE_REL_LLVM_ADDR32_PUSH ||
                Family == COFF::IMAGE_REL_LLVM_ADDR64_REG;
  if (Formed)
    stateAbsoluteForms(Inst, *In, In->getFixups()[Site], STI);
  // Each scan reads its path's instructions in turn, the site's own first,
  // to at most 32: flags at the first that reads any or writes them, and a
  // register at the first that reads it or writes it whole. Bytes that are
  // not its next instruction end the path undecided.
  for (Scan &S : Scans) {
    if (S.To)
      continue;
    if (S.At != Frag || S.End != Begin || Last.Test) {
      S.Left = 0;
      continue;
    }
    --S.Left;
    if (ReadsFlags)
      S.FlagsOpen = 0;
    unsigned Written = (WritesFlags || Calls) ? 3 : IncDec;
    S.FlagsDead |= S.FlagsOpen & Written;
    S.FlagsOpen &= ~Written;
    S.Open &= ~ReadRegs;
    S.Dead |= S.Open & WholeRegs;
    S.Open &= ~WholeRegs;
    if (Ahead && !S.Followed) {
      S.To = Ahead;
      S.Followed = true;
    } else if (Stops) {
      S.Left = 0;
    }
  }
  // A site of several instructions ends with its last; the emitter states
  // the others the linker may resize but a load. An instruction with a
  // one-byte distance only ends its fragment too, for its jump's op.
  static constexpr unsigned LoopOpcodes[] = {X86::LOOPNE, X86::LOOPE, X86::LOOP,
                                             X86::JRCXZ, X86::JECXZ};
  unsigned LoopOp = find(LoopOpcodes, Opcode) - std::begin(LoopOpcodes);
  bool IsLoop = LoopOp != std::size(LoopOpcodes);
  finishInstruction(Stated || Read || Split || Stack || IsLoop || Formed ||
                        Temp || (Part & X86_MC::FSP_Last),
                    Frag);
  for (Scan &S : Scans)
    if (!S.To && S.Left) {
      S.At = getCurrentFragment();
      S.End = getCurFragSize();
    }
  erase_if(Scans, [&](const Scan &S) {
    bool Done = !S.To && (!S.Left || (!S.FlagsOpen && (S.Dead || !S.Open)));
    if (Done)
      finishScan(S);
    return Done;
  });
  // Such an instruction counts in ecx behind a 67 prefix. Where nothing but
  // that byte comes before its opcode, its wide form may be the dec or the
  // test of its count and one jcc, but for loope and loopne: where the flags
  // those write are dead after it and at its target, which the scans from
  // there prove, the target's at once where it is a label of assembly
  // behind. Bytes counts the instruction's and the prefixes' before it.
  if (IsLoop) {
    unsigned Bytes =
        After == Frag && Prefixes != -1u ? End - Begin + Prefixes : 0;
    bool Count32 =
        LoopOp < 3 && Bytes == 3 && Frag->getContents()[End - 3] == '\x67';
    getWriter().SpanJumpOps[After] = COFF::SpanOpLoop + LoopOp + 5 * Count32;
    auto *Ref = Inst.getOperand(0).isExpr()
                    ? dyn_cast<MCSymbolRefExpr>(Inst.getOperand(0).getExpr())
                    : nullptr;
    uint8_t Written = LoopOp == 2 ? 1 : 3;
    bool Behind = Ref && Ref->getSymbol().getFragment();
    if (Ref && LoopOp >= 2 && Bytes == 2 + (LoopOp == 4 || Count32) &&
        (!Behind ||
         (LabelFlags.lookup(&Ref->getSymbol()) & Written) == Written)) {
      LoopProofs.push_back(
          {After,
           COFF::SpanOpLoopDead + (LoopOp == 2 ? 3 * Count32 : LoopOp - 2),
           Written, uint8_t(Behind ? 1 : 2), true});
      Scans.push_back({After, 0, getCurrentFragment(), getCurFragSize()});
      Scans.back().Loop = LoopProofs.size() - 1;
      if (!Behind) {
        Scans.push_back({After, 0, nullptr, 0});
        Scans.back().To = &Ref->getSymbol();
        Scans.back().Loop = LoopProofs.size() - 1;
      }
    }
  }
  Last.Load = Load && !Read ? Inst.getOperand(0).getReg() : MCRegister();
  if (Opcode == X86::JCC_1 && Inst.getOperand(0).isExpr()) {
    if (auto *To = dyn_cast<MCSymbolRefExpr>(Inst.getOperand(0).getExpr())) {
      Last.Jcc = &To->getSymbol();
      Last.JccCond = Inst.getOperand(1).getImm();
    }
  } else if (Over &&
             ((Opcode == X86::JMP_1 && In == Frag) ||
              (!getCurrentWinFrameInfo() && !Frag->getFixups().empty() &&
               X86::getSiteFamily(Frag->getFixups().back().getKind()) ==
                   COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL))) {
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
  for (const Scan &S : Scans)
    finishScan(S);
  Scans.clear();
  addMarkerSizes();
  WinCOFFObjectWriter &W = getWriter();
  // A fragment the linker may resize holds the most bytes it may take from
  // it and add to it in any link, which its sites' types state; it is the
  // linker's where they are not none or code may go before its site. A jump
  // to a point of its section is the linker's until its layout decides. A
  // tail jmp to another section is a BRANCH_TAIL; a jmp or jcc to another
  // section of this name reaches with 8 bits where the linker lays the
  // target near, so its width is the linker's where at most that reach of
  // bytes that stay lies between it and either end of its section. A section
  // whose only sites are such jumps to its own points is no resizable one.
  for (MCSection &Sec : getAssembler()) {
    if (!MCII || !Sec.isLinkerRelaxable() || !Sec.isText())
      continue;
    bool Sites = false;
    uint64_t After = 0;
    for (MCFragment &F : Sec) {
      unsigned Goes = F.getLinkerGoes(), Grows = F.getLinkerGrows();
      bool CodeBefore = false;
      for (const MCFixup &Fixup : F.getFixups()) {
        uint16_t Type = X86::getSiteType(Fixup.getKind());
        MCValue Value;
        if (!F.isLinkerRelaxable())
          break;
        if (!Type || !Fixup.getValue()->evaluateAsRelocatable(Value, nullptr))
          continue;
        // A load's specifier makes it a fused read or the load for a call.
        uint16_t Spec = Value.getSpecifier();
        if (Spec &&
            COFF::getRelocFamily(Type) == COFF::IMAGE_REL_LLVM_MEM_LOAD) {
          if (Spec != X86::S_COFF_FUSED && Spec != X86::S_COFF_LOAD_CALL)
            continue;
          Type +=
              (Spec == X86::S_COFF_FUSED ? COFF::IMAGE_REL_LLVM_FUSED_READ
                                         : COFF::IMAGE_REL_LLVM_MEM_LOAD_CALL) -
              COFF::IMAGE_REL_LLVM_MEM_LOAD;
        }
        // A load of a pointer the linker does not bind keeps its size.
        CodeBefore |= COFF::mayPutCodeBefore(Type, Value.getConstant());
        if (!COFF::relocationMayResizeCode(
                COFF::IMAGE_FILE_MACHINE_AMD64, Type,
                Value.getAddSym() ? Value.getAddSym()->getName() : ""))
          continue;
        COFF::SiteExtent Site = COFF::getSiteExtent(
            COFF::IMAGE_FILE_MACHINE_AMD64, Type, Value.getConstant());
        Goes += Site.Before + Site.After - Site.Shortest;
        Grows += Site.Longest - Site.Before - Site.After;
      }
      bool Jump =
          F.getKind() == MCFragment::FT_Relaxable
              ? F.getOpcode() == X86::JMP_1 || F.getOpcode() == X86::JCC_1
              : W.SpanJumpOps.lookup(&F) >= COFF::SpanOpLoop;
      bool Away = Jump && F.getKind() == MCFragment::FT_Relaxable &&
                  jumpsAway(F.getInst(), Sec, false);
      if (Away && (F.getInst().getFlags() & X86::IP_TAIL_JUMP)) {
        COFF::SiteExtent Site = COFF::getSiteExtent(
            COFF::IMAGE_FILE_MACHINE_AMD64, COFF::IMAGE_REL_LLVM_BRANCH_TAIL);
        Goes += Site.Before + Site.After - Site.Shortest;
      }
      F.setLinkerSizes(Goes, Grows);
      F.setLinkerRelaxable((Jump && !Away && F.isLinkerRelaxable()) || Goes ||
                           Grows || CodeBefore);
      Sites |= Goes || Grows || CodeBefore;
      // A jump not yet relaxed may lose more than its bytes so far.
      uint64_t Size = F.getKind() == MCFragment::FT_Align ||
                              F.getKind() == MCFragment::FT_BoundaryAlign
                          ? F.getFixedSize()
                          : getAssembler().computeFragmentSize(F);
      After += Size - std::min<uint64_t>(Size, Goes);
    }
    unsigned First = -1u;
    uint64_t Before = 0;
    for (MCFragment &F : Sec) {
      uint64_t Stays = F.getKind() == MCFragment::FT_Align ||
                               F.getKind() == MCFragment::FT_BoundaryAlign
                           ? F.getFixedSize()
                           : getAssembler().computeFragmentSize(F);
      Stays -= std::min<uint64_t>(Stays, F.getLinkerGoes());
      After -= Stays;
      Before += Stays;
      if (F.getKind() == MCFragment::FT_Relaxable &&
          (F.getOpcode() == X86::JMP_1 || F.getOpcode() == X86::JCC_1) &&
          !(F.getInst().getFlags() & X86::IP_TAIL_JUMP) &&
          (Before <= 128 || After <= 127) &&
          jumpsAway(F.getInst(), Sec, true)) {
        COFF::SiteExtent Site = COFF::getSiteExtent(
            COFF::IMAGE_FILE_MACHINE_AMD64,
            COFF::IMAGE_REL_LLVM_JUMP32 +
                (F.getOpcode() == X86::JCC_1
                     ? COFF::BranchOpJcc + F.getOperands()[1].getImm()
                     : COFF::BranchOpJmp));
        F.setLinkerSizes(F.getLinkerGoes() + Site.Before + Site.After -
                             Site.Shortest,
                         F.getLinkerGrows());
        F.setLinkerRelaxable();
        Sites = true;
      }
      if (F.isLinkerRelaxable())
        First = std::min(First, F.getLayoutOrder());
    }
    if (!Sites) {
      for (MCFragment &F : Sec)
        F.setLinkerRelaxable(false);
      First = -1u;
    }
    Sec.setFirstLinkerRelaxable(First);
  }
  emitFrames();
  emitWindowsUnwindTables();

  // An exception table whose LEB128 fields measure code the linker resizes
  // is a section it resizes too: each LEB128 of it is the linker's, so that
  // its own lengths are spans, and the padding after the first, which the
  // linker redoes, is stated.
  for (MCSection &Sec : getAssembler()) {
    if (!MCII || Sec.getName() != ".xdata")
      continue;
    bool Lists = false;
    for (const MCFragment &F : Sec) {
      MCValue Value;
      const MCSymbol *A =
          F.getKind() == MCFragment::FT_LEB &&
                  F.getLEBValue().evaluateAsRelocatable(Value, nullptr)
              ? Value.getAddSym()
              : nullptr;
      Lists |= A && A->isInSection() && A->getSection().isLinkerRelaxable() &&
               A->getSection().isText();
    }
    if (!Lists)
      continue;
    for (MCFragment &F : Sec) {
      if (F.getKind() == MCFragment::FT_LEB) {
        if (!Sec.isLinkerRelaxable())
          Sec.setFirstLinkerRelaxable(F.getLayoutOrder());
        F.setLinkerRelaxable();
      } else if (F.getKind() == MCFragment::FT_Align &&
                 Sec.isLinkerRelaxable() && !F.hasAlignEmitNops() &&
                 !F.getAlignFill()) {
        unsigned MaxSkip = F.getAlignMaxBytesToEmit() < F.getAlignment().value()
                               ? F.getAlignMaxBytesToEmit()
                               : 0;
        if (!isUInt<12>(MaxSkip))
          continue;
        F.setVarFixups({MCFixup::create(
            0,
            MCConstantExpr::create(Log2(F.getAlignment()) | MaxSkip << 9,
                                   getContext()),
            getCOFFRelocFixupKind(COFF::IMAGE_REL_LLVM_ALIGN))});
        F.setLinkerRelaxable();
      }
    }
  }

  MCWinCOFFStreamer::finishImpl();
}
} // namespace

MCStreamer *
llvm::createX86WinCOFFStreamer(MCContext &C, std::unique_ptr<MCAsmBackend> &&AB,
                               std::unique_ptr<MCObjectWriter> &&OW,
                               std::unique_ptr<MCCodeEmitter> &&CE) {
  return new X86WinCOFFStreamer(C, std::move(AB), std::move(CE), std::move(OW));
}
