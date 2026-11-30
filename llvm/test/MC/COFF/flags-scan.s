// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s

// On Windows Itanium and NT-POSIX the assembler states the flags dead at a
// site where the instructions from it on prove them so: on its path, the
// first instruction that touches them writes them all and reads none. It
// reads at most 32, the site's own among them, passes over padding, and
// follows one jmp to a label ahead; whatever it cannot prove takes the
// fallback, flags live. A lea of g into rax is 0x8200, plus 64 where dead.

// Two instructions on, past a store and a load.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33344)
  leaq g(%rip), %rax
  movq %rax, (%rcx)
  movl (%rdx), %r8d
  cmpl $1, %r8d
  retq

// Through a jmp to a label ahead, past what it jumps over.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33344)
  leaq g(%rip), %rax
  jmp 1f
  adcl %ecx, %edx
1:
  addq $1, %rcx
  retq

// Through one jmp only, and through none to a label behind.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33280)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33280)
  leaq g(%rip), %rax
  jmp 2f
2:
  jmp 3f
3:
  testq %rax, %rax
  retq
  leaq g(%rip), %rax
  jmp 3b

// Through padding, but not through bytes no instruction states.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33344)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33280)
  leaq g(%rip), %rax
  .p2align 4
  testq %rax, %rax
  retq
  leaq g(%rip), %rax
  .byte 0x90
  testq %rax, %rax
  retq

// An inc and a rotate leave some flags, and adc and a jcc read them.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33280)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33280)
  leaq g(%rip), %rax
  incl %ecx
  roll $1, %ecx
  adcl %ecx, %edx
  leaq g(%rip), %rax
  jne 4f
4:
  retq

// A call or return written by hand proves nothing, nor does a fused test,
// which the linker may delete.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33280)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33281)
  leaq g(%rip), %rax
  callq h
  leaq g(%rip), %rcx
  movq __imp_v(%rip), %rax
  .reloc ., IMAGE_REL_LLVM_FUSED_TEST, __imp_v
  testq %rax, %rax
  je 5f
5:
  retq

// The site's own instruction and 31 after it, and no more.
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33344)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33280)
  leaq g(%rip), %rax
  .rept 30
  movl %ecx, %edx
  .endr
  testq %rax, %rax
  leaq g(%rip), %rax
  .rept 31
  movl %ecx, %edx
  .endr
  testq %rax, %rax
  retq
