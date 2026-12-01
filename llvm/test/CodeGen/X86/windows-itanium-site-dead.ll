; RUN: llc -mtriple=x86_64-unknown-windows-itanium %s -o - | FileCheck %s
; RUN: llc -mtriple=x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
; RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s --check-prefix=OBJ
; RUN: llc -mtriple=x86_64-pc-windows-msvc %s -o - | FileCheck %s \
; RUN:   --check-prefix=MSVC --implicit-check-not=.site_fact

;; The compiler states what is dead at an instruction that names a symbol,
;; from the function's liveness: at the lea of a function's address, a site,
;; the flags, which no instruction reads before the call writes them, and the
;; registers the call clobbers that nothing reads first. The lea's type then
;; says the flags are dead: LEA is 0x808C, plus 2 where they are.

; CHECK-LABEL: f:
; CHECK:       .site_fact 17, {{[0-9]+}}
; CHECK-NEXT:  leaq g(%rip), %rax

; OBJ:      Type: IMAGE_REL_LLVM_LEA (32910)
; OBJ-NEXT: Symbol: g

; MSVC-LABEL: f:
; MSVC:       leaq g(%rip), %rax

declare void @g()
declare void @h()

define void @f(ptr %p) {
  store ptr @g, ptr %p
  call void @h()
  ret void
}
