//===-- X86FixupKinds.h - X86 Specific Fixup Entries ------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_LIB_TARGET_X86_MCTARGETDESC_X86FIXUPKINDS_H
#define LLVM_LIB_TARGET_X86_MCTARGETDESC_X86FIXUPKINDS_H

#include "llvm/MC/MCFixup.h"

namespace llvm {
namespace X86 {
enum Fixups {
  reloc_riprel_4byte = FirstTargetFixupKind, // 32-bit rip-relative
  reloc_riprel_4byte_movq_load,              // 32-bit rip-relative in movq
  reloc_riprel_4byte_movq_load_rex2,         // 32-bit rip-relative in movq
                                             // with rex2 prefix
  reloc_riprel_4byte_relax,                  // 32-bit rip-relative in relaxable
                                             // instruction
  reloc_riprel_4byte_relax_rex,              // 32-bit rip-relative in relaxable
                                             // instruction with rex prefix
  reloc_riprel_4byte_relax_rex2,             // 32-bit rip-relative in relaxable
                                             // instruction with rex2 prefix
  reloc_riprel_4byte_relax_evex,             // 32-bit rip-relative in relaxable
                                             // instruction of APX NDD/NF with
                                             // EVEX prefix
  reloc_signed_4byte,                        // 32-bit signed. Unlike FK_Data_4
                                             // this will be sign extended at
                                             // runtime.
  reloc_signed_4byte_relax,                  // like reloc_signed_4byte, but
                                             // in a relaxable instruction.
  reloc_global_offset_table,                 // 32-bit, relative to the start
                                             // of the instruction. Used only
                                             // for _GLOBAL_OFFSET_TABLE_.
  reloc_branch_4byte_pcrel,                  // 32-bit PC relative branch.
  reloc_riprel_4byte_imm1,                   // 32-bit rip-relative followed
  reloc_riprel_4byte_imm2,                   // by a 1, 2 or 4-byte immediate,
  reloc_riprel_4byte_imm4,                   // on COFF
  // On Windows Itanium and NT-POSIX, whose relocation types state the form of
  // the instruction:
  reloc_riprel_4byte_call,   // call *sym(%rip), after any prefixes
  reloc_riprel_4byte_test,   // cmpq $0, sym@FUSED(%rip)
  reloc_tail_4byte_pcrel,    // 32-bit jmp that no unwind frame covers
  // Marker
  LastTargetFixupKind,
  NumTargetFixupKinds = LastTargetFixupKind - FirstTargetFixupKind,

  // The kinds from here on are each a run: the kind plus what the number of
  // the relocation type it becomes states of the instruction.
  // jmp *sym(%rip), and one that may be deleted, each after up to three
  // prefix bytes that a direct jump may drop: the kind plus their count.
  reloc_riprel_4byte_jump = LastTargetFixupKind,
  reloc_riprel_4byte_tail = reloc_riprel_4byte_jump + 4,
  // lea sym+k(%rip), r64, mov sym(%rip), r64 and mov sym+k(%rip), r64: the
  // kind plus the register's encoding, 32 behind REX2 and, for the two that
  // hold an offset, 64 where the instruction after overwrites every flag.
  reloc_riprel_4byte_lea = reloc_riprel_4byte_tail + 4,
  reloc_riprel_4byte_load = reloc_riprel_4byte_lea + 128,
  reloc_riprel_4byte_load_off = reloc_riprel_4byte_load + 64,
  // add sym(%rip), r64 behind REX, with nothing before it: the kind plus the
  // register's encoding.
  reloc_riprel_4byte_add = reloc_riprel_4byte_load_off + 128,
  // call, jmp or jcc with a 32-bit field, the jmp or jcc that the assembler
  // relaxed to 32 bits and the one it left at 8: the kind plus 0 for jmp, 1
  // plus the condition for jcc and 17 for call.
  reloc_branch_4byte_op = reloc_riprel_4byte_add + 16,
  reloc_jump_4byte_pcrel = reloc_branch_4byte_op + 32,
  reloc_jump_1byte_pcrel = reloc_jump_4byte_pcrel + 32,
  // Any other field relative to rip: this kind plus the number of its
  // IMAGE_REL_LLVM_REL32_INSN less the first.
  reloc_riprel_4byte_insn = reloc_jump_1byte_pcrel + 32,
  // lea sym+k(%rip), r16 or r32: the kind plus what a 64-bit lea's states,
  // and 128 for r16.
  reloc_riprel_4byte_narrow = reloc_riprel_4byte_insn + 2048,
  // A 32-bit absolute address in an instruction, each kind plus the number
  // of its relocation type less the first: the displacement of a memory
  // operand (IMAGE_REL_LLVM_ADDR32_INSN), an immediate
  // (IMAGE_REL_LLVM_ADDR32_IMM), and the immediate or displacement of an
  // instruction that only takes the address into a register or against one
  // (IMAGE_REL_LLVM_ADDR32_REG).
  reloc_abs_4byte_insn = reloc_riprel_4byte_narrow + 256,
  reloc_abs_4byte_imm = reloc_abs_4byte_insn + 2048,
  reloc_abs_4byte_reg = reloc_abs_4byte_imm + 32,
  // movabs $sym, r64: the kind plus what a 64-bit lea's states.
  reloc_abs_8byte_reg = reloc_abs_4byte_reg + 4096,
  LastSiteFixupKind = reloc_abs_8byte_reg + 128
};
inline bool isSiteFixupKind(MCFixupKind Kind) {
  return Kind >= LastTargetFixupKind && Kind < LastSiteFixupKind;
}
inline bool isRipRelInsn(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_insn && Kind < reloc_riprel_4byte_narrow;
}
inline bool isRipRelNarrow(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_narrow && Kind < reloc_abs_4byte_insn;
}
inline bool isAbsInsn(MCFixupKind Kind) {
  return Kind >= reloc_abs_4byte_insn && Kind < reloc_abs_4byte_imm;
}
inline bool isAbsImm(MCFixupKind Kind) {
  return Kind >= reloc_abs_4byte_imm && Kind < reloc_abs_4byte_reg;
}
inline bool isAbsReg(MCFixupKind Kind) {
  return Kind >= reloc_abs_4byte_reg && Kind < reloc_abs_8byte_reg;
}
inline bool isAbs8Reg(MCFixupKind Kind) {
  return Kind >= reloc_abs_8byte_reg && Kind < LastSiteFixupKind;
}
inline bool isRipRelJump(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_jump && Kind < reloc_riprel_4byte_lea;
}
inline bool isRipRelTail(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_tail && Kind < reloc_riprel_4byte_lea;
}
inline bool isRipRelLea(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_lea && Kind < reloc_riprel_4byte_load;
}
inline bool isRipRelLoad(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_load && Kind < reloc_riprel_4byte_load_off;
}
inline bool isRipRelLoadOff(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_load_off && Kind < reloc_riprel_4byte_add;
}
inline bool isRipRelAdd(MCFixupKind Kind) {
  return Kind >= reloc_riprel_4byte_add && Kind < reloc_branch_4byte_op;
}
inline bool isBranchOp(MCFixupKind Kind) {
  return Kind >= reloc_branch_4byte_op && Kind < reloc_jump_4byte_pcrel;
}
inline bool isJump4Byte(MCFixupKind Kind) {
  return Kind >= reloc_jump_4byte_pcrel && Kind < reloc_jump_1byte_pcrel;
}
inline bool isJump1Byte(MCFixupKind Kind) {
  return Kind >= reloc_jump_1byte_pcrel && Kind < reloc_riprel_4byte_insn;
}
}
}

#endif
