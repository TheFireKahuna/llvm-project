# REQUIRES: x86, aarch64
# RUN: rm -rf %t && split-file %s %t && cd %t
# DEFINE: %{link} = lld-link -lldignoreenv -dll -noentry -nodefaultlib -opt:noref \
# DEFINE:   -failifmismatch:_WIN_ITANIUM_KCFI_PREFIX=00000010.0
# DEFINE: %{mc} = llvm-mc -triple=x86_64-pc-windows-ntposix -filetype=obj
# DEFINE: %{msvc} = llvm-mc -triple=x86_64-pc-windows-msvc -filetype=obj
# DEFINE: %{dis} = llvm-objdump -d --no-show-raw-insn --no-leading-addr
# RUN: %{msvc} sdk.s -o sdk.obj
# RUN: lld-link -dll -noentry -nodefaultlib sdk.obj -export:sdk_f \
# RUN:   -export:sdk_get -out:sdk.dll
# RUN: %{msvc} foreign.s -o foreign.obj
# RUN: %{msvc} calls-cb.s -o calls-cb.obj
# RUN: %{mc} call.s -o call.obj
# RUN: %{mc} taken.s -o taken.obj
# RUN: %{mc} open.s -o open.obj
# RUN: %{mc} resolved.s -o resolved.obj
# RUN: %{mc} getter.s -o getter.obj
# RUN: %{mc} keyed.s -o keyed.obj
# RUN: %{mc} ours.s -o ours.obj
# RUN: %{mc} callback.s -o callback.obj
# RUN: %{mc} here.s -o here.obj
# RUN: %{mc} other.s -o other.obj
# RUN: %{mc} typeid.s -o typeid.obj

## A type that nothing opens is closed: a mismatch reaches the trap, which
## the link makes once, before the first thunk.
# RUN: %{link} call.obj -out:closed.dll
# RUN: %{dis} closed.dll | FileCheck %s --check-prefix=CLOSED
# CLOSED:      movl $0x40, %ecx
# CLOSED-NEXT: int $0x29
# CLOSED:      testl $0xff0, %eax
# CLOSED-NEXT: je
# CLOSED-NEXT: movabsq $0x5ab8000000, %r11
# CLOSED-NEXT: cmpq %r11, -0x8(%rax)
# CLOSED-NEXT: jne
# CLOSED-NEXT: jmpq *{{.*}}(%rip)
# CLOSED-NOT:  {{cmpq .*\(%rip\), %rax|cmpl \$0xb8000000}}

## The address of an import that an object takes as the type's opens the
## type statically: a mismatch compares the target with the import's entry
## and jumps to a match, and traps on any other target.
# RUN: %{link} call.obj taken.obj sdk.lib -out:static.dll
# RUN: %{dis} static.dll | FileCheck %s --check-prefixes=THUNK,STATIC
# THUNK:      testl $0xff0, %eax
# THUNK-NEXT: je 0x[[MISS:[0-9a-f]+]]
# THUNK-NEXT: movabsq $0x5ab8000000, %r11
# THUNK-NEXT: cmpq %r11, -0x8(%rax)
# THUNK-NEXT: jne 0x[[MISS]]
# THUNK-NEXT: jmpq *{{.*}}(%rip)
# STATIC:      cmpq {{.*}}(%rip), %rax
# STATIC-NEXT: jne
# STATIC-NEXT: jmpq *%rax
# STATIC-NEXT: movl $0x40, %ecx
# STATIC-NEXT: int $0x29

## A type that an object opens is dynamically open: a target that misses the
## compare traps where the marker shows it is ours, and meets the guard
## function otherwise.
# RUN: %{link} call.obj open.obj -out:open.dll
# RUN: %{dis} open.dll | FileCheck %s --check-prefixes=THUNK,DYNAMIC
# DYNAMIC:      testl $0xff0, %eax
# DYNAMIC-NEXT: je
# DYNAMIC-NEXT: cmpl $0xb8000000, -0x8(%rax)
# DYNAMIC-NEXT: je
# DYNAMIC-NEXT: jmpq *{{.*}}(%rip)

## So is a type that a declaration states, where the declaration names an
## import, and not where it names a function of ours.
# RUN: %{link} call.obj resolved.obj sdk.lib -out:resolved.dll
# RUN: %{dis} resolved.dll | FileCheck %s --check-prefixes=THUNK,DYNAMIC
# RUN: %{link} call.obj resolved.obj ours.obj -out:ours.dll
# RUN: %{dis} ours.dll | FileCheck %s --check-prefix=CLOSED

## So is a type that a call through an open type hands back, and not while
## nothing opens the type called through.
# RUN: %{link} call.obj getter.obj keyed.obj sdk.lib -out:keyed.dll
# RUN: %{dis} keyed.dll | FileCheck %s --check-prefixes=THUNK,DYNAMIC
# RUN: %{link} call.obj keyed.obj -out:unkeyed.dll
# RUN: %{dis} unkeyed.dll | FileCheck %s --check-prefix=CLOSED

## And a type that a definition states, once an object of another producer
## refers to the definition, and not while none does.
# RUN: %{link} call.obj callback.obj calls-cb.obj -out:callback.dll
# RUN: %{dis} callback.dll | FileCheck %s --check-prefixes=THUNK,DYNAMIC
# RUN: %{link} call.obj callback.obj -out:nocallback.dll
# RUN: %{dis} nocallback.dll | FileCheck %s --check-prefix=CLOSED

## A function of the image without a prefix of ours whose address an object
## takes as the type's is compared by its address, and a match jumps to it.
# RUN: %{link} call.obj here.obj foreign.obj -out:here.dll
# RUN: %{dis} here.dll | FileCheck %s --check-prefixes=THUNK,HERE
# HERE:      leaq {{.*}}(%rip), %r10
# HERE-NEXT: cmpq %r10, %rax
# HERE-NEXT: je
# HERE-NEXT: movl $0x40, %ecx
# HERE-NEXT: int $0x29

## Where the image takes the address of code of another producer, that code
## lies last, and a closed type's mismatch gives a target in it the guard
## function and traps on any other.
# RUN: %{link} call.obj other.obj foreign.obj -out:other.dll
# RUN: %{dis} other.dll | FileCheck %s --check-prefixes=THUNK,BOUND
# BOUND:      leaq {{.*}}(%rip), %r10
# BOUND-NEXT: movq %rax, %r11
# BOUND-NEXT: subq %r10, %r11
# BOUND-NEXT: cmpq ${{.*}}, %r11
# BOUND-NEXT: jae
# BOUND-NEXT: jmpq *{{.*}}(%rip)
# BOUND:      retq

## __kcfi_typeid_<f>, which assembly names, is the type that an object
## states of f.
# RUN: %{link} call.obj taken.obj typeid.obj sdk.lib -out:typeid.dll
# RUN: llvm-objdump -s -j .rdata typeid.dll | FileCheck %s --check-prefix=TYPEID
# TYPEID: 5a000000

## AArch64's forms: the check thunk returns on a listed target, and the
## dispatch thunk branches to it through x16, which holds it.
# RUN: llvm-mc -triple=aarch64-pc-windows-msvc -filetype=obj sdk.a64.s \
# RUN:   -o sdk.a64.obj
# RUN: lld-link -machine:arm64 -dll -noentry -nodefaultlib sdk.a64.obj \
# RUN:   -export:sdk_f -export:sdk_get -out:sdk.a64.dll
# RUN: llvm-mc -triple=aarch64-pc-windows-ntposix -filetype=obj check.a64.s \
# RUN:   -o check.a64.obj
# RUN: llvm-mc -triple=aarch64-pc-windows-ntposix -filetype=obj dispatch.a64.s \
# RUN:   -o dispatch.a64.obj
# RUN: llvm-mc -triple=aarch64-pc-windows-ntposix -filetype=obj taken.s \
# RUN:   -o taken.a64.obj
# RUN: %{link} -machine:arm64 check.a64.obj taken.a64.obj sdk.a64.lib \
# RUN:   -out:check.a64.dll
# RUN: %{dis} check.a64.dll | FileCheck %s --check-prefix=A64-CHECK
# RUN: %{link} -machine:arm64 dispatch.a64.obj taken.a64.obj sdk.a64.lib \
# RUN:   -out:dispatch.a64.dll
# RUN: %{dis} dispatch.a64.dll | FileCheck %s --check-prefix=A64-DISPATCH
# A64-CHECK:      adrp x16,
# A64-CHECK-NEXT: ldr x16, [x16
# A64-CHECK-NEXT: cmp x15, x16
# A64-CHECK-NEXT: b.ne
# A64-CHECK-NEXT: ret
# A64-CHECK-NEXT: mov w0, #0x40
# A64-CHECK-NEXT: brk #0xf003
# A64-DISPATCH:      adrp x16,
# A64-DISPATCH-NEXT: ldr x16, [x16
# A64-DISPATCH-NEXT: cmp x9, x16
# A64-DISPATCH-NEXT: b.ne
# A64-DISPATCH-NEXT: br x16
# A64-DISPATCH-NEXT: mov w0, #0x40
# A64-DISPATCH-NEXT: brk #0xf003

## The part of a thunk for a target in r11 that calls the check makes a
## frame, and is a function of its own, its unwind record version 2.
# RUN: %{mc} call-va.s -o call-va.obj
# RUN: %{link} call-va.obj -out:va.dll
# RUN: llvm-readobj --unwind va.dll | FileCheck %s --check-prefix=FRAME
# FRAME:      Version: 2
# FRAME:      PrologSize: 7

#--- sdk.s
	.text
	.globl sdk_f, sdk_get
sdk_f:	retq
sdk_get:
	retq

#--- sdk.a64.s
	.text
	.globl sdk_f, sdk_get
sdk_f:	ret
sdk_get:
	ret

#--- foreign.s
	.text
	.globl foreign
foreign:
	retq

#--- calls-cb.s
	.text
	.globl calls_cb
calls_cb:
	jmp cb

#--- call.s
	.text
	.globl f
f:	callq __llvm_kcfi_dispatch_0000005a
	retq

	.section .rdata,"dr"
	.globl __guard_dispatch_icall_fptr, __guard_check_icall_fptr
__guard_dispatch_icall_fptr:
	.quad 0
__guard_check_icall_fptr:
	.quad 0

#--- check.a64.s
	.text
	.globl f
f:	bl __llvm_kcfi_check_0000005a
	ret

	.section .rdata,"dr"
	.globl __guard_dispatch_icall_fptr, __guard_check_icall_fptr
__guard_dispatch_icall_fptr:
	.quad 0
__guard_check_icall_fptr:
	.quad 0

#--- dispatch.a64.s
	.text
	.globl f
f:	bl __llvm_kcfi_dispatch_0000005a
	ret

	.section .rdata,"dr"
	.globl __guard_dispatch_icall_fptr, __guard_check_icall_fptr
__guard_dispatch_icall_fptr:
	.quad 0
__guard_check_icall_fptr:
	.quad 0

## The unit takes the address of sdk_f, whose calls are of type 0x5a.
#--- taken.s
	.link_fact sdk_f, 4, 0x5a

## The unit opens precise key 0x5a5a, of type 0x5a.
#--- open.s
	.link_fact __llvm_kcfi_extent_0000005a, 8, 0x5a5a

## What sdk_get hands back may hold key 0x5a5a.
#--- resolved.s
	.link_fact sdk_get, 6, 0x5a5a, 0x5a

## What sdk_get hands back may hold key 0x1111, of type 0x11.
#--- getter.s
	.link_fact sdk_get, 6, 0x1111, 0x11

## A call through key 0x1111 hands back key 0x5a5a.
#--- keyed.s
	.link_fact __llvm_kcfi_extent_00000011, 6, 0x1111, 0x5a5a, 0x5a

## sdk_get is a function of ours, with a type prefix.
#--- ours.s
	.text
	.globl sdk_get
	.p2align 4
	.fill 4, 1, 0x90
	.byte 0x0f, 0x1f, 0x80, 0x10, 0, 0, 0, 0xb8
	.long 0x77
sdk_get:
	retq
	.link_fact sdk_get, 0, 0

## Whoever calls cb may hand it key 0x5a5a.
#--- callback.s
	.text
	.globl cb
cb:	retq
	.link_fact cb, 6, 0x5a5a, 0x5a

## The unit takes the address of foreign, whose calls are of type 0x5a.
#--- here.s
	.link_fact foreign, 4, 0x5a

#--- other.s
	.section .rdata,"dr"
	.quad foreign

#--- typeid.s
	.section .rdata,"dr"
	.long __kcfi_typeid_sdk_f

#--- call-va.s
	.text
	.globl f
f:	callq __llvm_kcfi_dispatch_va_0000005a
	retq

	.section .rdata,"dr"
	.globl __guard_dispatch_icall_fptr, __guard_check_icall_fptr
__guard_dispatch_icall_fptr:
	.quad 0
__guard_check_icall_fptr:
	.quad 0
