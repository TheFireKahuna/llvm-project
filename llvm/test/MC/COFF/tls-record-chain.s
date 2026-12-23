// DEFINE: %{x64} = llvm-mc -triple x86_64-pc-windows-ntposix
// DEFINE: %{a64} = llvm-mc -triple aarch64-pc-windows-ntposix -defsym=A64=1
// RUN: %{x64} -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --expand-relocs --coff-link-records %t.o | \
// RUN:   FileCheck %s --check-prefixes=X64
// RUN: not %{x64} -filetype=obj -defsym=ERR=1 %s -o /dev/null 2>&1 | \
// RUN:   FileCheck %s --check-prefix=ERR --implicit-check-not=error:
// RUN: %if aarch64-registered-target %{ %{a64} -filetype=obj %s -o %t.a.o %}
// RUN: %if aarch64-registered-target %{ llvm-readobj -r --expand-relocs %t.a.o | \
// RUN:   FileCheck %s --check-prefix=A64 %}

// A record chain's steps: each instruction carries a TLS_STEP naming the
// record's import pointer, whose addend states its step in bits 4-6 (place
// 0, base 1, wide 2, rotation 3, decode 4, the form's test 5, select 6) and,
// at an ARM64 select, the arm whose register it writes in bits 0-1. The
// assembler adds an AMD64 instruction's length in bits 0-3, and states the
// direct form of the place, the base, the wide load and the select in
// SiteFactForm (16). That each register holds what the step before wrote is
// the statement of whoever writes the markers.

// The x86-64 numbers: the place, 3 bytes (0x8183); the base, 4 (0x8194);
// rorx, the wide word and its rotation, 7 (0x81A7); the decode, the key's
// access too, 3 (0x81C3); the form's test, 5 (0x81D5); the select, 4
// (0x81E4); then without BMI2 the wide load, 4 (0x81A4), and the rotation, 4
// (0x81B4), which has no direct form.
// X64:      Offset: 0xA
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33155)
// X64-NEXT: Symbol: __imp_v$tls
// X64:      Offset: 0xD
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33172)
// X64:      Offset: 0x18
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33191)
// X64:      Offset: 0x1F
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33219)
// X64:      Offset: 0x1F
// X64-NEXT: Type: IMAGE_REL_LLVM_FUSED_ACCESS
// X64-NEXT: Symbol: __imp___tp_key
// X64:      Offset: 0x22
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33237)
// X64:      Offset: 0x27
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33252)
// X64:      Offset: 0x31
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33188)
// X64:      Offset: 0x35
// X64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33204)
// X64:      Relocation: 2
// X64-NEXT: Fact: 16
// X64:      Relocation: 3
// X64-NEXT: Fact: 16
// X64:      Relocation: 5
// X64-NEXT: Fact: 16
// X64:      Relocation: 9
// X64-NEXT: Fact: 16
// X64:      Relocation: 11
// X64-NEXT: Fact: 8
// X64-NEXT: Value: 8
// X64:      Relocation: 12
// X64-NEXT: Fact: 16
// X64-NOT:  Relocation: 13

// The ARM64 numbers are as stated: the select writes its second arm's
// register (0x81E2).
// A64:      Offset: 0x1C
// A64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33152)
// A64:      Offset: 0x20
// A64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33184)
// A64:      Offset: 0x24
// A64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33168)
// A64:      Offset: 0x28
// A64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33232)
// A64:      Offset: 0x2C
// A64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33216)
// A64:      Offset: 0x30
// A64-NEXT: Type: IMAGE_REL_LLVM_TLS_STEP (33250)

.ifdef ERR
// ERR: error: IMAGE_REL_LLVM_TLS_STEP does not name a pointer and a step it has
.Le1: .reloc .Le1, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+112
  retq
// ERR: error: IMAGE_REL_LLVM_TLS_STEP does not name a pointer and a step it has
.Le2: .reloc .Le2, IMAGE_REL_LLVM_TLS_STEP, 16
  retq
.else
.ifdef A64
  adrp x8, __imp_v$tls
  ldr x8, [x8, :fused_lo12:__imp_v$tls]
.Lt0: .reloc .Lt0, IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v$tls
  .site_fact 9, 0
  ldr x9, [x8]
.Lt1: .reloc .Lt1, IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v$tls
  .site_fact 9, 0
  ldr w8, [x8, #8]
  adrp x12, __imp___tp_key
  ldr x12, [x12, :fused_lo12:__imp___tp_key]
.Lt2: .reloc .Lt2, IMAGE_REL_LLVM_FUSED_ACCESS, __imp___tp_key
  ldr x12, [x12]
.Lt3: .reloc .Lt3, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+0
  ldp x10, x9, [x9]
.Lt4: .reloc .Lt4, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+32
  ldr x11, [x28, x10]
.Lt5: .reloc .Lt5, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+16
  add x10, x28, x10
.Lt6: .reloc .Lt6, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+80
  cmp x9, #0
.Lt7: .reloc .Lt7, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+64
  eor x11, x12, x11, ror #17
.Lt8: .reloc .Lt8, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+98
  csel x10, x11, x10, ne
.Lt9: .reloc .Lt9, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 8
  ldr w0, [x10, x8]
  ret
.else
  movq __imp_v$tls@FUSED(%rip), %rax
.Lt0: .reloc .Lt0, IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v$tls
  .site_fact 9, 0
  movq (%rax), %rcx
.Lt1: .reloc .Lt1, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+0
  movq (%rcx), %rdx
.Lt2: .reloc .Lt2, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+16
  leaq (%r14,%rdx), %rsi
  movq __imp___tp_key@FUSED(%rip), %rdi
.Lt3: .reloc .Lt3, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+32
  rorxq $17, (%r14,%rdx), %rdx
.Lt4: .reloc .Lt4, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+64
.Lt5: .reloc .Lt5, IMAGE_REL_LLVM_FUSED_ACCESS, __imp___tp_key
  xorq (%rdi), %rdx
.Lt6: .reloc .Lt6, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+80
  cmpq $0, 8(%rcx)
.Lt7: .reloc .Lt7, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+96
  cmoveq %rsi, %rdx
.Lt8: .reloc .Lt8, IMAGE_REL_LLVM_FUSED_ACCESS, __imp_v$tls
  .site_fact 9, 0
  movl 8(%rax), %eax
.Lt9: .reloc .Lt9, IMAGE_REL_LLVM_FUSED_INDEX, __imp_v$tls
  .site_fact 8, 8
  movl (%rdx,%rax), %eax
// Without BMI2 the wide load and its rotation are two steps.
.Lt10: .reloc .Lt10, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+32
  movq (%r14,%rdx), %rdx
.Lt11: .reloc .Lt11, IMAGE_REL_LLVM_TLS_STEP, __imp_v$tls+48
  rorq $17, %rdx
  retq
.endif
.endif
