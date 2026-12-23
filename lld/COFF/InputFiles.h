//===- InputFiles.h ---------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_INPUT_FILES_H
#define LLD_COFF_INPUT_FILES_H

#include "Config.h"
#include "Target.h"
#include "lld/Common/LLVM.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/BinaryFormat/Magic.h"
#include "llvm/Object/Archive.h"
#include "llvm/Object/COFF.h"
#include "llvm/Support/StringSaver.h"
#include <deque>
#include <memory>
#include <set>
#include <vector>

namespace llvm {
struct DILineInfo;
namespace pdb {
class DbiModuleDescriptorBuilder;
class NativeSession;
}
namespace lto {
class InputFile;
}
}

namespace lld {
class DWARFCache;

namespace coff {
class COFFLinkerContext;

const COFFSyncStream &operator<<(const COFFSyncStream &, const InputFile *);

using llvm::COFF::IMAGE_FILE_MACHINE_UNKNOWN;
using llvm::COFF::MachineTypes;
using llvm::object::Archive;
using llvm::object::COFFObjectFile;
using llvm::object::COFFSymbolRef;
using llvm::object::coff_import_header;
using llvm::object::coff_section;

class Chunk;
class Defined;
class DefinedImportData;
class DefinedImportThunk;
class DefinedRegular;
class ImportThunkChunk;
class ImportThunkChunkARM64EC;
class SectionChunk;
class Symbol;
class SymbolTable;
class Undefined;
class TpiSource;

// The root class of input files.
class InputFile {
public:
  enum Kind {
    ArchiveKind,
    ObjectKind,
    PDBKind,
    ImportKind,
    BitcodeKind,
    DLLKind
  };
  Kind kind() const { return fileKind; }
  virtual ~InputFile() {}

  // Returns the filename.
  StringRef getName() const { return mb.getBufferIdentifier(); }

  // Reads a file (the constructor doesn't do that).
  virtual void parse() = 0;

  // Returns the CPU type this file was compiled to.
  virtual MachineTypes getMachineType() const {
    return IMAGE_FILE_MACHINE_UNKNOWN;
  }

  MemoryBufferRef mb;

  // An archive file name if this file is created from an archive.
  StringRef parentName;

  // Returns .drectve section contents if exist.
  StringRef getDirectives() { return directives; }

  SymbolTable &symtab;

  // Whether the file is typed: its relocation types state what each
  // instruction and word is, and its records the facts of its symbols, as
  // LLVM writes an object for Windows Itanium or NT-POSIX. What any other
  // object holds is classified from what its producer left in it.
  bool typed = false;

  // Whether the file's _TLS_MODEL key states the owned thread-local model:
  // its thread-locals are the image's template, not the loader's.
  bool tlsModel = false;
  // Whether the file holds a TLS callback, which the loader runs as each
  // thread starts and ends.
  bool callbacks = false;
  // Whether a function of the file states a type prefix. Code and data of a
  // file with none are another producer's to the image's type checks.
  bool prefixed = false;

protected:
  InputFile(SymbolTable &s, Kind k, MemoryBufferRef m, bool lazy = false)
      : mb(m), symtab(s), fileKind(k), lazy(lazy) {}

  // Enters into the symbol table the facts that a Symbols group or bitcode
  // states of symbols, which it names by index, up to the first that is not
  // valid.
  llvm::Error readLinkFacts(StringRef facts, ArrayRef<Symbol *> symbols);

  // Marks the file typed, and with it the image, whose objects of other
  // producers then take part in vague linkage.
  void setTyped();

  StringRef directives;

private:
  const Kind fileKind;

public:
  // True if this is a lazy ObjFile or BitcodeFile.
  bool lazy = false;
};

// .lib or .a file.
class ArchiveFile : public InputFile {
public:
  explicit ArchiveFile(COFFLinkerContext &ctx, MemoryBufferRef mb,
                       std::unique_ptr<Archive> &f);
  static bool classof(const InputFile *f) { return f->kind() == ArchiveKind; }
  void parse() override;

  // Enqueues an archive member load for the given symbol. If we've already
  // enqueued a load for the same archive member, this function does nothing,
  // which ensures that we don't load the same member more than once.
  void addMember(const Archive::Symbol &sym);
  // Keeps the member that offers sym out of the link.
  void dropMember(const Archive::Symbol &sym);
  // Adds every member not enqueued or added yet, lazily if lazy.
  void addAllMembers(bool lazy);
  // Adds at once the member that defines name, where the archive has one not
  // added yet; returns whether it did.
  bool load(StringRef name);

private:
  std::unique_ptr<Archive> file;
  llvm::DenseSet<uint64_t> seen;
};

// .obj or .o file. This may be a member of an archive file.
class ObjFile : public InputFile {
public:
  static ObjFile *create(COFFLinkerContext &ctx, COFFObjectFile *coffObj,
                         bool lazy = false);
  static ObjFile *create(COFFLinkerContext &ctx, MemoryBufferRef mb,
                         bool lazy = false) {
    return ObjFile::create(ctx, ObjFile::createCOFFObject(ctx, mb).release(),
                           lazy);
  }
  explicit ObjFile(SymbolTable &symtab, COFFObjectFile *coffObj, bool lazy);

  static std::unique_ptr<COFFObjectFile>
  createCOFFObject(COFFLinkerContext &ctx, MemoryBufferRef mb);

  static bool classof(const InputFile *f) { return f->kind() == ObjectKind; }
  void parse() override;
  void parseLazy();
  MachineTypes getMachineType() const override;
  ArrayRef<Chunk *> getChunks() { return chunks; }
  ArrayRef<SectionChunk *> getDebugChunks() { return debugChunks; }
  ArrayRef<SectionChunk *> getSXDataChunks() { return sxDataChunks; }
  ArrayRef<SectionChunk *> getGuardFidChunks() { return guardFidChunks; }
  ArrayRef<SectionChunk *> getGuardIATChunks() { return guardIATChunks; }
  ArrayRef<SectionChunk *> getGuardLJmpChunks() { return guardLJmpChunks; }
  ArrayRef<SectionChunk *> getGuardEHContChunks() { return guardEHContChunks; }
  ArrayRef<Symbol *> getSymbols() { return symbols; }

  MutableArrayRef<Symbol *> getMutableSymbols() { return symbols; }

  ArrayRef<uint8_t> getDebugSection(StringRef secName);

  // Returns a Symbol object for the symbolIndex'th symbol in the
  // underlying object file.
  Symbol *getSymbol(uint32_t symbolIndex) {
    return symbols[symbolIndex];
  }

  // Returns the underlying COFF file.
  COFFObjectFile *getCOFFObj() { return coffObj.get(); }

  // Add a symbol for a range extension thunk. Return the new symbol table
  // index. This index can be used to modify a relocation.
  uint32_t addRangeThunkSymbol(Symbol *thunk) {
    symbols.push_back(thunk);
    return symbols.size() - 1;
  }

  void includeResourceChunks();

  bool isResourceObjFile() const { return !resourceChunks.empty(); }

  // Flags in the absolute @feat.00 symbol if it is present. These usually
  // indicate if an object was compiled with certain security features enabled
  // like stack guard, safeseh, /guard:cf, or other things.
  uint32_t feat00Flags = 0;

  // True if this object file is compatible with SEH.  COFF-specific and
  // x86-only. COFF spec 5.10.1. The .sxdata section.
  bool hasSafeSEH() { return feat00Flags & 0x1; }

  // True if this file was compiled with /guard:cf.
  bool hasGuardCF() { return feat00Flags & 0x800; }

  // True if this file was compiled with /guard:ehcont.
  bool hasGuardEHCont() { return feat00Flags & 0x4000; }

  // Pointer to the PDB module descriptor builder. Various debug info records
  // will reference object files by "module index", which is here. Things like
  // source files and section contributions are also recorded here. Will be null
  // if we are not producing a PDB.
  llvm::pdb::DbiModuleDescriptorBuilder *moduleDBI = nullptr;

  const coff_section *addrsigSec = nullptr;
  // The symbols that the address-significance table lists, and those that
  // the guard tables in sections list by their indices.
  SmallVector<Symbol *, 0> getAddrsigSymbols();
  SmallVector<Symbol *, 0> getListedSymbols(ArrayRef<SectionChunk *> lists);

  const coff_section *callgraphSec = nullptr;

  // The section that holds the object's link records.
  const coff_section *linkRecordsSec = nullptr;

  // The value of the llvm::COFF::SiteFact fact that the object's link
  // records state of the site of relocation reloc of sc, if they state it:
  // the first such, or the one after which others.
  std::optional<uint64_t> getSiteFact(const SectionChunk &sc, uint32_t reloc,
                                      uint32_t fact, unsigned which = 0) const;

  // The form that the object states for the site of relocation reloc of sc,
  // and null where it states none. A site that holds an absolute address
  // states the form that reads the word holding the address and then, where
  // it has one, the form that reaches the address itself, which direct asks
  // for.
  const SiteForm *getSiteForm(const SectionChunk &sc, uint32_t reloc,
                              bool direct) const;

  // The number of the section whose symbol has the index, or with any of the
  // section the symbol lies in, or 0 where the file has no such section.
  uint32_t getSectionNumber(uint64_t index, bool any = false) const;

  // The chunk of the section whose symbol has the index, or with any of the
  // section the symbol lies in, where the link has one.
  SectionChunk *getSectionChunk(uint64_t index, bool any = false) const;

  // The facts of the sites of relocations that the link records state, by
  // section number and relocation index, and the lists of spans that they
  // state, in the order of the sections that hold their fields. Each
  // section's SectionAux holds its own of these.
  std::vector<RelocFact> siteFacts;
  std::vector<SpanList> spanLists;
  // What the link knows of the object's sections beyond their headers, each
  // at the index its section holds. One is added only while no other thread
  // reads the object's.
  std::deque<SectionAux> sectionAux;
  // The forms that the link records state, which a site names by index.
  std::vector<SiteForm> siteForms;

  // Enters the vague entities of an object of another producer, which states
  // no facts: what its symbols show.
  void addForeignEntities();

  // Of an object of another producer in an image with typed objects, where
  // it lists them: the sites that take an address, each a section's number
  // and an offset; or every function whose address it takes.
  std::optional<llvm::DenseSet<std::pair<uint32_t, uint32_t>>> addressSites;
  std::optional<llvm::SmallPtrSet<Symbol *, 8>> addressTakes;
  const coff_section *unqRlcsSec = nullptr;
  uint32_t compId = 0;

  // When using Microsoft precompiled headers, this is the PCH's key.
  // The same key is used by both the precompiled object, and objects using the
  // precompiled object. Any difference indicates out-of-date objects.
  std::optional<uint32_t> pchSignature;

  // Whether this file was compiled with /hotpatch.
  bool hotPatchable = false;

  // Whether the object was already merged into the final PDB.
  bool mergedIntoPDB = false;

  // If the OBJ has a .debug$T stream, this tells how it will be handled.
  TpiSource *debugTypesObj = nullptr;

  // The .debug$P or .debug$T section data if present. Empty otherwise.
  ArrayRef<uint8_t> debugTypes;

  std::optional<std::pair<StringRef, uint32_t>>
  getVariableLocation(StringRef var);

  std::optional<llvm::DILineInfo> getDILineInfo(uint32_t offset,
                                                uint32_t sectionIndex);

private:
  const coff_section* getSection(uint32_t i);
  const coff_section *getSection(COFFSymbolRef sym) {
    return getSection(sym.getSectionNumber());
  }

  void enqueuePdbFile(StringRef path, ObjFile *fromFile);

  void initializeChunks();
  void initializeSymbols();
  void initializeFlags();
  void initializeDependencies();
  void initializeECThunks();

  SectionChunk *readSection(uint32_t sectionNumber, StringRef leaderName);

  void readAssociativeDefinition(COFFSymbolRef coffSym, uint32_t parentSection);

  // Reads the object's link records, which name its symbols and sections by
  // index, group by group: the facts of its symbols, the forms, the sections
  // the link may resize, which the spans read, the spans, which add entries
  // to their sections' relocations, and the facts of the sites, which name
  // relocations among those entries.
  llvm::Error readLinkRecordGroups();
  llvm::Error readSiteForms(StringRef forms, uint16_t machine);
  llvm::Error readSections(StringRef sections);
  llvm::Error readSpans(StringRef spans, uint16_t machine);
  llvm::Error readSiteFacts(StringRef facts);

  // The facts that the link records state of the site of relocation reloc of
  // sc, in the order they state them.
  ArrayRef<RelocFact> getSiteFacts(const SectionChunk &sc,
                                   uint32_t reloc) const;

  void recordPrevailingSymbolForMingw(
      COFFSymbolRef coffSym,
      llvm::DenseMap<StringRef, uint32_t> &prevailingSectionMap);

  void maybeAssociateSEHForMingw(
      COFFSymbolRef sym,
      const llvm::DenseMap<StringRef, uint32_t> &prevailingSectionMap);

  // Given a new symbol Sym with comdat selection Selection, if the new
  // symbol is not (yet) Prevailing and the existing comdat leader set to
  // Leader, emits a diagnostic if the new symbol and its selection doesn't
  // match the existing symbol and its selection. If either old or new
  // symbol have selection IMAGE_COMDAT_SELECT_LARGEST, Sym might replace
  // the existing leader. In that case, Prevailing is set to true.
  void
  handleComdatSelection(COFFSymbolRef sym, llvm::COFF::COMDATType &selection,
                        bool &prevailing, DefinedRegular *leader,
                        const llvm::object::coff_aux_section_definition *def);

  std::optional<Symbol *>
  createDefined(COFFSymbolRef sym,
                std::vector<const llvm::object::coff_aux_section_definition *>
                    &comdatDefs,
                bool &prevailingComdat);
  Symbol *createRegular(COFFSymbolRef sym);
  Symbol *createUndefined(COFFSymbolRef sym, bool overrideLazy);

  std::unique_ptr<COFFObjectFile> coffObj;

  // List of all chunks defined by this file. This includes both section
  // chunks and non-section chunks for common symbols.
  std::vector<Chunk *> chunks;

  std::vector<SectionChunk *> resourceChunks;

  // CodeView debug info sections.
  std::vector<SectionChunk *> debugChunks;

  // Chunks containing symbol table indices of exception handlers. Only used for
  // 32-bit x86.
  std::vector<SectionChunk *> sxDataChunks;

  // Chunks containing symbol table indices of address taken symbols, address
  // taken IAT entries, longjmp and ehcont targets. These are not linked into
  // the final binary when /guard:cf is set.
  std::vector<SectionChunk *> guardFidChunks;
  std::vector<SectionChunk *> guardIATChunks;
  std::vector<SectionChunk *> guardLJmpChunks;
  std::vector<SectionChunk *> guardEHContChunks;

  std::vector<SectionChunk *> hybmpChunks;

  // This vector contains a list of all symbols defined or referenced by this
  // file. They are indexed such that you can get a Symbol by symbol
  // index. Nonexistent indices (which are occupied by auxiliary
  // symbols in the real symbol table) are filled with null pointers.
  std::vector<Symbol *> symbols;

  // This vector contains the same chunks as Chunks, but they are
  // indexed such that you can get a SectionChunk by section index.
  // Nonexistent section indices are filled with null pointers.
  // (Because section number is 1-based, the first slot is always a
  // null pointer.) This vector is only valid during initialization.
  std::vector<SectionChunk *> sparseChunks;

  DWARFCache *dwarf = nullptr;
};

// This is a PDB type server dependency, that is not a input file per se, but
// needs to be treated like one. Such files are discovered from the debug type
// stream.
class PDBInputFile : public InputFile {
public:
  explicit PDBInputFile(COFFLinkerContext &ctx, MemoryBufferRef m);
  ~PDBInputFile();
  static bool classof(const InputFile *f) { return f->kind() == PDBKind; }
  void parse() override;

  static PDBInputFile *findFromRecordPath(const COFFLinkerContext &ctx,
                                          StringRef path, ObjFile *fromFile);

  // Record possible errors while opening the PDB file
  std::optional<std::string> loadErrorStr;

  // This is the actual interface to the PDB (if it was opened successfully)
  std::unique_ptr<llvm::pdb::NativeSession> session;

  // If the PDB has a .debug$T stream, this tells how it will be handled.
  TpiSource *debugTypesObj = nullptr;
};

// The name that the C++ ABI forms for what goes with the variable named var:
// with the kind _ZGV its guard, and with _ZTH the function that initializes
// a thread-local one.
std::string getSpecialName(StringRef kind, StringRef var);

// What obj's symbol table states of its section of that number.
const llvm::object::coff_aux_section_definition *
findSectionDef(llvm::object::COFFObjectFile *obj, int32_t section);

// What the link records of an import library state: its DLL, the first, and
// each image loaded with it, the overridable defaults that they define, and
// the KCFI types that the DLL's code range holds, each with how many of its
// functions lie there.
struct LibraryRecords {
  std::vector<llvm::object::COFFLinkImage> images;
  llvm::object::COFFLinkOverrides overrides;
  std::vector<std::pair<uint32_t, uint32_t>> code;
};

// Reads into lib what the member mb of an import library, the one that holds
// its link records, states. Records with an error state nothing that the
// link may use.
llvm::Error readLinkRecords(MemoryBufferRef mb, LibraryRecords &lib);

// This type represents import library members that contain DLL names
// and symbols exported from the DLLs. See Microsoft PE/COFF spec. 7
// for details about the format.
class ImportFile : public InputFile {
public:
  explicit ImportFile(COFFLinkerContext &ctx, MemoryBufferRef m);

  static bool classof(const InputFile *f) { return f->kind() == ImportKind; }
  MachineTypes getMachineType() const override { return getMachineType(mb); }
  static MachineTypes getMachineType(MemoryBufferRef m);
  bool isSameImport(const ImportFile *other) const;
  bool isEC() const { return impECSym != nullptr; }
  // An import of name from dll as an import library's short member states
  // it, with exportAs the name it imports by where the name type says so.
  static ImportFile *create(COFFLinkerContext &ctx, MachineTypes machine,
                            StringRef name, StringRef dll,
                            llvm::COFF::ImportType type,
                            llvm::COFF::ImportNameType nameType,
                            StringRef exportAs = "", uint16_t hint = 0);
  // Whether the import's pointer imp yields to a definition in the link.
  bool yieldsToDefinition(Symbol *imp) const;
  ImportThunkChunk *makeImportThunk();

  DefinedImportData *impSym = nullptr;
  Defined *thunkSym = nullptr;
  ImportThunkChunkARM64EC *impchkThunk = nullptr;
  ImportFile *hybridFile = nullptr;
  std::string dllName;

private:
  void parse() override;

public:
  StringRef externalName;
  const coff_import_header *hdr;
  Chunk *location = nullptr;

  // Auxiliary IAT symbols and chunks on ARM64EC.
  DefinedImportData *impECSym = nullptr;
  Chunk *auxLocation = nullptr;
  Defined *auxThunkSym = nullptr;
  DefinedImportData *auxImpCopySym = nullptr;
  Chunk *auxCopyLocation = nullptr;

  // We want to eliminate dllimported symbols if no one actually refers to them.
  // These "Live" bits are used to keep track of which import library members
  // are actually in use.
  //
  // If the Live bit is turned off by MarkLive, Writer will ignore dllimported
  // symbols provided by this import library member.
  bool live;
  // Whether a live section refers to the import, which decides what the image
  // loads with it; where the relocation scan decides what the image holds,
  // that is set apart from Live, which the scan's demands then set.
  bool referenced;

  // The import's hint and name in the image, where it is imported by name.
  Chunk *hintName = nullptr;

  // Where the import's pointer lies in location, and whether that is a word
  // of data the loader binds in place: the import then has no entry in an
  // import address table.
  uint32_t offset = 0;
  bool inSlot = false;

  // Who writes the import's entry: the image's own fill, by name, the
  // loader at the DLL's first call, or the loader as the image loads.
  WordWriter getWriter() const;

  // The image that the import is of, where it names one.
  LoadedImage *image = nullptr;
  // What that image's library states that it keeps of the vague entity
  // name; null where it states none.
  const llvm::object::COFFLinkImage::Entity *getKept(StringRef name) const;

  // Where the image's own fill binds the import by name: whether what
  // provides it is the executable that loads this DLL, and whether only weak
  // references name it, so that it is null where its provider lacks it.
  bool isHost() const;
  bool weak = false;

  // Whether an object may take the function's address: its table of
  // address-significant symbols lists the import, or it has no such table.
  bool addressTaken = false;

  // Whether the function's address in this image is its DLL's own and not its
  // stub's, though the DLL loads only at its first call: a site that takes
  // the address first has the DLL loaded.
  bool ownAddress = false;
};

// Used for LTO.
class BitcodeFile : public InputFile {
public:
  explicit BitcodeFile(SymbolTable &symtab, MemoryBufferRef mb,
                       std::unique_ptr<llvm::lto::InputFile> &obj, bool lazy);
  ~BitcodeFile();

  static BitcodeFile *create(COFFLinkerContext &ctx, MemoryBufferRef mb,
                             StringRef archiveName, uint64_t offsetInArchive,
                             bool lazy);
  static bool classof(const InputFile *f) { return f->kind() == BitcodeKind; }
  ArrayRef<Symbol *> getSymbols() { return symbols; }
  MachineTypes getMachineType() const override {
    return getMachineType(obj.get());
  }
  static MachineTypes getMachineType(const llvm::lto::InputFile *obj);
  void parseLazy();
  std::unique_ptr<llvm::lto::InputFile> obj;

private:
  void parse() override;

  std::vector<Symbol *> symbols;
};

// .dll file. MinGW only.
class DLLFile : public InputFile {
public:
  explicit DLLFile(SymbolTable &symtab, std::unique_ptr<COFFObjectFile> &obj)
      : InputFile(symtab, DLLKind, obj->getMemoryBufferRef()) {
    coffObj.swap(obj);
  }
  static bool classof(const InputFile *f) { return f->kind() == DLLKind; }
  void parse() override;
  MachineTypes getMachineType() const override;

  struct Symbol {
    StringRef dllName;
    StringRef symbolName;
    llvm::COFF::ImportNameType nameType;
    llvm::COFF::ImportType importType;
  };

  void makeImport(Symbol *s);

private:
  std::unique_ptr<COFFObjectFile> coffObj;
  llvm::StringSet<> seen;
};

inline bool isBitcode(MemoryBufferRef mb) {
  return identify_magic(mb.getBuffer()) == llvm::file_magic::bitcode;
}

std::string replaceThinLTOSuffix(StringRef path, StringRef suffix,
                                 StringRef repl);
} // namespace coff

std::string toString(const coff::InputFile *file);
} // namespace lld

#endif
