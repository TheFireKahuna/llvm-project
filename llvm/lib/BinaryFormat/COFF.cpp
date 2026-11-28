//===- llvm/BinaryFormat/COFF.cpp - The COFF format -----------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/BinaryFormat/COFF.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Support/AArch64LogicalImmediate.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"

using namespace llvm;

// Maximum offsets for different string table entry encodings.
enum : unsigned { Max7DecimalOffset = 9999999U };
enum : uint64_t { MaxBase64Offset = 0xFFFFFFFFFULL }; // 64^6, including 0

// Encode a string table entry offset in base 64, padded to 6 chars, and
// prefixed with a double slash: '//AAAAAA', '//AAAAAB', ...
// Buffer must be at least 8 bytes large. No terminating null appended.
static void encodeBase64StringEntry(char *Buffer, uint64_t Value) {
  assert(Value > Max7DecimalOffset && Value <= MaxBase64Offset &&
         "Illegal section name encoding for value");

  static const char Alphabet[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
                                 "abcdefghijklmnopqrstuvwxyz"
                                 "0123456789+/";

  Buffer[0] = '/';
  Buffer[1] = '/';

  char *Ptr = Buffer + 7;
  for (unsigned i = 0; i < 6; ++i) {
    unsigned Rem = Value % 64;
    Value /= 64;
    *(Ptr--) = Alphabet[Rem];
  }
}

bool llvm::COFF::encodeSectionName(char *Out, uint64_t Offset) {
  if (Offset <= Max7DecimalOffset) {
    // Offsets of 7 digits or less are encoded in ASCII.
    SmallVector<char, COFF::NameSize> Buffer;
    Twine('/').concat(Twine(Offset)).toVector(Buffer);
    assert(Buffer.size() <= COFF::NameSize && Buffer.size() >= 2);
    std::memcpy(Out, Buffer.data(), Buffer.size());
    return true;
  }

  if (Offset <= MaxBase64Offset) {
    // Starting with 10,000,000, offsets are encoded as base64.
    encodeBase64StringEntry(Out, Offset);
    return true;
  }

  // The offset is too large to be encoded.
  return false;
}

bool llvm::COFF::isVagueEntityName(StringRef Name) {
  if (Name.starts_with("?") || Name.starts_with("."))
    return false;
  if (!Name.consume_front("_Z"))
    return true;
  return !is_contained({"TV", "TT", "TC", "TS", "GV", "TH", "TW"},
                       Name.take_front(2));
}

void llvm::COFF::encodeLinkFact(raw_ostream &OS, uint64_t Symbol, uint64_t Tag,
                                ArrayRef<uint64_t> Operands) {
  SmallString<16> Bytes;
  raw_svector_ostream BytesOS(Bytes);
  for (uint64_t Operand : Operands)
    encodeULEB128(Operand, BytesOS);
  encodeULEB128(Symbol, OS);
  encodeULEB128(Tag, OS);
  encodeULEB128(Bytes.size(), OS);
  OS << Bytes;
}

bool llvm::COFF::isGuardCFAddressTakingSection(StringRef SectionName) {
  return SectionName.split('$').first != ".pdata" &&
         !SectionName.starts_with(".debug") &&
         !SectionName.ends_with("_$fo_rvas$");
}

bool llvm::COFF::isGuardCFAddressTakingRelocation(uint16_t Machine,
                                                  uint16_t Type) {
  if (relocationNamesNoSymbol(Type))
    return false;
  switch (Machine) {
  case IMAGE_FILE_MACHINE_I386:
    return Type != IMAGE_REL_I386_REL32;
  case IMAGE_FILE_MACHINE_AMD64:
  case IMAGE_FILE_MACHINE_ARM64:
    // A type's row states whether it does; a fork type of another machine
    // takes no address.
    if (const RelocRow *R = getRelocRow(Machine, Type))
      return R->has(RelocFlag::Address);
    return !(Type >> 15);
  default:
    return true;
  }
}

namespace {
// A field of up to two bit ranges in a little-endian word: the value's low
// Width0 bits at bit Low0, the next Width1 bits at Low1, counting units of
// 1 << Scale bytes.
struct FieldBits {
  uint8_t Bytes, Scale;
  bool Signed;
  uint8_t Low0, Width0, Low1, Width1;
};
} // namespace

// Each RelocField's bits, in the enumeration's order; Bytes is zero for a
// field read otherwise.
// clang-format off
static constexpr FieldBits FieldsBits[] = {
    {0, 0, false, 0, 0, 0, 0},   // None
    {0, 0, false, 0, 0, 0, 0},   // Unsupported
    {1, 0, true, 0, 8, 0, 0},    // S8
    {1, 0, false, 0, 8, 0, 0},   // U8
    {2, 0, true, 0, 16, 0, 0},   // S16
    {2, 0, false, 0, 16, 0, 0},  // U16
    {4, 0, true, 0, 32, 0, 0},   // S32
    {4, 0, false, 0, 32, 0, 0},  // U32
    {8, 0, true, 0, 64, 0, 0},   // S64
    {1, 2, false, 0, 8, 0, 0},   // Words8
    {2, 2, false, 0, 16, 0, 0},  // Words16
    {4, 2, false, 0, 18, 0, 0},  // Words18
    {2, 0, false, 0, 8, 12, 4},  // Epilog
    {0, 0, false, 0, 0, 0, 0},   // ULEB
    {0, 0, false, 0, 0, 0, 0},   // SLEB
    {4, 0, false, 10, 12, 0, 0}, // Imm12
    {0, 0, false, 0, 0, 0, 0},   // Imm12Ldr
    {4, 0, true, 29, 2, 5, 19},  // Adr21
    {4, 2, true, 0, 26, 0, 0},   // Br26
    {4, 2, true, 5, 19, 0, 0},   // Br19
    {4, 2, true, 5, 14, 0, 0},   // Br14
    {4, 0, false, 5, 16, 0, 0},  // Movw16
    {0, 0, false, 0, 0, 0, 0},   // LogImm
};
// clang-format on
static_assert(std::size(FieldsBits) == size_t(COFF::RelocField::LogImm) + 1);

static const FieldBits *getFieldBits(COFF::RelocField F) {
  const FieldBits &B = FieldsBits[size_t(F)];
  return B.Bytes ? &B : nullptr;
}

static uint64_t readWord(const uint8_t *P, unsigned Bytes) {
  uint64_t W = 0;
  for (unsigned I = 0; I != Bytes; ++I)
    W |= uint64_t(P[I]) << (8 * I);
  return W;
}

static void writeWord(uint8_t *P, unsigned Bytes, uint64_t W) {
  for (unsigned I = 0; I != Bytes; ++I)
    P[I] = W >> (8 * I);
}

// A load or store's size, by which its offset is scaled; a 128-bit SIMD
// access's is 16.
static unsigned getLdrScale(uint32_t Insn) {
  return (Insn >> 30) + ((Insn & 0x4800000) == 0x4800000 ? 4 : 0);
}

// The length of the LEB128 that Field begins with, or 0 where it does not end.
static unsigned getLEB128Size(ArrayRef<uint8_t> Field) {
  const uint8_t *Last = find_if(Field, [](uint8_t C) { return !(C & 0x80); });
  return Last == Field.end() ? 0 : Last - Field.begin() + 1;
}

int64_t COFF::readRelocField(RelocField F, ArrayRef<uint8_t> Field) {
  switch (F) {
  case RelocField::ULEB:
    return decodeULEB128(Field.data(), nullptr, Field.end());
  case RelocField::SLEB:
    return decodeSLEB128(Field.data(), nullptr, Field.end());
  case RelocField::Imm12Ldr: {
    uint32_t Insn = support::endian::read32le(Field.data());
    return int64_t((Insn >> 10) & 0xfff) << getLdrScale(Insn);
  }
  default:
    break;
  }
  const FieldBits *B = getFieldBits(F);
  if (!B)
    return 0;
  uint64_t W = readWord(Field.data(), B->Bytes);
  uint64_t X = W >> B->Low0 & maskTrailingOnes<uint64_t>(B->Width0);
  if (B->Width1)
    X |= (W >> B->Low1 & maskTrailingOnes<uint64_t>(B->Width1)) << B->Width0;
  unsigned Width = B->Width0 + B->Width1;
  return (B->Signed ? SignExtend64(X, Width) : int64_t(X)) * (1 << B->Scale);
}

bool COFF::relocFieldFits(RelocField F, int64_t V, ArrayRef<uint8_t> Field,
                          bool &Aligned) {
  Aligned = true;
  switch (F) {
  case RelocField::ULEB: {
    unsigned Size = getLEB128Size(Field);
    return Size && V >= 0 && isUIntN(7 * Size, V);
  }
  case RelocField::SLEB: {
    unsigned Size = getLEB128Size(Field);
    return Size && isIntN(7 * Size, V);
  }
  // A page offset is a byte offset that stays in the page.
  case RelocField::Imm12Ldr: {
    unsigned Scale = getLdrScale(support::endian::read32le(Field.data()));
    Aligned = !(V & ((1 << Scale) - 1));
    return isUInt<12>(V);
  }
  case RelocField::LogImm: {
    uint64_t Imm;
    return AArch64_AM::processLogicalImmediate(
        V, support::endian::read32le(Field.data()) >> 31 ? 64 : 32, Imm);
  }
  default:
    break;
  }
  const FieldBits *B = getFieldBits(F);
  if (!B)
    return true;
  Aligned = !(V & ((1 << B->Scale) - 1));
  int64_t W = V >> B->Scale;
  unsigned Width = B->Width0 + B->Width1;
  return B->Signed ? isIntN(Width, W) : isUIntN(Width, W);
}

void COFF::writeRelocField(RelocField F, MutableArrayRef<uint8_t> Field,
                           int64_t V) {
  uint8_t *P = Field.data();
  switch (F) {
  case RelocField::ULEB:
    encodeULEB128(V, P, getLEB128Size(Field));
    return;
  case RelocField::SLEB:
    encodeSLEB128(V, P, getLEB128Size(Field));
    return;
  case RelocField::Imm12Ldr: {
    uint32_t Insn = support::endian::read32le(P);
    unsigned Scale = getLdrScale(Insn);
    support::endian::write32le(P, (Insn & ~(0xfffu << 10)) |
                                      ((V >> Scale) & (0xfff >> Scale)) << 10);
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
  const FieldBits *B = getFieldBits(F);
  if (!B)
    return;
  uint64_t X = uint64_t(V >> B->Scale);
  uint64_t M0 = maskTrailingOnes<uint64_t>(B->Width0);
  uint64_t M1 = maskTrailingOnes<uint64_t>(B->Width1);
  uint64_t W = readWord(P, B->Bytes);
  W = (W & ~(M0 << B->Low0)) | (X & M0) << B->Low0;
  if (B->Width1)
    W = (W & ~(M1 << B->Low1)) | (X >> B->Width0 & M1) << B->Low1;
  writeWord(P, B->Bytes, W);
}

llvm::StringRef llvm::COFF::getLLVMRelocName(uint16_t Machine, uint16_t Type) {
  const RelocRow *R = Type >> 15 ? getRelocRow(Machine, Type) : nullptr;
  return R ? R->Name : StringRef();
}

uint16_t llvm::COFF::getLLVMRelocType(uint16_t Machine, StringRef Name) {
  uint16_t Type = 0;
  forEachRelocRow(Machine, [&](const RelocRow &R) {
    if (!Type && R.Type >> 15 && Name == R.Name)
      Type = R.Type;
  });
  return Type;
}

uint16_t llvm::COFF::getFusedMarker(uint16_t Machine, FusedUse Use) {
  uint16_t Type = 0;
  forEachRelocRow(Machine, [&](const RelocRow &R) {
    if (!Type && R.Type >> 15 && R.Use == Use)
      Type = R.Type;
  });
  return Type;
}
