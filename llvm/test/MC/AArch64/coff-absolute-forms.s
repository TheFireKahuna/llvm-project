// RUN: llvm-mc -triple aarch64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --coff-link-records %t.o | FileCheck %s
// RUN: llvm-mc -triple aarch64-pc-windows-ntposix -filetype=obj %s -o %t.n.o
// RUN: llvm-readobj -r --coff-link-records %t.n.o | FileCheck %s

// On Windows Itanium and NT-POSIX an adr, a literal load of an address and
// an adrp with an offset that its low parts hold state, by a SiteFactForm
// on their relocation, the form the linker writes where the address is an
// import's: the adrp and the ldr of the linker's word of it, PAGEBASE_REL21
// and PAGEOFFSET_12L that the linker applies against the word, into the
// instruction's register, and for an adr the add of its offset. A literal
// load states its literal, LDR_LITERAL, whose word holds the address. An
// adrp with no offset, or with one its low parts do not hold, states none.

// CHECK:      Section ({{[0-9]+}}) .text {
// CHECK-NEXT:   0x0 IMAGE_REL_ARM64_REL21 g
// CHECK-NEXT:   0x4 IMAGE_REL_ARM64_REL21 g
// CHECK-NEXT:   0x8 IMAGE_REL_ARM64_PAGEBASE_REL21 g
// CHECK-NEXT:   0xC IMAGE_REL_ARM64_PAGEOFFSET_12A g
// CHECK-NEXT:   0x10 IMAGE_REL_ARM64_PAGEBASE_REL21 g
// CHECK-NEXT:   0x14 IMAGE_REL_ARM64_PAGEOFFSET_12A g
// CHECK-NEXT:   0x18 IMAGE_REL_ARM64_PAGEBASE_REL21 g
// CHECK-NEXT:   0x1C IMAGE_REL_ARM64_PAGEOFFSET_12A g
// CHECK-NEXT:   0x20 IMAGE_REL_LLVM_LDR_LITERAL {{.+}}
// CHECK-NEXT:   0x28 IMAGE_REL_ARM64_ADDR64 g
// CHECK-NEXT: }

// CHECK:      Kind: SiteForms
// CHECK-NEXT: insn(0x0004) 00 00 00 90 insn(0x0007) 00 00 40 f9
// CHECK-NEXT: insn(0x0004) 01 00 00 90 insn(0x0007) 21 00 40 f9 21 20 00 91
// CHECK-NEXT: insn(0x0004) 02 00 00 90 insn(0x0007) 42 00 40 f9
// CHECK-NEXT: insn(0x0004) 05 00 00 90 insn(0x0007) a5 00 40 f9
// CHECK-NOT:  insn(

  adr x0, g
  adr x1, g+8
  adrp x2, g+8
  add x6, x2, :lo12:g+8
  adrp x3, g
  add x7, x3, :lo12:g
  adrp x4, g+0x1008
  add x8, x4, :lo12:g+0x1008
  ldr x5, =g
  ret
