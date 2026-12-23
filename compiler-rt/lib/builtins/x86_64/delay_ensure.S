// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// What code runs before it observes an address of a delay-loaded DLL whose
// gate still holds its thunk. The caller reaches it through the DLL's own
// stub, which has pushed rax and put the DLL's list in it; it passes the list
// to __llvm_delay_resolve in the first argument register of both calling
// conventions, and returns past the pushed rax. Every register, the flags and
// the extended state are as the caller left them when this returns: the
// extended state in an area of KUSER_SHARED_DATA's XState.Size on a stack
// that it aligns and probes.

#if defined(__x86_64__)

  .section .text,"xr",one_only,__llvm_delay_ensure
  .globl __llvm_delay_ensure
  .def __llvm_delay_ensure
  .scl 2
  .type 32
  .endef
  .p2align 4
  .seh_proc __llvm_delay_ensure
__llvm_delay_ensure:
  // The stub's push of rax.
  .seh_stackalloc 8
  pushq %rbp
  .seh_pushreg %rbp
  movq %rsp, %rbp
  .seh_setframe %rbp, 0
  .seh_endprologue
  pushfq
  pushq %rcx
  pushq %rdx
  pushq %rsi
  pushq %rdi
  pushq %r8
  pushq %r9
  pushq %r10
  pushq %r11
  cld
  movq %rax, %rsi
  movl 0x7FFE03E8, %ecx
  movq %rsp, %rax
  subq %rcx, %rax
  andq $-64, %rax
1:
  subq $0x1000, %rsp
  testq %rsp, (%rsp)
  cmpq %rax, %rsp
  ja 1b
  movq %rax, %rsp
  // The XSAVE header, which xsavec reads.
  leaq 0x200(%rsp), %rdi
  movl $8, %ecx
  xorl %eax, %eax
  rep stosq
  movl $-1, %eax
  movl %eax, %edx
  xsavec64 (%rsp)
  movq %rsi, %rcx
  movq %rsi, %rdi
  subq $0x20, %rsp
  callq __llvm_delay_resolve
  addq $0x20, %rsp
  movl $-1, %eax
  movl %eax, %edx
  xrstor64 (%rsp)
  leaq -0x48(%rbp), %rsp
  popq %r11
  popq %r10
  popq %r9
  popq %r8
  popq %rdi
  popq %rsi
  popq %rdx
  popq %rcx
  popfq
  popq %rbp
  popq %rax
  retq
  .seh_endproc

#endif
