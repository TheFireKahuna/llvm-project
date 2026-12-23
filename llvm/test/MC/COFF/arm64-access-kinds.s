// REQUIRES: aarch64-registered-target
// RUN: llvm-mc -triple aarch64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s

// An ARM64 fused access states in its number, less 0xC000, how it holds its
// offset: 0 a scaled one, 1 to 3 ldr Wt, ldr Xt and ldrsw, 4 an ldp or stp,
// 5 to 7 ldr St, Dt and Qt, the loads with a literal form; plus 8 directly
// after the fused read of the pointer into the register it reads.

// CHECK:      Type: IMAGE_REL_LLVM_FUSED_READ
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49166)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49153)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49154)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49155)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49156)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49157)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49159)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49152)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (49152)

  adrp x8, __imp_v
  ldr x8, [x8, :fused_lo12:__imp_v]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  ldr d1, [x8, #8]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  ldr w0, [x8, #4]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  ldr x0, [x8, #8]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  ldrsw x0, [x8, #4]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  stp x1, x2, [x8, #16]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  ldr s0, [x8, #4]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  ldr q0, [x8, #16]
// A store of a floating-point register, and a load of a byte of one, have
// no literal form.
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  str d0, [x8, #8]
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  ldr b0, [x8, #1]
