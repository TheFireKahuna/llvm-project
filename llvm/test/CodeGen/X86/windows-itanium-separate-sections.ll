; RUN: llc -mtriple=x86_64-unknown-windows-itanium < %s | FileCheck %s
; RUN: llc -mtriple=x86_64-pc-windows-ntposix < %s | FileCheck %s
; RUN: llc -mtriple=x86_64-unknown-windows-itanium -function-sections=0 \
; RUN:   -data-sections=0 < %s | FileCheck %s
; RUN: %if aarch64-registered-target %{ llc -mtriple=aarch64-unknown-windows-itanium < %s | FileCheck %s %}
; RUN: %if aarch64-registered-target %{ llc -mtriple=aarch64-pc-windows-ntposix -function-sections=0 -data-sections=0 < %s | FileCheck %s %}
; RUN: llc -mtriple=x86_64-scei-windows-itanium < %s | FileCheck %s --check-prefix=SCEI

; Windows Itanium and NT-POSIX put each function and each global in a section
; of its own, whatever the options say, since the linker takes an entity's
; extent from its section.

@a = global i32 1
@b = global i32 2

define void @f() {
  ret void
}

define void @g() {
  ret void
}

; CHECK: .section .text,"xr",one_only,f
; CHECK: f:
; CHECK: .section .text,"xr",one_only,g
; CHECK: g:
; CHECK: .section .data,"dw",one_only,a
; CHECK: a:
; CHECK: .section .data,"dw",one_only,b
; CHECK: b:
; SCEI:      .text
; SCEI-NOT:  .section
; SCEI:      g:
; SCEI:      .data
; SCEI-NOT:  .section
; SCEI:      b:
