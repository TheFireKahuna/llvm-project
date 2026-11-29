//===- llvm/BinaryFormat/COFFRelocField.h - COFF relocation fields -*- C++
//-*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reading, checking and writing the field of a COFF relocation by its form,
// and applying a relocation by its row. Inline, so that a caller that names
// the form compiles to its masks.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_BINARYFORMAT_COFFRELOCFIELD_H
#define LLVM_BINARYFORMAT_COFFRELOCFIELD_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/Support/AArch64LogicalImmediate.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"

namespace llvm {
namespace COFF {
namespace detail {
// A field of up to eight bit ranges in a little-endian word, filled from the
// value's low bits up, after Shift low bits are dropped; a value must be a
// multiple of 1 << AlignLog2. A Thumb branch's J1 and J2 bits are the
// complements of its I1 and I2 bits exclusive-or its sign.
struct FieldBits {
  uint8_t Bytes, Shift, AlignLog2;
  bool Signed, ThumbJ;
  struct {
    uint8_t Low, Width;
  } Ranges[8];
};

/// Each RelocField's bits, in the enumeration's order; COFF.cpp defines it.
LLVM_ABI extern const FieldBits FieldsBits[];

inline const FieldBits *getFieldBits(RelocField F) {
  const FieldBits &B = FieldsBits[size_t(F)];
  return B.Bytes ? &B : nullptr;
}

inline unsigned getWidth(const FieldBits &B) {
  unsigned W = 0;
  for (auto R : B.Ranges) {
    if (!R.Width)
      break;
    W += R.Width;
  }
  return W;
}
inline uint64_t flipThumbJ(uint64_t X) {
  uint64_t S = X >> 23 & 1;
  return X ^ ((S ^ 1) * 0x600000);
}
inline uint64_t readWord(const uint8_t *P, unsigned Bytes) {
  using namespace support::endian;
  switch (Bytes) {
  case 1:
    return *P;
  case 2:
    return read16le(P);
  case 4:
    return read32le(P);
  default:
    return read64le(P);
  }
}
inline void writeWord(uint8_t *P, unsigned Bytes, uint64_t W) {
  using namespace support::endian;
  switch (Bytes) {
  case 1:
    *P = W;
    return;
  case 2:
    return write16le(P, W);
  case 4:
    return write32le(P, W);
  default:
    return write64le(P, W);
  }
}
inline unsigned getLdrScale(uint32_t Insn) {
  return (Insn >> 30) + ((Insn & 0x4800000) == 0x4800000 ? 4 : 0);
}
// The scale of an ldp or stp's offset: its registers' size, which a vector
// pair states in its top two bits and an integer pair in its top bit.
inline unsigned getPairScale(uint32_t Insn) {
  return 2 + (Insn & 0x04000000 ? Insn >> 30 : Insn >> 31);
}
inline unsigned getLEB128Size(ArrayRef<uint8_t> Field) {
  const uint8_t *Last =
      llvm::find_if(Field, [](uint8_t C) { return !(C & 0x80); });
  return Last == Field.end() ? 0 : Last - Field.begin() + 1;
}
} // namespace detail

/// The value a relocation's field holds, Field the bytes from it on: its
/// addend, in bytes for a scaled field.
inline int64_t readRelocField(RelocField F, ArrayRef<uint8_t> Field) {
  switch (F) {
  case RelocField::ULEB:
    return decodeULEB128(Field.data(), nullptr, Field.end());
  case RelocField::SLEB:
    return decodeSLEB128(Field.data(), nullptr, Field.end());
  // A load or store's offset, as the addend of a PAIR, is a signed byte
  // count of 12 bits; a page offset takes its low 12 bits alike.
  case RelocField::Imm12Ldr: {
    uint32_t Insn = support::endian::read32le(Field.data());
    return SignExtend64<12>(((Insn >> 10) & 0xfff)
                            << detail::getLdrScale(Insn));
  }
  case RelocField::Pair7: {
    uint32_t Insn = support::endian::read32le(Field.data());
    return SignExtend64<7>(Insn >> 15) *
           (int64_t(1) << detail::getPairScale(Insn));
  }
  default:
    break;
  }
  const detail::FieldBits *B = detail::getFieldBits(F);
  if (!B)
    return 0;
  uint64_t W = detail::readWord(Field.data(), B->Bytes), X = 0;
  unsigned At = 0;
  for (auto R : B->Ranges) {
    if (!R.Width)
      break;
    X |= (W >> R.Low & maskTrailingOnes<uint64_t>(R.Width)) << At;
    At += R.Width;
  }
  if (B->ThumbJ)
    X = detail::flipThumbJ(X);
  return (B->Signed ? SignExtend64(X, At) : int64_t(X)) *
         (int64_t(1) << B->Shift);
}

/// Returns true if \p Field, the bytes from a field of form \p F on, can hold
/// \p V; \p Aligned is false where V is not a multiple of the field's scale.
inline bool relocFieldFits(RelocField F, int64_t V, ArrayRef<uint8_t> Field,
                           bool &Aligned) {
  Aligned = true;
  switch (F) {
  case RelocField::ULEB: {
    unsigned Size = detail::getLEB128Size(Field);
    return Size && V >= 0 && isUIntN(7 * Size, V);
  }
  case RelocField::SLEB: {
    unsigned Size = detail::getLEB128Size(Field);
    return Size && isIntN(7 * Size, V);
  }
  // A page offset is a byte offset that stays in the page.
  case RelocField::Imm12Ldr: {
    unsigned Scale =
        detail::getLdrScale(support::endian::read32le(Field.data()));
    Aligned = !(V & ((1 << Scale) - 1));
    return isUInt<12>(V);
  }
  case RelocField::Pair7: {
    unsigned Scale =
        detail::getPairScale(support::endian::read32le(Field.data()));
    Aligned = !(V & ((1 << Scale) - 1));
    return isInt<7>(V >> Scale);
  }
  case RelocField::LogImm: {
    uint64_t Imm;
    return AArch64_AM::processLogicalImmediate(
        V, support::endian::read32le(Field.data()) >> 31 ? 64 : 32, Imm);
  }
  default:
    break;
  }
  const detail::FieldBits *B = detail::getFieldBits(F);
  if (!B)
    return true;
  Aligned = !(V & ((1 << B->AlignLog2) - 1));
  int64_t W = V >> B->Shift;
  unsigned Width = detail::getWidth(*B);
  return B->Signed ? isIntN(Width, W) : isUIntN(Width, W);
}
/// Returns true if the field of form \p F that \p Field begins with holds
/// zero.
inline bool relocFieldIsZero(RelocField F, ArrayRef<uint8_t> Field) {
  const detail::FieldBits *B = detail::getFieldBits(F);
  if (!B || B->ThumbJ)
    return !readRelocField(F, Field);
  uint64_t Mask = 0;
  for (auto R : B->Ranges) {
    if (!R.Width)
      break;
    Mask |= maskTrailingOnes<uint64_t>(R.Width) << R.Low;
  }
  return !(detail::readWord(Field.data(), B->Bytes) & Mask);
}

/// Writes \p V into the field of form \p F that \p Field begins with, keeping
/// the instruction's other bits, its low bits where it does not fit.
inline void writeRelocField(RelocField F, MutableArrayRef<uint8_t> Field,
                            int64_t V) {
  uint8_t *P = Field.data();
  switch (F) {
  case RelocField::ULEB:
    encodeULEB128(V, P, detail::getLEB128Size(Field));
    return;
  case RelocField::SLEB:
    encodeSLEB128(V, P, detail::getLEB128Size(Field));
    return;
  case RelocField::Imm12Ldr: {
    uint32_t Insn = support::endian::read32le(P);
    unsigned Scale = detail::getLdrScale(Insn);
    support::endian::write32le(P, (Insn & ~(0xfffu << 10)) |
                                      ((V >> Scale) & (0xfff >> Scale)) << 10);
    return;
  }
  case RelocField::Pair7: {
    uint32_t Insn = support::endian::read32le(P);
    unsigned Scale = detail::getPairScale(Insn);
    support::endian::write32le(P, (Insn & ~(0x7fu << 15)) |
                                      ((V >> Scale) & 0x7f) << 15);
    return;
  }
  case RelocField::LogImm: {
    uint32_t Insn = support::endian::read32le(P);
    uint64_t Imm = 0;
    AArch64_AM::processLogicalImmediate(V, Insn >> 31 ? 64 : 32, Imm);
    support::endian::write32le(P, (Insn & ~(0x1fffu << 10)) | Imm << 10);
    return;
  }
  default:
    break;
  }
  const detail::FieldBits *B = detail::getFieldBits(F);
  if (!B)
    return;
  uint64_t X = uint64_t(V >> B->Shift);
  if (B->ThumbJ)
    X = detail::flipThumbJ(X);
  uint64_t W = detail::readWord(P, B->Bytes);
  for (auto R : B->Ranges) {
    if (!R.Width)
      break;
    uint64_t M = maskTrailingOnes<uint64_t>(R.Width);
    W = (W & ~(M << R.Low)) | (X & M) << R.Low;
    X = R.Width == 64 ? 0 : X >> R.Width;
  }
  detail::writeWord(P, B->Bytes, W);
}

/// Returns the bytes a field of form \p F spans, or 0 for a LEB128 and a form
/// with no field.
inline unsigned getRelocFieldSize(RelocField F) {
  if (F == RelocField::Imm12Ldr || F == RelocField::LogImm ||
      F == RelocField::Pair7)
    return 4;
  return detail::FieldsBits[size_t(F)].Bytes;
}

/// Returns N where a branch through a field of form \p F reaches a target
/// whose distance is an N-bit signed integer, or 0 for a form no branch has.
inline unsigned getBranchReach(RelocField F) {
  switch (F) {
  case RelocField::Br26:
  case RelocField::Br19:
  case RelocField::Br14:
  case RelocField::ThumbBr20:
  case RelocField::ThumbBr24: {
    const detail::FieldBits &B = detail::FieldsBits[size_t(F)];
    return detail::getWidth(B) + B.Shift;
  }
  default:
    return 0;
  }
}

namespace detail {
// Returns false where Field does not hold the instructions a field of form F
// is in: a movw and a movt, each with a Thumb-2 immediate.
inline bool hasFieldInstructions(RelocField F, ArrayRef<uint8_t> Field) {
  if (F != RelocField::ThumbMov32)
    return true;
  using support::endian::read16le;
  auto IsMov = [&](unsigned At, uint16_t Op) {
    return (read16le(&Field[At]) & 0xfbf0) == Op &&
           !(read16le(&Field[At + 2]) & 0x8000);
  };
  return IsMov(0, 0xf240) && IsMov(4, 0xf2c0);
}
} // namespace detail

/// Whether a relocation's value fits its field.
enum class RelocFit : uint8_t { Fits, OutOfRange, Misaligned, BadInstruction };

/// Applies relocation type \p Type, of row \p Row, to the field that
/// \p Field begins with: \p S stands for the symbol as Row's expression
/// counts it (its RVA, its offset in its section, its section's index or its
/// offset from the thread pointer), \p P is the field's RVA and \p ImageBase
/// the image's base. A value that does not fit or is misaligned is written
/// as the field takes it and reported.
inline RelocFit applyReloc(const RelocRow &Row, uint16_t Type,
                           MutableArrayRef<uint8_t> Field, int64_t S, int64_t P,
                           uint64_t ImageBase = 0) {
  if (!detail::hasFieldInstructions(Row.Field, Field))
    return RelocFit::BadInstruction;
  int64_t V =
      S + (Row.has(RelocFlag::NoAddend) ? 0 : readRelocField(Row.Field, Field));
  switch (Row.Expr) {
  case RelocExpr::VA:
    V += ImageBase;
    break;
  case RelocExpr::PC:
    V -= P;
    break;
  case RelocExpr::PCEnd:
    V -= P + getRelocFieldSize(Row.Field) + getRelocK(Row, Type);
    break;
  case RelocExpr::Page:
    V = (V >> 12) - (P >> 12);
    break;
  default:
    break;
  }
  switch (Row.Part) {
  case RelocPart::Whole:
    break;
  case RelocPart::Lo12:
    V &= 0xfff;
    break;
  case RelocPart::Hi12:
    V >>= 12;
    break;
  case RelocPart::Hi16:
    V >>= 16;
    break;
  }
  bool Aligned;
  bool Fits = relocFieldFits(Row.Field, V, Field, Aligned);
  writeRelocField(Row.Field, Field, V);
  return !Aligned                            ? RelocFit::Misaligned
         : Fits || Row.has(RelocFlag::Wraps) ? RelocFit::Fits
                                             : RelocFit::OutOfRange;
}

} // namespace COFF
} // namespace llvm

#endif // LLVM_BINARYFORMAT_COFFRELOCFIELD_H
