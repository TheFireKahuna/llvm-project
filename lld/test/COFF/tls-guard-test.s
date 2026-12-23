# REQUIRES: x86, aarch64

## The test of a record's guard (fact 8 at the index of word 12, bit 5) goes
## with the je or cbz directly after it where the record's guard is
## __tls_set, the byte that holds 1 in every thread: the branch is never
## taken. With a guard of its own the variable's test stays as compiled.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: lld-link -machine:x64 -def:np.def -out:ntposix.lib
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-ntposix %S/Inputs/fill-entry.s -o fill.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-ntposix set.s -o set.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-ntposix own.s -o own.obj
# RUN: sed -e 's/site_fact 8, 12/site_fact 8, 44/' \
# RUN:   -e '/cmpb/a\        je      .Linit' %S/Inputs/tls-chain-x86_64.s | \
# RUN:   cat - init.s | llvm-mc -filetype=obj -triple=x86_64-windows-ntposix -o use.obj
# RUN: lld-link -machine:x64 -dll -noentry fill.obj ntposix.lib set.obj use.obj -out:set.dll
# RUN: llvm-objdump -d --no-show-raw-insn set.dll | FileCheck --check-prefix=SET %s
# RUN: lld-link -machine:x64 -dll -noentry fill.obj ntposix.lib own.obj use.obj -out:own.dll
# RUN: llvm-objdump -d --no-show-raw-insn own.dll | FileCheck --check-prefix=OWN %s

# RUN: lld-link -machine:arm64 -def:np.def -out:ntposix-a.lib
# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-ntposix %S/Inputs/fill-entry.s -o fill-a.obj
# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-ntposix set.s -o set-a.obj
# RUN: llvm-mc -filetype=obj -triple=aarch64-windows-ntposix own.s -o own-a.obj
# RUN: sed -e 's/site_fact 8, 12/site_fact 8, 44/' \
# RUN:   -e '/ldrb/a\        cbz     w14, .Linit' %S/Inputs/tls-chain-aarch64.s | \
# RUN:   cat - init-a.s | llvm-mc -filetype=obj -triple=aarch64-windows-ntposix -o use-a.obj
# RUN: lld-link -machine:arm64 -dll -noentry fill-a.obj ntposix-a.lib set-a.obj use-a.obj -out:set-a.dll
# RUN: llvm-objdump -d --no-show-raw-insn set-a.dll | FileCheck --check-prefix=SET-A %s
# RUN: lld-link -machine:arm64 -dll -noentry fill-a.obj ntposix-a.lib own-a.obj use-a.obj -out:own-a.dll
# RUN: llvm-objdump -d --no-show-raw-insn own-a.dll | FileCheck --check-prefix=OWN-A %s

# SET:     <use$tp>:
# SET-NOT: {{cmpb|je}}
# SET:     retq

# OWN:      <use$tp>:
# OWN:      cmpb $0x0,
# OWN-NEXT: je

# SET-A:     <use$tp>:
# SET-A-NOT: {{ldrb|cbz}}
# SET-A:     ret

# OWN-A:      <use$tp>:
# OWN-A:      ldrb w14,
# OWN-A-NEXT: cbz w14,

#--- np.def
LIBRARY ntposix.dll
EXPORTS
__tp_register
__tp_key DATA

#--- set.s
        .section .tls$,"dw"
        .globl  x
x:      .long   5
__tls_set:
        .byte   1
        .link_fact x, 7, __tls_set

#--- own.s
        .section .tls$,"dw"
        .globl  x
x:      .long   5
guard:  .byte   0
        .link_fact x, 7, guard

#--- init.s
.Linit:
        retq

#--- init-a.s
.Linit:
        ret
