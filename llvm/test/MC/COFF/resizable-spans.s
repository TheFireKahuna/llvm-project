// RUN: llvm-mc -triple x86_64-unknown-windows-itanium -filetype=obj %s -o %t.o
// RUN: llvm-readobj -r --symbols --coff-link-records -x .xdata %t.o | \
// RUN:   FileCheck %s --implicit-check-not=Label
// RUN: llvm-objdump -d -j .text -j '.text$loop' %t.o | \
// RUN:   FileCheck %s --check-prefix=DIS
// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -filetype=obj %s -o %t.n.o
// RUN: llvm-readobj -r --symbols --coff-link-records -x .xdata %t.n.o | \
// RUN:   FileCheck %s --implicit-check-not=Label

// On Windows Itanium and NT-POSIX every section the linker may resize states
// in its spans each field whose value its layout may change, and no label
// carries a value. The bytes are as compiled. A jump to a point of its
// section is final where it reaches with every site between at its longest;
// otherwise it is a site, which a SpanJump32 states with its op and width:
// operand op + 46 * width, the width 0 for the linker's and long in the
// object, 1 for the linker's and short, 2 for final. An instruction with a
// one-byte distance only counts 0 the linker's and 1 final.

// CHECK:      Relocations [
// CHECK-NEXT:   Section ({{[0-9]+}}) .text {
// CHECK-NEXT:     0x4 IMAGE_REL_LLVM_MEM_CALL __imp_g
// CHECK-NEXT:     0xA IMAGE_REL_LLVM_INSERT - (0)
// CHECK-NEXT:     0xC IMAGE_REL_LLVM_REL32_INSN ext
// CHECK-NEXT:     0x8F IMAGE_REL_LLVM_MEM_CALL __imp_g
// CHECK-NEXT:     0x114 IMAGE_REL_LLVM_MEM_CALL __imp_g
// CHECK-NEXT:   }
// CHECK-NEXT:   Section ({{[0-9]+}}) .text$loop {
// CHECK-NEXT:     0x3 IMAGE_REL_LLVM_INSERT - (0)
// CHECK-NEXT:     0x5 IMAGE_REL_LLVM_REL32_INSN ext
// CHECK-NEXT:   }
// CHECK-NEXT:   Section ({{[0-9]+}}) .text$zf {
// CHECK-NEXT:     0x3 IMAGE_REL_LLVM_INSERT - (0)
// CHECK-NEXT:     0x5 IMAGE_REL_LLVM_REL32_INSN ext
// CHECK-NEXT:   }
// CHECK-NEXT:   Section ({{[0-9]+}}) .text$ecx {
// CHECK-NEXT:     0x6 IMAGE_REL_LLVM_INSERT - (0)
// CHECK-NEXT:     0x8 IMAGE_REL_LLVM_REL32_INSN ext
// CHECK-NEXT:   }
// CHECK-NEXT:   Section ({{[0-9]+}}) .text$fold {
// CHECK-NEXT:     0x6 IMAGE_REL_LLVM_MEM_CALL __imp_g
// CHECK-NEXT:   }

// A jump to another section is a relocation: JUMP32 where at most an 8-bit
// reach of bytes that stay lies between it and an end of its section, so
// that the linker may narrow it, and BRANCH32 otherwise.
// CHECK-NEXT:   Section ({{[0-9]+}}) .text$x {
// CHECK-NEXT:     0x2 IMAGE_REL_LLVM_JUMP32 ext
// CHECK-NEXT:     0x8 IMAGE_REL_LLVM_MEM_CALL __imp_g
// CHECK-NEXT:     0x90 IMAGE_REL_LLVM_BRANCH32 ext
// CHECK-NEXT:   }
// CHECK-NEXT:   Section ({{[0-9]+}}) .text$eh {
// CHECK-NEXT:     0x2 IMAGE_REL_LLVM_MEM_CALL __imp_g
// CHECK-NEXT:   }

// An exception table whose LEB128 fields measure code the linker resizes is
// resizable too: the padding after its first LEB128 is an ALIGN, of 4 bytes.
// CHECK-NEXT:   Section ({{[0-9]+}}) .xdata {
// CHECK-NEXT:     0x4 IMAGE_REL_LLVM_ALIGN - (2)
// CHECK-NEXT:   }
// CHECK-NEXT: ]

// Every LEB128 of the table is as short as its value allows.
// CHECK:      Hex dump of section '.xdata':
// CHECK-NEXT: 0x00000000 01020601 00000000

// CHECK:          Kind: Sections (0x2)
// CHECK-NEXT:     ResizableSection: .text (
// CHECK-NEXT:     ResizableSection: .text$loop (
// CHECK-NEXT:     ResizableSection: .text$zf (
// CHECK-NEXT:     ResizableSection: .text$ecx (
// CHECK-NEXT:     ResizableSection: .text$fold (
// CHECK-NEXT:     ResizableSection: .text$x (
// CHECK-NEXT:     ResizableSection: .text$eh (
// CHECK-NEXT:     ResizableSection: .xdata (
// CHECK-NEXT:   }
// CHECK-NEXT:   Group {
// CHECK-NEXT:     Kind: Spans (0x5)

// je reaches its target across a call through a pointer, which may only
// shrink: final, a je (op 5). jne reaches as compiled, and not with the call
// that the linker may put before the push: the linker's, short. The first
// jmp is 128 bytes from its target, 127 where the call shrinks: the linker's,
// long. The second is 131, 130: final and long, a REL32.
// CHECK-NEXT:     Spans {
// CHECK-NEXT:       Field: .text (
// CHECK-NEXT:       Target: .text (0)
// CHECK-NEXT:       0x1 JUMP32 97
// CHECK-NEXT:       0x9 JUMP32 52
// CHECK-NEXT:       0x89 JUMP32 0
// CHECK-NEXT:       0x10E REL32
// CHECK-NEXT:     }

// A loop the call before the push would put out of reach is the linker's.
// Its target writes every flag before reading one, and so does the
// instruction after it: its wide form may be dec and jnz (op 42).
// CHECK-NEXT:     Spans {
// CHECK-NEXT:       Field: .text$loop (
// CHECK-NEXT:       Target: .text$loop (0)
// CHECK-NEXT:       0x7D JUMP32 42
// CHECK-NEXT:     }

// One whose target reads ZF keeps its live form (op 36).
// CHECK-NEXT:     Spans {
// CHECK-NEXT:       Field: .text$zf (
// CHECK-NEXT:       Target: .text$zf (0)
// CHECK-NEXT:       0x7D JUMP32 36
// CHECK-NEXT:     }

// A jecxz whose flags the instructions after it and at its forward target
// write first may be test and jz (op 44).
// CHECK-NEXT:     Spans {
// CHECK-NEXT:       Field: .text$ecx (
// CHECK-NEXT:       Target: .text$ecx (0)
// CHECK-NEXT:       0x2 JUMP32 44
// CHECK-NEXT:     }

// A jcc rel8 directly over a jmp, which no label but its target names, is
// one jump with it: the jmp's span states the jcc's condition (17 + 5, short)
// and the jcc has none.
// CHECK-NEXT:     Spans {
// CHECK-NEXT:       Field: .text$fold (
// CHECK-NEXT:       Target: .text$fold (0)
// CHECK-NEXT:       0x3 JUMP32 68
// CHECK-NEXT:     }

// The table's own length crosses a LEB128 the linker sizes, and so is a span
// of the table's own list; the distance across the call is one of the list
// for its code; the distance across the ret alone is a number.
// CHECK-NEXT:     Spans {
// CHECK-NEXT:       Field: .xdata (
// CHECK-NEXT:       Target: .xdata (0)
// CHECK-NEXT:       0x1 IMAGE_REL_LLVM_SSPAN_ULEB 0x2
// CHECK-NEXT:     }
// CHECK-NEXT:     Spans {
// CHECK-NEXT:       Field: .xdata (
// CHECK-NEXT:       Target: .text$eh (
// CHECK-NEXT:       0x2 IMAGE_REL_LLVM_SSPAN_ULEB 0x0
// CHECK-NEXT:     }
// CHECK-NEXT:   }

// DIS:        0: 74 06                 je
// DIS:        8: 75 7e                 jne
// DIS:       88: e9 80 00 00 00        jmp
// DIS:      10d: e9 83 00 00 00        jmp
// DIS-LABEL: section .text$loop:
// DIS:       7c: e2 82                 loop

  .text
  je .Lnear
  callq *__imp_g(%rip)
.Lnear:
  jne .Lgrow
  pushq ext(%rip)
  .fill 120, 1, 0x90
.Lgrow:
  jmp .Lfar
  callq *__imp_g(%rip)
  .fill 122, 1, 0x90
.Lfar:
  jmp .Lfar2
  callq *__imp_g(%rip)
  .fill 125, 1, 0x90
.Lfar2:
  retq

  .section .text$loop,"xr"
.Lback:
  addl $1, %eax
  pushq ext(%rip)
  .fill 115, 1, 0x90
  loop .Lback
  addl $1, %ecx
  retq

  .section .text$zf,"xr"
.Lzf:
  sete %al
  pushq ext(%rip)
  .fill 115, 1, 0x90
  loop .Lzf
  addl $1, %ecx
  retq

  .section .text$ecx,"xr"
  jecxz .Lfwd
  addl $1, %ecx
  pushq ext(%rip)
  .fill 116, 1, 0x90
.Lfwd:
  subl $1, %eax
  retq

  .section .text$fold,"xr"
  jne .Lskip
  jmp .Ltarget
.Lskip:
  callq *__imp_g(%rip)
.Ltarget:
  retq

  .section .text$x,"xr"
  je ext
  callq *__imp_g(%rip)
  .fill 130, 1, 0x90
  je ext
  .fill 130, 1, 0x90
  retq

  .section .text$eh,"xr"
.Leh0:
  callq *__imp_g(%rip)
.Leh1:
  retq
.Leh2:

  .section .xdata,"dr"
  .byte 1
  .uleb128 .Lxend - .Lxbegin
.Lxbegin:
  .uleb128 .Leh1 - .Leh0
  .uleb128 .Leh2 - .Leh1
.Lxend:
  .p2align 2
  .long 0
