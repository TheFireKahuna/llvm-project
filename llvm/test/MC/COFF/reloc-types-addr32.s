// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: llvm-readobj --coff-link-records %t.o \
// RUN:   | FileCheck %s --check-prefix=FORMS
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -filetype=obj %s -o %t.n.o
// RUN: llvm-readobj -r --expand-relocs %t.n.o | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-msvc -filetype=obj %s -o %t.m.o
// RUN: llvm-readobj -r %t.m.o | FileCheck %s --check-prefix=MSVC \
// RUN:   --implicit-check-not=IMAGE_REL_LLVM

// On Windows Itanium and NT-POSIX the type of an absolute address in an
// instruction states the instruction, as that of a field relative to rip
// does, so that a linker that must run the instruction elsewhere, or have it
// read the address from a word, reads none of its bytes. What is dead at an
// instruction is what assembly states with .site_fact 17 before it: the
// registers by their encoding's bit, and the flags by bit 16.

// MSVC: IMAGE_REL_AMD64_ADDR32 g

// An instruction that takes the address into a register, or compares or
// tests it against one, is ADDR32_REG, 0xA000: the register, 64 where the
// flags are dead at it, 128 where it writes the whole register, and 256
// times the bytes before the field. Its load form is a SiteForm. The
// assembler infers nothing of the flags.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (41538)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (41539)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (41345)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (41866)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (41862)
  .site_fact 17, 0x10000
  cmpl $g, %edx
  .site_fact 17, 0x10000
  testl $g, %ebx
  movl $g, %ecx
  movq $g, %r10
  leal g, %esi
  retq

// Its number says, with 64, that assembly states the flags dead at it.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (41409)
  .site_fact 17, 0x10000
  movl $g, %ecx
  testl %eax, %eax

// A push of the address is ADDR32_PUSH, whose form pushes the word. Any
// other immediate is ADDR32_IMM, 0x80E0: twice the bytes before the field,
// plus one where the instruction uses the stack pointer, as a mov to it
// does.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_PUSH (32870)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_IMM (32996)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_IMM (32995)
  pushq $g
  movl $g, (%rax)
  movl $g, %esp

// The displacement of a memory operand is ADDR32_INSN, 0x9000, whose number
// is a REL32_INSN's: a read of four bytes at the address alone is 3, one at
// an address that a register moves 15, and a store 0. Its form loads the
// word into the first register that assembly states dead at it, the
// instruction's own here, and adds that to the operand.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (37251)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (37135)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (37248)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_INSN (37283)
  .site_fact 17, 0x2
  movl g, %ecx
  .site_fact 17, 0x2
  movl g(%rbx), %ecx
  .site_fact 17, 0x8
  movl %ecx, g
  .site_fact 17, 0x8
  cmpl $5, g

// The mov of a 64-bit address to a register is ADDR64_REG, 0x80A0, plus 2
// where the flags are dead at it; the register is its opcode's.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR64_REG (32930)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR64_REG (32930)
  .site_fact 17, 0x10000
  movabsq $g, %rbx
  .site_fact 17, 0x10000
  movabsq $g, %r9
  testq %rax, %rax

// A word of data in code states nothing.
// CHECK:      Type: IMAGE_REL_AMD64_ADDR32 (2)
// CHECK:      Type: IMAGE_REL_AMD64_ADDR64 (1)
  .long g
  .quad g

// The mov of al, ax, eax or rax from or to a 64-bit address is
// ADDR64_MOFFS, 0x80C0: 1 for a store, twice the width's log2, and 8 where
// the flags are dead. Where no register is free, it has no form; the stack
// pointer, which moves, is none.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR64_MOFFS (32972)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR64_MOFFS (32960)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR64_MOFFS (32967)
  .site_fact 17, 0x10001
  movabsl g, %eax
  testl %eax, %eax
  .site_fact 17, 0x4
  movabsb g, %al
  movl $0, %edx
  retq
  .site_fact 17, 0x10
  movabsq %rax, g
  retq

// In an image limited to the low 2 GB, a 64-bit operation on the address,
// and a lea of it of 16 bits, are ADDR32_REG too.
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (41793)
// CHECK:      Type: IMAGE_REL_LLVM_ADDR32_REG (42048)
  .site_fact 17, 0x10000
  addq $g, %rcx
  .site_fact 17, 0x10000
  leaw g, %ax
  testl %ecx, %ecx

// The forms, in the order of their first use: a 64-bit mov's load and lea,
// and through a free register the load of the word, a REL32 that the linker
// applies against it, then the instruction through that register.
// FORMS:      Kind: SiteForms
// FORMS-NEXT: 3b 15 word(0)
// FORMS-NEXT: 85 1d word(0)
// FORMS-NEXT: 8b 0d word(0)
// FORMS-NEXT: 4c 63 15 word(0)
// FORMS-NEXT: 8b 35 word(0)
// FORMS-NEXT: ff 35 word(0)
// FORMS-NEXT: insn(0x0004) 48 8b 0d 00 00 00 00 8b 09
// FORMS-NEXT: insn(0x0004) 48 8b 0d 00 00 00 00 8b 0c 0b
// FORMS-NEXT: 48 8b 1d word(0)
// FORMS-NEXT: 48 8d 1d pc(0)
// FORMS-NEXT: insn(0x0004) 48 8b 1d 00 00 00 00 89 0b
// FORMS-NEXT: insn(0x0004) 48 8b 1d 00 00 00 00 83 3b tail 1
// FORMS-NEXT: 4c 8b 0d word(0)
// FORMS-NEXT: 4c 8d 0d pc(0)
// FORMS-NEXT: insn(0x0004) 48 8b 05 00 00 00 00 8b 00
// FORMS-NEXT: insn(0x0004) 48 8b 15 00 00 00 00 8a 02
// FORMS-NEXT: 48 03 0d word(0)
// FORMS-NEXT: 66 8b 05 word(0)
