;; What the link needs to open a KCFI type to code without a type prefix of
;; ours travels as link facts: the type of a declared function whose address
;; the unit takes (tag 4); the types a declaration or a definition states,
;; and those a call through a type hands back, on the name of that type's
;; extent (6); and the types the unit opens, on the name of the extent of each
;; (8). A function that is only called states nothing.

; RUN: llc -mtriple=x86_64-unknown-windows-itanium < %s \
; RUN:   | FileCheck %s --check-prefix=ASM --implicit-check-not=.link_fact
; RUN: llc -mtriple=x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
; RUN: llvm-readobj --coff-link-records %t.o | FileCheck %s --check-prefix=OBJ
; RUN: %if aarch64-registered-target %{ llc -mtriple=aarch64-pc-windows-ntposix < %s \
; RUN:   | FileCheck %s --check-prefix=ASM --implicit-check-not=.link_fact %}
;; Nothing of another environment states them.
; RUN: llc -mtriple=x86_64-pc-windows-msvc < %s \
; RUN:   | FileCheck %s --allow-empty --implicit-check-not=.link_fact \
; RUN:   --check-prefix=NONE
; NONE-NOT: __llvm_kcfi_extent_

; ASM: .link_fact taken, 4, 90
; ASM: .link_fact get, 6, 4660, 18
; ASM: .link_fact cb, 6, 4660, 18
; ASM: .link_fact __llvm_kcfi_extent_0000005a, 8, 23130
; ASM: .link_fact __llvm_kcfi_extent_00000011, 6, 4369, 23130, 90

; OBJ:      Symbol: taken ({{.*}})
; OBJ-NEXT: Tag: TypeTaken (0x4)
; OBJ:      Symbol: get ({{.*}})
; OBJ-NEXT: Tag: TypeFlow (0x6)
; OBJ:      Symbol: cb ({{.*}})
; OBJ-NEXT: Tag: TypeFlow (0x6)
; OBJ:      Symbol: __llvm_kcfi_extent_0000005a ({{.*}})
; OBJ-NEXT: Tag: TypeOpen (0x8)
; OBJ:      Symbol: __llvm_kcfi_extent_00000011 ({{.*}})
; OBJ-NEXT: Tag: TypeFlow (0x6)

declare void @taken(i32) !kcfi_type !0
declare void @called(i32) !kcfi_type !0
declare ptr @get() !kcfi_flow !1

define void @cb(ptr %p) !kcfi_flow !1 {
  ret void
}

@slot = global ptr @taken

define void @use() {
  call void @called(i32 1)
  %f = call ptr @get()
  ret void
}

!kcfi.open = !{!2}
!kcfi.flows = !{!3}

!0 = !{i32 90}
!1 = !{i64 4660, i64 18}
!2 = !{i64 23130, i64 90}
!3 = !{i64 4369, i64 17, i64 23130, i64 90}
