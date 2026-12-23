// DEFINE: %{x64} = llvm-mc -triple x86_64-pc-windows-ntposix
// DEFINE: %{a64} = llvm-mc -triple aarch64-pc-windows-ntposix -defsym=A64=1
// RUN: %{x64} -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --coff-link-records %t.o | FileCheck %s --check-prefix=X64
// RUN: not %{x64} -filetype=obj -defsym=ERR=1 %s -o /dev/null 2>&1 | \
// RUN:   FileCheck %s --check-prefix=ERR --implicit-check-not=error:
// RUN: %if aarch64-registered-target %{ %{a64} -filetype=obj %s -o %t.a.o %}
// RUN: %if aarch64-registered-target %{ llvm-readobj -r --coff-link-records %t.a.o | \
// RUN:   FileCheck %s --check-prefix=A64 %}
// RUN: %if aarch64-registered-target %{ not %{a64} -filetype=obj -defsym=ERR=1 %s -o /dev/null 2>&1 | \
// RUN:   FileCheck %s --check-prefix=A64-ERR --implicit-check-not=error: %}

// The test of a record's guard is the fused index of its word 12 whose fact 8
// has bit 5 (12 | 32 = 44): on x86-64 the compare of the byte with zero for
// the je or jne directly after it, on ARM64 the ldrb of the byte for the cbz
// or cbnz directly after it, on the byte's register. The assembler keeps the
// bit and checks the two instructions; that the branch alone reads what the
// test leaves is the statement of whoever states the bit.

// X64:      IMAGE_REL_LLVM_FUSED_INDEX __imp_v$tls
// X64:      Fact: 8
// X64-NEXT: Value: 44

// A64:      IMAGE_REL_LLVM_FUSED_INDEX __imp_v$tls
// A64:      Fact: 8
// A64-NEXT: Value: 44

.ifdef ERR
.ifdef A64
// A64-ERR: error: a guard's test is not a load of its byte at a register
.Le0: .reloc .Le0, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 44
  ldr w9, [x10, x8]
  cbz w9, .Le0
// A64-ERR: error: a guard's test is not directly before the cbz or cbnz that alone reads it
.Le1: .reloc .Le1, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 44
  ldrb w9, [x10, x8]
  cbz w11, .Le1
// A64-ERR: error: a guard's test is not directly before the cbz or cbnz that alone reads it
.Le2: .reloc .Le2, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 44
  ldrb w9, [x10, x8]
.Le3:
  cbz w9, .Le3
  ret
.else
// ERR: error: a guard's test is not a compare of its byte with zero
.Le0: .reloc .Le0, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 44
  cmpb $1, (%rdx,%rax)
  je .Le0
// ERR: error: a guard's test is not directly before the je or jne that alone reads it
.Le1: .reloc .Le1, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 44
  cmpb $0, (%rdx,%rax)
  jb .Le1
  retq
.endif
.else
.ifdef A64
  adrp x8, __imp_v$tls
  ldr x8, [x8, :fused_lo12:__imp_v$tls]
.Lw: .reloc .Lw, IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v$tls
  .site_fact 9, 0
  ldr w8, [x8, #12]
.Lg: .reloc .Lg, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 44
  ldrb w9, [x10, x8]
  cbz w9, .Linit
  ret
.Linit:
  bl init
  ret
.else
  movq __imp_v$tls@FUSED(%rip), %rax
.Lw: .reloc .Lw, IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v$tls
  .site_fact 9, 0
  movl 12(%rax), %eax
.Lg: .reloc .Lg, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 44
  cmpb $0, (%rdx,%rax)
  je .Linit
  retq
.Linit:
  callq init
  retq
.endif
.endif
