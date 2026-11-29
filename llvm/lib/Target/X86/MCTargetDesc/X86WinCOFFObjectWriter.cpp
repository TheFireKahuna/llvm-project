//===-- X86WinCOFFObjectWriter.cpp - X86 Win COFF Writer ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/X86FixupKinds.h"
#include "MCTargetDesc/X86MCAsmInfo.h"
#include "MCTargetDesc/X86MCTargetDesc.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCFixup.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCValue.h"
#include "llvm/MC/MCWinCOFFObjectWriter.h"
#include "llvm/Support/ErrorHandling.h"

using namespace llvm;

namespace {

class X86WinCOFFObjectWriter : public MCWinCOFFObjectTargetWriter {
public:
  X86WinCOFFObjectWriter(bool Is64Bit);
  ~X86WinCOFFObjectWriter() override = default;

  unsigned getRelocType(MCContext &Ctx, const MCValue &Target,
                        const MCFixup &Fixup, bool IsCrossSection,
                        const MCAsmBackend &MAB) const override;
};

} // end anonymous namespace

X86WinCOFFObjectWriter::X86WinCOFFObjectWriter(bool Is64Bit)
    : MCWinCOFFObjectTargetWriter(Is64Bit ? COFF::IMAGE_FILE_MACHINE_AMD64
                                          : COFF::IMAGE_FILE_MACHINE_I386) {}

unsigned X86WinCOFFObjectWriter::getRelocType(MCContext &Ctx,
                                              const MCValue &Target,
                                              const MCFixup &Fixup,
                                              bool IsCrossSection,
                                              const MCAsmBackend &MAB) const {
  const bool Is64Bit = getMachine() == COFF::IMAGE_FILE_MACHINE_AMD64;
  unsigned FixupKind = Fixup.getKind();
  bool PCRel = Fixup.isPCRel();
  // An absolute field of an instruction is one of 32 or 64 bits, whose kind
  // states the instruction where the field is to hold an address.
  unsigned AbsType = 0;
  if (X86::isAbsInsn(FixupKind))
    AbsType = COFF::IMAGE_REL_LLVM_ADDR32_INSN +
              (FixupKind - X86::reloc_abs_4byte_insn);
  else if (X86::isAbsImm(FixupKind))
    AbsType = COFF::IMAGE_REL_LLVM_ADDR32_IMM +
              (FixupKind - X86::reloc_abs_4byte_imm);
  else if (X86::isAbsReg(FixupKind))
    AbsType = COFF::IMAGE_REL_LLVM_ADDR32_REG +
              (FixupKind - X86::reloc_abs_4byte_reg);
  else if (X86::isAbs8Reg(FixupKind))
    AbsType = COFF::IMAGE_REL_LLVM_ADDR64_REG +
              (FixupKind - X86::reloc_abs_8byte_reg);
  if (AbsType)
    FixupKind = X86::isAbs8Reg(FixupKind) ? FK_Data_8 : FK_Data_4;
  if (IsCrossSection) {
    // IMAGE_REL_AMD64_REL64 does not exist. We treat FK_Data_8 as FK_PCRel_4 so
    // that .quad a-b can lower to IMAGE_REL_AMD64_REL32. This allows generic
    // instrumentation to not bother with the COFF limitation. A negative value
    // needs attention.
    if (!PCRel &&
        (FixupKind == FK_Data_4 || FixupKind == llvm::X86::reloc_signed_4byte ||
         (FixupKind == FK_Data_8 && Is64Bit))) {
      FixupKind = FK_Data_4;
      PCRel = true;
    } else {
      Ctx.reportError(Fixup.getLoc(), "Cannot represent this expression");
      return COFF::IMAGE_REL_AMD64_ADDR32;
    }
  }

  // A specifier COFF has no relocation for, such as ELF's @GOTPCREL, would
  // change what the instruction reaches if it were dropped. @PLT on a call
  // reaches the function either way.
  auto Spec = Target.getSpecifier();
  if (Spec && Spec != X86::S_PLT && Spec != X86::S_COFF_SECREL &&
      Spec != MCSymbolRefExpr::VK_COFF_IMGREL32 &&
      Spec != MCSymbolRefExpr::VK_COFF_IMGREL32_CALL &&
      !(Spec == X86::S_COFF_REL32_CALL && FixupKind == FK_Data_4) &&
      !((Spec == X86::S_COFF_FUSED || Spec == X86::S_COFF_LOAD_CALL ||
         Spec == X86::S_TPOFF || Spec == X86::S_GOTTPOFF) &&
        Is64Bit &&
        Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment())) {
    Ctx.reportError(Fixup.getLoc(),
                    "relocation specifier @" +
                        Ctx.getAsmInfo().getSpecifierName(Spec) +
                        " unsupported on COFF targets");
    return COFF::IMAGE_REL_AMD64_ABSOLUTE;
  }
  if (Is64Bit) {
    // The relocation types of Windows Itanium and NT-POSIX objects state the
    // form of the instruction, or that a data field's target is only called.
    bool HasSiteTypes =
        Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment();
    // A 64-bit mov, lea or add states the register it writes, and with 32
    // that its prefix is REX2, in the number of its type.
    bool IsLoad = X86::isRipRelLoad(FixupKind);
    bool IsLoadOff = X86::isRipRelLoadOff(FixupKind);
    unsigned Member = IsLoad      ? FixupKind - X86::reloc_riprel_4byte_load
                      : IsLoadOff ? FixupKind - X86::reloc_riprel_4byte_load_off
                                  : 0;
    // A fused read is the load of a pointer that MEM_LOAD would state, and a
    // fused test its 64-bit compare with an 8-bit zero.
    if (Spec == X86::S_COFF_FUSED) {
      if (IsLoad)
        return COFF::IMAGE_REL_LLVM_FUSED_READ + Member;
      if (FixupKind == X86::reloc_riprel_4byte_test)
        return COFF::IMAGE_REL_LLVM_FUSED_COMPARE;
      Ctx.reportError(Fixup.getLoc(),
                      "@FUSED is on neither a 64-bit mov of a pointer nor "
                      "its 64-bit compare with zero");
      return COFF::IMAGE_REL_AMD64_ABSOLUTE;
    }
    // The load of a pointer directly before the call through its register is
    // one that MEM_LOAD would state, into one of the first sixteen registers.
    if (Spec == X86::S_COFF_LOAD_CALL) {
      if (IsLoad && Member < 16)
        return COFF::IMAGE_REL_LLVM_MEM_LOAD_CALL + Member;
      Ctx.reportError(Fixup.getLoc(),
                      "@LOAD_CALL is not on a 64-bit mov of a pointer into "
                      "one of the first sixteen registers");
      return COFF::IMAGE_REL_AMD64_ABSOLUTE;
    }
    // A thread-local's offset from the thread pointer is a displacement or
    // an immediate.
    if (Spec == X86::S_TPOFF) {
      if (!PCRel &&
          (FixupKind == FK_Data_4 || FixupKind == X86::reloc_signed_4byte ||
           FixupKind == X86::reloc_signed_4byte_relax))
        return COFF::IMAGE_REL_LLVM_TPOFF32;
      Ctx.reportError(Fixup.getLoc(), "@TPOFF is not a 32-bit absolute field");
      return COFF::IMAGE_REL_AMD64_ABSOLUTE;
    }
    // The word that holds it, which the linker makes, is relative to rip. A
    // linker that knows the offset writes it as the immediate of the mov or
    // add that read the word, into one of the first sixteen registers.
    if (Spec == X86::S_GOTTPOFF) {
      if ((IsLoad || IsLoadOff) && (Member & 63) < 16)
        return COFF::IMAGE_REL_LLVM_GOTTPOFF32 + (Member & 15);
      if (X86::isRipRelAdd(FixupKind))
        return COFF::IMAGE_REL_LLVM_GOTTPOFF32 +
               (COFF::GotTpoffAdd | (FixupKind - X86::reloc_riprel_4byte_add));
      Ctx.reportError(Fixup.getLoc(),
                      "@GOTTPOFF is on neither a 64-bit mov nor a 64-bit add "
                      "of a field relative to rip into one of the first "
                      "sixteen registers");
      return COFF::IMAGE_REL_AMD64_ABSOLUTE;
    }
    if (X86::isRipRelInsn(FixupKind))
      return COFF::IMAGE_REL_LLVM_REL32_INSN +
             (FixupKind - X86::reloc_riprel_4byte_insn);
    // A jump through a pointer states the prefix bytes before it.
    if (X86::isRipRelTail(FixupKind))
      return COFF::IMAGE_REL_LLVM_MEM_JUMP_TAIL +
             (FixupKind - X86::reloc_riprel_4byte_tail);
    if (X86::isRipRelJump(FixupKind))
      return COFF::IMAGE_REL_LLVM_MEM_JUMP +
             (FixupKind - X86::reloc_riprel_4byte_jump);
    // The field of a lea, and of a load of a symbol plus an offset, holds
    // the offset.
    if (X86::isRipRelLea(FixupKind))
      return COFF::IMAGE_REL_LLVM_LEA +
             (FixupKind - X86::reloc_riprel_4byte_lea);
    if (X86::isRipRelNarrow(FixupKind))
      return COFF::IMAGE_REL_LLVM_LEA_NARROW +
             (FixupKind - X86::reloc_riprel_4byte_narrow);
    if (IsLoad)
      return COFF::IMAGE_REL_LLVM_MEM_LOAD + Member;
    if (IsLoadOff)
      return COFF::IMAGE_REL_LLVM_MEM_LOAD_OFF + Member;
    // An add of anything but that word is an instruction of three bytes
    // before its field that reads eight.
    if (X86::isRipRelAdd(FixupKind))
      return COFF::makeRel32Insn(3, 0, COFF::getRel32ReadCode(8), false);
    // A direct branch states whether it is a call, a jmp or a jcc and of
    // which condition, and a jump the width the assembler gave it.
    if (X86::isBranchOp(FixupKind))
      return COFF::IMAGE_REL_LLVM_BRANCH32 +
             (FixupKind - X86::reloc_branch_4byte_op);
    if (X86::isJump4Byte(FixupKind))
      return COFF::IMAGE_REL_LLVM_JUMP32 +
             (FixupKind - X86::reloc_jump_4byte_pcrel);
    if (X86::isJump1Byte(FixupKind))
      return COFF::IMAGE_REL_LLVM_JUMP8 +
             (FixupKind - X86::reloc_jump_1byte_pcrel);
    switch (FixupKind) {
    case X86::reloc_riprel_4byte_imm1:
      return COFF::IMAGE_REL_AMD64_REL32_1;
    case X86::reloc_riprel_4byte_imm2:
      return COFF::IMAGE_REL_AMD64_REL32_2;
    case X86::reloc_riprel_4byte_imm4:
      return COFF::IMAGE_REL_AMD64_REL32_4;
    case X86::reloc_riprel_4byte_call:
      return COFF::IMAGE_REL_LLVM_MEM_CALL;
    case X86::reloc_tail_4byte_pcrel:
      return COFF::IMAGE_REL_LLVM_BRANCH_TAIL;
    case X86::reloc_riprel_4byte_movq_load:
    case X86::reloc_riprel_4byte_movq_load_rex2:
    case X86::reloc_branch_4byte_pcrel:
    case X86::reloc_riprel_4byte:
    case X86::reloc_riprel_4byte_relax:
    case X86::reloc_riprel_4byte_relax_rex:
    case X86::reloc_riprel_4byte_relax_rex2:
    case X86::reloc_riprel_4byte_relax_evex:
      return COFF::IMAGE_REL_AMD64_REL32;
    case FK_Data_4:
      if (PCRel || Spec == X86::S_COFF_REL32_CALL)
        return HasSiteTypes &&
                       (Spec == X86::S_PLT || Spec == X86::S_COFF_REL32_CALL)
                   ? COFF::IMAGE_REL_LLVM_REL32_CALL
                   : COFF::IMAGE_REL_AMD64_REL32;
      [[fallthrough]];
    case X86::reloc_signed_4byte:
    case X86::reloc_signed_4byte_relax:
      if (Spec == MCSymbolRefExpr::VK_COFF_IMGREL32_CALL)
        return HasSiteTypes ? COFF::IMAGE_REL_LLVM_ADDR32NB_CALL
                            : COFF::IMAGE_REL_AMD64_ADDR32NB;
      if (Spec == MCSymbolRefExpr::VK_COFF_IMGREL32)
        return COFF::IMAGE_REL_AMD64_ADDR32NB;
      if (Spec == X86::S_COFF_SECREL)
        return COFF::IMAGE_REL_AMD64_SECREL;
      return AbsType ? AbsType : COFF::IMAGE_REL_AMD64_ADDR32;
    case FK_Data_8:
      return AbsType ? AbsType : COFF::IMAGE_REL_AMD64_ADDR64;
    case FK_SecRel_2:
      return COFF::IMAGE_REL_AMD64_SECTION;
    case FK_SecRel_4:
      return COFF::IMAGE_REL_AMD64_SECREL;
    default:
      Ctx.reportError(Fixup.getLoc(), "unsupported relocation type");
      return COFF::IMAGE_REL_AMD64_ADDR32;
    }
  } else if (getMachine() == COFF::IMAGE_FILE_MACHINE_I386) {
    switch (FixupKind) {
    case X86::reloc_riprel_4byte:
    case X86::reloc_riprel_4byte_movq_load:
      return COFF::IMAGE_REL_I386_REL32;
    case FK_Data_4:
      if (PCRel || Spec == X86::S_COFF_REL32_CALL)
        return COFF::IMAGE_REL_I386_REL32;
      [[fallthrough]];
    case X86::reloc_signed_4byte:
    case X86::reloc_signed_4byte_relax:
      if (Spec == MCSymbolRefExpr::VK_COFF_IMGREL32 ||
          Spec == MCSymbolRefExpr::VK_COFF_IMGREL32_CALL)
        return COFF::IMAGE_REL_I386_DIR32NB;
      if (Spec == X86::S_COFF_SECREL)
        return COFF::IMAGE_REL_I386_SECREL;
      return COFF::IMAGE_REL_I386_DIR32;
    case FK_SecRel_2:
      return COFF::IMAGE_REL_I386_SECTION;
    case FK_SecRel_4:
      return COFF::IMAGE_REL_I386_SECREL;
    default:
      Ctx.reportError(Fixup.getLoc(), "unsupported relocation type");
      return COFF::IMAGE_REL_I386_DIR32;
    }
  } else
    llvm_unreachable("Unsupported COFF machine type.");
}

std::unique_ptr<MCObjectTargetWriter>
llvm::createX86WinCOFFObjectWriter(bool Is64Bit) {
  return std::make_unique<X86WinCOFFObjectWriter>(Is64Bit);
}
