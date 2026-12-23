;; Bitcode lists, besides the symbol X$tp of a function passed its thread
;; pointer, the plain entry X that code generation makes: with the function's
;; visibility, weakness and COMDAT, and for a weak external that names its
;; alternate, falling back to the alternate's plain entry. A local function
;; has no symbol to list.

; RUN: opt -mtriple=x86_64-unknown-windows-itanium %s -o %t.bc
; RUN: llvm-lto2 dump-symtab %t.bc | FileCheck %s

; CHECK:      {{^D--W.*}} f$tp{{$}}
; CHECK-NEXT: comdat any f$tp{{$}}
; CHECK:      {{^D---.*}} g$tp{{$}}
; CHECK:      {{^DU-W.*}} w$tp{{$}}
; CHECK-NEXT: fallback t$tp{{$}}
; CHECK:      {{^D--W.*}} f{{$}}
; CHECK-NEXT: comdat any f$tp{{$}}
; CHECK:      {{^D---.*}} g{{$}}
; CHECK:      {{^DU-W.*}} w{{$}}
; CHECK-NEXT: fallback t{{$}}
; CHECK-NOT:  h

$f = comdat any

define linkonce_odr void @f() comdat "thread-pointer-argument" {
  ret void
}

define void @g() "thread-pointer-argument" {
  call void @h()
  call void @w()
  ret void
}

declare extern_weak void @w() "thread-pointer-argument" "weak-alternate"="t"

define internal void @h() "thread-pointer-argument" {
  ret void
}
