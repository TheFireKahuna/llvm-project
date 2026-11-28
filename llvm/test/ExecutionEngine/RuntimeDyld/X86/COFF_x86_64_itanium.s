# RUN: rm -rf %t && mkdir -p %t
# RUN: llvm-mc -triple=x86_64-windows-itanium -filetype=obj -o %t/COFF_x86_64_itanium.o %s
# RUN: llvm-readobj -r %t/COFF_x86_64_itanium.o | FileCheck %s --check-prefix=TYPES
# RUN: llvm-rtdyld -triple=x86_64-pc-win32 -dummy-extern ext=0x1234 -verify \
# RUN:   -check=%s %t/COFF_x86_64_itanium.o

## The JIT applies the relocation types of a Windows Itanium object by their
## fields, as the plain types they refine.

# TYPES: IMAGE_REL_LLVM_BRANCH32 f
# TYPES: IMAGE_REL_LLVM_LEA f
# TYPES: IMAGE_REL_LLVM_MEM_LOAD __imp_ext
# TYPES: IMAGE_REL_LLVM_MEM_CALL __imp_ext

	.text
	.globl	main
main:
call:
	callq	f
# rtdyld-check: decode_operand(call, 0) = f-next_pc(call)
lea:
	leaq	f+8(%rip), %rax
# rtdyld-check: decode_operand(lea, 4) = f+8-next_pc(lea)
load:
	movq	__imp_ext(%rip), %rax
# rtdyld-check: decode_operand(load, 4) = \
# rtdyld-check:   stub_addr(COFF_x86_64_itanium.o/.text, __imp_ext)-next_pc(load)
mem:
	callq	*__imp_ext(%rip)
# rtdyld-check: decode_operand(mem, 3) = \
# rtdyld-check:   stub_addr(COFF_x86_64_itanium.o/.text, __imp_ext)-next_pc(mem)
	retq

	.section	.text$f,"xr"
	.globl	f
f:
	retq
