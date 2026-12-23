# REQUIRES: x86

## A thread-local's address in static data is an error in an object LLVM made
## for these targets, since that would be its template's address and no
## thread's. A foreign object keeps link.exe's leave.

# RUN: rm -rf %t && split-file %s %t && cd %t
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-ntposix data.s -o data.obj
# RUN: not lld-link -dll -noentry data.obj -out:a.dll 2>&1 | FileCheck %s
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-msvc data.s -o foreign.obj
# RUN: lld-link -dll -noentry foreign.obj -out:b.dll

# CHECK:     error: data.obj: .data holds the address of thread-local t, which differs in each thread
# CHECK:     error: data.obj: .rdata holds the address of thread-local t, which differs in each thread

#--- data.s
        .data
        .quad   t
        .section .rdata,"dr"
        .long   t@IMGREL
        .section .tls$,"dw"
        .globl  t
t:      .long   0
