//===-- llvm/BinaryFormat/COFF.h --------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains an definitions used in Windows COFF Files.
//
// Structures and enums defined within this file where created using
// information from Microsoft's publicly available PE/COFF format document:
//
// Microsoft Portable Executable and Common Object File Format Specification
// Revision 8.1 - February 15, 2008
//
// As of 5/2/2010, hosted by Microsoft at:
// http://www.microsoft.com/whdc/system/platform/firmware/pecoff.mspx
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_BINARYFORMAT_COFF_H
#define LLVM_BINARYFORMAT_COFF_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Compiler.h"
#include "llvm/Support/DataTypes.h"
#include <array>
#include <cassert>
#include <optional>

namespace llvm {
class raw_ostream;

namespace COFF {

// The maximum number of sections that a COFF object can have (inclusive).
const int32_t MaxNumberOfSections16 = 65279;

// The PE signature bytes that follows the DOS stub header.
static const char PEMagic[] = {'P', 'E', '\0', '\0'};

static const char BigObjMagic[] = {
    '\xc7', '\xa1', '\xba', '\xd1', '\xee', '\xba', '\xa9', '\x4b',
    '\xaf', '\x20', '\xfa', '\xf6', '\x6a', '\xa4', '\xdc', '\xb8',
};

static const char ClGlObjMagic[] = {
    '\x38', '\xfe', '\xb3', '\x0c', '\xa5', '\xd9', '\xab', '\x4d',
    '\xac', '\x9b', '\xd6', '\xb6', '\x22', '\x26', '\x53', '\xc2',
};

// The signature bytes that start a .res file.
static const char WinResMagic[] = {
    '\x00', '\x00', '\x00', '\x00', '\x20', '\x00', '\x00', '\x00',
    '\xff', '\xff', '\x00', '\x00', '\xff', '\xff', '\x00', '\x00',
};

// Sizes in bytes of various things in the COFF format.
enum {
  Header16Size = 20,
  Header32Size = 56,
  NameSize = 8,
  Symbol16Size = 18,
  Symbol32Size = 20,
  SectionSize = 40,
  RelocationSize = 10
};

struct header {
  uint16_t Machine;
  int32_t NumberOfSections;
  uint32_t TimeDateStamp;
  uint32_t PointerToSymbolTable;
  uint32_t NumberOfSymbols;
  uint16_t SizeOfOptionalHeader;
  uint16_t Characteristics;
};

struct BigObjHeader {
  enum : uint16_t { MinBigObjectVersion = 2 };

  uint16_t Sig1; ///< Must be IMAGE_FILE_MACHINE_UNKNOWN (0).
  uint16_t Sig2; ///< Must be 0xFFFF.
  uint16_t Version;
  uint16_t Machine;
  uint32_t TimeDateStamp;
  uint8_t UUID[16];
  uint32_t unused1;
  uint32_t unused2;
  uint32_t unused3;
  uint32_t unused4;
  uint32_t NumberOfSections;
  uint32_t PointerToSymbolTable;
  uint32_t NumberOfSymbols;
};

enum MachineTypes : unsigned {
  MT_Invalid = 0xffff,

  IMAGE_FILE_MACHINE_UNKNOWN = 0x0,
  IMAGE_FILE_MACHINE_AM33 = 0x1D3,
  IMAGE_FILE_MACHINE_AMD64 = 0x8664,
  IMAGE_FILE_MACHINE_ARM = 0x1C0,
  IMAGE_FILE_MACHINE_ARMNT = 0x1C4,
  IMAGE_FILE_MACHINE_ARM64 = 0xAA64,
  IMAGE_FILE_MACHINE_ARM64EC = 0xA641,
  IMAGE_FILE_MACHINE_ARM64X = 0xA64E,
  IMAGE_FILE_MACHINE_EBC = 0xEBC,
  IMAGE_FILE_MACHINE_I386 = 0x14C,
  IMAGE_FILE_MACHINE_IA64 = 0x200,
  IMAGE_FILE_MACHINE_M32R = 0x9041,
  IMAGE_FILE_MACHINE_MIPS16 = 0x266,
  IMAGE_FILE_MACHINE_MIPSFPU = 0x366,
  IMAGE_FILE_MACHINE_MIPSFPU16 = 0x466,
  IMAGE_FILE_MACHINE_POWERPC = 0x1F0,
  IMAGE_FILE_MACHINE_POWERPCFP = 0x1F1,
  IMAGE_FILE_MACHINE_R4000 = 0x166,
  IMAGE_FILE_MACHINE_RISCV32 = 0x5032,
  IMAGE_FILE_MACHINE_RISCV64 = 0x5064,
  IMAGE_FILE_MACHINE_RISCV128 = 0x5128,
  IMAGE_FILE_MACHINE_SH3 = 0x1A2,
  IMAGE_FILE_MACHINE_SH3DSP = 0x1A3,
  IMAGE_FILE_MACHINE_SH4 = 0x1A6,
  IMAGE_FILE_MACHINE_SH5 = 0x1A8,
  IMAGE_FILE_MACHINE_THUMB = 0x1C2,
  IMAGE_FILE_MACHINE_WCEMIPSV2 = 0x169
};

template <typename T> bool isArm64EC(T Machine) {
  return Machine == IMAGE_FILE_MACHINE_ARM64EC ||
         Machine == IMAGE_FILE_MACHINE_ARM64X;
}

template <typename T> bool isAnyArm64(T Machine) {
  return Machine == IMAGE_FILE_MACHINE_ARM64 || isArm64EC(Machine);
}

template <typename T> bool is64Bit(T Machine) {
  return Machine == IMAGE_FILE_MACHINE_AMD64 || isAnyArm64(Machine);
}

enum Characteristics : unsigned {
  C_Invalid = 0,

  /// The file does not contain base relocations and must be loaded at its
  /// preferred base. If this cannot be done, the loader will error.
  IMAGE_FILE_RELOCS_STRIPPED = 0x0001,
  /// The file is valid and can be run.
  IMAGE_FILE_EXECUTABLE_IMAGE = 0x0002,
  /// COFF line numbers have been stripped. This is deprecated and should be
  /// 0.
  IMAGE_FILE_LINE_NUMS_STRIPPED = 0x0004,
  /// COFF symbol table entries for local symbols have been removed. This is
  /// deprecated and should be 0.
  IMAGE_FILE_LOCAL_SYMS_STRIPPED = 0x0008,
  /// Aggressively trim working set. This is deprecated and must be 0.
  IMAGE_FILE_AGGRESSIVE_WS_TRIM = 0x0010,
  /// Image can handle > 2GiB addresses.
  IMAGE_FILE_LARGE_ADDRESS_AWARE = 0x0020,
  /// Little endian: the LSB precedes the MSB in memory. This is deprecated
  /// and should be 0.
  IMAGE_FILE_BYTES_REVERSED_LO = 0x0080,
  /// Machine is based on a 32bit word architecture.
  IMAGE_FILE_32BIT_MACHINE = 0x0100,
  /// Debugging info has been removed.
  IMAGE_FILE_DEBUG_STRIPPED = 0x0200,
  /// If the image is on removable media, fully load it and copy it to swap.
  IMAGE_FILE_REMOVABLE_RUN_FROM_SWAP = 0x0400,
  /// If the image is on network media, fully load it and copy it to swap.
  IMAGE_FILE_NET_RUN_FROM_SWAP = 0x0800,
  /// The image file is a system file, not a user program.
  IMAGE_FILE_SYSTEM = 0x1000,
  /// The image file is a DLL.
  IMAGE_FILE_DLL = 0x2000,
  /// This file should only be run on a uniprocessor machine.
  IMAGE_FILE_UP_SYSTEM_ONLY = 0x4000,
  /// Big endian: the MSB precedes the LSB in memory. This is deprecated
  /// and should be 0.
  IMAGE_FILE_BYTES_REVERSED_HI = 0x8000
};

enum ResourceTypeID : unsigned {
  RID_Cursor = 1,
  RID_Bitmap = 2,
  RID_Icon = 3,
  RID_Menu = 4,
  RID_Dialog = 5,
  RID_String = 6,
  RID_FontDir = 7,
  RID_Font = 8,
  RID_Accelerator = 9,
  RID_RCData = 10,
  RID_MessageTable = 11,
  RID_Group_Cursor = 12,
  RID_Group_Icon = 14,
  RID_Version = 16,
  RID_DLGInclude = 17,
  RID_PlugPlay = 19,
  RID_VXD = 20,
  RID_AniCursor = 21,
  RID_AniIcon = 22,
  RID_HTML = 23,
  RID_Manifest = 24,
};

struct symbol {
  char Name[NameSize];
  uint32_t Value;
  int32_t SectionNumber;
  uint16_t Type;
  uint8_t StorageClass;
  uint8_t NumberOfAuxSymbols;
};

enum SymbolSectionNumber : int32_t {
  IMAGE_SYM_DEBUG = -2,
  IMAGE_SYM_ABSOLUTE = -1,
  IMAGE_SYM_UNDEFINED = 0
};

/// Storage class tells where and what the symbol represents
enum SymbolStorageClass {
  SSC_Invalid = 0xff,

  IMAGE_SYM_CLASS_END_OF_FUNCTION = -1,  ///< Physical end of function
  IMAGE_SYM_CLASS_NULL = 0,              ///< No symbol
  IMAGE_SYM_CLASS_AUTOMATIC = 1,         ///< Stack variable
  IMAGE_SYM_CLASS_EXTERNAL = 2,          ///< External symbol
  IMAGE_SYM_CLASS_STATIC = 3,            ///< Static
  IMAGE_SYM_CLASS_REGISTER = 4,          ///< Register variable
  IMAGE_SYM_CLASS_EXTERNAL_DEF = 5,      ///< External definition
  IMAGE_SYM_CLASS_LABEL = 6,             ///< Label
  IMAGE_SYM_CLASS_UNDEFINED_LABEL = 7,   ///< Undefined label
  IMAGE_SYM_CLASS_MEMBER_OF_STRUCT = 8,  ///< Member of structure
  IMAGE_SYM_CLASS_ARGUMENT = 9,          ///< Function argument
  IMAGE_SYM_CLASS_STRUCT_TAG = 10,       ///< Structure tag
  IMAGE_SYM_CLASS_MEMBER_OF_UNION = 11,  ///< Member of union
  IMAGE_SYM_CLASS_UNION_TAG = 12,        ///< Union tag
  IMAGE_SYM_CLASS_TYPE_DEFINITION = 13,  ///< Type definition
  IMAGE_SYM_CLASS_UNDEFINED_STATIC = 14, ///< Undefined static
  IMAGE_SYM_CLASS_ENUM_TAG = 15,         ///< Enumeration tag
  IMAGE_SYM_CLASS_MEMBER_OF_ENUM = 16,   ///< Member of enumeration
  IMAGE_SYM_CLASS_REGISTER_PARAM = 17,   ///< Register parameter
  IMAGE_SYM_CLASS_BIT_FIELD = 18,        ///< Bit field
  /// ".bb" or ".eb" - beginning or end of block
  IMAGE_SYM_CLASS_BLOCK = 100,
  /// ".bf" or ".ef" - beginning or end of function
  IMAGE_SYM_CLASS_FUNCTION = 101,
  IMAGE_SYM_CLASS_END_OF_STRUCT = 102, ///< End of structure
  IMAGE_SYM_CLASS_FILE = 103,          ///< File name
  /// Line number, reformatted as symbol
  IMAGE_SYM_CLASS_SECTION = 104,
  IMAGE_SYM_CLASS_WEAK_EXTERNAL = 105, ///< Duplicate tag
  /// External symbol in dmert public lib
  IMAGE_SYM_CLASS_CLR_TOKEN = 107
};

enum SymbolBaseType : unsigned {
  IMAGE_SYM_TYPE_NULL = 0,   ///< No type information or unknown base type.
  IMAGE_SYM_TYPE_VOID = 1,   ///< Used with void pointers and functions.
  IMAGE_SYM_TYPE_CHAR = 2,   ///< A character (signed byte).
  IMAGE_SYM_TYPE_SHORT = 3,  ///< A 2-byte signed integer.
  IMAGE_SYM_TYPE_INT = 4,    ///< A natural integer type on the target.
  IMAGE_SYM_TYPE_LONG = 5,   ///< A 4-byte signed integer.
  IMAGE_SYM_TYPE_FLOAT = 6,  ///< A 4-byte floating-point number.
  IMAGE_SYM_TYPE_DOUBLE = 7, ///< An 8-byte floating-point number.
  IMAGE_SYM_TYPE_STRUCT = 8, ///< A structure.
  IMAGE_SYM_TYPE_UNION = 9,  ///< An union.
  IMAGE_SYM_TYPE_ENUM = 10,  ///< An enumerated type.
  IMAGE_SYM_TYPE_MOE = 11,   ///< A member of enumeration (a specific value).
  IMAGE_SYM_TYPE_BYTE = 12,  ///< A byte; unsigned 1-byte integer.
  IMAGE_SYM_TYPE_WORD = 13,  ///< A word; unsigned 2-byte integer.
  IMAGE_SYM_TYPE_UINT = 14,  ///< An unsigned integer of natural size.
  IMAGE_SYM_TYPE_DWORD = 15  ///< An unsigned 4-byte integer.
};

enum SymbolComplexType : unsigned {
  IMAGE_SYM_DTYPE_NULL = 0,     ///< No complex type; simple scalar variable.
  IMAGE_SYM_DTYPE_POINTER = 1,  ///< A pointer to base type.
  IMAGE_SYM_DTYPE_FUNCTION = 2, ///< A function that returns a base type.
  IMAGE_SYM_DTYPE_ARRAY = 3,    ///< An array of base type.

  /// Type is formed as (base + (derived << SCT_COMPLEX_TYPE_SHIFT))
  SCT_COMPLEX_TYPE_SHIFT = 4
};

/// An object that LLVM writes for Windows Itanium or NT-POSIX states, in the
/// Type of each symbol of class IMAGE_SYM_CLASS_EXTERNAL or
/// IMAGE_SYM_CLASS_WEAK_EXTERNAL, the visibility of the symbol, and of a
/// definition what tells a link whether the image exports it. No other
/// producer sets these bits, and such an object leaves them zero in every
/// other symbol.
enum SymbolVisibility : uint16_t {
  /// The visibility, in two bits that hold what the st_other of an ELF symbol
  /// does. A reference states it as a definition does, and of the mentions of
  /// one name the most constraining holds.
  SymbolVisibilityMask = 0x0300,
  SymbolVisibilityDefault = 0x0000,
  SymbolVisibilityHidden = 0x0200,
  SymbolVisibilityProtected = 0x0300,
  /// The source marks the definition as one that its image exports: it states
  /// the definition's default or protected visibility, or declares it
  /// dllexport. Never with hidden visibility.
  SymbolExported = 0x0400,
  /// The definition exists only in the units that use it, so an image exports
  /// it only where it is marked or named, never for being visible.
  SymbolLinkOnce = 0x0800,
  /// The variable has one instance in the process even where an image binds
  /// its own references to its definitions: GCC's unique binding. Only with
  /// default visibility.
  SymbolUnique = 0x1000,
  /// What a definition alone states.
  SymbolDefinitionFlags = SymbolExported | SymbolLinkOnce | SymbolUnique,
  /// Every bit that states something.
  SymbolVisibilityBits = SymbolVisibilityMask | SymbolDefinitionFlags,
  /// The bits that state nothing yet, which are zero.
  SymbolVisibilityReserved = 0xE000,
};

/// Returns what the Type of a symbol states of its visibility and export.
inline uint16_t getSymbolVisibilityBits(uint16_t Type) {
  return Type & SymbolVisibilityBits;
}

/// Returns the visibility that the Type of a symbol states.
inline uint16_t getSymbolVisibility(uint16_t Type) {
  return Type & SymbolVisibilityMask;
}

/// Whether the Type of a symbol states its visibility and export as an object
/// may: no reserved bit, a visibility that exists, and the flags only of a
/// definition, which \p IsDefinition tells, in a combination that has a
/// meaning.
inline bool isValidSymbolVisibility(uint16_t Type, bool IsDefinition) {
  uint16_t Visibility = getSymbolVisibility(Type);
  if ((Type & SymbolVisibilityReserved) ||
      (Visibility && Visibility < SymbolVisibilityHidden))
    return false;
  if (!IsDefinition)
    return !(Type & SymbolDefinitionFlags);
  if ((Type & SymbolExported) && Visibility == SymbolVisibilityHidden)
    return false;
  bool IsFunction =
      (Type & 0xF0) >> SCT_COMPLEX_TYPE_SHIFT == IMAGE_SYM_DTYPE_FUNCTION;
  return !(Type & SymbolUnique) || (!Visibility && !IsFunction);
}

/// Returns the visibility of a name that one symbol states with \p A and
/// another with \p B: the more constraining, hidden before protected before
/// default.
inline uint16_t mergeSymbolVisibility(uint16_t A, uint16_t B) {
  A = getSymbolVisibility(A);
  B = getSymbolVisibility(B);
  return !A || (B && B < A) ? B : A;
}

/// Returns what holds of a name that one definition states with \p A and
/// another with \p B: the more constraining visibility, exported where either
/// is, and link-once or unique only where both are. A reference adds its
/// visibility alone, by mergeSymbolVisibility.
inline uint16_t mergeSymbolDefinitions(uint16_t A, uint16_t B) {
  return mergeSymbolVisibility(A, B) | ((A | B) & SymbolExported) |
         (A & B & (SymbolLinkOnce | SymbolUnique));
}

enum AuxSymbolType { IMAGE_AUX_SYMBOL_TYPE_TOKEN_DEF = 1 };

struct section {
  char Name[NameSize];
  uint32_t VirtualSize;
  uint32_t VirtualAddress;
  uint32_t SizeOfRawData;
  uint32_t PointerToRawData;
  uint32_t PointerToRelocations;
  uint32_t PointerToLineNumbers;
  uint16_t NumberOfRelocations;
  uint16_t NumberOfLineNumbers;
  uint32_t Characteristics;
};

enum SectionCharacteristics : uint32_t {
  SC_Invalid = 0xffffffff,

  IMAGE_SCN_TYPE_NOLOAD = 0x00000002,
  IMAGE_SCN_TYPE_NO_PAD = 0x00000008,
  IMAGE_SCN_CNT_CODE = 0x00000020,
  IMAGE_SCN_CNT_INITIALIZED_DATA = 0x00000040,
  IMAGE_SCN_CNT_UNINITIALIZED_DATA = 0x00000080,
  IMAGE_SCN_LNK_OTHER = 0x00000100,
  IMAGE_SCN_LNK_INFO = 0x00000200,
  IMAGE_SCN_LNK_REMOVE = 0x00000800,
  IMAGE_SCN_LNK_COMDAT = 0x00001000,
  IMAGE_SCN_GPREL = 0x00008000,
  IMAGE_SCN_MEM_PURGEABLE = 0x00020000,
  IMAGE_SCN_MEM_16BIT = 0x00020000,
  IMAGE_SCN_MEM_LOCKED = 0x00040000,
  IMAGE_SCN_MEM_PRELOAD = 0x00080000,
  IMAGE_SCN_ALIGN_1BYTES = 0x00100000,
  IMAGE_SCN_ALIGN_2BYTES = 0x00200000,
  IMAGE_SCN_ALIGN_4BYTES = 0x00300000,
  IMAGE_SCN_ALIGN_8BYTES = 0x00400000,
  IMAGE_SCN_ALIGN_16BYTES = 0x00500000,
  IMAGE_SCN_ALIGN_32BYTES = 0x00600000,
  IMAGE_SCN_ALIGN_64BYTES = 0x00700000,
  IMAGE_SCN_ALIGN_128BYTES = 0x00800000,
  IMAGE_SCN_ALIGN_256BYTES = 0x00900000,
  IMAGE_SCN_ALIGN_512BYTES = 0x00A00000,
  IMAGE_SCN_ALIGN_1024BYTES = 0x00B00000,
  IMAGE_SCN_ALIGN_2048BYTES = 0x00C00000,
  IMAGE_SCN_ALIGN_4096BYTES = 0x00D00000,
  IMAGE_SCN_ALIGN_8192BYTES = 0x00E00000,
  IMAGE_SCN_ALIGN_MASK = 0x00F00000,
  IMAGE_SCN_LNK_NRELOC_OVFL = 0x01000000,
  IMAGE_SCN_MEM_DISCARDABLE = 0x02000000,
  IMAGE_SCN_MEM_NOT_CACHED = 0x04000000,
  IMAGE_SCN_MEM_NOT_PAGED = 0x08000000,
  IMAGE_SCN_MEM_SHARED = 0x10000000,
  IMAGE_SCN_MEM_EXECUTE = 0x20000000,
  IMAGE_SCN_MEM_READ = 0x40000000,
  IMAGE_SCN_MEM_WRITE = 0x80000000
};

struct relocation {
  uint32_t VirtualAddress;
  uint32_t SymbolTableIndex;
  uint16_t Type;
};

enum RelocationTypeI386 : unsigned {
#define COFF_RELOC(Name, Value, ...) IMAGE_REL_I386_##Name = Value,
#include "llvm/BinaryFormat/COFFRelocs/I386.def"
};

enum RelocationTypeAMD64 : unsigned {
#define COFF_RELOC(Name, Value, ...) IMAGE_REL_AMD64_##Name = Value,
#include "llvm/BinaryFormat/COFFRelocs/AMD64.def"
};

enum RelocationTypesARM : unsigned {
#define COFF_RELOC(Name, Value, ...) IMAGE_REL_ARM_##Name = Value,
#include "llvm/BinaryFormat/COFFRelocs/ARM.def"
};

enum RelocationTypesARM64 : unsigned {
#define COFF_RELOC(Name, Value, ...) IMAGE_REL_ARM64_##Name = Value,
#include "llvm/BinaryFormat/COFFRelocs/ARM64.def"
};

enum RelocationTypesMips : unsigned {
#define COFF_RELOC(Name, Value, ...) IMAGE_REL_MIPS_##Name = Value,
#include "llvm/BinaryFormat/COFFRelocs/MIPS.def"
};

/// Relocation types of AMD64 and ARM64 objects that only LLD applies. A number
/// has one meaning on both machines, and a type is named on the machines that
/// have it. A family is named by its first number.
enum RelocationTypesLLVM : unsigned {
#define COFF_LLVM_RELOC(Name, Value) IMAGE_REL_LLVM_##Name = Value,
#include "llvm/BinaryFormat/COFFRelocs/LLVM.def"
#undef COFF_LLVM_RELOC
};

/// A family of relocation types: Count numbers from Base, of which a number
/// less Base states operands of the site.
struct RelocFamily {
  uint16_t Base, Count;
};
inline constexpr RelocFamily RelocFamilies[] = {
#define COFF_LLVM_RELOC(Name, Value)
#define COFF_LLVM_FAMILY(Name, Value, Count) {Value, Count},
#include "llvm/BinaryFormat/COFFRelocs/LLVM.def"
#undef COFF_LLVM_RELOC
};

/// Returns the index in RelocFamilies of the family \p Type is one of, or -1.
constexpr int getRelocFamilyIndex(uint16_t Type) {
  for (size_t I = 0; I != std::size(RelocFamilies); ++I)
    if (Type >= RelocFamilies[I].Base &&
        Type - RelocFamilies[I].Base < RelocFamilies[I].Count)
      return I;
  return -1;
}

/// Returns the first number of the family \p Type is one of, by which the
/// family is named, or \p Type where it is of none.
constexpr uint16_t getRelocFamily(uint16_t Type) {
  int I = getRelocFamilyIndex(Type);
  return I < 0 ? Type : RelocFamilies[I].Base;
}

/// Returns true for the types of IMAGE_REL_LLVM_REL32_INSN.
constexpr bool isRel32Insn(uint16_t Type) {
  return getRelocFamily(Type) == IMAGE_REL_LLVM_REL32_INSN;
}

/// The owned thread-local model's names: each one's symbol, and for an export
/// of the runtime, Id##Import, the import symbol an image reads it through.
namespace TP {
#define TP_EXPORT(Id, Name, Sealed)                                            \
  inline constexpr char Id[] = #Name, Id##Import[] = "__imp_" #Name Sealed;
#define TP_SYMBOL(Id, Name) inline constexpr char Id[] = #Name;
#include "llvm/BinaryFormat/ThreadPointer.inc"
/// The address space whose 32-bit loads the compiler makes fault probes.
inline constexpr unsigned FaultProbeAddrSpace = 280;
/// The fast-fail code of a thread pointer reloaded from its register's save
/// slot that names no block: FAST_FAIL_STACK_COOKIE_CHECK_FAILURE, a frame
/// overwritten.
inline constexpr unsigned ThreadPointerCheckFailure = 2;
} // namespace TP

/// How an instruction reads the register that a load of a pointer wrote,
/// where an object that LLVM writes for Windows Itanium or NT-POSIX states it
/// as a fused site.
enum class FusedUse : uint8_t {
  None,
  /// A copy of the whole register into another.
  Copy,
  /// A call through the register.
  Call,
  /// A jump through the register.
  Jump,
  /// The add of a constant to the register.
  Add,
  /// An access to memory at the register plus a constant.
  Access,
  /// The use of a word of a thread-local variable's record, which a marked
  /// access loaded into the register: of the address of the TLS index as an
  /// access does, and of an offset as one of the two registers that an
  /// instruction adds, in a memory operand or to give a third.
  Index,
  /// A test of the register for zero that one conditional jump alone reads.
  Test,
};

/// What the instruction or word at a relocation does with the symbol it
/// names, and so what a linker may make of it once it knows where the symbol
/// lives.
enum class RelocSite : uint8_t {
  /// A field that states nothing more: it holds a value computed from the
  /// symbol, and reads memory there if it is an instruction's.
  Field,
  /// A whole pointer-sized word of data holding the symbol's address.
  Word,
  /// An instruction that forms the symbol's address in a register, with room
  /// for a load of it.
  Address,
  /// A load of the pointer to the symbol, whose register anything may read.
  Load,
  /// A load of the pointer whose register only stated sites read.
  Read,
  /// A call through the pointer to the symbol.
  Call,
  /// A jump through the pointer to the symbol.
  Jump,
  /// A direct call or jump to the symbol.
  Branch,
  /// A field of data through which the symbol is only called.
  CallField,
  /// A test for zero of the pointer to the symbol.
  Test,
  /// An instruction that reads the register a Read set, as its row's Use
  /// says.
  Use,
  /// The page of the symbol, for the instruction after it: a load through it
  /// where the symbol is a pointer, and else the forming of an address.
  Page,
  /// A field of an object that states no sites, which nothing has classified.
  Opaque,
  /// It names no symbol, or does nothing with one that depends on where the
  /// symbol lives.
  None,
};
/// Where a relocation's value lies in its field and how it is encoded. S and
/// U are little-endian integers checked as signed or unsigned, U7 a 7-bit one
/// in a byte; Words count
/// 4-byte units, Words18 in the low 18 bits of a word; Epilog is a version-2
/// epilogue offset, its low byte in the first byte and its top four bits in
/// the second's high nibble; ULEB and SLEB keep their assembled length. The
/// rest are ARM64 instruction fields: Imm12 at bit 10 of an add, Imm12Ldr the
/// same scaled by the load or store's size, a byte offset of at most 12 bits
/// either way; Adr21 an adr or adrp's split immediate; Br26, Br19 and Br14 a
/// branch's word distance; Movw16 a movz or movk's immediate; LogImm a
/// bitmask immediate. ThumbBr20 and ThumbBr24 are a Thumb-2 conditional and
/// unconditional branch's halfword distance, ThumbMov32 a movw and movt pair's
/// 32-bit immediate, MipsJmp a MIPS jump's target in words, Hi16 the high
/// half of a value in 16 bits, and Pair7 an ARM64 ldp or stp's signed 7-bit
/// offset at bit 15, scaled by its registers' size.
enum class RelocField : uint8_t {
  None,
  S8,
  U8,
  U7,
  S16,
  U16,
  S32,
  U32,
  S64,
  Words8,
  Words16,
  Words18,
  Epilog,
  ULEB,
  SLEB,
  Imm12,
  Imm12Ldr,
  Adr21,
  Br26,
  Br19,
  Br14,
  Movw16,
  LogImm,
  ThumbBr20,
  ThumbBr24,
  ThumbMov32,
  MipsJmp,
  Hi16,
  Pair7,
};

/// What a relocation computes from its symbol's RVA S, its place's RVA P, the
/// addend A its field holds and, for a span, the RVA B its PAIR names: VA is
/// S + A plus the image base, RVA S + A, PC S + A - P, PCEnd S + A - P less
/// the field's size and the row's K, Page the distance in pages from P's page
/// to that of S + A, SecRel S's offset in its section plus A, SecIdx the
/// index of S's section, TpOff S's offset from the thread pointer plus A, and
/// Span S + A - B.
enum class RelocExpr : uint8_t {
  None,
  VA,
  RVA,
  PC,
  PCEnd,
  Page,
  SecRel,
  SecIdx,
  TpOff,
  Span,
};

/// The part of the value that the field holds: the whole value, its low 12
/// bits, or what is left above its low 12 or 16 bits.
enum class RelocPart : uint8_t { Whole, Lo12, Hi12, Hi16 };

namespace RelocFlag {
enum : uint16_t {
  /// Its SymbolTableIndex names no symbol (relocationNamesNoSymbol).
  NoSymbol = 1,
  /// The linker may change the size of the code at it
  /// (relocationMayResizeCode).
  Resizes = 2,
  /// The linker moves the AMD64 code after it (relocationMovesCode).
  Moves = 4,
  /// It may take the address of the function it names
  /// (isGuardCFAddressTakingRelocation).
  Address = 8,
  /// It is a fused site or a fused read, which bind only where the assembler
  /// checked them.
  Fused = 16,
  /// Its field holds no addend: facts of the site, or bits the linker
  /// replaces.
  NoAddend = 32,
  /// A PAIR may follow it at the same offset, or on ARM64 after it, naming B.
  Paired = 64,
  /// It is a PAIR.
  Pair = 128,
  /// The field takes the low bits of a value that does not fit it.
  Wraps = 256,
  /// Its symbol stands for the word the link makes of it: a thread-local's
  /// offset from the thread pointer.
  Got = 512,
  /// An executable target's address has bit 0 set, as Thumb code's is.
  Thumb = 1024,
  /// The field is an address the loader rebases.
  Based = 2048,
  /// MinGW's runtime pseudo relocation may adjust the field.
  Pseudo = 4096,
  /// The linker does not apply it.
  Unsupported = 8192,
  /// One of the four numbers of a counted type (LLVM.def).
  Counted = 16384,
  /// A direct call or jump to its symbol, its field holding no addend.
  Branch = 32768,
};
} // namespace RelocFlag

/// What a relocation type is on one machine.
struct RelocRow {
  uint16_t Type = 0;
  RelocField Field = RelocField::None;
  RelocExpr Expr = RelocExpr::None;
  RelocPart Part = RelocPart::Whole;
  /// For PCEnd, the bytes of the instruction after the field.
  uint8_t K = 0;
  /// The FusedUse of a fused site's marker.
  FusedUse Use = FusedUse::None;
  /// For a counted type, the prefix bytes before its instruction's opcode.
  uint8_t Prefixes = 0;
  /// What the site does with its symbol.
  RelocSite Site = RelocSite::Field;
  /// The bytes of the site's instructions before the field, counted prefixes
  /// apart, and from the field, or from a marker, to their end, where the
  /// type fixes them. getSiteExtent gives them for every type.
  uint8_t Before = 0, After = 0;
  /// For a family, how many of its numbers the machine has, from Type on.
  uint16_t Members = 1;
  uint16_t Flags = 0;
  const char *Name = nullptr;

  bool has(uint16_t Flag) const { return Flags & Flag; }
};

namespace detail {
/// Each machine's rows, indexed by number: the native types', and AMD64's and
/// ARM64's LLVM types' by their low seven bits. COFF.cpp defines them.
template <size_t N> struct RelocRows {
  RelocRow R[N];
};
LLVM_ABI extern const RelocRows<64> AMD64NativeRows, ARM64NativeRows,
    I386NativeRows, ARMNativeRows, MIPSNativeRows;
LLVM_ABI extern const RelocRows<128> AMD64LLVMRows, ARM64LLVMRows;
/// A family's row, by its index in RelocFamilies.
LLVM_ABI extern const RelocRows<std::size(RelocFamilies)> AMD64FamilyRows,
    ARM64FamilyRows;

inline const RelocRow *getNativeRows(uint16_t Machine) {
  switch (Machine) {
  case IMAGE_FILE_MACHINE_AMD64:
    return AMD64NativeRows.R;
  case IMAGE_FILE_MACHINE_I386:
    return I386NativeRows.R;
  case IMAGE_FILE_MACHINE_ARMNT:
    return ARMNativeRows.R;
  case IMAGE_FILE_MACHINE_R4000:
    return MIPSNativeRows.R;
  default:
    return isAnyArm64(Machine) ? ARM64NativeRows.R : nullptr;
  }
}
} // namespace detail

/// Returns the row of relocation type \p Type on \p Machine, or null for a
/// type the machine does not have and for a machine with no relocation types.
inline const RelocRow *getRelocRow(uint16_t Machine, uint16_t Type) {
  const RelocRow *R = nullptr;
  if (Type < 64) {
    if (const RelocRow *Native = detail::getNativeRows(Machine))
      R = &Native[Type];
  } else if ((Type & 0xff80) == 0x8000) {
    if (Machine == IMAGE_FILE_MACHINE_AMD64)
      R = &detail::AMD64LLVMRows.R[Type & 0x7f];
    else if (isAnyArm64(Machine))
      R = &detail::ARM64LLVMRows.R[Type & 0x7f];
  } else if (int Family = getRelocFamilyIndex(Type); Family >= 0) {
    if (Machine == IMAGE_FILE_MACHINE_AMD64)
      R = &detail::AMD64FamilyRows.R[Family];
    else if (isAnyArm64(Machine))
      R = &detail::ARM64FamilyRows.R[Family];
    if (R && Type - RelocFamilies[Family].Base >= R->Members)
      R = nullptr;
  }
  return R && R->Name ? R : nullptr;
}

/// Calls \p F with each row of \p Machine: the native types, then LLVM's,
/// each in the order of their numbers.
LLVM_ABI void forEachRelocRow(uint16_t Machine,
                              function_ref<void(const RelocRow &)> F);

/// Returns true if \p Machine has the relocation type \p Type and its row
/// has \p Flag.
inline bool hasRelocFlag(uint16_t Machine, uint16_t Type, uint16_t Flag) {
  const RelocRow *R = getRelocRow(Machine, Type);
  return R && R->has(Flag);
}

/// Returns the first number of the AMD64 counted type \p Type is one of, the
/// form with the fewest prefix bytes, or \p Type itself.
inline uint16_t getCountedForm(uint16_t Type) {
  return hasRelocFlag(IMAGE_FILE_MACHINE_AMD64, Type, RelocFlag::Counted)
             ? Type & ~3
             : Type;
}

/// Returns the name of the LLVM relocation type \p Type where \p Machine has
/// it, a family's for each of its numbers, and an empty string otherwise.
LLVM_ABI StringRef getLLVMRelocName(uint16_t Machine, uint16_t Type);

/// Returns the LLVM relocation type of \p Machine that \p Name names, a
/// family's first number for the family, or zero.
LLVM_ABI uint16_t getLLVMRelocType(uint16_t Machine, StringRef Name);

/// Returns true for a relocation type whose SymbolTableIndex names no symbol
/// on \p Machine and must not be resolved: ABSOLUTE, type 0 on every machine,
/// ALIGN, whose index is its parameters, TLS_BASE, whose index is its
/// registers (getTlsBaseSite), and AMD64's FUSED_ADD,
/// whose index is the length of its lea in bits 0 to 3 and above them what
/// the lea adds, with its sign in the lowest of those bits.
inline bool relocationNamesNoSymbol(uint16_t Machine, uint16_t Type) {
  return Type == 0 ||
         (Type >> 15 && hasRelocFlag(Machine, Type, RelocFlag::NoSymbol));
}

/// Returns how the instruction that a relocation of \p Type marks on
/// \p Machine reads the register of its pointer, or None for a type that
/// marks no fused site.
inline FusedUse getFusedMarkerUse(uint16_t Machine, uint16_t Type) {
  const RelocRow *R = getRelocRow(Machine, Type);
  return R ? R->Use : FusedUse::None;
}

/// Returns the index of the TLS_BASE relocation at a thread-local base site
/// of \p Machine that \p Bytes begin with, which states the site's registers
/// (getTlsBaseSite), or nothing where the bytes are no such site in the wide
/// DLL's form, which the linker rewrites trusting the type: AMD64
/// mov t, [rip+P]; mov t, [tp+t] (base and index either way, a zero
/// displacement where the base is rbp or r13); ror t, 17;
/// xor t, [rip+K]. ARM64 adrp and ldr of P into t, ldr t, [tp, t], adrp and
/// ldr of K into k, eor t, k, t, ror #17, each adrp and ldr with the
/// relocations \p HasRelocation finds at their offsets from the site.
LLVM_ABI std::optional<uint32_t>
getTlsBaseIndex(uint16_t Machine, ArrayRef<uint8_t> Bytes,
                function_ref<bool(uint32_t, uint16_t)> HasRelocation);

/// Returns the relocation type by which assembly marks a fused site whose
/// instruction reads its register as \p Use, or zero for a use that no marker
/// states. For an access and an index it is a family, whose number the
/// assembler gives from the instruction.
constexpr uint16_t getFusedMarker(FusedUse Use) {
  switch (Use) {
  case FusedUse::Call:
    return IMAGE_REL_LLVM_FUSED_CALL;
  case FusedUse::Jump:
    return IMAGE_REL_LLVM_FUSED_JUMP;
  case FusedUse::Add:
    return IMAGE_REL_LLVM_FUSED_ADD;
  case FusedUse::Access:
    return IMAGE_REL_LLVM_FUSED_ACCESS;
  case FusedUse::Index:
    return IMAGE_REL_LLVM_FUSED_INDEX;
  case FusedUse::Test:
    return IMAGE_REL_LLVM_FUSED_TEST;
  default:
    return 0;
  }
}

/// What the number of an AMD64 LEA, LEA_NARROW, MEM_LOAD, FUSED_READ,
/// MEM_LOAD_OFF, ADDR32_REG or ADDR64_REG states beside the register of its
/// instruction:
/// that its prefix is REX2, two bytes; for all of them but MEM_LOAD and
/// FUSED_READ, whose fields state it, that the instruction directly after
/// overwrites every flag and reads none; and for LEA_NARROW that the lea
/// writes 16 bits, not 32. A GOTTPOFF32's number states that its instruction
/// is an add, not a mov.
enum : uint16_t {
  SiteRex2 = 32,
  SiteFlagsDead = 64,
  SiteNarrow16 = 128,
  GotTpoffAdd = 16
};

/// Returns the register, by its encoding, that the instruction of an AMD64
/// LEA, LEA_NARROW, MEM_LOAD, FUSED_READ, MEM_LOAD_CALL, GOTTPOFF32,
/// MEM_LOAD_OFF, ADDR32_REG or ADDR64_REG relocation of \p Type writes or
/// compares.
constexpr unsigned getSiteReg(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  bool Low = Family == IMAGE_REL_LLVM_MEM_LOAD_CALL ||
             Family == IMAGE_REL_LLVM_GOTTPOFF32;
  return (Type - Family) & (Low ? 15 : 31);
}

/// Returns true if the instruction of such a relocation is behind REX2.
constexpr bool isSiteRex2(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return (Family == IMAGE_REL_LLVM_LEA || Family == IMAGE_REL_LLVM_MEM_LOAD ||
          Family == IMAGE_REL_LLVM_FUSED_READ ||
          Family == IMAGE_REL_LLVM_MEM_LOAD_OFF ||
          Family == IMAGE_REL_LLVM_LEA_NARROW ||
          Family == IMAGE_REL_LLVM_ADDR32_REG ||
          Family == IMAGE_REL_LLVM_ADDR64_REG) &&
         ((Type - Family) & SiteRex2);
}

/// Returns true if the number of an AMD64 LEA, LEA_NARROW, MEM_LOAD_OFF,
/// ADDR32_REG or ADDR64_REG relocation states that the instruction directly
/// after its own overwrites every flag and reads none, so that code which
/// changes the flags may run before it. The statement is of the flags alone,
/// in any section; an ADDR32_REG's instruction keeps its size in every one.
constexpr bool isSiteFlagsDead(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return (Family == IMAGE_REL_LLVM_LEA ||
          Family == IMAGE_REL_LLVM_MEM_LOAD_OFF ||
          Family == IMAGE_REL_LLVM_LEA_NARROW ||
          Family == IMAGE_REL_LLVM_ADDR32_REG ||
          Family == IMAGE_REL_LLVM_ADDR64_REG) &&
         ((Type - Family) & SiteFlagsDead);
}

/// Returns the bytes of the register that the lea of an AMD64 LEA_NARROW
/// relocation of \p Type writes, 2 or 4: the low bytes of its symbol's
/// address, which a load of that width from a word holding the address gives
/// too.
constexpr unsigned getNarrowLeaBytes(uint16_t Type) {
  return (Type - IMAGE_REL_LLVM_LEA_NARROW) & SiteNarrow16 ? 2 : 4;
}

/// Returns true if the instruction of an AMD64 GOTTPOFF32 relocation is an
/// add of the word to its register, and false for a mov of it.
constexpr bool isGotTpoffAdd(uint16_t Type) {
  return getRelocFamily(Type) == IMAGE_REL_LLVM_GOTTPOFF32 &&
         ((Type - IMAGE_REL_LLVM_GOTTPOFF32) & GotTpoffAdd);
}

/// What the number of an AMD64 BRANCH32, JUMP32 or JUMP8 states, less its
/// family's first: BranchOpJmp, BranchOpJcc plus a condition's four bits, or
/// BranchOpCall, which only BRANCH32 has.
enum : uint16_t { BranchOpJmp = 0, BranchOpJcc = 1, BranchOpCall = 17 };

/// The instruction of an AMD64 direct branch: a call, a jcc of condition
/// Cond, or else a jmp.
struct BranchOp {
  bool IsCall, IsJcc;
  uint8_t Cond;
};
constexpr BranchOp getBranchOp(uint16_t Type) {
  unsigned Op = Type - getRelocFamily(Type);
  bool IsJcc = Op >= BranchOpJcc && Op < BranchOpCall;
  return {Op == BranchOpCall, IsJcc, uint8_t(IsJcc ? Op - BranchOpJcc : 0)};
}

/// What the number of an AMD64 REL32_INSN states of its instruction, a field
/// relative to rip that no other type states, and that of an ADDR32_INSN of
/// its own, the 32-bit absolute displacement of a memory operand: the bytes
/// of the instruction before the field, prefix-only instructions written
/// directly before it included, in bits 7 to 10 of the number less the
/// family's first; the bytes of its immediate after the field, 0, 1, 2 or,
/// as 3, 4, in bits 5 and 6; in bit 4 that it uses the stack pointer; and in
/// bits 0 to 3 how it reads the memory: 0 not at all (it writes it, forms its
/// address, or calls or jumps through it), 1 to 7 as 1, 2, 4, 8, 16, 32 or 64
/// bytes, 8 as 10 bytes, and 15 as a width the instruction does not fix or,
/// for an ADDR32_INSN, at an address that a register moves.
struct Rel32Insn {
  uint8_t Before, After;
  /// Whether it reads the memory, and the bytes it reads where they are
  /// stated, else 0.
  bool Reads;
  uint8_t Width;
  bool Stack;
};
enum : uint16_t { Rel32ReadsUnstated = 15, Rel32Reads10 = 8 };
constexpr uint16_t makeRel32Insn(unsigned Before, unsigned After,
                                 unsigned ReadCode, bool Stack,
                                 uint16_t Family = IMAGE_REL_LLVM_REL32_INSN) {
  return Family +
         (Before << 7 | (After == 4 ? 3 : After) << 5 | Stack << 4 | ReadCode);
}
/// Returns the code that states a read of \p Bytes bytes, or for 0 of a
/// width the instruction does not fix.
constexpr unsigned getRel32ReadCode(unsigned Bytes) {
  switch (Bytes) {
  case 1:
    return 1;
  case 2:
    return 2;
  case 4:
    return 3;
  case 8:
    return 4;
  case 16:
    return 5;
  case 32:
    return 6;
  case 64:
    return 7;
  case 10:
    return Rel32Reads10;
  default:
    return Rel32ReadsUnstated;
  }
}
constexpr Rel32Insn getRel32Insn(uint16_t Type) {
  unsigned M = Type - getRelocFamily(Type), After = M >> 5 & 3;
  unsigned Code = M & 15;
  return {uint8_t(M >> 7 & 15), uint8_t(After == 3 ? 4 : After), Code != 0,
          uint8_t(Code == Rel32Reads10 ? 10
                  : Code && Code < Rel32Reads10 ? 1u << (Code - 1)
                                                : 0),
          bool(M >> 4 & 1)};
}

/// What the number of an AMD64 ADDR32_IMM states of its instruction, whose
/// 32-bit immediate, its last four bytes, is the field: the bytes of the
/// instruction before the field, prefix-only instructions written directly
/// before it included, in bits 1 to 4 of the number less the family's first,
/// and in bit 0 that it uses the stack pointer.
struct Addr32Imm {
  uint8_t Before;
  bool Stack;
};
constexpr uint16_t makeAddr32Imm(unsigned Before, bool Stack) {
  return IMAGE_REL_LLVM_ADDR32_IMM + (Before << 1 | Stack);
}
constexpr Addr32Imm getAddr32Imm(uint16_t Type) {
  unsigned M = Type - IMAGE_REL_LLVM_ADDR32_IMM;
  return {uint8_t(M >> 1 & 15), bool(M & 1)};
}

/// The operation of the instruction of an AMD64 ADDR32_REG relocation, which
/// takes the low 32 bits of its symbol's address as a value into a register
/// or against one: the eight of opcode 81 by their /n, a test, a mov to 32
/// bits, and a mov that sign-extends the 32 bits to 64. Each has a form that
/// reads the value from a word of memory instead and does the same.
enum Addr32RegOp : uint8_t {
  Addr32Add,
  Addr32Or,
  Addr32Adc,
  Addr32Sbb,
  Addr32And,
  Addr32Sub,
  Addr32Xor,
  Addr32Cmp,
  Addr32Test,
  Addr32Mov,
  Addr32MovSX,
};

/// How that instruction is encoded: Addr32Long with an opcode byte and a
/// ModRM byte before its immediate (81 /n, F7 /0, C7 /0); Addr32Short with
/// the opcode alone, a mov's holding the register (B8+r) and any other's
/// implying the first; and Addr32Lea as the lea of the absolute address, an
/// opcode, a ModRM and a SIB byte before a displacement that no register is
/// added to.
enum Addr32RegForm : uint8_t { Addr32Long, Addr32Short, Addr32Lea };

/// What the number of an AMD64 ADDR32_REG states, less the family's first:
/// the register in bits 0 to 4, SiteRex2 and SiteFlagsDead, and in bits 7 to
/// 11 a code of the operation and the encoding: 0 to 10 an Addr32RegOp in
/// its long form, 11 the short mov, 12 to 19 the short forms of the eight
/// operations of 81, 20 the short test, 21 the lea of 32 bits and 22 the lea
/// of 64. Before is the bytes of the instruction before the field, which is
/// its last four. FlagsDead is true where code that changes the flags may run
/// before the instruction: it overwrites every flag and reads none itself,
/// or its number says that the instruction after it does.
struct Addr32Reg {
  uint8_t Reg;
  bool Rex2;
  Addr32RegOp Op;
  Addr32RegForm Form;
  uint8_t Before;
  bool FlagsDead;
};
enum : uint16_t {
  Addr32RegCodeShift = 7,
  Addr32ShortMov = 11,
  Addr32ShortOps = 12,
  Addr32ShortTest = 20,
  Addr32Lea32 = 21,
  Addr32Lea64 = 22,
  Addr32RegCodes = 23
};
constexpr uint16_t makeAddr32Reg(Addr32RegOp Op, Addr32RegForm Form,
                                 unsigned Reg, bool Rex2) {
  unsigned Code = Op;
  if (Form == Addr32Lea)
    Code = Op == Addr32MovSX ? Addr32Lea64 : Addr32Lea32;
  else if (Form == Addr32Short)
    Code = Op == Addr32Mov    ? unsigned(Addr32ShortMov)
           : Op == Addr32Test ? unsigned(Addr32ShortTest)
                              : Addr32ShortOps + unsigned(Op);
  return IMAGE_REL_LLVM_ADDR32_REG +
         (Code << Addr32RegCodeShift | (Rex2 ? unsigned(SiteRex2) : 0) | Reg);
}
constexpr Addr32Reg getAddr32Reg(uint16_t Type) {
  unsigned M = Type - IMAGE_REL_LLVM_ADDR32_REG;
  unsigned Code = M >> Addr32RegCodeShift, Reg = M & 31;
  bool Rex2 = M & SiteRex2;
  Addr32RegForm Form = Code >= Addr32Lea32      ? Addr32Lea
                       : Code >= Addr32ShortMov ? Addr32Short
                                                : Addr32Long;
  Addr32RegOp Op = Code == Addr32Lea64       ? Addr32MovSX
                   : Code == Addr32Lea32     ? Addr32Mov
                   : Code == Addr32ShortTest ? Addr32Test
                   : Code >= Addr32ShortOps
                       ? Addr32RegOp(Code - Addr32ShortOps)
                   : Code == Addr32ShortMov ? Addr32Mov
                                            : Addr32RegOp(Code);
  unsigned Prefix = Rex2 ? 2 : Reg >= 8 || Op == Addr32MovSX;
  bool Overwrites = Op <= Addr32Test && Op != Addr32Adc && Op != Addr32Sbb;
  unsigned Head = Form == Addr32Long ? 2 : Form == Addr32Lea ? 3 : 1;
  return {uint8_t(Reg), Rex2, Op, Form, uint8_t(Prefix + Head),
          Overwrites || (M & SiteFlagsDead)};
}

/// Returns true if the instruction of an AMD64 LEA, LEA_NARROW, MEM_LOAD,
/// FUSED_READ, MEM_LOAD_OFF, ADDR32_REG or ADDR64_REG relocation of \p Type
/// overwrites the whole of its register and reads none of it, so that code
/// before it may use the register: a lea or a load of 64 or 32 bits and a
/// mov of an address. A lea of 16 bits keeps the rest of its register, and
/// an operation against a register reads it.
constexpr bool isSiteRegFree(uint16_t Type) {
  switch (getRelocFamily(Type)) {
  case IMAGE_REL_LLVM_LEA:
  case IMAGE_REL_LLVM_MEM_LOAD:
  case IMAGE_REL_LLVM_FUSED_READ:
  case IMAGE_REL_LLVM_MEM_LOAD_OFF:
  case IMAGE_REL_LLVM_ADDR64_REG:
    return true;
  case IMAGE_REL_LLVM_LEA_NARROW:
    return getNarrowLeaBytes(Type) == 4;
  case IMAGE_REL_LLVM_ADDR32_REG:
    return getAddr32Reg(Type).Op >= Addr32Mov;
  default:
    return false;
  }
}

/// Returns true for the types of an absolute address in an AMD64 instruction
/// whose form its number states: one of 32 bits as a displacement or an
/// immediate, and one of 64 as the immediate of a mov to a register
/// (ADDR64_REG, whose number is a 64-bit lea's).
constexpr bool isAbsoluteSite(uint16_t Type) {
  uint16_t Family = getRelocFamily(Type);
  return Family == IMAGE_REL_LLVM_ADDR32_INSN ||
         Family == IMAGE_REL_LLVM_ADDR32_IMM ||
         Family == IMAGE_REL_LLVM_ADDR32_REG ||
         Family == IMAGE_REL_LLVM_ADDR64_REG;
}

/// Returns the bytes between the end of the field of a relocation of
/// \p Type, whose row is \p Row, and the point its PC-relative value counts
/// from.
constexpr unsigned getRelocK(const RelocRow &Row, uint16_t Type) {
  return isRel32Insn(Type) ? getRel32Insn(Type).After : Row.K;
}

/// Returns the type that states, of the ARM64 add of a part of a
/// thread-local's offset that a relocation of \p Type is at, that the
/// instruction directly after it reads the register the add writes as its
/// base and alone reads what the add wrote, so that a linker may delete the
/// add of a part that is zero and give its base to that instruction; or
/// \p Type for the type of no such add. After the add of a high part that
/// instruction is an add, or a load or store at an unsigned offset, whose
/// field holds the same addend; after the add of a low part it is a load or
/// store at an unsigned or a register offset, or, where the offset has no
/// high part, an add.
constexpr uint16_t getFoldType(uint16_t Type) {
  switch (Type) {
  case IMAGE_REL_ARM64_SECREL_HIGH12A:
    return IMAGE_REL_LLVM_SECREL_HIGH12A_FOLD;
  case IMAGE_REL_ARM64_SECREL_LOW12A:
    return IMAGE_REL_LLVM_SECREL_LOW12A_FOLD;
  case IMAGE_REL_LLVM_TPOFF_HIGH12A:
    return IMAGE_REL_LLVM_TPOFF_HIGH12A_FOLD;
  case IMAGE_REL_LLVM_TPOFF_LOW12A_NC:
    return IMAGE_REL_LLVM_TPOFF_LOW12A_NC_FOLD;
  case IMAGE_REL_LLVM_DTPOFF_LOW12A:
    return IMAGE_REL_LLVM_DTPOFF_LOW12A_FOLD;
  case IMAGE_REL_LLVM_TPOFF_LOW12A:
    return IMAGE_REL_LLVM_TPOFF_LOW12A_FOLD;
  default:
    return Type;
  }
}

/// The registers a TLS_BASE relocation's index states, by their encodings:
/// the base's in bits 0 to 4 and the thread pointer's in bits 5 to 9. On
/// AMD64 bit 10 says that the site's second load has a displacement byte, so
/// that the site is 23 bytes and not 22; on ARM64 bits 10 to 14 are the
/// key's temporary.
struct TlsBaseSite {
  uint8_t Base, ThreadPointer, Key;
  bool Long;
};
constexpr TlsBaseSite getTlsBaseSite(uint16_t Machine, uint32_t Index) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  return {uint8_t(Index & 31), uint8_t(Index >> 5 & 31),
          uint8_t(AMD64 ? 0 : Index >> 10 & 31), AMD64 && (Index >> 10 & 1)};
}
constexpr uint32_t makeTlsBaseIndex(unsigned Base, unsigned ThreadPointer,
                                    unsigned KeyOrLong) {
  return Base | ThreadPointer << 5 | KeyOrLong << 10;
}

/// The load of one word of a thread-local variable's record that a
/// FUSED_WORD relocation marks: the word's offset in the record, 0, 8 or 12,
/// whether only fused indexes of the function's code read the register it
/// writes, and on AMD64 that register, one of the first sixteen, and the
/// instruction's length, 2 to 5 bytes. The load is of 64 bits for the word
/// at 0 and of 32 for the others. On AMD64 the number less the family's
/// first is the length less 2 in bits 0 and 1, the register in bits 2 to 5,
/// the word's index in bits 6 and 7 and the indexed bit in bit 8; on ARM64
/// it is the word's index, plus 3 where indexed.
struct FusedWord {
  uint8_t Word;
  bool Indexed;
  uint8_t Dest, Length;
};
constexpr uint16_t makeFusedWord(uint16_t Machine, unsigned Word, bool Indexed,
                                 unsigned Dest = 0, unsigned Length = 4) {
  unsigned W = Word == 12 ? 2 : Word == 8;
  return IMAGE_REL_LLVM_FUSED_WORD +
         (Machine == IMAGE_FILE_MACHINE_AMD64
              ? Indexed << 8 | W << 6 | Dest << 2 | (Length - 2)
              : W + 3 * Indexed);
}
constexpr FusedWord getFusedWord(uint16_t Machine, uint16_t Type) {
  unsigned M = Type - IMAGE_REL_LLVM_FUSED_WORD;
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  unsigned W = AMD64 ? M >> 6 & 3 : M % 3;
  return {uint8_t(W == 2 ? 12 : W * 8), AMD64 ? bool(M >> 8 & 1) : M >= 3,
          uint8_t(AMD64 ? M >> 2 & 15 : 0), uint8_t(AMD64 ? 2 + (M & 3) : 4)};
}

/// The instruction that an AMD64 FUSED_ACCESS or FUSED_INDEX relocation
/// marks, as its number states it. The marker stands at the instruction's
/// first byte. Its number less the family's first holds, from bit 0: in two
/// bits the bytes after the displacement, 0, 1, 2 or, as 3, 4; in two bits
/// the displacement, 0 for none, 1 for one byte, 2 for four, and 3 for an
/// instruction with no memory operand, whose length bits 4 to 7 then state;
/// in one bit that a SIB byte follows the ModRM byte; in six bits the head
/// code; and in two bits the form.
///
/// The head code states the legacy prefix bytes at the instruction's start
/// (F3, F2, 67, 66 and F0, which a rewrite copies), the extension prefix after
/// them and the opcode bytes after that, up to the ModRM byte:
///    0 to 14  no extension prefix: Legacy = C / 3, OpcodeBytes = 1 + C % 3
///   15 to 29  REX:  Legacy = (C - 15) / 3, OpcodeBytes = 1 + (C - 15) % 3
///   30 to 39  REX2: Legacy = (C - 30) / 2, an opcode byte of map (C - 30) % 2
///   40, 41    VEX2: Legacy = C - 40, one opcode byte
///   42, 43    VEX3 or XOP: Legacy = C - 42, one opcode byte
///   44 to 57  EVEX: Legacy = (C - 44) / 7, one opcode byte, and a one-byte
///             displacement counts 1 << (C - 44) % 7 bytes
///
/// The form states the extension prefix of the instruction rewritten to
/// address its memory without the register its marker's pointer loaded: 0 the
/// same prefix, its bits for that register cleared; 1 a shorter one, a REX
/// gone, a REX2 become a REX, a VEX3 become a VEX2; 2 a REX2 gone; and 3 that
/// the instruction has no such form and stays as it is.
struct X86MemSite {
  enum PrefixKind : uint8_t { NoPrefix, Rex, Rex2, Vex2, Vex3, Evex };
  enum FormKind : uint8_t { Same, Shorter, Gone, NoForm };
  /// False for an instruction with no memory operand, of which only Length
  /// is stated.
  bool HasMemory = false;
  uint8_t Length = 0;
  /// The legacy prefix bytes, which is also the extension prefix's offset.
  uint8_t Legacy = 0;
  PrefixKind Prefix = NoPrefix;
  /// The opcode bytes between the extension prefix and the ModRM byte, and
  /// for REX2 whether the opcode is of map 1, which 0F states without it.
  uint8_t OpcodeBytes = 1;
  bool Map1 = false;
  /// The offset of the ModRM byte.
  uint8_t ModRM = 0;
  bool HasSIB = false;
  /// The displacement's bytes, 0, 1 or 4, and the power of two it counts.
  uint8_t DispBytes = 0, DispScale = 0;
  /// The bytes after the displacement.
  uint8_t Tail = 0;
  FormKind Form = Same;

  /// The bytes of the extension prefix.
  constexpr unsigned getPrefixBytes() const {
    switch (Prefix) {
    case NoPrefix:
      return 0;
    case Rex:
      return 1;
    case Rex2:
    case Vex2:
      return 2;
    case Vex3:
      return 3;
    case Evex:
      return 4;
    }
    return 0;
  }
};
constexpr X86MemSite getX86MemSite(uint16_t Type) {
  unsigned M = Type - getRelocFamily(Type);
  X86MemSite S;
  if ((M >> 2 & 3) == 3) {
    S.Length = M >> 4 & 15;
    return S;
  }
  unsigned C = M >> 5 & 63;
  S.HasMemory = true;
  S.Tail = (M & 3) == 3 ? 4 : M & 3;
  S.DispBytes = (M >> 2 & 3) == 2 ? 4 : M >> 2 & 3;
  S.HasSIB = M >> 4 & 1;
  S.Form = X86MemSite::FormKind(M >> 11 & 3);
  if (C < 15) {
    S.Legacy = C / 3, S.OpcodeBytes = 1 + C % 3;
  } else if (C < 30) {
    S.Prefix = X86MemSite::Rex;
    S.Legacy = (C - 15) / 3, S.OpcodeBytes = 1 + (C - 15) % 3;
  } else if (C < 40) {
    S.Prefix = X86MemSite::Rex2;
    S.Legacy = (C - 30) / 2, S.Map1 = (C - 30) % 2;
  } else if (C < 42) {
    S.Prefix = X86MemSite::Vex2;
    S.Legacy = C - 40;
  } else if (C < 44) {
    S.Prefix = X86MemSite::Vex3;
    S.Legacy = C - 42;
  } else {
    S.Prefix = X86MemSite::Evex;
    S.Legacy = (C - 44) / 7, S.DispScale = (C - 44) % 7;
  }
  S.ModRM = S.Legacy + S.getPrefixBytes() + S.OpcodeBytes;
  S.Length = S.ModRM + 1 + S.HasSIB + S.DispBytes + S.Tail;
  return S;
}

/// Returns the type of family \p Family, FUSED_ACCESS or FUSED_INDEX, that
/// states \p S, or zero where no number states it.
constexpr uint16_t makeX86MemSite(uint16_t Family, const X86MemSite &S) {
  if (!S.HasMemory)
    return S.Length > 15 ? 0 : Family + (3 << 2 | S.Length << 4);
  unsigned C = 0;
  bool OneOpcode = S.OpcodeBytes == 1;
  switch (S.Prefix) {
  case X86MemSite::NoPrefix:
  case X86MemSite::Rex:
    if (S.Legacy > 4 || S.OpcodeBytes < 1 || S.OpcodeBytes > 3)
      return 0;
    C = (S.Prefix == X86MemSite::Rex ? 15 : 0) + S.Legacy * 3 +
        S.OpcodeBytes - 1;
    break;
  case X86MemSite::Rex2:
    if (S.Legacy > 4 || !OneOpcode)
      return 0;
    C = 30 + S.Legacy * 2 + S.Map1;
    break;
  case X86MemSite::Vex2:
  case X86MemSite::Vex3:
    if (S.Legacy > 1 || !OneOpcode)
      return 0;
    C = (S.Prefix == X86MemSite::Vex2 ? 40 : 42) + S.Legacy;
    break;
  case X86MemSite::Evex:
    if (S.Legacy > 1 || !OneOpcode || S.DispScale > 6)
      return 0;
    C = 44 + S.Legacy * 7 + S.DispScale;
    break;
  }
  if ((S.DispBytes != 0 && S.DispBytes != 1 && S.DispBytes != 4) ||
      S.Tail == 3 || S.Tail > 4)
    return 0;
  return Family + ((S.Tail == 4 ? 3 : S.Tail) |
                   (S.DispBytes == 4 ? 2 : S.DispBytes) << 2 | S.HasSIB << 4 |
                   C << 5 | S.Form << 11);
}

/// How the load or store that an ARM64 FUSED_ACCESS relocation marks holds
/// its offset, in the low three bits of the number less the family's first:
/// as an unsigned 12-bit immediate scaled by its size, which the three loads
/// that have a literal form state apart, a 32-bit ldr, a 64-bit ldr and an
/// ldrsw; or, for an ldp or stp, as a signed 7-bit one.
enum class Arm64AccessKind : uint8_t { Scaled, LoadW, LoadX, LoadSW, Pair };
constexpr Arm64AccessKind getArm64AccessKind(uint16_t Type) {
  return Arm64AccessKind((Type - IMAGE_REL_LLVM_FUSED_ACCESS) & 7);
}
enum : uint16_t { Arm64OwnSite = 8 };

/// Returns true if an ARM64 fused access or add of \p Type states that the
/// instruction directly before it is a fused read of the same pointer into
/// the register it reads.
constexpr bool isArm64OwnSite(uint16_t Type) {
  return Type == IMAGE_REL_LLVM_FUSED_ADD_OWN ||
         (getRelocFamily(Type) == IMAGE_REL_LLVM_FUSED_ACCESS &&
          ((Type - IMAGE_REL_LLVM_FUSED_ACCESS) & Arm64OwnSite));
}

/// The instruction that an ARM64 FUSED_INDEX relocation marks, the number
/// less the family's first: an unshifted 64-bit add of two registers; a load
/// or store at a register plus an unextended 64-bit register, of 1, 2, 4, 8
/// or 16 bytes; one at an extended or shifted register, which stays as it is;
/// a 64-bit ldr at the register plus an unsigned offset; an instruction
/// that reads the register in no memory operand; or an ldp at the register
/// plus an offset.
enum class Arm64IndexKind : uint8_t {
  Add,
  Mem1,
  Mem2,
  Mem4,
  Mem8,
  Mem16,
  MemExtended,
  Load,
  Register,
  LoadPair,
};
constexpr Arm64IndexKind getArm64IndexKind(uint16_t Type) {
  return Arm64IndexKind(Type - IMAGE_REL_LLVM_FUSED_INDEX);
}

/// The bytes of the instructions of a relocation's site before its field,
/// counted prefixes included, and from the field, or from a marker, which has
/// no field, to their end.
struct SiteExtent {
  uint8_t Before = 0, After = 0;
};

/// Returns the extent of the site of a relocation of \p Type on \p Machine
/// whose SymbolTableIndex is \p Index, which states it for a type that names
/// no symbol. A field of data has no bytes before it and its own after. Four
/// extents are not stated and come back as their row has them: of a native
/// REL32, REL32_1 to REL32_5 or ADDR32 in code and of a TPOFF32, whose
/// instructions begin at no stated byte; of ALIGN, whose padding its index
/// gives by its offset; and of a ULEB or SLEB span, which keeps the length
/// its bytes have.
inline SiteExtent getSiteExtent(uint16_t Machine, uint16_t Type,
                                uint32_t Index = 0) {
  const RelocRow *R = getRelocRow(Machine, Type);
  if (!R)
    return {};
  SiteExtent E{uint8_t(R->Before + R->Prefixes), R->After};
  if (Machine != IMAGE_FILE_MACHINE_AMD64)
    return E;
  switch (getRelocFamily(Type)) {
  case IMAGE_REL_LLVM_LEA:
  case IMAGE_REL_LLVM_MEM_LOAD:
  case IMAGE_REL_LLVM_FUSED_READ:
  case IMAGE_REL_LLVM_MEM_LOAD_OFF:
  case IMAGE_REL_LLVM_ADDR64_REG:
    E.Before += isSiteRex2(Type);
    break;
  // An operand-size prefix where it writes 16 bits, and REX2 or, for one of
  // r8 to r15, REX.
  case IMAGE_REL_LLVM_LEA_NARROW:
    E.Before += (getNarrowLeaBytes(Type) == 2) +
                (isSiteRex2(Type) ? 2 : getSiteReg(Type) >= 8);
    break;
  // The call through one of r8 to r11 has a REX prefix.
  case IMAGE_REL_LLVM_MEM_LOAD_CALL:
    E.After += getSiteReg(Type) >= 8;
    break;
  case IMAGE_REL_LLVM_BRANCH32:
  case IMAGE_REL_LLVM_JUMP32:
    E.Before += getBranchOp(Type).IsJcc;
    break;
  case IMAGE_REL_LLVM_REL32_INSN:
  case IMAGE_REL_LLVM_ADDR32_INSN:
    E.Before = getRel32Insn(Type).Before;
    E.After = 4 + getRel32Insn(Type).After;
    break;
  case IMAGE_REL_LLVM_ADDR32_IMM:
    E.Before = getAddr32Imm(Type).Before;
    break;
  case IMAGE_REL_LLVM_ADDR32_REG:
    E.Before = getAddr32Reg(Type).Before;
    break;
  case IMAGE_REL_LLVM_FUSED_ADD:
    E.After = Index & 15;
    break;
  case IMAGE_REL_LLVM_FUSED_WORD:
    E.After = getFusedWord(Machine, Type).Length;
    break;
  case IMAGE_REL_LLVM_FUSED_ACCESS:
  case IMAGE_REL_LLVM_FUSED_INDEX:
    E.After = getX86MemSite(Type).Length;
    break;
  case IMAGE_REL_LLVM_TLS_BASE:
    E.After += getTlsBaseSite(Machine, Index).Long;
    break;
  default:
    break;
  }
  return E;
}

/// The field of an AMD64 MEM_LOAD or FUSED_READ relocation holds no addend.
/// This bit of it says, for a load of any symbol, that the flags are dead
/// at the load: the instruction directly after it overwrites them all and
/// reads none, so that the linker may write a zero in the load's place with
/// an instruction that changes them, or run code that changes them before
/// it.
enum : uint32_t { LoadFlagsDead = 0x20 };

/// Returns true if a linker may put code that changes the flags and the
/// site's register before the instruction of a relocation of the AMD64
/// \p Type whose field holds \p Field, in a section whose code it moves:
/// the flags are stated dead after the instruction, in its field for a
/// MEM_LOAD or FUSED_READ and in its number for any other, and the
/// instruction overwrites the whole of its register. The assembler ends a
/// fragment with every such instruction, so that it resolved no distance
/// across it. An ADDR32_REG keeps its size.
constexpr bool mayPutCodeBefore(uint16_t Type, uint32_t Field) {
  uint16_t Family = getRelocFamily(Type);
  if (!isSiteRegFree(Type) || Family == IMAGE_REL_LLVM_ADDR32_REG)
    return false;
  if (Family == IMAGE_REL_LLVM_MEM_LOAD ||
      Family == IMAGE_REL_LLVM_FUSED_READ)
    return Field & LoadFlagsDead;
  return isSiteFlagsDead(Type);
}

/// The field of an AMD64 MEM_JUMP_TAIL relocation holds no addend. Bit 0
/// of it says that a jcc with an 8-bit displacement directly before the jmp
/// jumps over it and that nothing else reaches the jmp, so that the linker
/// may write the two as one jcc, of the opposite condition, to the function
/// the pointer names. Bits 1 to 4 are then that jcc's condition as written.
enum : uint32_t { JumpOverJcc = 1, JumpOverCondShift = 1 };
constexpr unsigned getJumpOverCond(uint32_t Field) {
  return Field >> JumpOverCondShift & 15;
}

/// Returns true if \p Name is that of a pointer the linker may bind: the
/// import pointer of a symbol, or the cell a compiler keeps for one.
inline bool isBoundPointerName(StringRef Name) {
  return Name.starts_with("__imp_") || Name.starts_with(".refptr.");
}

/// Returns true if \p Name is that of the record of a thread-local variable,
/// through which code reaches a variable that may be another image's.
inline bool isTlsRecordName(StringRef Name) { return Name.ends_with("$tls"); }

/// Returns true if \p Name is that of the pointer to such a record.
inline bool isTlsRecordPointerName(StringRef Name) {
  return Name.starts_with("__imp_") && isTlsRecordName(Name);
}

/// A record holds the address of its image's TLS index, 64 bits at offset 0,
/// and the offsets of the variable and of its guard, 32 bits at 8 and at 12.
/// Returns the size of the word at \p Offset, or 0 where none begins there.
inline unsigned getTlsRecordWordSize(int64_t Offset) {
  return Offset == 0 ? 8 : Offset == 8 || Offset == 12 ? 4 : 0;
}

/// An instruction that adds two registers names them in two operands, and a
/// fused index reads one of them. Returns the second, where \p Op is the
/// first: the next operand of \p I that is a register.
template <class InstT>
unsigned getFusedIndexOperand(const InstT &I, unsigned Op) {
  do
    ++Op;
  while (!I.getOperand(Op).isReg());
  return Op;
}

/// What an object for Windows Itanium or NT-POSIX states of the site of one
/// relocation in the SiteFacts group of its link records, where the
/// assembler checked its fused relocation types.
enum SiteFact : uint64_t {
  /// At a load of the import pointer of a constant that every image defines
  /// alike, at the instruction that gives it the pointer's page and at the
  /// marker of its fused sites: the code behaves the same given the address
  /// of any definition, so the linker may bind these together to the
  /// image's own.
  SiteFactValueOnly = 7,
  /// At a FUSED_INDEX: the word of the record that the register holds, its
  /// offset in the record, plus SiteFactViaFirst where the register is the
  /// first of the two that the instruction adds, and the bits getIndexSite
  /// reads.
  SiteFactIndex = 8,
  /// In assembly, before a fused access that loads one word of a record: only
  /// fused indexes of the function's code read the register it writes. The
  /// assembler states it in the access's FUSED_WORD type, and no object holds
  /// the fact.
  SiteFactIndexedRead = 9,
  /// At a FUSED_INDEX of a record's word that the instruction adds to the
  /// base an owned-model record chain selected: the register, by its
  /// encoding in bits 0 to 4, that the chain's thread pointer plus the place
  /// is formed from, which holds the thread pointer there but for the chain's
  /// select writing it, so the linker may add the word to that; and above
  /// them how the instruction changes with that register in the place of the
  /// one its marker does not state (getThreadPointerSite).
  SiteFactThreadPointer = 14,
  /// At the marker of a fused access that only reads such a constant through
  /// a load that stays: the linker may bind it alone to the image's own
  /// definition, which it then reads with no register.
  SiteFactValueOnlyAccess = 12,
  /// In assembly, before the add of either part of a thread-local's offset:
  /// the instruction after it reads the register the add writes, and none
  /// after that reads what the add wrote. The assembler states it in the
  /// add's relocation type, and no object holds the fact.
  SiteFactOnlyNextReads = 15,
};
enum : uint64_t { SiteFactViaFirst = 16 };
/// At a FUSED_INDEX of an owned-model record chain, SiteFactIndex's word may
/// instead state what the chain derived into the register: the place, the
/// thread pointer plus it, the wide word or a step decoding it, the key, and
/// on ARM64 the form word in a register of its own.
enum : uint64_t {
  SiteFactIndexPlace = 1,
  SiteFactIndexBase = 2,
  SiteFactIndexWide = 3,
  SiteFactIndexKey = 4,
  SiteFactIndexForm = 5,
};

/// What the instruction at a FUSED_INDEX does in an owned-model record chain,
/// where its fact's word is none of a record's offsets at 8 and 12: it loads
/// the place through the place word's address, forms the base from the place
/// and the thread pointer, loads the wide word, rotates it, decodes it with
/// the key, tests the form, or selects the base from two of those values.
/// Second is the fact of a second marker of one pointer at an instruction,
/// whose first states the instruction.
enum class ChainStep : uint8_t {
  None,
  Place,
  Base,
  Wide,
  Rotate,
  Decode,
  Form,
  Select,
  Second,
};

/// What SiteFactIndex's value states beside its word and SiteFactViaFirst.
/// Bits 5 and 6 tell the steps that share a word apart. Bit 7 says on AMD64
/// that the register the instruction keeps, the one its marker does not
/// state, needs a SIB byte as a base, and on ARM64 that a select writes the
/// register of its first arm; bit 8 says on ARM64 that it writes its second
/// arm's.
enum : uint64_t {
  SiteFactIndexStepShift = 5,
  SiteFactIndexKeptSIB = 128,
  SiteFactIndexFirstArm = 128,
  SiteFactIndexSecondArm = 256,
};
struct IndexSite {
  /// The word of the record, 0, 8 or 12, or with a step what the register
  /// holds.
  uint8_t Word;
  bool ViaFirst;
  ChainStep Step;
  bool KeptSIB, FirstArm, SecondArm;
};
constexpr ChainStep getChainStep(unsigned Word, unsigned Refine) {
  if (Word > SiteFactIndexForm)
    return ChainStep::None;
  if (Refine == 3)
    return ChainStep::Second;
  if (Word == 0)
    return Refine ? ChainStep::Form : ChainStep::Place;
  if (Word == SiteFactIndexPlace)
    return Refine ? ChainStep::Wide : ChainStep::Base;
  if (Refine == 2)
    return ChainStep::Select;
  if (Word == SiteFactIndexBase)
    return ChainStep::Wide;
  if (Word == SiteFactIndexForm)
    return ChainStep::Form;
  return Refine ? ChainStep::Decode : ChainStep::Rotate;
}
constexpr IndexSite getIndexSite(uint64_t Fact) {
  unsigned Word = Fact & 15;
  return {uint8_t(Word), bool(Fact & SiteFactViaFirst),
          getChainStep(Word, Fact >> SiteFactIndexStepShift & 3),
          bool(Fact & SiteFactIndexKeptSIB), bool(Fact & SiteFactIndexFirstArm),
          bool(Fact & SiteFactIndexSecondArm)};
}

/// What SiteFactThreadPointer's value states above the register: in bits 5
/// and 6 the extension prefix of the instruction with that register in it,
/// and in bits 7 and 8 its displacement.
struct ThreadPointerSite {
  enum PrefixKind : uint8_t { SamePrefix, AddRex, WidenVex, NoForm };
  enum DispKind : uint8_t { SameDisp, AddDisp, DropDisp };
  uint8_t Reg;
  PrefixKind Prefix;
  DispKind Disp;
};
constexpr ThreadPointerSite getThreadPointerSite(uint64_t Fact) {
  return {uint8_t(Fact & 31), ThreadPointerSite::PrefixKind(Fact >> 5 & 3),
          ThreadPointerSite::DispKind(Fact >> 7 & 3)};
}
constexpr uint64_t makeThreadPointerSite(const ThreadPointerSite &S) {
  return S.Reg | uint64_t(S.Prefix) << 5 | uint64_t(S.Disp) << 7;
}

/// Returns true if the linker may change the size of the code at a relocation
/// of \p Type against \p Symbol in an object that LLVM writes for Windows
/// Itanium or NT-POSIX on \p Machine, AMD64 or ARM64: a jump whose width it
/// chooses or which it deletes, a call or jump through a pointer that it
/// binds, a 64-bit load of such a pointer, which it may write as a shorter
/// zero or constant, such a load with the call through its register, a fused
/// site, a test whose outcome it knows, a thread-local base, alignment
/// padding, an AMD64 lea of 64 or 32 bits or load with an offset whose number
/// says that the flags are dead after it, before which it may put code where
/// it moves the section's code, an AMD64 mov of a 64-bit absolute address
/// to a register, which it may write as the shorter load of the address
/// from a word or lea of it, an ARM64 adrp and
/// the instruction after it where it may fold the
/// two into one, an ARM64 load of the key through its import pointer, the
/// ARM64 add of a part of a thread-local's offset whose type says that the
/// instruction after it alone reads it, and a fused index. \p Pair holds
/// the adrp's word in its low half and the other's in its high half, which
/// folds where it is an add, at PAGEOFFSET_12A, or a load of a word, signed
/// word or doubleword into an integer register, at PAGEOFFSET_12L, of the
/// address into the adrp's register, its field the low 12 bits of the adrp's
/// addend, so that the two compute the symbol plus that addend. A load of
/// any other symbol keeps its size, and the linker resizes
/// code at no other relocation. The assembler resolves no distance across such
/// code where the linker moves it; in an AMD64 section that it only compacts,
/// it states the values that depend on the layout as spans.
inline bool relocationMayResizeCode(uint16_t Machine, uint16_t Type,
                                    StringRef Symbol = {}, uint64_t Pair = 0) {
  bool AMD64 = Machine == IMAGE_FILE_MACHINE_AMD64;
  uint16_t Family = getRelocFamily(Type);
  if (AMD64 && Family == IMAGE_REL_LLVM_MEM_LOAD)
    return isBoundPointerName(Symbol);
  if (AMD64 && isSiteFlagsDead(Type) && isSiteRegFree(Type) &&
      Family != IMAGE_REL_LLVM_ADDR32_REG)
    return true;
  if (Family == IMAGE_REL_LLVM_FUSED_INDEX)
    return true;
  if (!AMD64 && (Type == IMAGE_REL_ARM64_PAGEBASE_REL21 ||
                 Type == IMAGE_REL_ARM64_PAGEOFFSET_12A ||
                 Type == IMAGE_REL_ARM64_PAGEOFFSET_12L)) {
    // add Xd, Xd, #lo12; ldr Wd, ldrsw Xd or ldr Xd, [Xd, #lo12].
    uint32_t Adrp = Pair, Low = Pair >> 32, Reg = Adrp & 31;
    uint32_t Op = (Low & ~0x3ffc00u) ^ (Reg << 5 | Reg);
    bool Load = Op == 0xb9400000 || Op == 0xb9800000 || Op == 0xf9400000;
    uint32_t Lo12 = (Low >> 10 & 0xfff) << (Load ? Low >> 30 : 0);
    return (Adrp & 0x9f000000) == 0x90000000 && Reg != 31 &&
           Lo12 == ((Adrp >> 29 & 3) | (Adrp >> 3 & 0xffc)) &&
           ((Type != IMAGE_REL_ARM64_PAGEOFFSET_12L && Op == 0x91000000) ||
            (Type != IMAGE_REL_ARM64_PAGEOFFSET_12A && Load));
  }
  if (!AMD64 && Family == IMAGE_REL_LLVM_FUSED_ACCESS)
    return Symbol.consume_front("__imp_") && Symbol == TP::Key;
  const RelocRow *R = getRelocRow(Machine, Type);
  return R && R->has(RelocFlag::Resizes);
}

/// Returns true if the linker moves the code after a relocation of the AMD64
/// \p Type: its rewrite removes an instruction or changes the length of one
/// that no other form replaces in place, which a fused site and a
/// thread-local base do. The linker moves the code of an AMD64 section freely
/// only where the section has such a relocation. Any other it compacts by the
/// spans it states: it deletes the bytes that a rewrite frees, such as those
/// of a load whose call through its register becomes a direct call, narrows
/// the jumps that the spans name and shortens the jump that ends it.
inline bool relocationMovesCode(uint16_t Type) {
  return hasRelocFlag(IMAGE_FILE_MACHINE_AMD64, Type, RelocFlag::Moves);
}

/// Returns true if the relocations in section \p SectionName may take the
/// address of the functions they name, which Control Flow Guard then lists
/// as indirect call targets. Unwind data and debug info only describe the
/// functions they name, and the candidates of a function override are
/// reached only by the branches Windows rewrites.
LLVM_ABI bool isGuardCFAddressTakingSection(StringRef SectionName);

/// Returns true if a relocation of \p Type in an object for \p Machine may
/// take the address of the function it names, as
/// isGuardCFAddressTakingSection counts it. i386's REL32 and ARM64's branch
/// types only branch; x86-64's REL32 also computes addresses. An LLVM type
/// states whether it does.
LLVM_ABI bool isGuardCFAddressTakingRelocation(uint16_t Machine, uint16_t Type);

enum DynamicRelocationType : unsigned {
  IMAGE_DYNAMIC_RELOCATION_GUARD_RF_PROLOGUE = 1,
  IMAGE_DYNAMIC_RELOCATION_GUARD_RF_EPILOGUE = 2,
  IMAGE_DYNAMIC_RELOCATION_GUARD_IMPORT_CONTROL_TRANSFER = 3,
  IMAGE_DYNAMIC_RELOCATION_GUARD_INDIR_CONTROL_TRANSFER = 4,
  IMAGE_DYNAMIC_RELOCATION_GUARD_SWITCHTABLE_BRANCH = 5,
  IMAGE_DYNAMIC_RELOCATION_ARM64X = 6,
  IMAGE_DYNAMIC_RELOCATION_FUNCTION_OVERRIDE = 7,
};

enum FunctionOverrideFixupType : uint8_t {
  IMAGE_FUNCTION_OVERRIDE_INVALID = 0,
  IMAGE_FUNCTION_OVERRIDE_X64_REL32 = 1,
  IMAGE_FUNCTION_OVERRIDE_ARM64_BRANCH26 = 2,
  IMAGE_FUNCTION_OVERRIDE_ARM64_THUNK = 3,
};

enum Arm64XFixupType : uint8_t {
  IMAGE_DVRT_ARM64X_FIXUP_TYPE_ZEROFILL = 0,
  IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE = 1,
  IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA = 2,
};

/// The KCFI type reserved for a function that no pointer can reach, under
/// function type prefixes. No function or call has it: a type that hashes to
/// it is one more.
enum : uint32_t { SealedTypeId = 0 };

/// Under function type prefixes a type is 31 bits, and a prefix whose function
/// has an entry that is passed the thread pointer stores its type with this bit
/// set, and the entry's offset from the function in the word before its
/// marker.
enum : uint32_t { ThreadPointerTypeTag = 0x80000000 };

enum COMDATType : uint8_t {
  IMAGE_COMDAT_SELECT_NODUPLICATES = 1,
  IMAGE_COMDAT_SELECT_ANY,
  IMAGE_COMDAT_SELECT_SAME_SIZE,
  IMAGE_COMDAT_SELECT_EXACT_MATCH,
  IMAGE_COMDAT_SELECT_ASSOCIATIVE,
  IMAGE_COMDAT_SELECT_LARGEST,
  IMAGE_COMDAT_SELECT_NEWEST
};

// Auxiliary Symbol Formats
struct AuxiliaryFunctionDefinition {
  uint32_t TagIndex;
  uint32_t TotalSize;
  uint32_t PointerToLinenumber;
  uint32_t PointerToNextFunction;
  char unused[2];
};

struct AuxiliarybfAndefSymbol {
  uint8_t unused1[4];
  uint16_t Linenumber;
  uint8_t unused2[6];
  uint32_t PointerToNextFunction;
  uint8_t unused3[2];
};

struct AuxiliaryWeakExternal {
  uint32_t TagIndex;
  uint32_t Characteristics;
  uint8_t unused[10];
};

enum WeakExternalCharacteristics : unsigned {
  IMAGE_WEAK_EXTERN_SEARCH_NOLIBRARY = 1,
  IMAGE_WEAK_EXTERN_SEARCH_LIBRARY = 2,
  IMAGE_WEAK_EXTERN_SEARCH_ALIAS = 3,
  IMAGE_WEAK_EXTERN_ANTI_DEPENDENCY = 4
};

struct AuxiliarySectionDefinition {
  uint32_t Length;
  uint16_t NumberOfRelocations;
  uint16_t NumberOfLinenumbers;
  uint32_t CheckSum;
  uint32_t Number;
  uint8_t Selection;
  char unused;
};

struct AuxiliaryCLRToken {
  uint8_t AuxType;
  uint8_t unused1;
  uint32_t SymbolTableIndex;
  char unused2[12];
};

union Auxiliary {
  AuxiliaryFunctionDefinition FunctionDefinition;
  AuxiliarybfAndefSymbol bfAndefSymbol;
  AuxiliaryWeakExternal WeakExternal;
  AuxiliarySectionDefinition SectionDefinition;
};

/// The Import Directory Table.
///
/// There is a single array of these and one entry per imported DLL.
struct ImportDirectoryTableEntry {
  uint32_t ImportLookupTableRVA;
  uint32_t TimeDateStamp;
  uint32_t ForwarderChain;
  uint32_t NameRVA;
  uint32_t ImportAddressTableRVA;
};

/// The PE32 Import Lookup Table.
///
/// There is an array of these for each imported DLL. It represents either
/// the ordinal to import from the target DLL, or a name to lookup and import
/// from the target DLL.
///
/// This also happens to be the same format used by the Import Address Table
/// when it is initially written out to the image.
struct ImportLookupTableEntry32 {
  uint32_t data;

  /// Is this entry specified by ordinal, or name?
  bool isOrdinal() const { return data & 0x80000000; }

  /// Get the ordinal value of this entry. isOrdinal must be true.
  uint16_t getOrdinal() const {
    assert(isOrdinal() && "ILT entry is not an ordinal!");
    return data & 0xFFFF;
  }

  /// Set the ordinal value and set isOrdinal to true.
  void setOrdinal(uint16_t o) {
    data = o;
    data |= 0x80000000;
  }

  /// Get the Hint/Name entry RVA. isOrdinal must be false.
  uint32_t getHintNameRVA() const {
    assert(!isOrdinal() && "ILT entry is not a Hint/Name RVA!");
    return data;
  }

  /// Set the Hint/Name entry RVA and set isOrdinal to false.
  void setHintNameRVA(uint32_t rva) { data = rva; }
};

/// The DOS compatible header at the front of all PEs.
struct DOSHeader {
  uint16_t Magic;
  uint16_t UsedBytesInTheLastPage;
  uint16_t FileSizeInPages;
  uint16_t NumberOfRelocationItems;
  uint16_t HeaderSizeInParagraphs;
  uint16_t MinimumExtraParagraphs;
  uint16_t MaximumExtraParagraphs;
  uint16_t InitialRelativeSS;
  uint16_t InitialSP;
  uint16_t Checksum;
  uint16_t InitialIP;
  uint16_t InitialRelativeCS;
  uint16_t AddressOfRelocationTable;
  uint16_t OverlayNumber;
  uint16_t Reserved[4];
  uint16_t OEMid;
  uint16_t OEMinfo;
  uint16_t Reserved2[10];
  uint32_t AddressOfNewExeHeader;
};

struct PE32Header {
  enum { PE32 = 0x10b, PE32_PLUS = 0x20b };

  uint16_t Magic;
  uint8_t MajorLinkerVersion;
  uint8_t MinorLinkerVersion;
  uint32_t SizeOfCode;
  uint32_t SizeOfInitializedData;
  uint32_t SizeOfUninitializedData;
  uint32_t AddressOfEntryPoint; // RVA
  uint32_t BaseOfCode;          // RVA
  uint32_t BaseOfData;          // RVA
  uint64_t ImageBase;
  uint32_t SectionAlignment;
  uint32_t FileAlignment;
  uint16_t MajorOperatingSystemVersion;
  uint16_t MinorOperatingSystemVersion;
  uint16_t MajorImageVersion;
  uint16_t MinorImageVersion;
  uint16_t MajorSubsystemVersion;
  uint16_t MinorSubsystemVersion;
  uint32_t Win32VersionValue;
  uint32_t SizeOfImage;
  uint32_t SizeOfHeaders;
  uint32_t CheckSum;
  uint16_t Subsystem;
  // FIXME: This should be DllCharacteristics to match the COFF spec.
  uint16_t DLLCharacteristics;
  uint64_t SizeOfStackReserve;
  uint64_t SizeOfStackCommit;
  uint64_t SizeOfHeapReserve;
  uint64_t SizeOfHeapCommit;
  uint32_t LoaderFlags;
  // FIXME: This should be NumberOfRvaAndSizes to match the COFF spec.
  uint32_t NumberOfRvaAndSize;
};

struct DataDirectory {
  uint32_t RelativeVirtualAddress;
  uint32_t Size;
};

enum DataDirectoryIndex : unsigned {
  EXPORT_TABLE = 0,
  IMPORT_TABLE,
  RESOURCE_TABLE,
  EXCEPTION_TABLE,
  CERTIFICATE_TABLE,
  BASE_RELOCATION_TABLE,
  DEBUG_DIRECTORY,
  ARCHITECTURE,
  GLOBAL_PTR,
  TLS_TABLE,
  LOAD_CONFIG_TABLE,
  BOUND_IMPORT,
  IAT,
  DELAY_IMPORT_DESCRIPTOR,
  CLR_RUNTIME_HEADER,

  NUM_DATA_DIRECTORIES
};

enum WindowsSubsystem : unsigned {
  IMAGE_SUBSYSTEM_UNKNOWN = 0, ///< An unknown subsystem.
  IMAGE_SUBSYSTEM_NATIVE = 1,  ///< Device drivers and native Windows processes
  IMAGE_SUBSYSTEM_WINDOWS_GUI = 2,      ///< The Windows GUI subsystem.
  IMAGE_SUBSYSTEM_WINDOWS_CUI = 3,      ///< The Windows character subsystem.
  IMAGE_SUBSYSTEM_OS2_CUI = 5,          ///< The OS/2 character subsystem.
  IMAGE_SUBSYSTEM_POSIX_CUI = 7,        ///< The POSIX character subsystem.
  IMAGE_SUBSYSTEM_NATIVE_WINDOWS = 8,   ///< Native Windows 9x driver.
  IMAGE_SUBSYSTEM_WINDOWS_CE_GUI = 9,   ///< Windows CE.
  IMAGE_SUBSYSTEM_EFI_APPLICATION = 10, ///< An EFI application.
  IMAGE_SUBSYSTEM_EFI_BOOT_SERVICE_DRIVER = 11, ///< An EFI driver with boot
                                                ///  services.
  IMAGE_SUBSYSTEM_EFI_RUNTIME_DRIVER = 12,      ///< An EFI driver with run-time
                                                ///  services.
  IMAGE_SUBSYSTEM_EFI_ROM = 13,                 ///< An EFI ROM image.
  IMAGE_SUBSYSTEM_XBOX = 14,                    ///< XBOX.
  IMAGE_SUBSYSTEM_WINDOWS_BOOT_APPLICATION = 16 ///< A BCD application.
};

enum DLLCharacteristics : unsigned {
  /// ASLR with 64 bit address space.
  IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA = 0x0020,
  /// DLL can be relocated at load time.
  IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE = 0x0040,
  /// Code integrity checks are enforced.
  IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY = 0x0080,
  ///< Image is NX compatible.
  IMAGE_DLL_CHARACTERISTICS_NX_COMPAT = 0x0100,
  /// Isolation aware, but do not isolate the image.
  IMAGE_DLL_CHARACTERISTICS_NO_ISOLATION = 0x0200,
  /// Does not use structured exception handling (SEH). No SEH handler may be
  /// called in this image.
  IMAGE_DLL_CHARACTERISTICS_NO_SEH = 0x0400,
  /// Do not bind the image.
  IMAGE_DLL_CHARACTERISTICS_NO_BIND = 0x0800,
  ///< Image should execute in an AppContainer.
  IMAGE_DLL_CHARACTERISTICS_APPCONTAINER = 0x1000,
  ///< A WDM driver.
  IMAGE_DLL_CHARACTERISTICS_WDM_DRIVER = 0x2000,
  ///< Image supports Control Flow Guard.
  IMAGE_DLL_CHARACTERISTICS_GUARD_CF = 0x4000,
  /// Terminal Server aware.
  IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE = 0x8000
};

enum ExtendedDLLCharacteristics : unsigned {
  /// Image is CET compatible
  IMAGE_DLL_CHARACTERISTICS_EX_CET_COMPAT = 0x0001,
  /// Image is CET compatible in strict mode
  IMAGE_DLL_CHARACTERISTICS_EX_CET_COMPAT_STRICT_MODE = 0x0002,
  /// Image is CET compatible in such a way that context IP validation is
  /// relaxed
  IMAGE_DLL_CHARACTERISTICS_EX_CET_SET_CONTEXT_IP_VALIDATION_RELAXED_MODE =
      0x0004,
  /// Image is CET compatible in such a way that the use of
  /// dynamic APIs is restricted to processes only
  IMAGE_DLL_CHARACTERISTICS_EX_CET_DYNAMIC_APIS_ALLOW_IN_PROC_ONLY = 0x0008,
  /// Reserved for future use. Not used by MSVC link.exe
  IMAGE_DLL_CHARACTERISTICS_EX_CET_RESERVED_1 = 0x0010,
  /// Reserved for future use. Not used by MSVC link.exe
  IMAGE_DLL_CHARACTERISTICS_EX_CET_RESERVED_2 = 0x0020,
  /// Image is CFI compatible.
  IMAGE_DLL_CHARACTERISTICS_EX_FORWARD_CFI_COMPAT = 0x0040,
  /// Image is hotpatch compatible.
  IMAGE_DLL_CHARACTERISTICS_EX_HOTPATCH_COMPATIBLE = 0x0080,
};

enum DebugType : unsigned {
  IMAGE_DEBUG_TYPE_UNKNOWN = 0,
  IMAGE_DEBUG_TYPE_COFF = 1,
  IMAGE_DEBUG_TYPE_CODEVIEW = 2,
  IMAGE_DEBUG_TYPE_FPO = 3,
  IMAGE_DEBUG_TYPE_MISC = 4,
  IMAGE_DEBUG_TYPE_EXCEPTION = 5,
  IMAGE_DEBUG_TYPE_FIXUP = 6,
  IMAGE_DEBUG_TYPE_OMAP_TO_SRC = 7,
  IMAGE_DEBUG_TYPE_OMAP_FROM_SRC = 8,
  IMAGE_DEBUG_TYPE_BORLAND = 9,
  IMAGE_DEBUG_TYPE_RESERVED10 = 10,
  IMAGE_DEBUG_TYPE_CLSID = 11,
  IMAGE_DEBUG_TYPE_VC_FEATURE = 12,
  IMAGE_DEBUG_TYPE_POGO = 13,
  IMAGE_DEBUG_TYPE_ILTCG = 14,
  IMAGE_DEBUG_TYPE_MPX = 15,
  IMAGE_DEBUG_TYPE_REPRO = 16,
  IMAGE_DEBUG_TYPE_EX_DLLCHARACTERISTICS = 20,
};

enum BaseRelocationType : unsigned {
  IMAGE_REL_BASED_ABSOLUTE = 0,
  IMAGE_REL_BASED_HIGH = 1,
  IMAGE_REL_BASED_LOW = 2,
  IMAGE_REL_BASED_HIGHLOW = 3,
  IMAGE_REL_BASED_HIGHADJ = 4,
  IMAGE_REL_BASED_MIPS_JMPADDR = 5,
  IMAGE_REL_BASED_ARM_MOV32A = 5,
  IMAGE_REL_BASED_ARM_MOV32T = 7,
  IMAGE_REL_BASED_MIPS_JMPADDR16 = 9,
  IMAGE_REL_BASED_DIR64 = 10
};

enum ImportType : unsigned {
  IMPORT_CODE = 0,
  IMPORT_DATA = 1,
  IMPORT_CONST = 2
};

enum ImportNameType : unsigned {
  /// Import is by ordinal. This indicates that the value in the Ordinal/Hint
  /// field of the import header is the import's ordinal. If this constant is
  /// not specified, then the Ordinal/Hint field should always be interpreted
  /// as the import's hint.
  IMPORT_ORDINAL = 0,
  /// The import name is identical to the public symbol name
  IMPORT_NAME = 1,
  /// The import name is the public symbol name, but skipping the leading ?,
  /// @, or optionally _.
  IMPORT_NAME_NOPREFIX = 2,
  /// The import name is the public symbol name, but skipping the leading ?,
  /// @, or optionally _, and truncating at the first @.
  IMPORT_NAME_UNDECORATE = 3,
  /// The import name is specified as a separate string in the import library
  /// object file.
  IMPORT_NAME_EXPORTAS = 4
};

enum class GuardFlags : uint32_t {
  /// Module performs control flow integrity checks using system-supplied
  /// support.
  CF_INSTRUMENTED = 0x100,
  /// Module performs control flow and write integrity checks.
  CFW_INSTRUMENTED = 0x200,
  /// Module contains valid control flow target metadata.
  CF_FUNCTION_TABLE_PRESENT = 0x400,
  /// Module does not make use of the /GS security cookie.
  SECURITY_COOKIE_UNUSED = 0x800,
  /// Module supports read only delay load IAT.
  PROTECT_DELAYLOAD_IAT = 0x1000,
  /// Delayload import table in its own .didat section (with nothing else in it)
  /// that can be freely reprotected.
  DELAYLOAD_IAT_IN_ITS_OWN_SECTION = 0x2000,
  /// Module contains suppressed export information. This also infers that the
  /// address taken IAT table is also present in the load config.
  CF_EXPORT_SUPPRESSION_INFO_PRESENT = 0x4000,
  /// Module enables suppression of exports.
  CF_ENABLE_EXPORT_SUPPRESSION = 0x8000,
  /// Module contains longjmp target information.
  CF_LONGJUMP_TABLE_PRESENT = 0x10000,
  /// Module contains EH continuation target information.
  EH_CONTINUATION_TABLE_PRESENT = 0x400000,
  /// Mask for the subfield that contains the stride of Control Flow Guard
  /// function table entries (that is, the additional count of bytes per table
  /// entry).
  CF_FUNCTION_TABLE_SIZE_MASK = 0xF0000000,
  CF_FUNCTION_TABLE_SIZE_5BYTES = 0x10000000,
  CF_FUNCTION_TABLE_SIZE_6BYTES = 0x20000000,
  CF_FUNCTION_TABLE_SIZE_7BYTES = 0x30000000,
  CF_FUNCTION_TABLE_SIZE_8BYTES = 0x40000000,
  CF_FUNCTION_TABLE_SIZE_9BYTES = 0x50000000,
  CF_FUNCTION_TABLE_SIZE_10BYTES = 0x60000000,
  CF_FUNCTION_TABLE_SIZE_11BYTES = 0x70000000,
  CF_FUNCTION_TABLE_SIZE_12BYTES = 0x80000000,
  CF_FUNCTION_TABLE_SIZE_13BYTES = 0x90000000,
  CF_FUNCTION_TABLE_SIZE_14BYTES = 0xA0000000,
  CF_FUNCTION_TABLE_SIZE_15BYTES = 0xB0000000,
  CF_FUNCTION_TABLE_SIZE_16BYTES = 0xC0000000,
  CF_FUNCTION_TABLE_SIZE_17BYTES = 0xD0000000,
  CF_FUNCTION_TABLE_SIZE_18BYTES = 0xE0000000,
  CF_FUNCTION_TABLE_SIZE_19BYTES = 0xF0000000,
};

/// The flags byte of a Control Flow Guard function table entry, present when
/// GuardFlags gives the table a stride.
enum class GuardFidFlags : uint8_t {
  /// The function's address is taken, but it is not a valid call target.
  FID_SUPPRESSED = 0x1,
  /// The function is an export that becomes a valid call target only when the
  /// loader resolves it dynamically, under export suppression.
  EXPORT_SUPPRESSED = 0x2,
};

struct ImportHeader {
  uint16_t Sig1; ///< Must be IMAGE_FILE_MACHINE_UNKNOWN (0).
  uint16_t Sig2; ///< Must be 0xFFFF.
  uint16_t Version;
  uint16_t Machine;
  uint32_t TimeDateStamp;
  uint32_t SizeOfData;
  uint16_t OrdinalHint;
  uint16_t TypeInfo;

  ImportType getType() const { return static_cast<ImportType>(TypeInfo & 0x3); }

  ImportNameType getNameType() const {
    return static_cast<ImportNameType>((TypeInfo & 0x1C) >> 2);
  }
};

enum CodeViewIdentifiers {
  DEBUG_SECTION_MAGIC = 0x4,
  DEBUG_HASHES_SECTION_MAGIC = 0x133C9C5
};

// These flags show up in the @feat.00 symbol. They appear to be some kind of
// compiler features bitfield read by link.exe.
enum Feat00Flags : uint32_t {
  // Object is compatible with /safeseh.
  SafeSEH = 0x1,
  // Object was compiled with /GS.
  GuardStack = 0x100,
  // Object was compiled with /sdl.
  SDL = 0x200,
  // Object was compiled with /guard:cf.
  GuardCF = 0x800,
  // Object was compiled with /guard:ehcont.
  GuardEHCont = 0x4000,
  // Object was compiled with /kernel.
  Kernel = 0x40000000,
};

/// The value of the @comp.id symbol in an object that LLVM writes for Windows
/// Itanium or NT-POSIX: the product in the high half, no build number.
enum : uint32_t { LLVMCompId = 0x4C4C0000 };

/// A .llvm_link_records section holds LinkRecordsMagic, a version and flags,
/// then groups, each a kind, the size of its payload and the payload. Every
/// number is a ULEB128. A reader skips a group whose kind it does not know,
/// unless the kind is critical.
static const char LinkRecordsMagic[] = {'L', 'L', 'R', 'C'};
enum : uint64_t { LinkRecordsVersion = 1, LinkRecordCritical = 1 };

/// A flag of a .llvm_link_records section: the assembler checked the object's
/// fused relocation types against its instructions.
enum : uint64_t { LinkRecordsFusedChecked = 8 };

enum LinkRecordKind : uint64_t {
  // In an object.
  LinkRecordSiteFacts = 0,
  LinkRecordSymbols = 1,
  LinkRecordSections = 2,
  LinkRecordContracts = 3,
  LinkRecordSpans = 5,
  // In a member of an import library.
  LinkRecordImages = 4,
  LinkRecordOverrides = 6,
  LinkRecordImageCode = 8,
  LinkRecordScan = 10,
};

/// The payload of a Symbols group is link facts, each the index of a symbol,
/// a tag, the size of its operands and the operands. A reader skips a fact
/// whose tag it does not know, unless the tag is critical.
enum LinkFactTag : uint64_t {
  /// The function has a type prefix. The operand is the words the prefix
  /// holds before its marker, a set of LinkFactPrefixWord.
  LinkFactTypePrefix = 0,
  /// The symbol is a variable that is a name of a vague entity: of a
  /// definition that the images of a process share, each image binding the
  /// one that an image it imports from keeps, of an alias of one or of what
  /// shares its COMDAT. The operand is how it is initialized, a
  /// LinkFactInitKind.
  LinkFactInit = 2,
  /// The variable is a type_info object. Critical.
  LinkFactDescriptor = 3,
  /// The symbol is a function that is a name of a vague entity, whose
  /// address is significant and which this unit takes other than as a
  /// call's callee, or which is weak_odr and not exported, whose address a
  /// unit that has no copy may take. A unit states no other function.
  /// Critical.
  LinkFactAddressSignificant = 5,
  /// The symbol is a thread-local variable that another image may reach,
  /// which it does through a record of the variable that the linker writes.
  /// The operand is the symbol of the thread-local byte that is not zero once
  /// the variable is initialized in a thread. Critical.
  LinkFactTlsRecord = 7,
  /// The function is an overridable default, which a program replaces for
  /// every image, or a replacement of one. A default states its slot in the
  /// executable's override table, then, where it is specified as calling
  /// another default, that one's slot, then where that one takes its
  /// arguments without the second, 1 where the second is the last and 2
  /// where others follow it. A replacement states no operand. Critical.
  LinkFactOverridable = 9,
  /// The function is a weak definition with no slot, which a definition
  /// elsewhere in the program replaces by its name. Critical.
  LinkFactOverridableByName = 11,
};

/// The highest slot of the override table.
enum : uint64_t { LinkFactMaxOverrideSlot = 31 };

/// The visibility of an entity that an image keeps, in the order of
/// constraint.
enum LinkImageVisibility : uint64_t {
  /// Default visibility, and one instance in the process even where the
  /// image binds its own references to its definitions: GCC's unique
  /// binding, which a variable alone has.
  LinkImageUnique = 0,
  LinkImageDefault = 1,
  LinkImageProtected = 2,
  LinkImageHidden = 3,
};

/// Returns the visibility of the entity whose symbols state \p Bits, a
/// SymbolVisibility, once the mentions of its name are merged.
inline LinkImageVisibility getLinkImageVisibility(uint16_t Bits) {
  switch (getSymbolVisibility(Bits)) {
  case SymbolVisibilityHidden:
    return LinkImageHidden;
  case SymbolVisibilityProtected:
    return LinkImageProtected;
  default:
    return Bits & SymbolUnique ? LinkImageUnique : LinkImageDefault;
  }
}

/// From the least that a reader may assume of the variable to the most.
enum LinkFactInitKind : uint64_t {
  /// A constant with a constant initializer that no definition replaces.
  LinkFactConstantImmutable = 0,
  LinkFactConstantMutable = 1,
  /// Initialized under its guard variable when control first passes its
  /// declaration.
  LinkFactDynamicGuarded = 2,
  /// Initialized under its guard variable with its image.
  LinkFactDynamicUnordered = 3,
  /// A thread-local variable that each thread initializes when it first
  /// uses the variable.
  LinkFactTLSDynamic = 4,
};

/// The words before a type prefix's marker, in this order, each 4 bytes.
enum LinkFactPrefixWord : uint64_t {
  /// The type of the function as the target of a call through a pointer to
  /// a virtual member function.
  LinkFactVfnType = 1,
  /// The offset from the function of its entry that is passed the thread
  /// pointer.
  LinkFactThreadPointerEntry = 2,
};

/// In a Sections group, after the resizable sections, each dispatch through a
/// jump table is the symbols of its branch, its table and the label that the
/// entries are relative to, the number of entries, their
/// codeview::JumpTableEntrySize, the symbol of the instruction that loads
/// the entry and these flags.
enum SwitchTableFlags : uint64_t {
  /// The index is below the number of entries wherever the branch executes,
  /// by a check that the compiler emitted.
  SwitchTableRangeChecked = 1,
};

/// The payload of a Spans group is lists, each the symbol of the section that
/// holds its fields, the symbol of the code section whose layout they depend
/// on, a count and that many spans in the order of their fields. A span is
/// SpanKind plus sixteen times the distance of its field from the field of
/// the span before it, or from the section's start, and then the operand its
/// kind names. The field holds A - B, both points of the code section, which
/// the linker moves only by deleting bytes at relocations, by redoing padding
/// at ALIGN relocations and by narrowing SpanJump32 jumps; the linker reads A
/// from the field and writes the distance between where the two points come to
/// lie. A code section that a list of its own fields names, which may be empty,
/// states every such value in a list or a relocation.
enum SpanKind : unsigned {
  /// The 8-bit field of an instruction that ends with it, B.
  SpanRel8 = 0,
  /// The 32-bit field of an instruction that ends at B, with it or, in the
  /// kinds after this one but SpanJump32, 1, 2 or 4 bytes after it.
  SpanRel32 = 1,
  /// The 32-bit field of a jmp or jcc that ends with it, B, which the
  /// assembler made long and which reaches A with 8 bits in some link: the
  /// linker chooses its width. The operand is BranchOpJmp for a jmp and
  /// BranchOpJcc plus the condition for a jcc.
  SpanJump32 = 4,
  /// A field of the relocation type SpanTypes gives for the kinds from this
  /// one on. The operand is B's offset.
  SpanData = 6,
  /// A 32-bit field in another section whose relocation names the code
  /// section's symbol: the field holds A's offset plus the operand, an
  /// SLEB128, and the linker adds A's movement to it.
  SpanAddend32 = 15,
};
constexpr uint16_t SpanTypes[] = {
    IMAGE_REL_LLVM_SSPAN8,        IMAGE_REL_LLVM_SSPAN16,
    IMAGE_REL_AMD64_SSPAN32,      IMAGE_REL_LLVM_SSPAN64,
    IMAGE_REL_LLVM_SSPAN_ULEB,    IMAGE_REL_LLVM_SSPAN_SLEB,
    IMAGE_REL_LLVM_USPAN8,        IMAGE_REL_LLVM_USPAN16,
    IMAGE_REL_LLVM_SSPAN_EPILOGV2};

/// The name of the one symbol of the member of a DLL's import library that
/// holds the DLL's link records. Nothing refers to it, so no link loads the
/// member: a linker that knows the records reads them where they are.
static const char LinkRecordsMemberSymbol[] = "__llvm_link_records$lib";

/// The payload of an Images group is a count and that many layout shapes,
/// each a name, which the type_info objects of its images name by index, then
/// a count and that many images: a DLL and then every image that is loaded
/// with it. Each is its name, a count and
/// that many imports, and a count and that many fields. A name is its size
/// and its bytes. An import is twice the index of an image of the group that
/// the image imports from, plus one where it loads that image late. A field
/// is a tag, the size of its payload and the payload, and a reader skips one
/// whose tag it does not know, unless the tag is critical.
enum LinkImageField : uint64_t {
  /// The vague entities that the image keeps: a count, then each as its
  /// name, its LinkImageEntityFlags, its size in bytes, the logarithm of its
  /// alignment and, where the flags say so, 32 bits of a checksum, or the
  /// index of a type_info object's layout shape. Critical.
  LinkImageKept = 1,
  /// The image is an executable, so that an image that imports from it binds
  /// the running executable by name, whatever its file. Empty. Critical.
  LinkImageExecutable = 3,
  /// The splits of vague entities that the image's link acknowledged: a
  /// count, then each as a name, of an entity or of an image after '@'.
  LinkImageAllowed = 4,
  /// The 64 bits of the digest that the image's export of its epoch names
  /// after LinkOffersEpochPrefix, which every DLL that offers an entity and
  /// imports from the image imports.
  LinkImageEpoch = 6,
};

static const char LinkOffersEpochPrefix[] = "__llvm_offers$";

/// An entity's LinkImageVisibility is in bits 0 and 1 and a variable's
/// LinkFactInitKind in bits 2 to 4.
enum LinkImageEntityFlags : uint64_t {
  LinkImageEntityInitShift = 2,
  /// No object states the entity: the linker derived that it is one.
  LinkImageEntityForeign = 0x20,
  LinkImageEntityFunction = 0x40,
  /// A constant that an image may read in its own copy, whose bytes the
  /// checksum that follows the entity tells.
  LinkImageEntityCheckSum = 0x80,
  /// A function with which the image replaces an overridable default, which
  /// it exports as the default's name after LinkOverrideOfferPrefix. The
  /// executable of a program takes the first that the images it loads offer,
  /// in breadth-first order.
  LinkImageEntityOverride = 0x100,
  /// Another image's instance may stand for the image's: the image reaches
  /// the entity through a cell that its fill binds to the instance that the
  /// executable's offer table names.
  LinkImageEntityPreemptible = 0x200,
  /// In an offer table: the entry names a word that holds the address of the
  /// instance, not the instance.
  LinkImageEntityIndirect = 0x400,
  /// In an offer table: the entry names an image by its file name, and has
  /// no instance. An executable's names each image that its link sees loaded
  /// with it, and a DLL's the DLL itself.
  LinkImageEntityImage = 0x800,
  /// The DLL's baseline, the import library of a release that the image
  /// replaces, exports no name of the entity: an image linked against that
  /// release may keep its own instance, to which the DLL yields.
  LinkImageEntityAddition = 0x1000,
  /// A type_info object whose name word holds the non-unique bit: its size
  /// is that of the blob that the word names, the name, its NUL and the
  /// layout shape after it, whose bytes the record states. A DLL that keeps
  /// it preemptible binds its name word to the owner's where the blobs are
  /// one.
  LinkImageEntityDescriptor = 0x2000,
  /// What two copies of one entity agree on besides size and alignment:
  /// whether it is a function, whether a guard initializes it and whether
  /// it is a type_info object, whose layout shape is agreed on too. A
  /// function's alignment is 0.
  LinkImageEntityShape = LinkImageEntityFunction |
                         2 << LinkImageEntityInitShift |
                         LinkImageEntityDescriptor,
};

/// An image's offer table, whose RVA the 32-bit word at OfferTableHeaderWord
/// of its DOS header holds: OfferTableMagic, the base-two logarithm of the
/// number of buckets, the number of entries and OfferTableFlags; the entries in
/// the order of their keys, each 24 bytes, the key of the name, the RVA of
/// the NUL-terminated name, the RVA of the instance, the size as 32 bits, the
/// LinkImageEntityFlags as 16 bits, the logarithm of the alignment as 8 bits
/// and a zero byte; then for each bucket, which the top bits of a key index,
/// the index of its first entry as 32 bits, and the number of entries; then
/// the names that the image holds nowhere else. No two names have one key.
enum : uint32_t { OfferTableMagic = 0x4F7A1D2B, OfferTableHeaderWord = 0x38 };
enum OfferTableFlags : uint32_t {
  /// An entry is of a type_info object.
  OfferTableDescriptors = 1,
};

static const char LinkOverrideOfferPrefix[] = "__ovr_offer$";
/// The name, after this, of an overridable default's entry for the calls and
/// jumps of its own image: it checks the default's word, enters the default
/// past its own check where the word holds the default and otherwise jumps
/// through the word.
static const char LinkOverrideOwnPrefix[] = "__ovr_own$";
/// The name, after this, of a DLL's second import of an overridable default
/// whose address it takes, through which its calls of the default go.
static const char LinkOverrideCallPrefix[] = "__ovr_call$";

/// The payload of an Overrides group is the overridable defaults that have a
/// slot and that the DLL or an image loaded with it defines: the value of
/// the type prefix key of the images that define them, which is empty where
/// they have no type prefix, a count and that many defaults in the order of
/// their slots. Each is its name, its slot, one more than the slot of the
/// default that it is specified as calling, or zero, its flags, whose low two
/// bits are 1 where that one takes its arguments without the second, which
/// is the last, and 2 where others follow the second, and whose 4 is set
/// where the default has a type prefix, and then, with 4, the 32-bit type ID
/// that the prefix holds. A name is a size and that many bytes.

/// A program that replaces an overridable default has an override table in
/// the header page of its executable, which the link of the executable
/// writes and the images of the process read once. A slot is two 32-bit
/// words: OverrideTableSlotTag exclusive-or the slot's index, and the RVA of
/// what stands for the slot's default, or zeros where the default stands. The
/// first eight slots are at OverrideTableOffset; then come the header, which
/// is OverrideTableMagic, OverrideTableFormat and the number of slots as
/// 16-bit words, the RVA of the anchor and twelve bytes of zeros; and then
/// the other slots.
///
/// The anchor is the section OverrideAnchorSection, which the image names
/// __ovr_anchor: the magic, the format and the number of slots again, a mask
/// of the slots that a definition replaces rather than one that the slot's
/// default forwards to, the RVA of the image's table of offers, the number
/// of defaults it replaces by their names and a word of zeros, and then the
/// address of what stands for each slot's default, or null.
enum : uint32_t {
  OverrideTableMagic = 0x7B3AC2D5,
  OverrideTableFormat = 1,
  OverrideTableSlotTag = 0xC5E1A7F3,
  OverrideTableOffset = 0x40,
  OverrideTableHeaderOffset = 0x80,
  OverrideTableHeaderSize = 0x18,
  OverrideAnchorHeaderSize = 0x18,
};
static const char OverrideAnchorSection[] = ".ovra";

/// Returns whether a definition named \p Name, in a COMDAT of its own, may be
/// a vague entity. A name of the Microsoft C++ ABI or one that starts with a
/// dot is none, and neither is a virtual table, a VTT, a construction virtual
/// table or a type name, which each image keeps, nor a guard variable or a
/// thread-local wrapper or initialization function, which follow their
/// variables.
LLVM_ABI bool isVagueEntityName(StringRef Name);

/// Writes a link fact whose operands are numbers, a symbol's being its
/// index.
LLVM_ABI void encodeLinkFact(raw_ostream &OS, uint64_t Symbol, uint64_t Tag,
                             ArrayRef<uint64_t> Operands);

enum Arm64ECThunkType : uint8_t {
  GuestExit = 0,
  Entry = 1,
  Exit = 4,
};

inline bool isReservedSectionNumber(int32_t SectionNumber) {
  return SectionNumber <= 0;
}

/// Encode section name based on string table offset.
/// The size of Out must be at least COFF::NameSize.
LLVM_ABI bool encodeSectionName(char *Out, uint64_t Offset);

} // End namespace COFF.
} // End namespace llvm.

#endif
