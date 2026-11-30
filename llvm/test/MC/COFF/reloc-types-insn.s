// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs %t.o | FileCheck %s
// RUN: obj2yaml %t.o | yaml2obj | llvm-readobj -r --expand-relocs - \
// RUN:   | FileCheck %s
// RUN: llvm-mc -triple x86_64-pc-windows-msvc -filetype=obj %s -o %t.m.o
// RUN: llvm-readobj -r %t.m.o | FileCheck %s --check-prefix=MSVC \
// RUN:   --implicit-check-not=IMAGE_REL_LLVM

// On Windows Itanium and NT-POSIX a field relative to rip that no other type
// states is REL32_INSN, a store's too: 0x8800 plus the bytes of its
// instruction before the field times 128, those of its immediate after it
// times 32, 16 where it uses the stack pointer, and how it reads the memory:
// 0 not at all, and 1, 2, 3 and 4 as one, two, four and eight bytes. The
// bytes before count a prefix written as an instruction of its own directly
// before it; where a label comes between, or data whose bytes may be
// prefixes, the field is REL32 and states nothing.

// MSVC-COUNT-12: IMAGE_REL_AMD64_REL32

// 0x8903, 0x8984, 0x8921, 0x8A84.
// CHECK:      Offset: 0x2
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35075)
// CHECK:      Offset: 0x9
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35204)
// CHECK:      Offset: 0xF
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35105)
// CHECK:      Offset: 0x19
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35460)
  movl t+8(%rip), %eax
  cmpq %rcx, t(%rip)
  cmpb $0, t(%rip)
  vpbroadcastq t(%rip), %ymm1

// A store reads nothing: 0x8980.
// CHECK:      Offset: 0x20
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35200)
  movq %rax, t(%rip)

// lock on the line before, after a semicolon and as the instruction's own
// prefix: each 0x8A84, starting at the lock.
// CHECK:      Offset: 0x29
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35460)
// CHECK:      Offset: 0x32
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35460)
// CHECK:      Offset: 0x3B
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35460)
  lock
  cmpxchgq %rcx, t(%rip)
  lock; cmpxchgq %rcx, t(%rip)
  lock cmpxchgq %rcx, t(%rip)

// Two prefixes written alone: 0x8A03.
// CHECK:      Offset: 0x43
// CHECK-NEXT: Type: IMAGE_REL_LLVM_REL32_INSN (35331)
  rep; data16; movl t(%rip), %eax

// A 64-bit load of a symbol plus an offset, after an immediate of 0x48,
// states its register: MEM_LOAD_OFF, 0x8380 for rax, plus 64 as the
// cmpxchg after it writes every flag.
// CHECK:      Offset: 0x4C
// CHECK-NEXT: Type: IMAGE_REL_LLVM_MEM_LOAD_OFF (33728)
  movb $0x48, %al
  movq t+8(%rip), %rax

// A label between a prefix and its instruction, and data before one.
// CHECK:      Offset: 0x55
// CHECK-NEXT: Type: IMAGE_REL_AMD64_REL32 (4)
// CHECK:      Offset: 0x5D
// CHECK-NEXT: Type: IMAGE_REL_AMD64_REL32 (4)
  lock
.Lx:
  cmpxchgq %rcx, t(%rip)
  .byte 0x2e
  cmpq %rcx, t(%rip)
