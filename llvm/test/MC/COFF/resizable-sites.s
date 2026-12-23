// RUN: llvm-mc -triple x86_64-pc-windows-ntposix -mattr=+egpr -filetype=obj \
// RUN:   --defsym X64=1 %s -o %t.x.o
// RUN: llvm-readobj -r --coff-link-records %t.x.o | FileCheck %s --check-prefix=X64
// RUN: %if aarch64-registered-target %{ llvm-mc -triple aarch64-pc-windows-ntposix -filetype=obj %s -o %t.a.o %}
// RUN: %if aarch64-registered-target %{ llvm-readobj -r --coff-link-records %t.a.o | FileCheck %s --check-prefix=A64 %}

// On Windows Itanium and NT-POSIX each section holds one site between a label
// and an lea or adr of it: across a site the linker may resize, the section is
// resizable and the address is, on x86-64, a span and, on ARM64, names a
// label; across any other the distance is written. A trailing fused read
// makes an x86-64 section resizable; a jump to itself reaches in every link
// and is no site. An ARM64
// adrp is resizable with the instruction after it, which the linker may fold
// with it where it is an add, or a load of a word, signed word or doubleword
// into an integer register, of the address into the adrp's register, its
// field the low bits of the adrp's addend, and not alone. So is the add of a
// thread-local's high part with an add, or an access, after it based on its
// register whose scaled field holds the high part's, and the add of a checked
// low part, which has no high part, with an add or an access based on its
// register, as is a low part's add with an access based on its register,
// where that instruction alone reads what the add wrote and nothing jumps to
// it: it writes the add's register, or assembly states so (.site_fact 15).
// The add's relocation type then says so, with _FOLD. An access that writes
// its base back, or that reads the register as anything else, takes none.

// X64: Section ({{[0-9]+}}) .text$jump {
// X64-NEXT:   0xC IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$jcc {
// X64-NEXT:   0xC IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$tail {
// X64-NEXT:   0x1 IMAGE_REL_LLVM_BRANCH_TAIL ext
// X64-NEXT:   0xF IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$memcall {
// X64-NEXT:   0x2 IMAGE_REL_LLVM_MEM_CALL __imp_f
// X64-NEXT:   0x10 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$memjump {
// X64-NEXT:   0x2 IMAGE_REL_LLVM_MEM_JUMP_TAIL __imp_f
// X64-NEXT:   0x10 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$memjumpp1 {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_MEM_JUMP_TAIL __imp_f
// X64-NEXT:   0x11 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$load {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_MEM_LOAD __imp_f
// X64-NEXT:   0x11 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$loadrex2 {
// X64-NEXT:   0x4 IMAGE_REL_LLVM_MEM_LOAD __imp_f
// X64-NEXT:   0x12 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$read {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$readrex2 {
// X64-NEXT:   0x4 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$test {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_FUSED_COMPARE __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$base {
// X64-NEXT:   0x0 IMAGE_REL_LLVM_TLS_BASE -
// X64-NEXT:   0x3 IMAGE_REL_LLVM_MEM_LOAD place
// X64-NEXT:   0x12 IMAGE_REL_LLVM_REL32_INSN place
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$align {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT:   0x7 IMAGE_REL_LLVM_ALIGN -
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$call {
// X64-NEXT:   0x1 IMAGE_REL_LLVM_BRANCH32 ext
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$lea {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_LEA ext
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$tpoff {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_TPOFF32 tv
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$cell {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_MEM_LOAD .refptr.f
// X64-NEXT:   0x11 IMAGE_REL_LLVM_FUSED_READ __imp_f
// X64-NEXT: }
// X64-NEXT: Section ({{[0-9]+}}) .text$var {
// X64-NEXT:   0x3 IMAGE_REL_LLVM_MEM_LOAD var
// X64-NEXT: }
// X64:      Kind: Sections
// X64-NEXT: ResizableSection: .text$jump (
// X64-NEXT: ResizableSection: .text$jcc (
// X64-NEXT: ResizableSection: .text$tail (
// X64-NEXT: ResizableSection: .text$memcall (
// X64-NEXT: ResizableSection: .text$memjump (
// X64-NEXT: ResizableSection: .text$memjumpp1 (
// X64-NEXT: ResizableSection: .text$load (
// X64-NEXT: ResizableSection: .text$loadrex2 (
// X64-NEXT: ResizableSection: .text$read (
// X64-NEXT: ResizableSection: .text$readrex2 (
// X64-NEXT: ResizableSection: .text$test (
// X64-NEXT: ResizableSection: .text$base (
// X64-NEXT: ResizableSection: .text$align (
// X64-NEXT: ResizableSection: .text$cell (
// X64-NEXT: }
// X64-NEXT: Group {
// X64-NEXT: Kind: Spans (0x5)
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$tail (
// X64-NEXT:   Target: .text$tail (0)
// X64-NEXT:   0x8 REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$memcall (
// X64-NEXT:   Target: .text$memcall (0)
// X64-NEXT:   0x9 REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$memjump (
// X64-NEXT:   Target: .text$memjump (0)
// X64-NEXT:   0x9 REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$memjumpp1 (
// X64-NEXT:   Target: .text$memjumpp1 (0)
// X64-NEXT:   0xA REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$load (
// X64-NEXT:   Target: .text$load (0)
// X64-NEXT:   0xA REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$loadrex2 (
// X64-NEXT:   Target: .text$loadrex2 (0)
// X64-NEXT:   0xB REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$read (
// X64-NEXT:   Target: .text$read (0)
// X64-NEXT:   0xA REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$readrex2 (
// X64-NEXT:   Target: .text$readrex2 (0)
// X64-NEXT:   0xB REL32
// X64-NEXT: }

// The je after a fused test is always the linker's, short (je, op 5).
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$test (
// X64-NEXT:   Target: .text$test (0)
// X64-NEXT:   0x9 JUMP32 51
// X64-NEXT:   0xD REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$base (
// X64-NEXT:   Target: .text$base (0)
// X64-NEXT:   0x19 REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$align (
// X64-NEXT:   Target: .text$align (0)
// X64-NEXT:   0xC REL32
// X64-NEXT: }
// X64-NEXT: Spans {
// X64-NEXT:   Field: .text$cell (
// X64-NEXT:   Target: .text$cell (0)
// X64-NEXT:   0xA REL32
// X64-NEXT: }
// X64-NEXT: }

// A64: Section ({{[0-9]+}}) .text$add {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12A ext
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$ldr {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$ldrw {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$ldrsw {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$addk {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12A ext
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$ldrk {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$read {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_FUSED_READ __imp_f
// A64-NEXT:   0x4 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$tail {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_BRANCH_TAIL ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$test {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_BRANCH19 ext
// A64-NEXT:   0x0 IMAGE_REL_LLVM_FUSED_TEST __imp_f
// A64-NEXT:   0x4 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$base {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 place
// A64-NEXT:   0x0 IMAGE_REL_LLVM_TLS_BASE -
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L place
// A64-NEXT:   0xC IMAGE_REL_ARM64_PAGEBASE_REL21 place
// A64-NEXT:   0x10 IMAGE_REL_ARM64_PAGEOFFSET_12L place
// A64-NEXT:   0x18 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$call {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_BRANCH26 ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$fcall {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_FUSED_CALL __imp_f
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$adr {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_REL21 ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$cbz {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_BRANCH19 ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$fjump {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_FUSED_JUMP_TAIL __imp_f
// A64-NEXT:   0x4 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$adrp {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$str {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$ldrh {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$ldrd {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$prfm {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$other {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_PAGEBASE_REL21 ext
// A64-NEXT:   0x4 IMAGE_REL_ARM64_PAGEOFFSET_12L ext
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$hiadd {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD tv
// A64-NEXT:   0x4 IMAGE_REL_ARM64_SECREL_LOW12A tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$histr {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD tv
// A64-NEXT:   0x4 IMAGE_REL_ARM64_SECREL_LOW12L tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$hiq {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_TPOFF_HIGH12A_FOLD tv
// A64-NEXT:   0x4 IMAGE_REL_LLVM_TPOFF_LOW12L_NC tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$hireg {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_SECREL_HIGH12A tv
// A64-NEXT:   0x4 IMAGE_REL_ARM64_SECREL_LOW12L tv
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$loidx {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_DTPOFF_LOW12A_FOLD tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$loadd {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_TPOFF_LOW12A_FOLD tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$loreg {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_DTPOFF_LOW12A tv
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$hiown {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD tv
// A64-NEXT:   0x4 IMAGE_REL_ARM64_SECREL_LOW12A tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$hiother {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_SECREL_HIGH12A tv
// A64-NEXT:   0x4 IMAGE_REL_ARM64_SECREL_LOW12A tv
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$hiaddend {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_SECREL_HIGH12A tv
// A64-NEXT:   0x4 IMAGE_REL_ARM64_SECREL_LOW12A tv
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$loldp {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_DTPOFF_LOW12A_FOLD tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$loldar {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_TPOFF_LOW12A_FOLD tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$loldur {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_DTPOFF_LOW12A_FOLD tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$lold1 {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_DTPOFF_LOW12A_FOLD tv
// A64-NEXT:   0x8 IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$lostp {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_DTPOFF_LOW12A tv
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$lopost {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_DTPOFF_LOW12A tv
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$chain {
// A64-NEXT:   0x0 IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD tv
// A64-NEXT:   0x4 IMAGE_REL_LLVM_SECREL_LOW12A_FOLD tv
// A64-NEXT:   0xC IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64-NEXT: Section ({{[0-9]+}}) .text$chainlabel {
// A64-NEXT:   0x0 IMAGE_REL_ARM64_SECREL_HIGH12A tv
// A64-NEXT:   0x4 IMAGE_REL_LLVM_SECREL_LOW12A_FOLD tv
// A64-NEXT:   0xC IMAGE_REL_ARM64_REL21 $L
// A64-NEXT: }
// A64:      Kind: Sections
// A64-NEXT: ResizableSection: .text$add (
// A64-NEXT: ResizableSection: .text$ldr (
// A64-NEXT: ResizableSection: .text$ldrw (
// A64-NEXT: ResizableSection: .text$ldrsw (
// A64-NEXT: ResizableSection: .text$addk (
// A64-NEXT: ResizableSection: .text$ldrk (
// A64-NEXT: ResizableSection: .text$read (
// A64-NEXT: ResizableSection: .text$tail (
// A64-NEXT: ResizableSection: .text$test (
// A64-NEXT: ResizableSection: .text$base (
// A64-NEXT: ResizableSection: .text$fjump (
// A64-NEXT: ResizableSection: .text$hiadd (
// A64-NEXT: ResizableSection: .text$histr (
// A64-NEXT: ResizableSection: .text$hiq (
// A64-NEXT: ResizableSection: .text$loidx (
// A64-NEXT: ResizableSection: .text$loadd (
// A64-NEXT: ResizableSection: .text$hiown (
// A64-NEXT: ResizableSection: .text$loldp (
// A64-NEXT: ResizableSection: .text$loldar (
// A64-NEXT: ResizableSection: .text$loldur (
// A64-NEXT: ResizableSection: .text$lold1 (
// A64-NEXT: ResizableSection: .text$chain (
// A64-NEXT: ResizableSection: .text$chainlabel (
// A64-NEXT: }

.ifdef X64
// A section with one site, the lea of its label and, for fsite, a fused read.
.macro site name, insn:vararg
  .section .text$\name,"xr"
.L\name:
  \insn
  leaq .L\name(%rip), %rcx
.endm
.macro fsite name, insn:vararg
  site \name, \insn
  movq __imp_f@FUSED(%rip), %rdx
.endm

  fsite jump, jmp .Ljump
  fsite jcc, je .Ljcc
  fsite tail, jmp ext
  fsite memcall, callq *__imp_f(%rip)
  fsite memjump, jmpq *__imp_f(%rip)
  fsite memjumpp1, rex64 jmpq *__imp_f(%rip)
  fsite load, movq __imp_f(%rip), %rax
  fsite loadrex2, movq __imp_f(%rip), %r16
  site read, movq __imp_f@FUSED(%rip), %rax
  site readrex2, movq __imp_f@FUSED(%rip), %r16

  .section .text$test,"xr"
.Ltest:
  cmpq $0, __imp_f@FUSED(%rip)
  je .Ltest
  leaq .Ltest(%rip), %rcx

  .section .text$base,"xr"
.Lbase:
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  movq place(%rip), %rdx
  movq (%r14,%rdx), %rdx
  rorq $17, %rdx
  xorq place+16(%rip), %rdx
  leaq .Lbase(%rip), %rcx

  .section .text$align,"xr"
  movq __imp_f@FUSED(%rip), %rdx
.Lalign:
  .p2align 2
  nop
  leaq .Lalign(%rip), %rcx

  site call, callq ext
  site lea, leaq ext+8(%rip), %rax
  site tpoff, movl tv@TPOFF(%r14), %eax
  fsite cell, movq .refptr.f(%rip), %rax
  site var, movq var(%rip), %rax

.else
// A section with one site, which rsite marks, and the adr of its label. The
// site of pair is an adrp of to and the instruction after it.
.macro site name, insn:vararg
  .section .text$\name,"xr"
.L\name:
  \insn
  adr x2, .L\name
.endm
.macro rsite name, type, insn:vararg
  .section .text$\name,"xr"
.L\name:
  .reloc ., \type, __imp_f
  \insn
  adr x2, .L\name
.endm

.macro pair name, to, low:vararg
  .section .text$\name,"xr"
.L\name:
  adrp x0, \to
  \low
  adr x2, .L\name
.endm

  pair add, ext, add x0, x0, :lo12:ext
  pair ldr, ext, ldr x0, [x0, :lo12:ext]
  pair ldrw, ext, ldr w0, [x0, :lo12:ext]
  pair ldrsw, ext, ldrsw x0, [x0, :lo12:ext]
  pair addk, ext+8, add x0, x0, :lo12:ext+8
  pair ldrk, ext-8, ldr x0, [x0, :lo12:ext-8]
  site read, ldr x0, [x0, :fused_lo12:__imp_f]
  site tail, b ext
  rsite test, IMAGE_REL_LLVM_FUSED_TEST, cbz x8, ext

  .section .text$base,"xr"
.Lbase:
  .reloc ., IMAGE_REL_LLVM_TLS_BASE
  adrp x8, place
  ldr x8, [x8, :lo12:place]
.Lb2:
  ldr x8, [x28, x8]
  adrp x9, place+16
  ldr x9, [x9, :lo12:place+16]
  eor x8, x9, x8, ror #17
  adr x2, .Lb2

  site call, bl ext
  rsite fcall, IMAGE_REL_LLVM_FUSED_CALL, blr x8
  site adr, adr x1, ext
  site cbz, cbz x0, ext
  rsite fjump, IMAGE_REL_LLVM_FUSED_JUMP, br x8
  site adrp, adrp x0, ext
  pair str, ext, str x1, [x0, :lo12:ext]
  pair ldrh, ext, ldrh w0, [x0, :lo12:ext]
  pair ldrd, ext, ldr d0, [x0, :lo12:ext]
  pair prfm, ext, prfm pldl1keep, [x0, :lo12:ext]
  pair other, ext, ldr x1, [x0, :lo12:ext]

// The add of a thread-local's high part, or of a low part that has none, and
// the instruction after it, which assembly states alone reads what the add
// wrote.
.macro high name, hi, low:vararg
  .section .text$\name,"xr"
.L\name:
  .site_fact 15, 0
  add x0, x9, \hi
  \low
  adr x2, .L\name
.endm
// The same with nothing stated.
.macro plain name, hi, low:vararg
  .section .text$\name,"xr"
.L\name:
  add x0, x9, \hi
  \low
  adr x2, .L\name
.endm

  high hiadd, :secrel_hi12:tv+8, add x1, x0, :secrel_lo12:tv+8
  high histr, :secrel_hi12:tv+8, str w1, [x0, :secrel_lo12:tv+8]
  high hiq, :tprel_hi12:tv+16, ldr q0, [x0, :tprel_lo12_nc:tv+16]
  high hireg, :secrel_hi12:tv, ldr w1, [x1, :secrel_lo12:tv]
  high loidx, :dtprel_lo12:tv, ldr w1, [x0, x2, lsl #2]
  high loadd, :tprel_lo12:tv, add x1, x0, #4
  high loreg, :dtprel_lo12:tv, ldr w1, [x1, x2, lsl #2]
// With nothing stated, an add into the first add's register alone reads it;
// one into another register may leave a reader behind it, and one of another
// offset is no part of the same address.
  plain hiown, :secrel_hi12:tv+8, add x0, x0, :secrel_lo12:tv+8
  plain hiother, :secrel_hi12:tv+8, add x1, x0, :secrel_lo12:tv+8
  high hiaddend, :secrel_hi12:tv+8, add x0, x0, :secrel_lo12:tv+16
// Any access at the register with no write-back reads it as its base: a
// pair, an ordered one, one at an unscaled offset and a vector structure's;
// a store of the register, and a write-back, do not.
  high loldp, :dtprel_lo12:tv, ldp x3, x4, [x0]
  high loldar, :tprel_lo12:tv, ldar w3, [x0]
  high loldur, :dtprel_lo12:tv, ldur w3, [x0, #-4]
  high lold1, :dtprel_lo12:tv, ld1 {v0.4s}, [x0]
  high lostp, :dtprel_lo12:tv, stp x0, x4, [x0]
  high lopost, :dtprel_lo12:tv, ldr w3, [x0], #4

// Both adds of an offset, each alone read by the instruction after it, are
// each _FOLD; a label at the low part's add, a way to it alone, leaves the
// high part's add as it is.
  .section .text$chain,"xr"
.Lchain:
  .site_fact 15, 0
  add x0, x9, :secrel_hi12:tv
  .site_fact 15, 0
  add x1, x0, :secrel_lo12:tv
  ldp x3, x4, [x1]
  adr x2, .Lchain

  .section .text$chainlabel,"xr"
.Lchainlabel:
  .site_fact 15, 0
  add x0, x9, :secrel_hi12:tv
.Lchainlow:
  .site_fact 15, 0
  add x1, x0, :secrel_lo12:tv
  ldp x3, x4, [x1]
  adr x2, .Lchainlabel

.endif
