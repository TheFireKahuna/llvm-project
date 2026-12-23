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
#include <cassert>
#include <string>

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
/// Type of each external or weak external symbol, its visibility and, of a
/// definition, what tells a link whether the image exports it. Every other
/// symbol, and every other producer, leaves these bits zero.
enum SymbolVisibility : uint16_t {
  /// The visibility, as ELF's st_other holds it. A reference states it as a
  /// definition does; of the mentions of one name the most constraining
  /// holds.
  SymbolVisibilityMask = 0x0300,
  SymbolVisibilityDefault = 0x0000,
  SymbolVisibilityHidden = 0x0200,
  SymbolVisibilityProtected = 0x0300,
  /// The source marks the definition as exported: its default or protected
  /// visibility is stated, or it is dllexport. Never with hidden visibility.
  SymbolExported = 0x0400,
  /// The definition exists only in the units that use it, so an image exports
  /// it only where it is marked or named, never for being visible.
  SymbolLinkOnce = 0x0800,
  /// GCC's unique binding: one instance in the process even where an image
  /// binds its own references. Only for a variable of default visibility.
  SymbolUnique = 0x1000,
  /// The name states an export of its own: a version of a function, f@V or
  /// f@@V, which .symver defines, or an address inside an entity, an alias at
  /// an offset into what it names, as X$so<K> and X$ap<K> are.
  SymbolNamedExport = 0x2000,
  SymbolDefinitionFlags =
      SymbolExported | SymbolLinkOnce | SymbolUnique | SymbolNamedExport,
  SymbolVisibilityBits = SymbolVisibilityMask | SymbolDefinitionFlags,
  /// Zero: they state nothing yet.
  SymbolVisibilityReserved = 0xC000,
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
/// may: no reserved bit, a visibility that exists, and definition flags only
/// on a definition (\p IsDefinition) and in a combination with a meaning.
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

/// Returns the more constraining of the visibilities \p A and \p B: hidden
/// before protected before default.
inline uint16_t mergeSymbolVisibility(uint16_t A, uint16_t B) {
  A = getSymbolVisibility(A);
  B = getSymbolVisibility(B);
  return !A || (B && B < A) ? B : A;
}

/// Returns what holds of a name two definitions state as \p A and \p B: the
/// more constraining visibility, exported or stating an export where either
/// is, and link-once or unique only where both are. A reference adds its
/// visibility alone.
inline uint16_t mergeSymbolDefinitions(uint16_t A, uint16_t B) {
  return mergeSymbolVisibility(A, B) |
         ((A | B) & (SymbolExported | SymbolNamedExport)) |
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

/// Relocation types of AMD64 and ARM64 objects that only LLD applies, one
/// meaning per number on both machines. A family is named by its first.
enum RelocationTypesLLVM : unsigned {
#define COFF_LLVM_RELOC(Name, Value) IMAGE_REL_LLVM_##Name = Value,
#include "llvm/BinaryFormat/COFFRelocs/LLVM.def"
#undef COFF_LLVM_RELOC
};

/// Count numbers from Base, of which a number less Base states operands.
struct RelocFamily {
  uint16_t Base, Count;
};
inline constexpr RelocFamily RelocFamilies[] = {
#define COFF_LLVM_RELOC(Name, Value)
#define COFF_LLVM_FAMILY(Name, Value, Count) {Value, Count},
#include "llvm/BinaryFormat/COFFRelocs/LLVM.def"
#undef COFF_LLVM_RELOC
};

/// The index in RelocFamilies of \p Type's family, or -1.
constexpr int getRelocFamilyIndex(uint16_t Type) {
  for (size_t I = 0; I != std::size(RelocFamilies); ++I)
    if (Type >= RelocFamilies[I].Base &&
        Type - RelocFamilies[I].Base < RelocFamilies[I].Count)
      return I;
  return -1;
}

/// The first number of \p Type's family, or \p Type.
constexpr uint16_t getRelocFamily(uint16_t Type) {
  int I = getRelocFamilyIndex(Type);
  return I < 0 ? Type : RelocFamilies[I].Base;
}

/// The owned thread-local model's names; Id##Import is the import symbol of a
/// runtime export.
namespace TP {
#define TP_EXPORT(Id, Name, Sealed)                                            \
  inline constexpr char Id[] = #Name, Id##Import[] = "__imp_" #Name Sealed;
#define TP_SYMBOL(Id, Name) inline constexpr char Id[] = #Name;
#include "llvm/BinaryFormat/ThreadPointer.inc"
/// The address space whose 32-bit loads the compiler makes fault probes.
inline constexpr unsigned FaultProbeAddrSpace = 280;
/// FAST_FAIL_STACK_COOKIE_CHECK_FAILURE: a reloaded thread pointer names no
/// block, so a frame was overwritten.
inline constexpr unsigned ThreadPointerCheckFailure = 2;
} // namespace TP

/// How a fused site's instruction reads the register a pointer's load wrote:
/// copies it, calls or jumps through it, adds a constant, accesses memory at
/// it plus a constant, uses a record's word an access loaded (the TLS index's
/// address as an access, an offset as one of two registers added), or tests
/// it for zero for one jcc alone.
enum class FusedUse : uint8_t {
  None,
  Copy,
  Call,
  Jump,
  Add,
  Access,
  Index,
  Test
};

/// What the instruction or word at a relocation does with its symbol.
enum class RelocSite : uint8_t {
  Field,     ///< Holds a value of the symbol; an instruction's may read there.
  Word,      ///< A pointer-sized word of data holding its address.
  Address,   ///< Forms its address in a register, with room for a load.
  Load,      ///< Loads its pointer, into a register anything may read.
  Read,      ///< Loads its pointer, into a register only stated sites read.
  Call,      ///< Calls through its pointer.
  Jump,      ///< Jumps through its pointer.
  Branch,    ///< A direct call or jump to it.
  CallField, ///< A data field through which it is only called.
  Test,      ///< Tests its pointer for zero.
  Use,       ///< Reads a Read's register as the row's Use says.
  Page,      ///< Its page, for a load of it or the forming of its address.
  Opaque,    ///< A field of an object that states no sites.
  Base,      ///< Forms the base of its image's thread-locals; names nothing.
  None,      ///< Names no symbol, or nothing depends on where it lives.
};

/// Where a value lies in its field. S and U: little-endian integers checked
/// signed or unsigned; U7: 7 bits of a byte; Words*: 4-byte units, Words18 in
/// a word's low 18 bits; Packed: 4-byte units in bits 2 to 12 of an ARM64
/// packed unwind word, its length; Epilog: a version-2 epilogue offset, low
/// byte first and top nibble in the second byte's high nibble; ULEB and SLEB of
/// their assembled length. ARM64: Imm12 at bit 10 of an add, Imm12Ldr that
/// scaled by the access size, Adr21 an adr(p) immediate, Br26/19/14/9 branch
/// words, Back16 a PAuth_LR instruction's unsigned count of instructions back,
/// Movw16 a movz/movk immediate, LogImm a bitmask immediate, Pair7 an ldp or
/// stp offset at bit 15 scaled by its registers. Thumb-2 branch halfwords,
/// a movw/movt pair, a MIPS jump's words, and a value's high 16 bits.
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
  Br9,
  Back16,
  Movw16,
  LogImm,
  ThumbBr20,
  ThumbBr24,
  ThumbMov32,
  MipsJmp,
  Hi16,
  Packed,
  Pair7
};

/// What a relocation computes from its symbol's RVA S, its place P, addend A
/// and a span's PAIR B: VA S+A plus the image base, RVA S+A, PC S+A-P, PCEnd
/// that less the field's size and K, Page the pages from P's to S+A's, SecRel
/// S's section offset plus A, SecIdx S's section index, TpOff S's offset from
/// the thread pointer plus A, Span S+A-B.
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
  Span
};

/// The part of the value the field holds.
enum class RelocPart : uint8_t { Whole, Lo12, Hi12, Hi16 };

namespace RelocFlag {
enum : uint16_t {
  NoSymbol = 1,       ///< Its index names no symbol (relocationNamesNoSymbol).
  Resizes = 2,        ///< The linker may resize code at it.
  Forms = 4,          ///< Its site's forms are those its object states.
  Address = 8,        ///< It may take its function's address, for CFG.
  Fused = 16,         ///< A fused site or read, bound only where checked.
  NoAddend = 32,      ///< Its field holds site facts or bits the linker writes.
  Paired = 64,        ///< A PAIR naming B may follow it.
  Pair = 128,         ///< It is a PAIR.
  Wraps = 256,        ///< The field takes the low bits of a value too wide.
  Got = 512,          ///< Its symbol stands for a thread-local's offset word.
  Thumb = 1024,       ///< An executable target's address has bit 0 set.
  Based = 2048,       ///< The loader rebases the field.
  Pseudo = 4096,      ///< MinGW's pseudo relocation may adjust the field.
  Unsupported = 8192, ///< The linker does not apply it.
  Waits = 16384,      ///< A guard's call that waits may go before it.
  Branch = 32768,     ///< A direct call or jump, its field holding no addend.
};
} // namespace RelocFlag

/// What a linker's form is a form of. A site is of the class its type's row
/// states: its RelocSite, or one of those after them where the type says
/// more than the kind of site does. The rest are code that a linker makes.
namespace FormClass {
// clang-format off
enum : uint8_t {
  Field, Word, Address, Load, Read, Call, Jump, Branch, CallField, Test, Use,
  Page, Opaque,
  /// A site whose code its object states; the base of the image's
  /// thread-locals; a load and the call through its register; a LEB128 that
  /// is not signed, and one that is; and the load of a word of a
  /// thread-local's record.
  Stated = 14, Tls, LoadCall, Uleb, Sleb, Record,
  /// A direct jump, every form of which its JUMP number states.
  Jmp,
  /// An ARM64 page with the instruction after it, by that instruction: an
  /// add, a value's load or a pointer's; a
  /// site that reads a load's register, by its use; and a site that reads a
  /// value of a thread-local record's chain: an add of two registers, an
  /// access of 1 to 16 bytes at the sum of two, a load through one, and one
  /// that only reads registers.
  PairAdd, PairLoad, PairX, UseCall, UseJump, UseOffset,
  IndexAdd, Index1, Index2, Index4, Index8, Index16, IndexLoad, IndexReg,
  /// A gate's test: where the flags are dead or the register is the site's
  /// own; out of a branch's reach; where the flags are live; and the call
  /// that one then takes out of line.
  GateTest, GateFar, GateLive, GateCall,
  /// A guard: of a site that loads into a register it overwrites, with the
  /// flags dead or live; of any other instruction; of a place. One gate's
  /// part of a guard that has parts.
  Guard, GuardValue, GuardInsn, GuardWait, GuardPart,
  /// The unwind information of each guard that has its own, and a function
  /// table entry: with its information apart, or packed in it.
  InfoValue, InfoInsn, InfoWait, Entry, EntryPacked,
  /// What stands for an overridable default in an executable's table where
  /// it forwards to one of another type: the jump to the replacement, and
  /// before it, where a middle argument is dropped, the move of the one after
  /// it into its place, by the Microsoft convention or the System V one.
  Override, OverrideMove, OverrideMoveSysV,
  /// A KCFI type's thunk, in the variant its mode names: the test of the
  /// code range with the compare and transfer for a target in it; for any
  /// other the page test and the compare, the test of each imported DLL's
  /// range with the transfer for a target in it, and the guard function. The
  /// trap
  /// that a mismatch reaches; what takes an ARM64 dispatch thunk's target to
  /// the check, which needs a frame; and where a __vfn check that misses
  /// goes: the prefix with the thread-pointer entry's offset too. Where a
  /// type may reach code without a prefix of ours, what a mismatch reaches:
  /// the compare with a cell's word, and with a function of the image,
  /// each with the transfer on a match; the test of the code of other
  /// producers that the image holds, before the guard function; and the
  /// test for a prefix of ours, which traps.
  TypeIn, TypeOut, TypeImported, TypeTail, TypeTrap, TypeGuardBr, TypeVfnOther,
  TypeOpen, TypeOpenHere, TypeBound, TypeMarker = 13,
  None = 63
};
// clang-format on
} // namespace FormClass

/// What a relocation type is on one machine.
struct RelocRow {
  uint16_t Type = 0;
  RelocField Field = RelocField::None;
  RelocExpr Expr = RelocExpr::None;
  RelocPart Part = RelocPart::Whole;
  uint8_t K = 0;                 ///< PCEnd: the instruction's bytes after.
  FusedUse Use = FusedUse::None; ///< A fused marker's use.
  RelocSite Site = RelocSite::Field;
  uint8_t Before = 0, After = 0; ///< The fixed extent (getSiteExtent).
  uint16_t Members = 1;          ///< A family's numbers on the machine.
  uint16_t Flags = 0;
  const char *Name = nullptr;
  uint8_t Form = FormClass::None;

  bool has(uint16_t Flag) const { return Flags & Flag; }
};

namespace detail {
template <size_t N> struct RelocRows {
  RelocRow R[N];
};
/// A machine's rows by number: native types, LLVM's by their low seven bits
/// and families by their RelocFamilies index.
struct MachineRows {
  RelocRows<64> Native;
  RelocRow LLVM[128];
  RelocRow Family[std::size(RelocFamilies)];
};
LLVM_ABI extern const MachineRows AMD64Rows, ARM64Rows;
LLVM_ABI extern const RelocRows<64> I386NativeRows, ARMNativeRows,
    MIPSNativeRows;

inline const MachineRows *getMachineRows(uint16_t Machine) {
  return Machine == IMAGE_FILE_MACHINE_AMD64 ? &AMD64Rows
         : isAnyArm64(Machine)               ? &ARM64Rows
                                             : nullptr;
}

inline const RelocRow *getNativeRows(uint16_t Machine) {
  if (const MachineRows *M = getMachineRows(Machine))
    return M->Native.R;
  switch (Machine) {
  case IMAGE_FILE_MACHINE_I386:
    return I386NativeRows.R;
  case IMAGE_FILE_MACHINE_ARMNT:
    return ARMNativeRows.R;
  case IMAGE_FILE_MACHINE_R4000:
    return MIPSNativeRows.R;
  default:
    return nullptr;
  }
}
} // namespace detail

/// The row of \p Type on \p Machine, or null where the machine has none.
inline const RelocRow *getRelocRow(uint16_t Machine, uint16_t Type) {
  const RelocRow *R = nullptr;
  const detail::MachineRows *M = detail::getMachineRows(Machine);
  if (Type < 64) {
    if (const RelocRow *Native = detail::getNativeRows(Machine))
      R = &Native[Type];
  } else if (!M) {
  } else if ((Type & 0xff80) == 0x8000) {
    R = &M->LLVM[Type & 0x7f];
  } else if (int Family = getRelocFamilyIndex(Type); Family >= 0) {
    R = &M->Family[Family];
    if (Type - RelocFamilies[Family].Base >= R->Members)
      R = nullptr;
  }
  return R && R->Name ? R : nullptr;
}

/// Calls \p F with each row of \p Machine, native types first, by number.
LLVM_ABI void forEachRelocRow(uint16_t Machine,
                              function_ref<void(const RelocRow &)> F);

inline bool hasRelocFlag(uint16_t Machine, uint16_t Type, uint16_t Flag) {
  const RelocRow *R = getRelocRow(Machine, Type);
  return R && R->has(Flag);
}

/// The name of LLVM type \p Type on \p Machine, a family's for each member,
/// or empty.
LLVM_ABI StringRef getLLVMRelocName(uint16_t Machine, uint16_t Type);

/// The LLVM type of \p Machine named \p Name, a family's first number, or 0.
LLVM_ABI uint16_t getLLVMRelocType(uint16_t Machine, StringRef Name);

/// Whether \p Type's index names no symbol: ABSOLUTE (type 0 everywhere),
/// ALIGN (its parameters), TLS_BASE (its registers) and AMD64's FUSED_ADD
/// (its lea's length in bits 0-3, above them the zigzag-coded addend).
inline bool relocationNamesNoSymbol(uint16_t Machine, uint16_t Type) {
  return Type == 0 ||
         (Type >> 15 && hasRelocFlag(Machine, Type, RelocFlag::NoSymbol));
}

/// How the instruction a marker of \p Type marks reads its register.
inline FusedUse getFusedMarkerUse(uint16_t Machine, uint16_t Type) {
  const RelocRow *R = getRelocRow(Machine, Type);
  return R ? R->Use : FusedUse::None;
}

/// The type by which assembly marks a fused site of \p Use, or 0; a family
/// for an access and an index, whose number the assembler gives.
constexpr uint16_t getFusedMarker(FusedUse Use) {
  constexpr uint16_t Markers[] = {0,
                                  0,
                                  IMAGE_REL_LLVM_FUSED_CALL,
                                  IMAGE_REL_LLVM_FUSED_JUMP,
                                  IMAGE_REL_LLVM_FUSED_ADD,
                                  IMAGE_REL_LLVM_FUSED_ACCESS,
                                  IMAGE_REL_LLVM_FUSED_INDEX,
                                  IMAGE_REL_LLVM_FUSED_TEST};
  return Markers[size_t(Use)];
}

/// A pointer the linker may bind: an import pointer, or a compiler's cell.
inline bool isBoundPointerName(StringRef Name) {
  return Name.starts_with("__imp_") || Name.starts_with(".refptr.");
}

/// The guard of a thread-local variable with no dynamic initialisation, a
/// byte that holds 1 in every thread.
inline constexpr char TlsSetName[] = "__tls_set";

/// A thread-local variable's record, and the pointer to one.
inline bool isTlsRecordName(StringRef Name) { return Name.ends_with("$tls"); }
inline bool isTlsRecordPointerName(StringRef Name) {
  return Name.starts_with("__imp_") && isTlsRecordName(Name);
}

/// A record holds the TLS index's address (64 bits at 0) and the variable's
/// and guard's offsets (32 bits at 8 and 12): the word's size at \p Offset.
inline unsigned getTlsRecordWordSize(int64_t Offset) {
  return Offset == 0 ? 8 : Offset == 8 || Offset == 12 ? 4 : 0;
}

/// The next register operand of \p I after \p Op: the second of the two
/// registers an instruction adds.
template <class InstT>
unsigned getFusedIndexOperand(const InstT &I, unsigned Op) {
  do
    ++Op;
  while (!I.getOperand(Op).isReg());
  return Op;
}

/// The facts the SiteFacts group states of one relocation's site. 9, 15, 17
/// and 18 are spelled in assembly only, which states them in what it writes
/// of the site.
enum SiteFact : uint64_t {
  /// At the loads, adrp and fused markers of an import pointer of a constant
  /// every image defines alike: the linker may bind them to the image's own.
  SiteFactValueOnly = 7,
  /// At a FUSED_INDEX: the record word the register holds, 0, 8 or 12, and
  /// SiteFactViaFirst where it is the first of the two added; and at one of
  /// 12, SiteFactGuardTest where the instruction tests the guard.
  SiteFactIndex = 8,
  /// Before a fused access of a record word: only fused indexes read its
  /// register (FUSED_WORD).
  SiteFactIndexedRead = 9,
  /// At a FUSED_INDEX adding a record word to the base a chain selected: bits
  /// 0-4 the register the base was formed from, which holds the thread
  /// pointer but for the select, and above them the SiteForms entry of the
  /// instruction with it in the place of the other (getThreadPointerSite).
  SiteFactThreadPointer = 14,
  /// At a fused access that only reads such a constant through a load that
  /// stays: the linker may bind it alone to the image's own.
  SiteFactValueOnlyAccess = 12,
  /// Before the add of a part of a thread-local's offset: only the next
  /// instruction reads what it writes (_FOLD).
  SiteFactOnlyNextReads = 15,
  /// The SiteForms entry the linker writes for the site where its number
  /// names none: the form of an absolute address where the instruction cannot
  /// hold it (ADDR32_REG, ADDR32_PUSH, ADDR32_INSN and ADDR64_MOFFS; an
  /// ADDR64_REG's load form E and lea form E + 1; an ARM64 adr, adrp or
  /// LDR_LITERAL, whose target is what its literal holds), or a fused
  /// marker's form past the number's 510th.
  SiteFactForm = 16,
  /// Before an AMD64 instruction: what no path from it reads before writing,
  /// the general registers of encodings 0-15 by bit and the flags by bit 16.
  /// It states the flags dead in a site's type, a form through a free
  /// register (SiteFactForm), and the wide form of a loop or jrcxz.
  SiteFactDead = 17,
  /// Before a jmp or b, or an AMD64 jmp through a pointer: the conditional
  /// jump directly before it jumps over it to what follows it, so that the
  /// two are one jump of the opposite condition (JumpOver).
  SiteFactJumpOver = 18,
  /// At a site whose type lets the linker resize it: it keeps its bytes,
  /// since its function's unwind codes count it as the instructions it is.
  SiteFactKeepsSize = 19,
};
/// SiteFactGuardTest: on AMD64 the instruction compares the guard's byte with
/// zero for the je or jne directly after it alone; on ARM64 it loads the byte
/// for the cbz or cbnz directly after it alone.
enum : uint64_t { SiteFactViaFirst = 16, SiteFactGuardTest = 32 };
/// What a step of a record chain reads (getTlsStep), numbered past the
/// record's words as SiteFactIndex numbers them: what the chain derived.
enum : uint64_t {
  SiteFactIndexPlace = 1,
  SiteFactIndexBase = 2,
  SiteFactIndexWide = 3,
  SiteFactIndexForm = 5,
};

/// A name of a KCFI type that the linker defines for a call's check:
/// __llvm_kcfi_[local_]<form>[tp_]<id>, the form one of the thunks by the
/// calls that reach them, or the type's extent; None for any other name.
struct KCFITypeName {
  enum Kind : uint8_t { None, Dispatch, DispatchVa, Check, VfnCheck, Extent };
  Kind Form = None;
  bool Local = false, TP = false;
  uint32_t Id = 0;
  LLVM_ABI std::string str() const;
  /// The bounds of an image's code range, which the thunks test.
  static constexpr char CodeStart[] = "__llvm_code_start",
                        CodeEnd[] = "__llvm_code_end";
};
LLVM_ABI KCFITypeName parseKCFITypeName(StringRef Name);

/// Whether the relocations of \p SectionName may take their functions'
/// addresses for Control Flow Guard: not unwind or debug data, nor a function
/// override's candidates, which only Windows' rewritten branches reach.
LLVM_ABI bool isGuardCFAddressTakingSection(StringRef SectionName);

/// Whether \p Type on \p Machine may take its function's address: i386's
/// REL32 and ARM64's branches only branch; an LLVM type's row says.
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

/// The KCFI type, under function type prefixes, of a function no pointer can
/// reach. No other type has it: one that hashes to it is one more.
enum : uint32_t { SealedTypeId = 0 };

/// Under function type prefixes a type is 31 bits. A prefix whose function has
/// an entry passed the thread pointer sets this bit, and holds the entry's
/// offset from the function in the word before its marker.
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
  /// Under export suppression, an export that is a valid call target only once
  /// the loader resolves it dynamically.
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

/// @comp.id of an object LLVM writes for Windows Itanium or NT-POSIX.
enum : uint32_t { LLVMCompId = 0x4C4C0000 };

/// .llvm_link_records: the magic, a version and flags, then groups of a kind,
/// a payload size and the payload, all ULEB128. A reader skips a group or a
/// fact of an unknown kind or tag unless it is critical.
static const char LinkRecordsMagic[] = {'L', 'L', 'R', 'C'};
enum : uint64_t { LinkRecordsVersion = 1, LinkRecordCritical = 1 };
/// The assembler checked the fused relocation types against the code.
enum : uint64_t { LinkRecordsFusedChecked = 8 };

enum LinkRecordKind : uint64_t {
  // In an object.
  LinkRecordSiteFacts = 0,
  LinkRecordSymbols = 1,
  LinkRecordSections = 2,
  LinkRecordContracts = 3,
  LinkRecordSpans = 5,
  LinkRecordSiteForms = 7,
  // In a member of an import library.
  LinkRecordImages = 4,
  LinkRecordOverrides = 6,
  LinkRecordImageCode = 8,
  LinkRecordScan = 10,
};

/// A Symbols group's facts: a symbol index, a tag, the operands' size and the
/// operands.
enum LinkFactTag : uint64_t {
  /// The function has a type prefix; the operand is its LinkFactPrefixWords.
  LinkFactTypePrefix = 0,
  /// A variable naming a vague entity, which the process's images share; the
  /// operand is its LinkFactInitKind.
  LinkFactInit = 2,
  /// A type_info object. Critical.
  LinkFactDescriptor = 3,
  /// A function naming a vague entity whose address is significant and taken
  /// other than as a callee, or weak_odr and not exported. Critical.
  LinkFactAddressSignificant = 5,
  /// A thread-local another image may reach through a record the linker
  /// writes; the operand is its initialized byte. Critical.
  LinkFactTlsRecord = 7,
  /// An overridable default (its slot; one more than the slot of the default
  /// it calls, or 0; 1 or 2 where that one takes the arguments without the
  /// second, the last or not, or 0; and, where it has a type prefix, the type
  /// ID that the prefix holds) or a replacement (no operand). Critical.
  LinkFactOverridable = 9,
  /// A weak definition without a slot, replaced by name. Critical.
  LinkFactOverridableByName = 11,
  /// A function whose calls reach what its resolver returns, through a cell
  /// that the image's fill writes: the resolver, and the body the cell holds
  /// until then, where it has one. Critical.
  LinkFactIFunc = 13,
  /// A function whose calls reach a body that Windows selects as it maps the
  /// image: the body that every processor runs, and the function-override
  /// diagram that selects among the others. Critical.
  LinkFactSelected = 15,
  /// A function the unit declares and takes the address of; the operand is
  /// the KCFI type of its calls.
  LinkFactTypeTaken = 4,
  /// KCFI types whose pointers may hold code without a prefix of ours, each
  /// a precise key and the type: where a declaration states them, once it
  /// names such code; where a definition does, once such code refers to it;
  /// and where the name of a type's extent does, after a first precise key,
  /// once that key's type is open, since a call through it hands them back.
  LinkFactTypeFlow = 6,
  /// On the name of a type's extent: the precise key of a type whose
  /// pointers the unit's code may take from code without a prefix of ours.
  LinkFactTypeOpen = 8,
};
enum : uint64_t { LinkFactMaxOverrideSlot = 31 };

/// An entity's visibility, least constraining first; Unique is GCC's unique
/// binding.
enum LinkImageVisibility : uint64_t {
  LinkImageUnique = 0,
  LinkImageDefault = 1,
  LinkImageProtected = 2,
  LinkImageHidden = 3,
};

/// The visibility of the entity whose merged symbols state \p Bits.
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

/// From the least a reader may assume of a variable to the most.
enum LinkFactInitKind : uint64_t {
  LinkFactConstantImmutable = 0,
  LinkFactConstantMutable = 1,
  LinkFactDynamicGuarded = 2,
  LinkFactDynamicUnordered = 3,
  LinkFactTLSDynamic = 4,
};

/// The words before a type prefix's marker: the type as a virtual call's
/// target, and the offset of the entry passed the thread pointer.
enum LinkFactPrefixWord : uint64_t {
  LinkFactVfnType = 1,
  LinkFactThreadPointerEntry = 2,
};

/// A Spans group's lists: the symbols of the fields' section and of the code
/// section, a count, and spans in field order, each SpanKind plus sixteen
/// times the distance from the previous field, then its operand where the
/// kind has one (hasSpanOperand). The field holds A - B, two points of the
/// code section, which the linker's resizing moves; the linker writes the
/// final distance. A code section that a list of its own fields names states
/// every such value and all its padding.
enum SpanKind : unsigned {
  /// On AMD64 a jump's 8-bit field ending its instruction at B, the operand
  /// its JUMP number; on ARM64 a bl's field, at B.
  SpanJump8 = 0,
  /// On AMD64 a 32-bit field of an instruction ending at B, with it or, for
  /// kinds 2, 3 and 5, 1, 2 or 4 bytes after. On ARM64, a field at B of an
  /// adr at 3 and a literal load at 5, and at 2 a PAuth_LR instruction's
  /// count of the instructions from A on to it.
  SpanRel32 = 1,
  /// On ARM64, the length of a packed unwind word, USPAN_PACKED's field; the
  /// operand is B's offset.
  SpanPacked = 1,
  SpanBack = 2,
  /// A jump's field: on AMD64 one of 32 bits ending its instruction at B, on
  /// ARM64 that of the instruction at B. The operand is its JUMP number.
  SpanJump32 = 4,
  /// From here on, a field of the type its machine has for the kind; the
  /// operand is B's offset.
  SpanData = 6,
  /// The last kind has a meaning in each sort of list. A code section's own
  /// list states its layout, of which no field relocated against it is part,
  /// and another section's list states fields elsewhere, of which no padding
  /// is part.
  ///
  /// SpanAddend32, in another section's list: a field relocated against the
  /// code section that holds none of its target's offset, an ARM64
  /// instruction's, which the SLEB128 operand is; the linker writes that
  /// point as it moves. Any other field relocated against the code section
  /// holds its target's offset, which the linker maps.
  SpanAddend32 = 15,
  /// SpanPad, in the code section's own list: padding that the linker redoes,
  /// at the offset where it begins. The operand is the log2 of its
  /// alignment, the longest no-operation it is made of, 0 for zeros, at bit
  /// 5, and from bit 9 its mode: the most bytes to skip, 0 for any; or, for a
  /// loop that a cache line keeps, bit 18 of the mode and the loop's size
  /// less one from its bit 13.
  SpanPad = 15,
};
/// Whether a span of \p Kind on \p Machine has an operand.
/// Whether a span of \p Kind on \p Machine is of a field of data, which holds
/// the distance from the point its operand states, rather than of an
/// instruction's.
constexpr bool isDataSpan(uint16_t Machine, unsigned Kind) {
  return Kind >= SpanData ||
         (Kind == SpanPacked && Machine != IMAGE_FILE_MACHINE_AMD64);
}
constexpr bool hasSpanOperand(uint16_t Machine, unsigned Kind) {
  return isDataSpan(Machine, Kind) || Kind == SpanJump32 ||
         (Kind == SpanJump8 && Machine == IMAGE_FILE_MACHINE_AMD64);
}

/// A SiteForms group: counted entries, each the code the linker writes in
/// place of a site's instructions, as the assembler encodes it: a count of
/// pieces, each a SiteFormPiece and its operand. A field's value is relative
/// to the end of the form, or absolute for SiteFormAbs32.
enum SiteFormPiece : uint64_t {
  SiteFormBytes = 0,       ///< A count and the bytes.
  SiteFormPCRel32 = 1,     ///< SLEB128 d: the site's target plus d.
  SiteFormWordPCRel32 = 2, ///< SLEB128 d: the linker's word of target + d.
  SiteFormAbs32 = 3,       ///< SLEB128 d: the site's absolute value plus d.
  SiteFormTail = 4,        ///< A count: the original's last bytes, copied.
  /// A relocation type of the machine, a count and the bytes: an instruction
  /// of a form of several, whose field, its last bytes, the type fixes
  /// against the linker's word of the target where the instruction is.
  SiteFormWordInsn = 5,
};

/// The symbol of the import library member holding a DLL's link records,
/// which nothing refers to, so no link loads it.
static const char LinkRecordsMemberSymbol[] = "__llvm_link_records$lib";

/// An Images group: counted layout shapes (names), then the images (a DLL and
/// those loaded with it), each a name, imports (twice an image's index, plus
/// one for a late load) and tagged fields.
enum LinkImageField : uint64_t {
  /// The kept vague entities: name, LinkImageEntityFlags, size, log2 of the
  /// alignment and a checksum or layout shape index. Critical.
  LinkImageKept = 1,
  /// The image is an executable, bound as the running one. Critical.
  LinkImageExecutable = 3,
  /// The acknowledged splits: entity names, or '@' and an image name.
  LinkImageAllowed = 4,
  /// The epoch digest that DLLs offering an entity and importing from the
  /// image import, by name after LinkOffersEpochPrefix.
  LinkImageEpoch = 6,
  /// The image exports a thread-local's record and its thread-locals lie at
  /// one place from each thread's pointer, so an importer may add a
  /// variable's place to it.
  LinkImageDirect = 8,
};
static const char LinkOffersEpochPrefix[] = "__llvm_offers$";

/// An entity's LinkImageVisibility in bits 0-1, a variable's LinkFactInitKind
/// in bits 2-4.
enum LinkImageEntityFlags : uint64_t {
  LinkImageEntityInitShift = 2,
  LinkImageEntityForeign = 0x20, ///< Derived by the linker, stated by none.
  LinkImageEntityFunction = 0x40,
  LinkImageEntityCheckSum = 0x80, ///< A constant read in an own copy.
  /// A replacement of an overridable default, exported after
  /// LinkOverrideOfferPrefix; the first offered, breadth first, wins.
  LinkImageEntityOverride = 0x100,
  /// Reached through a cell bound to the executable's offered instance.
  LinkImageEntityPreemptible = 0x200,
  LinkImageEntityIndirect = 0x400, ///< An offer of a word holding the address.
  LinkImageEntityImage = 0x800,    ///< An offer naming an image by file name.
  /// The baseline release exports no name of it, so an older image may keep
  /// its own instance.
  LinkImageEntityAddition = 0x1000,
  /// A type_info object with the non-unique bit, sized as its name blob.
  LinkImageEntityDescriptor = 0x2000,
  /// What two copies agree on besides size and alignment.
  LinkImageEntityShape = LinkImageEntityFunction |
                         2 << LinkImageEntityInitShift |
                         LinkImageEntityDescriptor,
};

/// An image's offer table, at the RVA in the DOS header's word at
/// OfferTableHeaderWord: magic, log2 of the buckets, the entry count, flags;
/// 24-byte entries in key order (key, name RVA, instance RVA, 32-bit size,
/// 16-bit flags, 8-bit log2 alignment, a zero byte); each bucket's first entry
/// as 32 bits; the names held nowhere else. Keys are unique.
enum : uint32_t { OfferTableMagic = 0x4F7A1D2B, OfferTableHeaderWord = 0x38 };
enum OfferTableFlags : uint32_t { OfferTableDescriptors = 1 };

static const char LinkOverrideOfferPrefix[] = "__ovr_offer$";
/// An overridable default's entry for its own image: past its check where its
/// word holds it, else through the word.
static const char LinkOverrideOwnPrefix[] = "__ovr_own$";
/// A DLL's second import of an address-taken default, for its calls.
static const char LinkOverrideCallPrefix[] = "__ovr_call$";
/// An overridable default's body past its check, hidden: what the calls of
/// an image in which nothing replaces the default run.
static const char LinkOverrideBodyPrefix[] = "__ovr_body$";

/// An Overrides group: the defining images' type prefix key, then the
/// defaults with slots in slot order (name, slot, one more than the called
/// default's slot or 0, flags: 1 or 2 as LinkFactOverridable says, 4 then the
/// 32-bit type ID).
///
/// The override table, in the executable's header page: slots of two 32-bit
/// words (OverrideTableSlotTag xor the index, the replacement's RVA or 0),
/// eight at OverrideTableOffset, then the header (magic, format and slot
/// count as 16 bits, the anchor's RVA, 12 zero bytes), then the rest. The
/// anchor section __ovr_anchor repeats magic, format and count, then the
/// mask of replaced slots, the offer table's RVA, the by-name count, a zero
/// word and each slot's replacement address or null.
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

/// Whether a definition named \p Name in its own COMDAT may be a vague
/// entity: not a Microsoft or dot name, a vtable, VTT, construction vtable or
/// type name, which each image keeps, nor a guard or thread-local wrapper or
/// initializer, which follow their variables.
LLVM_ABI bool isVagueEntityName(StringRef Name);

/// Writes the header of link records: the magic, the version and Flags.
LLVM_ABI void encodeLinkRecordsHeader(raw_ostream &OS, uint64_t Flags);

/// Writes a group of link records, its kind, the size of its payload and the
/// payload, and empties the payload for the next group.
LLVM_ABI void encodeLinkRecordGroup(raw_ostream &OS, uint64_t Kind,
                                    SmallVectorImpl<char> &Payload);

/// Writes a link fact of numeric operands, a symbol being its index.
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
