# REQUIRES: x86

## A typed object that reaches x through its record, where the definition of
## x in the link states none, as one hidden in its object or of an object of
## no thread-local model does, is told so.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-ntposix use.s -o use.obj
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-ntposix def.s -o def.obj
# RUN: not lld-link -entry:main -subsystem:console use.obj def.obj -out:a.exe 2>&1 | \
# RUN:   FileCheck %s

# CHECK: error: undefined symbol: __imp_x$tls
# CHECK: NOTE: the definition of x in def.obj states no record: it is hidden there, or of an object that states no thread-local model

#--- use.s
        .text
        .globl  main
main:
        movq    __imp_x$tls(%rip), %rax
        retq

#--- def.s
        .section .tls$,"dw"
        .globl  x
x:      .long   0
