// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -mattr=+egpr \
// RUN:   -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -mattr=+egpr -filetype=obj \
// RUN:   %s -o %t.n.o
// RUN: llvm-readobj -r --expand-relocs %t.n.o | FileCheck %s

// On Windows Itanium and NT-POSIX the number of a relocation type states
// what a linker would otherwise read from the instruction. A 64-bit lea or
// load states the register it writes, plus 32 behind REX2, and an lea of 32
// or 16 bits the same, plus 128 for 16; a direct branch
// whether it is a jmp, a jcc and of which condition, or a call; a mov or add
// of a thread-local's offset word which of the two it is and its register;
// and the test of a register for zero that REX2 makes four bytes.

// LEA is 0x8200, MEM_LOAD 0xF000 and MEM_LOAD_OFF 0x8380.
// CHECK:      Section ({{[0-9]+}}) .text {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33281)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33289)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33329)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (61440)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (61488)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD_OFF (33666)
  leaq g(%rip), %rcx
  leaq g(%rip), %r9
  leaq g(%rip), %r17
  movq __imp_g(%rip), %rax
  movq __imp_g(%rip), %r16
  movq g+8(%rip), %rdx

// LEA_NARROW is 0x8500. One that writes the stack pointer, or that has a
// prefix its register does not need, is an instruction of no stated form:
// two and three bytes before the field, no read, and for the first the
// stack pointer.
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (34049)
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (34185)
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (34097)
// CHECK:      Type: IMAGE_REL_LLVM_REL32_INSN (35088)
// CHECK:      Type: IMAGE_REL_LLVM_REL32_INSN (35200)
  leal g(%rip), %ecx
  leaw g(%rip), %r9w
  leal g(%rip), %r17d
  leal g(%rip), %esp
  {rex} leal g(%rip), %ecx

// BRANCH32 is 0x8400 and JUMP32 0x8440: a call is 33, je 1 + 4, jne 1 + 5;
// a jump to another section near its section's start is a JUMP32.
// CHECK:      Type: IMAGE_REL_LLVM_BRANCH32 (33825)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33861)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33862)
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
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (61488)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_TEST_P1 (32830)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33861)
  movq __imp_f(%rip), %r16
  .reloc ., IMAGE_REL_LLVM_FUSED_TEST, __imp_f
  testq %r16, %r16
  je g
// CHECK:      }

// The number of a lea, narrow or not, or of a load of a symbol plus an
// offset says, with 64, that the flags are dead at it, as assembly states
// with .site_fact 17: 0x8200 + 64 + 3, 0x8380 + 64 + 6 and 0x8500 + 64 + 2.
// In a section the linker may resize, such an instruction ends its fragment,
// so that the linker may put code before it.
// CHECK:      Section ({{[0-9]+}}) .text$m {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33347)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD_OFF (33734)
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (34114)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33347)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_READ (61696)
// CHECK:      }
  .section .text$m,"xr"
  .site_fact 17, 0x10000
  leaq g+16(%rip), %rbx
  testq %rax, %rax
  .site_fact 17, 0x10000
  movq g+8(%rip), %rsi
  cmpl $1, %ecx
  .site_fact 17, 0x10000
  leal g(%rip), %edx
  testq %rax, %rax
  .site_fact 17, 0x10000
  leaq g+16(%rip), %rbx
.Lbetween:
  testq %rax, %rax
  movq __imp_f@FUSED(%rip), %rax
  retq

// In any other section the instruction keeps its size and its number says
// the same; an unstated fact is no fact.
// CHECK:      Section ({{[0-9]+}}) .text$s {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33347)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33347)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (33283)
// CHECK:      }
  .section .text$s,"xr"
  .site_fact 17, 0x10000
  leaq g+16(%rip), %rbx
  testq %rax, %rax
  .site_fact 17, 0x10000
  leaq g+16(%rip), %rbx
.Lbetween2:
  testq %rax, %rax
  leaq g+16(%rip), %rbx
  incl %ecx
  retq
