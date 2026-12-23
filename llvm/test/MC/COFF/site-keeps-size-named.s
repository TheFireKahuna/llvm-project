// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --coff-link-records %t.o | FileCheck %s

// A site inside which a symbol or a relocation's target names a point keeps
// its size, so that the point names the bytes it named: its relocation states
// fact 19. A point at a site's start, or one that a branch names by its
// target, leaves the site as the linker may resize it.

// CHECK:      Section ({{[0-9]+}}) .text$a {
// CHECK-NEXT:   0x2 IMAGE_REL_LLVM_MEM_CALL __imp_f
// CHECK-NEXT:   0x7 IMAGE_REL_LLVM_JUMP
// CHECK:      Section ({{[0-9]+}}) .text$b {
// CHECK-NEXT:   0x2 IMAGE_REL_LLVM_MEM_CALL __imp_f
// CHECK:      Section ({{[0-9]+}}) .text$c {
// CHECK-NEXT:   0x1 IMAGE_REL_LLVM_JUMP
// CHECK-NEXT:   0x{{[0-9A-F]+}} IMAGE_REL_LLVM_MEM_CALL __imp_f

// CHECK:      Kind: SiteFacts
// CHECK:      SiteFact {
// CHECK-NEXT:   Section: .text$a ({{[0-9]+}})
// CHECK-NEXT:   Relocation: 1
// CHECK-NEXT:   Fact: 19
// CHECK-NEXT:   Value: 0
// CHECK-NEXT: }
// CHECK:      SiteFact {
// CHECK-NEXT:   Section: .text$b ({{[0-9]+}})
// CHECK-NEXT:   Relocation: 0
// CHECK-NEXT:   Fact: 19
// CHECK-NEXT:   Value: 0
// CHECK-NEXT: }
// CHECK:      SiteFact {
// CHECK-NEXT:   Section: .text$c ({{[0-9]+}})
// CHECK-NEXT:   Relocation: 0
// CHECK-NEXT:   Fact: 19
// CHECK-NEXT:   Value: 0
// CHECK-NEXT: }
// CHECK-NOT:  Section: .text$d

// A label on a jump's displacement, as code that patches the jump names it.
  .section .text$a,"xr"
a:
  callq *__imp_f(%rip)
1:
  jmp g
  .set a_disp, 1b + 1
  retq

// A label on the displacement of a call through a pointer.
  .section .text$b,"xr"
b:
  callq *__imp_f(%rip)
  .set b_disp, b + 2
  retq

// A word that names a point inside a jump.
  .section .text$c,"xr"
c:
  jmp g
  callq *__imp_f(%rip)
  retq
  .section .rdata$c,"dr"
  .quad c + 1

// Labels at the sites' starts and ends, and a branch back to the function's
// start, name no point inside a site.
  .section .text$d,"xr"
d:
  callq *__imp_f(%rip)
2:
  jmp d
  callq *__imp_f(%rip)
  jmp 2b
.Ld_end:
  retq
