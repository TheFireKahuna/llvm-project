//===-- X86AsmPrinter.cpp - Convert X86 LLVM code to AT&T assembly --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains a printer that converts from our internal representation
// of machine-dependent LLVM code to X86 machine code.
//
//===----------------------------------------------------------------------===//

#include "X86AsmPrinter.h"
#include "MCTargetDesc/X86ATTInstPrinter.h"
#include "MCTargetDesc/X86BaseInfo.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "MCTargetDesc/X86TargetStreamer.h"
#include "TargetInfo/X86TargetInfo.h"
#include "X86.h"
#include "X86InstrInfo.h"
#include "X86MachineFunctionInfo.h"
#include "X86Subtarget.h"
#include "llvm-c/Visibility.h"
#include "llvm/Analysis/StaticDataProfileInfo.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/CodeGen/AsmPrinterAnalysis.h"
#include "llvm/CodeGen/LiveRegUnits.h"
#include "llvm/CodeGen/MachineConstantPool.h"
#include "llvm/CodeGen/MachineModuleInfoImpls.h"
#include "llvm/CodeGen/MachinePassManager.h"
#include "llvm/CodeGen/TargetLoweringObjectFileImpl.h"
#include "llvm/CodeGenTypes/MachineValueType.h"
#include "llvm/IR/DerivedTypes.h"
#include "llvm/IR/EHPersonalities.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Mangler.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Type.h"
#include "llvm/MC/MCAsmInfo.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCInstBuilder.h"
#include "llvm/MC/MCSectionCOFF.h"
#include "llvm/MC/MCSectionELF.h"
#include "llvm/MC/MCSectionMachO.h"
#include "llvm/MC/MCStreamer.h"
#include "llvm/MC/MCSymbol.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Target/TargetMachine.h"
#include "llvm/Transforms/Utils/KCFIHash.h"

using namespace llvm;

X86AsmPrinter::X86AsmPrinter(TargetMachine &TM,
                             std::unique_ptr<MCStreamer> Streamer)
    : AsmPrinter(TM, std::move(Streamer), ID), FM(*this) {
  GetPSI = [this](Module &M) -> ProfileSummaryInfo * {
    if (auto *PSIW = getAnalysisIfAvailable<ProfileSummaryInfoWrapperPass>())
      return &PSIW->getPSI();
    return nullptr;
  };
  GetSDPI = [this](Module &M) -> StaticDataProfileInfo * {
    if (auto *SDPIW =
            getAnalysisIfAvailable<StaticDataProfileInfoWrapperPass>())
      return &SDPIW->getStaticDataProfileInfo();
    return nullptr;
  };
}

//===----------------------------------------------------------------------===//
// Primitive Helper Functions.
//===----------------------------------------------------------------------===//

/// runOnMachineFunction - Emit the function body.
///
bool X86AsmPrinter::runOnMachineFunction(MachineFunction &MF) {
  PSI = GetPSI(*MF.getFunction().getParent());
  SDPI = GetSDPI(*MF.getFunction().getParent());

  Subtarget = &MF.getSubtarget<X86Subtarget>();
  if (isFunctionOverrideResolver(MF.getFunction()))
    return false;

  SMShadowTracker.startFunction(MF);
  AsyncEHRanges.clear();
  CodeEmitter.reset(TM.getTarget().createMCCodeEmitter(
      *Subtarget->getInstrInfo(), MF.getContext()));

  const Module *M = MF.getFunction().getParent();
  EmitFPOData = Subtarget->isTargetWin32() && M->getCodeViewFlag();

  IndCSPrefix = M->getModuleFlag("indirect_branch_cs_prefix");

  SetupMachineFunction(MF);
  fuseImportCalls();

  // The object states what is dead at an instruction that the assembler may
  // make a site of a symbol: the flags, which the linker's forms of the site
  // may change, and the registers it may load an address into. One walk of a
  // block from what lives out of it finds what lives into each instruction.
  DeadAt.clear();
  if (mayFuseSites()) {
    const X86RegisterInfo *TRI = Subtarget->getRegisterInfo();
    for (const MachineBasicBlock &MBB : MF) {
      LiveRegUnits Live(*TRI);
      Live.addLiveOuts(MBB);
      for (const MachineInstr &MI : reverse(MBB)) {
        if (MI.isDebugInstr())
          continue;
        Live.stepBackward(MI);
        // A step of a record chain names its record only for its marker.
        bool Names = false;
        for (const MachineOperand &MO : MI.operands())
          Names |= MO.isGlobal() || MO.isSymbol() || MO.isMCSymbol() ||
                   MO.isCPI() || MO.isJTI() || MO.isBlockAddress();
        if (!Names || MI.isCall() || X86::getTlsStep(MI.getOpcode()))
          continue;
        uint32_t Dead = Live.available(X86::EFLAGS) ? 1u << 16 : 0;
        for (MCPhysReg Reg : X86::GR64RegClass)
          if (TRI->getEncodingValue(Reg) < 16 &&
              !MF.getRegInfo().isReserved(Reg) && Live.available(Reg))
            Dead |= 1u << TRI->getEncodingValue(Reg);
        if (Dead)
          DeadAt[&MI] = Dead;
      }
    }
  }

  if (Subtarget->isTargetCOFF()) {
    bool Local = MF.getFunction().hasLocalLinkage();
    OutStreamer->beginCOFFSymbolDef(CurrentFnSym);
    OutStreamer->emitCOFFSymbolStorageClass(
        Local ? COFF::IMAGE_SYM_CLASS_STATIC : COFF::IMAGE_SYM_CLASS_EXTERNAL);
    OutStreamer->emitCOFFSymbolType(COFF::IMAGE_SYM_DTYPE_FUNCTION
                                    << COFF::SCT_COMPLEX_TYPE_SHIFT);
    OutStreamer->endCOFFSymbolDef();
  }

  // Emit the rest of the function body.
  emitFunctionBody();

  // Emit the XRay table for this function.
  emitXRayTable();

  EmitFPOData = false;

  IndCSPrefix = false;

  // We didn't modify anything.
  return false;
}

const MachineOperand *X86AsmPrinter::getImportPointer(const MachineInstr &MI,
                                                      unsigned Op) {
  const MachineOperand &Pointer = MI.getOperand(Op + X86::AddrDisp);
  return MI.getOperand(Op + X86::AddrBaseReg).getReg() == X86::RIP &&
                 !MI.getOperand(Op + X86::AddrSegmentReg).getReg() &&
                 (Pointer.isGlobal() || Pointer.isSymbol()) &&
                 (Pointer.getTargetFlags() == X86II::MO_DLLIMPORT ||
                  Pointer.getTargetFlags() == X86II::MO_COFFSTUB) &&
                 !Pointer.getOffset()
             ? &Pointer
             : nullptr;
}

// Whether the je or jne directly after \p MI alone reads the flags it sets; a
// hint that the branch is taken would be a prefix between the two.
static bool isTestedAlone(const MachineInstr &MI, const X86Subtarget &ST) {
  const MachineBasicBlock &MBB = *MI.getParent();
  MachineBasicBlock::const_iterator Jcc =
      next_nodbg(MachineBasicBlock::const_iterator(MI), MBB.end());
  return Jcc != MBB.end() && Jcc->getOpcode() == X86::JCC_1 &&
         (Jcc->getOperand(1).getImm() == X86::COND_E ||
          Jcc->getOperand(1).getImm() == X86::COND_NE) &&
         MBB.computeRegisterLiveness(ST.getRegisterInfo(), X86::EFLAGS,
                                     std::next(Jcc)) ==
             MachineBasicBlock::LQR_Dead &&
         !(ST.hasBranchHint() && ST.getCLOpts().enable_branch_hint);
}

void X86AsmPrinter::fuseImportCalls() {
  // Import call optimization has its own forms of a call and a tail call
  // through an import pointer, and a load that is hardened against load value
  // injection stays.
  auto IsPointerLoad = [&](const MachineInstr &MI) {
    return MI.getOpcode() == X86::MOV64rm && !EnableImportCallOptimization &&
           !Subtarget->useLVILoadHardening() && getImportPointer(MI, 1);
  };
  const X86InstrInfo *TII = Subtarget->getInstrInfo();
  const TargetRegisterInfo *TRI = Subtarget->getRegisterInfo();
  // Where the function is not optimized the instructions stay but for the
  // load of a call, which is the call's.
  bool Edits = optimizesFusedSites();

  // The constant that an add or a sub with dead flags gives the register
  // that the load of a pointer directly before it wrote is a lea's, which
  // changes no flag: the linker folds it into the load where it binds the
  // pointer, and nothing has to state or prove what that does to the flags.
  if (Edits)
    for (MachineBasicBlock &MBB : *MF)
      for (MachineInstr &Load : MBB) {
        MachineBasicBlock::iterator MI =
            next_nodbg(MachineBasicBlock::iterator(Load), MBB.end());
        if (!IsPointerLoad(Load) || MI == MBB.end())
          continue;
        Register Reg = Load.getOperand(0).getReg();
        // A lea that alone reads the load's register and gives the sum to
        // another has the load write that one.
        if (MI->getOpcode() == X86::LEA64r &&
            MI->getOperand(1 + X86::AddrBaseReg).getReg() == Reg &&
            !MI->getOperand(1 + X86::AddrIndexReg).getReg() &&
            MI->getOperand(1 + X86::AddrDisp).isImm() &&
            MI->getOperand(0).getReg() != Reg) {
          SmallVector<MachineInstr *, 2> DebugValues;
          bool Alone = true;
          forEachReader(Load, DebugValues,
                        [&](MachineInstr &I) { Alone &= &I == &*MI; });
          if (Alone) {
            Load.getOperand(0).setReg(MI->getOperand(0).getReg());
            MI->getOperand(1 + X86::AddrBaseReg)
                .setReg(MI->getOperand(0).getReg());
            for (MachineInstr *DebugValue : DebugValues)
              DebugValue->setDebugValueUndef();
          }
          continue;
        }
        bool IsSub = MI->getOpcode() == X86::SUB64ri32;
        if ((!IsSub && MI->getOpcode() != X86::ADD64ri32) ||
            MI->getOperand(0).getReg() != Reg || !MI->getOperand(2).isImm() ||
            MBB.computeRegisterLiveness(TRI, X86::EFLAGS, std::next(MI)) !=
                MachineBasicBlock::LQR_Dead)
          continue;
        int64_t Imm =
            IsSub ? -MI->getOperand(2).getImm() : MI->getOperand(2).getImm();
        if (!isInt<28>(Imm))
          continue;
        BuildMI(MBB, MI, MI->getDebugLoc(), TII->get(X86::LEA64r), Reg)
            .addReg(Reg, RegState::Kill)
            .addImm(1)
            .addReg(0)
            .addImm(Imm)
            .addReg(0);
        MI->eraseFromParent();
      }

  // The word of a thread-local variable's record that MI loads, through the
  // record's address that Load loaded.
  auto GetWord = [&](const MachineInstr &Load, const MachineInstr &MI) -> int {
    const MachineOperand &Pointer = Load.getOperand(1 + X86::AddrDisp);
    unsigned Size = MI.getOpcode() == X86::MOV64rm ? 8 : 4;
    if (!COFF::isTlsRecordName(Pointer.isSymbol()
                                   ? Pointer.getSymbolName()
                                   : Pointer.getGlobal()->getName()) ||
        (Size == 4 && MI.getOpcode() != X86::MOV32rm))
      return -1;
    const MachineOperand &Disp = MI.getOperand(1 + X86::AddrDisp);
    if (MI.getOperand(1 + X86::AddrIndexReg).getReg() || !Disp.isImm() ||
        COFF::getTlsRecordWordSize(Disp.getImm()) != Size)
      return -1;
    return Disp.getImm();
  };

  // The linker gives an index the offset in the place of the register that
  // held it, for which the add of two registers has no form that leaves the
  // flags as they were. Where they are dead, the add of an offset that was
  // loaded from a record is an lea, which has one.
  if (Edits)
    for (MachineBasicBlock &MBB : *MF)
      for (MachineInstr &Word : MBB) {
        if (Word.getOpcode() != X86::MOV32rm &&
            Word.getOpcode() != X86::MOV64rm)
          continue;
        Register Base = Word.getOperand(1 + X86::AddrBaseReg).getReg();
        const MachineInstr *Pointer = nullptr;
        if (!Base ||
            !hasOnlySetters(Base, Word,
                            [&](const MachineInstr &I) {
                              Pointer = &I;
                              return IsPointerLoad(I);
                            }) ||
            !Pointer || GetWord(*Pointer, Word) < 0)
          continue;
        SmallVector<MachineInstr *, 2> DebugValues, Adds;
        forEachReader(Word, DebugValues, [&](MachineInstr &I) {
          if (I.getOpcode() == X86::ADD64rr &&
              I.getOperand(2).getReg() != X86::RSP &&
              I.getParent()->computeRegisterLiveness(
                  TRI, X86::EFLAGS,
                  std::next(MachineBasicBlock::iterator(I))) ==
                  MachineBasicBlock::LQR_Dead)
            Adds.push_back(&I);
        });
        for (MachineInstr *Add : Adds) {
          Add->addRegisterDead(X86::EFLAGS, TRI);
          if (TII->convertToThreeAddress(*Add, nullptr))
            Add->eraseFromParent();
        }
      }

  findFusedSites(
      IsPointerLoad,
      [&](const MachineInstr &Load, const MachineInstr &MI, unsigned &Op) {
        // A step of a record chain reads as its instruction does.
        const X86::TlsStepInfo *Step = X86::getTlsStep(MI.getOpcode());
        COFF::FusedUse Use = X86::getFusedUse(
            MI, TII->get(Step ? Step->Real : MI.getOpcode()), Op);
        // Only an optimized function states more than its calls. The lea of
        // a constant is stated directly after its load, and an access where
        // the instruction that the assembler is given is one as well.
        bool IsCall =
            Use == COFF::FusedUse::Call || Use == COFF::FusedUse::Jump;
        if (!IsCall && !Edits)
          return COFF::FusedUse::None;
        if (Use == COFF::FusedUse::Add &&
            next_nodbg(MachineBasicBlock::const_iterator(Load),
                       Load.getParent()->end()) !=
                MachineBasicBlock::const_iterator(MI))
          return COFF::FusedUse::None;
        // A test is one whose result the je or jne after it alone reads.
        if (Use == COFF::FusedUse::Test && !isTestedAlone(MI, *Subtarget))
          return COFF::FusedUse::None;
        if (unsigned InstOp;
            (Use == COFF::FusedUse::Access || Use == COFF::FusedUse::Index) &&
            (getLoweredFusedUse(MI, InstOp) != Use || InstOp != Op))
          return COFF::FusedUse::None;
        return Use;
      },
      /*AccessNeedsRead=*/false, /*SharesSites=*/false, GetWord,
      [](const MachineInstr &MI) {
        const X86::TlsStepInfo *Step = X86::getTlsStep(MI.getOpcode());
        return Step ? int(Step->Step) : -1;
      },
      [&](MachineInstr &Read, const AsmPrinter::FusedSiteList &Sites) {
        // The load of a fused add stays, and takes the sum where the linker
        // binds its pointer.
        if (Sites[0].second == COFF::FusedUse::Add) {
          FusedSites[Sites[0].first] = {&Read, COFF::FusedUse::Add};
          return true;
        }
        MachineBasicBlock &MBB = *Read.getParent();
        MachineInstr *Site = Sites[0].first;
        // A test that alone reads the load, in its block, is the compare of
        // the pointer in memory with zero, which takes no register and which
        // the linker deletes where it binds the pointer.
        if (Sites.size() == 1 && Site->getParent() == &MBB &&
            Sites[0].second == COFF::FusedUse::Test) {
          MachineInstrBuilder New = BuildMI(MBB, *Site, Site->getDebugLoc(),
                                            TII->get(X86::CMP64mi32));
          for (unsigned I = 1; I <= X86::AddrNumOperands; ++I)
            New.add(Read.getOperand(I));
          New.addImm(0)->setMemRefs(*MF, Read.memoperands());
          FusedSites[New] = {New, COFF::FusedUse::Test};
          Site->eraseFromParent();
          Read.eraseFromParent();
          return true;
        }
        // A load that serves one call, in its own block, is the call's
        // operand: a call loads its target for itself where it is emitted,
        // and a tail call jumps through the pointer in memory.
        MachineInstr *CopyMI = nullptr;
        if (Sites.size() == 1 && Site->getParent() == &MBB &&
            (Sites[0].second == COFF::FusedUse::Call ||
             Sites[0].second == COFF::FusedUse::Jump))
          if (MachineInstr *New = TII->foldMemoryOperandImpl(
                  *MF, *Site, 0,
                  ArrayRef(&Read.getOperand(1), X86::AddrNumOperands),
                  Site->getIterator(), /*Size=*/0, Align(8),
                  /*AllowCommute=*/false, CopyMI)) {
            New->setMemRefs(*MF, Read.memoperands());
            // The unwinder takes a jmp through RIP without REX.W.
            if (New->getOpcode() == X86::TAILJMPm64_REX)
              New->setDesc(TII->get(X86::TAILJMPm64));
            if (Site->shouldUpdateAdditionalCallInfo())
              MF->moveAdditionalCallInfo(Site, New);
            Site->eraseFromParent();
            Read.eraseFromParent();
            return true;
          }
        if (!Edits)
          return false;
        // In code that the linker does not resize it gives the bytes of a
        // read it drops to the instruction after it, as CS overrides, where
        // the two are at most 15 bytes and no padding or other read lies
        // between them. A read that no such instruction follows moves back
        // over one that does not touch its register and can take its bytes.
        Register Reg = Read.getOperand(0).getReg();
        unsigned Room = 15 - getCarriedLength(Read);
        auto Carries = [&](const MachineInstr *MI) {
          unsigned Length =
              MI && !IsPointerLoad(*MI) ? getCarriedLength(*MI) : 0;
          return Length && Length <= Room;
        };
        const MachineInstr *Next = nullptr;
        MachineBasicBlock::iterator I = std::next(Read.getIterator());
        for (MachineBasicBlock *Block = &MBB;;) {
          while (I != Block->end() && I->isMetaInstruction())
            ++I;
          if (I != Block->end()) {
            Next = &*I;
            break;
          }
          MachineFunction::iterator Following = std::next(Block->getIterator());
          if (Following == MF->end() || Following->getAlignment() != Align(1) ||
              Following->getSectionID() != MBB.getSectionID() ||
              Following->isEHFuncletEntry())
            break;
          Block = &*Following;
          I = Block->begin();
        }
        auto Before = [&](MachineBasicBlock::iterator It) {
          while (It != MBB.begin())
            if (!(--It)->isDebugInstr())
              return It;
          return MBB.end();
        };
        MachineBasicBlock::iterator Prev = Before(Read.getIterator());
        if (Carries(Next) || Prev == MBB.end())
          return false;
        MachineBasicBlock::iterator Earlier = Before(Prev);
        if (!Carries(&*Prev) || Prev->readsRegister(Reg, TRI) ||
            Prev->modifiesRegister(Reg, TRI) ||
            Prev->getFlag(MachineInstr::FrameSetup) ||
            Prev->getFlag(MachineInstr::FrameDestroy) ||
            (Earlier != MBB.end() && IsPointerLoad(*Earlier)))
          return false;
        MBB.splice(Prev, &MBB, Read.getIterator());
        return false;
      });
  // A call or a tail call that did not take its load as its operand reads
  // the register as any other instruction does, which no fused type of
  // x86-64 states, so nothing is stated of that load.
  SmallPtrSet<const MachineInstr *, 4> Plain;
  for (const auto &[MI, Site] : FusedSites)
    if (Site.Use == COFF::FusedUse::Call || Site.Use == COFF::FusedUse::Jump)
      Plain.insert(Site.Load);
  FusedSites.remove_if(
      [&](const auto &Site) { return Plain.contains(Site.second.Load); });
  // The compare of a record's guard with zero, for the je or jne after it
  // alone, is the guard's test, which the linker deletes where the guard is
  // set for good.
  for (auto &[MI, Site] : FusedSites)
    if (Site.Use == COFF::FusedUse::Index && (Site.Index & 15) == 12 &&
        MI->getOpcode() == X86::CMP8mi &&
        MI->getOperand(X86::AddrNumOperands).isImm() &&
        !MI->getOperand(X86::AddrNumOperands).getImm() &&
        isTestedAlone(*MI, *Subtarget))
      Site.Index |= COFF::SiteFactGuardTest;
  findValueOnlySites(
      IsPointerLoad, /*IsPage=*/nullptr,
      // The base of a memory operand that no segment register moves.
      [](const MachineInstr &MI) -> const MachineOperand * {
        int Mem = X86II::getMemoryOperandNo(MI.getDesc().TSFlags);
        if (Mem < 0)
          return nullptr;
        Mem += X86II::getOperandBias(MI.getDesc());
        return MI.getOperand(Mem + X86::AddrSegmentReg).getReg()
                   ? nullptr
                   : &MI.getOperand(Mem + X86::AddrBaseReg);
      },
      /*IsAccess=*/nullptr);
}

void X86AsmPrinter::emitFunctionBodyStart() {
  if (EmitFPOData) {
    auto *XTS =
        static_cast<X86TargetStreamer *>(OutStreamer->getTargetStreamer());
    XTS->emitFPOProc(
        CurrentFnSym,
        MF->getInfo<X86MachineFunctionInfo>()->getArgumentStackSize());
  }

  // An exception table that covers every instruction has each call site a
  // byte early, for a search by the address before the frame's own. A site
  // that begins the function has a NOP ahead of it to be that byte: one with
  // no instruction ahead of it but a pseudo, which may emit nothing.
  if (usesAsyncEHTables(MF->getFunction()))
    for (const MachineBasicBlock &MBB : *MF)
      for (const MachineInstr &MI : MBB) {
        if (MI.isEHLabel())
          EmitAndCountInstruction(MCInstBuilder(X86::NOOP));
        if (MI.isEHLabel() || !MI.isPseudo())
          return;
      }
}

void X86AsmPrinter::emitFunctionBodyEnd() {
  for (const KCFISlowPath &P : KCFISlowPaths) {
    OutStreamer->emitLabel(P.Slow);
    if (P.Target != P.In)
      EmitAndCountInstruction(
          MCInstBuilder(X86::MOV64rr).addReg(P.In).addReg(P.Target));
    EmitAndCountInstruction(
        MCInstBuilder(X86::CALL64pcrel32)
            .addExpr(MCSymbolRefExpr::create(P.Thunk, OutContext)));
    EmitAndCountInstruction(
        MCInstBuilder(X86::JMP_1)
            .addExpr(MCSymbolRefExpr::create(P.Resume, OutContext)));
  }
  KCFISlowPaths.clear();
  if (ThreadPointerCheckFail) {
    OutStreamer->emitLabel(ThreadPointerCheckFail);
    EmitAndCountInstruction(MCInstBuilder(X86::MOV32ri)
                                .addReg(X86::ECX)
                                .addImm(COFF::TP::ThreadPointerCheckFailure));
    EmitAndCountInstruction(MCInstBuilder(X86::INT).addImm(0x29));
    ThreadPointerCheckFail = nullptr;
  }
  if (EmitFPOData) {
    auto *XTS =
        static_cast<X86TargetStreamer *>(OutStreamer->getTargetStreamer());
    XTS->emitFPOEndProc();
  }
}

// Adds the memory operand Base + Disp.
static MCInstBuilder addMem(MCInstBuilder B, MCRegister Base, MCOperand Disp) {
  B.addReg(Base).addImm(1).addReg(0).addOperand(Disp).addReg(0);
  return B;
}

static MCOperand symbolRef(MCContext &Ctx, const MCSymbol *Sym) {
  return MCOperand::createExpr(MCSymbolRefExpr::create(Sym, Ctx));
}
static MCOperand symbolRef(MCContext &Ctx, StringRef Name) {
  return symbolRef(Ctx, Ctx.getOrCreateSymbol(Name));
}

// The compare leaves the default in R11. The CFG dispatch takes its target in
// RAX, where a System V variadic call passes AL, so such a default's tail and
// every own entry take it in R10.
static bool passesAL(const X86Subtarget &STI, const Function &F) {
  return F.isVarArg() && !STI.isCallingConvWin64(F.getCallingConv());
}

static bool hasTypePrefix(const Function &F) {
  return F.hasMetadata(LLVMContext::MD_kcfi_type) &&
         getFunctionTypePrefixMarker(F) && F.getParent()->getModuleFlag("kcfi");
}

void X86AsmPrinter::emitOverridableCompare() {
  EmitAndCountInstruction(
      addMem(MCInstBuilder(X86::LEA64r).addReg(X86::R11), X86::RIP,
             symbolRef(OutContext, CurrentFnSym)));
  EmitAndCountInstruction(addMem(MCInstBuilder(X86::CMP64mr), X86::RIP,
                                 symbolRef(OutContext, OverridableWord))
                              .addReg(X86::R11));
}

void X86AsmPrinter::emitOverridableBranch(bool Equal, const MCSymbol *Label) {
  EmitAndCountInstruction(MCInstBuilder(X86::JCC_1)
                              .addOperand(symbolRef(OutContext, Label))
                              .addImm(Equal ? X86::COND_E : X86::COND_NE));
}

bool X86AsmPrinter::emitOverridableTarget(bool Own) {
  const Function &F = MF->getFunction();
  bool Typed = hasTypePrefix(F);
  // An untyped own entry jumps through the word itself.
  if (Own && !Typed)
    return false;
  MCRegister Target = Own || passesAL(*Subtarget, F) ? X86::R10 : X86::RAX;
  EmitAndCountInstruction(
      addMem(MCInstBuilder(X86::MOV64rm).addReg(Target), X86::RIP,
             symbolRef(OutContext, OverridableWord)));
  if (!Typed)
    return false;
  MCRegister Prefix = Target == X86::R10 ? X86::R11 : X86::R10;
  MCOperand Disp = MCOperand::createImm(
      -8 - F.getFnAttributeAsParsedInteger("patchable-function-prefix"));
  EmitAndCountInstruction(
      addMem(MCInstBuilder(X86::MOV64rm).addReg(Prefix), X86::R11, Disp));
  EmitAndCountInstruction(
      addMem(MCInstBuilder(X86::CMP64mr), Target, Disp).addReg(Prefix));
  return true;
}

void X86AsmPrinter::emitOverridableJump(bool Own) {
  const Function &F = MF->getFunction();
  if (Own && hasTypePrefix(F)) {
    EmitAndCountInstruction(MCInstBuilder(X86::JMP64r).addReg(X86::R10));
  } else if (Own) {
    EmitAndCountInstruction(addMem(MCInstBuilder(X86::JMP64m), X86::RIP,
                                   symbolRef(OutContext, OverridableWord)));
  } else if (!passesAL(*Subtarget, F)) {
    EmitAndCountInstruction(
        addMem(MCInstBuilder(X86::JMP64m), X86::RIP,
               symbolRef(OutContext, "__guard_dispatch_icall_fptr")));
  } else {
    // The check function takes its target in RCX and writes R10, R11 and
    // RAX. Three words keep the stack aligned for its call, in a frame with
    // unwind data of its own, whose epilogue the pops and the REX.W jump are.
    MCSymbol *Begin = createTempSymbol("ovr_check");
    OutStreamer->emitLabel(Begin);
    OutStreamer->emitWinCFIStartProc(Begin);
    for (MCRegister R : {X86::RAX, X86::RCX, X86::R10}) {
      EmitAndCountInstruction(MCInstBuilder(X86::PUSH64r).addReg(R));
      OutStreamer->emitWinCFIPushReg(R);
    }
    OutStreamer->emitWinCFIEndProlog();
    EmitAndCountInstruction(
        MCInstBuilder(X86::MOV64rr).addReg(X86::RCX).addReg(X86::R10));
    EmitAndCountInstruction(
        addMem(MCInstBuilder(X86::CALL64m), X86::RIP,
               symbolRef(OutContext, "__guard_check_icall_fptr")));
    for (MCRegister R : {X86::R10, X86::RCX, X86::RAX})
      EmitAndCountInstruction(MCInstBuilder(X86::POP64r).addReg(R));
    EmitAndCountInstruction(MCInstBuilder(X86::JMP64r_REX).addReg(X86::R10));
    OutStreamer->emitWinCFIEndProc();
  }
}

void X86AsmPrinter::emitOverridableTrap() {
  EmitAndCountInstruction(MCInstBuilder(X86::TRAP));
}

uint32_t X86AsmPrinter::MaskKCFIType(uint32_t Value) {
  return getX86KCFIType(Value);
}

void X86AsmPrinter::EmitKCFITypePadding(const GlobalObject &GO,
                                        unsigned TypeBytes) {
  // An ifunc's stub is aligned as a Control Flow Guard target, and nothing
  // runs into it.
  const auto *F = dyn_cast<Function>(&GO);
  if (!F)
    return OutStreamer->emitFill(offsetToAlignment(TypeBytes, Align(16)), 0xcc);

  // Keep the function entry aligned, taking patchable-function-prefix into
  // account if set.
  int64_t PrefixBytes =
      F->getFnAttributeAsParsedInteger("patchable-function-prefix");

  // Also take the type identifier into account if we're emitting
  // one. Otherwise, just pad with nops.
  PrefixBytes += TypeBytes;

  emitNops(offsetToAlignment(PrefixBytes, MF->getPreferredAlignment()));
}

/// emitKCFITypeId - Emit the KCFI type information in architecture specific
/// format.
void X86AsmPrinter::emitKCFITypeId(const GlobalObject &F) {
  if (!F.getParent()->getModuleFlag("kcfi"))
    return;

  ConstantInt *Type = nullptr;
  if (const MDNode *MD = F.getMetadata(LLVMContext::MD_kcfi_type))
    Type = mdconst::extract<ConstantInt>(MD->getOperand(0));

  // If we don't have a type to emit, just emit padding if needed to maintain
  // the same alignment for all functions.
  if (!Type) {
    EmitKCFITypePadding(F, /*TypeBytes=*/0);
    return;
  }

  // Emit a function symbol for the type data to avoid unreachable instruction
  // warnings from binary validation tools, and use the same linkage as the
  // parent function. Note that using local linkage would result in duplicate
  // symbols for weak parent functions. On COFF, however, a linker treats an
  // external symbol that only a discarded COMDAT copy defines as undefined, so
  // keep the symbol local there, which lets a copy without type data prevail.
  // A function type prefix is named after the function's symbol, as a linker
  // finds it.
  MCSymbol *FnSym = OutContext.getOrCreateSymbol(
      "__cfi_" + (getFunctionTypePrefixMarker(F) ? getSymbol(&F)->getName()
                                                 : F.getName()));
  if (!TM.getTargetTriple().isOSBinFormatCOFF())
    emitLinkage(&F, FnSym);
  if (MAI.hasDotTypeDotSizeDirective())
    OutStreamer->emitSymbolAttribute(FnSym, MCSA_ELF_TypeFunction);

  // Embed the type hash in the X86::MOV32ri instruction to avoid special
  // casing object file parsers. The instruction is 5 bytes long.
  const Module *M = F.getParent();
  const GlobalValue *TPEntry = nullptr;
  if (const ConstantInt *Marker = getFunctionTypePrefixMarker(F)) {
    // In a function type prefix a 7-byte nopl precedes the move, with the
    // marker as its displacement, so that the 8 bytes before the type are
    // fixed. Words before them, the second type of a function that can fill a
    // vtable slot and the offset of the entry that is passed the thread
    // pointer, are stated by the nopl's base register. The symbol follows the
    // padding and so marks the prefix's start.
    unsigned Words = getTypePrefixWords(F, &TPEntry);
    EmitKCFITypePadding(F, 12 + 4 * llvm::popcount(Words));
    OutStreamer->emitLabel(FnSym);
    if (const MDNode *VfnMD = F.getMetadata("kcfi_vfn_type"))
      OutStreamer->emitInt32(MaskKCFIType(
          mdconst::extract<ConstantInt>(VfnMD->getOperand(0))->getZExtValue()));
    if (TPEntry)
      emitThreadPointerEntryOffset(
          TPEntry, 16 + cast<Function>(F).getFnAttributeAsParsedInteger(
                            "patchable-function-prefix"));
    const MCPhysReg Bases[] = {X86::RAX, X86::RCX, X86::RDX, X86::RBX};
    MCInst Nop = MCInstBuilder(X86::NOOPL)
                     .addReg(Bases[Words])
                     .addImm(1)
                     .addReg(X86::NoRegister)
                     .addImm(static_cast<int32_t>(Marker->getZExtValue()))
                     .addReg(X86::NoRegister);
    Nop.setFlags(X86::IP_USE_DISP32);
    OutStreamer->emitInstruction(Nop, *Subtarget);
  } else {
    OutStreamer->emitLabel(FnSym);
    EmitKCFITypePadding(F, 5);
  }
  unsigned DestReg = X86::EAX;

  if (M->getModuleFlag("kcfi-arity")) {
    // The ArityToRegMap assumes the 64-bit SysV ABI.
    [[maybe_unused]] const auto &Triple = M->getTargetTriple();
    assert(Triple.isX86_64() && !Triple.isOSWindows());

    // Determine the function's arity (i.e., the number of arguments) at the ABI
    // level by counting the number of parameters that are passed
    // as registers, such as pointers and 64-bit (or smaller) integers. The
    // Linux x86-64 ABI allows up to 6 integer parameters to be passed in GPRs.
    // Additional parameters or parameters larger than 64 bits may be passed on
    // the stack, in which case the arity is denoted as 7. Floating-point
    // arguments passed in XMM0-XMM7 are not counted toward arity because
    // floating-point values are not relevant to enforcing kCFI at this time.
    const unsigned ArityToRegMap[8] = {X86::EAX, X86::ECX, X86::EDX, X86::EBX,
                                       X86::ESP, X86::EBP, X86::ESI, X86::EDI};
    int Arity;
    if (MF->getInfo<X86MachineFunctionInfo>()->getArgumentStackSize() > 0) {
      Arity = 7;
    } else {
      Arity = 0;
      for (const auto &LI : MF->getRegInfo().liveins()) {
        auto Reg = LI.first;
        if (X86::GR8RegClass.contains(Reg) || X86::GR16RegClass.contains(Reg) ||
            X86::GR32RegClass.contains(Reg) ||
            X86::GR64RegClass.contains(Reg)) {
          ++Arity;
        }
      }
    }
    DestReg = ArityToRegMap[Arity];
  }

  OutStreamer->emitInstruction(
      MCInstBuilder(X86::MOV32ri)
          .addReg(DestReg)
          .addImm(MaskKCFIType(Type->getZExtValue()) |
                  (TPEntry ? COFF::ThreadPointerTypeTag : 0)),
      *Subtarget);

  if (MAI.hasDotTypeDotSizeDirective()) {
    MCSymbol *EndSym = OutContext.createTempSymbol("cfi_func_end");
    OutStreamer->emitLabel(EndSym);

    const MCExpr *SizeExp = MCBinaryExpr::createSub(
        MCSymbolRefExpr::create(EndSym, OutContext),
        MCSymbolRefExpr::create(FnSym, OutContext), OutContext);
    OutStreamer->emitELFSize(FnSym, SizeExp);
  }
}

/// PrintSymbolOperand - Print a raw symbol reference operand.  This handles
/// jump tables, constant pools, global address and external symbols, all of
/// which print to a label with various suffixes for relocation types etc.
void X86AsmPrinter::PrintSymbolOperand(const MachineOperand &MO,
                                       raw_ostream &O) {
  switch (MO.getType()) {
  default: llvm_unreachable("unknown symbol type!");
  case MachineOperand::MO_ConstantPoolIndex:
    GetCPISymbol(MO.getIndex())->print(O, MAI);
    printOffset(MO.getOffset(), O);
    break;
  case MachineOperand::MO_GlobalAddress: {
    const GlobalValue *GV = MO.getGlobal();

    MCSymbol *GVSym;
    if (MO.getTargetFlags() == X86II::MO_DARWIN_NONLAZY ||
        MO.getTargetFlags() == X86II::MO_DARWIN_NONLAZY_PIC_BASE)
      GVSym = getSymbolWithGlobalValueBase(GV, "$non_lazy_ptr");
    else
      GVSym = getSymbolPreferLocal(*GV);

    // Handle dllimport linkage.
    if (MO.getTargetFlags() == X86II::MO_DLLIMPORT)
      GVSym = OutContext.getOrCreateSymbol(Twine("__imp_") + GVSym->getName());
    else if (MO.getTargetFlags() == X86II::MO_COFFSTUB)
      GVSym =
          OutContext.getOrCreateSymbol(Twine(".refptr.") + GVSym->getName());

    if (MO.getTargetFlags() == X86II::MO_DARWIN_NONLAZY ||
        MO.getTargetFlags() == X86II::MO_DARWIN_NONLAZY_PIC_BASE) {
      MCSymbol *Sym = getSymbolWithGlobalValueBase(GV, "$non_lazy_ptr");
      MachineModuleInfoImpl::StubValueTy &StubSym =
          MMI->getObjFileInfo<MachineModuleInfoMachO>().getGVStubEntry(Sym);
      if (!StubSym.getPointer())
        StubSym = MachineModuleInfoImpl::StubValueTy(getSymbol(GV),
                                                     !GV->hasInternalLinkage());
    }

    // If the name begins with a dollar-sign, enclose it in parens.  We do this
    // to avoid having it look like an integer immediate to the assembler.
    if (GVSym->getName()[0] != '$')
      GVSym->print(O, MAI);
    else {
      O << '(';
      GVSym->print(O, MAI);
      O << ')';
    }
    printOffset(MO.getOffset(), O);
    break;
  }
  }

  switch (MO.getTargetFlags()) {
  default:
    llvm_unreachable("Unknown target flag on GV operand");
  case X86II::MO_NO_FLAG:    // No flag.
    break;
  case X86II::MO_DARWIN_NONLAZY:
  case X86II::MO_DLLIMPORT:
  case X86II::MO_COFFSTUB:
    // These affect the name of the symbol, not any suffix.
    break;
  case X86II::MO_GOT_ABSOLUTE_ADDRESS:
    O << " + [.-";
    MF->getPICBaseSymbol()->print(O, MAI);
    O << ']';
    break;
  case X86II::MO_PIC_BASE_OFFSET:
  case X86II::MO_DARWIN_NONLAZY_PIC_BASE:
    O << '-';
    MF->getPICBaseSymbol()->print(O, MAI);
    break;
  case X86II::MO_TLSGD:     O << "@TLSGD";     break;
  case X86II::MO_TLSLD:     O << "@TLSLD";     break;
  case X86II::MO_TLSLDM:    O << "@TLSLDM";    break;
  case X86II::MO_GOTTPOFF:  O << "@GOTTPOFF";  break;
  case X86II::MO_INDNTPOFF: O << "@INDNTPOFF"; break;
  case X86II::MO_TPOFF:     O << "@TPOFF";     break;
  case X86II::MO_DTPOFF:    O << "@DTPOFF";    break;
  case X86II::MO_NTPOFF:    O << "@NTPOFF";    break;
  case X86II::MO_GOTNTPOFF: O << "@GOTNTPOFF"; break;
  case X86II::MO_GOTPCREL:  O << "@GOTPCREL";  break;
  case X86II::MO_GOTPCREL_NORELAX: O << "@GOTPCREL_NORELAX"; break;
  case X86II::MO_GOT:       O << "@GOT";       break;
  case X86II::MO_GOTOFF:    O << "@GOTOFF";    break;
  case X86II::MO_PLT:       O << "@PLT";       break;
  case X86II::MO_TLVP:      O << "@TLVP";      break;
  case X86II::MO_TLVP_PIC_BASE:
    O << "@TLVP" << '-';
    MF->getPICBaseSymbol()->print(O, MAI);
    break;
  case X86II::MO_SECREL:    O << "@SECREL32";  break;
  }
}

void X86AsmPrinter::PrintOperand(const MachineInstr *MI, unsigned OpNo,
                                 raw_ostream &O) {
  const MachineOperand &MO = MI->getOperand(OpNo);
  const bool IsATT = MI->getInlineAsmDialect() == InlineAsm::AD_ATT;
  switch (MO.getType()) {
  default: llvm_unreachable("unknown operand type!");
  case MachineOperand::MO_Register: {
    if (IsATT)
      O << '%';
    O << X86ATTInstPrinter::getRegisterName(MO.getReg());
    return;
  }

  case MachineOperand::MO_Immediate:
    if (IsATT)
      O << '$';
    O << MO.getImm();
    return;

  case MachineOperand::MO_ConstantPoolIndex:
  case MachineOperand::MO_GlobalAddress: {
    switch (MI->getInlineAsmDialect()) {
    case InlineAsm::AD_ATT:
      O << '$';
      break;
    case InlineAsm::AD_Intel:
      O << "offset ";
      break;
    }
    PrintSymbolOperand(MO, O);
    break;
  }
  case MachineOperand::MO_BlockAddress: {
    MCSymbol *Sym = GetBlockAddressSymbol(MO.getBlockAddress());
    Sym->print(O, MAI);
    break;
  }
  }
}

/// PrintModifiedOperand - Print subregisters based on supplied modifier,
/// deferring to PrintOperand() if no modifier was supplied or if operand is not
/// a register.
void X86AsmPrinter::PrintModifiedOperand(const MachineInstr *MI, unsigned OpNo,
                                         raw_ostream &O, StringRef Modifier) {
  const MachineOperand &MO = MI->getOperand(OpNo);
  if (Modifier.empty() || !MO.isReg())
    return PrintOperand(MI, OpNo, O);
  if (MI->getInlineAsmDialect() == InlineAsm::AD_ATT)
    O << '%';
  Register Reg = MO.getReg();
  if (Modifier.consume_front("subreg")) {
    unsigned Size = (Modifier == "64")   ? 64
                    : (Modifier == "32") ? 32
                    : (Modifier == "16") ? 16
                                         : 8;
    Reg = getX86SubSuperRegister(Reg, Size);
  }
  O << X86ATTInstPrinter::getRegisterName(Reg);
}

/// PrintPCRelImm - This is used to print an immediate value that ends up
/// being encoded as a pc-relative value.  These print slightly differently, for
/// example, a $ is not emitted.
void X86AsmPrinter::PrintPCRelImm(const MachineInstr *MI, unsigned OpNo,
                                  raw_ostream &O) {
  const MachineOperand &MO = MI->getOperand(OpNo);
  switch (MO.getType()) {
  default: llvm_unreachable("Unknown pcrel immediate operand");
  case MachineOperand::MO_Register:
    // pc-relativeness was handled when computing the value in the reg.
    PrintOperand(MI, OpNo, O);
    return;
  case MachineOperand::MO_Immediate:
    O << MO.getImm();
    return;
  case MachineOperand::MO_GlobalAddress:
    PrintSymbolOperand(MO, O);
    return;
  }
}

void X86AsmPrinter::PrintLeaMemReference(const MachineInstr *MI, unsigned OpNo,
                                         raw_ostream &O, StringRef Modifier) {
  const MachineOperand &BaseReg = MI->getOperand(OpNo + X86::AddrBaseReg);
  const MachineOperand &IndexReg = MI->getOperand(OpNo + X86::AddrIndexReg);
  const MachineOperand &DispSpec = MI->getOperand(OpNo + X86::AddrDisp);

  // If we really don't want to print out (rip), don't.
  bool HasBaseReg = BaseReg.getReg() != 0;
  if (HasBaseReg && Modifier == "no-rip" && BaseReg.getReg() == X86::RIP)
    HasBaseReg = false;

  // If we really just want to print out displacement.
  if ((DispSpec.isGlobal() || DispSpec.isSymbol()) && Modifier == "disp-only")
    HasBaseReg = false;

  // HasParenPart - True if we will print out the () part of the mem ref.
  bool HasParenPart = IndexReg.getReg() || HasBaseReg;

  switch (DispSpec.getType()) {
  default:
    llvm_unreachable("unknown operand type!");
  case MachineOperand::MO_Immediate: {
    int DispVal = DispSpec.getImm();
    if (DispVal || !HasParenPart)
      O << DispVal;
    break;
  }
  case MachineOperand::MO_GlobalAddress:
  case MachineOperand::MO_ConstantPoolIndex:
    PrintSymbolOperand(DispSpec, O);
    break;
  }

  if (Modifier == "H")
    O << "+8";

  if (HasParenPart) {
    assert(IndexReg.getReg() != X86::ESP &&
           "X86 doesn't allow scaling by ESP");

    O << '(';
    if (HasBaseReg)
      PrintModifiedOperand(MI, OpNo + X86::AddrBaseReg, O, Modifier);

    if (IndexReg.getReg()) {
      O << ',';
      PrintModifiedOperand(MI, OpNo + X86::AddrIndexReg, O, Modifier);
      unsigned ScaleVal = MI->getOperand(OpNo + X86::AddrScaleAmt).getImm();
      if (ScaleVal != 1)
        O << ',' << ScaleVal;
    }
    O << ')';
  }
}

static bool isSimpleReturn(const MachineInstr &MI) {
  // We exclude all tail calls here which set both isReturn and isCall.
  return MI.getDesc().isReturn() && !MI.getDesc().isCall();
}

static bool isIndirectBranchOrTailCall(const MachineInstr &MI) {
  unsigned Opc = MI.getOpcode();
  return MI.getDesc().isIndirectBranch() /*Make below code in a good shape*/ ||
         Opc == X86::TAILJMPr || Opc == X86::TAILJMPm ||
         Opc == X86::TAILJMPr64 || Opc == X86::TAILJMPm64 ||
         Opc == X86::TCRETURNri || Opc == X86::TCRETURN_WIN64ri ||
         Opc == X86::TCRETURN_HIPE32ri || Opc == X86::TCRETURNmi ||
         Opc == X86::TCRETURN_WINmi64 || Opc == X86::TCRETURNri64 ||
         Opc == X86::TCRETURNmi64 || Opc == X86::TCRETURNri64_ImpCall ||
         Opc == X86::TAILJMPr64_REX || Opc == X86::TAILJMPm64_REX;
}

void X86AsmPrinter::emitBasicBlockEnd(const MachineBasicBlock &MBB) {
  if (KCFICallEmitted) {
    OutStreamer->emitLabel(KCFISlowPaths.back().Resume);
    KCFICallEmitted = false;
  }
  if (Subtarget->hardenSlsRet() || Subtarget->hardenSlsIJmp()) {
    auto I = MBB.getLastNonDebugInstr();
    if (I != MBB.end()) {
      if ((Subtarget->hardenSlsRet() && isSimpleReturn(*I)) ||
          (Subtarget->hardenSlsIJmp() && isIndirectBranchOrTailCall(*I))) {
        MCInst TmpInst;
        TmpInst.setOpcode(X86::INT3);
        EmitToStreamer(*OutStreamer, TmpInst);
      }
    }
  }
  if (SplitChainedAtEndOfBlock) {
    OutStreamer->emitWinCFISplitChained();
    // Splitting into a new unwind info implicitly starts a prolog. We have no
    // instructions to add to the prolog, so immediately end it.
    OutStreamer->emitWinCFIEndProlog();
    SplitChainedAtEndOfBlock = false;
  }
  AsmPrinter::emitBasicBlockEnd(MBB);
  SMShadowTracker.emitShadowPadding(*OutStreamer, getSubtargetInfo());
}

void X86AsmPrinter::PrintMemReference(const MachineInstr *MI, unsigned OpNo,
                                      raw_ostream &O, StringRef Modifier) {
  assert(isMem(*MI, OpNo) && "Invalid memory reference!");
  const MachineOperand &Segment = MI->getOperand(OpNo + X86::AddrSegmentReg);
  if (Segment.getReg()) {
    PrintModifiedOperand(MI, OpNo + X86::AddrSegmentReg, O, Modifier);
    O << ':';
  }
  PrintLeaMemReference(MI, OpNo, O, Modifier);
}

void X86AsmPrinter::PrintIntelMemReference(const MachineInstr *MI,
                                           unsigned OpNo, raw_ostream &O,
                                           StringRef Modifier) {
  const MachineOperand &BaseReg = MI->getOperand(OpNo + X86::AddrBaseReg);
  unsigned ScaleVal = MI->getOperand(OpNo + X86::AddrScaleAmt).getImm();
  const MachineOperand &IndexReg = MI->getOperand(OpNo + X86::AddrIndexReg);
  const MachineOperand &DispSpec = MI->getOperand(OpNo + X86::AddrDisp);
  const MachineOperand &SegReg = MI->getOperand(OpNo + X86::AddrSegmentReg);

  // If we really don't want to print out (rip), don't.
  bool HasBaseReg = BaseReg.getReg() != 0;
  if (HasBaseReg && Modifier == "no-rip" && BaseReg.getReg() == X86::RIP)
    HasBaseReg = false;

  // If we really just want to print out displacement.
  if ((DispSpec.isGlobal() || DispSpec.isSymbol()) && Modifier == "disp-only") {
    HasBaseReg = false;
  }

  // If this has a segment register, print it.
  if (SegReg.getReg()) {
    PrintOperand(MI, OpNo + X86::AddrSegmentReg, O);
    O << ':';
  }

  O << '[';

  bool NeedPlus = false;
  if (HasBaseReg) {
    PrintOperand(MI, OpNo + X86::AddrBaseReg, O);
    NeedPlus = true;
  }

  if (IndexReg.getReg()) {
    if (NeedPlus) O << " + ";
    if (ScaleVal != 1)
      O << ScaleVal << '*';
    PrintOperand(MI, OpNo + X86::AddrIndexReg, O);
    NeedPlus = true;
  }

  if (!DispSpec.isImm()) {
    if (NeedPlus) O << " + ";
    // Do not add `offset` operator. Matches the behaviour of
    // X86IntelInstPrinter::printMemReference.
    PrintSymbolOperand(DispSpec, O);
  } else {
    int64_t DispVal = DispSpec.getImm();
    if (DispVal || (!IndexReg.getReg() && !HasBaseReg)) {
      if (NeedPlus) {
        if (DispVal > 0)
          O << " + ";
        else {
          O << " - ";
          DispVal = -DispVal;
        }
      }
      O << DispVal;
    }
  }
  O << ']';
}

const MCSubtargetInfo *X86AsmPrinter::getIFuncMCSubtargetInfo() const {
  assert(Subtarget);
  return Subtarget;
}

bool X86AsmPrinter::getFunctionOverride(const GlobalIFunc &GI,
                                        FunctionOverride &FO) const {
  return Subtarget && Subtarget->getFunctionOverride(GI, &FO);
}

void X86AsmPrinter::emitCOFFIFuncBranch(MCSymbol *Target, bool Call,
                                        bool Through) {
  if (Through) {
    OutStreamer->emitInstruction(
        MCInstBuilder(X86::JMP64m)
            .addReg(X86::RIP)
            .addImm(1)
            .addReg(0)
            .addExpr(MCSymbolRefExpr::create(Target, OutContext))
            .addReg(0),
        *Subtarget);
    return;
  }
  OutStreamer->emitInstruction(
      MCInstBuilder(Call ? X86::CALL64pcrel32 : X86::JMP_4)
          .addExpr(MCSymbolRefExpr::create(Target, OutContext)),
      *Subtarget);
}

void X86AsmPrinter::emitMachOIFuncStubBody(Module &M, const GlobalIFunc &GI,
                                           MCSymbol *LazyPointer) {
  // _ifunc:
  //   jmpq *lazy_pointer(%rip)

  OutStreamer->emitInstruction(
      MCInstBuilder(X86::JMP32m)
          .addReg(X86::RIP)
          .addImm(1)
          .addReg(0)
          .addOperand(MCOperand::createExpr(
              MCSymbolRefExpr::create(LazyPointer, OutContext)))
          .addReg(0),
      *Subtarget);
}

void X86AsmPrinter::emitMachOIFuncStubHelperBody(Module &M,
                                                 const GlobalIFunc &GI,
                                                 MCSymbol *LazyPointer) {
  // _ifunc.stub_helper:
  //   push %rax
  //   push %rdi
  //   push %rsi
  //   push %rdx
  //   push %rcx
  //   push %r8
  //   push %r9
  //   callq foo
  //   movq %rax,lazy_pointer(%rip)
  //   pop %r9
  //   pop %r8
  //   pop %rcx
  //   pop %rdx
  //   pop %rsi
  //   pop %rdi
  //   pop %rax
  //   jmpq *lazy_pointer(%rip)

  for (int Reg :
       {X86::RAX, X86::RDI, X86::RSI, X86::RDX, X86::RCX, X86::R8, X86::R9})
    OutStreamer->emitInstruction(MCInstBuilder(X86::PUSH64r).addReg(Reg),
                                 *Subtarget);

  OutStreamer->emitInstruction(
      MCInstBuilder(X86::CALL64pcrel32)
          .addOperand(MCOperand::createExpr(lowerConstant(GI.getResolver()))),
      *Subtarget);

  OutStreamer->emitInstruction(
      MCInstBuilder(X86::MOV64mr)
          .addReg(X86::RIP)
          .addImm(1)
          .addReg(0)
          .addOperand(MCOperand::createExpr(
              MCSymbolRefExpr::create(LazyPointer, OutContext)))
          .addReg(0)
          .addReg(X86::RAX),
      *Subtarget);

  for (int Reg :
       {X86::R9, X86::R8, X86::RCX, X86::RDX, X86::RSI, X86::RDI, X86::RAX})
    OutStreamer->emitInstruction(MCInstBuilder(X86::POP64r).addReg(Reg),
                                 *Subtarget);

  OutStreamer->emitInstruction(
      MCInstBuilder(X86::JMP32m)
          .addReg(X86::RIP)
          .addImm(1)
          .addReg(0)
          .addOperand(MCOperand::createExpr(
              MCSymbolRefExpr::create(LazyPointer, OutContext)))
          .addReg(0),
      *Subtarget);
}

static bool printAsmMRegister(const X86AsmPrinter &P, const MachineInstr &MI,
                              const MachineOperand &MO, char Mode,
                              raw_ostream &O) {
  Register Reg = MO.getReg();
  bool EmitPercent = MI.getInlineAsmDialect() == InlineAsm::AD_ATT;

  if (!X86::GR8RegClass.contains(Reg) &&
      !X86::GR16RegClass.contains(Reg) &&
      !X86::GR32RegClass.contains(Reg) &&
      !X86::GR64RegClass.contains(Reg))
    return true;

  switch (Mode) {
  default: return true;  // Unknown mode.
  case 'b': // Print QImode register
    Reg = getX86SubSuperRegister(Reg, 8);
    break;
  case 'h': // Print QImode high register
    Reg = getX86SubSuperRegister(Reg, 8, true);
    if (!Reg.isValid())
      return true;
    break;
  case 'w': // Print HImode register
    Reg = getX86SubSuperRegister(Reg, 16);
    break;
  case 'k': // Print SImode register
    Reg = getX86SubSuperRegister(Reg, 32);
    break;
  case 'V':
    EmitPercent = false;
    [[fallthrough]];
  case 'q':
    // Print 64-bit register names if 64-bit integer registers are available.
    // Otherwise, print 32-bit register names.
    Reg = getX86SubSuperRegister(Reg, P.getSubtarget().is64Bit() ? 64 : 32);
    break;
  }

  if (EmitPercent)
    O << '%';

  O << X86ATTInstPrinter::getRegisterName(Reg);
  return false;
}

static bool printAsmVRegister(const MachineInstr &MI, const MachineOperand &MO,
                              char Mode, raw_ostream &O) {
  Register Reg = MO.getReg();
  bool EmitPercent = MI.getInlineAsmDialect() == InlineAsm::AD_ATT;

  unsigned Index;
  if (X86::VR128XRegClass.contains(Reg))
    Index = Reg - X86::XMM0;
  else if (X86::VR256XRegClass.contains(Reg))
    Index = Reg - X86::YMM0;
  else if (X86::VR512RegClass.contains(Reg))
    Index = Reg - X86::ZMM0;
  else
    return true;

  switch (Mode) {
  default: // Unknown mode.
    return true;
  case 'x': // Print V4SFmode register
    Reg = X86::XMM0 + Index;
    break;
  case 't': // Print V8SFmode register
    Reg = X86::YMM0 + Index;
    break;
  case 'g': // Print V16SFmode register
    Reg = X86::ZMM0 + Index;
    break;
  }

  if (EmitPercent)
    O << '%';

  O << X86ATTInstPrinter::getRegisterName(Reg);
  return false;
}

/// PrintAsmOperand - Print out an operand for an inline asm expression.
///
bool X86AsmPrinter::PrintAsmOperand(const MachineInstr *MI, unsigned OpNo,
                                    const char *ExtraCode, raw_ostream &O) {
  // Does this asm operand have a single letter operand modifier?
  if (ExtraCode && ExtraCode[0]) {
    if (ExtraCode[1] != 0) return true; // Unknown modifier.

    const MachineOperand &MO = MI->getOperand(OpNo);
    const bool IsIntel = MI->getInlineAsmDialect() == InlineAsm::AD_Intel;

    switch (ExtraCode[0]) {
    default:
      // See if this is a generic print operand
      return AsmPrinter::PrintAsmOperand(MI, OpNo, ExtraCode, O);
    case 'a': // This is an address.  Currently only 'i' and 'r' are expected.
      switch (MO.getType()) {
      default:
        return true;
      case MachineOperand::MO_Immediate:
        O << MO.getImm();
        return false;
      case MachineOperand::MO_ConstantPoolIndex:
      case MachineOperand::MO_JumpTableIndex:
      case MachineOperand::MO_ExternalSymbol:
        llvm_unreachable("unexpected operand type!");
      case MachineOperand::MO_GlobalAddress:
        PrintSymbolOperand(MO, O);
        if (Subtarget->is64Bit())
          O << "(%rip)";
        return false;
      case MachineOperand::MO_Register:
        O << (IsIntel ? '[' : '(');
        PrintOperand(MI, OpNo, O);
        O << (IsIntel ? ']' : ')');
        return false;
      }

    case 'c': // Don't print "$" before a global var name or constant.
      switch (MO.getType()) {
      default:
        PrintOperand(MI, OpNo, O);
        break;
      case MachineOperand::MO_Immediate:
        O << MO.getImm();
        break;
      case MachineOperand::MO_ConstantPoolIndex:
      case MachineOperand::MO_JumpTableIndex:
      case MachineOperand::MO_ExternalSymbol:
        llvm_unreachable("unexpected operand type!");
      case MachineOperand::MO_GlobalAddress:
        PrintSymbolOperand(MO, O);
        break;
      }
      return false;

    case 'A': // Print '*' before a register (it must be a register)
      if (MO.isReg()) {
        if (!IsIntel)
          O << '*';
        PrintOperand(MI, OpNo, O);
        return false;
      }
      return true;

    case 'b': // Print QImode register
    case 'h': // Print QImode high register
    case 'w': // Print HImode register
    case 'k': // Print SImode register
    case 'q': // Print DImode register
    case 'V': // Print native register without '%'
      if (MO.isReg())
        return printAsmMRegister(*this, *MI, MO, ExtraCode[0], O);
      PrintOperand(MI, OpNo, O);
      return false;

    case 'x': // Print V4SFmode register
    case 't': // Print V8SFmode register
    case 'g': // Print V16SFmode register
      if (MO.isReg())
        return printAsmVRegister(*MI, MO, ExtraCode[0], O);
      PrintOperand(MI, OpNo, O);
      return false;

    case 'p': {
      const MachineOperand &MO = MI->getOperand(OpNo);
      if (MO.getType() != MachineOperand::MO_GlobalAddress)
        return true;
      PrintSymbolOperand(MO, O);
      return false;
    }

    case 'P': // This is the operand of a call, treat specially.
      PrintPCRelImm(MI, OpNo, O);
      return false;

    case 'n': // Negate the immediate or print a '-' before the operand.
      // Note: this is a temporary solution. It should be handled target
      // independently as part of the 'MC' work.
      if (MO.isImm()) {
        O << -MO.getImm();
        return false;
      }
      O << '-';
    }
  }

  PrintOperand(MI, OpNo, O);
  return false;
}

bool X86AsmPrinter::PrintAsmMemoryOperand(const MachineInstr *MI, unsigned OpNo,
                                          const char *ExtraCode,
                                          raw_ostream &O) {
  if (ExtraCode && ExtraCode[0]) {
    if (ExtraCode[1] != 0) return true; // Unknown modifier.

    switch (ExtraCode[0]) {
    default: return true;  // Unknown modifier.
    case 'a': {
      // Print as address — only valid with 'p' constraint.
      const InlineAsm::Flag Flags(MI->getOperand(OpNo - 1).getImm());
      if (Flags.getMemoryConstraintID() != InlineAsm::ConstraintCode::p)
        return true;
      break;
    }
    case 'b': // Print QImode register
    case 'h': // Print QImode high register
    case 'w': // Print HImode register
    case 'k': // Print SImode register
    case 'q': // Print SImode register
      // These only apply to registers, ignore on mem.
      break;
    case 'H':
      if (MI->getInlineAsmDialect() == InlineAsm::AD_Intel) {
        return true;  // Unsupported modifier in Intel inline assembly.
      } else {
        PrintMemReference(MI, OpNo, O, "H");
      }
      return false;
   // Print memory only with displacement. The Modifer 'P' is used in inline
   // asm to present a call symbol or a global symbol which can not use base
   // reg or index reg.
    case 'P':
      if (MI->getInlineAsmDialect() == InlineAsm::AD_Intel) {
        PrintIntelMemReference(MI, OpNo, O, "disp-only");
      } else {
        PrintMemReference(MI, OpNo, O, "disp-only");
      }
      return false;
    }
  } else {
    // Constraint 'p' requires modifier 'a'.
    const InlineAsm::Flag Flags(MI->getOperand(OpNo - 1).getImm());
    if (Flags.getMemoryConstraintID() == InlineAsm::ConstraintCode::p)
      return true;
  }
  if (MI->getInlineAsmDialect() == InlineAsm::AD_Intel) {
    PrintIntelMemReference(MI, OpNo, O);
  } else {
    PrintMemReference(MI, OpNo, O);
  }
  return false;
}

void X86AsmPrinter::emitStartOfAsmFile(Module &M) {
  const Triple &TT = M.getTargetTriple();

  if (TT.isOSBinFormatELF()) {
    // Assemble feature flags that may require creation of a note section.
    unsigned FeatureFlagsAnd = 0;
    if (M.getModuleFlag("cf-protection-branch"))
      FeatureFlagsAnd |= ELF::GNU_PROPERTY_X86_FEATURE_1_IBT;
    if (M.getModuleFlag("cf-protection-return"))
      FeatureFlagsAnd |= ELF::GNU_PROPERTY_X86_FEATURE_1_SHSTK;

    if (FeatureFlagsAnd) {
      // Emit a .note.gnu.property section with the flags.
      assert(TT.isX86() && "CFProtection used on invalid architecture!");
      MCSection *Cur = OutStreamer->getCurrentSectionOnly();
      MCSection *Nt = MMI->getContext().getELFSection(
          ".note.gnu.property", ELF::SHT_NOTE, ELF::SHF_ALLOC);
      OutStreamer->switchSection(Nt);

      // Emitting note header.
      const int WordSize = TT.isX86_64() && !TT.isX32() ? 8 : 4;
      emitAlignment(WordSize == 4 ? Align(4) : Align(8));
      OutStreamer->emitIntValue(4, 4 /*size*/); // data size for "GNU\0"
      OutStreamer->emitIntValue(8 + WordSize, 4 /*size*/); // Elf_Prop size
      OutStreamer->emitIntValue(ELF::NT_GNU_PROPERTY_TYPE_0, 4 /*size*/);
      OutStreamer->emitBytes(StringRef("GNU", 4)); // note name

      // Emitting an Elf_Prop for the CET properties.
      OutStreamer->emitInt32(ELF::GNU_PROPERTY_X86_FEATURE_1_AND);
      OutStreamer->emitInt32(4);                          // data size
      OutStreamer->emitInt32(FeatureFlagsAnd);            // data
      emitAlignment(WordSize == 4 ? Align(4) : Align(8)); // padding

      OutStreamer->switchSection(Cur);
    }
  }

  if (TT.isOSBinFormatMachO())
    OutStreamer->switchSection(getObjFileLowering().getTextSection());

  if (TT.isOSBinFormatCOFF()) {
    emitCOFFFeatureSymbol(M);
    emitCOFFReplaceableFunctionData(M);

    if (M.getModuleFlag("import-call-optimization"))
      EnableImportCallOptimization = true;

    // Unwind v3 is set for the entire module, not just individual functions.
    // No Windows that Windows Itanium and NT-POSIX support unwinds it.
    if (M.getWinX64EHUnwindMode() == WinX64EHUnwindMode::V3) {
      if (TT.isWindowsItaniumOrNTPOSIXEnvironment())
        M.getContext().emitError("unwind version 3 is not supported on '" +
                                 TT.str() + "', which takes version 2");
      else
        OutStreamer->emitWinCFIUnwindVersion(3);
    }
  }

  // TODO: Support prefixed registers for the Intel syntax.
  const bool IntelSyntax =
      MAI.getOutputAssemblerDialect() == InlineAsm::AD_Intel;
  OutStreamer->emitSyntaxDirective(IntelSyntax ? "intel" : "att",
                                   IntelSyntax ? "noprefix" : "");

  // If this is not inline asm and we're in 16-bit
  // mode prefix assembly with .code16.
  bool is16 = TT.getEnvironment() == Triple::CODE16;
  if (M.getModuleInlineAsm().empty() && is16) {
    auto *XTS =
        static_cast<X86TargetStreamer *>(OutStreamer->getTargetStreamer());
    XTS->emitCode16();
  }
}

static void
emitNonLazySymbolPointer(MCStreamer &OutStreamer, MCSymbol *StubLabel,
                         MachineModuleInfoImpl::StubValueTy &MCSym) {
  // L_foo$stub:
  OutStreamer.emitLabel(StubLabel);
  //   .indirect_symbol _foo
  OutStreamer.emitSymbolAttribute(MCSym.getPointer(), MCSA_IndirectSymbol);

  if (MCSym.getInt())
    // External to current translation unit.
    OutStreamer.emitIntValue(0, 4/*size*/);
  else
    // Internal to current translation unit.
    //
    // When we place the LSDA into the TEXT section, the type info
    // pointers need to be indirect and pc-rel. We accomplish this by
    // using NLPs; however, sometimes the types are local to the file.
    // We need to fill in the value for the NLP in those cases.
    OutStreamer.emitValue(
        MCSymbolRefExpr::create(MCSym.getPointer(), OutStreamer.getContext()),
        4 /*size*/);
}

static void emitNonLazyStubs(MachineModuleInfo *MMI, MCStreamer &OutStreamer) {

  MachineModuleInfoMachO &MMIMacho =
      MMI->getObjFileInfo<MachineModuleInfoMachO>();

  // Output stubs for dynamically-linked functions.
  MachineModuleInfoMachO::SymbolListTy Stubs;

  // Output stubs for external and common global variables.
  Stubs = MMIMacho.GetGVStubList();
  if (!Stubs.empty()) {
    OutStreamer.switchSection(MMI->getContext().getMachOSection(
        "__IMPORT", "__pointers", MachO::S_NON_LAZY_SYMBOL_POINTERS,
        SectionKind::getMetadata()));

    for (auto &Stub : Stubs)
      emitNonLazySymbolPointer(OutStreamer, Stub.first, Stub.second);

    Stubs.clear();
    OutStreamer.addBlankLine();
  }
}

/// True if this module is being built for windows/msvc, and uses floating
/// point. This is used to emit an undefined reference to _fltused. This is
/// needed in Windows kernel or driver contexts to find and prevent code from
/// modifying non-GPR registers.
///
/// TODO: It would be better if this was computed from MIR by looking for
/// selected floating-point instructions.
static bool usesMSVCFloatingPoint(const Triple &TT, const Module &M) {
  // Only needed for MSVC
  if (!TT.isWindowsMSVCEnvironment())
    return false;

  for (const Function &F : M) {
    for (const Instruction &I : instructions(F)) {
      if (I.getType()->isFloatingPointTy())
        return true;

      for (const auto &Op : I.operands()) {
        if (Op->getType()->isFloatingPointTy())
          return true;
      }
    }
  }

  return false;
}

void X86AsmPrinter::emitEndOfAsmFile(Module &M) {
  const Triple &TT = M.getTargetTriple();

  if (TT.isOSBinFormatMachO()) {
    // Mach-O uses non-lazy symbol stubs to encode per-TU information into
    // global table for symbol lookup.
    emitNonLazyStubs(MMI, *OutStreamer);

    // Emit fault map information.
    FM.serializeToFaultMapSection();

    // This flag tells the linker that no global symbols contain code that fall
    // through to other global symbols (e.g. an implementation of multiple entry
    // points). If this doesn't occur, the linker can safely perform dead code
    // stripping. Since LLVM never generates code that does this, it is always
    // safe to set.
    OutStreamer->emitSubsectionsViaSymbols();
  } else if (TT.isOSBinFormatCOFF()) {
    // If import call optimization is enabled, emit the appropriate section.
    // We do this whether or not we recorded any items.
    if (EnableImportCallOptimization) {
      OutStreamer->switchSection(getObjFileLowering().getImportCallSection());

      // Section always starts with some magic.
      constexpr char ImpCallMagic[12] = "RetpolineV1";
      OutStreamer->emitBytes(StringRef{ImpCallMagic, sizeof(ImpCallMagic)});

      // Layout of this section is:
      // Per section that contains an item to record:
      //  uint32_t SectionSize: Size in bytes for information in this section.
      //  uint32_t Section Number
      //  Per call to imported function in section:
      //    uint32_t Kind: the kind of item.
      //    uint32_t InstOffset: the offset of the instr in its parent section.
      for (auto &[Section, CallsToImportedFuncs] :
           SectionToImportedFunctionCalls) {
        unsigned SectionSize =
            sizeof(uint32_t) * (2 + 2 * CallsToImportedFuncs.size());
        OutStreamer->emitInt32(SectionSize);
        OutStreamer->emitCOFFSecNumber(Section->getBeginSymbol());
        for (auto &[CallsiteSymbol, Kind] : CallsToImportedFuncs) {
          OutStreamer->emitInt32(Kind);
          OutStreamer->emitCOFFSecOffset(CallsiteSymbol);
        }
      }
    }

    if (usesMSVCFloatingPoint(TT, M)) {
      // In Windows' libcmt.lib, there is a file which is linked in only if the
      // symbol _fltused is referenced. Linking this in causes some
      // side-effects:
      //
      // 1. For x86-32, it will set the x87 rounding mode to 53-bit instead of
      // 64-bit mantissas at program start.
      //
      // 2. It links in support routines for floating-point in scanf and printf.
      //
      // MSVC emits an undefined reference to _fltused when there are any
      // floating point operations in the program (including calls). A program
      // that only has: `scanf("%f", &global_float);` may fail to trigger this,
      // but oh well...that's a documented issue.
      StringRef SymbolName = TT.isX86_32() ? "__fltused" : "_fltused";
      MCSymbol *S = MMI->getContext().getOrCreateSymbol(SymbolName);
      OutStreamer->emitSymbolAttribute(S, MCSA_Global);
      return;
    }
  } else if (TT.isOSBinFormatELF()) {
    FM.serializeToFaultMapSection();
  }

  // Emit __morestack address if needed for indirect calls.
  if (TT.isX86_64() && TM.getCodeModel() == CodeModel::Large) {
    if (MCSymbol *AddrSymbol = OutContext.lookupSymbol("__morestack_addr")) {
      Align Alignment(1);
      MCSection *ReadOnlySection = getObjFileLowering().getSectionForConstant(
          getDataLayout(), SectionKind::getReadOnly(),
          /*C=*/nullptr, Alignment, /*F=*/nullptr);
      OutStreamer->switchSection(ReadOnlySection);
      OutStreamer->emitLabel(AddrSymbol);

      unsigned PtrSize = MAI.getCodePointerSize();
      OutStreamer->emitSymbolValue(GetExternalSymbolSymbol("__morestack"),
                                   PtrSize);
    }
  }
}

char X86AsmPrinter::ID = 0;

INITIALIZE_PASS(X86AsmPrinter, "x86-asm-printer", "X86 Assembly Printer", false,
                false)

//===----------------------------------------------------------------------===//
// Target Registry Stuff
//===----------------------------------------------------------------------===//

// Force static initialization.
extern "C" LLVM_C_ABI void LLVMInitializeX86AsmPrinter() {
  RegisterAsmPrinter<X86AsmPrinter> X(getTheX86_32Target());
  RegisterAsmPrinter<X86AsmPrinter> Y(getTheX86_64Target());
}

PreservedAnalyses X86AsmPrinterBeginPass::run(Module &M,
                                              ModuleAnalysisManager &MAM) {
  // Force the computation of SDPI so that it is available for the
  // actual pass, where it cannot be explicitly requested.
  MAM.getResult<StaticDataProfileInfoAnalysis>(M);
  X86AsmPrinter &AsmPrinter = static_cast<X86AsmPrinter &>(
      MAM.getResult<AsmPrinterAnalysis>(M).getPrinter());
  AsmPrinter.GetPSI = [&MAM](Module &M) {
    return &MAM.getResult<ProfileSummaryAnalysis>(M);
  };
  AsmPrinter.GetSDPI = [&MAM](Module &M) {
    return &MAM.getResult<StaticDataProfileInfoAnalysis>(M)
                .getStaticDataProfileInfo();
  };
  setupModuleAsmPrinter(M, MAM, AsmPrinter);
  AsmPrinter.doInitialization(M);
  return PreservedAnalyses::all();
}

PreservedAnalyses X86AsmPrinterPass::run(MachineFunction &MF,
                                         MachineFunctionAnalysisManager &MFAM) {
  X86AsmPrinter &AsmPrinter = static_cast<X86AsmPrinter &>(
      MFAM.getResult<ModuleAnalysisManagerMachineFunctionProxy>(MF)
          .getCachedResult<AsmPrinterAnalysis>(*MF.getFunction().getParent())
          ->getPrinter());
  AsmPrinter.GetPSI = [&MFAM, &MF](Module &M) {
    return MFAM.getResult<ModuleAnalysisManagerMachineFunctionProxy>(MF)
        .getCachedResult<ProfileSummaryAnalysis>(M);
  };
  AsmPrinter.GetSDPI = [&MFAM, &MF](Module &M) {
    return &MFAM.getResult<ModuleAnalysisManagerMachineFunctionProxy>(MF)
                .getCachedResult<StaticDataProfileInfoAnalysis>(
                    *MF.getFunction().getParent())
                ->getStaticDataProfileInfo();
  };
  setupMachineFunctionAsmPrinter(MFAM, MF, AsmPrinter);
  AsmPrinter.runOnMachineFunction(MF);
  return PreservedAnalyses::all();
}

PreservedAnalyses X86AsmPrinterEndPass::run(Module &M,
                                            ModuleAnalysisManager &MAM) {
  X86AsmPrinter &AsmPrinter = static_cast<X86AsmPrinter &>(
      MAM.getCachedResult<AsmPrinterAnalysis>(M)->getPrinter());
  AsmPrinter.GetPSI = [&MAM](Module &M) {
    return &MAM.getResult<ProfileSummaryAnalysis>(M);
  };
  AsmPrinter.GetSDPI = [&MAM](Module &M) {
    return &MAM.getResult<StaticDataProfileInfoAnalysis>(M)
                .getStaticDataProfileInfo();
  };
  setupModuleAsmPrinter(M, MAM, AsmPrinter);
  AsmPrinter.doFinalization(M);
  return PreservedAnalyses::all();
}
