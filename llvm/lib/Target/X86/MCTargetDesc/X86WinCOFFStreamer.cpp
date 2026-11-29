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
#include "llvm/ADT/ScopeExit.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFX86Sites.h"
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
#include <cstring>

using namespace llvm;

namespace {
class X86WinCOFFStreamer : public MCWinCOFFStreamer {
  Win64EH::UnwindEmitter EHStreamer;

  // Where the last instruction ended.
  const MCFragment *LastFrag = nullptr;
  size_t LastEnd;
  // Whether the last instruction was a fused test, whose je or jne is due.
  bool AfterTest = false;
  // The register that the last instruction loaded a pointer into for the call
  // through it, which is due.
  MCRegister CallLoad;
  // The bytes of the prefix-only instructions that end where the last
  // instruction ended, or UnknownPrefixes where a label follows them.
  unsigned PrefixRun = 0;
  static constexpr unsigned UnknownPrefixes = -1u;
  // The fragment and the fixup of the field of the last instruction whose
  // number, or for a load of a symbol whose field, may say that the flags are
  // dead after it, until the instruction after it is emitted. After a load of
  // a pointer that the linker binds, Bound, that instruction is the first
  // that is no prefix-only one, whose bytes Prefixes counts, and Read says
  // whether the load is a fused read.
  struct {
    MCFragment *Frag = nullptr;
    size_t Fixup = 0, Prefixes = 0;
    bool Bound = false, Read = false;
  } FlagsField;
  // The register that the last instruction wrote, where it was the load of a
  // pointer that is no fused read.
  MCRegister LastLoad;
  // The fragments that end with the load of a pointer for the call after it.
  SmallPtrSet<const MCFragment *, 0> CallLoads;
  // The label that the last instruction jumps to, a jcc that no label
  // follows. Where the last instruction is a jmp through a pointer that no
  // unwind frame covers, directly after such a jcc, the jcc's label, and the
  // fragment and fixup of the jmp's field.
  const MCSymbol *JccTarget = nullptr, *OverTarget = nullptr;
  MCFragment *OverFrag;
  size_t OverFixup;
  // The fragments that end with a jmp through a pointer that a jcc jumps over.
  SmallPtrSet<const MCFragment *, 0> OverJumps;
  // The condition of the jcc that JccTarget and OverTarget are of.
  unsigned JccCond = 0, OverCond = 0;
  // Whether one of the prefix-only instructions of PrefixRun is a prefix
  // that a direct jump may not drop.
  bool PrefixKept = false;
  // Where the last label is, and the labels there.
  const MCFragment *LabelFrag = nullptr;
  size_t LabelEnd = 0;
  SmallVector<MCSymbol *, 2> LabelsHere;
  // The fragments that end with an instruction whose number says that the
  // flags are dead after it, so that the linker may put code before it.
  SmallVector<MCFragment *, 0> FlagsSites;

  bool encodesAs(const MCInst &Direct, const MCSubtargetInfo &STI,
                 const uint8_t *Out, unsigned Size, int Field);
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
    LastFrag = nullptr;
    FlagsField = {};
    LabelFrag = nullptr;
    LastLoad = CallLoad = MCRegister();
    JccTarget = OverTarget = nullptr;
    CallLoads.clear();
    OverJumps.clear();
    FlagsSites.clear();
    LabelsHere.clear();
    PrefixRun = 0;
    PrefixKept = AfterTest = false;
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

// Reads from \p Code, the bytes the code emitter wrote for an instruction
// whose flags are \p TSFlags, where its legacy prefixes, its extension
// prefix, its opcode, its ModRM byte, its displacement and what follows that
// lie, for a memory operand that has a base register. Returns false for
// bytes of any other shape.
static bool describeMemSite(ArrayRef<uint8_t> Code, uint64_t TSFlags,
                            COFF::X86MemSite &S) {
  using Site = COFF::X86MemSite;
  unsigned N = 0, Size = Code.size();
  while (N != Size && is_contained({0xF3, 0xF2, 0x67, 0x66, 0xF0}, Code[N]))
    ++N;
  if (N + 1 >= Size)
    return false;
  S.Legacy = N;
  uint8_t Byte = Code[N], Next = Code[N + 1];
  if ((Byte & 0xF0) == 0x40) {
    S.Prefix = Site::Rex;
  } else if (Byte == 0xD5) {
    S.Prefix = Site::Rex2;
    S.Map1 = Next & 0x80;
  } else if (Byte == 0xC5) {
    S.Prefix = Site::Vex2;
  } else if (Byte == 0xC4 || (Byte == 0x8F && (Next & 0x1F) >= 8)) {
    S.Prefix = Site::Vex3;
  } else if (Byte == 0x62) {
    S.Prefix = Site::Evex;
  }
  // An opcode of the maps that 0F, 0F 38 and 0F 3A begin, which the other
  // prefixes state themselves.
  unsigned Opcode = N + S.getPrefixBytes();
  S.OpcodeBytes = 1;
  if (S.Prefix <= Site::Rex && Opcode + 1 < Size && Code[Opcode] == 0x0F) {
    uint8_t Map = Code[Opcode + 1];
    S.OpcodeBytes = Map == 0x38 || Map == 0x3A ? 3 : 2;
  }
  S.ModRM = Opcode + S.OpcodeBytes;
  if (S.ModRM >= Size)
    return false;
  unsigned Mod = Code[S.ModRM] >> 6, RM = Code[S.ModRM] & 7;
  S.HasSIB = RM == 4;
  if (Mod == 3 || S.ModRM + S.HasSIB >= Size ||
      (Mod == 0 && (S.HasSIB ? Code[S.ModRM + 1] & 7 : RM) == 5))
    return false;
  S.DispBytes = Mod == 1 ? 1 : Mod == 2 ? 4 : 0;
  // An EVEX instruction's one-byte displacement counts its operand's size.
  unsigned CD8 = (TSFlags & X86II::CD8_Scale_Mask) >> X86II::CD8_Scale_Shift;
  if (S.Prefix == Site::Evex && S.DispBytes == 1 && CD8)
    S.DispScale = CD8 - 1;
  unsigned End = S.ModRM + 1 + S.HasSIB + S.DispBytes;
  if (End > Size || Size - End == 3 || Size - End > 4)
    return false;
  S.Tail = Size - End;
  S.Length = Size;
  S.HasMemory = true;
  return true;
}

// Whether the Size bytes of Out are Direct as the code emitter writes it,
// with a displacement to fill in at Field where Field is no -1.
bool X86WinCOFFStreamer::encodesAs(const MCInst &Direct,
                                   const MCSubtargetInfo &STI,
                                   const uint8_t *Out, unsigned Size,
                                   int Field) {
  SmallString<16> Want;
  SmallVector<MCFixup, 2> WantFixups;
  getAssembler().getEmitter().encodeInstruction(Direct, Want, WantFixups, STI);
  if (!Size || Size > 15 || Size != Want.size() ||
      memcmp(Out, Want.data(), Size))
    return false;
  if (Field < 0)
    return true;
  for (const MCFixup &Fixup : WantFixups)
    if (Fixup.getOffset() == unsigned(Field))
      return true;
  return false;
}

// The marker of a test states the test's length, which REX2 makes four
// bytes. That of an access or an index states where the instruction's bytes
// lie and which rewrite of it the linker may make. Each rewrite is tried on
// the bytes the code emitter writes for the instruction, and stated only
// where it gives the bytes the emitter writes for the rewritten instruction,
// so the linker's rewrite is the assembler's own encoding.
MCWinCOFFStreamer::FusedSiteForm
X86WinCOFFStreamer::getFusedSiteForm(const MCInst &Inst,
                                     const MCSubtargetInfo &STI,
                                     const PendingMarker &Site,
                                     unsigned RegOp) {
  using MemSite = COFF::X86MemSite;
  using TpSite = COFF::ThreadPointerSite;
  FusedSiteForm Form{Site.Type};
  // The load of the place is a 64-bit mov and the forming of the base a lea;
  // the decoding of a wide word with the key is an xor.
  unsigned Opcode = Inst.getOpcode(), Value = Site.Index & 15;
  Form.SecondStep =
      Value == 0 ? Opcode != X86::MOV64rm
      : Value == COFF::SiteFactIndexPlace
          ? Opcode != X86::LEA64r
          : is_contained({X86::XOR64rm, X86::XOR64rr, X86::XOR64rr_REV,
                          X86::XOR64mr},
                         Opcode);
  if (Site.ThreadPointer >= 0)
    Form.ThreadPointerBits =
        COFF::makeThreadPointerSite({0, TpSite::NoForm, TpSite::SameDisp});
  MCContext &Ctx = getContext();
  const MCRegisterInfo &MRI = *Ctx.getRegisterInfo();
  MCCodeEmitter &Emitter = getAssembler().getEmitter();
  SmallString<16> Code;
  SmallVector<MCFixup, 2> Fixups;
  Emitter.encodeInstruction(Inst, Code, Fixups, STI);
  ArrayRef<uint8_t> Bytes(reinterpret_cast<const uint8_t *>(Code.data()),
                          Code.size());
  if (Site.Use == COFF::FusedUse::Test) {
    Form.Type = Bytes.size() == 4 ? COFF::IMAGE_REL_LLVM_FUSED_TEST_P1
                                  : COFF::IMAGE_REL_LLVM_FUSED_TEST;
    return Form;
  }
  if (Site.Use != COFF::FusedUse::Access && Site.Use != COFF::FusedUse::Index)
    return Form;

  // An instruction whose memory operand does not hold the register, or holds
  // it in no form of two general registers of one width, states its length.
  uint16_t Family = Site.Use == COFF::FusedUse::Access
                        ? COFF::IMAGE_REL_LLVM_FUSED_ACCESS
                        : COFF::IMAGE_REL_LLVM_FUSED_INDEX;
  MemSite S;
  S.Length = Bytes.size();
  Form.Type = COFF::makeX86MemSite(Family, S);
  const MCInstrDesc &Desc = MCII->get(Inst.getOpcode());
  int Mem = X86II::getMemoryOperandIdx(Desc);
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

  // The load of one word of a thread-local variable's record, which the
  // linker writes anew from the register it loads.
  if (Site.Use == COFF::FusedUse::Access && !Index && !Is32 && Mem == 1 &&
      Site.Pointer && COFF::isTlsRecordPointerName(Site.Pointer->getName())) {
    unsigned Word = Inst.getOpcode() == X86::MOV64rm   ? 8
                    : Inst.getOpcode() == X86::MOV32rm ? 4
                                                       : 0;
    if (Word && COFF::getTlsRecordWordSize(Disp) == Word &&
        MRI.getEncodingValue(Inst.getOperand(0).getReg()) < 16 &&
        Bytes.size() >= 2 && Bytes.size() <= 5) {
      Form.Type = COFF::makeFusedWord(
          COFF::IMAGE_FILE_MACHINE_AMD64, Disp, Site.IndexedRead,
          MRI.getEncodingValue(Inst.getOperand(0).getReg()), Bytes.size());
      return Form;
    }
  }

  if (!describeMemSite(Bytes, Desc.TSFlags, S) ||
      COFF::readX86MemDisp(S, Bytes) != Disp)
    return Form;
  uint8_t Out[COFF::MaxX86SiteSize];
  const MCExpr *Zero = MCConstantExpr::create(0, Ctx);
  MCInst Direct(Inst);
  Direct.getOperand(Mem + X86::AddrDisp) = MCOperand::createExpr(Zero);
  unsigned Field = 0;
  bool KeptSIB = false;
  S.Form = MemSite::NoForm;
  if (!Index) {
    // The access relative to the instruction pointer, or to its low half
    // where the register's low half is the base.
    Direct.getOperand(Mem + X86::AddrBaseReg)
        .setReg(Is32 ? X86::EIP : X86::RIP);
    for (MemSite::FormKind Kind :
         {MemSite::Same, MemSite::Shorter, MemSite::Gone}) {
      S.Form = Kind;
      if (encodesAs(Direct, STI, Out,
                    COFF::writeX86RipForm(S, Bytes, Out, Field), Field))
        break;
      S.Form = MemSite::NoForm;
    }
  } else {
    // The access at the register the marker does not state, plus a
    // displacement.
    Direct.getOperand(Mem + X86::AddrBaseReg).setReg(First ? Index : Base);
    Direct.getOperand(Mem + X86::AddrIndexReg).setReg(MCRegister());
    for (unsigned Try = 0; Try != 6 && S.Form == MemSite::NoForm; ++Try) {
      S.Form = MemSite::FormKind(Try % 3);
      KeptSIB = Try >= 3;
      unsigned Size =
          COFF::writeX86BaseForm(S, Bytes, !First, KeptSIB, Out, Field);
      if (!encodesAs(Direct, STI, Out, Size, Field))
        S.Form = MemSite::NoForm;
    }
    if (S.Form != MemSite::NoForm && KeptSIB)
      Form.IndexBits = COFF::SiteFactIndexKeptSIB;
    // The access with the thread pointer's register in the place of the one
    // the marker does not state.
    if (Site.ThreadPointer >= 0) {
      MCRegister Tp;
      for (MCPhysReg Reg : Class)
        if (!Tp && MRI.getEncodingValue(Reg) == unsigned(Site.ThreadPointer))
          Tp = Reg;
      MCInst Onto(Inst);
      Onto.getOperand(Mem + (First ? X86::AddrIndexReg : X86::AddrBaseReg))
          .setReg(Tp);
      for (unsigned Try = 0; Tp && Try != 9; ++Try) {
        TpSite T{uint8_t(Site.ThreadPointer), TpSite::PrefixKind(Try % 3),
                 TpSite::DispKind(Try / 3)};
        if (encodesAs(Onto, STI, Out,
                      COFF::writeX86OntoForm(S, Bytes, !First, T, Out), -1)) {
          Form.ThreadPointerBits = COFF::makeThreadPointerSite(T) & ~31ull;
          break;
        }
      }
    }
  }
  if (uint16_t Type = COFF::makeX86MemSite(Family, S))
    Form.Type = Type;
  else
    Form.IndexBits = 0;
  return Form;
}

// A jcc that jumps over the jmp through a pointer directly after it, to the
// label directly after that, is a conditional tail call the other way round:
// the field of the jmp says so, and the linker writes the two as one jcc to
// a function in the image. A label between the two is another way to the
// jmp, which the linker could not keep.
void X86WinCOFFStreamer::emitLabel(MCSymbol *Symbol, SMLoc Loc) {
  if (Symbol == OverTarget && getCurrentFragment() == LastFrag &&
      getCurFragSize() == LastEnd) {
    MCFixup &Field = OverFrag->getFixups()[OverFixup];
    Field = MCFixup::create(
        Field.getOffset(),
        MCBinaryExpr::createAdd(
            Field.getValue(),
            MCConstantExpr::create(COFF::JumpOverJcc |
                                       OverCond << COFF::JumpOverCondShift,
                                   getContext()),
            getContext(), Field.getLoc()),
        Field.getKind(), Field.isPCRel());
    OverJumps.insert(OverFrag);
    OverTarget = nullptr;
  }
  JccTarget = nullptr;
  if (LabelFrag != getCurrentFragment() || LabelEnd != getCurFragSize())
    LabelsHere.clear();
  LabelsHere.push_back(Symbol);
  LabelFrag = getCurrentFragment();
  LabelEnd = getCurFragSize();
  if (PrefixRun)
    PrefixRun = UnknownPrefixes;
  if (CallLoad)
    getContext().reportError(Loc, "label between the load of a pointer for a "
                                  "call and the call");
  MCWinCOFFStreamer::emitLabel(Symbol, Loc);
}

void X86WinCOFFStreamer::emitInstruction(const MCInst &Inst,
                                         const MCSubtargetInfo &STI) {
  unsigned Opcode = Inst.getOpcode();
  bool Follows =
      getCurrentFragment() == LastFrag && getCurFragSize() == LastEnd;
  const MCSymbol *Over = Follows ? JccTarget : nullptr;
  // The bytes before the instruction that may prefix it: those of the
  // prefix-only instructions directly before it, unknown after a label or
  // where bytes that no instruction stated may be prefixes.
  unsigned Prefixes = Follows                          ? PrefixRun
                      : getCurFragSize() || PrefixRun ? UnknownPrefixes
                                                       : 0;
  unsigned OverJcc = JccCond;
  JccTarget = OverTarget = nullptr;
  // The linker rewrites a marked instruction from the form its marker
  // states, so one whose immediate the assembler could yet lengthen takes
  // its long form at once.
  if (MCII && (FusedSite.Offset || !DerivedSites.empty()) &&
      Opcode != X86::JMP_1 && Opcode != X86::JCC_1 &&
      getAssembler().getBackend().mayNeedRelaxation(Opcode, Inst.getOperands(),
                                                    STI)) {
    MCInst Long(Inst);
    getAssembler().getBackend().relaxInstruction(Long, STI);
    return emitInstruction(Long, STI);
  }
  // A test, a compare, an and, an add and a sub write every flag and read
  // none. Where one follows an instruction whose type can say so, the number
  // of that type, or for a load of a symbol alone its field, says that the
  // flags are dead after it, in any section and with or without a label
  // between the two; after a load of a pointer that the linker binds, once
  // the instruction is emitted. A lea or a load so stated also ends its
  // fragment, which lets a linker that moves the section's code put code
  // before it; a label already at its end is at the instruction after it, in
  // the fragment that begins there. An instruction that takes a 32-bit
  // absolute address keeps its size, as does a lea of 16 bits, whose register
  // code before it could not use.
  X86::FirstMacroFusionInstKind Fuses =
      MCII ? X86::classifyFirstOpcodeInMacroFusion(Opcode)
           : X86::FirstMacroFusionInstKind::Invalid;
  bool SetsFlags = is_contained({X86::FirstMacroFusionInstKind::Test,
                                 X86::FirstMacroFusionInstKind::Cmp,
                                 X86::FirstMacroFusionInstKind::And,
                                 X86::FirstMacroFusionInstKind::AddSub},
                                Fuses);
  if (MCFragment *F =
          FlagsField.Bound ? nullptr : std::exchange(FlagsField.Frag, nullptr);
      F && Follows && SetsFlags) {
    MCFixup &Field = F->getFixups()[FlagsField.Fixup];
    unsigned Kind = Field.getKind();
    uint16_t Family = X86::getSiteFamily(Kind);
    bool Resizes = COFF::isSiteRegFree(X86::getSiteType(Kind)) &&
                   Family != COFF::IMAGE_REL_LLVM_ADDR32_REG;
    if (Family == COFF::IMAGE_REL_LLVM_MEM_LOAD)
      Field = MCFixup::create(
          Field.getOffset(),
          MCBinaryExpr::createAdd(
              Field.getValue(),
              MCConstantExpr::create(COFF::LoadFlagsDead, getContext()),
              getContext(), Field.getLoc()),
          Kind, Field.isPCRel());
    else
      Field = MCFixup::create(Field.getOffset(), Field.getValue(),
                              Kind + COFF::SiteFlagsDead, Field.isPCRel());
    if (Resizes && F == getCurrentFragment()) {
      bool Labelled = LabelFrag == F && LabelEnd == getCurFragSize();
      FlagsSites.push_back(F);
      endResizableCode();
      LastFrag = getCurrentFragment();
      LastEnd = getCurFragSize();
      if (Labelled) {
        for (MCSymbol *Label : LabelsHere)
          if (!Label->isVariable() && Label->getFragment() == F) {
            Label->setFragment(getCurrentFragment());
            Label->setOffset(LastEnd);
          }
        LabelFrag = LastFrag;
        LabelEnd = LastEnd;
      }
    }
  }
  // On Windows Itanium and NT-POSIX the relocation type of a jmp, direct,
  // through a pointer or fused, states what the linker may do to it, which
  // the unwind data covering it decides. A jmp outside a frame may be deleted,
  // as may one that ends an epilogue where the unwinder is right at every
  // address with the jmp gone. Version 2's is, every distance it reads being
  // a relocation. Version 1's reads the code, and is where the epilogue is
  // one instruction that leaves the frame whole before it: the stack
  // adjustment of a frame without a push, or `leave`.
  auto MayDelete = [&] {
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
      if (any_of(I->Instructions, [](const WinEH::Instruction &Code) {
            return Code.Operation == Win64EH::UOP_PushNonVol;
          }))
        return false;
    return true;
  };
  const MCSymbol *Load = nullptr;
  bool Read = false, Stated = false;
  MCRegister ForCall;
  // A fused site is one unit to padding, which goes before its marker.
  unsigned Part = X86_MC::FSP_None;
  MCSymbol *Marker = nullptr;
  bool IsTestJump = false;
  if (MCII) {
    // The je or jne that alone reads the result of a fused test follows it
    // directly, and keeps its relocation, so that the linker finds it, and
    // the two are one unit to padding.
    if (AfterTest) {
      if (Opcode == X86::JCC_1 && Follows &&
          (Inst.getOperand(1).getImm() == X86::COND_E ||
           Inst.getOperand(1).getImm() == X86::COND_NE))
        Part = X86_MC::FSP_Last, IsTestJump = true;
      else
        getContext().reportError(Inst.getLoc(),
                                 "fused test is not followed by a je or jne");
      AfterTest = false;
    }
    // The call through the register that a load of a pointer wrote for it
    // follows the load directly: the linker writes a direct call over the
    // two, which are one unit to padding.
    if (CallLoad) {
      if (Opcode == X86::CALL64r && Follows && !Inst.getFlags() &&
          Inst.getOperand(0).getReg() == CallLoad)
        Part = X86_MC::FSP_Last;
      else
        getContext().reportError(Inst.getLoc(),
                                 "load of a pointer for a call is not "
                                 "followed by the call through its register");
      CallLoad = MCRegister();
    }
    unsigned RegOp;
    COFF::FusedUse Use = X86::getFusedUse(Inst, MCII->get(Opcode), RegOp);
    selectFusedIndex(Inst, Use, RegOp);
    // A fused add is the lea of a constant to the register that the load of
    // a pointer directly before it wrote, which the linker makes the lea of
    // what the pointer names plus the constant. The index of its marker
    // states the length of the lea and what it adds.
    if (Use == COFF::FusedUse::Add) {
      int64_t Addend = Inst.getOperand(1 + X86::AddrDisp).getImm();
      if (!Follows || LastLoad != Inst.getOperand(0).getReg()) {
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
                getContext()),
            FusedSite.Loc);
      }
    }
    // A marked site is one instruction, and with the jcc after it two where
    // it is a test.
    if (FusedSite.Offset && Use == FusedSite.Use) {
      AfterTest = Use == COFF::FusedUse::Test;
      Part = X86_MC::FSP_First | (AfterTest ? 0 : X86_MC::FSP_Last);
    }
    // The compare of a pointer with zero is a fused test where its relocation
    // states so.
    bool IsTest = false;
    if ((Opcode == X86::CMP64mi8 || Opcode == X86::CMP64mi32) &&
        Inst.getOperand(X86::AddrDisp).isExpr() &&
        Inst.getOperand(X86::AddrBaseReg).getReg() == X86::RIP &&
        !Inst.getOperand(X86::AddrSegmentReg).getReg() &&
        Inst.getOperand(X86::AddrNumOperands).isImm() &&
        !Inst.getOperand(X86::AddrNumOperands).getImm())
      if (auto *Pointer = dyn_cast<MCSymbolRefExpr>(
              Inst.getOperand(X86::AddrDisp).getExpr()))
        IsTest = Pointer->getSpecifier() == X86::S_COFF_FUSED;
    if (IsTest) {
      AfterTest = true;
      Part = X86_MC::FSP_First;
    }
    // The linker may resize a 64-bit load through RIP of a pointer that it
    // binds, which only the pointer's name tells an assembler; a load of any
    // other symbol keeps its size. A mov of a pointer through RIP alone loads
    // it, and is a fused read where its relocation states so.
    if (Opcode == X86::MOV64rm && Inst.getOperand(1 + X86::AddrDisp).isExpr())
      if (auto *Pointer = dyn_cast<MCSymbolRefExpr>(
              Inst.getOperand(1 + X86::AddrDisp).getExpr())) {
        bool Rip = Inst.getOperand(1 + X86::AddrBaseReg).getReg() == X86::RIP;
        // A load for the call after it is a site with that call.
        if (Pointer->getSpecifier() == X86::S_COFF_LOAD_CALL) {
          ForCall = Inst.getOperand(0).getReg();
          Part = X86_MC::FSP_First;
        }
        Stated =
            ForCall ||
            (Rip && COFF::isBoundPointerName(Pointer->getSymbol().getName()));
        Read = Pointer->getSpecifier() == X86::S_COFF_FUSED;
        if (Read || (Pointer->getSpecifier() == X86::S_None && Rip &&
                     !Inst.getOperand(1 + X86::AddrSegmentReg).getReg()))
          Load = &Pointer->getSymbol();
      }
    if (Read || IsTest)
      MovingSections.insert(getCurrentSectionOnly());
    // A xor or sub of a register from itself reads nothing of it.
    if ((Opcode == X86::XOR32rr || Opcode == X86::XOR64rr ||
         Opcode == X86::SUB32rr || Opcode == X86::SUB64rr) &&
        Inst.getOperand(1).getReg() == Inst.getOperand(2).getReg())
      for (MCRegUnit Unit :
           getContext().getRegisterInfo()->regunits(Inst.getOperand(1).getReg()))
        RunWrites.erase(static_cast<unsigned>(Unit));
    Marker = checkFused(Inst, STI, Use, RegOp, Load, Read || IsTest);
  }
  // The field of a fused read holds twice the length of the instruction after
  // it, with its prefixes, plus one where that transfers control or may fuse
  // with a branch that does: zero unless the instruction is seen to follow
  // the read and to have that length, and where it has a segment override
  // other than CS, which the linker's CS overrides would contradict. The
  // field of a load of a pointer that the linker binds says that the flags
  // are dead at the load where the instruction seen to follow it writes them
  // all and reads none.
  scope_exit Emitted([&, Frag = getCurrentFragment(),
                      Begin = getCurFragSize()] {
    MCFragment *After = getCurrentFragment();
    size_t End = getCurFragSize();
    if (FlagsField.Frag && FlagsField.Bound) {
      const MCInstrDesc &Desc = MCII->get(Opcode);
      bool IsPrefix = X86II::isPrefix(Desc.TSFlags);
      if (!Follows || After != Frag ||
          (IsPrefix &&
           is_contained({X86::SS_PREFIX, X86::DS_PREFIX, X86::ES_PREFIX,
                         X86::FS_PREFIX, X86::GS_PREFIX},
                        Opcode))) {
        FlagsField.Frag = nullptr;
      } else if (IsPrefix) {
        FlagsField.Prefixes += End - Begin;
      } else {
        MCFixup &Field = FlagsField.Frag->getFixups()[FlagsField.Fixup];
        bool Transfers = Desc.isBranch() || Desc.isCall() || Desc.isReturn() ||
                         Fuses != X86::FirstMacroFusionInstKind::Invalid;
        uint64_t States = 0;
        if (FlagsField.Read && X86_MC::determinePaddingPrefix(
                                   Inst, *MCII, STI) == X86::CS_Encoding)
          States = (FlagsField.Prefixes + End - Begin) << 1 | Transfers;
        if (SetsFlags)
          States |= COFF::LoadFlagsDead;
        if (States)
          Field =
              MCFixup::create(Field.getOffset(),
                              MCBinaryExpr::createAdd(
                                  Field.getValue(),
                                  MCConstantExpr::create(States, getContext()),
                                  getContext(), Field.getLoc()),
                              Field.getKind(), Field.isPCRel());
        FlagsField.Frag = nullptr;
      }
    }
    if ((Read || Stated) && !After->getFixups().empty() &&
        After->getFixups().back().getOffset() + 4 == End)
      FlagsField = {After, After->getFixups().size() - 1, 0, true, Read};
    // A lea, narrow or not, or a load, with an offset or of a symbol the
    // linker does not bind, of a symbol that this section does not define,
    // or an instruction that takes an absolute address into a register,
    // whose number or field the next instruction completes.
    if (MCII && After == Frag && !After->getFixups().empty() &&
        After->getFixups().back().getOffset() + 4 == End) {
      uint16_t Family = X86::getSiteFamily(After->getFixups().back().getKind());
      bool Abs = Family == COFF::IMAGE_REL_LLVM_ADDR32_REG;
      MCValue Target;
      if ((Family == COFF::IMAGE_REL_LLVM_LEA ||
           Family == COFF::IMAGE_REL_LLVM_MEM_LOAD_OFF ||
           Family == COFF::IMAGE_REL_LLVM_LEA_NARROW || Abs ||
           (Family == COFF::IMAGE_REL_LLVM_MEM_LOAD && !Read && !Stated)) &&
          After->getFixups().back().getValue()->evaluateAsRelocatable(
              Target, nullptr) &&
          Target.getAddSym() && !Target.getSubSym() && !Target.getSpecifier() &&
          (Abs || !(Target.getAddSym()->isInSection() &&
                    &Target.getAddSym()->getSection() == After->getParent())))
        FlagsField = {After, After->getFixups().size() - 1};
    }
    // The mov of a 64-bit absolute address to a register likewise, whose
    // fragment ended with it.
    if (MCII && After != Frag && !Frag->getFixups().empty() &&
        X86::getSiteFamily(Frag->getFixups().back().getKind()) ==
            COFF::IMAGE_REL_LLVM_ADDR64_REG &&
        Frag->getFixups().back().getOffset() + 8 == Frag->getSize())
      FlagsField = {Frag, Frag->getFixups().size() - 1};
    // The linker may resize a 64-bit load of a pointer, a fused read among
    // them, and a site of several instructions ends with its last. The code
    // emitter states the other instructions it may resize; a load is stated
    // here, once the field of a fused read has been found.
    if (MCII) {
      if (ForCall)
        CallLoads.insert(After);
      finishInstruction(Stated || Read || (Part & X86_MC::FSP_Last), Frag);
      After = getCurrentFragment();
      End = getCurFragSize();
    }
    LastLoad = Load && !Read ? Inst.getOperand(0).getReg() : MCRegister();
    if (MCII && Opcode == X86::JCC_1 && Inst.getOperand(0).isExpr()) {
      if (auto *To = dyn_cast<MCSymbolRefExpr>(Inst.getOperand(0).getExpr())) {
        JccTarget = &To->getSymbol();
        JccCond = Inst.getOperand(1).getImm();
      }
    } else if (Over && !getCurrentWinFrameInfo() &&
               !Frag->getFixups().empty() &&
               X86::getSiteFamily(Frag->getFixups().back().getKind()) ==
                   COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL) {
      OverTarget = Over;
      OverCond = OverJcc;
      OverFrag = Frag;
      OverFixup = Frag->getFixups().size() - 1;
    }
    // A prefix-only instruction is one byte, which a direct jump may drop
    // unless it is fs, gs, an operand or address size, lock or rep.
    bool IsPrefix = MCII && X86II::isPrefix(MCII->get(Opcode).TSFlags);
    uint8_t Last = End ? After->getContents()[End - 1] : 0;
    PrefixKept =
        IsPrefix && ((Prefixes && PrefixKept) ||
                     is_contained(X86::KeptPrefixes, Last));
    PrefixRun = !IsPrefix                     ? 0
                : Prefixes == UnknownPrefixes ? Prefixes
                                              : Prefixes + 1;
    LastFrag = After;
    LastEnd = End;
    CallLoad = ForCall;
  });

  // An instruction states the prefixes before it, which the linker cannot
  // see from its site, to the code emitter.
  unsigned Flags = Inst.getFlags();
  if (MCII && Prefixes)
    Flags |= (Prefixes <= 15 ? Prefixes << X86::IP_PREFIX_BYTES_SHIFT
                             : unsigned(X86::IP_AFTER_UNKNOWN)) |
             (PrefixKept ? unsigned(X86::IP_PREFIX_KEPT) : 0);
  if (IsTestJump)
    Flags |= X86::IP_TEST_JUMP;

  if ((Opcode == X86::JMP_1 || Opcode == X86::JMP64m) &&
      STI.hasFeature(X86::Is64Bit) &&
      STI.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment() &&
      MayDelete())
    Flags |= X86::IP_TAIL_JUMP;
  if (Flags != Inst.getFlags()) {
    MCInst Flagged(Inst);
    Flagged.setFlags(Flags);
    return X86_MC::emitInstruction(*this, Flagged, STI, Part, Marker);
  }
  X86_MC::emitInstruction(*this, Inst, STI, Part, Marker);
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
  if (AfterTest)
    getContext().reportError(SMLoc(),
                             "fused test is not followed by a je or jne");
  if (CallLoad)
    getContext().reportError(SMLoc(), "load of a pointer for a call is not "
                                      "followed by the call through its "
                                      "register");
  // The linker moves the code of a section only after a site that says so.
  // Any other it only compacts: it writes a direct call in five bytes over a
  // load and the call through its register, deletes a jmp to another section
  // that ends the section, and writes every other site in its assembled
  // length. So nothing in such a section is the linker's to resize but the
  // fragments of those loads and of that jmp, and of the jumps whose width
  // the layout leaves to the linker. The assembler resolves every distance,
  // chooses every other width, and states as a span each value that spans
  // one of them.
  // The linker puts code before a lea or a load whose flags are dead only
  // in a section whose code moves. In any other the instruction keeps its
  // size, and its fragment is the assembler's again; its number still says
  // that the flags are dead.
  for (MCFragment *F : FlagsSites) {
    MCSection *Sec = F->getParent();
    if (MovingSections.contains(Sec))
      continue;
    F->setLinkerRelaxable(false);
    if (none_of(*Sec,
                [](const MCFragment &G) { return G.isLinkerRelaxable(); }))
      Sec->setFirstLinkerRelaxable(-1u);
  }
  for (MCSection &Sec : getAssembler()) {
    if (!MCII || !Sec.isLinkerRelaxable() || MovingSections.contains(&Sec))
      continue;
    MCFragment *Last = nullptr;
    unsigned First = -1u;
    // The bytes of a fragment that stay in every link, of which no layout
    // has fewer: a direct call takes five from a load and its call, a direct
    // jmp of two bytes four from one through a pointer, and padding may go.
    // A jmp that a jcc jumps over may go whole: bound, the two are one jcc.
    auto IsMemJump = [&](const MCFragment &F) {
      return !F.getFixups().empty() &&
             F.getFixups().back().getOffset() + 4 == F.getSize() &&
             (X86::getSiteFamily(F.getFixups().back().getKind()) ==
                  COFF::IMAGE_REL_LLVM_MEM_JUMP ||
              X86::getSiteFamily(F.getFixups().back().getKind()) ==
                  COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL);
    };
    auto Stays = [&](const MCFragment &F) -> uint64_t {
      if (F.getKind() == MCFragment::FT_Align ||
          F.getKind() == MCFragment::FT_BoundaryAlign)
        return F.getFixedSize();
      return F.getSize() - (CallLoads.contains(&F) ? 5
                            : IsMemJump(F) ? OverJumps.contains(&F) ? 6 : 4
                                           : 0);
    };
    uint64_t After = 0;
    for (MCFragment &F : Sec) {
      F.setLinkerRelaxable(CallLoads.contains(&F));
      if (F.isLinkerRelaxable())
        First = std::min(First, F.getLayoutOrder());
      if (F.getKind() != MCFragment::FT_Data || F.getSize())
        Last = &F;
      After += Stays(F);
    }
    // A jump to another section, and one through a pointer that the linker
    // may bind, reach with 8 bits where the linker lays the target's section
    // out near enough, which only it knows: its width is the linker's from
    // where at most their reach stays between the jump and its section's
    // end.
    for (MCFragment &F : Sec) {
      After -= Stays(F);
      if (After > 127)
        continue;
      bool Far = IsMemJump(F);
      if (F.getKind() == MCFragment::FT_Relaxable &&
          (F.getOpcode() == X86::JMP_1 || F.getOpcode() == X86::JCC_1)) {
        const MCOperand &To = F.getInst().getOperand(0);
        auto *Ref =
            To.isExpr() ? dyn_cast<MCSymbolRefExpr>(To.getExpr()) : nullptr;
        Far =
            Ref && (!Ref->getSymbol().isInSection() ||
                    (&Ref->getSymbol().getSection() != &Sec &&
                     Ref->getSymbol().getSection().getName() == Sec.getName()));
      }
      if (Far) {
        F.setLinkerRelaxable();
        First = std::min(First, F.getLayoutOrder());
      }
    }
    bool Tail = Last && any_of(Last->getFixups(), [](const MCFixup &Fixup) {
                  return Fixup.getKind() == X86::reloc_tail_4byte_pcrel ||
                         X86::getSiteFamily(Fixup.getKind()) ==
                             COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL;
                });
    // A jmp whose width the assembler has yet to choose.
    if (Last && Last->getKind() == MCFragment::FT_Relaxable)
      if (MCInst Jump = Last->getInst(); Jump.getFlags() & X86::IP_TAIL_JUMP) {
        const MCOperand &To = Jump.getOperand(0);
        auto *Ref =
            To.isExpr() ? dyn_cast<MCSymbolRefExpr>(To.getExpr()) : nullptr;
        Tail = !Ref || !Ref->getSymbol().isInSection() ||
               &Ref->getSymbol().getSection() != &Sec;
      }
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
