; REQUIRES: x86

;; The bounds of the loader's thread-local template, which the link defines
;; once LTO has generated code, are not reported undefined before it.

; RUN: llvm-as %s -o %t.bc
; RUN: llvm-mc -filetype=obj -triple=x86_64-windows-itanium \
; RUN:   %S/Inputs/fill-entry.s -o %t.fill.obj
; RUN: lld-link -dll -noentry %t.fill.obj %t.bc -export:bounds -out:%t.dll

target datalayout = "e-m:w-p270:32:32-p271:32:32-p272:64:64-i64:64-i128:128-f80:128-n8:16:32:64-S128"
target triple = "x86_64-unknown-windows-itanium"

@_tls_start = external global i8
@_tls_end = external global i8

define [2 x ptr] @bounds() {
  ret [2 x ptr] [ptr @_tls_start, ptr @_tls_end]
}
