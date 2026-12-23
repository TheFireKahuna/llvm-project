# REQUIRES: x86, aarch64

## In an image of these targets a delay-loaded function's load thunk states
## its index in its DLL's table, in r11d or w17, and branches to the DLL's
## tail merge, which forms the slot from it: an x86-64 jmp of a byte where the
## tail merge lies in its reach. The x86-64 tail merge keeps every argument
## register of Win64 and System V, ymm0 to ymm7 and rax among them, in a
## frame of its own, leaves through r11, and has a version 2 unwind record.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: lld-link -machine:x64 -def:d.def -out:d.lib
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-itanium x64.s -o x64.obj
# RUN: lld-link -dll -noentry -delayload:d.dll -include:main d.lib x64.obj \
# RUN:   -out:x64.dll
# RUN: llvm-objdump -d --no-show-raw-insn x64.dll | FileCheck --check-prefix=X64 %s
# RUN: llvm-readobj --unwind x64.dll | FileCheck --check-prefix=UNWIND %s
# RUN: lld-link -machine:arm64 -def:d.def -out:d-a64.lib
# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-itanium a64.s -o a64.obj
# RUN: lld-link -machine:arm64 -dll -noentry -delayload:d.dll -include:main \
# RUN:   d-a64.lib a64.obj -out:a64.dll
# RUN: llvm-objdump -d --no-show-raw-insn a64.dll | FileCheck --check-prefix=A64 %s

# X64:      movl $0x0, %r11d
# X64-NEXT: jmp 0x[[#%x,TM:]]
# X64-NEXT: movl $0x1, %r11d
# X64-NEXT: jmp 0x[[#TM]]
# X64-NEXT: [[#TM]]: subq $0x158, %rsp
# X64:      vmovdqu %ymm7, 0x100(%rsp)
# X64:      leaq (%rdx,%r11,8), %rdx
# X64-NEXT: callq
# X64-NEXT: movq %rax, %r11
# X64:      movq 0x140(%rsp), %rax
# X64:      addq $0x158, %rsp
# X64-NEXT: jmpq *%r11

# UNWIND:      Version: 2
# UNWIND-NEXT: Flags [
# UNWIND:      PrologSize: 7

# A64:      mov w17, #0x0
# A64-NEXT: b 0x[[#%x,ATM:]]
# A64-NEXT: mov w17, #0x1
# A64-NEXT: b 0x[[#ATM]]
# A64-NEXT: [[#ATM]]: stp x29, x30, [sp, #-0xe0]!
# A64:      add x1, x1, x17, lsl #3
# A64:      br x16

#--- d.def
LIBRARY d.dll
EXPORTS
f
g

#--- x64.s
  .text
  .globl main
main:
  callq *__imp_f(%rip)
  callq *__imp_g(%rip)
  retq
  .globl __delayLoadHelper2
__delayLoadHelper2:
  retq

#--- a64.s
  .text
  .globl main
main:
  adrp x16, __imp_f
  ldr x16, [x16, :lo12:__imp_f]
  blr x16
  adrp x16, __imp_g
  ldr x16, [x16, :lo12:__imp_g]
  blr x16
  ret
  .globl __delayLoadHelper2
__delayLoadHelper2:
  ret
