// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -mattr=+egpr \
// RUN:   -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -mattr=+egpr -filetype=obj \
// RUN:   %s -o %t.n.o
// RUN: llvm-readobj -r --expand-relocs %t.n.o | FileCheck %s

// On Windows Itanium and NT-POSIX the number of a relocation type states
// what a linker would otherwise read from the instruction. A 64-bit lea or
// load states 1 behind REX2, and a load 2 where its register is r8 to r15,
// whose call takes a prefix; an lea of 32 or 16 bits the bytes of its
// prefix, plus 8 for 16; a direct branch whether it is a jmp, a jcc and of
// which condition, or a call; a mov or add of a thread-local's offset word
// which of the two it is; and the test of a register for zero that REX2
// makes four bytes. The register itself the linker reads where the
// instruction holds it, which no number repeats.

// LEA is 0x808C, MEM_LOAD 0x8090 and MEM_LOAD_OFF 0x809C.
// CHECK:      Section ({{[0-9]+}}) .text {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32908)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32908)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32909)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (32912)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (32913)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD_OFF (32924)
  leaq g(%rip), %rcx
  leaq g(%rip), %r9
  leaq g(%rip), %r17
  movq __imp_g(%rip), %rax
  movq __imp_g(%rip), %r16
  movq g+8(%rip), %rdx

// LEA_NARROW is 0x80B0. One that writes the stack pointer, or that has a
// prefix its register does not need, is an instruction of no stated form:
// two and three bytes before the field, no read, and for the first the
// stack pointer.
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (32944)
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (32953)
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (32946)
// CHECK:      Type: IMAGE_REL_LLVM_REL32_INSN (35088)
// CHECK:      Type: IMAGE_REL_LLVM_REL32_INSN (35200)
  leal g(%rip), %ecx
  leaw g(%rip), %r9w
  leal g(%rip), %r17d
  leal g(%rip), %esp
  {rex} leal g(%rip), %ecx

// BRANCH32 is 0x8140 and JUMP32 0x8100: a call is 33, je 1 + 4, jne 1 + 5;
// a jump to another section near its section's start is a JUMP32.
// CHECK:      Type: IMAGE_REL_LLVM_BRANCH32 (33121)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33029)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33030)
  callq g
  je g
  jne g

// GOTTPOFF32 is 0x8082, plus 1 for an add.
// CHECK:      Type: IMAGE_REL_LLVM_GOTTPOFF32 (32898)
// CHECK:      Type: IMAGE_REL_LLVM_GOTTPOFF32 (32899)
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
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD (32913)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_TEST_P1 (32830)
// CHECK:      Type: IMAGE_REL_LLVM_JUMP32 (33029)
  movq __imp_f(%rip), %r16
  .reloc ., IMAGE_REL_LLVM_FUSED_TEST, __imp_f
  testq %r16, %r16
  je g
// CHECK:      }

// The number of a lea, narrow or not, or of a load of a symbol plus an
// offset says that the flags are dead at it, as assembly states with
// .site_fact 17: 0x808C + 2, 0x809C + 2 and 0x80B0 + 4.
// In a section the linker may resize, such an instruction ends its fragment,
// so that the linker may put code before it.
// CHECK:      Section ({{[0-9]+}}) .text$m {
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32910)
// CHECK:      Type: IMAGE_REL_LLVM_MEM_LOAD_OFF (32926)
// CHECK:      Type: IMAGE_REL_LLVM_LEA_NARROW (32948)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32910)
// CHECK:      Type: IMAGE_REL_LLVM_FUSED_READ (32916)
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
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32910)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32910)
// CHECK:      Type: IMAGE_REL_LLVM_LEA (32908)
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
