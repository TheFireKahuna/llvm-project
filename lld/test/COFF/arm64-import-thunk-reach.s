# REQUIRES: aarch64

## In an image of typed objects an ARM64 import thunk reads its pointer with
## one ldr (literal) where the pointer is within 1 MB, and with an adrp and
## an ldr where the layout puts it further. A delay-loaded function's thunk
## reads its slot alike, and its load thunk states its index.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: lld-link -machine:arm64 -def:imp.def -out:imp.lib
# RUN: lld-link -machine:arm64 -def:dly.def -out:dly.lib
# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-itanium main.s -o main.obj
# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-itanium far.s -o far.obj
# DEFINE: %{link} = lld-link -dll -noentry -include:main imp.lib dly.lib \
# DEFINE:   main.obj -delayload:dly.dll
# RUN: %{link} -out:near.dll
# RUN: llvm-objdump -d --no-show-raw-insn near.dll | FileCheck --check-prefix=NEAR %s
# RUN: %{link} far.obj -out:far.dll
# RUN: llvm-objdump -d --no-show-raw-insn far.dll | FileCheck --check-prefix=FAR %s

# NEAR:      ldr x16, 0x{{[0-9a-f]+}}
# NEAR-NEXT: br x16
# NEAR-NEXT: ldr x16, 0x{{[0-9a-f]+}}
# NEAR-NEXT: br x16
# NEAR-NEXT: mov w17, #0x0

## f's entry stays near, before the 1 MB that pushes .data away.
# FAR:      ldr x16, 0x{{[0-9a-f]+}}
# FAR-NEXT: br x16
# FAR-NEXT: adrp x16, 0x{{[0-9a-f]+}}
# FAR-NEXT: ldr x16, [x16, #0x{{[0-9a-f]+}}]
# FAR-NEXT: br x16
# FAR-NEXT: mov w17, #0x0

#--- imp.def
LIBRARY imp.dll
EXPORTS
  f

#--- dly.def
LIBRARY dly.dll
EXPORTS
  g

#--- main.s
  .globl main
main:
  bl f
  bl g
  ret

  .globl __delayLoadHelper2
__delayLoadHelper2:
  ret

#--- far.s
  .section .rdata,"dr"
  .fill 0x100000, 1, 0
