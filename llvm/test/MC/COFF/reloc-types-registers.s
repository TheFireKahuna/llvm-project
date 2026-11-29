// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -mattr=+egpr \
// RUN:   -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -mattr=+egpr -filetype=obj \
// RUN:   %s -o %t.n.o
// RUN: llvm-readobj -r --expand-relocs %t.n.o | FileCheck %s

// On Windows Itanium and NT-POSIX the number of a relocation type states
// what a linker would otherwise read from the instruction. A 64-bit lea or
// load states the register it writes, plus 32 behind REX2; a direct branch
// whether it is a jmp, a jcc and of which condition, or a call; a mov or add
// of a thread-local's offset word which of the two it is and its register;
// and the test of a register for zero that REX2 makes four bytes.

// LEA is 0x8200, MEM_LOAD 0x8280 and MEM_LOAD_OFF 0x8380.
// CHECK:      Section ({{[0-9]+}}) .text {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33281)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33289)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33329)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (33408)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (33456)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD_OFF (33666)
  leaq g(%rip), %rcx
  leaq g(%rip), %r9
  leaq g(%rip), %r17
  movq __imp_g(%rip), %rax
  movq __imp_g(%rip), %r16
  movq g+8(%rip), %rdx

// BRANCH32 is 0x8400 and JUMP32 0x8420: a call is 17, je 1 + 4, jne 1 + 5.
// CHECK:      Type: IMAGE_REL_LLVM_BRANCH32 (33809)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33829)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33830)
  callq g
  je g
  jne g

// GOTTPOFF32 is 0x8320, plus 16 for an add.
// CHECK:      Type: IMAGE_REL_LLVM_GOTTPOFF32 (33577)
// CHECK:      Type: IMAGE_REL_LLVM_GOTTPOFF32 (33585)
  movq tv@gottpoff(%rip), %r9
  addq tv@gottpoff(%rip), %rcx

// A jump through a pointer behind a prefix that a direct jump could not
// drop keeps its form, which REL32_INSN states: three bytes before the
// field, and no read of the pointer's memory but for the jump.
// CHECK:      Type: IMAGE_REL_LLVM_REL32_INSN (35200)
  data16
  jmpq *__imp_g(%rip)

// The test of r16 is four bytes, and the je after a fused test keeps its
// relocation.
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (33456)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_TEST_P1 (32830)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33829)
  movq __imp_f(%rip), %r16
  .reloc ., IMAGE_REL_LLVM_FUSED_TEST, __imp_f
  testq %r16, %r16
  je g
// CHECK:      }

// The number of a lea or of a load of a symbol plus an offset says, with
// 64, that the instruction after it overwrites every flag, in a section
// whose code the linker moves: 0x8200 + 64 + 3 and 0x8380 + 64 + 6. A label
// between the two leaves it unsaid.
// CHECK:      Section ({{[0-9]+}}) .text$m {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33347)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD_OFF (33734)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33283)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_READ (33472)
// CHECK:      }
  .section .text$m,"xr"
  leaq g+16(%rip), %rbx
  testq %rax, %rax
  movq g+8(%rip), %rsi
  cmpl $1, %ecx
  leaq g+16(%rip), %rbx
.Lbetween:
  testq %rax, %rax
  movq __imp_f@FUSED(%rip), %rax
  retq

// In any other section the instruction is as any lea.
// CHECK:      Section ({{[0-9]+}}) .text$s {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33283)
// CHECK:      }
  .section .text$s,"xr"
  leaq g+16(%rip), %rbx
  testq %rax, %rax
  retq
