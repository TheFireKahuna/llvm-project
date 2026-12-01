//===-- AArch64MCTargetDesc.h - AArch64 Target Descriptions -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file provides AArch64 specific target descriptions.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_AARCH64_MCTARGETDESC_AARCH64MCTARGETDESC_H
#define LLVM_LIB_TARGET_AARCH64_MCTARGETDESC_AARCH64MCTARGETDESC_H

#include "llvm/ADT/STLExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCInstrDesc.h"
#include "llvm/Support/DataTypes.h"

#include <memory>

namespace llvm {
class formatted_raw_ostream;
class MCAsmBackend;
class MCCodeEmitter;
class MCContext;
class MCInst;
class MCInstrInfo;
class MCInstPrinter;
class MCRegisterInfo;
class MCObjectTargetWriter;
class MCStreamer;
class MCSubtargetInfo;
class MCTargetOptions;
class MCTargetStreamer;
class Target;
class Triple;

MCCodeEmitter *createAArch64MCCodeEmitter(const MCInstrInfo &MCII,
                                          MCContext &Ctx);
MCAsmBackend *createAArch64leAsmBackend(const Target &T,
                                        const MCSubtargetInfo &STI,
                                        const MCRegisterInfo &MRI,
                                        const MCTargetOptions &Options);
MCAsmBackend *createAArch64beAsmBackend(const Target &T,
                                        const MCSubtargetInfo &STI,
                                        const MCRegisterInfo &MRI,
                                        const MCTargetOptions &Options);

std::unique_ptr<MCObjectTargetWriter>
createAArch64ELFObjectWriter(uint8_t OSABI, bool IsILP32);

std::unique_ptr<MCObjectTargetWriter>
createAArch64MachObjectWriter(uint32_t CPUType, uint32_t CPUSubtype,
                              bool IsILP32);

std::unique_ptr<MCObjectTargetWriter>
createAArch64WinCOFFObjectWriter(const Triple &TheTriple);

MCTargetStreamer *createAArch64AsmTargetStreamer(MCStreamer &S,
                                                 formatted_raw_ostream &OS,
                                                 MCInstPrinter *InstPrint);

namespace AArch64_MC {
void initLLVMToCVRegMapping(MCRegisterInfo *MRI);
bool isHForm(const MCInst &MI, const MCInstrInfo *MCII);
bool isQForm(const MCInst &MI, const MCInstrInfo *MCII);
bool isFpOrNEON(const MCInst &MI, const MCInstrInfo *MCII);
} // namespace AArch64_MC

namespace AArch64 {
enum OperandType {
  OPERAND_IMPLICIT_IMM_0 = MCOI::OPERAND_FIRST_TARGET,
  OPERAND_SHIFT_MSL,
  OPERAND_SHIFTED_REGISTER,
  OPERAND_SHIFTED_IMMEDIATE,
  OPERAND_IMM_UINT1,
  OPERAND_IMM_UINT4plus1,
  OPERAND_IMM_UINT5,
  OPERAND_IMM_UINT8,
};

// MCInst flags: a b that no Windows unwind frame covers; an instruction of a
// site whose own relocation states it whole; and from bit 2, of a b that the
// branch directly before it jumps over, the two being one branch, that
// branch's JUMP number, which no conditional's is 0.
enum : unsigned { TailBranchFlag = 1, InSiteFlag = 2, JumpOverShift = 2 };
} // namespace AArch64

} // namespace llvm

// Defines symbolic names for AArch64 registers.  This defines a mapping from
// register name to register number.
//
#define GET_REGINFO_ENUM
#include "AArch64GenRegisterInfo.inc"

// Defines symbolic names for the AArch64 instructions.
//
#define GET_INSTRINFO_ENUM
#define GET_INSTRINFO_MC_HELPER_DECLS
#include "AArch64GenInstrInfo.inc"

#define GET_SUBTARGETINFO_ENUM
#include "AArch64GenSubtargetInfo.inc"

namespace llvm {
namespace AArch64_MC {
/// How \p I, an MCInst or a MachineInstr, reads a register holding a pointer
/// in a form an object for Windows Itanium or NT-POSIX states as a fused
/// site, with the operand that reads it in \p RegOp. That no other operand
/// reads the register is the caller's to check.
template <class InstT>
COFF::FusedUse getFusedUse(const InstT &I, unsigned &RegOp) {
  using namespace AArch64;
  // Loads and stores at the register plus a number, or plus an unextended,
  // unshifted register.
  static constexpr unsigned Imm[] = {
      LDRBBui, LDRHHui, LDRWui, LDRXui, LDRSBWui, LDRSBXui, LDRSHWui, LDRSHXui,
      LDRSWui, LDRBui,  LDRHui, LDRSui, LDRDui,   LDRQui,   STRBBui,  STRHHui,
      STRWui,  STRXui,  STRBui, STRHui, STRSui,   STRDui,   STRQui};
  static constexpr unsigned Pair[] = {LDPWi, LDPXi, LDPSWi, LDPSi, LDPDi, LDPQi,
                                      STPWi, STPXi, STPSi,  STPDi, STPQi};
  static constexpr unsigned Reg[] = {
      LDRBBroX,  LDRHHroX,  LDRWroX,  LDRXroX,  LDRSBWroX, LDRSBXroX,
      LDRSHWroX, LDRSHXroX, LDRSWroX, LDRBroX,  LDRHroX,   LDRSroX,
      LDRDroX,   LDRQroX,   STRBBroX, STRHHroX, STRWroX,   STRXroX,
      STRBroX,   STRHroX,   STRSroX,  STRDroX,  STRQroX};
  unsigned Opcode = I.getOpcode();
  RegOp = is_contained(Pair, Opcode) ? 2 : 1;
  if (is_contained(Imm, Opcode) || is_contained(Pair, Opcode))
    return I.getOperand(RegOp + 1).isImm() ? COFF::FusedUse::Access
                                           : COFF::FusedUse::None;
  if (is_contained(Reg, Opcode))
    return !I.getOperand(3).getImm() && !I.getOperand(4).getImm()
               ? COFF::FusedUse::Index
               : COFF::FusedUse::None;
  switch (Opcode) {
  case ORRXrs:
    RegOp = 2;
    return I.getOperand(1).getReg() == XZR && !I.getOperand(3).getImm()
               ? COFF::FusedUse::Copy
               : COFF::FusedUse::None;
  case ADDXri:
    return I.getOperand(2).isImm() && !I.getOperand(3).getImm()
               ? COFF::FusedUse::Add
               : COFF::FusedUse::None;
  // The sum of two registers, unshifted.
  case ADDXrr:
    return COFF::FusedUse::Index;
  case ADDXrs:
    return !I.getOperand(3).getImm() ? COFF::FusedUse::Index
                                     : COFF::FusedUse::None;
  }
  RegOp = 0;
  switch (Opcode) {
  case CBZX:
  case CBNZX:
    return COFF::FusedUse::Test;
  case BLR:
    return COFF::FusedUse::Call;
  case BR:
  case TCRETURNri:
  case TCRETURNrix16x17:
  case TCRETURNrix17:
  case TCRETURNrinotx16:
    return COFF::FusedUse::Jump;
  default:
    return COFF::FusedUse::None;
  }
}
} // namespace AArch64_MC
} // namespace llvm

#endif
