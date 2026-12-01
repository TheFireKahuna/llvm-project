//===-- AArch64AsmBackend.cpp - AArch64 Assembler Backend -----------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "MCTargetDesc/AArch64AddressingModes.h"
#include "MCTargetDesc/AArch64FixupKinds.h"
#include "MCTargetDesc/AArch64MCAsmInfo.h"
#include "MCTargetDesc/AArch64MCTargetDesc.h"
#include "Utils/AArch64BaseInfo.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/BinaryFormat/MachO.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAssembler.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCELFObjectWriter.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSubtargetInfo.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/MCValue.h"
#include "llvm/MC/MCWinCOFFObjectWriter.h"
#include "llvm/MC/TargetRegistry.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/TargetParser/Triple.h"
using namespace llvm;

namespace {

class AArch64AsmBackend : public MCAsmBackend {
protected:
  Triple TheTriple;

public:
  AArch64AsmBackend(const Target &T, const Triple &TT, bool IsLittleEndian)
      : MCAsmBackend(IsLittleEndian ? llvm::endianness::little
                                    : llvm::endianness::big),
        TheTriple(TT) {}


  std::optional<MCFixupKind> getFixupKind(StringRef Name) const override;

  MCFixupKindInfo getFixupKindInfo(MCFixupKind Kind) const override {
    const static MCFixupKindInfo Infos[AArch64::NumTargetFixupKinds] = {
        // This table *must* be in the order that the fixup_* kinds are defined
        // in AArch64FixupKinds.h.
        //
        // Name                           Offset (bits) Size (bits)     Flags
        {"fixup_aarch64_pcrel_adr_imm21", 0, 32, 0},
        {"fixup_aarch64_pcrel_adrp_imm21", 0, 32, 0},
        {"fixup_aarch64_add_imm12", 10, 12, 0},
        {"fixup_aarch64_ldst_imm12_scale1", 10, 12, 0},
        {"fixup_aarch64_ldst_imm12_scale2", 10, 12, 0},
        {"fixup_aarch64_ldst_imm12_scale4", 10, 12, 0},
        {"fixup_aarch64_ldst_imm12_scale8", 10, 12, 0},
        {"fixup_aarch64_ldst_imm12_scale16", 10, 12, 0},
        {"fixup_aarch64_ldr_pcrel_imm19", 5, 19, 0},
        {"fixup_aarch64_movw", 5, 16, 0},
        {"fixup_aarch64_logical_imm", 10, 13, 0},
        {"fixup_aarch64_pcrel_branch9", 5, 9, 0},
        {"fixup_aarch64_pcrel_branch14", 5, 14, 0},
        {"fixup_aarch64_pcrel_branch16", 5, 16, 0},
        {"fixup_aarch64_pcrel_branch19", 5, 19, 0},
        {"fixup_aarch64_pcrel_branch26", 0, 26, 0},
        {"fixup_aarch64_pcrel_call26", 0, 26, 0},
        {"fixup_aarch64_pcrel_tail26", 0, 26, 0}};

    // Fixup kinds from raw relocation types and .reloc directives force
    // relocations and do not need these fields.
    if (mc::isRelocation(Kind))
      return {};

    if (Kind < FirstTargetFixupKind)
      return MCAsmBackend::getFixupKindInfo(Kind);
    // A field whose type states its instruction is an adrp's or a page
    // offset's.
    if (uint16_t Type = getCOFFSiteType(Kind))
      return COFF::getRelocFamily(Type) ==
                     COFF::IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD
                 ? Infos[AArch64::fixup_aarch64_pcrel_adrp_imm21 -
                         FirstTargetFixupKind]
                 : Infos[AArch64::fixup_aarch64_add_imm12 -
                         FirstTargetFixupKind];

    assert(unsigned(Kind - FirstTargetFixupKind) <
               AArch64::NumTargetFixupKinds &&
           "Invalid kind!");
    return Infos[Kind - FirstTargetFixupKind];
  }

  void applyFixup(const MCFragment &, const MCFixup &, const MCValue &Target,
                  uint8_t *Data, uint64_t Value, bool IsResolved) override;

  bool writeNopData(raw_ostream &OS, uint64_t Count,
                    const MCSubtargetInfo *STI) const override;

  unsigned getFixupKindContainereSizeInBytes(unsigned Kind) const;
};

} // end anonymous namespace

/// The number of bytes the fixup may change.
static unsigned getFixupKindNumBytes(unsigned Kind) {
  switch (Kind) {
  default:
    llvm_unreachable("Unknown fixup kind!");

  case FK_Data_1:
    return 1;

  case FK_Data_2:
  case FK_SecRel_2:
    return 2;

  case AArch64::fixup_aarch64_movw:
  case AArch64::fixup_aarch64_logical_imm:
  case AArch64::fixup_aarch64_pcrel_branch9:
  case AArch64::fixup_aarch64_pcrel_branch14:
  case AArch64::fixup_aarch64_pcrel_branch16:
  case AArch64::fixup_aarch64_add_imm12:
  case AArch64::fixup_aarch64_ldst_imm12_scale1:
  case AArch64::fixup_aarch64_ldst_imm12_scale2:
  case AArch64::fixup_aarch64_ldst_imm12_scale4:
  case AArch64::fixup_aarch64_ldst_imm12_scale8:
  case AArch64::fixup_aarch64_ldst_imm12_scale16:
  case AArch64::fixup_aarch64_ldr_pcrel_imm19:
  case AArch64::fixup_aarch64_pcrel_branch19:
    return 3;

  case AArch64::fixup_aarch64_pcrel_adr_imm21:
  case AArch64::fixup_aarch64_pcrel_adrp_imm21:
  case AArch64::fixup_aarch64_pcrel_branch26:
  case AArch64::fixup_aarch64_pcrel_call26:
  case AArch64::fixup_aarch64_pcrel_tail26:
  case FK_Data_4:
  case FK_SecRel_4:
    return 4;

  case FK_Data_8:
    return 8;
  }
}

static unsigned AdrImmBits(unsigned Value) {
  unsigned lo2 = Value & 0x3;
  unsigned hi19 = (Value & 0x1ffffc) >> 2;
  return (hi19 << 5) | (lo2 << 29);
}

static uint64_t adjustFixupValue(const MCFixup &Fixup, const MCValue &Target,
                                 uint64_t Value, MCContext &Ctx,
                                 const Triple &TheTriple, bool IsResolved) {
  int64_t SignedValue = static_cast<int64_t>(Value);
  // MSVC link.exe and lld apply no offset from the symbol of a branch.
  if (TheTriple.isOSBinFormatCOFF() && !IsResolved && SignedValue != 0 &&
      is_contained({AArch64::fixup_aarch64_pcrel_branch14,
                    AArch64::fixup_aarch64_pcrel_branch19,
                    AArch64::fixup_aarch64_pcrel_branch26,
                    AArch64::fixup_aarch64_pcrel_call26,
                    AArch64::fixup_aarch64_pcrel_tail26},
                   Fixup.getKind()))
    Ctx.reportError(Fixup.getLoc(), "cannot perform a PC-relative fixup with "
                                    "a non-zero symbol offset");
  switch (Fixup.getKind()) {
  default:
    llvm_unreachable("Unknown fixup kind!");
  case AArch64::fixup_aarch64_pcrel_adr_imm21:
    if (!isInt<21>(SignedValue))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    return AdrImmBits(Value & 0x1fffffULL);
  case AArch64::fixup_aarch64_pcrel_adrp_imm21:
    assert(!IsResolved);
    if (TheTriple.isOSBinFormatCOFF()) {
      if (!isInt<21>(SignedValue))
        Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
      return AdrImmBits(Value & 0x1fffffULL);
    }
    return AdrImmBits((Value & 0x1fffff000ULL) >> 12);
  case AArch64::fixup_aarch64_ldr_pcrel_imm19:
  case AArch64::fixup_aarch64_pcrel_branch19:
    // Signed 19-bit immediate which gets multiplied by 4
    if (!isInt<21>(SignedValue))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    if (Value & 0x3)
      Ctx.reportError(Fixup.getLoc(), "fixup not sufficiently aligned");
    // Low two bits are not encoded.
    return (Value >> 2) & 0x7ffff;
  case AArch64::fixup_aarch64_add_imm12:
  case AArch64::fixup_aarch64_ldst_imm12_scale1:
    if (TheTriple.isOSBinFormatCOFF() && !IsResolved)
      Value &= 0xfff;
    // Unsigned 12-bit immediate
    if (!isUInt<12>(Value))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    return Value;
  case AArch64::fixup_aarch64_ldst_imm12_scale2:
    if (TheTriple.isOSBinFormatCOFF() && !IsResolved)
      Value &= 0xfff;
    // Unsigned 12-bit immediate which gets multiplied by 2
    if (!isUInt<13>(Value))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    if (Value & 0x1)
      Ctx.reportError(Fixup.getLoc(), "fixup must be 2-byte aligned");
    return Value >> 1;
  case AArch64::fixup_aarch64_ldst_imm12_scale4:
    if (TheTriple.isOSBinFormatCOFF() && !IsResolved)
      Value &= 0xfff;
    // Unsigned 12-bit immediate which gets multiplied by 4
    if (!isUInt<14>(Value))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    if (Value & 0x3)
      Ctx.reportError(Fixup.getLoc(), "fixup must be 4-byte aligned");
    return Value >> 2;
  case AArch64::fixup_aarch64_ldst_imm12_scale8:
    if (TheTriple.isOSBinFormatCOFF() && !IsResolved)
      Value &= 0xfff;
    // Unsigned 12-bit immediate which gets multiplied by 8
    if (!isUInt<15>(Value))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    if (Value & 0x7)
      Ctx.reportError(Fixup.getLoc(), "fixup must be 8-byte aligned");
    return Value >> 3;
  case AArch64::fixup_aarch64_ldst_imm12_scale16:
    if (TheTriple.isOSBinFormatCOFF() && !IsResolved)
      Value &= 0xfff;
    // Unsigned 12-bit immediate which gets multiplied by 16
    if (!isUInt<16>(Value))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    if (Value & 0xf)
      Ctx.reportError(Fixup.getLoc(), "fixup must be 16-byte aligned");
    return Value >> 4;
  case AArch64::fixup_aarch64_movw: {
    AArch64::Specifier RefKind =
        static_cast<AArch64::Specifier>(Target.getSpecifier());
    if (AArch64::getSymbolLoc(RefKind) != AArch64::S_ABS &&
        AArch64::getSymbolLoc(RefKind) != AArch64::S_SABS) {
      if (!RefKind) {
        // The fixup is an expression
        if (SignedValue > 0xFFFF || SignedValue < -0xFFFF)
          Ctx.reportError(Fixup.getLoc(),
                          "fixup value out of range [-0xFFFF, 0xFFFF]");

        // Invert the negative immediate because it will feed into a MOVN.
        if (SignedValue < 0)
          SignedValue = ~SignedValue;
        Value = static_cast<uint64_t>(SignedValue);
      } else
        // VK_GOTTPREL, VK_TPREL, VK_DTPREL are movw fixups, but they can't
        // ever be resolved in the assembler.
        Ctx.reportError(Fixup.getLoc(),
                        "relocation for a thread-local variable points to an "
                        "absolute symbol");
      return Value;
    }

    if (!IsResolved) {
      // On Windows Itanium and NT-POSIX the field holds the relocation's
      // addend, which the linker adds before it takes the bits.
      if (TheTriple.isWindowsItaniumOrNTPOSIXEnvironment()) {
        if (!isUInt<16>(Value))
          Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
        return Value;
      }
      // FIXME: Figure out when this can actually happen, and verify our
      // behavior.
      Ctx.reportError(Fixup.getLoc(), "unresolved movw fixup not yet "
                                      "implemented");
      return Value;
    }

    if (AArch64::getSymbolLoc(RefKind) == AArch64::S_SABS) {
      switch (AArch64::getAddressFrag(RefKind)) {
      case AArch64::S_G0:
        break;
      case AArch64::S_G1:
        SignedValue = SignedValue >> 16;
        break;
      case AArch64::S_G2:
        SignedValue = SignedValue >> 32;
        break;
      case AArch64::S_G3:
        SignedValue = SignedValue >> 48;
        break;
      default:
        llvm_unreachable("Variant kind doesn't correspond to fixup");
      }

    } else {
      switch (AArch64::getAddressFrag(RefKind)) {
      case AArch64::S_G0:
        break;
      case AArch64::S_G1:
        Value = Value >> 16;
        break;
      case AArch64::S_G2:
        Value = Value >> 32;
        break;
      case AArch64::S_G3:
        Value = Value >> 48;
        break;
      default:
        llvm_unreachable("Variant kind doesn't correspond to fixup");
      }
    }

    if (RefKind & AArch64::S_NC) {
      Value &= 0xFFFF;
    } else if (AArch64::getSymbolLoc(RefKind) == AArch64::S_SABS) {
      if (SignedValue > 0xFFFF || SignedValue < -0xFFFF)
        Ctx.reportError(Fixup.getLoc(), "fixup value out of range");

      // Invert the negative immediate because it will feed into a MOVN.
      if (SignedValue < 0)
        SignedValue = ~SignedValue;
      Value = static_cast<uint64_t>(SignedValue);
    } else if (Value > 0xFFFF) {
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    }
    return Value;
  }
  case AArch64::fixup_aarch64_logical_imm:
    return Value;
  case AArch64::fixup_aarch64_pcrel_branch9:
    // Signed 11-bit(9bits + 2 shifts) label
    if (!isInt<11>(SignedValue))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    // Low two bits are not encoded (4-byte alignment assumed).
    if (Value & 0b11)
      Ctx.reportError(Fixup.getLoc(), "fixup not sufficiently aligned");
    return (Value >> 2) & 0x1ff;
  case AArch64::fixup_aarch64_pcrel_branch14:
    // Signed 16-bit immediate
    if (!isInt<16>(SignedValue))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    // Low two bits are not encoded (4-byte alignment assumed).
    if (Value & 0x3)
      Ctx.reportError(Fixup.getLoc(), "fixup not sufficiently aligned");
    return (Value >> 2) & 0x3fff;
  case AArch64::fixup_aarch64_pcrel_branch16:
    // Unsigned PC-relative offset, so invert the negative immediate.
    SignedValue = -SignedValue;
    Value = static_cast<uint64_t>(SignedValue);
    // Check valid 18-bit unsigned range.
    if (SignedValue < 0 || SignedValue > ((1 << 18) - 1))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    // Low two bits are not encoded (4-byte alignment assumed).
    if (Value & 0b11)
      Ctx.reportError(Fixup.getLoc(), "fixup not sufficiently aligned");
    return (Value >> 2) & 0xffff;
  case AArch64::fixup_aarch64_pcrel_branch26:
  case AArch64::fixup_aarch64_pcrel_call26:
  case AArch64::fixup_aarch64_pcrel_tail26:
    // Signed 28-bit immediate
    if (!isInt<28>(SignedValue))
      Ctx.reportError(Fixup.getLoc(), "fixup value out of range");
    // Low two bits are not encoded (4-byte alignment assumed).
    if (Value & 0x3)
      Ctx.reportError(Fixup.getLoc(), "fixup not sufficiently aligned");
    return (Value >> 2) & 0x3ffffff;
  case FK_Data_1:
  case FK_Data_2:
  case FK_Data_4:
  case FK_Data_8:
  case FK_SecRel_2:
  case FK_SecRel_4:
    return Value;
  }
}

std::optional<MCFixupKind>
AArch64AsmBackend::getFixupKind(StringRef Name) const {
  if (TheTriple.isWindowsItaniumOrNTPOSIXEnvironment())
    if (auto Kind = getCOFFMarkerFixupKind(COFF::IMAGE_FILE_MACHINE_ARM64, Name))
      return Kind;
  if (!TheTriple.isOSBinFormatELF())
    return std::nullopt;

  unsigned Type = llvm::StringSwitch<unsigned>(Name)
#define ELF_RELOC(X, Y)  .Case(#X, Y)
#include "llvm/BinaryFormat/ELFRelocs/AArch64.def"
#undef ELF_RELOC
                      .Case("BFD_RELOC_NONE", ELF::R_AARCH64_NONE)
                      .Case("BFD_RELOC_16", ELF::R_AARCH64_ABS16)
                      .Case("BFD_RELOC_32", ELF::R_AARCH64_ABS32)
                      .Case("BFD_RELOC_64", ELF::R_AARCH64_ABS64)
                      .Default(-1u);
  if (Type == -1u)
    return std::nullopt;
  return static_cast<MCFixupKind>(FirstLiteralRelocationKind + Type);
}

/// getFixupKindContainereSizeInBytes - The number of bytes of the
/// container involved in big endian or 0 if the item is little endian
unsigned AArch64AsmBackend::getFixupKindContainereSizeInBytes(unsigned Kind) const {
  if (Endian == llvm::endianness::little)
    return 0;

  switch (Kind) {
  default:
    llvm_unreachable("Unknown fixup kind!");

  case FK_Data_1:
    return 1;
  case FK_Data_2:
    return 2;
  case FK_Data_4:
    return 4;
  case FK_Data_8:
    return 8;

  case AArch64::fixup_aarch64_movw:
  case AArch64::fixup_aarch64_logical_imm:
  case AArch64::fixup_aarch64_pcrel_branch9:
  case AArch64::fixup_aarch64_pcrel_branch14:
  case AArch64::fixup_aarch64_pcrel_branch16:
  case AArch64::fixup_aarch64_add_imm12:
  case AArch64::fixup_aarch64_ldst_imm12_scale1:
  case AArch64::fixup_aarch64_ldst_imm12_scale2:
  case AArch64::fixup_aarch64_ldst_imm12_scale4:
  case AArch64::fixup_aarch64_ldst_imm12_scale8:
  case AArch64::fixup_aarch64_ldst_imm12_scale16:
  case AArch64::fixup_aarch64_ldr_pcrel_imm19:
  case AArch64::fixup_aarch64_pcrel_branch19:
  case AArch64::fixup_aarch64_pcrel_adr_imm21:
  case AArch64::fixup_aarch64_pcrel_adrp_imm21:
  case AArch64::fixup_aarch64_pcrel_branch26:
  case AArch64::fixup_aarch64_pcrel_call26:
  case AArch64::fixup_aarch64_pcrel_tail26:
    // Instructions are always little endian
    return 0;
  }
}

// The op that a span states an ARM64 branch of a short reach by, whose
// instruction is at Word: a b.cond's condition, then cbz, cbnz, tbz and tbnz.
static unsigned getNarrowBranchOp(MCFixupKind Kind, const uint8_t *Word) {
  uint32_t Insn = support::endian::read32le(Word);
  return Kind == AArch64::fixup_aarch64_pcrel_branch14 ? 18 + (Insn >> 24 & 1)
         : (Insn & 0x7e000000) == 0x34000000           ? 16 + (Insn >> 24 & 1)
                                                       : Insn & 15;
}

// Whether COFF has a relocation type for a PC-relative field of the kind,
// a literal load's on Windows Itanium and NT-POSIX alone.
static bool hasCOFFPCRelType(MCFixupKind Kind) {
  switch (Kind) {
  case AArch64::fixup_aarch64_ldr_pcrel_imm19:
  case AArch64::fixup_aarch64_pcrel_adr_imm21:
  case AArch64::fixup_aarch64_pcrel_branch14:
  case AArch64::fixup_aarch64_pcrel_branch19:
  case AArch64::fixup_aarch64_pcrel_branch26:
  case AArch64::fixup_aarch64_pcrel_call26:
  case AArch64::fixup_aarch64_pcrel_tail26:
    return true;
  default:
    return false;
  }
}

static bool shouldForceRelocation(const MCFixup &Fixup) {
  // The ADRP instruction adds some multiple of 0x1000 to the current PC &
  // ~0xfff. This means that the required offset to reach a symbol can vary by
  // up to one step depending on where the ADRP is in memory. For example:
  //
  //     ADRP x0, there
  //  there:
  //
  // If the ADRP occurs at address 0xffc then "there" will be at 0x1000 and
  // we'll need that as an offset. At any other address "there" will be in the
  // same page as the ADRP and the instruction should encode 0x0. Assuming the
  // section isn't 0x1000-aligned, we therefore need to delegate this decision
  // to the linker -- a relocation!
  return Fixup.getKind() == AArch64::fixup_aarch64_pcrel_adrp_imm21;
}

void AArch64AsmBackend::applyFixup(const MCFragment &F, const MCFixup &Fixup,
                                   const MCValue &Target, uint8_t *Data,
                                   uint64_t Value, bool IsResolved) {
  MCFixupKind Kind = Fixup.getKind();
  // On Windows Itanium and NT-POSIX a literal load states its literal, whose
  // word the linker may not bind in code, and a field whose type states its
  // instruction is the linker's.
  uint16_t Site = getCOFFSiteType(Kind);
  if (shouldForceRelocation(Fixup) || Site ||
      (Kind == AArch64::fixup_aarch64_ldr_pcrel_imm19 &&
       TheTriple.isWindowsItaniumOrNTPOSIXEnvironment()))
    IsResolved = false;
  // A field the assembler resolved across code the linker resizes is a span:
  // a bl's, a b's or an adr's. A branch of a short reach to a point of its
  // section is a site of it where the linker chooses its form, and states
  // its op where the linker does not; one that jumps over the b after it,
  // the two being one branch, is that b's.
  if (IsResolved && Fixup.isPCRel() && hasCOFFPCRelType(Kind) &&
      F.getParent()->isLinkerRelaxable()) {
    auto &W = static_cast<WinCOFFObjectWriter &>(Asm->getWriter());
    bool Ends = Fixup.getOffset() + 4 == F.getFixedSize();
    bool Narrow = Kind == AArch64::fixup_aarch64_pcrel_branch19 ||
                  Kind == AArch64::fixup_aarch64_pcrel_branch14;
    auto Pair = W.SpanJumpOps.find(&F);
    if (Ends && F.isLinkerRelaxable() &&
        (Narrow || Pair != W.SpanJumpOps.end())) {
      W.addSpan(F, Fixup, *F.getParent(), COFF::SpanJump32,
                Narrow ? getNarrowBranchOp(Kind, Data) + COFF::SpanOpsARM64
                       : Pair->second);
    } else if (!(Narrow && Ends && W.SpanJumpOps.contains(F.getNext())) &&
               !isPCRelFixupResolved(Target.getAddSym(), F)) {
      if (Narrow)
        W.addSpan(F, Fixup, *F.getParent(), COFF::SpanJump32,
                  getNarrowBranchOp(Kind, Data) + 2 * COFF::SpanOpsARM64);
      else
        W.addSpan(F, Fixup, *F.getParent(),
                  Kind == AArch64::fixup_aarch64_pcrel_call26      ? 0
                  : Kind == AArch64::fixup_aarch64_pcrel_adr_imm21 ? 3
                                                                   : 1);
    }
  }
  // A distance in instructions: a compressed jump table's entry, or the low
  // 18 bits of an unwind record's word, which is written as assembled where
  // the assembler folded it. It and a field whose type states its
  // instruction are written as their rows say.
  bool IsWordSpan =
      Kind == getCOFFRelocFixupKind(COFF::IMAGE_REL_LLVM_USPAN8_W) ||
      Kind == getCOFFRelocFixupKind(COFF::IMAGE_REL_LLVM_USPAN16_W) ||
      Kind == getCOFFRelocFixupKind(COFF::IMAGE_REL_LLVM_SSPAN_WORDS18);
  if (!IsResolved && Target.getSubSym() &&
      TheTriple.isWindowsItaniumOrNTPOSIXEnvironment() &&
      Kind >= AArch64::fixup_aarch64_add_imm12 &&
      Kind <= AArch64::fixup_aarch64_ldst_imm12_scale16) {
    // An immediate that is a distance the linker may change has the page
    // offset type of its instruction and a PAIR, which add the distance to
    // the constant the field holds: an unsigned one for an add and a signed
    // number of bytes for a load or store.
    bool IsAdd = Kind == AArch64::fixup_aarch64_add_imm12;
    uint64_t Unused;
    Asm->getWriter().recordRelocation(
        F,
        MCFixup::create(Fixup.getOffset(), Fixup.getValue(),
                        getCOFFRelocFixupKind(
                            IsAdd ? COFF::IMAGE_REL_ARM64_PAGEOFFSET_12A
                                  : COFF::IMAGE_REL_ARM64_PAGEOFFSET_12L)),
        MCValue::get(Target.getAddSym(), Target.getSubSym()), Unused);
    Value = Target.getConstant();
    if (IsAdd ? !isUInt<12>(Value) : !isInt<12>(Target.getConstant()))
      getContext().reportError(Fixup.getLoc(), "fixup value out of range");
  } else if (!Target.isAbsolute() || !IsWordSpan) {
    maybeAddReloc(F, Fixup, Target, Value, IsResolved);
  }
  if (IsWordSpan || Site) {
    COFF::RelocField F =
        COFF::getRelocRow(COFF::IMAGE_FILE_MACHINE_ARM64,
                          Site ? Site : getCOFFRelocType(Kind))
            ->Field;
    MutableArrayRef<uint8_t> Field(Data, COFF::getRelocFieldSize(F));
    bool Aligned;
    if (IsWordSpan && Target.getAddSym() && !Target.getSubSym())
      getContext().reportError(Fixup.getLoc(),
                               "expected relocatable expression");
    else if (!COFF::relocFieldFits(F, Value, Field, Aligned) || !Aligned)
      getContext().reportError(Fixup.getLoc(), "fixup value out of range");
    COFF::writeRelocField(F, Field, Value);
    return;
  }
  // An FT_LEB fragment's contents hold its value already.
  if (mc::isRelocation(Kind) || Kind == FK_Data_leb128)
    return;

  if (Fixup.getKind() == FK_Data_8 && TheTriple.isOSBinFormatELF()) {
    auto RefKind = static_cast<AArch64::Specifier>(Target.getSpecifier());
    AArch64::Specifier SymLoc = AArch64::getSymbolLoc(RefKind);
    if (SymLoc == AArch64::S_AUTH || SymLoc == AArch64::S_AUTHADDR) {
      const auto *Expr = dyn_cast<AArch64AuthMCExpr>(Fixup.getValue());
      if (!Expr) {
        getContext().reportError(Fixup.getValue()->getLoc(),
                                 "expected relocatable expression");
        return;
      }
      assert(Value == 0);
      Value = (uint64_t(Expr->getDiscriminator()) << 32) |
              (uint64_t(Expr->getKey()) << 60) |
              (uint64_t(Expr->hasAddressDiversity()) << 63);
    }
  }

  // A bitmask immediate is encoded for its instruction's register size. The
  // linker encodes an unresolved one, whose field holds no addend.
  if (Kind == AArch64::fixup_aarch64_logical_imm &&
      (IsResolved ? !AArch64_AM::processLogicalImmediate(
                        Value, Data[3] & 0x80 ? 64 : 32, Value)
                  : Value != 0)) {
    getContext().reportError(Fixup.getLoc(), "fixup value out of range");
    return;
  }

  if (!Value)
    return; // Doesn't change encoding.
  unsigned NumBytes = getFixupKindNumBytes(Kind);
  MCFixupKindInfo Info = getFixupKindInfo(Fixup.getKind());
  MCContext &Ctx = getContext();
  int64_t SignedValue = static_cast<int64_t>(Value);
  // Apply any target-specific value adjustments.
  Value = adjustFixupValue(Fixup, Target, Value, Ctx, TheTriple, IsResolved);

  // Shift the value into position.
  Value <<= Info.TargetOffset;

  assert(Fixup.getOffset() + NumBytes <= F.getSize() &&
         "Invalid fixup offset!");

  // Used to point to big endian bytes.
  unsigned FulleSizeInBytes = getFixupKindContainereSizeInBytes(Fixup.getKind());

  // For each byte of the fragment that the fixup touches, mask in the
  // bits from the fixup value.
  if (FulleSizeInBytes == 0) {
    // Handle as little-endian
    for (unsigned i = 0; i != NumBytes; ++i) {
      Data[i] |= uint8_t((Value >> (i * 8)) & 0xff);
    }
  } else {
    // Handle as big-endian
    assert(Fixup.getOffset() + FulleSizeInBytes <= F.getSize() &&
           "Invalid fixup size!");
    assert(NumBytes <= FulleSizeInBytes && "Invalid fixup size!");
    for (unsigned i = 0; i != NumBytes; ++i) {
      unsigned Idx = FulleSizeInBytes - 1 - i;
      Data[Idx] |= uint8_t((Value >> (i * 8)) & 0xff);
    }
  }

  // FIXME: getFixupKindInfo() and getFixupKindNumBytes() could be fixed to
  // handle this more cleanly. This may affect the output of -show-mc-encoding.
  AArch64::Specifier RefKind =
      static_cast<AArch64::Specifier>(Target.getSpecifier());
  if (AArch64::getSymbolLoc(RefKind) == AArch64::S_SABS ||
      (!RefKind && Fixup.getKind() == AArch64::fixup_aarch64_movw)) {
    // If the immediate is negative, generate MOVN else MOVZ.
    // (Bit 30 = 0) ==> MOVN, (Bit 30 = 1) ==> MOVZ.
    if (SignedValue < 0)
      Data[3] &= ~(1 << 6);
    else
      Data[3] |= (1 << 6);
  }
}

bool AArch64AsmBackend::writeNopData(raw_ostream &OS, uint64_t Count,
                                     const MCSubtargetInfo *STI) const {
  // If the count is not 4-byte aligned, we must be writing data into the text
  // section (otherwise we have unaligned instructions, and thus have far
  // bigger problems), so just write zeros instead.
  OS.write_zeros(Count % 4);

  // We are properly aligned, so write NOPs as requested.
  Count /= 4;
  for (uint64_t i = 0; i != Count; ++i)
    OS.write("\x1f\x20\x03\xd5", 4);
  return true;
}

namespace {

namespace CU {

/// Compact unwind encoding values.
enum CompactUnwindEncodings {
  /// A "frameless" leaf function, where no non-volatile registers are
  /// saved. The return remains in LR throughout the function.
  UNWIND_ARM64_MODE_FRAMELESS = 0x02000000,

  /// No compact unwind encoding available. Instead the low 23-bits of
  /// the compact unwind encoding is the offset of the DWARF FDE in the
  /// __eh_frame section. This mode is never used in object files. It is only
  /// generated by the linker in final linked images, which have only DWARF info
  /// for a function.
  UNWIND_ARM64_MODE_DWARF = 0x03000000,

  /// This is a standard arm64 prologue where FP/LR are immediately
  /// pushed on the stack, then SP is copied to FP. If there are any
  /// non-volatile register saved, they are copied into the stack fame in pairs
  /// in a contiguous ranger right below the saved FP/LR pair. Any subset of the
  /// five X pairs and four D pairs can be saved, but the memory layout must be
  /// in register number order.
  UNWIND_ARM64_MODE_FRAME = 0x04000000,

  /// Frame register pair encodings.
  UNWIND_ARM64_FRAME_X19_X20_PAIR = 0x00000001,
  UNWIND_ARM64_FRAME_X21_X22_PAIR = 0x00000002,
  UNWIND_ARM64_FRAME_X23_X24_PAIR = 0x00000004,
  UNWIND_ARM64_FRAME_X25_X26_PAIR = 0x00000008,
  UNWIND_ARM64_FRAME_X27_X28_PAIR = 0x00000010,
  UNWIND_ARM64_FRAME_D8_D9_PAIR = 0x00000100,
  UNWIND_ARM64_FRAME_D10_D11_PAIR = 0x00000200,
  UNWIND_ARM64_FRAME_D12_D13_PAIR = 0x00000400,
  UNWIND_ARM64_FRAME_D14_D15_PAIR = 0x00000800
};

} // end CU namespace

// FIXME: This should be in a separate file.
class DarwinAArch64AsmBackend : public AArch64AsmBackend {
  const MCRegisterInfo &MRI;

  /// Encode compact unwind stack adjustment for frameless functions.
  /// See UNWIND_ARM64_FRAMELESS_STACK_SIZE_MASK in compact_unwind_encoding.h.
  /// The stack size always needs to be 16 byte aligned.
  uint32_t encodeStackAdjustment(uint32_t StackSize) const {
    return (StackSize / 16) << 12;
  }

public:
  DarwinAArch64AsmBackend(const Target &T, const Triple &TT,
                          const MCRegisterInfo &MRI)
      : AArch64AsmBackend(T, TT, /*IsLittleEndian*/ true), MRI(MRI) {}

  std::unique_ptr<MCObjectTargetWriter>
  createObjectTargetWriter() const override {
    uint32_t CPUType = cantFail(MachO::getCPUType(TheTriple));
    uint32_t CPUSubType = cantFail(MachO::getCPUSubType(TheTriple));
    return createAArch64MachObjectWriter(CPUType, CPUSubType,
                                         TheTriple.isArch32Bit());
  }

  /// Generate the compact unwind encoding from the CFI directives.
  uint64_t generateCompactUnwindEncoding(const MCDwarfFrameInfo *FI,
                                         const MCContext *Ctxt) const override {
    if (Ctxt->emitDwarfUnwindInfo() == EmitDwarfUnwindType::DwarfOnly)
      return CU::UNWIND_ARM64_MODE_DWARF;

    // MTE-tagged frames must use DWARF unwinding because compact unwind
    // doesn't handle MTE tags
    if (FI->IsMTETaggedFrame)
      return CU::UNWIND_ARM64_MODE_DWARF;

    // Signal frames cannot be encoded in compact unwind.
    if (FI->IsSignalFrame)
      return CU::UNWIND_ARM64_MODE_DWARF;

    ArrayRef<MCCFIInstruction> Instrs = FI->Instructions;
    if (Instrs.empty())
      return CU::UNWIND_ARM64_MODE_FRAMELESS;
    if (!isDarwinCanonicalPersonality(FI->Personality) &&
        !Ctxt->emitCompactUnwindNonCanonical())
      return CU::UNWIND_ARM64_MODE_DWARF;

    bool HasFP = false;
    uint64_t StackSize = 0;

    uint64_t CompactUnwindEncoding = 0;
    int64_t CurOffset = 0;
    for (size_t i = 0, e = Instrs.size(); i != e; ++i) {
      const MCCFIInstruction &Inst = Instrs[i];

      switch (Inst.getOperation()) {
      default:
        // Cannot handle this directive:  bail out.
        return CU::UNWIND_ARM64_MODE_DWARF;
      case MCCFIInstruction::OpDefCfa: {
        // Defines a frame pointer.
        MCRegister XReg =
            getXRegFromWReg(*MRI.getLLVMRegNum(Inst.getRegister(), true));

        // Other CFA registers than FP are not supported by compact unwind.
        // Fallback on DWARF.
        // FIXME: When opt-remarks are supported in MC, add a remark to notify
        // the user.
        if (XReg != AArch64::FP)
          return CU::UNWIND_ARM64_MODE_DWARF;

        if (i + 2 >= e)
          return CU::UNWIND_ARM64_MODE_DWARF;

        const MCCFIInstruction &LRPush = Instrs[++i];
        if (LRPush.getOperation() != MCCFIInstruction::OpOffset)
          return CU::UNWIND_ARM64_MODE_DWARF;
        const MCCFIInstruction &FPPush = Instrs[++i];
        if (FPPush.getOperation() != MCCFIInstruction::OpOffset)
          return CU::UNWIND_ARM64_MODE_DWARF;

        if (FPPush.getOffset() + 8 != LRPush.getOffset())
          return CU::UNWIND_ARM64_MODE_DWARF;
        CurOffset = FPPush.getOffset();

        MCRegister LRReg = *MRI.getLLVMRegNum(LRPush.getRegister(), true);
        MCRegister FPReg = *MRI.getLLVMRegNum(FPPush.getRegister(), true);

        LRReg = getXRegFromWReg(LRReg);
        FPReg = getXRegFromWReg(FPReg);

        if (LRReg != AArch64::LR || FPReg != AArch64::FP)
          return CU::UNWIND_ARM64_MODE_DWARF;

        // Indicate that the function has a frame.
        CompactUnwindEncoding |= CU::UNWIND_ARM64_MODE_FRAME;
        HasFP = true;
        break;
      }
      case MCCFIInstruction::OpDefCfaOffset: {
        if (StackSize != 0)
          return CU::UNWIND_ARM64_MODE_DWARF;
        StackSize = std::abs(Inst.getOffset());
        break;
      }
      case MCCFIInstruction::OpOffset: {
        // Registers are saved in pairs. We expect there to be two consecutive
        // `.cfi_offset' instructions with the appropriate registers specified.
        MCRegister Reg1 = *MRI.getLLVMRegNum(Inst.getRegister(), true);
        if (i + 1 == e)
          return CU::UNWIND_ARM64_MODE_DWARF;

        if (CurOffset != 0 && Inst.getOffset() != CurOffset - 8)
          return CU::UNWIND_ARM64_MODE_DWARF;
        CurOffset = Inst.getOffset();

        const MCCFIInstruction &Inst2 = Instrs[++i];
        if (Inst2.getOperation() != MCCFIInstruction::OpOffset)
          return CU::UNWIND_ARM64_MODE_DWARF;
        MCRegister Reg2 = *MRI.getLLVMRegNum(Inst2.getRegister(), true);

        if (Inst2.getOffset() != CurOffset - 8)
          return CU::UNWIND_ARM64_MODE_DWARF;
        CurOffset = Inst2.getOffset();

        // N.B. The encodings must be in register number order, and the X
        // registers before the D registers.

        // X19/X20 pair = 0x00000001,
        // X21/X22 pair = 0x00000002,
        // X23/X24 pair = 0x00000004,
        // X25/X26 pair = 0x00000008,
        // X27/X28 pair = 0x00000010
        Reg1 = getXRegFromWReg(Reg1);
        Reg2 = getXRegFromWReg(Reg2);

        if (Reg1 == AArch64::X19 && Reg2 == AArch64::X20 &&
            (CompactUnwindEncoding & 0xF1E) == 0)
          CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_X19_X20_PAIR;
        else if (Reg1 == AArch64::X21 && Reg2 == AArch64::X22 &&
                 (CompactUnwindEncoding & 0xF1C) == 0)
          CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_X21_X22_PAIR;
        else if (Reg1 == AArch64::X23 && Reg2 == AArch64::X24 &&
                 (CompactUnwindEncoding & 0xF18) == 0)
          CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_X23_X24_PAIR;
        else if (Reg1 == AArch64::X25 && Reg2 == AArch64::X26 &&
                 (CompactUnwindEncoding & 0xF10) == 0)
          CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_X25_X26_PAIR;
        else if (Reg1 == AArch64::X27 && Reg2 == AArch64::X28 &&
                 (CompactUnwindEncoding & 0xF00) == 0)
          CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_X27_X28_PAIR;
        else {
          Reg1 = getDRegFromBReg(Reg1);
          Reg2 = getDRegFromBReg(Reg2);

          // D8/D9 pair   = 0x00000100,
          // D10/D11 pair = 0x00000200,
          // D12/D13 pair = 0x00000400,
          // D14/D15 pair = 0x00000800
          if (Reg1 == AArch64::D8 && Reg2 == AArch64::D9 &&
              (CompactUnwindEncoding & 0xE00) == 0)
            CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_D8_D9_PAIR;
          else if (Reg1 == AArch64::D10 && Reg2 == AArch64::D11 &&
                   (CompactUnwindEncoding & 0xC00) == 0)
            CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_D10_D11_PAIR;
          else if (Reg1 == AArch64::D12 && Reg2 == AArch64::D13 &&
                   (CompactUnwindEncoding & 0x800) == 0)
            CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_D12_D13_PAIR;
          else if (Reg1 == AArch64::D14 && Reg2 == AArch64::D15)
            CompactUnwindEncoding |= CU::UNWIND_ARM64_FRAME_D14_D15_PAIR;
          else
            // A pair was pushed which we cannot handle.
            return CU::UNWIND_ARM64_MODE_DWARF;
        }

        break;
      }
      case MCCFIInstruction::OpLLVMSetRAState:
        // .cfi_set_ra_state is not yet supported in Compact Unwind.
        return CU::UNWIND_ARM64_MODE_DWARF;
      }
    }

    if (!HasFP) {
      // With compact unwind info we can only represent stack adjustments of up
      // to 65520 bytes.
      if (StackSize > 65520)
        return CU::UNWIND_ARM64_MODE_DWARF;

      CompactUnwindEncoding |= CU::UNWIND_ARM64_MODE_FRAMELESS;
      CompactUnwindEncoding |= encodeStackAdjustment(StackSize);
    }

    return CompactUnwindEncoding;
  }
};

} // end anonymous namespace

namespace {

class ELFAArch64AsmBackend : public AArch64AsmBackend {
public:
  uint8_t OSABI;
  bool IsILP32;

  ELFAArch64AsmBackend(const Target &T, const Triple &TT, uint8_t OSABI,
                       bool IsLittleEndian, bool IsILP32)
      : AArch64AsmBackend(T, TT, IsLittleEndian), OSABI(OSABI),
        IsILP32(IsILP32) {}

  std::unique_ptr<MCObjectTargetWriter>
  createObjectTargetWriter() const override {
    return createAArch64ELFObjectWriter(OSABI, IsILP32);
  }
};

}

namespace {
class COFFAArch64AsmBackend : public AArch64AsmBackend {
public:
  COFFAArch64AsmBackend(const Target &T, const Triple &TheTriple)
      : AArch64AsmBackend(T, TheTriple, /*IsLittleEndian*/ true) {
    StatesLayoutDeltas = TheTriple.isWindowsItaniumOrNTPOSIXEnvironment();
  }

  // A PC-relative field that the assembler resolves across an instruction the
  // linker may resize, and that COFF has no relocation type for, keeps its
  // section's size: the object writer reads FixedSizeSections after layout.
  // A branch of a short reach to a point of its section is the linker's
  // where it would not hold in every link, and the pair of one with the b
  // it jumps over where the one branch would hold in some link.
  bool finishLayout() const override {
    auto &Writer = static_cast<WinCOFFObjectWriter &>(Asm->getWriter());
    for (MCSection &Sec : *Asm) {
      if (!Sec.isLinkerRelaxable())
        continue;
      SmallVector<WinCOFFObjectWriter::SectionJump, 0> Jumps;
      for (MCFragment &F : Sec) {
        if (!F.isLinkerRelaxable() || F.getFixups().empty())
          continue;
        const MCFixup &Field = F.getFixups().back();
        MCFixupKind Kind = Field.getKind();
        bool Narrow = Kind == AArch64::fixup_aarch64_pcrel_branch19 ||
                      Kind == AArch64::fixup_aarch64_pcrel_branch14;
        auto Pair = Writer.SpanJumpOps.find(&F);
        if (Field.getOffset() + 4 != F.getFixedSize() ||
            (!Narrow && Pair == Writer.SpanJumpOps.end()))
          continue;
        // A branch to another section keeps its relocation and its form.
        MCValue Target;
        const MCSymbol *To =
            Field.getValue()->evaluateAsRelocatable(Target, Asm) &&
                    !Target.getSubSym()
                ? Target.getAddSym()
                : nullptr;
        if (!To || !To->getFragment() ||
            To->getFragment()->getParent() != &Sec) {
          Writer.SpanJumpOps.erase(&F);
          F.setLinkerRelaxable(F.getLinkerGoes());
          continue;
        }
        unsigned Op = Narrow
                          ? getNarrowBranchOp(Kind,
                                              reinterpret_cast<const uint8_t *>(
                                                  F.getContents().data()) +
                                                  Field.getOffset())
                          : Pair->second;
        Jumps.push_back({&F, To,
                         int64_t(Asm->getSymbolOffset(*To)) +
                             Target.getConstant() -
                             int64_t(Asm->getFragmentOffset(F) +
                                     Field.getOffset()),
                         Narrow ? 0 : 4,
                         Narrow ? Op + COFF::SpanOpsARM64 : Op,
                         Op % COFF::SpanOpPair < COFF::SpanOpTest ? 21u : 16u,
                         Narrow, false});
      }
      // A branch that jumps over the b after it is that b's.
      erase_if(Jumps, [&](const WinCOFFObjectWriter::SectionJump &J) {
        if (!J.Short || !Writer.SpanJumpOps.contains(J.F->getNext()))
          return false;
        J.F->setLinkerRelaxable(false);
        return true;
      });
      Writer.stateJumps(Jumps);
      for (const WinCOFFObjectWriter::SectionJump &J : Jumps)
        if (!J.Stated)
          Writer.SpanJumpOps.erase(J.F);
      for (const MCFragment &F : Sec)
        for (const MCFixup &Fixup :
             concat<const MCFixup>(F.getFixups(), F.getVarFixups())) {
          MCValue Target;
          if (!Fixup.isPCRel() || hasCOFFPCRelType(Fixup.getKind()) ||
              shouldForceRelocation(Fixup) ||
              !Fixup.getValue()->evaluateAsRelocatable(Target, Asm))
            continue;
          const MCSymbol *A = Target.getAddSym();
          if (A && !Target.getSubSym() && !A->isUndefined() &&
              !A->isAbsolute() &&
              Writer.isSymbolRefDifferenceFullyResolvedImpl(*A, F, false,
                                                            true) &&
              !Asm->getBackend().isPCRelFixupResolved(A, F))
            Writer.FixedSizeSections.insert(&Sec);
        }
    }
    return false;
  }

  // In a section the linker resizes, alignment after the first instruction it
  // may resize is the linker's to redo: an ALIGN relocation at the padding
  // packs the alignment, the four bytes of the one no-operation and the most
  // bytes to skip, 0 for any number, into its index.
  bool relaxAlign(MCFragment &F, unsigned &Size) override {
    if (F.getLayoutOrder() <= F.getParent()->firstLinkerRelaxable() ||
        F.getAlignment() <= Align(4))
      return false;
    unsigned MaxSkip = F.getAlignMaxBytesToEmit() < F.getAlignment().value()
                           ? F.getAlignMaxBytesToEmit()
                           : 0;
    if (!isUInt<12>(MaxSkip) || Size % 4)
      return false;
    if (Size > F.getAlignMaxBytesToEmit())
      Size = 0;
    // The fixup's offset is from the start of the padding.
    F.setVarFixups({MCFixup::create(
        0,
        MCConstantExpr::create(Log2(F.getAlignment()) | 4 << 5 | MaxSkip << 9,
                               getContext()),
        getCOFFRelocFixupKind(COFF::IMAGE_REL_LLVM_ALIGN))});
    F.setLinkerRelaxable();
    return true;
  }

  std::unique_ptr<MCObjectTargetWriter>
  createObjectTargetWriter() const override {
    return createAArch64WinCOFFObjectWriter(TheTriple);
  }
};
}

MCAsmBackend *llvm::createAArch64leAsmBackend(const Target &T,
                                              const MCSubtargetInfo &STI,
                                              const MCRegisterInfo &MRI,
                                              const MCTargetOptions &Options) {
  const Triple &TheTriple = STI.getTargetTriple();
  if (TheTriple.isOSBinFormatMachO()) {
    return new DarwinAArch64AsmBackend(T, TheTriple, MRI);
  }

  if (TheTriple.isOSBinFormatCOFF())
    return new COFFAArch64AsmBackend(T, TheTriple);

  assert(TheTriple.isOSBinFormatELF() && "Invalid target");

  uint8_t OSABI = MCELFObjectTargetWriter::getOSABI(TheTriple.getOS());
  bool IsILP32 = STI.getTargetTriple().getEnvironment() == Triple::GNUILP32;
  return new ELFAArch64AsmBackend(T, TheTriple, OSABI, /*IsLittleEndian=*/true,
                                  IsILP32);
}

MCAsmBackend *llvm::createAArch64beAsmBackend(const Target &T,
                                              const MCSubtargetInfo &STI,
                                              const MCRegisterInfo &MRI,
                                              const MCTargetOptions &Options) {
  const Triple &TheTriple = STI.getTargetTriple();
  assert(TheTriple.isOSBinFormatELF() &&
         "Big endian is only supported for ELF targets!");
  uint8_t OSABI = MCELFObjectTargetWriter::getOSABI(TheTriple.getOS());
  bool IsILP32 = STI.getTargetTriple().getEnvironment() == Triple::GNUILP32;
  return new ELFAArch64AsmBackend(T, TheTriple, OSABI, /*IsLittleEndian=*/false,
                                  IsILP32);
}
