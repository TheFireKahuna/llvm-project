;; On Windows Itanium and NT-POSIX each symbol states its visibility, as on
;; ELF, and a definition states in its symbol that it is dllexport, that only
;; the units that use it emit it, that it is unique in the process, or that
;; its name states an export, from which the linker tells what an image
;; exports. No directive exports anything. A declaration states its
;; visibility too, and has a symbol only where something refers to it.

; RUN: llc -mtriple=x86_64-unknown-windows-itanium < %s | FileCheck %s \
; RUN:   --check-prefix=ASM --implicit-check-not=export: \
; RUN:   --implicit-check-not='.gnu_unique uniq_prot' \
; RUN:   --implicit-check-not='.weak_def_can_be_hidden inst_fn'
; RUN: llc -mtriple=x86_64-unknown-windows-itanium -filetype=obj < %s -o %t.o
; RUN: llvm-objdump -t %t.o | FileCheck %s --check-prefix=SYM \
; RUN:   --implicit-check-not=unused
; RUN: %if aarch64-registered-target %{ llc -mtriple=aarch64-pc-windows-ntposix -filetype=obj < %s -o %t.a64.o %}
; RUN: %if aarch64-registered-target %{ llvm-objdump -t %t.a64.o \
; RUN:   | FileCheck %s --check-prefix=SYM --implicit-check-not=unused %}
; RUN: opt -mtriple=x86_64-unknown-windows-itanium %s -o %t.bc
; RUN: llvm-lto2 dump-symtab %t.bc | FileCheck %s --check-prefix=SYMTAB

;; Any other Windows target exports by a directive and states no visibility.
; RUN: llc -mtriple=x86_64-pc-windows-msvc < %s | FileCheck %s \
; RUN:   --check-prefix=MSVC --implicit-check-not=.hidden \
; RUN:   --implicit-check-not=.protected --implicit-check-not=.exported \
; RUN:   --implicit-check-not=.weak_def_can_be_hidden \
; RUN:   --implicit-check-not=.gnu_unique
; MSVC-DAG: .ascii " /EXPORT:exp_fn"
; MSVC-DAG: .ascii " /EXPORT:exp_var,DATA"

; ASM-DAG: .hidden hid_fn{{$}}
; ASM-DAG: .protected prot_fn{{$}}
; ASM-DAG: .exported exp_fn{{$}}
; ASM-DAG: .weak_def_can_be_hidden once_fn{{$}}
; ASM-DAG: .exported inst_fn{{$}}
; ASM-DAG: .hidden hid_var{{$}}
; ASM-DAG: .protected prot_var{{$}}
; ASM-DAG: .exported exp_var{{$}}
; ASM-DAG: .protected exp_prot_var{{$}}
; ASM-DAG: .exported exp_prot_var{{$}}
; ASM-DAG: .weak_def_can_be_hidden once_var{{$}}
; ASM-DAG: .weak_def_can_be_hidden uniq_var{{$}}
; ASM-DAG: .gnu_unique uniq_var{{$}}
; ASM-DAG: .protected uniq_prot{{$}}
; ASM-DAG: .weak_def_can_be_hidden once_alias{{$}}
; ASM-DAG: .exported exp_alias{{$}}
; ASM-DAG: .hidden hid_decl{{$}}
; ASM-DAG: .hidden unused_hid_decl{{$}}
; ASM-DAG: .hidden hid_decl_fn{{$}}
; ASM-DAG: .protected unused_prot_decl_fn{{$}}

;; The type of a function is 0x20, to which the visibility adds 0x200 for
;; hidden and 0x300 for protected, and a definition 0x400 where it is
;; exported, 0x800 where it is link-once, 0x1000 where it is unique and
;; 0x2000 where its name states an export: an alias at an offset into a
;; definition, and a version that .symver names. A weak definition's
;; default is hidden.
; SYM-DAG: (ty  20)(scl   2) (nx {{[0-9]}}) 0x{{[0-9a-f]+}} def_fn{{$}}
; SYM-DAG: (ty 220)(scl   2) (nx {{[0-9]}}) 0x{{[0-9a-f]+}} hid_fn{{$}}
; SYM-DAG: (ty 320)(scl   2) (nx {{[0-9]}}) 0x{{[0-9a-f]+}} prot_fn{{$}}
; SYM-DAG: (ty 420)(scl   2) (nx {{[0-9]}}) 0x{{[0-9a-f]+}} exp_fn{{$}}
; SYM-DAG: (ty 820)(scl   2) (nx {{[0-9]}}) 0x{{[0-9a-f]+}} once_fn{{$}}
; SYM-DAG: (ty 420)(scl   2) (nx {{[0-9]}}) 0x{{[0-9a-f]+}} inst_fn{{$}}
; SYM-DAG: (ty   0)(scl   2) (nx 0) 0x{{[0-9a-f]+}} def_var{{$}}
; SYM-DAG: (ty 200)(scl   2) (nx 0) 0x{{[0-9a-f]+}} hid_var{{$}}
; SYM-DAG: (ty 300)(scl   2) (nx 0) 0x{{[0-9a-f]+}} prot_var{{$}}
; SYM-DAG: (ty 400)(scl   2) (nx 0) 0x{{[0-9a-f]+}} exp_var{{$}}
; SYM-DAG: (ty 700)(scl   2) (nx 0) 0x{{[0-9a-f]+}} exp_prot_var{{$}}
; SYM-DAG: (ty 800)(scl   2) (nx 0) 0x{{[0-9a-f]+}} once_var{{$}}
; SYM-DAG: (ty 1800)(scl   2) (nx 0) 0x{{[0-9a-f]+}} uniq_var{{$}}
; SYM-DAG: (ty 300)(scl   2) (nx 0) 0x{{[0-9a-f]+}} uniq_prot{{$}}
; SYM-DAG: (ty   0)(scl  69) (nx 1) 0x{{[0-9a-f]+}} weak_var{{$}}
; SYM-DAG: (ty 200)(scl   2) (nx 0) 0x{{[0-9a-f]+}} .weak.weak_var.default.{{.*}}
; SYM-DAG: (ty 800)(scl   2) (nx 0) 0x{{[0-9a-f]+}} once_alias{{$}}
; SYM-DAG: (ty 400)(scl   2) (nx 0) 0x{{[0-9a-f]+}} exp_alias{{$}}
; SYM-DAG: (sec  0)(fl 0x00)(ty 200)(scl   2) (nx 0) 0x00000000 hid_decl{{$}}
; SYM-DAG: (sec  0)(fl 0x00)(ty 2{{[02]}}0)(scl   2) (nx 0) 0x00000000 hid_decl_fn{{$}}
; SYM-DAG: (ty 2000)(scl   2) (nx 0) 0x{{[0-9a-f]+}} pair$so4{{$}}
; SYM-DAG: (ty 20{{[02]}}0)(scl   2) (nx 0) 0x{{[0-9a-f]+}} def_fn@V1{{$}}

;; The bitcode's symbol table states the same.
; SYMTAB:      {{[-A-Z]+}} pair$so4{{$}}
; SYMTAB-NEXT: symbol named-export{{$}}
; SYMTAB:      {{[-A-Z]+}} def_fn@V1{{$}}
; SYMTAB-NEXT: symbol named-export{{$}}

module asm ".symver def_fn, def_fn@V1"

$once_var = comdat any
$uniq_var = comdat any
$uniq_prot = comdat any
$once_fn = comdat any
$inst_fn = comdat any

@def_var = global i32 1
@hid_var = hidden global i32 2
@prot_var = protected global i32 3
@exp_var = dllexport global i32 4
@exp_prot_var = protected dllexport global i32 5
@once_var = linkonce_odr global i32 6, comdat
@uniq_var = linkonce_odr global i32 7, comdat #0
;; Only a variable of default visibility is unique.
@uniq_prot = weak_odr protected global i32 8, comdat #0
@weak_var = weak global i32 9
@hid_decl = external hidden global i32
@unused_hid_decl = external hidden global i32

;; An alias of a link-once definition is link-once.
@once_alias = alias i32, ptr @once_var
@exp_alias = dllexport alias i32, ptr @def_var
@pair = global [2 x i32] zeroinitializer
@pair$so4 = alias i8, getelementptr (i8, ptr @pair, i64 4)

define void @def_fn() {
  ret void
}

define hidden void @hid_fn() {
  ret void
}

define protected void @prot_fn() {
  ret void
}

define dllexport void @exp_fn() {
  ret void
}

define linkonce_odr void @once_fn() comdat {
  ret void
}

;; An explicit instantiation is no link-once definition.
define weak_odr dllexport void @inst_fn() comdat {
  ret void
}

declare hidden void @hid_decl_fn()
declare protected void @unused_prot_decl_fn()

define ptr @use() {
  call void @hid_decl_fn()
  ret ptr @hid_decl
}

attributes #0 = { "gnu-unique" }
