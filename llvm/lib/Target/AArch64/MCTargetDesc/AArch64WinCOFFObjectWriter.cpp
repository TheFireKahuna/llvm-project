//= AArch64WinCOFFObjectWriter.cpp - AArch64 Windows COFF Object Writer C++ =//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===---------------------------------------------------------------------===//

#include "AArch64MCTargetDesc.h"
#include "MCTargetDesc/AArch64FixupKinds.h"
#include "MCTargetDesc/AArch64MCAsmInfo.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCFixup.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCValue.h"
#include "llvm/MC/MCWinCOFFObjectWriter.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/ErrorHandling.h"
#include <cassert>

using namespace llvm;

namespace {

class AArch64WinCOFFObjectWriter : public MCWinCOFFObjectTargetWriter {
public:
  AArch64WinCOFFObjectWriter(const Triple &TheTriple)
      : MCWinCOFFObjectTargetWriter(TheTriple.isWindowsArm64EC()
                                        ? COFF::IMAGE_FILE_MACHINE_ARM64EC
                                        : COFF::IMAGE_FILE_MACHINE_ARM64) {}

  ~AArch64WinCOFFObjectWriter() override = default;

  unsigned getRelocType(MCContext &Ctx, const MCValue &Target,
                        const MCFixup &Fixup, bool IsCrossSection,
                        const MCAsmBackend &MAB) const override;

  bool recordRelocation(const MCFixup &) const override;
};

} // end anonymous namespace

unsigned AArch64WinCOFFObjectWriter::getRelocType(
    MCContext &Ctx, const MCValue &Target, const MCFixup &Fixup,
    bool IsCrossSection, const MCAsmBackend &MAB) const {
  unsigned FixupKind = Fixup.getKind();
  bool PCRel = Fixup.isPCRel();
  // A field whose type states its instruction has that type.
  if (uint16_t Type = getCOFFSiteType(FixupKind))
    return Type;
  if (IsCrossSection) {
    // IMAGE_REL_ARM64_REL64 does not exist. We treat FK_Data_8 as FK_PCRel_4 so
    // that .xword a-b can lower to IMAGE_REL_ARM64_REL32. This allows generic
    // instrumentation to not bother with the COFF limitation. A negative value
    // needs attention.
    if (PCRel || (FixupKind != FK_Data_4 && FixupKind != FK_Data_8)) {
      Ctx.reportError(Fixup.getLoc(), "Cannot represent this expression");
      return COFF::IMAGE_REL_ARM64_ADDR32;
    }
    FixupKind = FK_Data_4;
    PCRel = true;
  }

  auto Spec = Target.getSpecifier();
  const MCExpr *Expr = Fixup.getValue();

  if (auto *A64E = dyn_cast<MCSpecifierExpr>(Expr)) {
    AArch64::Specifier Spec = A64E->getSpecifier();
    switch (AArch64::getSymbolLoc(Spec)) {
    case AArch64::S_ABS:
    case AArch64::S_SECREL:
      // Supported
      break;
    case AArch64::S_FUSED:
    case AArch64::S_TPREL:
    case AArch64::S_DTPREL:
      // Of the offsets from an image's base, :dtprel_lo12: alone.
      if (Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment() &&
          (AArch64::getSymbolLoc(Spec) != AArch64::S_DTPREL ||
           Spec == AArch64::S_DTPREL_LO12))
        break;
      [[fallthrough]];
    // The word of a thread-local's offset, on its adrp and its 64-bit load.
    case AArch64::S_GOTTPREL:
      if (Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment() &&
          (Spec == AArch64::S_GOTTPREL_PAGE
               ? FixupKind == AArch64::fixup_aarch64_pcrel_adrp_imm21
               : Spec == AArch64::S_GOTTPREL_LO12_NC &&
                     FixupKind == AArch64::fixup_aarch64_ldst_imm12_scale8))
        break;
      [[fallthrough]];
    default:
      Ctx.reportError(Fixup.getLoc(),
                      "relocation specifier " +
                          AArch64::getSpecifierName(A64E->getSpecifier()) +
                          " unsupported on COFF targets");
      return COFF::IMAGE_REL_ARM64_ABSOLUTE; // Dummy return value
    }
  }

  switch (FixupKind) {
  // A literal load, whose literal the linker reads.
  case AArch64::fixup_aarch64_ldr_pcrel_imm19:
    if (Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment())
      return COFF::IMAGE_REL_LLVM_LDR_LITERAL;
    [[fallthrough]];
  case AArch64::fixup_aarch64_movw:
  case AArch64::fixup_aarch64_logical_imm:
    // Windows Itanium and NT-POSIX objects have relocations that write an
    // absolute value into MOVZ, MOVK and a bitmask immediate.
    if (Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment())
      switch (Spec) {
      case AArch64::S_ABS_G0:
        return COFF::IMAGE_REL_LLVM_MOVW_UABS_G0;
      case AArch64::S_ABS_G0_NC:
        return COFF::IMAGE_REL_LLVM_MOVW_UABS_G0_NC;
      case AArch64::S_ABS_G1:
        return COFF::IMAGE_REL_LLVM_MOVW_UABS_G1;
      case AArch64::S_ABS_LOGIMM:
        return COFF::IMAGE_REL_LLVM_LOGIMM;
      default:
        break;
      }
    [[fallthrough]];
  default: {
    if (auto *A64E = dyn_cast<MCSpecifierExpr>(Expr)) {
      Ctx.reportError(Fixup.getLoc(),
                      "relocation specifier " +
                          AArch64::getSpecifierName(A64E->getSpecifier()) +
                          " unsupported on COFF targets");
    } else {
      MCFixupKindInfo Info = MAB.getFixupKindInfo(Fixup.getKind());
      Ctx.reportError(Fixup.getLoc(), Twine("relocation type ") + Info.Name +
                                          " unsupported on COFF targets");
    }
    return COFF::IMAGE_REL_ARM64_ABSOLUTE; // Dummy return value
  }

  case FK_Data_4:
    // A PC-relative field through which a function is only called states so
    // on Windows Itanium and NT-POSIX.
    if (Spec == AArch64::S_PLT)
      return Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment()
                 ? COFF::IMAGE_REL_LLVM_REL32_CALL
                 : COFF::IMAGE_REL_ARM64_REL32;
    if (PCRel)
      return COFF::IMAGE_REL_ARM64_REL32;
    switch (Spec) {
    default:
      return COFF::IMAGE_REL_ARM64_ADDR32;
    case MCSymbolRefExpr::VK_COFF_IMGREL32:
      return COFF::IMAGE_REL_ARM64_ADDR32NB;
    case MCSymbolRefExpr::VK_COFF_IMGREL32_CALL:
      // Windows Itanium and NT-POSIX objects state that the target is only
      // called.
      return Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment()
                 ? COFF::IMAGE_REL_LLVM_ADDR32NB_CALL
                 : COFF::IMAGE_REL_ARM64_ADDR32NB;
    }

  case FK_Data_8:
    return COFF::IMAGE_REL_ARM64_ADDR64;

  case FK_SecRel_2:
    return COFF::IMAGE_REL_ARM64_SECTION;

  case FK_SecRel_4:
    return COFF::IMAGE_REL_ARM64_SECREL;

  case AArch64::fixup_aarch64_add_imm12:
    if (auto *A64E = dyn_cast<MCSpecifierExpr>(Expr)) {
      AArch64::Specifier Spec = A64E->getSpecifier();
      if (Spec == AArch64::S_SECREL_LO12)
        return COFF::IMAGE_REL_ARM64_SECREL_LOW12A;
      if (Spec == AArch64::S_SECREL_HI12)
        return COFF::IMAGE_REL_ARM64_SECREL_HIGH12A;
      // A thread-local's offset from the thread pointer, and its offset from
      // its image's base checked to fit, as ELF's.
      if (Spec == AArch64::S_TPREL_HI12)
        return COFF::IMAGE_REL_LLVM_TPOFF_HIGH12A;
      if (Spec == AArch64::S_TPREL_LO12)
        return COFF::IMAGE_REL_LLVM_TPOFF_LOW12A;
      if (Spec == AArch64::S_TPREL_LO12_NC)
        return COFF::IMAGE_REL_LLVM_TPOFF_LOW12A_NC;
      if (Spec == AArch64::S_DTPREL_LO12)
        return COFF::IMAGE_REL_LLVM_DTPOFF_LOW12A;
    }
    return COFF::IMAGE_REL_ARM64_PAGEOFFSET_12A;

  case AArch64::fixup_aarch64_ldst_imm12_scale1:
  case AArch64::fixup_aarch64_ldst_imm12_scale2:
  case AArch64::fixup_aarch64_ldst_imm12_scale4:
  case AArch64::fixup_aarch64_ldst_imm12_scale8:
  case AArch64::fixup_aarch64_ldst_imm12_scale16:
    if (auto *A64E = dyn_cast<MCSpecifierExpr>(Expr)) {
      AArch64::Specifier Spec = A64E->getSpecifier();
      if (Spec == AArch64::S_SECREL_LO12)
        return COFF::IMAGE_REL_ARM64_SECREL_LOW12L;
      // A load of a pointer whose register only fused sites read.
      if (Spec == AArch64::S_FUSED_LO12)
        return COFF::IMAGE_REL_LLVM_FUSED_READ;
      if (Spec == AArch64::S_TPREL_LO12)
        return COFF::IMAGE_REL_LLVM_TPOFF_LOW12L;
      if (Spec == AArch64::S_TPREL_LO12_NC)
        return COFF::IMAGE_REL_LLVM_TPOFF_LOW12L_NC;
      if (Spec == AArch64::S_DTPREL_LO12)
        return COFF::IMAGE_REL_LLVM_DTPOFF_LOW12L;
      if (Spec == AArch64::S_GOTTPREL_LO12_NC)
        return COFF::IMAGE_REL_LLVM_GOTTPOFF_LOW12L;
    }
    return COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L;

  case AArch64::fixup_aarch64_pcrel_adr_imm21:
    return COFF::IMAGE_REL_ARM64_REL21;

  case AArch64::fixup_aarch64_pcrel_adrp_imm21:
    return Spec == AArch64::S_GOTTPREL_PAGE
               ? COFF::IMAGE_REL_LLVM_GOTTPOFF_PAGE21
               : COFF::IMAGE_REL_ARM64_PAGEBASE_REL21;

  case AArch64::fixup_aarch64_pcrel_branch14:
    return COFF::IMAGE_REL_ARM64_BRANCH14;

  case AArch64::fixup_aarch64_pcrel_branch19:
    return COFF::IMAGE_REL_ARM64_BRANCH19;

  case AArch64::fixup_aarch64_pcrel_branch26:
    // On Windows Itanium and NT-POSIX the type of a b states that it is no
    // bl.
    if (Ctx.getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment())
      return COFF::IMAGE_REL_LLVM_JUMP26;
    [[fallthrough]];
  case AArch64::fixup_aarch64_pcrel_call26:
    return COFF::IMAGE_REL_ARM64_BRANCH26;

  case AArch64::fixup_aarch64_pcrel_tail26:
    return COFF::IMAGE_REL_LLVM_BRANCH_TAIL;
  }
}

bool AArch64WinCOFFObjectWriter::recordRelocation(const MCFixup &Fixup) const {
  return true;
}

std::unique_ptr<MCObjectTargetWriter>
llvm::createAArch64WinCOFFObjectWriter(const Triple &TheTriple) {
  return std::make_unique<AArch64WinCOFFObjectWriter>(TheTriple);
}
