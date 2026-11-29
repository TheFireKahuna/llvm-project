## The linker rewrites a thread-local base site trusting IMAGE_REL_LLVM_TLS_BASE,
## so the assembler checks that the site has the wide DLL's form, with its
## relocations, once its bytes are final, in every section.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: not llvm-mc -filetype=obj -triple=x86_64-windows-ntposix x64.s -o /dev/null 2>&1 | \
# RUN:   FileCheck --check-prefix=X64 --implicit-check-not=error: %s
# RUN: not llvm-mc -filetype=obj -triple=aarch64-windows-ntposix a64.s -o /dev/null 2>&1 | \
# RUN:   FileCheck --check-prefix=A64 --implicit-check-not=error: %s

# X64: error: the thread-local base site at .text+0x0 does not have the instructions IMAGE_REL_LLVM_TLS_BASE states
# X64: error: the thread-local base site at .text+0x16 does not have the instructions IMAGE_REL_LLVM_TLS_BASE states
# X64: error: the thread-local base site at .text$dead+0x0 does not have the instructions IMAGE_REL_LLVM_TLS_BASE states

# A64: error: the thread-local base site at .text+0x0 does not have the instructions IMAGE_REL_LLVM_TLS_BASE states
# A64: error: the thread-local base site at .text+0x18 does not have the instructions IMAGE_REL_LLVM_TLS_BASE states
# A64: error: the thread-local base site at .text+0x30 does not have the instructions IMAGE_REL_LLVM_TLS_BASE states

#--- x64.s
## The rotate is of another register than the base.
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  movq __imp___tp_register$init(%rip), %rdx
  movq (%r14,%rdx), %rdx
  rorq $17, %rcx
  xorq __imp___tp_register$init+16(%rip), %rdx
## The site ends the section.
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  movq __imp___tp_register$init(%rip), %rdx
  .section .text$dead,"xr",discard,dead
dead:
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  movq __imp___tp_register$init(%rip), %rdx

#--- a64.s
## The eor rotates the key, not the word.
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  adrp x9, __imp___tp_register$init
  ldr x9, [x9, :lo12:__imp___tp_register$init]
  ldr x9, [x28, x9]
  adrp x10, __imp___tp_register$init+16
  ldr x10, [x10, :lo12:__imp___tp_register$init+16]
  eor x9, x9, x10, ror #17
## The key's register is the base's.
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  adrp x9, __imp___tp_register$init
  ldr x9, [x9, :lo12:__imp___tp_register$init]
  ldr x9, [x28, x9]
  adrp x9, __imp___tp_register$init+16
  ldr x9, [x9, :lo12:__imp___tp_register$init+16]
  eor x9, x9, x9, ror #17
## The place's load has no relocation of its own.
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  adrp x9, __imp___tp_register$init
  ldr x9, [x9]
  ldr x9, [x28, x9]
  adrp x10, __imp___tp_register$init+16
  ldr x10, [x10, :lo12:__imp___tp_register$init+16]
  eor x9, x10, x9, ror #17
