## A record chain of x in the owned model, as the compiler emits it: the
## record, the place word, the base, the wide word decoded with the key, the
## select on the form, then x's guard and x through the selected base. Each
## step of the chain is a TLS_STEP, its addend stating the step, and the cmov
## writes the wide word's register. Each access also reads the thread pointer
## that the base adds the place to, r14, and says so.
        .text
        .globl  use$tp
use$tp:
        movq    __imp_x$tls@FUSED(%rip), %rax
        .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_x$tls
        .site_fact 9, 0
        movq    (%rax), %rcx
        .reloc ., IMAGE_REL_LLVM_TLS_STEP, __imp_x$tls+0
        movq    (%rcx), %rdx
        .reloc ., IMAGE_REL_LLVM_TLS_STEP, __imp_x$tls+16
        leaq    (%r14,%rdx), %rsi
        .reloc ., IMAGE_REL_LLVM_TLS_STEP, __imp_x$tls+32
        movq    (%r14,%rdx), %rdx
        movq    __imp___tp_key@FUSED(%rip), %rdi
        .reloc ., IMAGE_REL_LLVM_TLS_STEP, __imp_x$tls+48
        rorq    $17, %rdx
        .reloc ., IMAGE_REL_LLVM_TLS_STEP, __imp_x$tls+64
        .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp___tp_key
        xorq    (%rdi), %rdx
        .reloc ., IMAGE_REL_LLVM_TLS_STEP, __imp_x$tls+80
        cmpq    $0, 8(%rcx)
        .reloc ., IMAGE_REL_LLVM_TLS_STEP, __imp_x$tls+96
        cmoveq  %rsi, %rdx
        .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_x$tls
        .site_fact 9, 0
        movl    12(%rax), %ecx
        .reloc ., IMAGE_REL_LLVM_FUSED_INDEX, __imp_x$tls
        .site_fact 8, 12
        .site_fact 14, 14
        cmpb    $0, (%rdx,%rcx)
        .reloc ., IMAGE_REL_LLVM_FUSED_ACCESS, __imp_x$tls
        .site_fact 9, 0
        movl    8(%rax), %eax
        .reloc ., IMAGE_REL_LLVM_FUSED_INDEX, __imp_x$tls
        .site_fact 8, 8
        .site_fact 14, 14
        movl    (%rdx,%rax), %eax
        retq
