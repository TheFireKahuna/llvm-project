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
// tests it against one, is ADDR32_REG, 0xE000: the register, plus 128 times
// a code of the operation and its encoding. A mov to 32 bits in its short
// form is 11, a mov that sign-extends to 64 bits 10, a cmp 7, a test 8, and
// the lea of the address alone 21.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (58242)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (58371)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (58753)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (58634)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (60038)
  cmpl $g, %edx
  testl $g, %ebx
  movl $g, %ecx
  movq $g, %r10
  leal g, %esi

// Its number says, with 64, that the instruction after it overwrites every
// flag.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (58817)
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
