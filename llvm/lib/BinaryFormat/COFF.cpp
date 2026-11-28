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

namespace {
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
} // namespace

// Each RelocField's bits, in the enumeration's order; Bytes is zero for a
// field read otherwise.
// clang-format off
static constexpr FieldBits FieldsBits[] = {
    {0, 0, 0, false, false, {}},                          // None
    {1, 0, 0, true, false, {{0, 8}}},                     // S8
    {1, 0, 0, false, false, {{0, 8}}},                    // U8
    {1, 0, 0, false, false, {{0, 7}}},                    // U7
    {2, 0, 0, true, false, {{0, 16}}},                    // S16
    {2, 0, 0, false, false, {{0, 16}}},                   // U16
    {4, 0, 0, true, false, {{0, 32}}},                    // S32
    {4, 0, 0, false, false, {{0, 32}}},                   // U32
    {8, 0, 0, true, false, {{0, 64}}},                    // S64
    {1, 2, 2, false, false, {{0, 8}}},                    // Words8
    {2, 2, 2, false, false, {{0, 16}}},                   // Words16
    {4, 2, 2, false, false, {{0, 18}}},                   // Words18
    {2, 0, 0, false, false, {{0, 8}, {12, 4}}},           // Epilog
    {0, 0, 0, false, false, {}},                          // ULEB
    {0, 0, 0, false, false, {}},                          // SLEB
    {4, 0, 0, false, false, {{10, 12}}},                  // Imm12
    {0, 0, 0, false, false, {}},                          // Imm12Ldr
    {4, 0, 0, true, false, {{29, 2}, {5, 19}}},           // Adr21
    {4, 2, 2, true, false, {{0, 26}}},                    // Br26
    {4, 2, 2, true, false, {{5, 19}}},                    // Br19
    {4, 2, 2, true, false, {{5, 14}}},                    // Br14
    {4, 0, 0, false, false, {{5, 16}}},                   // Movw16
    {0, 0, 0, false, false, {}},                          // LogImm
    {4, 1, 0, true, false,
     {{16, 11}, {0, 6}, {27, 1}, {29, 1}, {10, 1}}},      // ThumbBr20
    {4, 1, 0, true, true,
     {{16, 11}, {0, 10}, {27, 1}, {29, 1}, {10, 1}}},     // ThumbBr24
    {8, 0, 0, false, false,
     {{16, 8}, {28, 3}, {10, 1}, {0, 4},
      {48, 8}, {60, 3}, {42, 1}, {32, 4}}},               // ThumbMov32
    {4, 2, 2, false, false, {{0, 26}}},                   // MipsJmp
    {2, 16, 0, false, false, {{0, 16}}},                  // Hi16
};
// clang-format on
static_assert(std::size(FieldsBits) == size_t(COFF::RelocField::Hi16) + 1);

static const FieldBits *getFieldBits(COFF::RelocField F) {
  const FieldBits &B = FieldsBits[size_t(F)];
  return B.Bytes ? &B : nullptr;
}

static unsigned getWidth(const FieldBits &B) {
  unsigned W = 0;
  for (auto R : B.Ranges)
    W += R.Width;
  return W;
}

// A Thumb branch's I1 and I2, bits 22 and 21 of its halfword count, are
// stored as J1 and J2; the map is its own inverse.
static uint64_t flipThumbJ(uint64_t X) {
  uint64_t S = X >> 23 & 1;
  return X ^ ((S ^ 1) * 0x600000);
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
  // A load or store's offset, as the addend of a PAIR, is a signed byte
  // count of 12 bits; a page offset takes its low 12 bits alike.
  case RelocField::Imm12Ldr: {
    uint32_t Insn = support::endian::read32le(Field.data());
    return SignExtend64<12>(((Insn >> 10) & 0xfff) << getLdrScale(Insn));
  }
  default:
    break;
  }
  const FieldBits *B = getFieldBits(F);
  if (!B)
    return 0;
  uint64_t W = readWord(Field.data(), B->Bytes), X = 0;
  unsigned At = 0;
  for (auto R : B->Ranges) {
    if (R.Width)
      X |= (W >> R.Low & maskTrailingOnes<uint64_t>(R.Width)) << At;
    At += R.Width;
  }
  if (B->ThumbJ)
    X = flipThumbJ(X);
  return (B->Signed ? SignExtend64(X, At) : int64_t(X)) *
         (int64_t(1) << B->Shift);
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
  Aligned = !(V & ((1 << B->AlignLog2) - 1));
  int64_t W = V >> B->Shift;
  unsigned Width = getWidth(*B);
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
  uint64_t X = uint64_t(V >> B->Shift);
  if (B->ThumbJ)
    X = flipThumbJ(X);
  uint64_t W = readWord(P, B->Bytes);
  for (auto R : B->Ranges) {
    if (!R.Width)
      break;
    uint64_t M = maskTrailingOnes<uint64_t>(R.Width);
    W = (W & ~(M << R.Low)) | (X & M) << R.Low;
    X = R.Width == 64 ? 0 : X >> R.Width;
  }
  writeWord(P, B->Bytes, W);
}

// Each machine's rows, indexed by number: the native types', and AMD64's and
// ARM64's LLVM types' by their low seven bits.
template <size_t N> struct RelocRows {
  COFF::RelocRow R[N];
};

#define COFF_RELOC_ROW(Index, Type, Name, Field, Expr, Part, K, Use, Flags)    \
  T.R[Index] = {Type,                                                          \
                COFF::RelocField::Field,                                       \
                COFF::RelocExpr::Expr,                                         \
                COFF::RelocPart::Part,                                         \
                K,                                                             \
                COFF::FusedUse::Use,                                           \
                Flags,                                                         \
                Name};
static constexpr RelocRows<64> makeNativeRows(uint16_t Machine) {
  using namespace COFF::RelocFlag;
  RelocRows<64> T;
#define COFF_RELOC(Name, Value, Field, Expr, Part, K, Use, Flags)              \
  COFF_RELOC_ROW(Value, Value, MachinePrefix #Name, Field, Expr, Part, K, Use, \
                 Flags)
  switch (Machine) {
  case COFF::IMAGE_FILE_MACHINE_AMD64: {
#define MachinePrefix "IMAGE_REL_AMD64_"
#include "llvm/BinaryFormat/COFFRelocs/AMD64.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_ARM64: {
#define COFF_RELOC(Name, Value, Field, Expr, Part, K, Use, Flags)              \
  COFF_RELOC_ROW(Value, Value, MachinePrefix #Name, Field, Expr, Part, K, Use, \
                 Flags)
#define MachinePrefix "IMAGE_REL_ARM64_"
#include "llvm/BinaryFormat/COFFRelocs/ARM64.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_I386: {
#define COFF_RELOC(Name, Value, Field, Expr, Part, K, Use, Flags)              \
  COFF_RELOC_ROW(Value, Value, MachinePrefix #Name, Field, Expr, Part, K, Use, \
                 Flags)
#define MachinePrefix "IMAGE_REL_I386_"
#include "llvm/BinaryFormat/COFFRelocs/I386.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_ARMNT: {
#define COFF_RELOC(Name, Value, Field, Expr, Part, K, Use, Flags)              \
  COFF_RELOC_ROW(Value, Value, MachinePrefix #Name, Field, Expr, Part, K, Use, \
                 Flags)
#define MachinePrefix "IMAGE_REL_ARM_"
#include "llvm/BinaryFormat/COFFRelocs/ARM.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_R4000: {
#define COFF_RELOC(Name, Value, Field, Expr, Part, K, Use, Flags)              \
  COFF_RELOC_ROW(Value, Value, MachinePrefix #Name, Field, Expr, Part, K, Use, \
                 Flags)
#define MachinePrefix "IMAGE_REL_MIPS_"
#include "llvm/BinaryFormat/COFFRelocs/MIPS.def"
#undef MachinePrefix
    break;
  }
  }
  return T;
}

static constexpr RelocRows<128> makeLLVMRows(uint16_t Machine) {
  using namespace COFF::RelocFlag;
  RelocRows<128> T;
#define COFF_LLVM_ROW(Name, Field, Expr, Part, K, Use, Flags)                  \
  COFF_RELOC_ROW(COFF::IMAGE_REL_LLVM_##Name & 0x7f,                           \
                 COFF::IMAGE_REL_LLVM_##Name, "IMAGE_REL_LLVM_" #Name, Field,  \
                 Expr, Part, K, Use, Flags)
  if (Machine == COFF::IMAGE_FILE_MACHINE_AMD64) {
#include "llvm/BinaryFormat/COFFRelocs/AMD64.def"
  } else {
#define COFF_LLVM_ROW(Name, Field, Expr, Part, K, Use, Flags)                  \
  COFF_RELOC_ROW(COFF::IMAGE_REL_LLVM_##Name & 0x7f,                           \
                 COFF::IMAGE_REL_LLVM_##Name, "IMAGE_REL_LLVM_" #Name, Field,  \
                 Expr, Part, K, Use, Flags)
#include "llvm/BinaryFormat/COFFRelocs/ARM64.def"
  }
  return T;
}
#undef COFF_RELOC_ROW

static constexpr RelocRows<64> AMD64Native =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_AMD64);
static constexpr RelocRows<64> ARM64Native =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_ARM64);
static constexpr RelocRows<64> I386Native =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_I386);
static constexpr RelocRows<64> ARMNative =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_ARMNT);
static constexpr RelocRows<64> MIPSNative =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_R4000);
static constexpr RelocRows<128> AMD64LLVM =
    makeLLVMRows(COFF::IMAGE_FILE_MACHINE_AMD64);
static constexpr RelocRows<128> ARM64LLVM =
    makeLLVMRows(COFF::IMAGE_FILE_MACHINE_ARM64);

// REL32_INSN's row; its K is the type's low four bits.
static constexpr COFF::RelocRow Rel32InsnRow = {COFF::IMAGE_REL_LLVM_REL32_INSN,
                                                COFF::RelocField::S32,
                                                COFF::RelocExpr::PCEnd,
                                                COFF::RelocPart::Whole,
                                                0,
                                                COFF::FusedUse::None,
                                                0,
                                                "IMAGE_REL_LLVM_REL32_INSN"};

namespace {
struct MachineRows {
  const COFF::RelocRow *Native = nullptr, *LLVM = nullptr;
};
} // namespace

static MachineRows getMachineRows(uint16_t Machine) {
  switch (Machine) {
  case COFF::IMAGE_FILE_MACHINE_AMD64:
    return {AMD64Native.R, AMD64LLVM.R};
  case COFF::IMAGE_FILE_MACHINE_I386:
    return {I386Native.R, nullptr};
  case COFF::IMAGE_FILE_MACHINE_ARMNT:
    return {ARMNative.R, nullptr};
  case COFF::IMAGE_FILE_MACHINE_R4000:
    return {MIPSNative.R, nullptr};
  default:
    if (COFF::isAnyArm64(Machine))
      return {ARM64Native.R, ARM64LLVM.R};
    return {};
  }
}

const COFF::RelocRow *COFF::getRelocRow(uint16_t Machine, uint16_t Type) {
  MachineRows M = getMachineRows(Machine);
  const RelocRow *R =
      !M.Native                             ? nullptr
      : Type < 64                           ? &M.Native[Type]
      : (Type & 0xff80) == 0x8000 && M.LLVM ? &M.LLVM[Type & 0x7f]
      : Machine == IMAGE_FILE_MACHINE_AMD64 && isRel32Insn(Type) ? &Rel32InsnRow
                                                                 : nullptr;
  return R && R->Name ? R : nullptr;
}

void COFF::forEachRelocRow(uint16_t Machine,
                           function_ref<void(const RelocRow &)> F) {
  MachineRows M = getMachineRows(Machine);
  for (const RelocRow *Rows : {M.Native, M.LLVM})
    for (size_t I = 0, E = Rows == M.LLVM ? 128 : 64; Rows && I != E; ++I)
      if (Rows[I].Name)
        F(Rows[I]);
}

bool COFF::hasLLVMRelocFlag(uint16_t Type, uint16_t Flag) {
  if ((Type & 0xff80) != 0x8000)
    return false;
  const RelocRow &A = AMD64LLVM.R[Type & 0x7f], &B = ARM64LLVM.R[Type & 0x7f];
  return (A.Name && A.has(Flag)) || (B.Name && B.has(Flag));
}

bool llvm::COFF::isGuardCFAddressTakingRelocation(uint16_t Machine,
                                                  uint16_t Type) {
  if (relocationNamesNoSymbol(Type))
    return false;
  // A type's row states whether it does; a fork type of another machine
  // takes no address. ARM64EC and ARM64X objects count every type.
  if (isAnyArm64(Machine) && Machine != IMAGE_FILE_MACHINE_ARM64)
    return true;
  if (const RelocRow *R = getRelocRow(Machine, Type))
    return R->has(RelocFlag::Address);
  return !(Type >> 15) || !getMachineRows(Machine).Native;
}

unsigned COFF::getRelocFieldSize(RelocField F) {
  if (F == RelocField::Imm12Ldr || F == RelocField::LogImm)
    return 4;
  return FieldsBits[size_t(F)].Bytes;
}

// Returns false where Field does not hold the instructions a field of form F
// is in: a movw and a movt, each with a Thumb-2 immediate.
static bool hasFieldInstructions(COFF::RelocField F, ArrayRef<uint8_t> Field) {
  if (F != COFF::RelocField::ThumbMov32)
    return true;
  using support::endian::read16le;
  auto IsMov = [&](unsigned At, uint16_t Op) {
    return (read16le(&Field[At]) & 0xfbf0) == Op &&
           !(read16le(&Field[At + 2]) & 0x8000);
  };
  return IsMov(0, 0xf240) && IsMov(4, 0xf2c0);
}

COFF::RelocFit COFF::applyReloc(const RelocRow &Row, uint16_t Type,
                                MutableArrayRef<uint8_t> Field, int64_t S,
                                int64_t P, uint64_t ImageBase) {
  if (!hasFieldInstructions(Row.Field, Field))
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
    V -= P + getRelocFieldSize(Row.Field) +
         (isRel32Insn(Type) ? Type & 15 : Row.K);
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
