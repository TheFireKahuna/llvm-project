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
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/Support/AArch64LogicalImmediate.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/raw_ostream.h"
#include <array>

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

// Each RelocField's bits, in the enumeration's order; Bytes is zero for a
// field read otherwise.
// clang-format off
constexpr COFF::detail::FieldBits COFF::detail::FieldsBits[] = {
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
    {0, 0, 0, false, false, {}},                          // Pair7
};
// clang-format on
static_assert(std::size(COFF::detail::FieldsBits) ==
              size_t(COFF::RelocField::Pair7) + 1);

using COFF::detail::RelocRows;

// A row of a machine's table T: Members numbers from Type, the first of them
// Prefixes bytes behind its opcode.
#define COFF_ROW(Index, Type, Name, Prefixes, Members, Field, Expr, Part, K,   \
                 Use, Flags, Site, Before, After)                              \
  T.R[Index] = {Type,                                                          \
                COFF::RelocField::Field,                                       \
                COFF::RelocExpr::Expr,                                         \
                COFF::RelocPart::Part,                                         \
                K,                                                             \
                COFF::FusedUse::Use,                                           \
                Prefixes,                                                      \
                COFF::RelocSite::Site,                                         \
                Before,                                                        \
                After,                                                         \
                Members,                                                       \
                Flags,                                                         \
                Name};
// The native types of the machine whose names begin with MachinePrefix; a
// machine other than AMD64 and ARM64 states no sites.
#define COFF_NATIVE_SITED(Name, Value, Field, Expr, Part, K, Use, Flags, Site, \
                          Before, After)                                       \
  COFF_ROW(Value, Value, MachinePrefix #Name, 0, 1, Field, Expr, Part, K, Use, \
           Flags, Site, Before, After)
#define COFF_NATIVE(Name, Value, F, Expr, Part, K, Use, Flags)                 \
  COFF_ROW(Value, Value, MachinePrefix #Name, 0, 1, F, Expr, Part, K, Use,     \
           Flags, Field, 0, 0)
static constexpr RelocRows<64> makeNativeRows(uint16_t Machine) {
  using namespace COFF::RelocFlag;
  RelocRows<64> T;
  switch (Machine) {
  case COFF::IMAGE_FILE_MACHINE_AMD64: {
#define COFF_RELOC COFF_NATIVE_SITED
#define MachinePrefix "IMAGE_REL_AMD64_"
#include "llvm/BinaryFormat/COFFRelocs/AMD64.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_ARM64: {
#define COFF_RELOC COFF_NATIVE_SITED
#define MachinePrefix "IMAGE_REL_ARM64_"
#include "llvm/BinaryFormat/COFFRelocs/ARM64.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_I386: {
#define COFF_RELOC COFF_NATIVE
#define MachinePrefix "IMAGE_REL_I386_"
#include "llvm/BinaryFormat/COFFRelocs/I386.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_ARMNT: {
#define COFF_RELOC COFF_NATIVE
#define MachinePrefix "IMAGE_REL_ARM_"
#include "llvm/BinaryFormat/COFFRelocs/ARM.def"
#undef MachinePrefix
    break;
  }
  case COFF::IMAGE_FILE_MACHINE_R4000: {
#define COFF_RELOC COFF_NATIVE
#define MachinePrefix "IMAGE_REL_MIPS_"
#include "llvm/BinaryFormat/COFFRelocs/MIPS.def"
#undef MachinePrefix
    break;
  }
  }
  return T;
}
#undef COFF_NATIVE_SITED
#undef COFF_NATIVE

#define COFF_LLVM_SINGLE(Name, Field, Expr, Part, K, Use, Flags, Site, Before, \
                         After)                                                \
  COFF_ROW(COFF::IMAGE_REL_LLVM_##Name & 0x7f, COFF::IMAGE_REL_LLVM_##Name,    \
           "IMAGE_REL_LLVM_" #Name, 0, 1, Field, Expr, Part, K, Use, Flags,    \
           Site, Before, After)
#define COFF_LLVM_COUNTED_MEMBER(Name, Suffix, P, Min, Field, Expr, Part, K,   \
                                 Use, Flags, Site, Before, After)              \
  COFF_ROW(COFF::IMAGE_REL_LLVM_##Name##Suffix & 0x7f,                         \
           COFF::IMAGE_REL_LLVM_##Name##Suffix,                                \
           "IMAGE_REL_LLVM_" #Name #Suffix, Min + P, 1, Field, Expr, Part, K,  \
           Use, (Flags) | Counted, Site, Before, After)
#define COFF_LLVM_COUNTED(Name, Min, Field, Expr, Part, K, Use, Flags, Site,   \
                          Before, After)                                       \
  COFF_LLVM_COUNTED_MEMBER(Name, , 0, Min, Field, Expr, Part, K, Use, Flags,   \
                           Site, Before, After)                                \
  COFF_LLVM_COUNTED_MEMBER(Name, _P1, 1, Min, Field, Expr, Part, K, Use,       \
                           Flags, Site, Before, After)                         \
  COFF_LLVM_COUNTED_MEMBER(Name, _P2, 2, Min, Field, Expr, Part, K, Use,       \
                           Flags, Site, Before, After)                         \
  COFF_LLVM_COUNTED_MEMBER(Name, _P3, 3, Min, Field, Expr, Part, K, Use,       \
                           Flags, Site, Before, After)
static constexpr RelocRows<128> makeLLVMRows(uint16_t Machine) {
  using namespace COFF::RelocFlag;
  RelocRows<128> T;
  if (Machine == COFF::IMAGE_FILE_MACHINE_AMD64) {
#define COFF_LLVM_ROW COFF_LLVM_SINGLE
#define COFF_LLVM_COUNTED_ROW COFF_LLVM_COUNTED
#include "llvm/BinaryFormat/COFFRelocs/AMD64.def"
  } else {
#define COFF_LLVM_ROW COFF_LLVM_SINGLE
#define COFF_LLVM_COUNTED_ROW COFF_LLVM_COUNTED
#include "llvm/BinaryFormat/COFFRelocs/ARM64.def"
  }
  return T;
}
#undef COFF_LLVM_SINGLE
#undef COFF_LLVM_COUNTED_MEMBER
#undef COFF_LLVM_COUNTED

#define COFF_LLVM_FAMILY(Name, Members, Field, Expr, Part, K, Use, Flags,      \
                         Site, Before, After)                                  \
  COFF_ROW(COFF::getRelocFamilyIndex(COFF::IMAGE_REL_LLVM_##Name),             \
           COFF::IMAGE_REL_LLVM_##Name, "IMAGE_REL_LLVM_" #Name, 0, Members,   \
           Field, Expr, Part, K, Use, Flags, Site, Before, After)
static constexpr RelocRows<std::size(COFF::RelocFamilies)>
makeFamilyRows(uint16_t Machine) {
  using namespace COFF::RelocFlag;
  RelocRows<std::size(COFF::RelocFamilies)> T;
  if (Machine == COFF::IMAGE_FILE_MACHINE_AMD64) {
#define COFF_LLVM_FAMILY_ROW COFF_LLVM_FAMILY
#include "llvm/BinaryFormat/COFFRelocs/AMD64.def"
  } else {
#define COFF_LLVM_FAMILY_ROW COFF_LLVM_FAMILY
#include "llvm/BinaryFormat/COFFRelocs/ARM64.def"
  }
  return T;
}
#undef COFF_LLVM_FAMILY
#undef COFF_ROW

constexpr RelocRows<64> COFF::detail::AMD64NativeRows =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_AMD64);
constexpr RelocRows<64> COFF::detail::ARM64NativeRows =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_ARM64);
constexpr RelocRows<64> COFF::detail::I386NativeRows =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_I386);
constexpr RelocRows<64> COFF::detail::ARMNativeRows =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_ARMNT);
constexpr RelocRows<64> COFF::detail::MIPSNativeRows =
    makeNativeRows(COFF::IMAGE_FILE_MACHINE_R4000);
constexpr RelocRows<128> COFF::detail::AMD64LLVMRows =
    makeLLVMRows(COFF::IMAGE_FILE_MACHINE_AMD64);
constexpr RelocRows<128> COFF::detail::ARM64LLVMRows =
    makeLLVMRows(COFF::IMAGE_FILE_MACHINE_ARM64);
constexpr RelocRows<std::size(COFF::RelocFamilies)>
    COFF::detail::AMD64FamilyRows =
        makeFamilyRows(COFF::IMAGE_FILE_MACHINE_AMD64);
constexpr RelocRows<std::size(COFF::RelocFamilies)>
    COFF::detail::ARM64FamilyRows =
        makeFamilyRows(COFF::IMAGE_FILE_MACHINE_ARM64);

void COFF::forEachRelocRow(uint16_t Machine,
                           function_ref<void(const RelocRow &)> F) {
  const RelocRow *Native = detail::getNativeRows(Machine);
  if (!Native)
    return;
  for (size_t I = 0; I != 64; ++I)
    if (Native[I].Name)
      F(Native[I]);
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  if (!AMD64 && !isAnyArm64(Machine))
    return;
  const RelocRow *LLVM =
      AMD64 ? detail::AMD64LLVMRows.R : detail::ARM64LLVMRows.R;
  for (size_t I = 0; I != 128; ++I)
    if (LLVM[I].Name)
      F(LLVM[I]);
  const RelocRow *Families =
      AMD64 ? detail::AMD64FamilyRows.R : detail::ARM64FamilyRows.R;
  for (size_t I = 0; I != std::size(RelocFamilies); ++I)
    if (Families[I].Name)
      F(Families[I]);
}

bool llvm::COFF::isGuardCFAddressTakingRelocation(uint16_t Machine,
                                                  uint16_t Type) {
  if (relocationNamesNoSymbol(Machine, Type))
    return false;
  // A type's row states whether it does; one of LLVM's own types that the
  // machine does not have takes no address. ARM64EC and ARM64X objects count
  // every type.
  if (isAnyArm64(Machine) && Machine != IMAGE_FILE_MACHINE_ARM64)
    return true;
  if (const RelocRow *R = getRelocRow(Machine, Type))
    return R->has(RelocFlag::Address);
  return !(Type >> 15) || !detail::getNativeRows(Machine);
}

std::optional<uint32_t> llvm::COFF::getTlsBaseIndex(
    uint16_t Machine, ArrayRef<uint8_t> B,
    function_ref<bool(uint32_t, uint16_t)> HasRelocation) {
  if (Machine == IMAGE_FILE_MACHINE_AMD64) {
    if (B.size() < 22)
      return std::nullopt;
    unsigned R = (B[0] & 4) << 1 | (B[2] >> 3 & 7), D = B[9] >> 6 == 1;
    unsigned Base = (B[7] & 1) << 3 | (B[10] & 7);
    unsigned Index = (B[7] & 2) << 2 | (B[10] >> 3 & 7);
    const uint8_t *E = &B[11 + D];
    if (B.size() >= 22u + D && (B[0] & 0xfb) == 0x48 && B[1] == 0x8b &&
        (B[2] & 0xc7) == 0x05 && (B[7] & 0xfc) == (B[0] & 0xfc) &&
        B[8] == 0x8b && (B[9] & 0xbf) == (0x04 | (B[2] & 0x38)) &&
        ((Base & 7) == 5) == D && (Base == R) != (Index == R) && Index != 4 &&
        (!D || B[11] == 0) && E[0] == (0x48 | R >> 3) && E[1] == 0xc1 &&
        E[2] == (0xc8 | (R & 7)) && E[3] == TP_ROTATE && E[4] == B[0] &&
        E[5] == 0x33 && E[6] == B[2])
      return makeTlsBaseIndex(R, Base == R ? Index : Base, D);
    return std::nullopt;
  }
  if (B.size() < 24)
    return std::nullopt;
  auto Word = [&](uint32_t At) { return support::endian::read32le(&B[At]); };
  // adrp Xd and ldr Xd, [Xd, #lo12] of one symbol, Xd not register 31.
  auto Pair = [&](uint32_t At) {
    uint32_t Adrp = Word(At), Ldr = Word(At + 4), D = Adrp & 31;
    return (Adrp & 0x9f000000) == 0x90000000 && D != 31 &&
           (Ldr & 0xffc003ff) == (0xf9400000 | D << 5 | D) &&
           HasRelocation(At, IMAGE_REL_ARM64_PAGEBASE_REL21) &&
           HasRelocation(At + 4, IMAGE_REL_ARM64_PAGEOFFSET_12L);
  };
  uint32_t R = Word(0) & 31, Load = Word(8), TP = Load >> 5 & 31;
  uint32_t K = Word(12) & 31;
  if (Pair(0) && Pair(12) && K != R && TP != R && TP != 31 &&
      Load == (0xf8606800 | R << 16 | TP << 5 | R) &&
      Word(20) == (0xcac00000 | R << 16 | TP_ROTATE << 10 | K << 5 | R))
    return makeTlsBaseIndex(R, TP, K);
  return std::nullopt;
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
