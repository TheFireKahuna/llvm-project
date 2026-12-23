//===- COFFLinkerContext.h --------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_COFFLINKERCONTEXT_H
#define LLD_COFF_COFFLINKERCONTEXT_H

#include "Chunks.h"
#include "Config.h"
#include "DebugTypes.h"
#include "Driver.h"
#include "InputFiles.h"
#include "PDB.h"
#include "SymbolTable.h"
#include "Writer.h"
#include "lld/Common/CommonLinkerContext.h"
#include "lld/Common/Timer.h"
#include "llvm/ADT/DenseSet.h"
#include <deque>

namespace lld::coff {

class COFFLinkerContext : public CommonLinkerContext {
public:
  COFFLinkerContext();
  COFFLinkerContext(const COFFLinkerContext &) = delete;
  COFFLinkerContext &operator=(const COFFLinkerContext &) = delete;
  ~COFFLinkerContext() = default;

  LinkerDriver driver;
  SymbolTable symtab;
  COFFOptTable optTable;

  // A native ARM64 symbol table on ARM64X target.
  std::optional<SymbolTable> hybridSymtab;

  // Returns the appropriate symbol table for the specified machine type.
  SymbolTable &getSymtab(llvm::COFF::MachineTypes machine) {
    if (hybridSymtab && machine == ARM64)
      return *hybridSymtab;
    return symtab;
  }

  // Invoke the specified callback for each symbol table.
  void forEachSymtab(std::function<void(SymbolTable &symtab)> f) {
    // If present, process the native symbol table first.
    if (hybridSymtab)
      f(*hybridSymtab);
    f(symtab);
  }

  // Invoke the specified callback for each active symbol table,
  // skipping the native symbol table on pure ARM64EC targets.
  void forEachActiveSymtab(std::function<void(SymbolTable &symtab)> f) {
    if (symtab.ctx.config.machine == ARM64X)
      f(*hybridSymtab);
    f(symtab);
  }

  std::vector<ObjFile *> objFileInstances;
  std::map<std::string, PDBInputFile *> pdbInputFileInstances;
  std::vector<ImportFile *> importFileInstances;
  // SECTION-class symbols that name a section another object defines.
  std::vector<DefinedRegular *> sectionSymbols;

  // Whether the image holds a typed object, and so is one that the loader and
  // the image's own start-up bind as such objects' relocation types and
  // records say.
  bool typedImage = false;
  // The words of the image that hold an address, by who writes each. Once
  // sections are laid out, a writer whose words form runs has them in address
  // order.
  Words words[numWriters];
  // The chunks that hold such words, each with the writer of its first.
  llvm::DenseMap<const Chunk *, WordWriter> wordChunks;
  // The image's own thread-local template: its form, its size, and its
  // place from the thread pointer where the link knows that.
  TlsForm tlsForm = TlsForm::None;
  uint64_t tlsSize = 0;
  // Its sections, in the order the image has them.
  std::vector<SectionChunk *> tlsTemplate;
  // The loader's template: its first chunk and the first chunk of its last
  // group, link.exe's bound, or the end where the link defines _tls_end.
  Chunk *tlsLoader[2] = {};
  Symbol *tlsEnd = nullptr;
  // The groups of sites that share the page of what they reach.
  std::vector<PageGroup> pageGroups;
  std::optional<uint64_t> tlsPlace;
  // Whether the image holds a callback that the loader runs before any
  // entry.
  bool callbacks = false;
  // The objects, or with none the roots, told that the image defines what
  // they took for an import, each with the pointer they read.
  llvm::DenseSet<std::pair<const InputFile *, Symbol *>> localImportsReported;
  // The word that holds the image's place.
  Symbol *tlsPlaceWord = nullptr;
  // The word of the place word that holds a wide image's key; the place as
  // the link knows it, a wide executable's being that of its word in a
  // thread's block; and the pointer through which code reads the runtime's
  // key.
  Symbol *tlsKeyWord = nullptr, *tlsPlaceValue = nullptr, *tlsKey = nullptr;
  // The sites, each a section and the index of its relocation, that first
  // have a DLL loaded.
  std::vector<std::pair<SectionChunk *, uint32_t>> guarded;
  // The gates of the DLLs that load at their first call, by DLL name in
  // lower case.
  llvm::MapVector<StringRef, DelayGate> delayGates;
  // Every image that an import library states or an import names, held
  // where it is made, and by its name in lower case.
  std::deque<LoadedImage> images;
  llvm::StringMap<LoadedImage *> imageNames;
  LoadedImage &getImage(StringRef name);
  // Those of them that a process loads with the image the link makes, in the
  // order in which it reaches them, that image first; from lateImages on,
  // only a load at a first call reaches them.
  std::vector<LoadedImage *> loaded;
  size_t lateImages = 0;
  // The link's own image, once it is known what it keeps, in an image whose
  // import library states it.
  LoadedImage *self = nullptr;
  // Whether the names were bound before, and are decided afresh.
  bool namesBound = false;
  // The entries of the table in which other images' fills find what this
  // one keeps: an entity as the images state it, and its instance or the
  // word that holds the instance's address; an image by its file's name has
  // none. Then the table, and where in it the image's own entry lies.
  std::vector<std::pair<llvm::object::COFFLinkImage::Entity, Symbol *>> offers;
  Blob *offerTable = nullptr;
  uint32_t offerSelf = 0;
  // An executable's anchor of its override table: what stands for each
  // overridable default that something replaces, from which the table in the
  // image's header page is written.
  Blob *overrideAnchor = nullptr;
  // The sections of the function-override records that the objects hold, and
  // the functions whose bodies Windows selects that they make.
  std::vector<SectionChunk *> overrideRecords;
  // Whether the link reads a cell that a compiler made for the address of a
  // name as its own pointer.
  bool pointerCells = false;
  // Whether the relocation scan decides the link's sites, and so what the
  // image holds of imports, their stubs and the link's own pointers.
  bool scanDecides = false;
  std::vector<Selection> selections;
  // The list that the image's own fill walks, and the word that opens the
  // section of what it writes in read-only memory, which it sets once done.
  Blob *fillList = nullptr;
  Blob *fillDone = nullptr;
  // Where in the list the names of the imports it binds begin.
  uint32_t fillNames = 0;
  // The bytes the link makes that lie where their sections' names say, and
  // those of them that any number of users share, by their content.
  std::vector<Blob *> blobs;
  llvm::DenseMap<size_t, llvm::SmallVector<Blob *, 1>> sharedBlobs;
  // The names the link defines for KCFI types, each with what it names, the
  // image's code range and the code the link makes for those types; and the
  // types that the range holds, each with how many of its functions lie
  // there, by type.
  std::vector<std::pair<Symbol *, TypeName>> typeNames;
  // The image's type prefix key: the prefixes' marker and the number of
  // patchable units that follow every type ID.
  std::optional<std::pair<uint32_t, unsigned>> typePrefix;
  // The thunks that stand for overridable defaults, by type, what they reach
  // and the arguments dropped on the way.
  std::map<std::tuple<std::optional<uint32_t>, Defined *, uint8_t>, Blob *>
      standThunks;
  std::vector<std::pair<uint32_t, uint32_t>> codeTypes;
  // What objects state of the KCFI types whose pointers may hold code
  // without a prefix of ours: a declared function whose address is taken,
  // with its type; types open, each by its precise key and type; and types
  // that open once a declaration names such code, once such code refers to
  // a definition, or once a precise key opens.
  struct TypeFlow {
    enum When : uint8_t { Taken, Open, Resolved, Referenced, Keyed };
    Symbol *sym;
    uint64_t key;
    When when;
    SmallVector<uint64_t, 2> types;
  };
  std::vector<TypeFlow> typeFlows;
  // The live sections whose sites may change size.
  std::vector<SectionChunk *> resized;
  // The ARM64 branches retargeted to where the jump at their destination
  // goes, with what each reached, which it reaches again where its new
  // destination lies out of its reach.
  llvm::DenseMap<Relocation *, Symbol *> retargets;
  // The passes of the layout that changed code.
  uint32_t codeLayouts = 0;
  // Whether the link has looked for the unwind records that the layout left
  // the same as another.
  bool tablesFolded = false;
  // The full unwind record that the link made for each packed unwind word
  // whose length the layout made longer than the word holds, by the word's
  // section and offset.
  llvm::DenseMap<std::pair<const SectionChunk *, uint32_t>, Chunk *>
      packedRecords;
  std::int64_t consumedInputsSize = 0;

  MergeChunk *mergeChunkInstances[Log2MaxSectionAlignment + 1] = {};

  /// All sources of type information in the program.
  std::vector<TpiSource *> tpiSourceList;

  void addTpiSource(TpiSource *tpi) { tpiSourceList.push_back(tpi); }

  std::map<llvm::codeview::GUID, TpiSource *> typeServerSourceMappings;
  std::map<uint32_t, TpiSource *> precompSourceMappings;

  /// List of all output sections. After output sections are finalized, this
  /// can be indexed by getOutputSection.
  std::vector<OutputSection *> outputSections;

  OutputSection *getOutputSection(const Chunk *c) const {
    return c->osidx == 0 ? nullptr : outputSections[c->osidx - 1];
  }

  // Fake sections for parsing bitcode files.
  FakeSection ltoTextSection;
  FakeSection ltoDataSection;
  FakeSectionChunk ltoTextSectionChunk;
  FakeSectionChunk ltoDataSectionChunk;

  // All timers used in the COFF linker.
  Timer rootTimer;
  Timer inputFileTimer;
  Timer ltoTimer;
  Timer gcTimer;
  Timer icfTimer;

  // Writer timers.
  Timer codeLayoutTimer;
  Timer outputCommitTimer;
  Timer totalMapTimer;
  Timer symbolGatherTimer;
  Timer symbolStringsTimer;
  Timer writeTimer;

  // PDB timers.
  Timer totalPdbLinkTimer;
  Timer addObjectsTimer;
  Timer typeMergingTimer;
  Timer loadGHashTimer;
  Timer mergeGHashTimer;
  Timer symbolMergingTimer;
  Timer publicsLayoutTimer;
  Timer tpiStreamLayoutTimer;
  Timer diskCommitTimer;

  std::optional<PDBStats> pdbStats;

  Configuration config;

  DynamicRelocsChunk *dynamicRelocs = nullptr;
};

} // namespace lld::coff

#endif
