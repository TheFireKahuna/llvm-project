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
#include "llvm/ADT/SaveAndRestore.h"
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
  // The labels emitted so far that something may jump to, and the last.
  unsigned Labels = 0;
  const MCSymbol *LastLabel = nullptr;
  // The last instruction where it is an adrp, or the add of a part of an
  // offset, which the linker may fold with the next or delete: where its
  // field is and where the next begins, what the add names, whether
  // assembly states that the next alone reads what the add writes, and the
  // labels before it.
  struct {
    MCFragment *Frag = nullptr;
    uint32_t Word = 0;
    uint16_t Type = 0;
    uint32_t Field = 0;
    const MCFragment *NextFrag = nullptr;
    size_t NextOffset = 0;
    const MCExpr *Part = nullptr;
    bool OnlyNextReads = false;
    unsigned Labels = 0;
  } First;
  // The last instruction where it is a fused read: where the next begins,
  // the pointer it loads, the register it writes, whether it and the adrp
  // directly before it, with no label between them, may be one instruction,
  // and the labels before it.
  struct {
    const MCFragment *Frag = nullptr;
    size_t Offset = 0;
    const MCSymbol *Pointer = nullptr;
    MCRegister Reg;
    bool Paired = false;
    unsigned Labels = 0;
  } LastRead;
  // The last instruction where it is a branch of a short reach to a symbol:
  // the symbol, the op that a span states the branch by, and where the next
  // instruction begins. Then, once a b follows at once, that b's fragment,
  // and where the instruction after it begins: a label there that is the
  // symbol makes the two one branch, the other way round.
  struct {
    const MCSymbol *To = nullptr;
    unsigned Op = 0;
    const MCFragment *Jump = nullptr, *Next = nullptr;
  } Over;

  FusedSiteForm getFusedSiteForm(const MCInst &Inst, const MCSubtargetInfo &STI,
                                 const PendingMarker &Site,
                                 unsigned RegOp) override;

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
    Labels = 0;
    LastLabel = nullptr;
    First = {};
    LastRead = {};
    Over = {};
    MCWinCOFFStreamer::reset();
  }
  void emitInstruction(const MCInst &Inst, const MCSubtargetInfo &STI) override;
  void emitLabel(MCSymbol *Symbol, SMLoc Loc = SMLoc()) override;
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

// Whether \p Next, directly after the add \p Add of a part of an offset of
// type \p Type, reads the add's register as its base and alone reads what
// the add wrote, as COFF::getFoldType states: an add or a load into that
// register, or with \p OnlyNextReads any add or access that neither stores
// the register nor indexes by it.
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

// The marker states of an access how it holds its offset, of a record's word
// which word it loads, of a test cbz or cbnz, and of an index its form, read
// from the emitted word where the opcode does not tell; and of an access or
// an add whether it directly follows the fused read of its register.
MCWinCOFFStreamer::FusedSiteForm
AArch64WinCOFFStreamer::getFusedSiteForm(const MCInst &Inst,
                                         const MCSubtargetInfo &STI,
                                         const PendingMarker &Site,
                                         unsigned RegOp) {
  FusedSiteForm Form{Site.Type};
  unsigned Opcode = Inst.getOpcode();
  // One instruction rotates a wide word and decodes it with the key.
  Form.SecondStep = (Site.Index & 15) == COFF::SiteFactIndexWide ||
                    (Site.Index & 15) == COFF::SiteFactIndexKey;
  SmallString<4> Code;
  SmallVector<MCFixup, 1> Fixups;
  getAssembler().getEmitter().encodeInstruction(Inst, Code, Fixups, STI);
  uint32_t Word = support::endian::read32le(Code.data()),
           Top = Word & 0xffc00000;
  // The site directly follows the read of its register, which so follows
  // its adrp, and the one label among the three is the site's marker's:
  // only the adrp before the site gives the site its register.
  auto *Marker = dyn_cast_or_null<MCSymbolRefExpr>(Site.Offset);
  bool Own = Site.Pointer && LastRead.Pointer == Site.Pointer &&
             LastRead.Frag == getCurrentFragment() &&
             LastRead.Offset == getCurFragSize() &&
             LastRead.Reg == Inst.getOperand(RegOp).getReg() &&
             LastRead.Paired &&
             (Labels == LastRead.Labels ||
              (Labels == LastRead.Labels + 1 && Marker &&
               &Marker->getSymbol() == LastLabel));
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
    // An ldr of a word, a doubleword or a signed word, which have a literal
    // form, at an unsigned offset; or an ldp or stp at a signed offset, but
    // stgp, whose offset counts tag granules.
    COFF::Arm64AccessKind Kind =
        Top == 0xb9400000   ? COFF::Arm64AccessKind::LoadW
        : Top == 0xf9400000 ? COFF::Arm64AccessKind::LoadX
        : Top == 0xb9800000 ? COFF::Arm64AccessKind::LoadSW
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
    // A select states which of its arms' registers it writes, if either.
    case AArch64::CSELXr:
      if (Inst.getOperand(0).getReg() == Inst.getOperand(1).getReg())
        Form.IndexBits = COFF::SiteFactIndexFirstArm;
      else if (Inst.getOperand(0).getReg() == Inst.getOperand(2).getReg())
        Form.IndexBits = COFF::SiteFactIndexSecondArm;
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
  // The code emitter states the instructions the linker may resize but a
  // pair and a fused jump that it may delete, which this does.
  bool Tail = false;
  bool OnlyNext = std::exchange(OnlyNextReads, false);
  const MCSymbol *ReadOf = nullptr;
  // A b directly after a branch of a short reach, with no label between,
  // may be what that branch jumps over.
  const MCFragment *Was = getCurrentFragment();
  bool Jumped = Over.To && !Over.Jump && Was == Over.Next &&
                !getCurFragSize() && Inst.getOpcode() == AArch64::B;
  const MCSymbol *OverTo = Jumped ? Over.To : nullptr;
  unsigned OverOp = Over.Op;
  Over = {};
  scope_exit Emitted([&] {
    if (!MCII)
      return;
    MCFragment *F = getCurrentFragment();
    ArrayRef<char> Code = F->getContents();
    uint32_t Word =
        Code.size() < 4 ? 0 : support::endian::read32le(Code.end() - 4);
    // The part of an offset that the instruction holds.
    const MCSpecifierExpr *Part = nullptr;
    for (const MCOperand &MO : Inst)
      if (MO.isExpr() && !Part)
        Part = dyn_cast<MCSpecifierExpr>(MO.getExpr());
    // The instruction directly after an adrp or such an add, with nothing
    // between them.
    bool After = First.Frag && First.NextFrag == F && Code.size() >= 4 &&
                 First.NextOffset == Code.size() - 4;
    bool Fold = false;
    // The instructions of a thread-local base site, all but its last still
    // to come, are the site's, which its own type states whole.
    bool InSite = SiteInsts > 1;
    uint16_t Stated = 0;
    if (After && First.Type == COFF::IMAGE_REL_ARM64_PAGEBASE_REL21) {
      // add Xd, Xd, #lo12, or ldr Wd, ldrsw Xd or ldr Xd, [Xd, #lo12], of
      // the low 12 bits of the offset that the adrp of Xd holds: the two
      // may be one adr or literal load, which the adrp's type then states.
      // A label between them is a way to the second alone, whose place in
      // its fragment the first's going would change.
      uint32_t Reg = First.Word & 31;
      uint32_t Op = (Word & ~0x3ffc00u) ^ (Reg << 5 | Reg);
      bool Load = Op == 0xb9400000 || Op == 0xb9800000 || Op == 0xf9400000;
      Fold = !InSite && First.Labels == Labels &&
             (First.Word & 0x9f000000) == 0x90000000 && Reg != 31 &&
             (Word >> 10 & 0xfff) << (Load ? Word >> 30 : 0) ==
                 ((First.Word >> 29 & 3) | (First.Word >> 3 & 0xffc)) &&
             (Op == 0x91000000 || Load);
      Stated = COFF::IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD +
               unsigned(Op == 0x91000000   ? COFF::FoldKind::Add
                        : Op == 0xf9400000 ? COFF::FoldKind::LoadX
                        : Op == 0xb9400000 ? COFF::FoldKind::LoadW
                                           : COFF::FoldKind::LoadSW);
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
      Stated = COFF::getFoldType(First.Type);
    }
    if (Fold)
      getWriter().StatedTypes[{First.Frag, First.Field}] = Stated;
    // The type of a page offset states the instruction it is at where a
    // linker may change that instruction: the low half of an address or of
    // a pointer's load, a 64-bit add or load with no addend, into the other;
    // and where the instruction reads nothing of what it reaches.
    MCValue Low;
    unsigned Opc = Inst.getOpcode();
    const MCInstrDesc &Desc = MCII->get(Opc);
    if (!InSite && Part && Part->getSpecifier() == AArch64::S_LO12 &&
        !F->getFixups().empty() &&
        F->getFixups().back().getOffset() + 4 == Code.size() &&
        Part->getSubExpr()->evaluateAsRelocatable(Low, nullptr) &&
        Low.getAddSym() && !Low.getSubSym()) {
      bool Plain = !Low.getConstant();
      uint16_t At =
          Plain && Opc == AArch64::ADDXri && !Inst.getOperand(3).getImm()
              ? COFF::IMAGE_REL_LLVM_LEA
          : Plain && Opc == AArch64::LDRXui ? COFF::IMAGE_REL_LLVM_MEM_LOAD
          : Desc.mayStore() && !Desc.mayLoad()
              ? COFF::IMAGE_REL_LLVM_PAGEOFFSET_12L_STORE
              : 0;
      if (At)
        getWriter().StatedTypes[{F, F->getFixups().back().getOffset()}] = At;
    }
    // A b that such a branch may jump over ends its fragment, as the
    // branch did.
    finishInstruction(Tail || Fold || (OverTo && getCurrentFragment() == Was),
                      Fold ? First.Frag : nullptr);
    int Op = Opc == AArch64::Bcc ? int(Inst.getOperand(0).getImm())
             : Opc == AArch64::CBZW || Opc == AArch64::CBZX     ? 16
             : Opc == AArch64::CBNZW || Opc == AArch64::CBNZX   ? 17
             : Opc == AArch64::TBZW || Opc == AArch64::TBZX     ? 18
             : Opc == AArch64::TBNZW || Opc == AArch64::TBNZX   ? 19
                                                                : -1;
    const MCOperand *To =
        Op >= 0 ? &Inst.getOperand(Inst.getNumOperands() - 1) : nullptr;
    auto *Ref = To && To->isExpr() ? dyn_cast<MCSymbolRefExpr>(To->getExpr())
                                   : nullptr;
    if (Ref)
      Over = {&Ref->getSymbol(), unsigned(Op), nullptr, getCurrentFragment()};
    else if (OverTo)
      Over = {OverTo, OverOp, Was, getCurrentFragment()};
    bool Paired = Fold && First.Type == COFF::IMAGE_REL_ARM64_PAGEBASE_REL21;
    First = {};
    LastRead = {};
    if (ReadOf)
      LastRead = {getCurrentFragment(),        getCurFragSize(), ReadOf,
                  Inst.getOperand(0).getReg(), Paired,           Labels};
    uint16_t Type = 0;
    if (Inst.getOpcode() == AArch64::ADRP)
      Type = COFF::IMAGE_REL_ARM64_PAGEBASE_REL21;
    else if (Inst.getOpcode() == AArch64::ADDXri && Part)
      for (auto [Spec, PartType] : FoldableParts)
        if (Part->getSpecifier() == Spec)
          Type = PartType;
    if (Type && !F->getFixups().empty())
      First = {F,
               Word,
               Type,
               F->getFixups().back().getOffset(),
               getCurrentFragment(),
               getCurFragSize(),
               Part ? Part->getSubExpr() : nullptr,
               OnlyNext,
               Labels};
    // An adr, a 64-bit literal ldr and an adrp with an offset that the low
    // parts after it hold reach an import's address through the linker's
    // word of it: the word's adrp and ldr into their register, then an adr's
    // add of its offset. Only code written by hand reaches an import so, as
    // the compiler reaches one through its pointer.
    unsigned Opcode = Inst.getOpcode();
    MCValue Target;
    if (!Inst.getLoc().isValid() ||
        (Opcode != AArch64::ADR && Opcode != AArch64::LDRXl &&
         Opcode != AArch64::ADRP) ||
        F->getFixups().empty() ||
        F->getFixups().back().getOffset() + 4 != Code.size() ||
        !Inst.getOperand(1).isExpr() ||
        isa<MCSpecifierExpr>(Inst.getOperand(1).getExpr()) ||
        !Inst.getOperand(1).getExpr()->evaluateAsRelocatable(Target,
                                                             nullptr) ||
        !Target.getAddSym() || Target.getSubSym())
      return;
    int64_t Offset = Opcode == AArch64::LDRXl ? 0 : Target.getConstant();
    if (Opcode == AArch64::ADRP ? Offset <= 0 || Offset >= 4096
                                : !isUInt<12>(Offset))
      return;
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
    checkFused(Inst, STI, Use, RegOp, Load, Read, Tail);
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

// A branch of a short reach over the b directly after it, to the label
// directly after that, is one branch with it, of the opposite condition. A
// label between the two is another way to the b. The label of a line is no
// way to anything.
void AArch64WinCOFFStreamer::emitLabel(MCSymbol *Symbol, SMLoc Loc) {
  if (!LineLabel) {
    if (!Over.Jump)
      Over = {};
    else if (Symbol == Over.To && getCurrentFragment() == Over.Next &&
             !getCurFragSize())
      getWriter().SpanJumpOps[Over.Jump] = COFF::SpanOpPair + Over.Op;
    ++Labels;
    LastLabel = Symbol;
  }
  MCWinCOFFStreamer::emitLabel(Symbol, Loc);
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
  // A fragment the linker may resize holds the most bytes it may take from
  // it: the instruction of a fused read, of an adrp or an add that the next
  // instruction makes needless, and of a b to another section that no
  // unwind frame covers. A branch of a short reach, and a b that such a
  // branch may jump over, is the linker's until its section's layout
  // decides, and a b that neither is the assembler's again. A section whose
  // only such fragments are those branches is no resizable one.
  addMarkerSizes();
  WinCOFFObjectWriter &W = getWriter();
  for (MCSection &Sec : getAssembler()) {
    if (!MCII || !Sec.isLinkerRelaxable() || !Sec.isText())
      continue;
    unsigned First = -1u;
    bool Sites = false;
    for (MCFragment &F : Sec) {
      if (!F.isLinkerRelaxable())
        continue;
      unsigned Goes = F.getLinkerGoes(), Last = 0;
      for (const MCFixup &Fixup : F.getFixups()) {
        auto *SE = dyn_cast<MCSpecifierExpr>(Fixup.getValue());
        MCValue To;
        Last = Fixup.getKind();
        if ((SE && SE->getSpecifier() == AArch64::S_FUSED_LO12) ||
            COFF::hasRelocFlag(COFF::IMAGE_FILE_MACHINE_ARM64,
                               W.StatedTypes.lookup({&F, Fixup.getOffset()}),
                               COFF::RelocFlag::Resizes) ||
            (Last == AArch64::fixup_aarch64_pcrel_tail26 &&
             !(Fixup.getValue()->evaluateAsRelocatable(To, nullptr) &&
               To.getAddSym() && To.getAddSym()->isInSection() &&
               &To.getAddSym()->getSection() == &Sec)))
          Goes += 4;
      }
      F.setLinkerSizes(Goes, F.getLinkerGrows());
      bool Branch = Last == AArch64::fixup_aarch64_pcrel_branch19 ||
                    Last == AArch64::fixup_aarch64_pcrel_branch14;
      bool Jump = Last == AArch64::fixup_aarch64_pcrel_branch26 ||
                  Last == AArch64::fixup_aarch64_pcrel_tail26;
      if (Jump && !Goes && !W.SpanJumpOps.contains(&F)) {
        F.setLinkerRelaxable(false);
        continue;
      }
      Sites |= Goes || !(Branch || Jump);
      First = std::min(First, F.getLayoutOrder());
    }
    if (!Sites)
      for (MCFragment &F : Sec)
        F.setLinkerRelaxable(false);
    Sec.setFirstLinkerRelaxable(Sites ? First : -1u);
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
