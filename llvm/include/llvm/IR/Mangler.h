//===-- llvm/IR/Mangler.h - Self-contained name mangler ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Unified name mangler for various backends.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_IR_MANGLER_H
#define LLVM_IR_MANGLER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLFunctionalExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Compiler.h"

namespace llvm {

class ConstantInt;
class DataLayout;
class Function;
class GlobalObject;
class GlobalValue;
template <typename T> class SmallVectorImpl;
class Triple;
class Twine;
class raw_ostream;

// TODO: The weird assignment of HybridPatchableTargetSuffix below is a
// temporary workaround for a linker failure that is only hit when compiling
// llvm for arm64ec on windows. The description and context of the issue is at
// https://github.com/llvm/llvm-project/issues/143575.
// An upstream MSVC bug is filed at
// https://developercommunity.visualstudio.com/t/MSVC-Linker-Issue-When-Cross-
// Compiling-L/10920141.
constexpr char HybridPatchableTargetSuffixArr[] = "$hp_target";
constexpr std::string_view HybridPatchableTargetSuffix =
    HybridPatchableTargetSuffixArr;

class Mangler {
  /// We need to give global values the same name every time they are mangled.
  /// This keeps track of the number we give to anonymous ones.
  mutable DenseMap<const GlobalValue*, unsigned> AnonGlobalIDs;

public:
  /// Print the appropriate prefix and the specified global variable's name.
  /// If the global variable doesn't have a name, this fills in a unique name
  /// for the global.
  LLVM_ABI void getNameWithPrefix(raw_ostream &OS, const GlobalValue *GV,
                                  bool CannotUsePrivateLabel) const;
  LLVM_ABI void getNameWithPrefix(SmallVectorImpl<char> &OutName,
                                  const GlobalValue *GV,
                                  bool CannotUsePrivateLabel) const;

  /// Print the appropriate prefix and the specified name as the global variable
  /// name. GVName must not be empty.
  LLVM_ABI static void getNameWithPrefix(raw_ostream &OS, const Twine &GVName,
                                         const DataLayout &DL);
  LLVM_ABI static void getNameWithPrefix(SmallVectorImpl<char> &OutName,
                                         const Twine &GVName,
                                         const DataLayout &DL);
};

LLVM_ABI void emitLinkerFlagsForGlobalCOFF(raw_ostream &OS,
                                           const GlobalValue *GV,
                                           const Triple &TT, Mangler &Mangler);

/// Returns whether \p F, which is passed its thread pointer and whose symbol
/// says so, has its plain entry too, the symbol of its name alone that code
/// passing none reaches, which code generation makes: as a definition where
/// \p F is one, and as a weak external of its alternate's where \p F is one.
/// A local function has it only where code passing none reaches it.
LLVM_ABI bool hasThreadPointerPlainEntry(const Function &F);

/// Returns the marker of the type prefix that \p F is emitted with, or null
/// if it has none: the function-type-prefix flag of the module of a function
/// with !kcfi_type, which x86 emits type data for only under the kcfi flag.
LLVM_ABI const ConstantInt *getFunctionTypePrefixMarker(const GlobalObject &F);

/// Returns the set of COFF::LinkFactPrefixWord that the type prefix of \p F
/// holds before its marker. A plain entry that is a body of its own holds the
/// offset of the entry that is passed the thread pointer, its function, which
/// is returned in \p TPEntry.
LLVM_ABI unsigned getTypePrefixWords(const GlobalObject &F,
                                     const GlobalValue **TPEntry = nullptr);

/// Returns what the symbol of \p GV states beside its visibility in an object
/// for \p TT, and in bitcode's symbol table: the flags of a
/// COFF::SymbolVisibility that a definition alone states, which tell a link
/// whether an image exports it.
LLVM_ABI uint16_t getSymbolFlagsForGlobalCOFF(const GlobalValue *GV,
                                              const Triple &TT);

/// An operand of a link fact: a symbol or a number.
struct LinkFactOperand {
  const GlobalValue *Symbol = nullptr;
  uint64_t Number = 0;
  LinkFactOperand(uint64_t Number) : Number(Number) {}
  LinkFactOperand(const GlobalValue *Symbol) : Symbol(Symbol) {}
};

/// Whether \p GV, in an object for \p TT, is a default that a definition
/// elsewhere in the program replaces by name: a weak function definition of
/// default visibility that states no slot, as ELF keeps a weak definition
/// preemptible in its own shared object.
LLVM_ABI bool isOverridableByNameCOFF(const GlobalValue *GV, const Triple &TT);

/// Calls \p Fact with the tag, a COFF::LinkFactTag, and the operands of each
/// fact about \p GV that an object for \p TT states in its link records and
/// bitcode in its symbol table.
LLVM_ABI void emitLinkFactsForGlobalCOFF(
    const GlobalValue *GV, const Triple &TT,
    function_ref<void(uint64_t Tag, ArrayRef<LinkFactOperand> Operands)> Fact);

LLVM_ABI void emitLinkerFlagsForUsedCOFF(raw_ostream &OS, const GlobalValue *GV,
                                         const Triple &T, Mangler &M);

/// Returns the ARM64EC mangled function name unless the input is already
/// mangled.
LLVM_ABI std::optional<std::string>
getArm64ECMangledFunctionName(StringRef Name);

/// Returns the ARM64EC demangled function name, unless the input is not
/// mangled.
LLVM_ABI std::optional<std::string>
getArm64ECDemangledFunctionName(StringRef Name);

/// Check if an ARM64EC function name is mangled.
bool inline isArm64ECMangledFunctionName(StringRef Name) {
  return Name[0] == '#' || (Name[0] == '?' && Name.contains("@$$h"));
}

} // End llvm namespace

#endif
