// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -filetype=obj %s -o %t.n.o
// RUN: llvm-readobj -r --expand-relocs %t.n.o | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-msvc -filetype=obj %s -o %t.m.o
// RUN: llvm-readobj -r %t.m.o | FileCheck %s --check-prefix=MSVC \
// RUN:   --implicit-check-not=IMAGE_REL_LLVM

// On Windows Itanium and NT-POSIX the type of an absolute address in an
// instruction states the instruction, as that of a field relative to rip
// does, so that a linker that must run the instruction elsewhere, or have it
// read the address from a word, reads none of its bytes.

// MSVC: IMAGE_REL_AMD64_ADDR32 g

// An instruction that takes the address into a register, or compares or
// tests it against one, is ADDR32_REG, 0xE000: the register, 64 where it
// overwrites every flag, 128 where it writes the whole register, and 256
// times the bytes before the field. Its load form is a SiteForm.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (57922)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (57923)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (57729)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (58250)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (58246)
  cmpl $g, %edx
  testl $g, %ebx
  movl $g, %ecx
  movq $g, %r10
  leal g, %esi

// Its number says, with 64, that the instruction after it overwrites every
// flag.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (57793)
  movl $g, %ecx
  testl %eax, %eax

// Any other immediate is ADDR32_IMM, 0x8340: twice the bytes before the
// field, plus one where the instruction uses the stack pointer, as a push
// and a mov to it do.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_IMM (33603)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_IMM (33604)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_IMM (33603)
  pushq $g
  movl $g, (%rax)
  movl $g, %esp

// The displacement of a memory operand is ADDR32_INSN, 0x9800, whose number
// is a REL32_INSN's: a read of four bytes at the address alone is 3, one at
// an address that a register moves 15, and a store 0.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (39299)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (39183)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (39296)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (39331)
  movl g, %ecx
  movl g(%rbx), %ecx
  movl %ecx, g
  cmpl $5, g

// The mov of a 64-bit address to a register is ADDR64_REG, 0x8480: the
// register, and 64 where the instruction after it overwrites every flag.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR64_REG (33923)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR64_REG (33993)
  movabsq $g, %rbx
  movabsq $g, %r9
  testq %rax, %rax

// A word of data in code states nothing.
// CHECK:      Type: IMAGE_REL_AMD64_ADDR32 (2)
// CHECK:      Type: IMAGE_REL_AMD64_ADDR64 (1)
  .long g
  .quad g
