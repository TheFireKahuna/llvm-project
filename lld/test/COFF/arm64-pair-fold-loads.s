# REQUIRES: aarch64

## An adrp and the load after it of what it names are one literal load where
## the load writes the adrp's register or the compiler states that the load
## alone reads it (site fact 15): a load of a floating-point register too,
## and of a general register other than the adrp's. Without either the two
## stay.

# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-itanium %s -o %t.obj
# RUN: llvm-readobj -r --expand-relocs %t.obj | FileCheck --check-prefix=OBJ %s
# RUN: lld-link -machine:arm64 -dll -noentry -export:f %t.obj -out:%t.dll
# RUN: llvm-objdump -d --no-show-raw-insn %t.dll | FileCheck %s

# OBJ:      Type: IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD (32934)
# OBJ:      Type: IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD (32935)
# OBJ:      Type: IMAGE_REL_LLVM_PAGEBASE_REL21_FOLD (32929)
# OBJ:      Type: IMAGE_REL_ARM64_PAGEBASE_REL21
# OBJ-NEXT: Symbol: d
# OBJ:      Type: IMAGE_REL_ARM64_PAGEOFFSET_12L

# CHECK:      <f>:
# CHECK-NEXT: nop
# CHECK-NEXT: ldr d0, 0x{{[0-9a-f]+}}
# CHECK-NEXT: nop
# CHECK-NEXT: ldr q1, 0x{{[0-9a-f]+}}
# CHECK-NEXT: nop
# CHECK-NEXT: ldr w2, 0x{{[0-9a-f]+}}
# CHECK-NEXT: adrp x8, 0x{{[0-9a-f]+}}
# CHECK-NEXT: ldr s3, [x8]
# CHECK-NEXT: ret

  .text
  .globl f
f:
  .site_fact 15, 0
  adrp x8, d
  ldr d0, [x8, :lo12:d]
  .site_fact 15, 0
  adrp x9, q
  ldr q1, [x9, :lo12:q]
  .site_fact 15, 0
  adrp x10, d
  ldr w2, [x10, :lo12:d]
  adrp x8, d
  ldr s3, [x8, :lo12:d]
  ret
## An .org keeps the section's size.
  .org . + 4

  .data
  .p2align 4
  .globl d
d:
  .quad 1
  .p2align 4
q:
  .quad 1, 2
