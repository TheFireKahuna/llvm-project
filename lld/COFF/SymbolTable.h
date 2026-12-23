//===- SymbolTable.h --------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_SYMBOL_TABLE_H
#define LLD_COFF_SYMBOL_TABLE_H

#include "InputFiles.h"
#include "LTO.h"
#include "llvm/ADT/CachedHashString.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseMapInfo.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/Sequence.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Support/raw_ostream.h"
#include <deque>

namespace llvm {
struct LTOCodeGenerator;
}

namespace lld::coff {

class Chunk;
class CommonChunk;
class COFFLinkerContext;
class Defined;
class DefinedAbsolute;
class DefinedLocalImport;
class DefinedRegular;
class ImportThunkChunk;
class LazyArchive;
class SameAddressThunkARM64EC;
class SectionChunk;
class Symbol;

// This data structure is instantiated for each -wrap option.
struct WrappedSymbol {
  Symbol *sym;
  // __real_X and __imp___real_X, once something refers to them.
  Symbol *real;
  Symbol *realImp;
  Symbol *wrap;
  // X as the option names it.
  StringRef name;
  // Whether an object's .drectve asked for the wrap, which then yields to a
  // definition of X among the inputs.
  bool fromDirective;
};

struct UndefinedDiag;

// SymbolTable is a bucket of all known symbols, including defined,
// undefined, or lazy symbols (the last one is symbols in archive
// files whose archive members are not yet loaded).
//
// We put all symbols of all files to a SymbolTable, and the
// SymbolTable selects the "best" symbols if there are name
// conflicts. For example, obviously, a defined symbol is better than
// an undefined symbol. Or, if there's a conflict between a lazy and a
// undefined, it'll read an archive member to read a real definition
// to replace the lazy symbol. The logic is implemented in the
// add*() functions, which are called by input files as they are parsed.
// There is one add* function per symbol type.
class SymbolTable {
public:
  SymbolTable(COFFLinkerContext &c,
              llvm::COFF::MachineTypes machine = IMAGE_FILE_MACHINE_UNKNOWN)
      : ctx(c), machine(machine) {}

  // Emit errors for symbols that cannot be resolved.
  void reportUnresolvable();

  // Try to resolve any undefined symbols and update the symbol table
  // accordingly, then print an error message for any remaining undefined
  // symbols and warn about imported local symbols.
  void resolveRemainingUndefines(std::vector<Undefined *> &aliases);

  // Try to resolve undefined symbols with alternate names.
  void resolveAlternateNames();

  // Defines the referenced, undefined __start_X and __stop_X of each run of
  // sections named X or X$*, where X is a C identifier, and _etext, _edata and
  // _end, unprefixed too. The writer places them once the layout is known.
  void addStartStopSymbols();

  // Load lazy objects that are needed for MinGW automatic import and for
  // doing stdcall fixups, and the partners of a typed object's references to
  // X and __imp_X. Returns whether any was loaded.
  bool loadMinGWSymbols();
  bool handleMinGWAutomaticImport(Symbol *sym, StringRef name);

  // Returns a symbol for a given name. Returns a nullptr if not found.
  Symbol *find(StringRef name);
  Symbol *findUnderscore(StringRef name);
  // The import's entry that name names, read from its import library where
  // nothing has referred to it yet; why says what needs it.
  // The import whose pointer is name, loaded for why. Of the DLL dll where
  // one is given: an import that resolution bound to another DLL gives way,
  // and the DLL's is the member of its own library, or else one the link
  // makes, of code where code is, exported as `as` where that is given.
  // Without a DLL, the member that a lazy symbol of the name offers.
  DefinedImportData *findImport(const Twine &name, const Twine &why,
                                StringRef dll = "", bool code = false,
                                StringRef as = "");
  // The link's own pointer under name, found or made, holding holds; and
  // with a kind, a cell whose word of that llvm::COFF::FillWord kind the
  // image's fill writes from source, or with none from what it looks up for
  // the cell itself.
  DefinedLocalImport *addLocalImport(const Twine &name, Defined *holds,
                                     int kind = -1, Symbol *source = nullptr);
  // Returns the symbols whose names match, in the order they entered the table.
  std::vector<Symbol *> findAll(llvm::function_ref<bool(StringRef)> match);

  void addUndefinedGlob(StringRef arg);

  // Occasionally we have to resolve an undefined symbol to its
  // mangled symbol. This function tries to find a mangled name
  // for U from the symbol table, and if found, set the symbol as
  // a weak alias for U.
  Symbol *findMangle(StringRef name);
  StringRef mangleMaybe(Symbol *s);

  // Symbol names are mangled by prepending "_" on x86.
  StringRef mangle(StringRef sym);

  // Windows specific -- "main" is not the only main function in Windows.
  // You can choose one from these four -- {w,}{WinMain,main}.
  // There are four different entry point functions for them,
  // {w,}{WinMain,main}CRTStartup, respectively. The linker needs to
  // choose the right one depending on which "main" function is defined.
  // This function looks up the symbol table and resolve corresponding
  // entry point name.
  StringRef findDefaultEntry();
  WindowsSubsystem inferSubsystem();

  // Build a set of COFF objects representing the combined contents of
  // BitcodeFiles and add them to the symbol table. Called after all files are
  // added and before the writer writes results to a file.
  void compileBitcodeFiles();

  void waitForLTOCleanup();

  // Creates an Undefined symbol and marks it as live.
  Symbol *addGCRoot(StringRef sym, bool aliasEC = false);

  // Creates an Undefined symbol for a given name.
  Symbol *addUndefined(StringRef name);

  Symbol *addSynthetic(StringRef n, Chunk *c);
  Symbol *addAbsolute(StringRef n, uint64_t va);

  Symbol *addUndefined(StringRef name, InputFile *f, bool overrideLazy);
  void addStrongReference(Symbol *s);
  void warnWeakDefinition(Symbol *s, InputFile *lazy, InputFile *weak);
  void addLazyArchive(ArchiveFile *f, const Archive::Symbol &sym);
  void addLazyObject(InputFile *f, StringRef n);
  void addLazyDLLSymbol(DLLFile *f, DLLFile::Symbol *sym, StringRef n);
  Symbol *addAbsolute(StringRef n, COFFSymbolRef s);
  Symbol *addRegular(InputFile *f, StringRef n,
                     const llvm::object::coff_symbol_generic *s = nullptr,
                     SectionChunk *c = nullptr, uint32_t sectionOffset = 0,
                     bool isWeak = false);
  std::pair<DefinedRegular *, bool>
  addComdat(InputFile *f, StringRef n,
            const llvm::object::coff_symbol_generic *s = nullptr);
  Symbol *addCommon(InputFile *f, StringRef n, uint64_t size,
                    const llvm::object::coff_symbol_generic *s = nullptr,
                    CommonChunk *c = nullptr);
  DefinedImportData *addImportData(StringRef n, ImportFile *f,
                                   Chunk *&location);
  Defined *addImportThunk(StringRef name, DefinedImportData *s,
                          ImportThunkChunk *chunk);
  void addLibcall(StringRef name);
  void addEntryThunk(Symbol *from, Symbol *to);
  void addExitThunk(Symbol *from, Symbol *to);
  void initializeECThunks();
  void initializeSameAddressThunks();

  void reportDuplicate(Symbol *existing, InputFile *newFile,
                       SectionChunk *newSc = nullptr,
                       uint32_t newSectionOffset = 0);

  COFFLinkerContext &ctx;
  llvm::COFF::MachineTypes machine;

  bool isEC() const { return machine == ARM64EC; }

  // An entry point symbol.
  Symbol *entry = nullptr;

  // A list of chunks which to be added to .rdata.
  std::vector<Chunk *> localImportChunks;

  // What the link knows of its symbols beyond their classes, by symbol, in
  // the order it learned of them, as lld/ELF's SymbolAux holds it.
  llvm::MapVector<Symbol *, SymbolAux, llvm::DenseMap<Symbol *, unsigned>,
                  std::deque<std::pair<Symbol *, SymbolAux>>>
      symAux;
  // sym's record, or an empty one where the link knows nothing more of sym.
  const SymbolAux &getAux(Symbol *sym) const;

  // The overridable defaults that have a slot in the override table, with
  // the key of their type prefixes: those an object defines, whose entities
  // hold their slots, and those that an import library's link records state
  // of its DLL and the images loaded with it.
  llvm::object::COFFLinkOverrides overrides;
  // Enters d, which from states with a type prefix of key, or of the image's
  // own key where key is empty, as the default of slot. A name has one slot,
  // one forwarding and one type prefix, a slot has one name, and the
  // prefixes are of one key.
  void addOverrideDefault(unsigned slot,
                          const llvm::object::COFFLinkOverrides::Default &d,
                          StringRef key, const Twine &from);
  // The slot of the overridable default named name, or -1.
  int findOverrideSlot(StringRef name) const;

  // Defines var's record, var's name followed by $tls, for the fact of file
  // that states it, with the guard that an object names. Returns the
  // record's symbol, or null where another definition has its name.
  Symbol *addTlsRecord(Symbol *var, Symbol *guard, InputFile *file);
  // The names that few facts are stated of, as the link learns of them: the
  // records of thread-local variables, the definitions that replace an
  // overridable default, and the functions whose calls reach a body that a
  // resolver returns or that Windows selects; and whether any definition is
  // an overridable default that is replaced by name.
  std::vector<Symbol *> replacements, indirect;
  // The member, as "archive(member)", whose TLS directory the image takes
  // because its object states the owned thread-local model.
  StringRef tlsDirectory;
  // The thread-locals that /export:X,THREAD_DATA exports by their offset.
  std::vector<Symbol *> threadData;
  // The records of thread-locals, each with the object that states it.
  std::vector<std::pair<Symbol *, InputFile *>> tlsRecords;
  // Each later copy of a thread-local's COMDAT, with the one that leads it,
  // whose models compare once every object states its own.
  std::vector<std::pair<DefinedRegular *, InputFile *>> tlsCopies;
  // Each native copy of an exact-match COMDAT whose leader is bitcode, with
  // the leader and its bytes, which LTO's object must define the same.
  std::vector<std::tuple<Symbol *, ObjFile *, ArrayRef<uint8_t>>>
      exactMatchCopies;
  bool byName = false;

  // A list of EC EXP+ symbols.
  std::vector<Symbol *> expSymbols;

  std::vector<SameAddressThunkARM64EC *> sameAddressThunks;

  // The runs of sections that addStartStopSymbols bounds, and the _etext,
  // _edata and _end it defines, a weak one as its zero default.
  struct SectionRun {
    StringRef name;
    Symbol *start = nullptr;
    Symbol *stop = nullptr;
    std::vector<SectionChunk *> chunks;
  };
  std::vector<SectionRun> sectionRuns;
  std::vector<Symbol *> boundarySymbols;

  // A list of DLL exports.
  std::vector<Export> exports;
  // Exports that repeat another's name through EXPORTAS: one entry of the
  // export table, both symbols in the import library.
  std::vector<Export> exportAsAliases;
  // Definitions whose names may state an export, until addNamedExports reads
  // them, and each default version f@@V with f, until f is seen to have a
  // definition of its own.
  std::vector<Symbol *> namedExports;
  std::vector<std::pair<StringRef, DefinedRegular *>> defaultVersions;
  llvm::DenseSet<StringRef> directivesExports;
  bool hadExplicitExports;

  Chunk *edataStart = nullptr;
  Chunk *edataEnd = nullptr;

  Symbol *delayLoadHelper = nullptr;
  // What binds a delay-loaded DLL's functions for a site that needs the
  // address of one before any call has loaded the DLL.
  Symbol *delayResolve = nullptr;
  // The runtime's entry that writes the words only the image can compute as
  // it starts, and then runs the entry the image was linked with.
  Symbol *fill = nullptr;
  Chunk *tailMergeUnwindInfoChunk = nullptr;

  // A list of wrapped symbols.
  std::vector<WrappedSymbol> wrapped;
  // The names /wrap in .drectve sections asks for. Once the wrapped symbols
  // are created, a directive also wraps at once.
  std::vector<StringRef> directiveWraps;
  bool wrapsAdded = false;

  // Used for /alternatename.
  std::map<StringRef, StringRef> alternateNames;

  // Used for /aligncomm.
  std::map<std::string, int> alignComm;

  void fixupExports();
  // Exports what the names of the definitions added since the last call
  // state: a version f@V or f@@V, and an address X$so<K> or X$ap<K> inside an
  // X that an option or a module-definition file exports.
  void addNamedExports();
  // Makes an export of a name whose address another DLL provides a forwarder
  // to that DLL's export.
  void forwardImportedExports();
  void assignExportOrdinals();
  void parseModuleDefs(StringRef path);
  void parseAlternateName(StringRef);
  void parseAligncomm(StringRef);

  // The symbols in the table when the walk begins, in the order they entered
  // it; the walk may enter more. An archive's symbol enters only once its name
  // is looked up, so findAll is the walk that finds lazy symbols by name.
  auto getSymbols() {
    return llvm::map_range(llvm::seq(size_t(0), symVector.size()),
                           [this](size_t i) { return symVector[i]; });
  }
  template <typename T> void forEachSymbol(T callback) {
    for (Symbol *sym : getSymbols())
      callback(sym);
  }

  std::vector<BitcodeFile *> bitcodeFileInstances;

  DefinedRegular *loadConfigSym = nullptr;
  uint32_t loadConfigSize = 0;
  void initializeLoadConfig();

  std::string printSymbol(Symbol *sym) const;

  /// Given a name without "__imp_" prefix, returns a defined symbol
  /// with the "__imp_" prefix, if it exists.
  Defined *impSymbol(StringRef name);

private:
  /// Inserts symbol if not already present.
  std::pair<Symbol *, bool> insert(StringRef name);
  /// Same as insert(Name), but also sets isUsedInRegularObj.
  std::pair<Symbol *, bool> insert(StringRef name, InputFile *f);

  bool findUnderscoreMangle(StringRef sym);
  bool loadsLazy(Symbol *s, InputFile *f);

  // Each name's index in symVector, as in lld/ELF.
  llvm::DenseMap<llvm::CachedHashStringRef, int> symMap;
  SmallVector<Symbol *, 0> symVector;
  // The archive symbols whose names the table lacks, the first of each name.
  // An archive read once the machine is known enters a lazy symbol only when
  // its name is looked up or inserted: most of an import library's are never
  // referenced.
  llvm::DenseMap<llvm::CachedHashStringRef,
                 std::pair<ArchiveFile *, Archive::Symbol>>
      archiveSymbols;
  // The lazy objects that a weak external kept out, by the names they define.
  llvm::DenseMap<llvm::CachedHashStringRef, InputFile *> lazyObjects;
  std::unique_ptr<BitcodeCompiler> lto;
  std::vector<std::pair<Symbol *, Symbol *>> entryThunks;
  llvm::DenseMap<Symbol *, Symbol *> exitThunks;

  void
  reportProblemSymbols(const llvm::SmallPtrSetImpl<Symbol *> &undefs,
                       const llvm::DenseMap<Symbol *, Symbol *> *localImports,
                       bool needBitcodeFiles);
  void reportUndefinedSymbol(const UndefinedDiag &undefDiag);
};

std::vector<std::string> getSymbolLocations(ObjFile *file, uint32_t symIndex);

StringRef ltrim1(StringRef s, const char *chars);

} // namespace lld::coff

#endif
