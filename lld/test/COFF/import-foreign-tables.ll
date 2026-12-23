; REQUIRES: x86

;; Beside a typed object, another producer's address-significance table
;; vouches that a function it does not list has no address taken where the
;; object's CodeView states that no function of it has inline assembly; with
;; inline assembly, or with no CodeView, it vouches for nothing.

; RUN: rm -rf %t && split-file %s %t && cd %t
; DEFINE: %{llc} = llc -mtriple=x86_64-windows-msvc -filetype=obj -addrsig
; DEFINE: %{link} = lld-link -dll -noentry -include:main imp.lib fork.obj \
; DEFINE:   -out:out.dll

; RUN: lld-link -machine:x64 -def:imp.def -out:imp.lib
; RUN: llvm-mc -filetype=obj -triple=x86_64-windows-itanium fork.s -o fork.obj

; RUN: cat base.ll plain.ll | %{llc} -o plain.obj
; RUN: not %{link} plain.obj 2>&1 | FileCheck %s --check-prefix=PLAIN
; PLAIN:     error: plain.obj: .text+0xa: {{.*}} may take the address of fn2,
; PLAIN-NOT: error:

; RUN: cat base.ll asm.ll | %{llc} -o asm.obj
; RUN: not %{link} asm.obj 2>&1 | FileCheck %s --check-prefix=ALL -DOBJ=asm.obj
; RUN: cat base.ll nodebug.ll | %{llc} -o nodebug.obj
; RUN: not %{link} nodebug.obj 2>&1 | FileCheck %s --check-prefix=ALL \
; RUN:   -DOBJ=nodebug.obj
; ALL: error: [[OBJ]]: .text+0x3: {{.*}} may take the address of fn,
; ALL: error: [[OBJ]]: .text+0xa: {{.*}} may take the address of fn2,

;--- imp.def
LIBRARY imp.dll
EXPORTS
fn
fn2

;--- fork.s
.data
  .quad 0

;--- base.ll
;; Module assembly, which no function's record describes, reads both
;; functions' bytes; the table lists fn2 alone.
module asm ".def fn; .scl 2; .type 32; .endef"
module asm ".def fn2; .scl 2; .type 32; .endef"
module asm ".text"
module asm "movq fn(%rip), %rax"
module asm "movq fn2(%rip), %rax"

@p = global ptr @fn2

declare void @fn2()

;--- plain.ll
define void @main() !dbg !4 {
  ret void
}

!llvm.dbg.cu = !{!2}
!llvm.module.flags = !{!0, !1}
!0 = !{i32 2, !"CodeView", i32 1}
!1 = !{i32 2, !"Debug Info Version", i32 3}
!2 = distinct !DICompileUnit(language: DW_LANG_C99, file: !3, producer: "clang", emissionKind: FullDebug)
!3 = !DIFile(filename: "t.c", directory: "/")
!4 = distinct !DISubprogram(name: "main", scope: !3, file: !3, line: 1, type: !5, unit: !2, spFlags: DISPFlagDefinition)
!5 = !DISubroutineType(types: !{null})

;--- asm.ll
define void @main() !dbg !4 {
  call void asm sideeffect "nop", ""()
  ret void
}

!llvm.dbg.cu = !{!2}
!llvm.module.flags = !{!0, !1}
!0 = !{i32 2, !"CodeView", i32 1}
!1 = !{i32 2, !"Debug Info Version", i32 3}
!2 = distinct !DICompileUnit(language: DW_LANG_C99, file: !3, producer: "clang", emissionKind: FullDebug)
!3 = !DIFile(filename: "t.c", directory: "/")
!4 = distinct !DISubprogram(name: "main", scope: !3, file: !3, line: 1, type: !5, unit: !2, spFlags: DISPFlagDefinition)
!5 = !DISubroutineType(types: !{null})

;--- nodebug.ll
define void @main() {
  ret void
}
