; RUN: llc -mtriple=aarch64-unknown-windows-itanium -O2 < %s | FileCheck %s

; An adrp whose register only the load after it reads, which then leaves it
; dead, states so, and the linker may make the two one literal load.

@d = dso_local global double 1.0
@w = dso_local global i32 1

define double @fp() {
; CHECK-LABEL: fp:
; CHECK:       .site_fact 15, 0
; CHECK-NEXT:  adrp x8, d
; CHECK-NEXT:  ldr d0, [x8, :lo12:d]
  %v = load double, ptr @d
  ret double %v
}

; The adrp's register stays live past the load here, so nothing is stated.
define i64 @live() {
; CHECK-LABEL: live:
; CHECK-NOT:   .site_fact 15
; CHECK:       adrp x8, w
; CHECK:       ret
  %v = load i32, ptr @w
  %e = zext i32 %v to i64
  %p = ptrtoint ptr @w to i64
  %s = add i64 %e, %p
  ret i64 %s
}
