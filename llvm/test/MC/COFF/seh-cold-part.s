// REQUIRES: x86-registered-target
// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj --sections --symbols %t.o | FileCheck %s

// A function's cold part, in a section associative to the function's, has
// its own unwind info, associative to the part's section.

// CHECK:      Number: [[SPLIT:[0-9]+]]
// CHECK-NEXT: Name: .text$split
// CHECK:      Name: .pdata
// CHECK:      AuxSectionDef {
// CHECK:        Number: [[SPLIT]]
// CHECK-NEXT:   Selection: Associative

  .section .text$f,"xr",one_only,f
  .globl f
f:
  retq

  .section .text$split,"xr",associative,f
f.cold:
  .seh_proc f.cold
  .seh_endprologue
  retq
  .seh_endproc
