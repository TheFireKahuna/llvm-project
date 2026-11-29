//===- llvm/BinaryFormat/COFFX86Sites.h - x86-64 site rewrites --*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The rewrites of an x86-64 instruction that addresses memory through a
// register, from what the number of its FUSED_ACCESS or FUSED_INDEX
// relocation states of it (COFF::X86MemSite), and of one that takes an
// absolute address as a value, from its ADDR32_REG or ADDR64_REG. A rewrite
// copies the bytes it keeps, moves register bits between the places the
// number states and reads no opcode. The assembler runs it on the
// instruction it encoded and states a form only where the result is its own
// encoding of the rewritten instruction; a linker runs the same code, so the
// two agree byte for byte.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_BINARYFORMAT_COFFX86SITES_H
#define LLVM_BINARYFORMAT_COFFX86SITES_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/Support/Endian.h"

namespace llvm {
namespace COFF {

/// The bytes of the buffer a rewrite writes into. An instruction has at most
/// 15, and a rewrite that a type states a form for writes no more.
constexpr unsigned MaxX86SiteSize = 24;

namespace detail {
/// The bits of a register's number above its low three, as an extension
/// prefix holds them for the base or the index of a memory operand.
struct X86RegExt {
  bool Bit3, Bit4;
};

inline void putBit(uint8_t &Byte, unsigned Bit, bool Value) {
  Byte = (Byte & ~(1u << Bit)) | unsigned(Value) << Bit;
}

// REX holds a base's bit in bit 0 and an index's in bit 1, and REX2's second
// byte the same with their fourth bits in bits 4 and 5. VEX3, XOP and EVEX
// hold them inverted in bits 5 and 6 of their second byte; EVEX holds a
// base's fourth bit in bit 3 of that byte and an index's, inverted, in bit 2
// of its third.
inline X86RegExt getX86RegExt(X86MemSite::PrefixKind Kind, const uint8_t *P,
                              bool Index) {
  switch (Kind) {
  case X86MemSite::Rex:
    return {bool(P[0] >> (Index ? 1 : 0) & 1), false};
  case X86MemSite::Rex2:
    return {bool(P[1] >> (Index ? 1 : 0) & 1),
            bool(P[1] >> (Index ? 5 : 4) & 1)};
  case X86MemSite::Vex3:
    return {!(P[1] >> (Index ? 6 : 5) & 1), false};
  case X86MemSite::Evex:
    return {!(P[1] >> (Index ? 6 : 5) & 1),
            Index ? !(P[2] >> 2 & 1) : bool(P[1] >> 3 & 1)};
  default:
    return {false, false};
  }
}

inline void setX86RegExt(X86MemSite::PrefixKind Kind, uint8_t *P, bool Index,
                         X86RegExt E) {
  switch (Kind) {
  case X86MemSite::Rex:
    putBit(P[0], Index ? 1 : 0, E.Bit3);
    break;
  case X86MemSite::Rex2:
    putBit(P[1], Index ? 1 : 0, E.Bit3);
    putBit(P[1], Index ? 5 : 4, E.Bit4);
    break;
  case X86MemSite::Vex3:
    putBit(P[1], Index ? 6 : 5, !E.Bit3);
    break;
  case X86MemSite::Evex:
    putBit(P[1], Index ? 6 : 5, !E.Bit3);
    if (Index)
      putBit(P[2], 2, !E.Bit4);
    else
      putBit(P[1], 3, E.Bit4);
    break;
  default:
    break;
  }
}

/// The bytes of S's extension prefix in the form \p Form.
inline unsigned getX86PrefixSize(const X86MemSite &S,
                                 X86MemSite::FormKind Form) {
  switch (Form) {
  case X86MemSite::Same:
    return S.getPrefixBytes();
  case X86MemSite::Shorter:
    return S.Prefix == X86MemSite::Rex    ? 0
           : S.Prefix == X86MemSite::Rex2 ? 1 + S.Map1
           : S.Prefix == X86MemSite::Vex3 ? 2
                                          : S.getPrefixBytes();
  default:
    return S.Prefix == X86MemSite::Rex2 && S.Map1;
  }
}

/// Writes S's extension prefix, whose bytes \p P already hold the rewritten
/// instruction's bits, in the form \p Form, and returns the bytes written. A
/// REX2 that becomes a REX or goes leaves the 0F that it stated for an opcode
/// of map 1.
inline unsigned writeX86Prefix(const X86MemSite &S, const uint8_t *P,
                               X86MemSite::FormKind Form, uint8_t *Out) {
  unsigned N = 0;
  if (Form == X86MemSite::Same) {
    for (; N != S.getPrefixBytes(); ++N)
      Out[N] = P[N];
    return N;
  }
  if (Form == X86MemSite::Shorter) {
    if (S.Prefix == X86MemSite::Vex3) {
      Out[0] = 0xc5;
      Out[1] = (P[1] & 0x80) | (P[2] & 0x7f);
      return 2;
    }
    if (S.Prefix == X86MemSite::Rex2)
      Out[N++] = 0x40 | (P[1] & 0x0f);
  }
  if (S.Prefix == X86MemSite::Rex2 && S.Map1)
    Out[N++] = 0x0f;
  return N;
}

/// Copies the legacy prefix bytes of the instruction at \p In, and its
/// extension prefix into \p P; returns the bytes written to \p Out.
inline unsigned beginX86Site(const X86MemSite &S, const uint8_t *In,
                             uint8_t *P, uint8_t *Out) {
  for (unsigned I = 0; I != S.Legacy; ++I)
    Out[I] = In[I];
  for (unsigned I = 0, E = S.getPrefixBytes(); I != E; ++I)
    P[I] = In[S.Legacy + I];
  return S.Legacy;
}

/// Copies the opcode bytes, those between the extension prefix and the ModRM
/// byte.
inline unsigned copyX86Opcode(const X86MemSite &S, const uint8_t *In,
                              uint8_t *Out) {
  unsigned N = 0;
  for (unsigned I = S.Legacy + S.getPrefixBytes(); I != S.ModRM; ++I)
    Out[N++] = In[I];
  return N;
}

/// Writes four zero bytes, a displacement to fill in, and the bytes after
/// the instruction's own displacement.
inline unsigned endX86Site(const X86MemSite &S, const uint8_t *In,
                           uint8_t *Out) {
  unsigned N = 0;
  for (; N != 4; ++N)
    Out[N] = 0;
  for (unsigned I = S.Length - S.Tail; I != S.Length; ++I)
    Out[N++] = In[I];
  return N;
}
} // namespace detail

/// Returns the displacement of the memory operand of the instruction
/// \p Insn that \p S states, a plain number: none, one byte counting the
/// power of two S states, or four bytes.
inline int64_t readX86MemDisp(const X86MemSite &S, ArrayRef<uint8_t> Insn) {
  unsigned At = S.ModRM + 1 + S.HasSIB;
  if (!S.HasMemory || Insn.size() < At + S.DispBytes)
    return 0;
  if (S.DispBytes == 1)
    return int64_t(int8_t(Insn[At])) * (int64_t(1) << S.DispScale);
  if (S.DispBytes == 4)
    return int32_t(support::endian::read32le(&Insn[At]));
  return 0;
}

/// The size of what writeX86RipForm writes for \p S, or 0 where S states no
/// such form.
inline unsigned getX86RipFormSize(const X86MemSite &S) {
  if (!S.HasMemory || S.Form == X86MemSite::NoForm)
    return 0;
  return S.Legacy + detail::getX86PrefixSize(S, S.Form) + S.OpcodeBytes + 5 +
         S.Tail;
}

/// Rewrites the instruction \p Insn, which addresses memory at a register
/// plus a displacement as \p S states, to address it relative to the
/// instruction pointer: the register's bits leave the prefix, which takes the
/// form S states, the ModRM byte names no register and a 32-bit displacement
/// follows it. With an address-size prefix among its legacy bytes, which
/// stays, the address is the low half of the register's and the rewrite's is
/// the low half of the instruction pointer's. Writes the instruction to
/// \p Out with a zero displacement at \p Field and returns its size, or 0
/// where S states no such form.
inline unsigned writeX86RipForm(const X86MemSite &S, ArrayRef<uint8_t> Insn,
                                uint8_t *Out, unsigned &Field) {
  if (!getX86RipFormSize(S) || Insn.size() < S.Length)
    return 0;
  const uint8_t *In = Insn.data();
  uint8_t P[4] = {};
  unsigned N = detail::beginX86Site(S, In, P, Out);
  detail::setX86RegExt(S.Prefix, P, false, {false, false});
  N += detail::writeX86Prefix(S, P, S.Form, Out + N);
  N += detail::copyX86Opcode(S, In, Out + N);
  Out[N++] = (In[S.ModRM] & 0x38) | 0x05;
  Field = N;
  return N + detail::endX86Site(S, In, Out + N);
}

/// The size of what writeX86BaseForm writes for \p S, or 0 where S states no
/// such form.
inline unsigned getX86BaseFormSize(const X86MemSite &S, bool KeptSIB) {
  if (!S.HasMemory || !S.HasSIB || S.Form == X86MemSite::NoForm)
    return 0;
  return S.Legacy + detail::getX86PrefixSize(S, S.Form) + S.OpcodeBytes + 5 +
         KeptSIB + S.Tail;
}

/// Rewrites the instruction \p Insn, which addresses memory at the sum of two
/// registers and a displacement as \p S states, to address it at one of them
/// plus a 32-bit displacement: the first of the two with \p KeepFirst, else
/// the second, whose bits move to the base's places. \p KeptSIB says that the
/// register kept needs a SIB byte as a base. Writes the instruction to
/// \p Out with a zero displacement at \p Field and returns its size, or 0
/// where S states no such form.
inline unsigned writeX86BaseForm(const X86MemSite &S, ArrayRef<uint8_t> Insn,
                                 bool KeepFirst, bool KeptSIB, uint8_t *Out,
                                 unsigned &Field) {
  if (!getX86BaseFormSize(S, KeptSIB) || Insn.size() < S.Length)
    return 0;
  const uint8_t *In = Insn.data();
  uint8_t P[4] = {};
  unsigned N = detail::beginX86Site(S, In, P, Out);
  uint8_t SIB = In[S.ModRM + 1];
  detail::setX86RegExt(S.Prefix, P, false,
                       detail::getX86RegExt(S.Prefix, P, !KeepFirst));
  detail::setX86RegExt(S.Prefix, P, true, {false, false});
  N += detail::writeX86Prefix(S, P, S.Form, Out + N);
  N += detail::copyX86Opcode(S, In, Out + N);
  Out[N++] =
      (In[S.ModRM] & 0x38) | 0x80 | (KeepFirst ? SIB & 7 : SIB >> 3 & 7);
  if (KeptSIB)
    Out[N++] = 0x24;
  Field = N;
  return N + detail::endX86Site(S, In, Out + N);
}

/// The size of what writeX86OntoForm writes for \p S and \p T, or 0 where
/// they state no such form.
inline unsigned getX86OntoFormSize(const X86MemSite &S,
                                   const ThreadPointerSite &T) {
  if (!S.HasMemory || !S.HasSIB || T.Prefix == ThreadPointerSite::NoForm)
    return 0;
  return S.Length + (T.Prefix != ThreadPointerSite::SamePrefix) +
         (T.Disp == ThreadPointerSite::AddDisp) -
         (T.Disp == ThreadPointerSite::DropDisp);
}

/// Rewrites the instruction \p Insn, which addresses memory at the sum of two
/// registers and a displacement as \p S states, to add the register \p T
/// states in the place of one of them: of the first with \p ReplaceFirst,
/// else of the second. The prefix gains the register's bits as T states, in
/// place, in a REX byte it did not have, or in three VEX bytes for two, and
/// the displacement stays, becomes a zero byte or goes. Writes the
/// instruction to \p Out and returns its size, or 0 where S and T state no
/// such form.
inline unsigned writeX86OntoForm(const X86MemSite &S, ArrayRef<uint8_t> Insn,
                                 bool ReplaceFirst, const ThreadPointerSite &T,
                                 uint8_t *Out) {
  if (!getX86OntoFormSize(S, T) || Insn.size() < S.Length)
    return 0;
  const uint8_t *In = Insn.data();
  detail::X86RegExt E{bool(T.Reg >> 3 & 1), bool(T.Reg >> 4 & 1)};
  uint8_t P[4] = {};
  unsigned N = detail::beginX86Site(S, In, P, Out);
  switch (T.Prefix) {
  case ThreadPointerSite::SamePrefix:
    detail::setX86RegExt(S.Prefix, P, !ReplaceFirst, E);
    N += detail::writeX86Prefix(S, P, X86MemSite::Same, Out + N);
    break;
  case ThreadPointerSite::AddRex:
    if (S.Prefix != X86MemSite::NoPrefix)
      return 0;
    Out[N++] = 0x40 | unsigned(E.Bit3) << (ReplaceFirst ? 0 : 1);
    break;
  case ThreadPointerSite::WidenVex:
    if (S.Prefix != X86MemSite::Vex2)
      return 0;
    Out[N++] = 0xc4;
    Out[N++] = (P[1] & 0x80) | (ReplaceFirst || !E.Bit3 ? 0x40 : 0) |
               (!ReplaceFirst || !E.Bit3 ? 0x20 : 0) | 0x01;
    Out[N++] = P[1] & 0x7f;
    break;
  case ThreadPointerSite::NoForm:
    return 0;
  }
  N += detail::copyX86Opcode(S, In, Out + N);
  uint8_t ModRM = In[S.ModRM], SIB = In[S.ModRM + 1];
  if (T.Disp == ThreadPointerSite::AddDisp)
    ModRM = (ModRM & 0x3f) | 0x40;
  else if (T.Disp == ThreadPointerSite::DropDisp)
    ModRM &= 0x3f;
  Out[N++] = ModRM;
  Out[N++] = ReplaceFirst ? (SIB & 0xf8) | (T.Reg & 7)
                          : (SIB & 0xc7) | (T.Reg & 7) << 3;
  if (T.Disp == ThreadPointerSite::AddDisp)
    Out[N++] = 0;
  unsigned From = S.ModRM + 2 + (T.Disp == ThreadPointerSite::DropDisp);
  for (unsigned I = From; I != S.Length; ++I)
    Out[N++] = In[I];
  return N;
}

namespace detail {
/// Writes an instruction of one opcode byte whose register operand is
/// \p Reg and whose other operand is a word relative to rip, behind REX2,
/// behind the REX that \p Wide or the register needs, or behind nothing.
/// Returns its size and sets \p Field to the offset of its displacement,
/// which is zero and its last four bytes.
inline unsigned writeX86RegRip(unsigned Reg, bool Rex2, bool Wide,
                               uint8_t Opcode, uint8_t *Out, unsigned &Field) {
  unsigned N = 0;
  if (Rex2) {
    Out[N++] = 0xd5;
    Out[N++] = (Reg & 16 ? 0x40 : 0) | (Wide ? 0x08 : 0) | (Reg & 8 ? 4 : 0);
  } else if (Wide || Reg >= 8) {
    Out[N++] = 0x40 | (Wide ? 0x08 : 0) | (Reg & 8 ? 4 : 0);
  }
  Out[N++] = Opcode;
  Out[N++] = (Reg & 7) << 3 | 5;
  Field = N;
  for (unsigned I = 0; I != 4; ++I)
    Out[N++] = 0;
  return N;
}
} // namespace detail

/// Writes to \p Out the instruction that does what the one of an ADDR32_REG
/// relocation does, \p S being what its number states, with the 32 bits it
/// takes read from a word relative to rip: the same operation with a memory
/// source, a mov, or a mov that sign-extends. Returns its size, at most
/// eight bytes, and sets \p Field to the offset of its displacement.
inline unsigned writeX86Addr32Load(const Addr32Reg &S, uint8_t *Out,
                                   unsigned &Field) {
  bool Wide = S.Op == Addr32MovSX;
  // add, or, adc, sbb, and, sub, xor and cmp of a register with memory are
  // 03 plus eight times the operation; test is 85, mov 8B and movsxd 63.
  uint8_t Opcode = S.Op < Addr32Test    ? 0x03 + 8 * S.Op
                   : S.Op == Addr32Test ? 0x85
                   : Wide               ? 0x63
                                        : 0x8b;
  return detail::writeX86RegRip(S.Reg, S.Rex2, Wide, Opcode, Out, Field);
}

/// Writes to \p Out the instruction that gives its register what the mov of
/// an ADDR64_REG relocation of \p Type gives it: the 64-bit load of the
/// address from a word relative to rip, or with \p Lea the lea of the
/// address itself. Returns its size, seven bytes or behind REX2 eight, where
/// the mov has ten or eleven, and sets \p Field to the offset of its
/// displacement.
inline unsigned writeX86Addr64Form(uint16_t Type, bool Lea, uint8_t *Out,
                                   unsigned &Field) {
  return detail::writeX86RegRip(getSiteReg(Type), isSiteRex2(Type), true,
                                Lea ? 0x8d : 0x8b, Out, Field);
}

} // namespace COFF
} // namespace llvm

#endif // LLVM_BINARYFORMAT_COFFX86SITES_H
