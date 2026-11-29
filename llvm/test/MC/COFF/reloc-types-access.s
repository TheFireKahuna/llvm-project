// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -filetype=obj %s -o %t.n.o
// RUN: llvm-readobj -r --expand-relocs %t.n.o | FileCheck %s

// On Windows Itanium and NT-POSIX the marker of a fused access is one of
// 8192 numbers from 0xA000, which states where the bytes of its instruction
// lie and what its extension prefix becomes once its memory is addressed
// relative to the instruction pointer, so that a linker rewrites it without
// decoding it. The number less 0xA000 is the bytes after the displacement, 4
// times the displacement's kind (1 for a byte, 2 for four), 16 for a SIB
// byte, 32 times the head code and 2048 times the form.

// mov 4(%rax), %ecx: no prefix, a one-byte opcode, a one-byte displacement.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_READ
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (40964)
// The same with an immediate after the displacement.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (40965)
// Through the register's low half: one legacy byte, which stays.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (41060)
// mov (%r9), %edx: head code 15 for REX, which only named the base and
// goes, form 1.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (43488)
// mov 8(%r9), %rdx: REX stays for its W bit, form 0.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (41444)
// vmovsd (%r9), %xmm0: head code 42 for three VEX bytes, which become two.
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_ACCESS (44352)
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
