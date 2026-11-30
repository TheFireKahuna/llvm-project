// A Windows Itanium or NT-POSIX object states, in the type of each external
// or weak external symbol, the symbol's visibility, and of a definition
// whether it is exported, link-once or unique, and whether its name states
// an export: a version that .symver names, or an alias at an offset into an
// external definition. A reference states its visibility too, and a
// declaration that nothing refers to has no symbol. The default of a weak
// symbol is hidden. The assembler prints what it parses, and YAML carries the
// bits.

// RUN: llvm-mc -filetype=obj -triple x86_64-unknown-windows-itanium %s -o %t.o
// RUN: llvm-readobj --symbols %t.o \
// RUN:   | FileCheck %s --implicit-check-not=unused
// RUN: %if aarch64-registered-target %{ llvm-mc -filetype=obj -triple aarch64-unknown-windows-ntposix %s \
// RUN:   | llvm-readobj --symbols - | FileCheck %s --implicit-check-not=unused %}
// RUN: llvm-objdump -t %t.o | FileCheck %s --check-prefix=DUMP
// RUN: llvm-mc -triple x86_64-unknown-windows-itanium %s \
// RUN:   | FileCheck %s --check-prefix=ASM
// RUN: obj2yaml %t.o | yaml2obj -o %t.yaml.o
// RUN: llvm-readobj --symbols %t.yaml.o \
// RUN:   | FileCheck %s --implicit-check-not=unused

// No other COFF object states any of it.
// RUN: not llvm-mc -filetype=obj -triple x86_64-pc-windows-msvc %s \
// RUN:   -o /dev/null 2>&1 | FileCheck %s --check-prefix=OTHER
// OTHER: error: unable to emit symbol attribute

// A reference states no definition's flag, an exported symbol is not hidden,
// and only a variable of default visibility is unique.
// RUN: not llvm-mc -filetype=obj -triple x86_64-unknown-windows-itanium \
// RUN:   -defsym=ERR=1 %s -o /dev/null 2>&1 | FileCheck %s --check-prefix=ERR
// ERR-DAG: error: symbol 'exported_reference' states a visibility or an export that its definition, or its lack of one, cannot have
// ERR-DAG: error: symbol 'exported_hidden' states a visibility or an export that its definition, or its lack of one, cannot have
// ERR-DAG: error: symbol 'unique_protected' states a visibility or an export that its definition, or its lack of one, cannot have
// ERR-DAG: error: symbol 'unique_function' states a visibility or an export that its definition, or its lack of one, cannot have

    .data
    .globl plain
plain:
    .long 0

    .globl hid
    .hidden hid
hid:
    .long 0

    .protected prot
    .exported prot
    .globl prot
prot:
    .long 0

    .globl once
    .weak_def_can_be_hidden once
once:
    .long 0

    .globl uniq
    .gnu_unique uniq
uniq:
    .long 0

// The later statement of a visibility replaces the earlier one.
    .globl changed
    .hidden changed
    .protected changed
changed:
    .long 0

    .weak wk
    .exported wk
wk:
    .long 0

    .hidden reference
    .quad reference
    .hidden unused
    .protected unused

    .globl obj
obj:
    .quad 0
    .globl obj$so4
    obj$so4 = obj + 4
    .globl obj_alias
    obj_alias = obj
    .symver obj, obj@V1

.ifdef ERR
    .exported exported_reference
    .quad exported_reference

    .globl exported_hidden
    .hidden exported_hidden
    .exported exported_hidden
exported_hidden:
    .long 0

    .globl unique_protected
    .protected unique_protected
    .gnu_unique unique_protected
unique_protected:
    .long 0

    .text
    .def unique_function; .scl 2; .type 32; .endef
    .globl unique_function
    .gnu_unique unique_function
unique_function:
    ret
.endif

// CHECK:      Name: plain
// CHECK:      ComplexType: Null (0x0)
// CHECK-NEXT: StorageClass: External (0x2)

// CHECK:      Name: hid
// CHECK:      ComplexType: Null (0x0)
// CHECK-NEXT: Visibility [ (0x200)
// CHECK-NEXT:   Hidden (0x200)
// CHECK-NEXT: ]
// CHECK-NEXT: StorageClass: External (0x2)

// CHECK:      Name: prot
// CHECK:      Visibility [ (0x700)
// CHECK-NEXT:   Exported (0x400)
// CHECK-NEXT:   Protected (0x300)
// CHECK-NEXT: ]
// CHECK-NEXT: StorageClass: External (0x2)

// CHECK:      Name: once
// CHECK:      Visibility [ (0x800)
// CHECK-NEXT:   LinkOnce (0x800)
// CHECK-NEXT: ]

// CHECK:      Name: uniq
// CHECK:      Visibility [ (0x1000)
// CHECK-NEXT:   Unique (0x1000)
// CHECK-NEXT: ]

// CHECK:      Name: changed
// CHECK:      Visibility [ (0x300)
// CHECK-NEXT:   Protected (0x300)
// CHECK-NEXT: ]

// CHECK:      Name: wk
// CHECK:      Visibility [ (0x400)
// CHECK-NEXT:   Exported (0x400)
// CHECK-NEXT: ]
// CHECK-NEXT: StorageClass: WeakExternal (0x69)
// CHECK:        Linked: .weak.wk.default.plain

// CHECK:      Name: .weak.wk.default.plain
// CHECK:      Visibility [ (0x200)
// CHECK-NEXT:   Hidden (0x200)
// CHECK-NEXT: ]
// CHECK-NEXT: StorageClass: External (0x2)

// CHECK:      Name: reference
// CHECK:      Section: IMAGE_SYM_UNDEFINED (0)
// CHECK:      Visibility [ (0x200)
// CHECK-NEXT:   Hidden (0x200)
// CHECK-NEXT: ]
// CHECK-NEXT: StorageClass: External (0x2)

// CHECK:      Name: obj$so4
// CHECK:      ComplexType: Null (0x0)
// CHECK-NEXT: Visibility [ (0x2000)
// CHECK-NEXT:   NamedExport (0x2000)
// CHECK-NEXT: ]
// CHECK:      Name: obj_alias
// CHECK:      ComplexType: Null (0x0)
// CHECK-NEXT: StorageClass: External (0x2)
// CHECK:      Name: obj@V1
// CHECK:      ComplexType: Null (0x0)
// CHECK-NEXT: Visibility [ (0x2000)
// CHECK-NEXT:   NamedExport (0x2000)
// CHECK-NEXT: ]

// The bits are in the type as it is dumped raw.
// DUMP-DAG: (ty   0)(scl   2) (nx 0) 0x{{[0-9a-f]+}} plain{{$}}
// DUMP-DAG: (ty 200)(scl   2) (nx 0) 0x{{[0-9a-f]+}} hid{{$}}
// DUMP-DAG: (ty 700)(scl   2) (nx 0) 0x{{[0-9a-f]+}} prot{{$}}
// DUMP-DAG: (ty 800)(scl   2) (nx 0) 0x{{[0-9a-f]+}} once{{$}}
// DUMP-DAG: (ty 1000)(scl   2) (nx 0) 0x{{[0-9a-f]+}} uniq{{$}}
// DUMP-DAG: (ty 400)(scl  69) (nx 1) 0x{{[0-9a-f]+}} wk{{$}}
// DUMP-DAG: (ty 200)(scl   2) (nx 0) 0x00000000 reference{{$}}
// DUMP-DAG: (ty   0)(scl   2) (nx 0) 0x{{[0-9a-f]+}} obj{{$}}
// DUMP-DAG: (ty 2000)(scl   2) (nx 0) 0x{{[0-9a-f]+}} obj$so4{{$}}
// DUMP-DAG: (ty   0)(scl   2) (nx 0) 0x{{[0-9a-f]+}} obj_alias{{$}}
// DUMP-DAG: (ty 2000)(scl   2) (nx 0) 0x{{[0-9a-f]+}} obj@V1{{$}}

// ASM:      .hidden hid
// ASM:      .protected prot
// ASM-NEXT: .exported prot
// ASM:      .weak_def_can_be_hidden once
// ASM:      .gnu_unique uniq
// ASM:      .hidden changed
// ASM-NEXT: .protected changed
// ASM:      .weak wk
// ASM-NEXT: .exported wk
// ASM:      .hidden reference
// ASM:      .hidden unused
// ASM-NEXT: .protected unused
