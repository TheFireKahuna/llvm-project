# REQUIRES: aarch64

## A narrow branch whose range extension thunk, after its section, lies out
## of its reach as its target does has no way there, which is an error.

# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-msvc %s -o %t.obj
# RUN: not lld-link -machine:arm64 -dll -noentry -include:f %t.obj \
# RUN:   -out:%t.dll 2>&1 | FileCheck %s

# CHECK: error: {{.*}}.obj: .text+0x0: a branch to far is out of range, and so is a range extension thunk after the section
# CHECK-NOT: converged

  .text
  .globl f
f:
  tbz x0, #0, far
  .space 0x10000
  ret

  .section .text$b,"xr"
  .globl far
far:
  ret
