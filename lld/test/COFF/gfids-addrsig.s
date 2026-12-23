# REQUIRES: x86
## An object with both an address-significance table and .gfids takes the
## address of the functions either lists: f by the one, g by the other, and
## never h, which neither lists.

# RUN: llvm-mc -triple x86_64-windows-msvc -filetype=obj %s -o %t.obj
# RUN: lld-link %t.obj -guard:cf,nolongjmp -out:%t.exe -entry:main -opt:noref
# RUN: llvm-readobj --coff-load-config %t.exe | FileCheck %s

# CHECK: GuardCFFunctionCount: 3

        .def     @feat.00; .scl    3; .type   0; .endef
        .globl  @feat.00
@feat.00 = 0x800

        .text
        .globl  main
main:
        retq
        .globl  f
f:
        retq
        .p2align 4
        .globl  g
g:
        retq
        .p2align 4
        .globl  h
h:
        retq

        .addrsig
        .addrsig_sym f

        .section .gfids$y,"dr"
        .symidx g

        .section .rdata,"dr"
        .globl _load_config_used
_load_config_used:
        .long 256
        .fill 108, 1, 0
        .quad __guard_check_icall_fptr
        .fill 8, 1, 0
        .quad __guard_fids_table
        .quad __guard_fids_count
        .long __guard_flags
        .fill 128, 1, 0

        .data
__guard_check_icall_fptr:
        .quad main
