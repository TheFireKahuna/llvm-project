// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: llvm-readobj --coff-link-records %t.o | FileCheck %s --check-prefix=HEADS
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -filetype=obj %s -o %t.n.o
// RUN: llvm-readobj -r --expand-relocs %t.n.o | FileCheck %s

// On Windows Itanium and NT-POSIX the marker of a fused access is one of
// 8192 numbers from 0xA000: the instruction's length, plus 16 times the entry
// of the object's SiteForms group that is its direct form, the emitter's
// encoding of the access relative to rip, so that a linker rewrites it
// without decoding it.

// mov 4(%rax), %ecx: 8b 0d, entry 0.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_READ
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (40963)
// The same with an immediate after the displacement: 83 3d, entry 1.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (40980)
// Through the register's low half: 67 8b 0d, entry 2.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (40996)
// mov (%r9), %edx: the REX byte that only named the base goes, entry 3.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (41011)
// mov 8(%r9), %rdx: REX stays for its W bit, entry 4.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (41028)
// vmovsd (%r9), %xmm0: three VEX bytes become two, entry 5.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (41045)

// Each entry is the bytes up to the 32-bit field, the field relative to rip
// with the displacement it adds, and the access's last bytes, copied.
// HEADS:      Kind: SiteForms
// HEADS-NEXT: 8b 0d pc(4)
// HEADS-NEXT: 83 3d pc(4) tail 1
// HEADS-NEXT: 67 8b 0d pc(4)
// HEADS-NEXT: 8b 15 pc(0)
// HEADS-NEXT: 48 8b 15 pc(8)
// HEADS-NEXT: c5 fb 10 05 pc(0)
  movq __imp_v@FUSED(%rip), %rax
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  movl 4(%rax), %ecx
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  cmpl $5, 4(%rax)
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  movl 4(%eax), %ecx
  movq %rax, %r9
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  movl (%r9), %edx
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  movq 8(%r9), %rdx
  .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v
  vmovsd (%r9), %xmm0
  retq
