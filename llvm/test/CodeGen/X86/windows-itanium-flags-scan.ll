; RUN: llc -mtriple=x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
; RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s

;; The assembler states the flags dead at the lea of a function's address,
;; a site, where a call the compiler emitted follows it: by the calling
;; convention no flag lives across one. A call written by hand proves
;; nothing (MC/COFF/flags-scan.s). LEA is 0x8200, plus 64 and the register.

; CHECK:      Type: IMAGE_REL_LLVM_LEA (333{{[4-7][0-9]}})
; CHECK-NEXT: Symbol: g

declare void @g()
declare void @h()

define void @f(ptr %p) {
  store ptr @g, ptr %p
  call void @h()
  ret void
}
