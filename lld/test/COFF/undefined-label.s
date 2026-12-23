# REQUIRES: x86

## A reference is reported in the function that holds it, never in a typed
## object's label, which marks a point inside that function.

# RUN: llvm-mc -triple=x86_64-windows-itanium -filetype=obj %s -o %t.obj
# RUN: not lld-link -dll -noentry -include:f %t.obj -out:%t.dll 2>&1 \
# RUN:   | FileCheck %s

# CHECK:      undefined symbol: g
# CHECK-NEXT: >>> referenced by {{.*}}.obj:(f)

  .text
  .globl f
f:
  nop
  .def inside
  .scl 6
  .endef
inside:
  callq g
  retq
