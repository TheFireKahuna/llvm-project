// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --sections --section-data %t.o | FileCheck %s

// A load of a pointer the linker binds, behind bytes that may prefix it,
// states no form: its relocation is a plain REL32, whose field holds its
// addend alone and no statement of the instruction after it.
// CHECK: Name: .text
// CHECK: SectionData (
// CHECK-NEXT: 0000: 90488B05 00000000 4885C0
// CHECK: 0x4 IMAGE_REL_AMD64_REL32 __imp_x
  .byte 0x90
  movq __imp_x(%rip), %rax
  testq %rax, %rax
