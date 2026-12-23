# REQUIRES: aarch64

## A site in a section that keeps its size takes the first of its forms that
## reaches, its spare bytes no-operations before it: an adrp and its add are
## one adr where it reaches, and stay both where it does not.

# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-itanium %s -o %t.obj
# RUN: lld-link -machine:arm64 -dll -noentry -export:f %t.obj -out:%t.dll
# RUN: llvm-objdump -d --no-show-raw-insn %t.dll | FileCheck --check-prefix=NEAR %s
# RUN: lld-link -machine:arm64 -dll -noentry -export:f -align:0x200000 %t.obj \
# RUN:   -out:%t.far.dll
# RUN: llvm-objdump -d --no-show-raw-insn %t.far.dll | FileCheck --check-prefix=FAR %s

# NEAR:      <f>:
# NEAR-NEXT: nop
# NEAR-NEXT: adr x0, 0x{{[0-9a-f]+}}
# NEAR-NEXT: ret

# FAR:      <f>:
# FAR-NEXT: adrp x0, 0x{{[0-9a-f]+}}
# FAR-NEXT: add x0, x0, #0x0
# FAR-NEXT: ret

  .text
  .globl f
f:
  adrp x0, d
  add x0, x0, :lo12:d
  ret
## An .org keeps the section's size.
  .org . + 4

  .data
  .globl d
d:
  .quad 1
