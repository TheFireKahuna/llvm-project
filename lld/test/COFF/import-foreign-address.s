# REQUIRES: x86

## Beside a typed object, another producer's REL32 in code against an
## imported function keeps the import's stub where the opcode before its
## field is a call or a jump, or where the object's tables show that it takes
## no address. Any other may take the address, an error unless
## -ignore-function-address-equality names the object, its archive or none,
## which gives every field of the object the stub's address. A field with no
## room for a load holds the stub's address, with a warning, and a memory
## operand that an immediate follows accesses the stub, with another.

# RUN: rm -rf %t && split-file %s %t && cd %t
# DEFINE: %{mc} = llvm-mc -filetype=obj -triple=x86_64-windows-msvc
# DEFINE: %{link} = lld-link -dll -noentry -include:main imp.lib fork.obj \
# DEFINE:   -out:out.dll
# DEFINE: %{dump} = llvm-objdump -d out.dll > out.txt && \
# DEFINE:   llvm-readobj --coff-basereloc out.dll >> out.txt && \
# DEFINE:   FileCheck %s < out.txt

# RUN: lld-link -machine:x64 -def:imp.def -out:imp.lib
# RUN: llvm-mc -filetype=obj -triple=x86_64-windows-itanium fork.s -o fork.obj

# RUN: %{mc} branch.s -o branch.obj
# RUN: %{link} branch.obj 2>&1 | count 0
# RUN: %{dump} --check-prefix=BRANCH
# BRANCH:      e8 {{.*}} callq 0x[[#%x,THUNK:]]
# BRANCH-NEXT: e9 {{.*}} jmp 0x[[#THUNK]]
# BRANCH-NEXT: 0f 84 {{.*}} je 0x[[#THUNK]]
# BRANCH:      [[#THUNK]]: ff 25
# BRANCH:      BaseReloc [
# BRANCH-NEXT: ]

# RUN: %{mc} site.s -o site.obj
# RUN: rm -f lib.lib && llvm-lib -out:lib.lib site.obj
# RUN: not %{link} site.obj 2>&1 | FileCheck %s --check-prefix=ERR \
# RUN:   -DOBJ=site.obj -DIN=site.obj
# RUN: not %{link} lib.lib 2>&1 | FileCheck %s --check-prefix=ERR \
# RUN:   -DOBJ='lib.lib(site.obj)' -DIN=lib.lib
# RUN: not %{link} site.obj -ignore-function-address-equality:branch.obj \
# RUN:   2>&1 | FileCheck %s --check-prefix=ERR -DOBJ=site.obj -DIN=site.obj
# ERR:     error: [[OBJ]]: .text+0x3: {{.*}} may take the address of fn, which imp.dll provides, and its object states nothing that shows it does not; declare fn dllimport, or in assembly use __imp_fn, or give the object this image's address of fn, which does not compare equal to the function's, with -ignore-function-address-equality:[[IN]]
# ERR-NOT: error:

# RUN: %{link} site.obj -ignore-function-address-equality:SITE.obj
# RUN: %{dump} --check-prefix=THUNK
# RUN: %{link} lib.lib -ignore-function-address-equality:lib.lib
# RUN: %{dump} --check-prefix=THUNK
# RUN: %{link} site.obj -ignore-function-address-equality
# RUN: %{dump} --check-prefix=THUNK
# THUNK:      48 8d 05 {{.*}} leaq {{.*}}(%rip), %rax
# THUNK-NEXT: e8 {{.*}} callq
# THUNK:      Type: DIR64

## .unqRlcs lists each site that takes an address, and no other takes one.
# RUN: %{mc} listed.s -o listed.obj
# RUN: not %{link} listed.obj 2>&1 | FileCheck %s --check-prefix=LISTED
# LISTED:     error: listed.obj: .text+0x3: {{.*}} may take the address of fn,
# LISTED-NOT: error:

## In a guarded object of cl.exe's compiler, a function that .gfids$y does
## not list has no address taken; of another producer the table proves
## nothing.
# RUN: %{mc} --defsym ID=1 tabled.s -o tabled.obj
# RUN: not %{link} tabled.obj 2>&1 | FileCheck %s --check-prefix=TABLED
# RUN: %{mc} --defsym ID=0 tabled.s -o unknown.obj
# RUN: not %{link} unknown.obj 2>&1 | FileCheck %s --check-prefix=UNKNOWN
# TABLED:      error: tabled.obj: .text+0xa: {{.*}} may take the address of fn2,
# TABLED-NOT:  error:
# UNKNOWN:     error: unknown.obj: .text+0x3: {{.*}} may take the address of fn,
# UNKNOWN:     error: unknown.obj: .text+0xa: {{.*}} may take the address of fn2,

# RUN: %{mc} room.s -o room.obj
# RUN: %{link} room.obj 2>&1 | FileCheck %s --check-prefix=ROOM
# RUN: %{link} room.obj -ignore-function-address-equality 2>&1 | count 0
# ROOM: warning: room.obj: .data+0x0: {{.*}} holds the address of fn, which imp.dll provides, in a field with no room for a load of it: it holds this image's address of fn, which does not compare equal to the function's
# ROOM: warning: room.obj: .data+0x4: {{.*}} holds the address of fn,

## A memory operand that an immediate follows takes no address: it keeps the
## stub, whose bytes it accesses, with a warning.
# RUN: %{mc} reads.s -o reads.obj
# RUN: %{link} reads.obj 2>&1 | FileCheck %s --check-prefix=READS
# RUN: %{dump} --check-prefix=READS-STUB
# READS: warning: reads.obj: .text+0x2: {{.*}} accesses the bytes of fn, which imp.dll provides, in a memory operand with an immediate: it accesses this image's code for fn, not the function's
# READS-STUB:      80 3d {{.*}} cmpb {{.*}}(%rip) {{.*}}# 0x[[#%x,STUB:]]
# READS-STUB:      [[#STUB]]: ff 25

#--- imp.def
LIBRARY imp.dll
EXPORTS
fn
fn2

#--- fork.s
.data
  .quad 0

#--- branch.s
.text
.globl main
main:
  callq fn
  jmp fn
  je fn
  retq
.data
  .quad fn

#--- site.s
.text
.globl main
main:
  leaq fn(%rip), %rax
  callq fn
  retq
.data
  .quad fn

#--- listed.s
.text
.globl main
main:
  leaq fn(%rip), %rax
  movq fn(%rip), %rax
  retq
## .text is section 1, and has one such site.
.section .unqRlcs,"n"
  .long 1, 1, 3

#--- tabled.s
.if ID
"@comp.id" = 0x01048da7
.endif
"@feat.00" = 0x800
.def fn; .scl 2; .type 32; .endef
.def fn2; .scl 2; .type 32; .endef
.text
.globl main
main:
  movq fn(%rip), %rax
  movq fn2(%rip), %rax
  retq
.section .gfids$y,"dr"
  .symidx fn2

#--- reads.s
.text
.globl main
main:
  cmpb $0xcc, fn(%rip)
  retq

#--- room.s
.text
.globl main
main:
  retq
.data
  .rva fn
  .long fn - .
