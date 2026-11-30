// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception

// What code runs before it observes an address of a delay-loaded DLL whose
// gate still holds its thunk. The caller has pushed x30, which it reloads,
// under the address an unwinder resumes at. The word 32 bytes before where
// this returns holds the distance, from the word's own end, of the DLL's
// list, which __llvm_delay_resolve binds. Every register, the flags and the
// floating-point status are as the caller left them when this returns.

#if defined(__aarch64__)

.macro general op
  \op x0, x1, [sp, #0]
  \op x2, x3, [sp, #16]
  \op x4, x5, [sp, #32]
  \op x6, x7, [sp, #48]
  \op x8, x9, [sp, #64]
  \op x10, x11, [sp, #80]
  \op x12, x13, [sp, #96]
  \op x14, x15, [sp, #112]
  \op x16, x17, [sp, #128]
.endm

.macro vector op
  \op q0, q1, [sp, #160]
  \op q2, q3, [sp, #192]
  \op q4, q5, [sp, #224]
  \op q6, q7, [sp, #256]
  \op q8, q9, [sp, #288]
  \op q10, q11, [sp, #320]
  \op q12, q13, [sp, #352]
  \op q14, q15, [sp, #384]
  \op q16, q17, [sp, #416]
  \op q18, q19, [sp, #448]
  \op q20, q21, [sp, #480]
  \op q22, q23, [sp, #512]
  \op q24, q25, [sp, #544]
  \op q26, q27, [sp, #576]
  \op q28, q29, [sp, #608]
  \op q30, q31, [sp, #640]
.endm

  .section .text,"xr",one_only,__llvm_delay_ensure
  .globl __llvm_delay_ensure
  .def __llvm_delay_ensure
  .scl 2
  .type 32
  .endef
  .p2align 2
  .seh_proc __llvm_delay_ensure
__llvm_delay_ensure:
  stp x29, x30, [sp, #-16]!
  .seh_save_fplr_x 16
  mov x29, sp
  .seh_set_fp
  sub sp, sp, #672
  .seh_stackalloc 672
  .seh_endprologue
  general stp
  mrs x16, nzcv
  mrs x17, fpsr
  stp x16, x17, [sp, #144]
  vector stp
  ldr x0, [x29, #8]
  ldursw x1, [x0, #-32]
  add x0, x0, x1
  sub x0, x0, #28
  bl __llvm_delay_resolve
  vector ldp
  ldp x16, x17, [sp, #144]
  msr nzcv, x16
  msr fpsr, x17
  general ldp
  .seh_startepilogue
  add sp, sp, #672
  .seh_stackalloc 672
  mov sp, x29
  .seh_set_fp
  ldp x29, x30, [sp], #16
  .seh_save_fplr_x 16
  .seh_endepilogue
  ret
  .seh_endproc

#endif
