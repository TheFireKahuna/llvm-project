// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s

// On Windows Itanium and NT-POSIX a site states the flags dead at its
// instruction where assembly states them so, with .site_fact 17 before it,
// whose bit 16 is the flags. The assembler proves nothing itself, whatever
// the instructions after the site do. A lea of g into rax is LEA, 0x808C,
// plus 2 where the flags are dead at it.

// CHECK:      Type: IMAGE_REL_LLVM_LEA (32910)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32908)
  .site_fact 17, 0x10000
  leaq g(%rip), %rax
  leaq g(%rip), %rax
  testq %rax, %rax
  retq

// The fact is the next instruction's alone, and one that states registers
// alone states no flags.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32908)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32908)
  .site_fact 17, 0x10000
  movl %ecx, %edx
  leaq g(%rip), %rax
  .site_fact 17, 0xffff
  leaq g(%rip), %rax
  retq
