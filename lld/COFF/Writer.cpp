//===- Writer.cpp ---------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Writer.h"
#include "Binding.h"
#include "COFFLinkerContext.h"
#include "CallGraphSort.h"
#include "Config.h"
#include "DLL.h"
#include "InputFiles.h"
#include "LLDMapFile.h"
#include "MapFile.h"
#include "PDB.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "Target.h"
#include "lld/Common/ErrorHandler.h"
#include "lld/Common/Memory.h"
#include "lld/Common/Timer.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/StringTableBuilder.h"
#include "llvm/Support/ARMWinEH.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/FileOutputBuffer.h"
#include "llvm/Support/FormatAdapters.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/Parallel.h"
#include "llvm/Support/RandomNumberGenerator.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/Win64EH.h"
#include "llvm/Support/xxhash.h"
#include "llvm/Transforms/Utils/KCFIHash.h"
#include <algorithm>
#include <cstdio>
#include <map>
#include <memory>
#include <utility>

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace llvm::support;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

/* To re-generate DOSProgram:
$ cat > /tmp/DOSProgram.asm
org 0
        ; Copy cs to ds.
        push cs
        pop ds
        ; Point ds:dx at the $-terminated string.
        mov dx, str
        ; Int 21/AH=09h: Write string to standard output.
        mov ah, 0x9
        int 0x21
        ; Int 21/AH=4Ch: Exit with return code (in AL).
        mov ax, 0x4C01
        int 0x21
str:
        db 'This program cannot be run in DOS mode.$'
align 8, db 0
$ nasm -fbin /tmp/DOSProgram.asm -o /tmp/DOSProgram.bin
$ xxd -i /tmp/DOSProgram.bin
*/
static unsigned char dosProgram[] = {
  0x0e, 0x1f, 0xba, 0x0e, 0x00, 0xb4, 0x09, 0xcd, 0x21, 0xb8, 0x01, 0x4c,
  0xcd, 0x21, 0x54, 0x68, 0x69, 0x73, 0x20, 0x70, 0x72, 0x6f, 0x67, 0x72,
  0x61, 0x6d, 0x20, 0x63, 0x61, 0x6e, 0x6e, 0x6f, 0x74, 0x20, 0x62, 0x65,
  0x20, 0x72, 0x75, 0x6e, 0x20, 0x69, 0x6e, 0x20, 0x44, 0x4f, 0x53, 0x20,
  0x6d, 0x6f, 0x64, 0x65, 0x2e, 0x24, 0x00, 0x00
};
static_assert(sizeof(dosProgram) % 8 == 0,
              "DOSProgram size must be multiple of 8");
static_assert((sizeof(dos_header) + sizeof(dosProgram)) % 8 == 0,
              "DOSStub size must be multiple of 8");

static const int numberOfDataDirectory = 16;

namespace {

class DebugDirectoryChunk : public NonSectionChunk {
public:
  DebugDirectoryChunk(const COFFLinkerContext &c,
                      const std::vector<std::pair<COFF::DebugType, Chunk *>> &r,
                      bool writeRepro)
      : records(r), writeRepro(writeRepro), ctx(c) {}

  size_t getSize() const override {
    return (records.size() + int(writeRepro)) * sizeof(debug_directory);
  }

  void writeTo(uint8_t *b) const override {
    auto *d = reinterpret_cast<debug_directory *>(b);

    for (const std::pair<COFF::DebugType, Chunk *>& record : records) {
      Chunk *c = record.second;
      const OutputSection *os = ctx.getOutputSection(c);
      uint64_t offs = os->getFileOff() + (c->getRVA() - os->getRVA());
      fillEntry(d, record.first, c->getSize(), c->getRVA(), offs);
      ++d;
    }

    if (writeRepro) {
      // FIXME: The COFF spec allows either a 0-sized entry to just say
      // "the timestamp field is really a hash", or a 4-byte size field
      // followed by that many bytes containing a longer hash (with the
      // lowest 4 bytes usually being the timestamp in little-endian order).
      // Consider storing the full 8 bytes computed by xxh3_64bits here.
      fillEntry(d, COFF::IMAGE_DEBUG_TYPE_REPRO, 0, 0, 0);
    }
  }

  void setTimeDateStamp(uint32_t timeDateStamp) {
    for (support::ulittle32_t *tds : timeDateStamps)
      *tds = timeDateStamp;
  }

private:
  void fillEntry(debug_directory *d, COFF::DebugType debugType, size_t size,
                 uint64_t rva, uint64_t offs) const {
    d->Characteristics = 0;
    d->TimeDateStamp = 0;
    d->MajorVersion = 0;
    d->MinorVersion = 0;
    d->Type = debugType;
    d->SizeOfData = size;
    d->AddressOfRawData = rva;
    d->PointerToRawData = offs;

    timeDateStamps.push_back(&d->TimeDateStamp);
  }

  mutable std::vector<support::ulittle32_t *> timeDateStamps;
  const std::vector<std::pair<COFF::DebugType, Chunk *>> &records;
  bool writeRepro;
  const COFFLinkerContext &ctx;
};

class CVDebugRecordChunk : public NonSectionChunk {
public:
  CVDebugRecordChunk(const COFFLinkerContext &c) : ctx(c) {}

  size_t getSize() const override {
    return sizeof(codeview::DebugInfo) + ctx.config.pdbAltPath.size() + 1;
  }

  void writeTo(uint8_t *b) const override {
    // Save off the DebugInfo entry to backfill the file signature (build id)
    // in Writer::writeBuildId
    buildId = reinterpret_cast<codeview::DebugInfo *>(b);

    // variable sized field (PDB Path)
    char *p = reinterpret_cast<char *>(b + sizeof(*buildId));
    if (!ctx.config.pdbAltPath.empty())
      memcpy(p, ctx.config.pdbAltPath.data(), ctx.config.pdbAltPath.size());
    p[ctx.config.pdbAltPath.size()] = '\0';
  }

  mutable codeview::DebugInfo *buildId = nullptr;

private:
  const COFFLinkerContext &ctx;
};

class ExtendedDllCharacteristicsChunk : public NonSectionChunk {
public:
  ExtendedDllCharacteristicsChunk(uint32_t c) : characteristics(c) {}

  size_t getSize() const override { return 4; }

  void writeTo(uint8_t *buf) const override { write32le(buf, characteristics); }

  uint32_t characteristics = 0;
};

// PartialSection represents a group of chunks that contribute to an
// OutputSection. Collating a collection of PartialSections of same name and
// characteristics constitutes the OutputSection.
class PartialSectionKey {
public:
  StringRef name;
  unsigned characteristics;

  bool operator<(const PartialSectionKey &other) const {
    int c = name.compare(other.name);
    if (c > 0)
      return false;
    if (c == 0)
      return characteristics < other.characteristics;
    return true;
  }
};

struct ChunkRange {
  Chunk *first = nullptr, *last;
};

// The writer writes a SymbolTable result to a file.
class Writer {
public:
  Writer(COFFLinkerContext &c)
      : buffer(c.e.outputBuffer), strtab(StringTableBuilder::WinCOFF),
        delayIdata(c), ctx(c) {}
  void run();

private:
  void calculateStubDependentSizes();
  void createSections();
  void createMiscChunks();
  void createImportTables();
  void appendImportThunks();
  void locateImportTables();
  void createExportTable();
  StringRef getMergeDestination(StringRef fromSection, StringRef toSection);
  void mergeSection(const std::map<StringRef, StringRef>::value_type &p);
  void mergeSections();
  const char *getOwnSection(StringRef name) const;
  void sortECChunks();
  void appendECImportTables();
  void removeUnusedSections();
  void layoutSections();
  void assignAddresses();
  bool isInRange(uint16_t relType, uint64_t s, uint64_t p, int margin,
                 MachineTypes machine);
  std::pair<Defined *, bool>
  getThunk(DenseMap<std::pair<uint64_t, StringRef>, Defined *> &lastThunks,
           Defined *target, int64_t addend, StringRef unwind, uint64_t p,
           uint16_t type, int margin, MachineTypes machine);
  bool createThunks(OutputSection *os, int margin);
  bool verifyRanges(const std::vector<Chunk *> chunks);
  void createECCodeMap();
  void finalizeAddresses();
  void removeEmptySections();
  void assignOutputSectionIndices();
  void createSymbolAndStringTable();
  void openFile(StringRef outputPath);
  template <typename PEHeaderTy> void writeHeader();
  void createSEHTable();
  void createRuntimePseudoRelocs();
  void createECChunks();
  void insertCtorDtorSymbols();
  void insertBssDataStartEndSymbols();
  void placeStartStopSymbols();
  void createGuardCFTables();
  void createTypeThunks(bool takesOther, const DenseSet<Chunk *> &granted);
  bool placeBlobs();
  void markSymbolsForRVATable(ObjFile *file,
                              ArrayRef<SectionChunk *> symIdxChunks,
                              SymbolRVASet &tableSymbols);
  void getSymbolsFromSections(ObjFile *file,
                              ArrayRef<SectionChunk *> symIdxChunks,
                              std::vector<Symbol *> &symbols);
  void maybeAddRVATable(SymbolRVASet tableSymbols, StringRef tableSym,
                        StringRef countSym, bool hasFlag = false,
                        DenseMap<ChunkAndOffset, uint8_t> flags = {});
  void setSectionPermissions();
  void setECSymbols();
  void writeSections();
  void writeBuildId();
  std::vector<uint8_t> getFixupData();
  void writePEChecksum();
  void sortSections();
  template <typename T> void sortExceptionTable(ChunkRange &exceptionTable);
  void sortExceptionTables();
  void sortCRTSectionChunks(std::vector<Chunk *> &chunks);
  void addSyntheticIdata();
  void sortBySectionOrder(std::vector<Chunk *> &chunks);
  void fixPartialSectionChars(StringRef name, uint32_t chars);
  bool fixGnuImportChunks();
  void fixTlsAlignment(SymbolTable &symtab);
  PartialSection *createPartialSection(StringRef name, uint32_t outChars);
  PartialSection *findPartialSection(StringRef name, uint32_t outChars);

  std::optional<coff_symbol16> createSymbol(Defined *d);
  size_t addEntryToStringTable(StringRef str);

  OutputSection *findSection(StringRef name);
  void addBaserels();
  void addBaserelBlocks(std::vector<Baserel> &v);
  void createDynamicRelocs();

  uint32_t getSizeOfInitializedData();

  void prepareLoadConfig();
  template <typename T>
  void prepareLoadConfig(SymbolTable &symtab, T *loadConfig);

  void printSummary();

  std::unique_ptr<FileOutputBuffer> &buffer;
  std::map<PartialSectionKey, PartialSection *> partialSections;
  StringTableBuilder strtab;
  std::vector<llvm::object::coff_symbol16> outputSymtab;
  std::vector<ECCodeMapEntry> codeMap;
  IdataContents idata;
  Chunk *importTableStart = nullptr;
  uint64_t importTableSize = 0;
  Chunk *iatStart = nullptr;
  uint64_t iatSize = 0;
  // Where the loader binds words among the import address tables, their last
  // chunk: the directory then spans from its first chunk to the tables' end.
  Chunk *iatEnd = nullptr;
  DelayLoadContents delayIdata;
  bool setNoSEHCharacteristic = false;
  uint32_t tlsAlignment = 0;

  DebugDirectoryChunk *debugDirectory = nullptr;
  std::vector<std::pair<COFF::DebugType, Chunk *>> debugRecords;
  CVDebugRecordChunk *buildId = nullptr;
  ArrayRef<uint8_t> sectionTable;

  // List of Arm64EC export thunks.
  std::vector<std::pair<Chunk *, Defined *>> exportThunks;
  // The range extension thunks that unwind as their function does where a
  // jump reaches them, whose unwind entries are yet to be made.
  SmallVector<RangeExtensionThunkARM64 *, 0> unwoundThunks;

  uint64_t fileSize;
  uint32_t pointerToSymbolTable = 0;
  uint64_t sizeOfImage;
  uint64_t sizeOfHeaders;

  uint32_t dosStubSize;
  // The DOS header, which covers an override table where the image has one.
  uint32_t dosHeaderSize = sizeof(dos_header);
  uint32_t coffHeaderOffset;
  uint32_t peHeaderOffset;
  uint32_t dataDirOffset64;

  OutputSection *textSec;
  OutputSection *wowthkSec;
  OutputSection *hexpthkSec;
  OutputSection *bssSec;
  OutputSection *rdataSec;
  OutputSection *buildidSec;
  OutputSection *cvinfoSec;
  OutputSection *dataSec;
  OutputSection *pdataSec;
  OutputSection *idataSec;
  OutputSection *edataSec;
  OutputSection *didatSec;
  DelayIatPlacement delayIatPlacement = DelayIatPlacement::Data;
  // Each RVA table with the symbols of its count, one in each symbol table,
  // which the layout decides.
  std::vector<std::pair<RVATableChunk *, SmallVector<DefinedAbsolute *, 2>>>
      rvaCounts;
  // The functions whose type IDs no call can pass, each with the
  // llvm::COFF::LinkFactPrefixWord words of its prefix; and the marker and
  // the patchable bytes after the type ID that every prefix has.
  std::vector<std::pair<DefinedRegular *, uint8_t>> sealed;
  uint32_t prefixMarker = 0, prefixPatch = 0;
  // The listed functions with a type prefix, by each type ID and __vfn word
  // their prefix holds, which a KCFI type's thunk and extent reach; and the
  // first chunk past the image's code range, where one is.
  DenseMap<uint32_t, SmallVector<DefinedRegular *, 1>> typeMembers;
  // The symbols of the KCFI types' extents, each with its type ID.
  std::vector<std::pair<DefinedAbsolute *, uint32_t>> typeExtents;
  Chunk *codeEnd = nullptr;
  // Where the image takes the address of code of other producers, which
  // lies last: where that code begins, and its size.
  DefinedSynthetic *boundStart = nullptr;
  DefinedAbsolute *boundSize = nullptr;
  OutputSection *a64xrmSec;
  OutputSection *rsrcSec;
  OutputSection *relocSec;
  // Whether assignAddresses leaves .reloc for the layout that stands.
  bool baserelsLate = false;
  // The blobs that lie in sections, ctx.blobs' first; the code of those made
  // after is placed where it is made.
  size_t placedBlobs = 0;
  // The place of each section that the call graph orders, in an image of
  // typed objects.
  DenseMap<const SectionChunk *, int> chunkOrder;
  OutputSection *ctorsSec;
  OutputSection *dtorsSec;
  // Either .rdata section or .buildid section.
  OutputSection *debugInfoSec;

  // The range of .pdata sections in the output file.
  //
  // We need to keep track of the location of .pdata in whichever section it
  // gets merged into so that we can sort its contents and emit a correct data
  // directory entry for the exception table. This is also the case for some
  // other sections (such as .edata) but because the contents of those sections
  // are entirely linker-generated we can keep track of their locations using
  // the chunks that the linker creates. All .pdata chunks come from input
  // files, so we need to keep track of them separately.
  ChunkRange pdata;

  // x86_64 .pdata sections on ARM64EC/ARM64X targets.
  ChunkRange hybridPdata;

  // CHPE metadata symbol on ARM64C target.
  DefinedRegular *chpeSym = nullptr;

  COFFLinkerContext &ctx;
};
} // anonymous namespace

void lld::coff::writeResult(COFFLinkerContext &ctx) {
  llvm::TimeTraceScope timeScope("Write output(s)");
  Writer(ctx).run();
}

void OutputSection::addChunk(Chunk *c) {
  chunks.push_back(c);
}

void OutputSection::insertChunkAtStart(Chunk *c) {
  chunks.insert(chunks.begin(), c);
}

void OutputSection::setPermissions(uint32_t c) {
  header.Characteristics &= ~permMask;
  header.Characteristics |= c;
}

void OutputSection::merge(OutputSection *other) {
  chunks.insert(chunks.end(), other->chunks.begin(), other->chunks.end());
  other->chunks.clear();
  contribSections.insert(contribSections.end(), other->contribSections.begin(),
                         other->contribSections.end());
  other->contribSections.clear();

  // MS link.exe compatibility: when merging a code section into a data section,
  // mark the target section as a code section.
  if (other->header.Characteristics & IMAGE_SCN_CNT_CODE) {
    header.Characteristics |= IMAGE_SCN_CNT_CODE;
    header.Characteristics &=
        ~(IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_CNT_UNINITIALIZED_DATA);
  }
}

// Write the section header to a given buffer.
void OutputSection::writeHeaderTo(uint8_t *buf, bool isDebug) {
  auto *hdr = reinterpret_cast<coff_section *>(buf);
  *hdr = header;
  if (stringTableOff) {
    // If name is too long, write offset into the string table as a name.
    encodeSectionName(hdr->Name, stringTableOff);
  } else {
    assert(!isDebug || name.size() <= COFF::NameSize ||
           (hdr->Characteristics & IMAGE_SCN_MEM_DISCARDABLE) == 0);
    strncpy(hdr->Name, name.data(),
            std::min(name.size(), (size_t)COFF::NameSize));
  }
}

void OutputSection::addContributingPartialSection(PartialSection *sec) {
  contribSections.push_back(sec);
}

void OutputSection::splitECChunks() {
  llvm::stable_sort(chunks, [=](const Chunk *a, const Chunk *b) {
    return (a->getMachine() != ARM64) < (b->getMachine() != ARM64);
  });
}

// Check whether the target address S is in range from a relocation
// of type relType at address P.
bool Writer::isInRange(uint16_t relType, uint64_t s, uint64_t p, int margin,
                       MachineTypes machine) {
  if (machine == ARMNT) {
    int64_t diff = AbsoluteDifference(s, p + 4) + margin;
    switch (relType) {
    case IMAGE_REL_ARM_BRANCH20T:
      return isInt<21>(diff);
    case IMAGE_REL_ARM_BRANCH24T:
    case IMAGE_REL_ARM_BLX23T:
      return isInt<25>(diff);
    default:
      return true;
    }
  } else if (isAnyArm64(machine)) {
    // A direct branch reaches as its field does.
    const COFF::RelocRow *row = COFF::getRelocRow(machine, relType);
    unsigned reach =
        row && row->has(COFF::RelocFlag::Branch)
            ? COFF::getBranchReach(COFF::getRelocField(*row, relType))
            : 0;
    return !reach || isIntN(reach, AbsoluteDifference(s, p) + margin);
  } else {
    return true;
  }
}

// The type whose reach a site has: an ARM64 fused call, jump or test that
// the scan made direct is a bl or b to the symbol it bound.
static uint16_t getRangeType(const SectionChunk &sc, size_t i, uint16_t type) {
  const SectionAux *aux = sc.getAux();
  const COFF::RelocRow *row = COFF::getRelocRow(sc.getMachine(), type);
  if (isAnyArm64(sc.getMachine()) && aux && i < aux->relocs.size() &&
      aux->relocs[i].is(Mode::Direct) && row &&
      (row->Use == FusedUse::Call || row->Use == FusedUse::Jump ||
       row->Use == FusedUse::Test))
    return IMAGE_REL_ARM64_BRANCH26;
  return type;
}

// Return the last thunk for the given target if it is in range,
// or create a new one.
std::pair<Defined *, bool> Writer::getThunk(
    DenseMap<std::pair<uint64_t, StringRef>, Defined *> &lastThunks,
    Defined *target, int64_t addend, StringRef unwind, uint64_t p,
    uint16_t type, int margin, MachineTypes machine) {
  Defined *&lastThunk = lastThunks[{getPointRVA(*target, addend), unwind}];
  if (lastThunk && isInRange(type, lastThunk->getRVA(), p, margin, machine))
    return {lastThunk, false};
  Chunk *c;
  switch (getMachineArchType(machine)) {
  case Triple::thumb:
    c = make<RangeExtensionThunkARM>(ctx, target);
    break;
  case Triple::aarch64: {
    auto *thunk = make<RangeExtensionThunkARM64>(machine, target);
    thunk->addend = addend;
    thunk->unwind = unwind;
    if (!unwind.empty())
      unwoundThunks.push_back(thunk);
    c = thunk;
    break;
  }
  default:
    llvm_unreachable("Unexpected architecture");
  }
  Defined *d = make<DefinedSynthetic>("range_extension_thunk", c);
  lastThunk = d;
  return {d, true};
}

// Whether the jump that ended c went, so that control runs on into the chunk
// after it.
static bool fallsThrough(const Chunk *c) {
  auto *sc = dyn_cast<SectionChunk>(c);
  const SectionAux *s = sc && sc->resizable ? sc->getAux() : nullptr;
  return s && s->resize && s->resize->fallsThrough;
}

// This checks all relocations, and for any relocation which isn't in range
// it adds a thunk after the section chunk that contains the relocation.
// If the latest thunk for the specific target is in range, that is used
// instead of creating a new thunk. All range checks are done with the
// specified margin, to make sure that relocations that originally are in
// range, but only barely, also get thunks - in case other added thunks makes
// the target go out of range.
//
// After adding thunks, we verify that all relocations are in range (with
// no extra margin requirements). If this failed, we restart (throwing away
// the previously created thunks) and retry with a wider margin.
bool Writer::createThunks(OutputSection *os, int margin) {
  bool addressesChanged = false;
  DenseMap<std::pair<uint64_t, StringRef>, Defined *> lastThunks;
  DenseMap<std::pair<ObjFile *, Defined *>, uint32_t> thunkSymtabIndices;
  size_t thunksSize = 0;
  // Recheck Chunks.size() each iteration, since we can insert more
  // elements into it.
  for (size_t i = 0; i != os->chunks.size(); ++i) {
    SectionChunk *sc = dyn_cast<SectionChunk>(os->chunks[i]);
    if (!sc) {
      auto chunk = cast<NonSectionChunk>(os->chunks[i]);
      if (uint32_t size = chunk->extendRanges()) {
        thunksSize += size;
        addressesChanged = true;
      }
      continue;
    }
    MachineTypes machine = sc->getMachine();
    size_t thunkInsertionSpot = i + 1;
    // Control runs from a section whose end jump went into the chunk after
    // it, so no thunk comes between the two.
    while (thunkInsertionSpot != os->chunks.size() &&
           fallsThrough(os->chunks[thunkInsertionSpot - 1]))
      ++thunkInsertionSpot;

    // Try to get a good enough estimate of where new thunks will be placed.
    // Offset this by the size of the new thunks added so far, to make the
    // estimate slightly better.
    size_t thunkInsertionRVA = sc->getRVA() + sc->getSize() + thunksSize;
    ObjFile *file = sc->file;
    ArrayRef<coff_relocation> originalRelocs =
        file->getCOFFObj()->getRelocations(sc->header);
    // A writable copy of the section's relocations, which are the object's
    // as it states them among the link's own entries: the relocations of a
    // pass that went undone come back. A site that the scan kept is written
    // from its entry there, which names what the relocation names, and the
    // target of a thunk that went undone.
    ArrayRef<coff_relocation> curRelocs = sc->getRelocs();
    MutableArrayRef<coff_relocation> newRelocs(
        originalRelocs.data() == curRelocs.data()
            ? bAlloc().Allocate<coff_relocation>(curRelocs.size())
            : const_cast<coff_relocation *>(curRelocs.data()),
        curRelocs.size());
    SectionAux *scanned = sc->getAux();
    for (size_t j = 0, k = 0; j != newRelocs.size(); ++j) {
      if (isOwnEntry(curRelocs[j]))
        continue;
      coff_relocation &rel = newRelocs[j] = originalRelocs[k++];
      Symbol **bound = scanned && j < scanned->relocs.size()
                           ? &scanned->relocs[j].sym
                           : nullptr;
      if (auto *d =
              bound ? dyn_cast_or_null<DefinedSynthetic>(*bound) : nullptr)
        if (auto *t = dyn_cast<RangeExtensionThunkARM64>(d->getChunk()))
          *bound = t->target;
      auto *sym = dyn_cast_or_null<Defined>(
          bound ? *bound : file->getSymbol(rel.SymbolTableIndex));
      // A site whose instruction went writes nothing to reach.
      if (!sym || (bound && scanned->relocs[j].is(Mode::Dead)))
        continue;

      // The estimate of the source address P should be pretty accurate,
      // but we don't know whether the target Symbol address should be
      // offset by thunksSize or not (or by some of thunksSize but not all of
      // it), giving us some uncertainty once we have added one thunk.
      uint64_t p =
          sc->getRVA() + mapOffset(*sc, rel.VirtualAddress) + thunksSize;
      int64_t addend = sc->getAddend(rel);
      uint16_t type = getRangeType(*sc, j, rel.Type);
      if (isInRange(type, getPointRVA(*sym, addend), p, margin, machine))
        continue;
      if (auto *was = dyn_cast_or_null<Defined>(
              bound ? ctx.retargets.lookup(&scanned->relocs[j]) : nullptr);
          was &&
          isInRange(type, getPointRVA(*was, addend), p, margin, machine)) {
        *bound = was;
        continue;
      }

      // If the target isn't in range, hook it up to an existing or new thunk:
      // of a jump, which no call is, one that unwinds as its function does
      // there.
      StringRef unwind = getRelocFamily(rel.Type) == IMAGE_REL_LLVM_JUMP ||
                                 rel.Type == IMAGE_REL_ARM64_BRANCH14 ||
                                 rel.Type == IMAGE_REL_ARM64_BRANCH19
                             ? getTarget(machine).getUnwindAt(*sc, j)
                             : StringRef();
      auto [thunk, wasNew] =
          getThunk(lastThunks, sym, addend, unwind, p, type, margin, machine);
      // A narrow branch whose thunk after its section lies out of its reach
      // too has no way to its target.
      if (wasNew && !isInRange(type, thunkInsertionRVA, p, 0, machine)) {
        Err(ctx) << file << ": " << sc->getSectionName() << "+0x"
                 << utohexstr(rel.VirtualAddress) << ": a branch to " << sym
                 << " is out of range, and so is a range extension thunk "
                    "after the section";
        lastThunks.erase({getPointRVA(*sym, addend), unwind});
        continue;
      }
      if (wasNew) {
        Chunk *thunkChunk = thunk->getChunk();
        thunkChunk->setRVA(
            thunkInsertionRVA); // Estimate of where it will be located.
        os->chunks.insert(os->chunks.begin() + thunkInsertionSpot, thunkChunk);
        thunkInsertionSpot++;
        thunksSize += thunkChunk->getSize();
        thunkInsertionRVA += thunkChunk->getSize();
        addressesChanged = true;
      }

      // To redirect the relocation, add a symbol to the parent object file's
      // symbol table, and replace the relocation symbol table index with the
      // new index.
      auto insertion = thunkSymtabIndices.insert({{file, thunk}, ~0U});
      uint32_t &thunkSymbolIndex = insertion.first->second;
      if (insertion.second)
        thunkSymbolIndex = file->addRangeThunkSymbol(thunk);
      rel.SymbolTableIndex = thunkSymbolIndex;
      if (bound)
        *bound = thunk;
    }

    sc->setRelocs(newRelocs);
  }
  return addressesChanged;
}

// Places the data the link made since the sections were laid out: function
// table entries after the image's, any other data in .rdata, where a pass of
// thunks that goes undone keeps it. Returns whether there was any.
bool Writer::placeBlobs() {
  for (Blob *b : ArrayRef(ctx.blobs).drop_front(placedBlobs)) {
    if (b->getSectionName() == ".pdata") {
      pdataSec->addChunk(b);
      pdata.first = pdata.first ? pdata.first : b;
      pdata.last = b;
    } else if (b->getSectionName() != ".text") {
      rdataSec->addChunk(b);
      rdataSec->origChunks.push_back(b);
    }
  }
  bool any = placedBlobs != ctx.blobs.size();
  placedBlobs = ctx.blobs.size();
  return any;
}

// Create a code map for CHPE metadata.
void Writer::createECCodeMap() {
  if (!ctx.symtab.isEC())
    return;

  // Clear the map in case we were're recomputing the map after adding
  // a range extension thunk.
  codeMap.clear();

  std::optional<chpe_range_type> lastType;
  Chunk *first, *last;

  auto closeRange = [&]() {
    if (lastType) {
      codeMap.push_back({first, last, *lastType});
      lastType.reset();
    }
  };

  for (OutputSection *sec : ctx.outputSections) {
    for (Chunk *c : sec->chunks) {
      // Skip empty section chunks. MS link.exe does not seem to do that and
      // generates empty code ranges in some cases.
      if (isa<SectionChunk>(c) && !c->getSize())
        continue;

      std::optional<chpe_range_type> chunkType = c->getArm64ECRangeType();
      if (chunkType != lastType) {
        closeRange();
        first = c;
        lastType = chunkType;
      }
      last = c;
    }
  }

  closeRange();

  Symbol *tableCountSym = ctx.symtab.findUnderscore("__hybrid_code_map_count");
  cast<DefinedAbsolute>(tableCountSym)->setVA(codeMap.size());
}

// Verify that all relocations are in range, with no extra margin requirements.
bool Writer::verifyRanges(const std::vector<Chunk *> chunks) {
  for (Chunk *c : chunks) {
    SectionChunk *sc = dyn_cast<SectionChunk>(c);
    if (!sc) {
      if (!cast<NonSectionChunk>(c)->verifyRanges())
        return false;
      continue;
    }
    MachineTypes machine = sc->getMachine();

    ArrayRef<coff_relocation> relocs = sc->getRelocs();
    const SectionAux *aux = sc->getAux();
    for (size_t i = 0; i != relocs.size(); ++i) {
      const coff_relocation &rel = relocs[i];
      uint16_t type = getRangeType(*sc, i, rel.Type);
      // A branch whose reach spans the image reaches wherever it lies.
      const COFF::RelocRow *row = COFF::getRelocRow(machine, type);
      if (row && row->has(COFF::RelocFlag::Branch) &&
          isUIntN(COFF::getBranchReach(COFF::getRelocField(*row, type)) - 1,
                  sizeOfImage))
        continue;
      Defined *sym = dyn_cast_or_null<Defined>(aux && i < aux->relocs.size()
                                                   ? aux->relocs[i].sym
                                                   : sc->getRelocTarget(rel));
      // A site whose instruction went writes nothing to reach.
      if (!sym ||
          (aux && i < aux->relocs.size() && aux->relocs[i].is(Mode::Dead)))
        continue;

      uint64_t p = sc->getRVA() + mapOffset(*sc, rel.VirtualAddress);
      uint64_t s = getPointRVA(*sym, sc->getAddend(rel));

      if (!isInRange(type, s, p, 0, machine))
        return false;
    }
  }
  return true;
}

// Assign addresses and add thunks if necessary.
void Writer::finalizeAddresses() {
  // A site takes the smallest encoding that reaches at the addresses of the
  // last pass, and only ever a larger one after, so the passes end.
  // The loader reads an exported address inside the export directory as a
  // forwarder string. Nothing is defined inside LLD's directory, but an
  // export can end where it starts, and a byte then goes between them.
  bool gap;
  do {
    assignAddresses();
    gap = false;
    ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
      Chunk *dir = symtab.edataStart;
      if (!dir || isa<SectionChunk>(dir) ||
          llvm::none_of(symtab.exports, [&](const Export &e) {
            return !e.forwardChunk &&
                   cast<Defined>(e.sym)->getRVA() == dir->getRVA();
          }))
        return;
      for (OutputSection *sec : ctx.outputSections)
        if (auto it = llvm::find(sec->chunks, dir); it != sec->chunks.end())
          sec->chunks.insert(it, make<StringChunk>(""));
      gap = true;
    });
  } while (gap || relaxOnce(ctx));
  if (ctx.config.machine != ARMNT && !isAnyArm64(ctx.config.machine))
    return;

  size_t origNumChunks = 0;
  for (OutputSection *sec : ctx.outputSections) {
    sec->origChunks = sec->chunks;
    origNumChunks += sec->chunks.size();
  }

  int pass = 0;
  int margin = 1024 * 100;
  ChunkRange imagePdata = pdata;
  while (true) {
    llvm::TimeTraceScope timeScope2("Add thunks pass");

    // First check whether we need thunks at all, or if the previous pass of
    // adding them turned out ok.
    bool rangesOk = true;
    size_t numChunks = 0;
    {
      llvm::TimeTraceScope timeScope3("Verify ranges");
      for (OutputSection *sec : ctx.outputSections) {
        if (!verifyRanges(sec->chunks)) {
          rangesOk = false;
          break;
        }
        numChunks += sec->chunks.size();
      }
    }
    if (rangesOk) {
      // A thunk that a jump reaches inside a frame unwinds as its function
      // does there, which moves what follows the code: the ranges are
      // verified again.
      for (RangeExtensionThunkARM64 *t : unwoundThunks)
        getTarget(t->getMachine()).makeUnwindEntry(ctx, t, 0, t->unwind);
      unwoundThunks.clear();
      if (placeBlobs()) {
        do
          assignAddresses();
        while (relaxOnce(ctx));
        continue;
      }
      if (pass > 0)
        Log(ctx) << "Added " << (numChunks - origNumChunks) << " thunks with "
                 << "margin " << margin << " in " << pass << " passes";
      return;
    }

    if (pass >= 10)
      Fatal(ctx) << "adding thunks hasn't converged after " << pass
                 << " passes";

    if (pass > 0) {
      // If the previous pass didn't work out, reset everything back to the
      // original conditions before retrying with a wider margin. This should
      // ideally never happen under real circumstances.
      for (OutputSection *sec : ctx.outputSections)
        sec->chunks = sec->origChunks;
      unwoundThunks.clear();
      pdata = imagePdata;
      margin *= 2;
    }

    // Try adding thunks everywhere where it is needed, with a margin
    // to avoid things going out of range due to the added thunks.
    bool addressesChanged = false;
    {
      llvm::TimeTraceScope timeScope3("Create thunks");
      for (OutputSection *sec : ctx.outputSections)
        addressesChanged |= createThunks(sec, margin);
    }
    if (errCount(ctx))
      return;
    // If the verification above thought we needed thunks, we should have
    // added some.
    assert(addressesChanged);
    (void)addressesChanged;

    // Recalculate the layout for the whole image (and verify the ranges at
    // the start of the next round). A thunk may put a site's target out of
    // its encoding's reach.
    do
      assignAddresses();
    while (relaxOnce(ctx));

    pass++;
  }
}

void Writer::writePEChecksum() {
  if (!ctx.config.writeCheckSum) {
    return;
  }

  llvm::TimeTraceScope timeScope("PE checksum");

  // https://docs.microsoft.com/en-us/windows/win32/debug/pe-format#checksum
  uint32_t *buf = (uint32_t *)buffer->getBufferStart();
  uint32_t size = (uint32_t)(buffer->getBufferSize());

  pe32_header *peHeader = (pe32_header *)((uint8_t *)buf + coffHeaderOffset +
                                          sizeof(coff_file_header));

  uint64_t sum = 0;
  uint32_t count = size;
  ulittle16_t *addr = (ulittle16_t *)buf;

  // The PE checksum algorithm, implemented as suggested in RFC1071
  while (count > 1) {
    sum += *addr++;
    count -= 2;
  }

  // Add left-over byte, if any
  if (count > 0)
    sum += *(unsigned char *)addr;

  // Fold 32-bit sum to 16 bits
  while (sum >> 16) {
    sum = (sum & 0xffff) + (sum >> 16);
  }

  sum += size;
  peHeader->CheckSum = sum;
}

// The main function of the writer.
void Writer::run() {
  {
    llvm::TimeTraceScope timeScope("Write PE");
    ScopedTimer t1(ctx.codeLayoutTimer);

    calculateStubDependentSizes();
    if (ctx.config.machine == ARM64X ||
        llvm::any_of(ctx.selections,
                     [](const Selection &s) { return s.body->isLive(); }))
      ctx.dynamicRelocs = make<DynamicRelocsChunk>();
    createImportTables();
    // A section that /coffsecttopdbstrm moves into the PDB holds no word.
    if (!ctx.config.sectionStreams.empty())
      for (Words &words : ctx.words)
        llvm::erase_if(words, [&](const Word &w) {
          auto *sc = dyn_cast_or_null<SectionChunk>(w.chunk);
          return sc && ctx.config.sectionStreams.contains(sc->getSectionName());
        });
    formRuns(ctx);
    createSections();
    appendImportThunks();
    // Import thunks must be added before the Control Flow Guard tables are
    // added.
    createMiscChunks();
    createExportTable();
    mergeSections();
    // The table of what the image keeps of the entities that images share
    // ends its read-only data, after what /merge moved there.
    if (Blob *offers = makeOfferTable(ctx))
      rdataSec->addChunk(offers);
    // The loader handles an image's TLS directory only on the path that binds
    // its imports, which it takes where the image states an import table or
    // an import address table. An image with a TLS directory and no import
    // states one zero word as its import address table.
    if (!importTableStart && !iatStart &&
        isa_and_nonnull<Defined>(ctx.symtab.findUnderscore("_tls_used"))) {
      iatStart = make<Blob>(
          ctx, ".rdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
          SmallVector<uint8_t, 8>(ctx.config.wordsize), ctx.config.wordsize);
      iatSize = iatStart->getSize();
      rdataSec->addChunk(iatStart);
    }
    sortECChunks();
    appendECImportTables();
    createDynamicRelocs();
    removeUnusedSections();
    layoutSections();
    dropEndJumps(ctx);
    // Base relocations move no section that the layout decides by, where
    // only discardable sections follow them, so they are made once from the
    // layout that stands.
    baserelsLate = std::all_of(llvm::find(ctx.outputSections, relocSec),
                               ctx.outputSections.end(), [](OutputSection *s) {
                                 return s->header.Characteristics &
                                        IMAGE_SCN_MEM_DISCARDABLE;
                               });
    finalizeAddresses();
    // Unwind records that the layout leaves the same are folded once it
    // stands, a packed word it makes too long takes a full record, and what
    // that moves is laid out again.
    while (foldTables(ctx) || expandPacked(ctx, rdataSec))
      finalizeAddresses();
    if (std::exchange(baserelsLate, false))
      assignAddresses();
    // Each RVA table counts its entries once the layout stands, and each
    // KCFI type's extent runs from the code range's start to past the last
    // entry of a member in the range, or is 0.
    for (auto &[table, counts] : rvaCounts) {
      size_t n = table->settle();
      for (DefinedAbsolute *count : counts)
        count->setVA(n);
    }
    // The types that the code range holds, each with how many of its
    // functions lie there, are what the import library states of it.
    uint64_t start = textSec->getRVA(),
             end = codeEnd ? codeEnd->getRVA()
                           : start + textSec->getVirtualSize();
    DenseMap<uint32_t, uint64_t> extents;
    for (auto &[id, members] : typeMembers)
      for (DefinedRegular *d : members)
        if (d->getRVA() < end) {
          uint64_t &extent = extents[id];
          extent = std::max<uint64_t>(extent, d->getRVA() - start + 1);
          if (ctx.codeTypes.empty() || ctx.codeTypes.back().first != id)
            ctx.codeTypes.push_back({id, 0});
          ++ctx.codeTypes.back().second;
        }
    llvm::sort(ctx.codeTypes);
    for (auto [sym, id] : typeExtents)
      sym->setVA(extents.lookup(id));
    if (boundSize)
      boundSize->setVA(textSec->getRVA() + textSec->getVirtualSize() -
                       boundStart->getRVA());
    removeEmptySections();
    assignOutputSectionIndices();
    setSectionPermissions();
    placeStartStopSymbols();
    // Each word is checked, and the image's own fill told of its words, once
    // every chunk knows its section and its address and the sections have
    // the permissions that /section gives them.
    if (iatEnd)
      iatSize = iatEnd->getRVA() + iatEnd->getSize() - iatStart->getRVA();
    placeCells(ctx);
    checkWords(ctx, iatStart ? iatStart->getRVA() : 0,
               iatStart ? iatStart->getRVA() + iatSize : 0);
    // The loader opens the import address table's pages while it binds and
    // restores the table's protection, which a section sharing them loses.
    OutputSection *first = iatStart ? ctx.getOutputSection(iatStart) : nullptr;
    for (OutputSection *os :
         first ? ArrayRef(ctx.outputSections) : ArrayRef<OutputSection *>())
      if (os->getRVA() < alignTo(iatStart->getRVA() + iatSize, pageSize) &&
          os->getRVA() + os->getVirtualSize() >
              alignDown(iatStart->getRVA(), pageSize) &&
          ((os->header.Characteristics ^ first->header.Characteristics) &
           (IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE)))
        Err(ctx) << "section " << os->name
                 << " shares the pages of the import address table, which "
                    "holds in-place import slots, with section "
                 << first->name << " but not its protection";
    writeFillList(ctx);
    setECSymbols();
    createSymbolAndStringTable();

    if (fileSize > UINT32_MAX)
      Fatal(ctx) << "image size (" << fileSize << ") "
                 << "exceeds maximum allowable size (" << UINT32_MAX << ")";

    openFile(ctx.config.outputFile);
    if (ctx.config.is64()) {
      writeHeader<pe32plus_header>();
    } else {
      writeHeader<pe32_header>();
    }
    writeSections();
    prepareLoadConfig();
    sortExceptionTables();

    // Fix up the alignment in the TLS Directory's characteristic field,
    // if a specific alignment value is needed
    if (tlsAlignment)
      ctx.forEachSymtab([&](SymbolTable &symtab) { fixTlsAlignment(symtab); });
  }

  if (!ctx.config.pdbPath.empty() && ctx.config.debug) {
    assert(buildId);
    createPDB(ctx, sectionTable, getFixupData(), buildId->buildId);
  }
  writeBuildId();

  writeLLDMapFile(ctx);
  writeMapFile(ctx);

  writePEChecksum();

  printSummary();

  if (errorCount())
    return;

  llvm::TimeTraceScope timeScope("Commit PE to disk");
  ScopedTimer t2(ctx.outputCommitTimer);
  if (auto e = buffer->commit())
    Fatal(ctx) << "failed to write output '" << buffer->getPath()
               << "': " << toString(std::move(e));
}

static StringRef getOutputSectionName(StringRef name, bool isMinGW) {
  StringRef s = name.split('$').first;
  if (!isMinGW)
    return s;

  // Treat a later period as a separator for MinGW, for sections like
  // ".ctors.01234".
  return s.substr(0, s.find('.', 1));
}

// For /order.
void Writer::sortBySectionOrder(std::vector<Chunk *> &chunks) {
  auto getPriority = [&](const Chunk *c) {
    if (auto *sec = dyn_cast<SectionChunk>(c)) {
      if (int order = chunkOrder.lookup(sec))
        return order;
      if (sec->sym)
        return ctx.config.order.lookup(sec->sym->getName());
    }
    return 0;
  };

  llvm::stable_sort(chunks, [=](const Chunk *a, const Chunk *b) {
    return getPriority(a) < getPriority(b);
  });
}

// Change the characteristics of existing PartialSections that belong to the
// section Name to Chars.
void Writer::fixPartialSectionChars(StringRef name, uint32_t chars) {
  for (auto it : partialSections) {
    PartialSection *pSec = it.second;
    StringRef curName = pSec->name;
    if (!curName.consume_front(name) ||
        (!curName.empty() && !curName.starts_with("$")))
      continue;
    if (pSec->characteristics == chars)
      continue;
    PartialSection *destSec = createPartialSection(pSec->name, chars);
    destSec->chunks.insert(destSec->chunks.end(), pSec->chunks.begin(),
                           pSec->chunks.end());
    pSec->chunks.clear();
  }
}

// Sort concrete section chunks from GNU import libraries.
//
// GNU binutils doesn't use short import files, but instead produces import
// libraries that consist of object files, with section chunks for the .idata$*
// sections. These are linked just as regular static libraries. Each import
// library consists of one header object, one object file for every imported
// symbol, and one trailer object. In order for the .idata tables/lists to
// be formed correctly, the section chunks within each .idata$* section need
// to be grouped by library, and sorted alphabetically within each library
// (which makes sure the header comes first and the trailer last).
bool Writer::fixGnuImportChunks() {
  uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;

  // Make sure all .idata$* section chunks are mapped as RDATA in order to
  // be sorted into the same sections as our own synthesized .idata chunks.
  fixPartialSectionChars(".idata", rdata);

  bool hasIdata = false;
  // Sort all .idata$* chunks, grouping chunks from the same library,
  // with alphabetical ordering of the object files within a library.
  for (auto it : partialSections) {
    PartialSection *pSec = it.second;
    if (!pSec->name.starts_with(".idata"))
      continue;

    if (!pSec->chunks.empty())
      hasIdata = true;
    llvm::stable_sort(pSec->chunks, [&](Chunk *s, Chunk *t) {
      SectionChunk *sc1 = dyn_cast<SectionChunk>(s);
      SectionChunk *sc2 = dyn_cast<SectionChunk>(t);
      if (!sc1 || !sc2) {
        // if SC1, order them ascending. If SC2 or both null,
        // S is not less than T.
        return sc1 != nullptr;
      }
      // Make a string with "libraryname/objectfile" for sorting, achieving
      // both grouping by library and sorting of objects within a library,
      // at once.
      std::string key1 =
          (sc1->file->parentName + "/" + sc1->file->getName()).str();
      std::string key2 =
          (sc2->file->parentName + "/" + sc2->file->getName()).str();
      return key1 < key2;
    });
  }
  return hasIdata;
}

// Add generated idata chunks, for imported symbols and DLLs, and a
// terminator in .idata$2.
void Writer::addSyntheticIdata() {
  uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  idata.create(ctx);

  // Add the .idata content in the right section groups, to allow
  // chunks from other linked in object files to be grouped together.
  // See Microsoft PE/COFF spec 5.4 for details.
  auto add = [&](StringRef n, std::vector<Chunk *> &v) {
    PartialSection *pSec = createPartialSection(n, rdata);
    pSec->chunks.insert(pSec->chunks.end(), v.begin(), v.end());
  };

  // The loader assumes a specific order of data.
  // Add each type in the correct order.
  add(".idata$2", idata.dirs);
  add(".idata$4", idata.lookups);
  add(".idata$5", idata.addresses);
  if (!idata.hints.empty())
    add(".idata$6", idata.hints);
  add(".idata$7", idata.dllNames);
  if (!idata.auxIat.empty())
    add(".idata$9", idata.auxIat);
  if (!idata.auxIatCopy.empty())
    add(".idata$a", idata.auxIatCopy);
}

void Writer::appendECImportTables() {
  if (!isArm64EC(ctx.config.machine))
    return;

  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;

  // IAT is always placed at the beginning of .rdata section and its size
  // is aligned to 4KB. Insert it here, after all merges all done.
  if (PartialSection *importAddresses = findPartialSection(".idata$5", rdata)) {
    if (!rdataSec->chunks.empty())
      rdataSec->chunks.front()->setAlignment(
          std::max(0x1000u, rdataSec->chunks.front()->getAlignment()));
    iatSize = alignTo(iatSize, 0x1000);

    rdataSec->chunks.insert(rdataSec->chunks.begin(),
                            importAddresses->chunks.begin(),
                            importAddresses->chunks.end());
    rdataSec->contribSections.insert(rdataSec->contribSections.begin(),
                                     importAddresses);
  }

  // The auxiliary IAT is always placed at the end of the .rdata section
  // and is aligned to 4KB.
  if (PartialSection *auxIat = findPartialSection(".idata$9", rdata)) {
    auxIat->chunks.front()->setAlignment(0x1000);
    rdataSec->chunks.insert(rdataSec->chunks.end(), auxIat->chunks.begin(),
                            auxIat->chunks.end());
    rdataSec->addContributingPartialSection(auxIat);
  }

  if (!delayIdata.getAuxIat().empty()) {
    delayIdata.getAuxIat().front()->setAlignment(0x1000);
    rdataSec->chunks.insert(rdataSec->chunks.end(),
                            delayIdata.getAuxIat().begin(),
                            delayIdata.getAuxIat().end());
  }
}

// Locate the first Chunk and size of the import directory list and the
// IAT.
void Writer::locateImportTables() {
  uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;

  if (PartialSection *importDirs = findPartialSection(".idata$2", rdata)) {
    if (!importDirs->chunks.empty())
      importTableStart = importDirs->chunks.front();
    for (Chunk *c : importDirs->chunks)
      importTableSize += c->getSize();
  }

  // Read-only sections that hold a word the loader binds lead the tables,
  // where the image has them. Words the loader binds lie among the tables,
  // whose span the layout then decides.
  if (PartialSection *importAddresses = findPartialSection(".idata$5", rdata)) {
    if (!iatStart && !importAddresses->chunks.empty())
      iatStart = importAddresses->chunks.front();
    if (!ctx.words[size_t(WordWriter::Loader)].empty()) {
      if (!importAddresses->chunks.empty())
        iatEnd = importAddresses->chunks.back();
    } else {
      for (Chunk *c : importAddresses->chunks)
        iatSize += c->getSize();
    }
  }
}

// Return whether a SectionChunk's suffix (the dollar and any trailing
// suffix) should be removed and sorted into the main suffixless
// PartialSection.
static bool shouldStripSectionSuffix(SectionChunk *sc, StringRef name,
                                     bool isMinGW) {
  // On MinGW, comdat groups are formed by putting the comdat group name
  // after the '$' in the section name. For .eh_frame$<symbol>, that must
  // still be sorted before the .eh_frame trailer from crtend.o, thus just
  // strip the section name trailer. For other sections, such as
  // .tls$$<symbol> (where non-comdat .tls symbols are otherwise stored in
  // ".tls$"), they must be strictly sorted after .tls. And for the
  // hypothetical case of comdat .CRT$XCU, we definitely need to keep the
  // suffix for sorting. Thus, to play it safe, only strip the suffix for
  // the standard sections.
  if (!isMinGW)
    return false;
  if (!sc || !sc->isCOMDAT())
    return false;
  return name.starts_with(".text$") || name.starts_with(".data$") ||
         name.starts_with(".rdata$") || name.starts_with(".pdata$") ||
         name.starts_with(".xdata$") || name.starts_with(".eh_frame$");
}

void Writer::sortSections() {
  // An image of typed objects keeps the order by section, whose symbol may
  // name none or share its name; any other image by that symbol's name.
  if (!ctx.config.callGraphProfile.empty() || ctx.typedImage)
    for (auto [sc, order] : computeCallGraphProfileOrder(ctx)) {
      if (ctx.typedImage)
        chunkOrder[sc] = order;
      else if (DefinedRegular *sym = sc->sym)
        ctx.config.order[sym->getName()] = order;
    }
  // The thread-local template keeps the order in which its offsets were
  // fixed into the code that reaches it.
  if (!ctx.config.order.empty() || !chunkOrder.empty())
    for (auto it : partialSections)
      if (ctx.tlsTemplate.empty() || it.second->name != ".tls")
        sortBySectionOrder(it.second->chunks);
}

void Writer::calculateStubDependentSizes() {
  // An override table follows the DOS header's fields: eight slots, its
  // header and the slots from the ninth on. The DOS program follows it on a
  // paragraph, where the DOS header's size says it is.
  if (Blob *anchor = ctx.overrideAnchor)
    dosHeaderSize = alignTo(
        OverrideTableOffset + OverrideTableHeaderSize +
            8 * std::max<uint32_t>(read16le(anchor->data.data() + 6), 8),
        16);
  if (ctx.config.dosStub)
    dosStubSize = alignTo(ctx.config.dosStub->getBufferSize(), 8);
  else
    dosStubSize = dosHeaderSize + sizeof(dosProgram);

  coffHeaderOffset = dosStubSize + sizeof(PEMagic);
  peHeaderOffset = coffHeaderOffset + sizeof(coff_file_header);
  dataDirOffset64 = peHeaderOffset + sizeof(pe32plus_header);
}

// Whether a chunk of pSec holds a word the loader binds and keeps its place.
static bool holdsLoaderWord(const COFFLinkerContext &ctx,
                            const PartialSection *pSec) {
  return llvm::any_of(pSec->chunks, [&](const Chunk *c) {
    return ctx.wordChunks.lookup(c) == WordWriter::Loader &&
           !getWordSection(ctx, c);
  });
}

// Create output section objects and add them to OutputSections.
void Writer::createSections() {
  llvm::TimeTraceScope timeScope("Output sections");
  // First, create the builtin sections.
  const uint32_t data = IMAGE_SCN_CNT_INITIALIZED_DATA;
  const uint32_t bss = IMAGE_SCN_CNT_UNINITIALIZED_DATA;
  const uint32_t code = IMAGE_SCN_CNT_CODE;
  const uint32_t discardable = IMAGE_SCN_MEM_DISCARDABLE;
  const uint32_t r = IMAGE_SCN_MEM_READ;
  const uint32_t w = IMAGE_SCN_MEM_WRITE;
  const uint32_t x = IMAGE_SCN_MEM_EXECUTE;

  SmallDenseMap<std::pair<StringRef, uint32_t>, OutputSection *> sections;
  auto createSection = [&](StringRef name, uint32_t outChars) {
    OutputSection *&sec = sections[{name, outChars}];
    if (!sec) {
      sec = make<OutputSection>(name, outChars);
      ctx.outputSections.push_back(sec);
    }
    return sec;
  };

  // Try to match the section order used by link.exe.
  textSec = createSection(".text", code | r | x);
  if (isArm64EC(ctx.config.machine)) {
    wowthkSec = createSection(".wowthk", code | r | x);
    hexpthkSec = createSection(".hexpthk", code | r | x);
  }
  bssSec = createSection(".bss", bss | r | w);
  rdataSec = createSection(".rdata", data | r);
  createSection(".sealed", data | r);
  buildidSec = createSection(".buildid", data | r);
  cvinfoSec = createSection(".cvinfo", data | r);
  dataSec = createSection(".data", data | r | w);
  pdataSec = createSection(".pdata", data | r);
  idataSec = createSection(".idata", data | r);
  edataSec = createSection(".edata", data | r);
  createSection(OverrideAnchorSection, data | r);
  // A .didat that holds the IAT stays writable: the delay-load helper fails
  // otherwise.
  if (!delayIdata.empty())
    delayIatPlacement = getDelayIatPlacement(ctx);
  bool iatInDidat = delayIatPlacement == DelayIatPlacement::Didat;
  didatSec = createSection(".didat", data | r | (iatInDidat ? w : 0));
  if (isArm64EC(ctx.config.machine))
    a64xrmSec = createSection(".a64xrm", data | r);
  rsrcSec = createSection(".rsrc", data | r);
  relocSec = createSection(".reloc", data | discardable | r);
  ctorsSec = createSection(".ctors", data | r | w);
  dtorsSec = createSection(".dtors", data | r | w);

  // Then bin chunks by name and output characteristics.
  for (Chunk *c : ctx.driver.getChunks()) {
    auto *sc = dyn_cast<SectionChunk>(c);
    if (sc && !sc->live) {
      if (ctx.config.verbose)
        sc->printDiscardedMessage();
      continue;
    }
    if (auto *cc = dyn_cast<CommonChunk>(c)) {
      if (!cc->live)
        continue;
    }
    // A chunk that holds a word its writer binds beside others lies where
    // those words do, which is decided once the sections are in order.
    if (getWordSection(ctx, c))
      continue;
    StringRef name = c->getSectionName();
    // /coffsecttopdbstrm moves the section into the PDB, if there is one.
    if (sc && ctx.config.sectionStreams.contains(name))
      continue;
    if (shouldStripSectionSuffix(sc, name, ctx.config.mingw))
      name = name.split('$').first;

    // The thread-local template lies as it was laid out before the scan,
    // whose sites hold its offsets.
    if (sc && sc->getAux() && sc->getAux()->tlsOffset)
      continue;
    // The loader's, whose alignment the TLS directory states, lies as one
    // read-only run of .rdata in an image with a template of its own, as
    // link.exe lays it out.
    uint32_t chars = c->getOutputCharacteristics();
    if (isTlsChunk(c)) {
      tlsAlignment = std::max(tlsAlignment, c->getAlignment());
      if (!ctx.tlsTemplate.empty()) {
        name = saver().save(".rdata$" + name);
        chars = data | r;
      }
    }

    PartialSection *pSec = createPartialSection(name, chars);
    pSec->chunks.push_back(c);
    if (sc && sc->getAux())
      llvm::append_range(pSec->chunks, sc->getAux()->pads);
  }
  // The image's own template is read-only, and its header, the image's
  // PT_TLS, states its alignment as an object's section header does.
  if (!ctx.tlsTemplate.empty()) {
    uint32_t align = 1;
    for (SectionChunk *sc : ctx.tlsTemplate)
      align = std::max(align, sc->getAlignment());
    llvm::append_range(
        createPartialSection(".tls", data | r | (Log2_32(align) + 1) << 20)
            ->chunks,
        ctx.tlsTemplate);
  }
  // The bytes the link makes lie where their sections' names say, but the
  // stub of a function that nothing keeps, which goes with it.
  DenseSet<const Chunk *> deadStubs;
  for (const Selection &sel : ctx.selections)
    if (auto *d = dyn_cast_or_null<DefinedSynthetic>(sel.stub);
        d && !sel.body->isLive())
      deadStubs.insert(d->getChunk());
  for (Blob *b : ctx.blobs)
    if (!deadStubs.contains(b))
      createPartialSection(b->getSectionName(), b->getOutputCharacteristics())
          ->chunks.push_back(b);
  placedBlobs = ctx.blobs.size();

  fixPartialSectionChars(".rsrc", data | r);
  fixPartialSectionChars(".edata", data | r);
  if (iatInDidat)
    fixPartialSectionChars(".didat", data | r | w);
  // Even in non MinGW cases, we might need to link against GNU import
  // libraries.
  bool hasIdata = fixGnuImportChunks();
  if (!idata.empty())
    hasIdata = true;

  if (hasIdata)
    addSyntheticIdata();

  sortSections();

  // The chunks that move for their words follow what their sections already
  // hold, the import address tables among it, in the order of their words,
  // each with what follows it.
  // A chunk moves once, for the writer of its first word.
  Chunk *last = nullptr;
  for (size_t w = 0; w != numWriters; ++w)
    for (const Word &word : ctx.words[w])
      if (const char *name = getWordSection(ctx, word.chunk);
          name && word.chunk != last &&
          ctx.wordChunks.lookup(word.chunk) == WordWriter(w)) {
        last = word.chunk;
        PartialSection *pSec =
            createPartialSection(name, word.chunk->getOutputCharacteristics());
        pSec->chunks.push_back(word.chunk);
        if (auto *sc = dyn_cast<SectionChunk>(word.chunk); sc && sc->getAux())
          llvm::append_range(pSec->chunks, sc->getAux()->pads);
      }

  for (auto thunk : ctx.symtab.sameAddressThunks)
    wowthkSec->addChunk(thunk);

  // Then create an OutputSection for each section.
  // '$' and all following characters in input section names are
  // discarded when determining output section. So, .text$foo
  // contributes to .text, for example. See PE/COFF spec 3.2.
  SmallVector<OutputSection *, 2> wordOutputs;
  // In an image of typed objects the import address table directory ends
  // with the groups of .rdata where one holds a word the loader binds: every
  // group but the delay-load words' follows the tables, in its order.
  bool groupSlots =
      ctx.typedImage && llvm::any_of(partialSections, [&](const auto &it) {
        return it.second->name.starts_with(".rdata$") &&
               holdsLoaderWord(ctx, it.second);
      });
  size_t slotAt = 0;
  Chunk *slotEnd = nullptr;
  for (auto it : partialSections) {
    PartialSection *pSec = it.second;
    StringRef name = getOutputSectionName(pSec->name, ctx.config.mingw);
    uint32_t outChars = pSec->characteristics;

    if (name == ".CRT") {
      // In link.exe, there is a special case for the I386 target where .CRT
      // sections are treated as if they have output characteristics DATA | R if
      // their characteristics are DATA | R | W. This implements the same
      // special case for all architectures.
      outChars = data | r;

      Log(ctx) << "Processing section " << pSec->name << " -> " << name;

      sortCRTSectionChunks(pSec->chunks);
    }

    // ARM64EC has specific placement and alignment requirements for the IAT.
    // Delay adding its chunks until appendECImportTables.
    if (isArm64EC(ctx.config.machine) &&
        (pSec->name == ".idata$5" || pSec->name == ".idata$9"))
      continue;

    // In an image of typed objects the import address tables begin .rdata,
    // and so lie at the end of .text, where AArch64 code reaches an import's
    // pointer by one literal load within its megabyte. The partial sections
    // are in the order of their names, so the tables are .rdata's first.
    if (ctx.typedImage && pSec->name == ".idata$5")
      name = ".rdata";

    // The loader's thread-local template is its groups in the order of
    // their names; the image's own lies apart.
    if (auto *sc = pSec->chunks.empty()
                       ? nullptr
                       : dyn_cast<SectionChunk>(pSec->chunks.front());
        sc && isTlsChunk(sc) && !(sc->getAux() && sc->getAux()->tlsOffset)) {
      if (!ctx.tlsLoader[0])
        ctx.tlsLoader[0] = sc;
      ctx.tlsLoader[1] = sc;
    }

    OutputSection *sec = createSection(name, outChars);
    // The loader makes one span of the image writable while it binds, the
    // import address table directory. Any other read-only section with a
    // chunk that keeps its place and holds a word the loader binds lies just
    // before .rdata, and the directory begins with it, and ends with it where
    // the image has no import address table; one that /merge puts into
    // .rdata does not, and its word lies outside the directory.
    StringRef to = name;
    for (size_t n = 0;
         n != ctx.config.merge.size() && ctx.config.merge.count(to); ++n)
      to = ctx.config.merge.at(to);
    bool binds = holdsLoaderWord(ctx, pSec);
    bool follows = groupSlots && sec == rdataSec &&
                   pSec->name.starts_with(".rdata$") &&
                   pSec->name != ".rdata$~";
    for (Chunk *c : pSec->chunks)
      if (follows)
        sec->chunks.insert(sec->chunks.begin() + slotAt++, slotEnd = c);
      else
        sec->addChunk(c);
    if (pSec->name == ".idata$5" && sec == rdataSec)
      slotAt = rdataSec->chunks.size();
    if (binds && !(outChars & w) && sec != rdataSec && to != ".rdata" &&
        !llvm::is_contained(wordOutputs, sec))
      wordOutputs.push_back(sec);

    sec->addContributingPartialSection(pSec);
  }
  if (!wordOutputs.empty()) {
    llvm::erase_if(ctx.outputSections, [&](OutputSection *sec) {
      return llvm::is_contained(wordOutputs, sec);
    });
    ctx.outputSections.insert(llvm::find(ctx.outputSections, rdataSec),
                              wordOutputs.begin(), wordOutputs.end());
    iatStart = wordOutputs.front()->chunks.front();
    iatEnd = wordOutputs.back()->chunks.back();
  }

  if (hasIdata)
    locateImportTables();
  if (slotEnd)
    iatEnd = slotEnd;
  // The stack protector's word, which the loader writes as it maps the
  // image, lies on a page of the import address tables, so that the write
  // privatizes no other page: after them, or before them where they end one.
  Chunk *tablesEnd = iatEnd;
  if (PartialSection *p = findPartialSection(".idata$5", data | r);
      !tablesEnd && p && !p->chunks.empty())
    tablesEnd = p->chunks.back();
  if (auto *cookie = dyn_cast_or_null<DefinedRegular>(
          ctx.symtab.findUnderscore("__security_cookie"));
      cookie && ctx.typedImage && iatStart && tablesEnd) {
    std::vector<Chunk *> &rd = rdataSec->chunks;
    auto at = llvm::find(rd, cookie->getChunk());
    auto from = llvm::find(rd, iatStart), end = llvm::find(rd, tablesEnd);
    if (at != rd.end() && end != rd.end() && (at < from || at > end)) {
      uint64_t size = 0;
      for (auto i = from; i <= end && from != rd.end(); ++i)
        size += (*i)->getSize();
      Chunk *c = *at;
      rd.erase(at);
      rd.insert(size && size % 4096 == 0 ? llvm::find(rd, iatStart)
                                         : llvm::find(rd, tablesEnd) + 1,
                c);
    }
  }

  if (ctx.hybridSymtab) {
    if (OutputSection *sec = findSection(".CRT"))
      sec->splitECChunks();
  }

  // Finally, move some output sections to the end.
  auto sectionOrder = [&](const OutputSection *s) {
    // Move DISCARDABLE (or non-memory-mapped) sections to the end of file
    // because the loader cannot handle holes. Stripping can remove other
    // discardable ones than .reloc, which is first of them (created early).
    if (s->header.Characteristics & IMAGE_SCN_MEM_DISCARDABLE) {
      // Move discardable sections named .debug_ to the end, after other
      // discardable sections. Stripping only removes the sections named
      // .debug_* - thus try to avoid leaving holes after stripping.
      if (s->name.starts_with(".debug_"))
        return 3;
      return 2;
    }
    // .rsrc should come at the end of the non-discardable sections because its
    // size may change by the Win32 UpdateResources() function, causing
    // subsequent sections to move (see https://crbug.com/827082).
    if (s == rsrcSec)
      return 1;
    return 0;
  };
  llvm::stable_sort(ctx.outputSections,
                    [&](const OutputSection *s, const OutputSection *t) {
                      return sectionOrder(s) < sectionOrder(t);
                    });
}

void Writer::createMiscChunks() {
  llvm::TimeTraceScope timeScope("Misc chunks");
  Configuration *config = &ctx.config;

  for (MergeChunk *p : ctx.mergeChunkInstances) {
    if (p) {
      p->finalizeContents();
      rdataSec->addChunk(p);
    }
  }

  // Create thunks for locally-dllimported symbols.
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    if (!symtab.localImportChunks.empty()) {
      // The image holds the pointers that a site still reads, where the scan
      // decides, and one that is a writer's word lies among that writer's.
      for (Chunk *c : symtab.localImportChunks)
        if ((!ctx.scanDecides || cast<LocalImportChunk>(c)->live) &&
            !getWordSection(ctx, c))
          rdataSec->addChunk(c);
    }
  });

  // Create Debug Information Chunks
  if (config->mingw) {
    debugInfoSec = buildidSec;
  } else if (!config->mergeDebugDirectory) {
    debugInfoSec = cvinfoSec;
  } else {
    debugInfoSec = rdataSec;
  }
  if (config->buildIDHash != BuildIDHash::None || config->debug ||
      config->repro || config->cetCompat || config->cetCompatStrict ||
      config->cetCompatIpValidationRelaxed ||
      config->cetCompatDynamicApisInProcOnly || config->hotpatchCompat) {
    debugDirectory =
        make<DebugDirectoryChunk>(ctx, debugRecords, config->repro);
    debugDirectory->setAlignment(4);
    debugInfoSec->addChunk(debugDirectory);
  }

  if (config->debug || config->buildIDHash != BuildIDHash::None) {
    // Make a CVDebugRecordChunk even when /DEBUG:CV is not specified.  We
    // output a PDB no matter what, and this chunk provides the only means of
    // allowing a debugger to match a PDB and an executable.  So we need it even
    // if we're ultimately not going to write CodeView data to the PDB.
    buildId = make<CVDebugRecordChunk>(ctx);
    debugRecords.emplace_back(COFF::IMAGE_DEBUG_TYPE_CODEVIEW, buildId);
    ctx.forEachSymtab([&](SymbolTable &symtab) {
      if (Symbol *buildidSym = symtab.findUnderscore("__buildid"))
        replaceSymbol<DefinedSynthetic>(buildidSym, buildidSym->getName(),
                                        buildId, 4);
    });
  }

  uint16_t ex_characteristics_flags = 0;
  if (config->cetCompat)
    ex_characteristics_flags |= IMAGE_DLL_CHARACTERISTICS_EX_CET_COMPAT;
  if (config->cetCompatStrict)
    ex_characteristics_flags |=
        IMAGE_DLL_CHARACTERISTICS_EX_CET_COMPAT_STRICT_MODE;
  if (config->cetCompatIpValidationRelaxed)
    ex_characteristics_flags |=
        IMAGE_DLL_CHARACTERISTICS_EX_CET_SET_CONTEXT_IP_VALIDATION_RELAXED_MODE;
  if (config->cetCompatDynamicApisInProcOnly)
    ex_characteristics_flags |=
        IMAGE_DLL_CHARACTERISTICS_EX_CET_DYNAMIC_APIS_ALLOW_IN_PROC_ONLY;
  if (config->hotpatchCompat)
    ex_characteristics_flags |=
        IMAGE_DLL_CHARACTERISTICS_EX_HOTPATCH_COMPATIBLE;

  if (ex_characteristics_flags) {
    debugRecords.emplace_back(
        COFF::IMAGE_DEBUG_TYPE_EX_DLLCHARACTERISTICS,
        make<ExtendedDllCharacteristicsChunk>(ex_characteristics_flags));
  }

  // Align and add each chunk referenced by the debug data directory.
  for (std::pair<COFF::DebugType, Chunk *> r : debugRecords) {
    r.second->setAlignment(4);
    debugInfoSec->addChunk(r.second);
  }

  // Create SEH table. x86-only.
  if (config->safeSEH)
    createSEHTable();

  // Create /guard:cf tables if requested.
  createGuardCFTables();
  placeBlobs();

  createECChunks();

  if (config->autoImport || ctx.typedImage)
    createRuntimePseudoRelocs();

  if (config->mingw) {
    insertCtorDtorSymbols();
    insertBssDataStartEndSymbols();
  }
}

// Create .idata section for the DLL-imported symbol table.
// The format of this section is inherently Windows-specific.
// IdataContents class abstracted away the details for us,
// so we just let it create chunks and add them to the section.
void Writer::createImportTables() {
  llvm::TimeTraceScope timeScope("Import tables");
  // Initialize DLLOrder so that import entries are ordered in
  // the same order as in the command line. (That affects DLL
  // initialization order, and this ordering is MSVC-compatible.)
  for (ImportFile *file : ctx.importFileInstances) {
    // An import that the image binds by name as it starts has its pointer
    // among what the image writes then, and no entry of a table.
    if (!file->live || file->getWriter() == WordWriter::Fill)
      continue;

    std::string dll = StringRef(file->dllName).lower();
    ctx.config.dllOrder.try_emplace(dll, ctx.config.dllOrder.size());

    if (file->impSym && !isa<DefinedImportData>(file->impSym))
      Fatal(ctx) << file->symtab.printSymbol(file->impSym) << " was replaced";
    DefinedImportData *impSym = cast_or_null<DefinedImportData>(file->impSym);
    if (file->getWriter() == WordWriter::Delay) {
      if (!file->thunkSym)
        Fatal(ctx) << "cannot delay-load " << toString(file)
                   << " due to import of data: "
                   << file->symtab.printSymbol(impSym);
      delayIdata.add(impSym);
    } else {
      idata.add(impSym);
    }
  }
}

void Writer::appendImportThunks() {
  if (ctx.importFileInstances.empty())
    return;

  llvm::TimeTraceScope timeScope("Import thunks");
  for (ImportFile *file : ctx.importFileInstances) {
    if (!file->live)
      continue;

    if (file->thunkSym) {
      if (!isa<DefinedImportThunk>(file->thunkSym))
        Fatal(ctx) << file->symtab.printSymbol(file->thunkSym)
                   << " was replaced";
      auto *chunk = cast<DefinedImportThunk>(file->thunkSym)->getChunk();
      if (chunk->live)
        textSec->addChunk(chunk);
    }

    if (file->auxThunkSym) {
      if (!isa<DefinedImportThunk>(file->auxThunkSym))
        Fatal(ctx) << file->symtab.printSymbol(file->auxThunkSym)
                   << " was replaced";
      auto *chunk = cast<DefinedImportThunk>(file->auxThunkSym)->getChunk();
      if (chunk->live)
        textSec->addChunk(chunk);
    }

    if (file->impchkThunk)
      textSec->addChunk(file->impchkThunk);
  }

  if (!delayIdata.empty()) {
    delayIdata.create();
    bool iatInDidat = delayIatPlacement == DelayIatPlacement::Didat;
    for (Chunk *c : delayIdata.getChunks())
      (iatInDidat ? rdataSec : didatSec)->addChunk(c);
    for (Chunk *c : delayIdata.getModuleHandles())
      dataSec->addChunk(c);
    // The loader reopens only the IAT's pages, so in .didat it comes first
    // and input .didat starts on a page of its own.
    ArrayRef<Chunk *> iat = delayIdata.getAddresses();
    std::vector<Chunk *> &to =
        (iatInDidat                                      ? didatSec
         : delayIatPlacement == DelayIatPlacement::Idata ? idataSec
                                                         : dataSec)
            ->chunks;
    if (iatInDidat && !to.empty())
      to.front()->setAlignment(std::max(0x1000u, to.front()->getAlignment()));
    to.insert(iatInDidat ? to.begin() : to.end(), iat.begin(), iat.end());
    for (Chunk *c : delayIdata.getCodeChunks())
      textSec->addChunk(c);
    for (Chunk *c : delayIdata.getCodePData())
      pdataSec->addChunk(c);
    for (Chunk *c : delayIdata.getAuxIatCopy())
      rdataSec->addChunk(c);
    for (Chunk *c : delayIdata.getCodeUnwindInfo())
      rdataSec->addChunk(c);
  }
}

void Writer::createExportTable() {
  llvm::TimeTraceScope timeScope("Export table");
  if (!edataSec->chunks.empty()) {
    // Allow using a custom built export table from input object files, instead
    // of having the linker synthesize the tables.
    if (!ctx.hybridSymtab) {
      ctx.symtab.edataStart = edataSec->chunks.front();
      ctx.symtab.edataEnd = edataSec->chunks.back();
    } else {
      // On hybrid target, split EC and native chunks.
      llvm::stable_sort(edataSec->chunks, [=](const Chunk *a, const Chunk *b) {
        return (a->getMachine() != ARM64) < (b->getMachine() != ARM64);
      });

      for (auto chunk : edataSec->chunks) {
        if (chunk->getMachine() != ARM64) {
          ctx.symtab.edataStart = chunk;
          ctx.symtab.edataEnd = edataSec->chunks.back();
          break;
        }

        if (!ctx.hybridSymtab->edataStart)
          ctx.hybridSymtab->edataStart = chunk;
        ctx.hybridSymtab->edataEnd = chunk;
      }
    }
  }
  ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
    if (symtab.edataStart) {
      if (symtab.hadExplicitExports)
        Warn(ctx) << "literal .edata sections override exports";
    } else if (!symtab.exports.empty()) {
      std::vector<Chunk *> edataChunks;
      createEdataChunks(symtab, edataChunks);
      for (Chunk *c : edataChunks)
        edataSec->addChunk(c);
      symtab.edataStart = edataChunks.front();
      symtab.edataEnd = edataChunks.back();
    }

    // Warn on exported deleting destructor.
    for (auto e : symtab.exports)
      if (e.sym && e.sym->getName().starts_with("??_G"))
        Warn(ctx) << "export of deleting dtor: " << toString(ctx, *e.sym);
  });
}

void Writer::removeUnusedSections() {
  llvm::TimeTraceScope timeScope("Remove unused sections");
  // Remove sections that we can be sure won't get content, to avoid
  // allocating space for their section headers.
  auto isUnused = [this](OutputSection *s) {
    if (s == relocSec)
      return false; // This section is populated later.
    // MergeChunks have zero size at this point, as their size is finalized
    // later. Only remove sections that have no Chunks at all.
    return s->chunks.empty();
  };
  llvm::erase_if(ctx.outputSections, isUnused);
}

void Writer::layoutSections() {
  llvm::TimeTraceScope timeScope("Layout sections");
  if (ctx.config.sectionOrder.empty())
    return;

  llvm::stable_sort(ctx.outputSections,
                    [this](const OutputSection *a, const OutputSection *b) {
                      auto itA = ctx.config.sectionOrder.find(a->name.str());
                      auto itB = ctx.config.sectionOrder.find(b->name.str());
                      bool aInOrder = itA != ctx.config.sectionOrder.end();
                      bool bInOrder = itB != ctx.config.sectionOrder.end();

                      // Put unspecified sections after all specified sections
                      if (aInOrder && bInOrder) {
                        return itA->second < itB->second;
                      } else if (aInOrder && !bInOrder) {
                        return true; // ordered sections come before unordered
                      } else {
                        // (!aInOrder && bInOrder): unordered comes after
                        // ordered
                        // (!aInOrder && !bInOrder): both unspecified, preserve
                        // the original order
                        return false;
                      }
                    });
}

// The Windows loader doesn't seem to like empty sections,
// so we remove them if any.
void Writer::removeEmptySections() {
  llvm::TimeTraceScope timeScope("Remove empty sections");
  auto isEmpty = [](OutputSection *s) { return s->getVirtualSize() == 0; };
  llvm::erase_if(ctx.outputSections, isEmpty);
}

void Writer::assignOutputSectionIndices() {
  llvm::TimeTraceScope timeScope("Output sections indices");
  // Assign final output section indices, and assign each chunk to its output
  // section.
  uint32_t idx = 1;
  for (OutputSection *os : ctx.outputSections) {
    os->sectionIndex = idx;
    for (Chunk *c : os->chunks)
      c->setOutputSectionIdx(idx);
    ++idx;
  }

  // Merge chunks are containers of chunks, so assign those an output section
  // too.
  for (MergeChunk *mc : ctx.mergeChunkInstances)
    if (mc)
      for (SectionChunk *sc : mc->sections)
        if (sc && sc->live)
          sc->setOutputSectionIdx(mc->getOutputSectionIdx());
}

std::optional<coff_symbol16> Writer::createSymbol(Defined *def) {
  coff_symbol16 sym;
  switch (def->kind()) {
  case Symbol::DefinedAbsoluteKind: {
    auto *da = dyn_cast<DefinedAbsolute>(def);
    // Note: COFF symbol can only store 32-bit values, so 64-bit absolute
    // values will be truncated.
    sym.Value = da->getVA();
    sym.SectionNumber = IMAGE_SYM_ABSOLUTE;
    break;
  }
  default: {
    // Don't write symbols that won't be written to the output to the symbol
    // table.
    // We also try to write DefinedSynthetic as a normal symbol. Some of these
    // symbols do point to an actual chunk, like __safe_se_handler_table. Others
    // like __ImageBase are outside of sections and thus cannot be represented.
    Chunk *c = def->getChunk();
    if (!c)
      return std::nullopt;
    OutputSection *os = ctx.getOutputSection(c);
    if (!os)
      return std::nullopt;
    // Nor one in bytes that the image leaves out.
    if (auto *d = dyn_cast<DefinedRegular>(def);
        d && d->getValue() < c->leftOut)
      return std::nullopt;

    sym.Value = def->getRVA() - os->getRVA();
    sym.SectionNumber = os->sectionIndex;
    break;
  }
  }

  // Symbols that are runtime pseudo relocations don't point to the actual
  // symbol data itself (as they are imported), but points to the IAT entry
  // instead. Avoid emitting them to the symbol table, as they can confuse
  // debuggers.
  if (def->isRuntimePseudoReloc)
    return std::nullopt;

  StringRef name = def->getName();
  if (name.size() > COFF::NameSize) {
    sym.Name.Offset.Zeroes = 0;
    sym.Name.Offset.Offset = 0; // Filled in later.
    strtab.add(name);
  } else {
    memset(sym.Name.ShortName, 0, COFF::NameSize);
    memcpy(sym.Name.ShortName, name.data(), name.size());
  }

  if (auto *d = dyn_cast<DefinedCOFF>(def)) {
    COFFSymbolRef ref = d->getCOFFSymbol();
    // An object's symbol states its visibility beside its type, which an
    // image's symbol table has no place for.
    sym.Type =
        ref.getType() & ~(SymbolVisibilityBits | SymbolVisibilityReserved);
    sym.StorageClass = ref.getStorageClass();
  } else if (def->kind() == Symbol::DefinedImportThunkKind) {
    sym.Type = (IMAGE_SYM_DTYPE_FUNCTION << SCT_COMPLEX_TYPE_SHIFT) |
               IMAGE_SYM_TYPE_NULL;
    sym.StorageClass = IMAGE_SYM_CLASS_EXTERNAL;
  } else {
    sym.Type = IMAGE_SYM_TYPE_NULL;
    sym.StorageClass = IMAGE_SYM_CLASS_EXTERNAL;
  }
  sym.NumberOfAuxSymbols = 0;
  return sym;
}

void Writer::createSymbolAndStringTable() {
  llvm::TimeTraceScope timeScope("Symbol and string table");
  // PE/COFF images are limited to 8 byte section names. Longer names can be
  // supported by writing a non-standard string table, but this string table is
  // not mapped at runtime and the long names will therefore be inaccessible.
  // link.exe always truncates section names to 8 bytes, whereas binutils always
  // preserves long section names via the string table. LLD adopts a hybrid
  // solution where discardable sections have long names preserved and
  // non-discardable sections have their names truncated, to ensure that any
  // section which is mapped at runtime also has its name mapped at runtime.
  SmallVector<OutputSection *> longNameSections;
  for (OutputSection *sec : ctx.outputSections) {
    if (sec->name.size() <= COFF::NameSize)
      continue;
    if ((sec->header.Characteristics & IMAGE_SCN_MEM_DISCARDABLE) == 0)
      continue;
    if (ctx.config.warnLongSectionNames) {
      Warn(ctx)
          << "section name " << sec->name
          << " is longer than 8 characters and will use a non-standard string "
             "table";
    }
    // Put the section name in the begin of strtab so that its offset is less
    // than Max7DecimalOffset otherwise lldb/gdb will not read it.
    strtab.add(sec->name, /*Priority=*/UINT8_MAX);
    longNameSections.push_back(sec);
  }

  std::vector<std::pair<size_t, StringRef>> longNameSymbols;
  if (ctx.config.writeSymtab) {
    for (ObjFile *file : ctx.objFileInstances) {
      for (Symbol *b : file->getSymbols()) {
        auto *d = dyn_cast_or_null<Defined>(b);
        if (!d || d->writtenToSymtab)
          continue;
        d->writtenToSymtab = true;
        if (auto *dc = dyn_cast_or_null<DefinedCOFF>(d)) {
          COFFSymbolRef symRef = dc->getCOFFSymbol();
          if (symRef.isSectionDefinition() ||
              symRef.getStorageClass() == COFF::IMAGE_SYM_CLASS_LABEL)
            continue;
        }

        if (std::optional<coff_symbol16> sym = createSymbol(d)) {
          if (d->getName().size() > COFF::NameSize)
            longNameSymbols.emplace_back(outputSymtab.size(), d->getName());
          outputSymtab.push_back(*sym);
        }

        if (auto *dthunk = dyn_cast<DefinedImportThunk>(d)) {
          if (!dthunk->wrappedSym->writtenToSymtab) {
            dthunk->wrappedSym->writtenToSymtab = true;
            if (std::optional<coff_symbol16> sym =
                    createSymbol(dthunk->wrappedSym)) {
              if (dthunk->wrappedSym->getName().size() > COFF::NameSize)
                longNameSymbols.emplace_back(outputSymtab.size(),
                                             dthunk->wrappedSym->getName());
              outputSymtab.push_back(*sym);
            }
          }
        }
      }
    }
  }

  if (outputSymtab.empty() && strtab.empty())
    return;

  strtab.finalize();
  for (OutputSection *sec : longNameSections)
    sec->setStringTableOff(strtab.getOffset(sec->name));
  for (auto P : longNameSymbols) {
    coff_symbol16 &sym = outputSymtab[P.first];
    sym.Name.Offset.Offset = strtab.getOffset(P.second);
  }

  // We position the symbol table to be adjacent to the end of the last section.
  uint64_t fileOff = fileSize;
  pointerToSymbolTable = fileOff;
  fileOff += outputSymtab.size() * sizeof(coff_symbol16);
  fileOff += strtab.getSize();
  fileSize = alignTo(fileOff, ctx.config.fileAlign);
}

StringRef Writer::getMergeDestination(StringRef fromSection,
                                      StringRef toSection) {
  StringSet<> names;
  while (true) {
    if (!names.insert(toSection).second)
      Fatal(ctx) << "/merge: cycle found for section '" << fromSection << "'";
    auto i = ctx.config.merge.find(toSection);
    if (i == ctx.config.merge.end())
      break;
    toSection = i->second;
  }
  return toSection;
}

void Writer::mergeSection(const std::map<StringRef, StringRef>::value_type &p) {
  if (p.first == p.second)
    return;

  StringRef toSection = getMergeDestination(p.first, p.second);

  OutputSection *from = findSection(p.first);
  OutputSection *to = findSection(toSection);
  if (!from)
    return;
  if (!to) {
    from->name = toSection;
    return;
  }
  to->merge(from);
}

void Writer::mergeSections() {
  llvm::TimeTraceScope timeScope("Merge sections");
  if (!pdataSec->chunks.empty()) {
    if (isArm64EC(ctx.config.machine)) {
      // On ARM64EC .pdata may contain both ARM64 and X64 data. Split them by
      // sorting and store their regions separately.
      llvm::stable_sort(pdataSec->chunks, [=](const Chunk *a, const Chunk *b) {
        return (a->getMachine() == AMD64) < (b->getMachine() == AMD64);
      });

      for (auto chunk : pdataSec->chunks) {
        if (chunk->getMachine() == AMD64) {
          hybridPdata.first = chunk;
          hybridPdata.last = pdataSec->chunks.back();
          break;
        }

        if (!pdata.first)
          pdata.first = chunk;
        pdata.last = chunk;
      }
    } else {
      pdata.first = pdataSec->chunks.front();
      pdata.last = pdataSec->chunks.back();
    }
  }

  // A .didat that holds the IAT stays its own section, and so does each
  // section that a typed image keeps whole.
  for (auto &p : ctx.config.merge) {
    bool own = false;
    for (StringRef name : {p.first, p.second})
      if (const char *why = getOwnSection(name)) {
        Err(ctx) << "/merge: cannot merge '" << name
                 << "' with any section: it " << why;
        own = true;
      }
    if (p.first != ".bss" && !own &&
        !(p.first == ".didat" && delayIatPlacement == DelayIatPlacement::Didat))
      mergeSection(p);
  }

  // Because .bss contains all zeros, it should be merged at the end of
  // whatever section it is being merged into (usually .data) so that the image
  // need not actually contain all of the zeros.
  auto it = ctx.config.merge.find(".bss");
  if (it != ctx.config.merge.end()) {
    // Resolve the final merge target name following the chain.
    StringRef toSection = getMergeDestination(it->first, it->second);
    // Don't merge .bss into a shared section. MSVC link.exe keeps .bss
    // separate when the target has IMAGE_SCN_MEM_SHARED, preventing unexpected
    // sharing across processes.
    auto secIt = ctx.config.section.find(toSection);
    if (secIt == ctx.config.section.end() ||
        !(secIt->second & IMAGE_SCN_MEM_SHARED))
      mergeSection({it->first, toSection});
  }
}

// EC targets may have chunks of various architectures mixed together at this
// point. Group code chunks of the same architecture together by sorting chunks
// by their EC range type.
void Writer::sortECChunks() {
  if (!isArm64EC(ctx.config.machine))
    return;

  for (OutputSection *sec : ctx.outputSections) {
    if (sec->isCodeSection())
      llvm::stable_sort(sec->chunks, [=](const Chunk *a, const Chunk *b) {
        std::optional<chpe_range_type> aType = a->getArm64ECRangeType(),
                                       bType = b->getArm64ECRangeType();
        return bType && (!aType || *aType < *bType);
      });
  }
}

// Visits all sections to assign incremental, non-overlapping RVAs and
// file offsets.
void Writer::assignAddresses() {
  llvm::TimeTraceScope timeScope("Assign addresses");
  Configuration *config = &ctx.config;

  // We need to create EC code map so that ECCodeMapChunk knows its size.
  // We do it here to make sure that we account for range extension chunks.
  createECCodeMap();

  sizeOfHeaders = dosStubSize + sizeof(PEMagic) + sizeof(coff_file_header) +
                  sizeof(data_directory) * numberOfDataDirectory +
                  sizeof(coff_section) * ctx.outputSections.size();
  sizeOfHeaders +=
      config->is64() ? sizeof(pe32plus_header) : sizeof(pe32_header);
  sizeOfHeaders = alignTo(sizeOfHeaders, config->fileAlign);
  fileSize = sizeOfHeaders;

  // The first page is kept unmapped.
  uint64_t rva = alignTo(sizeOfHeaders, config->align);

  for (OutputSection *sec : ctx.outputSections) {
    llvm::TimeTraceScope timeScope("Section: ", sec->name);
    if (sec == relocSec && !baserelsLate) {
      sec->chunks.clear();
      addBaserels();
      if (ctx.dynamicRelocs) {
        // The kernel's fields lie where this layout puts them. Windows reads
        // no dynamic relocations at the start of .reloc, so an image with no
        // base relocations has an empty block of them first.
        ctx.dynamicRelocs->functionOverrides = makeSelections(ctx);
        if (sec->chunks.empty())
          sec->addChunk(make<BaserelChunk>(0, nullptr, nullptr));
        ctx.dynamicRelocs->finalize();
        relocSec->addChunk(ctx.dynamicRelocs);
      }
    }
    uint64_t rawSize = 0, virtualSize = 0;
    sec->header.VirtualAddress = rva;

    // If /FUNCTIONPADMIN is used, functions are padded in order to create a
    // hotpatchable image. As in link.exe, /nofunctionpadsection acts only
    // beside a /section.
    uint32_t padding =
        sec->isCodeSection() &&
                (config->section.empty() ||
                 !config->noFunctionPadSections.contains(sec->name))
            ? config->functionPadMin
            : 0;
    std::optional<chpe_range_type> prevECRange;

    for (Chunk *c : sec->chunks) {
      uint64_t end = virtualSize;
      // Alignment EC code range baudaries.
      if (isArm64EC(ctx.config.machine) && sec->isCodeSection()) {
        std::optional<chpe_range_type> rangeType = c->getArm64ECRangeType();
        if (rangeType != prevECRange) {
          virtualSize = alignTo(virtualSize, 4096);
          prevECRange = rangeType;
        }
      }
      if (padding && c->isHotPatchable())
        virtualSize += padding;
      // If chunk has EC entry thunk, reserve a space for an offset to the
      // thunk.
      if (c->getEntryThunk())
        virtualSize += sizeof(uint32_t);
      // What the chunk leaves out lies over the end of what precedes it,
      // where nothing is reserved between the two; elsewhere it is kept.
      if (virtualSize == end && end >= c->leftOut)
        virtualSize -= c->leftOut;
      else
        c->leftOut = 0;
      virtualSize = alignTo(virtualSize, c->getAlignment());
      // A chunk barred from places within a line takes the next that it is
      // not barred from, which puts it and every chunk after it no later
      // than any other choice would.
      // Nor does a listed function's entry lie in a page's first bytes,
      // which a KCFI thunk's page test takes for no prefix.
      if (auto *sc = dyn_cast<SectionChunk>(c); sc && sc->getAux()) {
        for (int n = 0;
             n != 3 && sc->getAux()->barred >> (virtualSize / 16 % 4) & 1; ++n)
          virtualSize += std::max(c->getAlignment(), 16u);
        if (uint32_t entry = sc->getAux()->typeEntry)
          while ((rva + virtualSize + mapOffset(*sc, entry)) % 4096 <
                 PowerOf2Ceil(prefixPatch + 12))
            virtualSize += c->getAlignment();
      }
      c->setRVA(rva + virtualSize);
      virtualSize += c->getSize();
      if (c->hasData)
        rawSize = alignTo(virtualSize, config->fileAlign);
    }
    if (virtualSize > UINT32_MAX)
      Err(ctx) << "section larger than 4 GiB: " << sec->name;
    sec->header.VirtualSize = virtualSize;
    sec->header.SizeOfRawData = rawSize;
    if (rawSize != 0)
      sec->header.PointerToRawData = fileSize;
    rva += alignTo(virtualSize, config->align);
    fileSize += alignTo(rawSize, config->fileAlign);
  }
  sizeOfImage = alignTo(rva, config->align);

  // Assign addresses to sections in MergeChunks.
  for (MergeChunk *mc : ctx.mergeChunkInstances)
    if (mc)
      mc->assignSubsectionRVAs();
}

template <typename PEHeaderTy> void Writer::writeHeader() {
  // Write DOS header. For backwards compatibility, the first part of a PE/COFF
  // executable consists of an MS-DOS MZ executable. If the executable is run
  // under DOS, that program gets run (usually to just print an error message).
  // When run under Windows, the loader looks at AddressOfNewExeHeader and uses
  // the PE header instead.
  Configuration *config = &ctx.config;

  uint8_t *buf = buffer->getBufferStart();
  auto *dos = reinterpret_cast<dos_header *>(buf);

  // Write DOS program.
  if (config->dosStub) {
    memcpy(buf, config->dosStub->getBufferStart(),
           config->dosStub->getBufferSize());
    // MS link.exe accepts an invalid `e_lfanew` (AddressOfNewExeHeader) and
    // updates it automatically. Replicate the same behaviour.
    dos->AddressOfNewExeHeader = alignTo(config->dosStub->getBufferSize(), 8);
    // Unlike MS link.exe, LLD accepts non-8-byte-aligned stubs.
    // In that case, we add zero paddings ourselves.
    buf += alignTo(config->dosStub->getBufferSize(), 8);
  } else {
    buf += dosHeaderSize;
    dos->Magic[0] = 'M';
    dos->Magic[1] = 'Z';
    dos->UsedBytesInTheLastPage = dosStubSize % 512;
    dos->FileSizeInPages = divideCeil(dosStubSize, 512);
    dos->HeaderSizeInParagraphs = dosHeaderSize / 16;

    dos->AddressOfRelocationTable = sizeof(dos_header);
    dos->AddressOfNewExeHeader = dosStubSize;

    memcpy(buf, dosProgram, sizeof(dosProgram));
    buf += sizeof(dosProgram);
  }

  // An executable's C runtime start-up reserves the state of the process's
  // exit list, which every copy of the runtime's termination registries finds
  // through the image base and the tag and RVA in reserved words of the DOS
  // header.
  if (auto *state = dyn_cast_or_null<DefinedRegular>(
          ctx.symtab.findUnderscore("__wincrt_exit_state"));
      state && state->isLive() && !ctx.config.dll) {
    write32le(buffer->getBufferStart() + 0x30, 0x7E1A5C03);
    write32le(buffer->getBufferStart() + 0x34, state->getRVA());
  }
  // The fills of other images find the table of what this one keeps through
  // a reserved word of the DOS header.
  if (ctx.offerTable)
    write32le(buffer->getBufferStart() + OfferTableHeaderWord,
              ctx.offerTable->getRVA());
  // The override table: each slot that the anchor names, tagged, and the
  // anchor's magic, format and count, with the anchor's RVA.
  if (Blob *anchor = ctx.overrideAnchor) {
    uint8_t *page = buffer->getBufferStart();
    for (const Fixup &f : anchor->fixups) {
      if (f.offset < OverrideAnchorHeaderSize)
        continue;
      uint32_t k = (f.offset - OverrideAnchorHeaderSize) / 8,
               at = OverrideTableOffset + 8 * k +
                    (k < 8 ? 0 : OverrideTableHeaderSize);
      write32le(page + at, OverrideTableSlotTag ^ k);
      write32le(page + at + 4, getFixupRVA(f));
    }
    memcpy(page + OverrideTableHeaderOffset, anchor->data.data(), 8);
    write32le(page + OverrideTableHeaderOffset + 8, anchor->getRVA());
  }

  // Make sure DOS stub is aligned to 8 bytes at this point
  assert((buf - buffer->getBufferStart()) % 8 == 0);

  // Write PE magic
  memcpy(buf, PEMagic, sizeof(PEMagic));
  buf += sizeof(PEMagic);

  // Write COFF header
  assert(coffHeaderOffset ==
         static_cast<size_t>(buf - buffer->getBufferStart()));
  auto *coff = reinterpret_cast<coff_file_header *>(buf);
  buf += sizeof(*coff);
  SymbolTable &symtab =
      ctx.config.machine == ARM64X ? *ctx.hybridSymtab : ctx.symtab;
  coff->Machine = symtab.isEC() ? AMD64 : symtab.machine;
  coff->NumberOfSections = ctx.outputSections.size();
  coff->Characteristics = IMAGE_FILE_EXECUTABLE_IMAGE;
  if (config->largeAddressAware)
    coff->Characteristics |= IMAGE_FILE_LARGE_ADDRESS_AWARE;
  if (!config->is64())
    coff->Characteristics |= IMAGE_FILE_32BIT_MACHINE;
  if (config->dll)
    coff->Characteristics |= IMAGE_FILE_DLL;
  if (config->driverUponly)
    coff->Characteristics |= IMAGE_FILE_UP_SYSTEM_ONLY;
  if (!config->relocatable)
    coff->Characteristics |= IMAGE_FILE_RELOCS_STRIPPED;
  if (config->swaprunCD)
    coff->Characteristics |= IMAGE_FILE_REMOVABLE_RUN_FROM_SWAP;
  if (config->swaprunNet)
    coff->Characteristics |= IMAGE_FILE_NET_RUN_FROM_SWAP;
  coff->SizeOfOptionalHeader =
      sizeof(PEHeaderTy) + sizeof(data_directory) * numberOfDataDirectory;

  // Write PE header
  assert(peHeaderOffset == static_cast<size_t>(buf - buffer->getBufferStart()));
  auto *pe = reinterpret_cast<PEHeaderTy *>(buf);
  buf += sizeof(*pe);
  pe->Magic = config->is64() ? PE32Header::PE32_PLUS : PE32Header::PE32;

  // If {Major,Minor}LinkerVersion is left at 0.0, then for some
  // reason signing the resulting PE file with Authenticode produces a
  // signature that fails to validate on Windows 7 (but is OK on 10).
  // Set it to 14.0, which is what VS2015 outputs, and which avoids
  // that problem.
  pe->MajorLinkerVersion = 14;
  pe->MinorLinkerVersion = 0;

  pe->ImageBase = config->imageBase;
  pe->SectionAlignment = config->align;
  pe->FileAlignment = config->fileAlign;
  pe->MajorImageVersion = config->majorImageVersion;
  pe->MinorImageVersion = config->minorImageVersion;
  pe->MajorOperatingSystemVersion = config->majorOSVersion;
  pe->MinorOperatingSystemVersion = config->minorOSVersion;
  pe->MajorSubsystemVersion = config->majorSubsystemVersion;
  pe->MinorSubsystemVersion = config->minorSubsystemVersion;
  pe->Subsystem = config->subsystem;
  pe->SizeOfImage = sizeOfImage;
  pe->SizeOfHeaders = sizeOfHeaders;
  if (!config->noEntry) {
    Defined *entry = cast<Defined>(symtab.entry);
    pe->AddressOfEntryPoint = entry->getRVA();
    // Pointer to thumb code must have the LSB set, so adjust it.
    if (config->machine == ARMNT)
      pe->AddressOfEntryPoint |= 1;
  }
  pe->SizeOfStackReserve = config->stackReserve;
  pe->SizeOfStackCommit = config->stackCommit;
  pe->SizeOfHeapReserve = config->heapReserve;
  pe->SizeOfHeapCommit = config->heapCommit;
  if (config->appContainer)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_APPCONTAINER;
  if (config->driverWdm)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_WDM_DRIVER;
  if (config->dynamicBase)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_DYNAMIC_BASE;
  if (config->highEntropyVA)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_HIGH_ENTROPY_VA;
  if (!config->allowBind)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_NO_BIND;
  if (config->nxCompat)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_NX_COMPAT;
  if (!config->allowIsolation)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_NO_ISOLATION;
  // An image with only the EH continuation table takes no call checks.
  if (config->guardCF & GuardCFLevel::CF)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_GUARD_CF;
  if (config->integrityCheck)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_FORCE_INTEGRITY;
  if (setNoSEHCharacteristic || config->noSEH)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_NO_SEH;
  if (config->terminalServerAware)
    pe->DLLCharacteristics |= IMAGE_DLL_CHARACTERISTICS_TERMINAL_SERVER_AWARE;
  pe->NumberOfRvaAndSize = numberOfDataDirectory;
  if (textSec->getVirtualSize()) {
    pe->BaseOfCode = textSec->getRVA();
    pe->SizeOfCode = textSec->getRawSize();
  }
  pe->SizeOfInitializedData = getSizeOfInitializedData();

  // Write data directory
  assert(!ctx.config.is64() ||
         dataDirOffset64 ==
             static_cast<size_t>(buf - buffer->getBufferStart()));
  auto *dir = reinterpret_cast<data_directory *>(buf);
  buf += sizeof(*dir) * numberOfDataDirectory;
  if (symtab.edataStart) {
    dir[EXPORT_TABLE].RelativeVirtualAddress = symtab.edataStart->getRVA();
    dir[EXPORT_TABLE].Size = symtab.edataEnd->getRVA() +
                             symtab.edataEnd->getSize() -
                             symtab.edataStart->getRVA();
  }
  if (importTableStart) {
    dir[IMPORT_TABLE].RelativeVirtualAddress = importTableStart->getRVA();
    dir[IMPORT_TABLE].Size = importTableSize;
  }
  if (iatStart) {
    dir[IAT].RelativeVirtualAddress = iatStart->getRVA();
    dir[IAT].Size = iatSize;
  }
  if (rsrcSec->getVirtualSize()) {
    dir[RESOURCE_TABLE].RelativeVirtualAddress = rsrcSec->getRVA();
    dir[RESOURCE_TABLE].Size = rsrcSec->getVirtualSize();
  }
  // ARM64EC (but not ARM64X) contains x86_64 exception table in data directory.
  ChunkRange &exceptionTable =
      ctx.config.machine == ARM64EC ? hybridPdata : pdata;
  if (exceptionTable.first) {
    dir[EXCEPTION_TABLE].RelativeVirtualAddress =
        exceptionTable.first->getRVA();
    dir[EXCEPTION_TABLE].Size = exceptionTable.last->getRVA() +
                                exceptionTable.last->getSize() -
                                exceptionTable.first->getRVA();
  }
  size_t relocSize = relocSec->getVirtualSize();
  if (ctx.dynamicRelocs)
    relocSize -= ctx.dynamicRelocs->getSize();
  if (relocSize) {
    dir[BASE_RELOCATION_TABLE].RelativeVirtualAddress = relocSec->getRVA();
    dir[BASE_RELOCATION_TABLE].Size = relocSize;
  }
  if (Symbol *sym = symtab.findUnderscore("_tls_used")) {
    if (Defined *b = dyn_cast<Defined>(sym)) {
      dir[TLS_TABLE].RelativeVirtualAddress = b->getRVA();
      dir[TLS_TABLE].Size = config->is64()
                                ? sizeof(object::coff_tls_directory64)
                                : sizeof(object::coff_tls_directory32);
    }
  }
  if (debugDirectory) {
    dir[DEBUG_DIRECTORY].RelativeVirtualAddress = debugDirectory->getRVA();
    dir[DEBUG_DIRECTORY].Size = debugDirectory->getSize();
  }
  if (symtab.loadConfigSym) {
    dir[LOAD_CONFIG_TABLE].RelativeVirtualAddress =
        symtab.loadConfigSym->getRVA();
    dir[LOAD_CONFIG_TABLE].Size = symtab.loadConfigSize;
  }
  if (!delayIdata.empty()) {
    dir[DELAY_IMPORT_DESCRIPTOR].RelativeVirtualAddress =
        delayIdata.getDirRVA();
    dir[DELAY_IMPORT_DESCRIPTOR].Size = delayIdata.getDirSize();
  }

  // Write section table
  for (OutputSection *sec : ctx.outputSections) {
    sec->writeHeaderTo(buf, config->debug);
    buf += sizeof(coff_section);
  }
  sectionTable = ArrayRef<uint8_t>(
      buf - ctx.outputSections.size() * sizeof(coff_section), buf);

  if (outputSymtab.empty() && strtab.empty())
    return;

  coff->PointerToSymbolTable = pointerToSymbolTable;
  uint32_t numberOfSymbols = outputSymtab.size();
  coff->NumberOfSymbols = numberOfSymbols;
  auto *symbolTable = reinterpret_cast<coff_symbol16 *>(
      buffer->getBufferStart() + coff->PointerToSymbolTable);
  for (size_t i = 0; i != numberOfSymbols; ++i)
    symbolTable[i] = outputSymtab[i];
  // Create the string table, it follows immediately after the symbol table.
  // The first 4 bytes is length including itself.
  buf = reinterpret_cast<uint8_t *>(&symbolTable[numberOfSymbols]);
  strtab.write(buf);
}

void Writer::openFile(StringRef path) {
  buffer = CHECK(
      FileOutputBuffer::create(path, fileSize, FileOutputBuffer::F_executable),
      "failed to open " + path);
}

void Writer::createSEHTable() {
  SymbolRVASet handlers;
  for (ObjFile *file : ctx.objFileInstances) {
    if (!file->hasSafeSEH())
      Err(ctx) << "/safeseh: " << file->getName()
               << " is not compatible with SEH";
    markSymbolsForRVATable(file, file->getSXDataChunks(), handlers);
  }

  // Set the "no SEH" characteristic if there really were no handlers, or if
  // there is no load config object to point to the table of handlers.
  setNoSEHCharacteristic =
      handlers.empty() || !ctx.symtab.findUnderscore("_load_config_used");

  maybeAddRVATable(std::move(handlers), "__safe_se_handler_table",
                   "__safe_se_handler_count");
}

// Add a symbol to an RVA set. Two symbols may have the same RVA, but an RVA set
// cannot contain duplicates. Therefore, the set is uniqued by Chunk and the
// symbol's offset into that Chunk. A section's offset is its object's, which
// the table maps once the layout stands.
static void addSymbolToRVASet(SymbolRVASet &rvaSet, Defined *s) {
  Chunk *c = s->getChunk();
  if (!c)
    return;
  if (auto *sc = dyn_cast<SectionChunk>(c))
    c = sc->repl; // Look through ICF replacement.
  auto *d = dyn_cast<DefinedRegular>(s);
  rvaSet.insert({c, uint32_t(d ? d->getValue() : s->getRVA() - c->getRVA())});
}

// Given a symbol, add it to the GFIDs table if it is a live, defined, function
// symbol in an executable section.
static void maybeAddAddressTakenFunction(SymbolRVASet &addressTakenSyms,
                                         Symbol *s) {
  if (!s)
    return;

  switch (s->kind()) {
  case Symbol::DefinedLocalImportKind:
  case Symbol::DefinedImportDataKind:
    // Defines an __imp_ pointer, so it is data, so it is ignored.
    break;
  case Symbol::DefinedCommonKind:
    // Common is always data, so it is ignored.
    break;
  case Symbol::DefinedAbsoluteKind:
    // Absolute is never code, synthetic generally isn't and usually isn't
    // determinable.
    break;
  case Symbol::DefinedSyntheticKind:
    // For EC export thunks, mark both the thunk itself and its target. Code
    // the link made in place of a function is the function.
    if (auto expChunk = dyn_cast_or_null<ECExportThunkChunk>(
            cast<Defined>(s)->getChunk())) {
      addSymbolToRVASet(addressTakenSyms, cast<Defined>(s));
      addSymbolToRVASet(addressTakenSyms, expChunk->target);
    } else if (Chunk *c = cast<Defined>(s)->getChunk();
               c && c->getOutputCharacteristics() & IMAGE_SCN_MEM_EXECUTE) {
      addSymbolToRVASet(addressTakenSyms, cast<Defined>(s));
    }
    break;
  case Symbol::LazyArchiveKind:
  case Symbol::LazyObjectKind:
  case Symbol::LazyDLLSymbolKind:
  case Symbol::UndefinedKind:
    // Undefined symbols resolve to zero, so they don't have an RVA. Lazy
    // symbols shouldn't have relocations.
    break;

  case Symbol::DefinedImportThunkKind:
    // Thunks are always code, include them where the image has them.
    if (s->isLive())
      addSymbolToRVASet(addressTakenSyms, cast<Defined>(s));
    break;

  case Symbol::DefinedRegularKind: {
    // This is a regular, defined, symbol from a COFF file. Mark the symbol as
    // address taken if the symbol type is function and it's in an executable
    // section.
    auto *d = cast<DefinedRegular>(s);
    if (d->getCOFFSymbol().getComplexType() == COFF::IMAGE_SYM_DTYPE_FUNCTION) {
      SectionChunk *sc = dyn_cast<SectionChunk>(d->getChunk());
      if (sc && sc->live &&
          sc->getOutputCharacteristics() & IMAGE_SCN_MEM_EXECUTE)
        addSymbolToRVASet(addressTakenSyms, d);
    }
    break;
  }
  }
}

// Lists what an object takes the address of as s: what the image gives for
// that address, the definition the link binds s to, or the entry of a
// function's import, through which the loader grants the function, with the
// load thunk that the entry holds until a delay-loaded DLL is bound. In an
// image whose sites the link decided, a site that names an import's stub
// takes the entry, unless the link left it holding the stub. A symbol that an
// object lists is a target wherever it lies in code.
static void addAddressTaken(const SymbolTable &symtab, SymbolRVASet &fids,
                            SymbolRVASet &giats, Symbol *s, bool listed) {
  if (!s)
    return;
  if (!isa<DefinedImportThunk>(s) ||
      (symtab.ctx.typedImage &&
       !(symtab.getAux(s).demand & Demand::AddressTaken))) {
    Facet f = bind(symtab, s, Need::Address);
    // A guard table lists a data import's entry too, but beside typed
    // objects, which state their import pointers, only a function's.
    if (auto *imp = dyn_cast_or_null<DefinedImportData>(f.cell)) {
      if ((imp->file->thunkSym || (listed && !symtab.ctx.typedImage)) &&
          imp->file->getWriter() != WordWriter::Fill) {
        addSymbolToRVASet(giats, imp);
        if (imp->loadThunkSym)
          addSymbolToRVASet(fids, imp->loadThunkSym);
      }
      return;
    }
    // A cell that the image's fill writes holds the image's own instance
    // until then.
    auto *own = dyn_cast_or_null<DefinedLocalImport>(f.cell);
    s = f.here ? f.here : own ? own->getChunk()->getTarget() : nullptr;
  }
  auto *d = dyn_cast_or_null<Defined>(s);
  if (!listed)
    maybeAddAddressTakenFunction(fids, s);
  else if (d && d->isLive() && d->getChunk() &&
           d->getChunk()->getOutputCharacteristics() & IMAGE_SCN_MEM_EXECUTE)
    addSymbolToRVASet(fids, d);
}

// Adds a row of class cls, with the fields of o, to the rows of a KCFI type's
// code.
static FormOut &addRow(SmallVectorImpl<unsigned> &classes,
                       SmallVectorImpl<FormOut> &outs, unsigned cls,
                       const FormOut &o) {
  classes.push_back(cls);
  return outs.emplace_back(o);
}

// The code of an object without EH continuation metadata may continue where
// the table does not list: where an unwind record names a language handler
// other than the cookie's check, which continues nowhere, or where it calls
// _local_unwind. SEH in a COMDAT continues only at the __except targets of
// its scope tables, which are listed, with link.exe's warning.
static void addUnwindEHContTargets(COFFLinkerContext &ctx, ObjFile *file,
                                   SymbolRVASet &ehContTargets) {
  Symbol *localUnwind = file->symtab.find("_local_unwind");
  StringRef handler =
      localUnwind && llvm::is_contained(file->getSymbols(), localUnwind)
          ? "_local_unwind"
          : "";
  bool sehInComdat = false;
  for (Chunk *c : file->getChunks()) {
    if (!handler.empty())
      break;
    auto *pdata = dyn_cast<SectionChunk>(c);
    if (!pdata || !pdata->live ||
        pdata->getSectionName().split('$').first != ".pdata")
      continue;
    // An entry ends with the RVA of its unwind information, which a packed
    // ARM64 entry holds none of. The first handler that needs the metadata
    // is the one named.
    bool arm64 = pdata->getArch() == Triple::aarch64;
    for (const coff_relocation &rel : pdata->getRelocs()) {
      auto *info = dyn_cast_or_null<DefinedRegular>(pdata->getRelocTarget(rel));
      if (!info || rel.VirtualAddress % (arm64 ? 8 : 12) != (arm64 ? 4u : 8u))
        continue;
      SectionChunk *xdata = info->getChunk();
      ArrayRef<uint8_t> x = xdata->getContents();
      uint64_t at = info->getValue() + pdata->getAddend(rel);
      if (at + 8 > x.size())
        continue;
      // Where the record names its language handler.
      if (arm64) {
        ARM::WinEH::ExceptionDataRecord r(
            reinterpret_cast<const ulittle32_t *>(&x[at]), true);
        if (!r.X())
          continue;
        at += 4 * (ARM::WinEH::HeaderWords(r) + r.CodeWords() +
                   (r.E() ? 0 : r.EpilogueCount()));
      } else {
        auto *u = reinterpret_cast<const Win64EH::UnwindInfo *>(&x[at]);
        if (!(u->getFlags() &
              (Win64EH::UNW_ExceptionHandler | Win64EH::UNW_TerminateHandler)))
          continue;
        at = static_cast<const uint8_t *>(u->getLanguageSpecificData()) -
             x.data();
      }
      Symbol *h = nullptr;
      for (const coff_relocation &xr : xdata->getRelocs())
        if (xr.VirtualAddress == at)
          h = xdata->getRelocTarget(xr);
      if (!h || h->getName() == "__GSHandlerCheck")
        continue;
      if (h->getName() != "__C_specific_handler" || !pdata->isCOMDAT()) {
        handler = h->getName();
        break;
      }
      // A C scope table: a count, then {begin, end, filter, target} for
      // each scope.
      sehInComdat = true;
      uint64_t end =
          at + 8 + 16 * uint64_t(at + 8 <= x.size() ? read32le(&x[at + 4]) : 0);
      for (const coff_relocation &xr : xdata->getRelocs())
        if (auto *t =
                dyn_cast_or_null<DefinedRegular>(xdata->getRelocTarget(xr));
            t && xr.VirtualAddress >= at + 8 && xr.VirtualAddress < end &&
            (xr.VirtualAddress - at - 8) % 16 == 12)
          ehContTargets.insert(
              {t->getChunk()->repl,
               uint32_t(t->getValue() + xdata->getAddend(xr))});
    }
  }
  if (!handler.empty())
    Err(ctx) << file << ": object has no EH continuation metadata but needs "
             << "it for " << handler << " under /guard:ehcont";
  else if (sehInComdat)
    Warn(ctx) << file << ": object has no EH continuation metadata; adding "
              << "the __except targets of its SEH in COMDAT sections";
}

// Create the guard function id table. This is a table of RVAs of all
// address-taken functions. It is sorted and uniqued, just like the safe SEH
// table.
void Writer::createGuardCFTables() {
  Configuration *config = &ctx.config;
  bool cf = config->guardCF & GuardCFLevel::CF;
  // Which functions the image takes the address of is known wherever its
  // tables list them or it holds typed objects, which seal the rest.
  bool sets = cf || ctx.typedImage;
  // The flags also tell the loader where the delay-load IAT is.
  uint32_t guardFlags = uint32_t(delayIatPlacement);
  SmallVector<SymbolTable *, 2> symtabs = {&ctx.symtab};
  if (ctx.hybridSymtab)
    symtabs.push_back(&*ctx.hybridSymtab);

  // The slots that the load configuration's guard pointers name, the check
  // and dispatch pointers, XFG's and CastGuard's, are the loader's to
  // overwrite: what they hold takes no address.
  using LC32 = coff_load_configuration32;
  using LC64 = coff_load_configuration64;
  static const std::pair<uint32_t, uint32_t> guardPointers[] = {
      {offsetof(LC32, GuardCFCheckFunction),
       offsetof(LC64, GuardCFCheckFunction)},
      {offsetof(LC32, GuardCFCheckDispatch),
       offsetof(LC64, GuardCFCheckDispatch)},
      {offsetof(LC32, GuardXFGCheckFunctionPointer),
       offsetof(LC64, GuardXFGCheckFunctionPointer)},
      {offsetof(LC32, GuardXFGDispatchFunctionPointer),
       offsetof(LC64, GuardXFGDispatchFunctionPointer)},
      {offsetof(LC32, GuardXFGTableDispatchFunctionPointer),
       offsetof(LC64, GuardXFGTableDispatchFunctionPointer)},
      {offsetof(LC32, CastGuardOsDeterminedFailureMode),
       offsetof(LC64, CastGuardOsDeterminedFailureMode)}};
  SymbolRVASet guardSlots;
  for (SymbolTable *symtab : symtabs) {
    DefinedRegular *lc = symtab->loadConfigSym;
    SectionChunk *sc = lc ? lc->getChunk() : nullptr;
    for (const coff_relocation &rel :
         sc ? sc->getRelocs() : ArrayRef<coff_relocation>()) {
      uint64_t field = uint64_t(rel.VirtualAddress) - lc->getValue();
      bool pointer = false;
      for (auto [field32, field64] : guardPointers)
        pointer |= field == (config->is64() ? field64 : field32);
      auto *slot = dyn_cast_or_null<DefinedRegular>(sc->getRelocTarget(rel));
      if (slot && pointer && field < symtab->loadConfigSize)
        guardSlots.insert({slot->getChunk(),
                           uint32_t(slot->getValue() + sc->getAddend(rel))});
    }
  }

  SymbolRVASet addressTakenSyms, giatsRVASet, longJmpTargets, ehContTargets;
  for (ObjFile *file : ctx.objFileInstances) {
    // MSVC marks the entire image as instrumented if any input object was
    // built with /guard:cf.
    if (file->hasGuardCF())
      guardFlags |= uint32_t(GuardFlags::CF_INSTRUMENTED);
    // If the object was compiled with /guard:cf, the address taken symbols
    // are in .gfids$y sections, the address-taken imports in .giats$y, and
    // the longjmp targets in .gljmp$y. If it was not, we assume there were
    // no setjmp targets, and that each relocation that can take an address
    // does.
    if (sets && file->hasGuardCF()) {
      std::vector<Symbol *> syms;
      getSymbolsFromSections(file, file->getGuardFidChunks(), syms);
      getSymbolsFromSections(file, file->getGuardIATChunks(), syms);
      for (Symbol *s : syms)
        addAddressTaken(file->symtab, addressTakenSyms, giatsRVASet, s, true);
      markSymbolsForRVATable(file, file->getGuardLJmpChunks(), longJmpTargets);
    } else if (sets) {
      // Each relocation that can take an address, in a live section that
      // can, marks its target.
      for (Chunk *c : file->getChunks()) {
        auto *sc = dyn_cast<SectionChunk>(c);
        if (sc && sc->live &&
            COFFObjectFile::isGuardCFAddressTakingSection(sc->getSectionName()))
          for (const coff_relocation &rel : sc->getRelocs())
            if (file->getCOFFObj()->isGuardCFAddressTakingRelocation(
                    rel.Type) &&
                !guardSlots.contains({sc, rel.VirtualAddress}))
              addAddressTaken(file->symtab, addressTakenSyms, giatsRVASet,
                              sc->getRelocTarget(rel), false);
      }
    }

    if (!(config->guardCF & GuardCFLevel::EHCont))
      continue;
    // If the object was compiled with /guard:ehcont, the ehcont targets are
    // in .gehcont$y sections.
    if (file->hasGuardEHCont())
      markSymbolsForRVATable(file, file->getGuardEHContChunks(), ehContTargets);
    else
      addUnwindEHContTargets(ctx, file, ehContTargets);
  }

  DenseMap<ChunkAndOffset, uint8_t> flags;
  std::vector<std::pair<DefinedRegular *, uint8_t>> prefixed;
  if (sets) {
    // What a site that the link decided takes the address of: an import's
    // entry, or a stub that the site holds; and the language handlers that
    // the image's unwind records name.
    SymbolRVASet handlers;
    for (auto &[sym, aux] : ctx.symtab.symAux) {
      if (aux.demand & Demand::AddressTaken)
        addAddressTaken(ctx.symtab, addressTakenSyms, giatsRVASet, sym, true);
      if (auto *d = dyn_cast<Defined>(sym); d && aux.demand & Demand::Handler)
        addSymbolToRVASet(handlers, d);
      if (auto *d = dyn_cast<DefinedRegular>(sym);
          d && aux.prefix >= 0 && d->isLive())
        prefixed.push_back({d, aux.prefix});
    }
    // A word that the loader binds in place with a function's address, and
    // one of a delay-loaded DLL's run, hold what an indirect call may reach:
    // until the DLL is bound, its function's load thunk.
    for (WordWriter k : {WordWriter::Loader, WordWriter::Delay})
      for (const Word &word : ctx.words[size_t(k)]) {
        auto *imp = cast<DefinedImportData>(word.target);
        if (imp->file->thunkSym &&
            (k == WordWriter::Loader || word.kind == DelayWord::Run))
          giatsRVASet.insert({word.chunk, word.offset});
        if (imp->loadThunkSym)
          addSymbolToRVASet(addressTakenSyms, imp->loadThunkSym);
      }

    // What stands for each default that the override table names is what
    // the runtime's check transfers to: a definition of the image, or the
    // entry of its import of a DLL's offer.
    if (Blob *anchor = ctx.overrideAnchor)
      for (const Fixup &f : anchor->fixups) {
        if (f.offset < OverrideAnchorHeaderSize)
          continue;
        if (auto *imp = dyn_cast<DefinedImportData>(f.sym))
          addSymbolToRVASet(giatsRVASet, imp);
        else
          addSymbolToRVASet(addressTakenSyms, cast<Defined>(f.sym));
      }

    // A fill copies the address of a function that the table of what the
    // image keeps names into other images' cells: an executable's own
    // instance, or another image's through the entry of its import, which
    // the loader then grants.
    for (const auto &[entity, at] : ctx.offers)
      if (entity.Flags & LinkImageEntityFunction) {
        if (auto *imp = dyn_cast<DefinedImportData>(at))
          addSymbolToRVASet(giatsRVASet, imp);
        else if (!config->dll)
          maybeAddAddressTakenFunction(addressTakenSyms, at);
      }

    // Mark the image entry and the exports as address-taken. A DLL's
    // function that is a target only because it is exported is one only
    // once the loader resolves it, and none where it is a language handler,
    // which every unwinder calls unchecked; one that /guardsym names is
    // none.
    for (SymbolTable *symtab : symtabs) {
      if (symtab->entry)
        maybeAddAddressTakenFunction(addressTakenSyms, symtab->entry);
      SymbolRVASet exported;
      for (Export &e : symtab->exports)
        maybeAddAddressTakenFunction(exported, e.sym);
      for (ChunkAndOffset c : exported)
        if (addressTakenSyms.insert(c).second && config->dll)
          flags[c] =
              uint8_t(handlers.contains(c) ? GuardFidFlags::FID_SUPPRESSED
                                           : GuardFidFlags::EXPORT_SUPPRESSED);
    }
    SymbolRVASet suppressed;
    for (Symbol *s : config->guardSuppressed)
      if (auto *d = dyn_cast<Defined>(s))
        addSymbolToRVASet(suppressed, d);
    for (ChunkAndOffset c : suppressed)
      if (addressTakenSyms.contains(c))
        flags[c] = uint8_t(GuardFidFlags::FID_SUPPRESSED);
  }

  // Each table has a flag byte per entry where the function table has one.
  bool hasFlag = cf && !flags.empty();
  if (cf) {
    // Ensure sections referenced in the gfid table are 16-byte aligned.
    for (const ChunkAndOffset &c : addressTakenSyms)
      if (c.inputChunk->getAlignment() < 16)
        c.inputChunk->setAlignment(16);

    maybeAddRVATable(addressTakenSyms, "__guard_fids_table",
                     "__guard_fids_count", hasFlag, flags);

    // Add the Guard Address Taken IAT Entry Table (.giats).
    maybeAddRVATable(giatsRVASet, "__guard_iat_table", "__guard_iat_count",
                     hasFlag);

    // Add the longjmp target table unless the user told us not to.
    if (config->guardCF & GuardCFLevel::LongJmp)
      maybeAddRVATable(std::move(longJmpTargets), "__guard_longjmp_table",
                       "__guard_longjmp_count", hasFlag);

    guardFlags |= uint32_t(GuardFlags::CF_INSTRUMENTED) |
                  uint32_t(GuardFlags::CF_FUNCTION_TABLE_PRESENT);
    if (config->guardCF & GuardCFLevel::LongJmp)
      guardFlags |= uint32_t(GuardFlags::CF_LONGJUMP_TABLE_PRESENT);
    if (config->guardExportSuppress && !config->dll)
      guardFlags |= uint32_t(GuardFlags::CF_ENABLE_EXPORT_SUPPRESSION);
    if (hasFlag)
      guardFlags |= uint32_t(GuardFlags::CF_FUNCTION_TABLE_SIZE_5BYTES);
  }

  // Add the ehcont target table unless the user told us not to. It needs
  // no function table.
  if (config->guardCF & GuardCFLevel::EHCont) {
    maybeAddRVATable(std::move(ehContTargets), "__guard_eh_cont_table",
                     "__guard_eh_cont_count", hasFlag);
    guardFlags |= uint32_t(GuardFlags::EH_CONTINUATION_TABLE_PRESENT);
  }

  // Set __guard_flags, which will be used in the load config to indicate
  // what the guard tables hold. A load configuration that reaches the
  // address-taken IAT table states which exports are suppressed.
  size_t iatFields =
      config->is64()
          ? offsetof(coff_load_configuration64, GuardLongJumpTargetTable)
          : offsetof(coff_load_configuration32, GuardLongJumpTargetTable);
  for (SymbolTable *symtab : symtabs)
    cast<DefinedAbsolute>(symtab->findUnderscore("__guard_flags"))
        ->setVA(guardFlags |
                (cf && symtab->loadConfigSize >= iatFields
                     ? uint32_t(GuardFlags::CF_EXPORT_SUPPRESSION_INFO_PRESENT)
                     : 0));

  // A function with a type prefix is sealed where its chunk holds no target
  // that the image lists but as one that nothing enables: no call through a
  // pointer reaches it, so its type IDs become the type that no function
  // has. The prefix's layout is the one its object and the image's key
  // state, which its bytes must show.
  if (prefixed.empty() && ctx.typeNames.empty())
    return;
  // An image whose functions have no prefix still has a code range, empty.
  if (!ctx.typePrefix && !prefixed.empty()) {
    Err(ctx) << prefixed[0].first->getFile()
             << ": a function has a type prefix, and no object carries "
                "/failifmismatch:_WIN_ITANIUM_KCFI_PREFIX";
    return;
  }
  if (ctx.typePrefix) {
    prefixMarker = ctx.typePrefix->first;
    prefixPatch = ctx.typePrefix->second * getTarget(config->machine).codeAlign;
  }
  // A listed entry off a 16-byte boundary makes its whole granule a target.
  // The image may take the address of code of other producers.
  DenseSet<Chunk *> listed, granted;
  bool offListed = false, takesOther = false;
  for (ChunkAndOffset c : addressTakenSyms) {
    if (auto *sc = dyn_cast<SectionChunk>(c.inputChunk))
      takesOther |= !sc->file->prefixed;
    if (flags.lookup(c) != uint8_t(GuardFidFlags::FID_SUPPRESSED)) {
      listed.insert(c.inputChunk);
      offListed |= c.inputChunk->getAlignment() < 16 || c.offset % 16;
    }
  }
  for (auto [d, words] : prefixed) {
    SectionChunk *sc = d->getChunk();
    ArrayRef<uint8_t> b = sc->getContents();
    uint32_t entry = d->getValue(),
             size = 12 + 4 * llvm::popcount(words) + prefixPatch;
    if (entry < size || entry > b.size() ||
        read64le(&b[entry - prefixPatch - 12]) !=
            getTypePrefixPattern(prefixMarker, words)) {
      Err(ctx) << d->getFile() << ": the type prefix of " << d->getName()
               << " is not the one that its object and the image's key state";
      continue;
    }
    // A check reads the prefix, which the link rewrites nothing in.
    for (const Relocation &r :
         sc->getAux() ? ArrayRef(sc->getAux()->relocs) : ArrayRef<Relocation>())
      if (r.offset >= entry - size && r.offset < entry && !r.is(Mode::Apply) &&
          !r.is(Mode::None)) {
        Err(ctx) << d->getFile() << ": " << sc->getSectionName() << "+0x"
                 << utohexstr(r.offset)
                 << ": a rewrite in a function's type prefix";
        break;
      }
    bool seal = !listed.contains(sc);
    // A listed function's entry keeps out of a page's first bytes. An export
    // that is a target only once the loader grants it lies past the code
    // range, which reaches the type's other listed functions.
    if (seal) {
      sealed.push_back({d, words});
    } else {
      if (sc->getAlignment() >= 4096 &&
          entry % 4096 < PowerOf2Ceil(prefixPatch + 12))
        Err(ctx) << d->getFile() << ": the entry of " << d->getName()
                 << " lies in the first bytes of a page wherever its "
                    "alignment places it";
      else
        sc->allocateAux().typeEntry = entry;
      if (flags.lookup({sc, entry}) ==
          uint8_t(GuardFidFlags::EXPORT_SUPPRESSED)) {
        granted.insert(sc);
      } else {
        typeMembers[read32le(&b[entry - prefixPatch - 4]) &
                    ~ThreadPointerTypeTag]
            .push_back(d);
        if (words & LinkFactVfnType)
          typeMembers[read32le(&b[entry - size])].push_back(d);
      }
    }
    // The image leaves out the padding before the prefix of a function that
    // opens its section, and a sealed one's whole prefix where it ends at
    // the entry and no listed entry's granule can hold the entry; but no
    // field that a relocation names.
    if (sc->sym != d)
      continue;
    // What is left out fits the chunk's byte and ends before the first
    // field that a relocation names.
    uint32_t first = UINT8_MAX;
    for (const coff_relocation &rel : sc->getRelocs())
      first = std::min<uint32_t>(first, rel.VirtualAddress);
    uint32_t out =
        seal && !prefixPatch && entry <= first &&
                !(offListed && (sc->getAlignment() < 16 || entry % 16))
            ? entry
            : entry - size;
    if (out <= first)
      sc->leftOut = out;
  }
  createTypeThunks(takesOther, granted);
}

// The thunks of the KCFI types that the image's calls name, each taking the
// target where the call passes it. Where the code range holds a listed
// function of the type, a thunk first tests the range, and calls or returns
// for a target in it whose 8 bytes before the entry are the marker's end, the
// move and the type; any other target, unless the page test finds no prefix
// to read, it gives the guard function after the same compare. A local thunk
// traps on any target outside the range.
//
// A type's pointers may hold code without a prefix of ours: what a cell that
// the loader or the image's fill writes holds, or the image's own where it
// has no prefix, as all of an object's code has where none of its functions
// has one. A type is open where an object states so; where a declaration
// states it and names such code; where such code refers to a definition that
// states it; and where a call through an open type hands it back. Its thunk
// compares a target that misses with what an object takes the address of as
// the type's and is such code, and gives one that misses those too the guard
// function where the type is open, and else the trap.
//
// The code range then runs over the code section's chunks up to the first
// that holds an export granted, which go after it, and then the code of other
// producers whose address the image takes.
void Writer::createTypeThunks(bool takesOther,
                              const DenseSet<Chunk *> &granted) {
  Configuration *config = &ctx.config;
  using TypeFlow = COFFLinkerContext::TypeFlow;
  DenseSet<Symbol *> foreignRefs;
  for (ObjFile *f : ctx.objFileInstances) {
    if (f->prefixed)
      continue;
    bool code = false;
    for (Chunk *c : f->getChunks())
      code |= c && (c->getOutputCharacteristics() & IMAGE_SCN_CNT_CODE);
    if (!code)
      continue;
    for (Symbol *s : f->getSymbols())
      if (s)
        foreignRefs.insert(s);
  }
  DenseSet<uint32_t> opened;
  DenseMap<uint32_t, SmallSetVector<Defined *, 2>> lists;
  DenseMap<uint64_t, SmallVector<ArrayRef<uint64_t>, 1>> keyed;
  SmallVector<ArrayRef<uint64_t>, 0> work;
  for (const TypeFlow &f : ctx.typeFlows) {
    Defined *foreign = nullptr;
    if (f.sym && f.when != TypeFlow::Referenced) {
      Facet facet = bind(ctx.symtab, f.sym, Need::Address);
      auto *r = dyn_cast_or_null<DefinedRegular>(facet.here);
      if (!facet.here)
        foreign = dyn_cast_or_null<Defined>(facet.cell);
      else if (r && r->getChunk() &&
               (r->getChunk()->getOutputCharacteristics() &
                        IMAGE_SCN_MEM_EXECUTE
                    ? ctx.symtab.getAux(r).prefix < 0
                    : !r->getFile()->prefixed))
        foreign = r;
    }
    if (f.when == TypeFlow::Keyed)
      keyed[f.key].push_back(f.types);
    else if (f.when == TypeFlow::Taken && foreign)
      lists[f.types[0]].insert(foreign);
    else if (f.when == TypeFlow::Open ||
             (f.when == TypeFlow::Resolved && foreign) ||
             (f.when == TypeFlow::Referenced && foreignRefs.contains(f.sym)))
      work.push_back(f.types);
  }
  DenseSet<uint64_t> reached;
  while (!work.empty()) {
    ArrayRef<uint64_t> types = work.pop_back_val();
    for (size_t i = 0; i != types.size(); i += 2) {
      opened.insert(types[i + 1]);
      if (reached.insert(types[i]).second)
        append_range(work, keyed.lookup(types[i]));
    }
  }
  // Where the image takes the address of code of other producers, that code
  // lies past the range and the granted exports, and a closed type's thunk
  // gives a target in it the guard function, which knows which such code
  // the image takes the address of.
  if (takesOther)
    for (Chunk *x : textSec->chunks)
      if (auto *y = dyn_cast<SectionChunk>(x); y && !y->file->prefixed) {
        boundStart = make<DefinedSynthetic>("__llvm_code_other", x);
        boundSize =
            make<DefinedAbsolute>(ctx, "__llvm_code_other_size", uint64_t(0));
        break;
      }

  // The code range of each DLL of ours that the loader binds, by its bounds'
  // imports, with the DLL's place in the load order.
  SmallVector<std::tuple<const LoadedImage *, int, Symbol *, Symbol *>, 4>
      ranges;
  for (const LoadedImage &image : ctx.images) {
    StringRef dll = image.stated.Name;
    auto *start = dyn_cast_or_null<DefinedImportData>(
        ctx.symtab.find(("__imp___llvm_code_start$" + dll).str()));
    auto *end = dyn_cast_or_null<DefinedImportData>(
        ctx.symtab.find(("__imp___llvm_code_end$" + dll).str()));
    if (start && end && start->file->getWriter() == WordWriter::Loader)
      ranges.push_back({&image, config->dllOrder[dll.lower()], start, end});
  }
  Symbol *rangeStart = ctx.symtab.find(TypeName::CodeStart);

  const Target &target = getTarget(config->machine);
  uint32_t text =
      IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE;
  FormOut o = {};
  o.to[To::Skip].addend = 0xfff & ~(PowerOf2Ceil(prefixPatch + 12) - 1);
  Symbol *guardBr = nullptr;
  for (size_t i = 0; i != ctx.typeNames.size(); ++i) {
    auto [s, t] = ctx.typeNames[i];
    if (t.Form == TypeName::None)
      continue;
    uint32_t id = config->machine == AMD64 ? getX86KCFIType(t.Id) : t.Id;
    if (t.Form == TypeName::Extent) {
      typeExtents.push_back({cast<DefinedAbsolute>(s), id});
      continue;
    }
    std::string hex = utohexstr(t.Id, /*LowerCase=*/true, /*Width=*/8);
    // An ARM64 dispatch thunk reaches the check through what makes the
    // frame that the check needs.
    StringRef guard = t.Form == TypeName::Dispatch && config->machine == AMD64
                          ? "__guard_dispatch_icall_fptr"
                          : "__guard_check_icall_fptr";
    if (!o.to[To::Thunk].sym) {
      o.to[To::Begin].sym = rangeStart;
      Blob *b = target.makeBlob(ctx, FormClass::TypeTrap, Site(), o, ".text",
                                text, 16);
      textSec->addChunk(b);
      o.to[To::Thunk].sym = make<DefinedSynthetic>("__llvm_kcfi_trap", b);
      ctx.typeNames.push_back({o.to[To::Thunk].sym, TypeName()});
    }
    TypeName extent = {TypeName::Extent, false, false, t.Id};
    o.to[To::End].sym = ctx.symtab.find(extent.str());
    if (!o.to[To::End].sym)
      ctx.typeNames.push_back({o.to[To::End].sym = ctx.symtab.addAbsolute(
                                   saver().save(extent.str()), 0),
                               extent});
    o.to[To::Target].sym = ctx.symtab.find(guard);
    if (!o.to[To::Target].sym)
      Err(ctx) << s->getName() << " needs " << guard
               << ", which no input defines";
    if (t.Form == TypeName::Dispatch && config->machine != AMD64) {
      if (!guardBr) {
        Blob *b = target.makeBlob(ctx, FormClass::TypeGuardBr, Site(), o,
                                  ".text", text, 16);
        target.addFrameEntry(ctx, b, 0, false);
        textSec->addChunk(b);
        guardBr = make<DefinedSynthetic>("__llvm_kcfi_guard_br", b);
        ctx.typeNames.push_back({guardBr, TypeName()});
      }
      o.to[To::Target].sym = guardBr;
    }
    Site variant = {};
    variant.mode = getThunkMode(t.Form == TypeName::Dispatch     ? 0
                                : t.Form == TypeName::DispatchVa ? 2
                                                                 : 1,
                                t.TP);
    // The part that calls the check makes a frame where the target is in r11
    // on x86-64 and in a thread-pointer check: a function of its own.
    bool r11 =
        config->machine == AMD64 && (variant.mode == getThunkMode(2, false) ||
                                     variant.mode == getThunkMode(2, true));
    uint32_t frame =
        r11 || variant.mode == getThunkMode(1, true)
            ? target.runRows(FormClass::TypeTail, variant, nullptr, 0, false)
            : 0;
    Symbol *trap = o.to[To::Thunk].sym;
    Blob *miss = nullptr;
    auto list = lists.find(t.Id);
    bool open = opened.contains(t.Id);
    SmallVector<unsigned, 8> classes;
    SmallVector<FormOut, 8> outs;
    if (!t.Local && (open || boundStart || list != lists.end())) {
      if (list != lists.end())
        for (Defined *d : list->second) {
          unsigned cls = isa<DefinedRegular>(d) ? FormClass::TypeOpenHere
                                                : FormClass::TypeOpen;
          addRow(classes, outs, cls, o).to[To::Slot].sym = d;
        }
      // A dynamically open type's other targets meet the guard function once
      // the marker shows they are not ours; a closed or statically open
      // type's, where they lie in the code of other producers.
      if (open || boundStart) {
        FormOut &marker =
            addRow(classes, outs,
                   open ? FormClass::TypeMarker : FormClass::TypeBound, o);
        marker.to[To::Back].addend = -int64_t(8 + prefixPatch);
        marker.to[To::Constant].addend =
            getTypePrefixPattern(prefixMarker, 0) >> 32;
        marker.to[To::Begin].sym = boundStart;
        marker.to[To::End].sym = boundSize;
      }
      addRow(classes, outs,
             open || boundStart ? FormClass::TypeTail : FormClass::TypeTrap, o);
      size_t made = ctx.blobs.size();
      Blob *b = target.makeBlob(ctx, classes, variant, outs, ".text", text, 16);
      if (frame && (open || boundStart))
        target.addFrameEntry(ctx, b, b->getSize() - frame, r11);
      o.to[To::Thunk].sym =
          make<DefinedSynthetic>(saver().save("__llvm_kcfi_miss_" + hex), b);
      if (ctx.blobs.size() != made) {
        miss = b;
        ctx.typeNames.push_back({o.to[To::Thunk].sym, TypeName()});
      }
    }
    // A __vfn check compares the word with the marker's start after it, and
    // where that misses, the prefix that also holds the offset of the
    // entry passed the thread pointer.
    bool vfn = t.Form == TypeName::VfnCheck;
    o.to[To::Back].addend = -int64_t((vfn ? 16 : 8) + prefixPatch);
    o.to[To::Constant].addend =
        vfn ? id | getTypePrefixPattern(prefixMarker, LinkFactVfnType) << 32
            : getTypePrefixPattern(prefixMarker, 0) >> 32 | uint64_t(id) << 32;
    if (vfn) {
      o.to[To::Info].addend = uint32_t(getTypePrefixPattern(
          prefixMarker, LinkFactVfnType | LinkFactThreadPointerEntry));
      Blob *other = target.makeBlob(ctx, FormClass::TypeVfnOther, Site(), o,
                                    ".text", text, 16);
      textSec->addChunk(other);
      o.to[To::Thunk].sym = make<DefinedSynthetic>("__llvm_kcfi_vfn", other);
      ctx.typeNames.push_back({o.to[To::Thunk].sym, TypeName()});
    }
    // The thread-pointer variant compares the type with its tag cleared.
    if (t.TP)
      o.to[To::Info].addend = id;
    classes.clear();
    outs.clear();
    if (typeMembers.count(id))
      addRow(classes, outs, FormClass::TypeIn, o);
    addRow(classes, outs, t.Local ? FormClass::TypeTrap : FormClass::TypeOut,
           o);
    // Outside the range, a target that passes the compare is called where
    // the range of a DLL of ours that the loader binds holds it, at most
    // four DLLs whose code holds the type, the most of its functions first,
    // then in the order they load; and any other target is given the guard
    // function.
    SmallVector<std::tuple<int64_t, int, Symbol *, Symbol *>, 4> dlls;
    if (!t.Local)
      for (auto [image, order, start, end] : ranges)
        for (auto [type, n] : image->code)
          if (type == id)
            dlls.push_back({-int64_t(n), order, start, end});
    llvm::sort(dlls);
    for (auto [n, order, start, end] : ArrayRef(dlls).take_front(4)) {
      FormOut &row = addRow(classes, outs, FormClass::TypeImported, o);
      row.to[To::Slot].sym = start;
      row.to[To::Ensure].sym = end;
    }
    if (!t.Local)
      addRow(classes, outs, FormClass::TypeTail, o);
    Blob *thunk =
        target.makeBlob(ctx, classes, variant, outs, ".text", text, 16);
    if (frame && !t.Local)
      target.addFrameEntry(ctx, thunk, thunk->getSize() - frame, r11);
    textSec->addChunk(thunk);
    // An open type's mismatch routine lies after the thunk that reaches it
    // first.
    if (miss)
      textSec->addChunk(miss);
    replaceSymbol<DefinedSynthetic>(s, s->getName(), thunk);
    o.to[To::Thunk].sym = trap;
  }

  // The code range and its bounds.
  std::vector<Chunk *> &code = textSec->chunks;
  auto other = std::stable_partition(code.begin(), code.end(), [&](Chunk *c) {
    auto *sc = dyn_cast<SectionChunk>(c);
    return !boundStart || !sc || sc->file->prefixed;
  });
  auto past = std::stable_partition(
      code.begin(), other, [&](Chunk *c) { return !granted.contains(c); });
  codeEnd = past == code.end() ? nullptr : *past;
  if (code.empty())
    return;
  if (rangeStart)
    replaceSymbol<DefinedSynthetic>(rangeStart, rangeStart->getName(),
                                    code.front());
  if (Symbol *s = ctx.symtab.find(TypeName::CodeEnd))
    replaceSymbol<DefinedSynthetic>(s, s->getName(),
                                    codeEnd ? codeEnd : code.back(),
                                    codeEnd ? 0 : code.back()->getSize());
}

// Take a list of input sections containing symbol table indices and add those
// symbols to a vector. The challenge is that symbol RVAs are not known and
// depend on the table size, so we can't directly build a set of integers.
void Writer::getSymbolsFromSections(ObjFile *file,
                                    ArrayRef<SectionChunk *> symIdxChunks,
                                    std::vector<Symbol *> &symbols) {
  for (SectionChunk *c : symIdxChunks) {
    // Skip sections discarded by linker GC. This comes up when a .gfids section
    // is associated with something like a vtable and the vtable is discarded.
    // In this case, the associated gfids section is discarded, and we don't
    // mark the virtual member functions as address-taken by the vtable.
    if (!c->live)
      continue;

    // Validate that the contents look like symbol table indices.
    ArrayRef<uint8_t> data = c->getContents();
    if (data.size() % 4 != 0) {
      Warn(ctx) << "ignoring " << c->getSectionName()
                << " symbol table index section in object " << file;
      continue;
    }

    // Read each symbol table index and check if that symbol was included in the
    // final link. If so, add it to the vector of symbols.
    ArrayRef<ulittle32_t> symIndices(
        reinterpret_cast<const ulittle32_t *>(data.data()), data.size() / 4);
    ArrayRef<Symbol *> objSymbols = file->getSymbols();
    for (uint32_t symIndex : symIndices) {
      if (symIndex >= objSymbols.size()) {
        Warn(ctx) << "ignoring invalid symbol table index in section "
                  << c->getSectionName() << " in object " << file;
        continue;
      }
      if (Symbol *s = objSymbols[symIndex]) {
        if (s->isLive())
          symbols.push_back(cast<Symbol>(s));
      }
    }
  }
}

// Take a list of input sections containing symbol table indices and add those
// symbols to an RVA table.
void Writer::markSymbolsForRVATable(ObjFile *file,
                                    ArrayRef<SectionChunk *> symIdxChunks,
                                    SymbolRVASet &tableSymbols) {
  std::vector<Symbol *> syms;
  getSymbolsFromSections(file, symIdxChunks, syms);

  for (Symbol *s : syms)
    addSymbolToRVASet(tableSymbols, cast<Defined>(s));
}

// Replace the absolute table symbol with a synthetic symbol pointing to
// tableChunk so that we can emit base relocations for it and resolve section
// relative relocations.
void Writer::maybeAddRVATable(SymbolRVASet tableSymbols, StringRef tableSym,
                              StringRef countSym, bool hasFlag,
                              DenseMap<ChunkAndOffset, uint8_t> flags) {
  if (tableSymbols.empty())
    return;

  auto *tableChunk =
      make<RVATableChunk>(std::move(tableSymbols), hasFlag, std::move(flags));
  rdataSec->addChunk(tableChunk);

  SmallVector<DefinedAbsolute *, 2> &counts =
      rvaCounts.emplace_back(tableChunk, SmallVector<DefinedAbsolute *, 2>())
          .second;
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    Symbol *t = symtab.findUnderscore(tableSym);
    Symbol *c = symtab.findUnderscore(countSym);
    replaceSymbol<DefinedSynthetic>(t, t->getName(), tableChunk);
    counts.push_back(cast<DefinedAbsolute>(c));
  });
}

// Create CHPE metadata chunks.
void Writer::createECChunks() {
  if (!ctx.symtab.isEC())
    return;

  for (Symbol *s : ctx.symtab.expSymbols) {
    auto sym = dyn_cast<Defined>(s);
    if (!sym || !sym->getChunk())
      continue;
    if (auto thunk = dyn_cast<ECExportThunkChunk>(sym->getChunk())) {
      hexpthkSec->addChunk(thunk);
      exportThunks.push_back({thunk, thunk->target});
    } else if (auto def = dyn_cast<DefinedRegular>(sym)) {
      // Allow section chunk to be treated as an export thunk if it looks like
      // one.
      SectionChunk *chunk = def->getChunk();
      if (!chunk->live || chunk->getMachine() != AMD64)
        continue;
      assert(sym->getName().starts_with("EXP+"));
      StringRef targetName = sym->getName().substr(strlen("EXP+"));
      // If EXP+#foo is an export thunk of a hybrid patchable function,
      // we should use the #foo$hp_target symbol as the redirection target.
      // First, try to look up the $hp_target symbol. If it can't be found,
      // assume it's a regular function and look for #foo instead.
      Symbol *targetSym = ctx.symtab.find((targetName + "$hp_target").str());
      if (!targetSym)
        targetSym = ctx.symtab.find(targetName);
      Defined *t = dyn_cast_or_null<Defined>(targetSym);
      if (t && isArm64EC(t->getChunk()->getMachine()))
        exportThunks.push_back({chunk, t});
    }
  }

  auto codeMapChunk = make<ECCodeMapChunk>(codeMap);
  rdataSec->addChunk(codeMapChunk);
  Symbol *codeMapSym = ctx.symtab.findUnderscore("__hybrid_code_map");
  replaceSymbol<DefinedSynthetic>(codeMapSym, codeMapSym->getName(),
                                  codeMapChunk);

  CHPECodeRangesChunk *ranges = make<CHPECodeRangesChunk>(exportThunks);
  rdataSec->addChunk(ranges);
  Symbol *rangesSym =
      ctx.symtab.findUnderscore("__x64_code_ranges_to_entry_points");
  replaceSymbol<DefinedSynthetic>(rangesSym, rangesSym->getName(), ranges);

  CHPERedirectionChunk *entryPoints = make<CHPERedirectionChunk>(exportThunks);
  a64xrmSec->addChunk(entryPoints);
  Symbol *entryPointsSym =
      ctx.symtab.findUnderscore("__arm64x_redirection_metadata");
  replaceSymbol<DefinedSynthetic>(entryPointsSym, entryPointsSym->getName(),
                                  entryPoints);

  for (auto thunk : ctx.symtab.sameAddressThunks) {
    // Relocation values are set later in setECSymbols.
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           thunk);
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           Arm64XRelocVal(thunk, sizeof(uint32_t)));
  }
}

// MinGW specific. Gather all relocations that are imported from a DLL even
// though the code didn't expect it to, produce the table that the runtime
// uses for fixing them up, and provide the synthetic symbols that the
// runtime uses for finding the table.
void Writer::createRuntimePseudoRelocs() {
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    std::vector<RuntimePseudoReloc> rels;

    for (Chunk *c : ctx.driver.getChunks()) {
      auto *sc = dyn_cast<SectionChunk>(c);
      if (!sc || !sc->live || &sc->file->symtab != &symtab)
        continue;
      // Don't create pseudo relocations for sections that won't be
      // mapped at runtime.
      if (sc->header->Characteristics & IMAGE_SCN_MEM_DISCARDABLE)
        continue;
      sc->getRuntimePseudoRelocs(rels);
    }

    if (!ctx.config.pseudoRelocs) {
      // Not writing any pseudo relocs; if some were needed, error out and
      // indicate what required them.
      for (const RuntimePseudoReloc &rpr : rels)
        Err(ctx) << "automatic dllimport of " << rpr.sym->getName() << " in "
                 << toString(rpr.target->file)
                 << " requires pseudo relocations";
      return;
    }

    if (!rels.empty()) {
      Log(ctx) << "Writing " << Twine(rels.size())
               << " runtime pseudo relocations";
      const char *symbolName = "_pei386_runtime_relocator";
      Symbol *relocator = symtab.findUnderscore(symbolName);
      if (!relocator)
        Err(ctx)
            << "output image has runtime pseudo relocations, but the function "
            << symbolName
            << " is missing; it is needed for fixing the relocations at "
               "runtime";
    }

    PseudoRelocTableChunk *table = make<PseudoRelocTableChunk>(rels);
    rdataSec->addChunk(table);
    EmptyChunk *endOfList = make<EmptyChunk>();
    rdataSec->addChunk(endOfList);

    Symbol *headSym = symtab.findUnderscore("__RUNTIME_PSEUDO_RELOC_LIST__");
    Symbol *endSym = symtab.findUnderscore("__RUNTIME_PSEUDO_RELOC_LIST_END__");
    replaceSymbol<DefinedSynthetic>(headSym, headSym->getName(), table);
    replaceSymbol<DefinedSynthetic>(endSym, endSym->getName(), endOfList);
  });
}

// MinGW specific.
// The MinGW .ctors and .dtors lists have sentinels at each end;
// a (uintptr_t)-1 at the start and a (uintptr_t)0 at the end.
// There's a symbol pointing to the start sentinel pointer, __CTOR_LIST__
// and __DTOR_LIST__ respectively.
void Writer::insertCtorDtorSymbols() {
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    AbsolutePointerChunk *ctorListHead = make<AbsolutePointerChunk>(symtab, -1);
    AbsolutePointerChunk *ctorListEnd = make<AbsolutePointerChunk>(symtab, 0);
    AbsolutePointerChunk *dtorListHead = make<AbsolutePointerChunk>(symtab, -1);
    AbsolutePointerChunk *dtorListEnd = make<AbsolutePointerChunk>(symtab, 0);
    ctorsSec->insertChunkAtStart(ctorListHead);
    ctorsSec->addChunk(ctorListEnd);
    dtorsSec->insertChunkAtStart(dtorListHead);
    dtorsSec->addChunk(dtorListEnd);

    Symbol *ctorListSym = symtab.findUnderscore("__CTOR_LIST__");
    Symbol *dtorListSym = symtab.findUnderscore("__DTOR_LIST__");
    replaceSymbol<DefinedSynthetic>(ctorListSym, ctorListSym->getName(),
                                    ctorListHead);
    replaceSymbol<DefinedSynthetic>(dtorListSym, dtorListSym->getName(),
                                    dtorListHead);
  });

  if (ctx.hybridSymtab) {
    ctorsSec->splitECChunks();
    dtorsSec->splitECChunks();
  }
}

// Places the symbols that SymbolTable::addStartStopSymbols defined: __start_X
// at the start of run X's first live section and __stop_X at the end of its
// last, and _etext, _edata and _end at the ends of .text, of .data's
// initialized data and of .data.
void Writer::placeStartStopSymbols() {
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    for (SymbolTable::SectionRun &run : symtab.sectionRuns) {
      Chunk *first = nullptr, *last = nullptr;
      OutputSection *os = nullptr;
      bool split = false;
      for (SectionChunk *c : run.chunks) {
        if (!c->live)
          continue;
        OutputSection *s = ctx.getOutputSection(c);
        split |= os && s != os;
        os = s;
        if (!first || c->getRVA() < first->getRVA())
          first = c;
        if (!last ||
            c->getRVA() + c->getSize() > last->getRVA() + last->getSize())
          last = c;
      }
      // A run whose sections were all collected is empty: both bounds stay at
      // the image base.
      if (!first)
        continue;
      if (split) {
        Err(ctx) << "section " << run.name
                 << " is split across output sections and cannot be bounded "
                    "by __start_"
                 << run.name << " and __stop_" << run.name;
        continue;
      }
      if (run.start)
        replaceSymbol<DefinedSynthetic>(run.start, run.start->getName(), first,
                                        first->leftOut);
      if (run.stop)
        replaceSymbol<DefinedSynthetic>(run.stop, run.stop->getName(), last,
                                        last->getSize());
    }

    for (Symbol *sym : symtab.boundarySymbols) {
      StringRef name = sym->getName();
      if (ctx.config.machine == I386)
        name = name.drop_front();
      name.consume_front("_");
      OutputSection *sec = name == "etext" ? textSec : dataSec;
      if (!sec->getVirtualSize()) {
        // A weak reference keeps its default of zero.
        if (!isa<DefinedAbsolute>(sym))
          Err(ctx) << sym->getName() << " is referenced, but the image has no "
                   << sec->name << " section";
        continue;
      }
      // _edata ends the initialized data, which precedes the uninitialized.
      auto it = sec->chunks.end();
      if (name == "edata")
        it = llvm::find_if(llvm::reverse(sec->chunks), [](Chunk *c) {
               return c->hasData;
             }).base();
      if (it == sec->chunks.begin())
        replaceSymbol<DefinedSynthetic>(sym, sym->getName(), *it);
      else
        replaceSymbol<DefinedSynthetic>(sym, sym->getName(), it[-1],
                                        it[-1]->getSize());
    }
  });
}

// MinGW (really, Cygwin) specific.
// The Cygwin startup code uses __data_start__ __data_end__ __bss_start__
// and __bss_end__ to know what to copy during fork emulation.
void Writer::insertBssDataStartEndSymbols() {
  if (!dataSec->chunks.empty()) {
    Symbol *dataStartSym = ctx.symtab.find("__data_start__");
    Symbol *dataEndSym = ctx.symtab.find("__data_end__");
    Chunk *endChunk = dataSec->chunks.back();
    replaceSymbol<DefinedSynthetic>(dataStartSym, dataStartSym->getName(),
                                    dataSec->chunks.front());
    replaceSymbol<DefinedSynthetic>(dataEndSym, dataEndSym->getName(), endChunk,
                                    endChunk->getSize());
  }

  if (!bssSec->chunks.empty()) {
    Symbol *bssStartSym = ctx.symtab.find("__bss_start__");
    Symbol *bssEndSym = ctx.symtab.find("__bss_end__");
    Chunk *endChunk = bssSec->chunks.back();
    replaceSymbol<DefinedSynthetic>(bssStartSym, bssStartSym->getName(),
                                    bssSec->chunks.front());
    replaceSymbol<DefinedSynthetic>(bssEndSym, bssEndSym->getName(), endChunk,
                                    endChunk->getSize());
  }
}

// Handles /section options to allow users to overwrite
// section attributes.
// A typed image keeps whole, and read-only, the section of what its fill
// writes as it starts, and its own thread-local template, which a runtime
// reads as one only where it is so. Returns why name is such a section.
const char *Writer::getOwnSection(StringRef name) const {
  if (name == ".sealed" && ctx.fillDone)
    return "holds what the image writes as it starts and nothing else";
  if (name == ".tls" && !ctx.tlsTemplate.empty())
    return "is the image's thread-local template";
  return nullptr;
}

void Writer::setSectionPermissions() {
  llvm::TimeTraceScope timeScope("Sections permissions");
  for (auto &p : ctx.config.section) {
    StringRef name = p.first;
    uint32_t perm = p.second;
    if (const char *why = getOwnSection(name)) {
      Err(ctx) << "/section: cannot change '" << name << "': it " << why;
      continue;
    }
    for (OutputSection *sec : ctx.outputSections)
      if (sec->name == name)
        sec->setPermissions(perm);
  }
}

// Set symbols used by ARM64EC metadata.
void Writer::setECSymbols() {
  if (!ctx.symtab.isEC())
    return;

  llvm::stable_sort(exportThunks, [](const std::pair<Chunk *, Defined *> &a,
                                     const std::pair<Chunk *, Defined *> &b) {
    return a.first->getRVA() < b.first->getRVA();
  });

  ChunkRange &chpePdata = ctx.config.machine == ARM64X ? hybridPdata : pdata;
  Symbol *rfeTableSym = ctx.symtab.findUnderscore("__arm64x_extra_rfe_table");
  replaceSymbol<DefinedSynthetic>(rfeTableSym, "__arm64x_extra_rfe_table",
                                  chpePdata.first);

  if (chpePdata.first) {
    Symbol *rfeSizeSym =
        ctx.symtab.findUnderscore("__arm64x_extra_rfe_table_size");
    cast<DefinedAbsolute>(rfeSizeSym)
        ->setVA(chpePdata.last->getRVA() + chpePdata.last->getSize() -
                chpePdata.first->getRVA());
  }

  Symbol *rangesCountSym =
      ctx.symtab.findUnderscore("__x64_code_ranges_to_entry_points_count");
  cast<DefinedAbsolute>(rangesCountSym)->setVA(exportThunks.size());

  Symbol *entryPointCountSym =
      ctx.symtab.findUnderscore("__arm64x_redirection_metadata_count");
  cast<DefinedAbsolute>(entryPointCountSym)->setVA(exportThunks.size());

  Symbol *iatSym = ctx.symtab.findUnderscore("__hybrid_auxiliary_iat");
  replaceSymbol<DefinedSynthetic>(iatSym, "__hybrid_auxiliary_iat",
                                  idata.auxIat.empty() ? nullptr
                                                       : idata.auxIat.front());

  Symbol *iatCopySym = ctx.symtab.findUnderscore("__hybrid_auxiliary_iat_copy");
  replaceSymbol<DefinedSynthetic>(
      iatCopySym, "__hybrid_auxiliary_iat_copy",
      idata.auxIatCopy.empty() ? nullptr : idata.auxIatCopy.front());

  Symbol *delayIatSym =
      ctx.symtab.findUnderscore("__hybrid_auxiliary_delayload_iat");
  replaceSymbol<DefinedSynthetic>(
      delayIatSym, "__hybrid_auxiliary_delayload_iat",
      delayIdata.getAuxIat().empty() ? nullptr
                                     : delayIdata.getAuxIat().front());

  Symbol *delayIatCopySym =
      ctx.symtab.findUnderscore("__hybrid_auxiliary_delayload_iat_copy");
  replaceSymbol<DefinedSynthetic>(
      delayIatCopySym, "__hybrid_auxiliary_delayload_iat_copy",
      delayIdata.getAuxIatCopy().empty() ? nullptr
                                         : delayIdata.getAuxIatCopy().front());

  if (ctx.config.machine == ARM64X) {
    // For the hybrid image, set the alternate entry point to the EC entry
    // point. In the hybrid view, it is swapped to the native entry point
    // using ARM64X relocations.
    if (auto altEntrySym = cast_or_null<Defined>(ctx.symtab.entry)) {
      // If the entry is an EC export thunk, use its target instead.
      if (auto thunkChunk =
              dyn_cast<ECExportThunkChunk>(altEntrySym->getChunk()))
        altEntrySym = thunkChunk->target;
      ctx.symtab.findUnderscore("__arm64x_native_entrypoint")
          ->replaceKeepingName(altEntrySym, sizeof(SymbolUnion));
    }

    if (ctx.symtab.edataStart)
      ctx.dynamicRelocs->set(
          dataDirOffset64 + EXPORT_TABLE * sizeof(data_directory) +
              offsetof(data_directory, Size),
          ctx.symtab.edataEnd->getRVA() - ctx.symtab.edataStart->getRVA() +
              ctx.symtab.edataEnd->getSize());
    if (hybridPdata.first)
      ctx.dynamicRelocs->set(
          dataDirOffset64 + EXCEPTION_TABLE * sizeof(data_directory) +
              offsetof(data_directory, Size),
          hybridPdata.last->getRVA() - hybridPdata.first->getRVA() +
              hybridPdata.last->getSize());
    if (chpeSym && pdata.first)
      ctx.dynamicRelocs->set(
          chpeSym->getRVA() + offsetof(chpe_metadata, ExtraRFETableSize),
          pdata.last->getRVA() + pdata.last->getSize() - pdata.first->getRVA());
  }

  for (SameAddressThunkARM64EC *thunk : ctx.symtab.sameAddressThunks)
    thunk->setDynamicRelocs(ctx);
}

// Write section contents to a mmap'ed file.
void Writer::writeSections() {
  llvm::TimeTraceScope timeScope("Write sections");
  uint8_t *buf = buffer->getBufferStart();
  for (OutputSection *sec : ctx.outputSections) {
    uint8_t *secBuf = buf + sec->getFileOff();
    // Fill gaps between functions in .text with INT3 instructions
    // instead of leaving as NUL bytes (which can be interpreted as
    // ADD instructions). Only fill the gaps between chunks. Most
    // chunks overwrite it anyway, but uninitialized data chunks
    // merged into a code section don't.
    // Where the jump that ended a section went, control runs through the
    // gap to the chunk after it, which no-operations then fill.
    if (sec->header.Characteristics & IMAGE_SCN_CNT_CODE) {
      bool traps = ctx.config.machine == AMD64 || ctx.config.machine == I386;
      uint32_t prevEnd = 0;
      uint32_t rawSize = sec->getRawSize();
      const Chunk *before = nullptr;
      for (Chunk *c : sec->chunks) {
        uint32_t off = c->getRVA() - sec->getRVA();
        // Chunks without data (e.g., .bss) have virtual addresses beyond
        // rawSize; stop filling when we reach the end of raw data.
        if (off >= rawSize)
          break;
        // The gap runs to the chunk's first byte that the image holds.
        uint32_t gap = off + c->leftOut - prevEnd;
        if (before && fallsThrough(before))
          getTarget(ctx.config.machine)
              .writePadding(secBuf + prevEnd, gap, 15 << 5);
        else if (traps)
          memset(secBuf + prevEnd, 0xCC, gap);
        prevEnd = std::min(off + static_cast<uint32_t>(c->getSize()), rawSize);
        before = c;
      }
      if (traps)
        memset(secBuf + prevEnd, 0xCC, rawSize - prevEnd);
    }

    parallelForEach(sec->chunks, [&](Chunk *c) {
      uint8_t *buf = secBuf + c->getRVA() - sec->getRVA();
      c->writeTo(buf);

      // Write the offset to EC entry thunk preceding section contents. The low
      // bit is always set, so it's effectively an offset from the last byte of
      // the offset.
      if (Defined *entryThunk = c->getEntryThunk())
        write32le(buf - sizeof(uint32_t),
                  entryThunk->getRVA() - c->getRVA() + 1);
    });
  }

  // A sealed function's type IDs, where the image holds them, are the type
  // that no function has. Where the image leaves its prefix out, a check
  // reads what precedes the function, which must not read as one: the
  // marker's end and the move, or the marker's start of a prefix with a
  // virtual call's word.
  for (auto [d, words] : sealed) {
    OutputSection *sec = ctx.getOutputSection(d->getChunk());
    uint8_t *entry = buf + sec->getFileOff() + d->getRVA() - sec->getRVA();
    if (d->getChunk()->leftOut == d->getValue()) {
      if (read32le(entry - 8) == getTypePrefixPattern(prefixMarker, 0) >> 32 ||
          (read32le(entry - 12) | LinkFactThreadPointerEntry << 16) ==
              uint32_t(getTypePrefixPattern(prefixMarker, 3)))
        Err(ctx) << "cannot leave out the KCFI prefix of " << d->getName()
                 << ": the bytes before its entry read as one";
      continue;
    }
    entry -= prefixPatch;
    write32le(entry - 4, SealedTypeId);
    if (words & LinkFactVfnType)
      write32le(entry - 12 - 4 * llvm::popcount(words), SealedTypeId);
  }
}

// The image's relocations for the PDB's Fixup Data stream, as link.exe lists
// them under /debugtype:fixup: a record for each relocation that names a
// symbol, at the place the link left its site, under its type's number, a
// PAIR's at the site of the relocation it follows; none where the link
// deleted the site or the target is absolute, nor for x86-64's EHANDLER
// outside the exception table. The flags are the kind of the symbol that the
// object names, 0x8000 a function and 0x4000 a label, and 0x2000 for a
// section-relative reference into the loader's thread-local template. The
// exception table's records follow, where its sort put their entries, and
// the last is the debug directory's reference to the CodeView record.
std::vector<uint8_t> Writer::getFixupData() {
  if (!(ctx.config.debugTypes & unsigned(coff::DebugType::Fixup)) || !buildId)
    return {};
  struct Record {
    ulittle16_t type, flags;
    ulittle32_t rva, target;
  };
  std::vector<Record> records, table;
  for (OutputSection *os : ctx.outputSections) {
    for (Chunk *c : os->chunks) {
      auto *sc = dyn_cast<SectionChunk>(c);
      ArrayRef<coff_relocation> rels =
          sc ? sc->getRelocs() : ArrayRef<coff_relocation>();
      if (rels.empty())
        continue;
      const SectionAux *s = sc->getAux();
      if (s && s->relocs.empty())
        s = nullptr;
      uint16_t machine = sc->getMachine();
      bool x64 = machine == AMD64;
      ChunkRange &range =
          x64 && ctx.config.machine != AMD64 ? hybridPdata : pdata;
      size_t entrySize = x64 ? 12 : 8;
      bool sorted = range.first && sc->getRVA() >= range.first->getRVA() &&
                    sc->getRVA() <= range.last->getRVA();
      SmallVector<uint8_t, 0> entries(sorted ? sc->getSize() : 0);
      if (sorted)
        sc->writeTo(entries.data());
      uint32_t site = 0;
      bool absolute = false;
      for (size_t i = 0, e = rels.size(); i != e; ++i) {
        const coff_relocation &rel = rels[i];
        const COFF::RelocRow *row = COFF::getRelocRow(machine, rel.Type);
        if (relocationNamesNoSymbol(machine, rel.Type) ||
            (s && s->relocs[i].is(Mode::Dead)))
          continue;
        Symbol *target = s ? s->relocs[i].sym : sc->getRelocTarget(rel);
        if (!row || !row->has(COFF::RelocFlag::Pair)) {
          site = mapOffset(*sc, rel.VirtualAddress);
          absolute =
              !isa_and_nonnull<Defined>(target) || isa<DefinedAbsolute>(target);
        }
        auto *d = dyn_cast_or_null<Defined>(target);
        if (absolute || !d ||
            (d->getChunk() && !ctx.getOutputSection(d->getChunk())) ||
            (x64 && rel.Type == IMAGE_REL_AMD64_EHANDLER && !sorted))
          continue;
        COFFSymbolRef ref =
            check(sc->file->getCOFFObj()->getSymbol(rel.SymbolTableIndex));
        uint16_t flags = 0;
        if (ref.getStorageClass() == IMAGE_SYM_CLASS_LABEL)
          flags = 0x4000;
        else if ((ref.getType() & 0x30) == IMAGE_SYM_DTYPE_FUNCTION << 4 &&
                 (ref.getStorageClass() == IMAGE_SYM_CLASS_EXTERNAL ||
                  ref.getStorageClass() == IMAGE_SYM_CLASS_STATIC ||
                  ref.getStorageClass() == IMAGE_SYM_CLASS_WEAK_EXTERNAL))
          flags = 0x8000;
        uint32_t rva = sc->getRVA() + site;
        if (sorted) {
          // The entry went where the sort put its first field.
          uint32_t begin = read32le(&entries[site - site % entrySize]);
          const uint8_t *buf = buffer->getBufferStart() + os->getFileOff() +
                               range.first->getRVA() - os->getRVA();
          size_t entry = 0,
                 count = (range.last->getRVA() + range.last->getSize() -
                          range.first->getRVA()) /
                         entrySize;
          while (entry != count) {
            size_t mid = (entry + count) / 2;
            if (read32le(buf + mid * entrySize) < begin)
              entry = mid + 1;
            else
              count = mid;
          }
          rva = range.first->getRVA() + entry * entrySize + site % entrySize;
        } else if (row && row->Expr == COFF::RelocExpr::SecRel &&
                   getLoaderTlsStart(ctx, d->getRVA())) {
          flags |= 0x2000;
        }
        (sorted ? table : records)
            .push_back({ulittle16_t(rel.Type), ulittle16_t(flags),
                        ulittle32_t(rva), ulittle32_t(d->getRVA())});
      }
    }
  }
  llvm::stable_sort(
      table, [](const Record &a, const Record &b) { return a.rva < b.rva; });
  llvm::append_range(records, table);
  MachineTypes machine = ctx.config.machine;
  uint16_t type = machine == I386 ? IMAGE_REL_I386_DIR32NB
                  : machine == ARM64 || machine == ARM64X
                      ? IMAGE_REL_ARM64_ADDR32NB
                      : IMAGE_REL_AMD64_ADDR32NB;
  records.push_back({ulittle16_t(type), ulittle16_t(0),
                     ulittle32_t(debugDirectory->getRVA() +
                                 offsetof(debug_directory, AddressOfRawData)),
                     ulittle32_t(buildId->getRVA())});
  auto *bytes = reinterpret_cast<const uint8_t *>(records.data());
  return std::vector<uint8_t>(bytes, bytes + records.size() * sizeof(Record));
}

void Writer::writeBuildId() {
  llvm::TimeTraceScope timeScope("Write build ID");

  // There are two important parts to the build ID.
  // 1) If building with debug info, the COFF debug directory contains a
  //    timestamp as well as a Guid and Age of the PDB.
  // 2) In all cases, the PE COFF file header also contains a timestamp.
  // For reproducibility, instead of a timestamp we want to use a hash of the
  // PE contents.
  Configuration *config = &ctx.config;
  bool generateSyntheticBuildId = config->buildIDHash == BuildIDHash::Binary;
  if (generateSyntheticBuildId) {
    assert(buildId && "BuildId is not set!");
    // BuildId->BuildId was filled in when the PDB was written.
  }

  // At this point the only fields in the COFF file which remain unset are the
  // "timestamp" in the COFF file header, and the ones in the coff debug
  // directory.  Now we can hash the file and write that hash to the various
  // timestamp fields in the file.
  StringRef outputFileData(
      reinterpret_cast<const char *>(buffer->getBufferStart()),
      buffer->getBufferSize());

  uint32_t timestamp = config->timestamp;
  uint64_t hash = 0;

  if (config->repro || generateSyntheticBuildId)
    hash = xxh3_64bits(outputFileData);

  if (config->repro)
    timestamp = static_cast<uint32_t>(hash);

  if (generateSyntheticBuildId) {
    buildId->buildId->PDB70.CVSignature = OMF::Signature::PDB70;
    buildId->buildId->PDB70.Age = 1;
    memcpy(buildId->buildId->PDB70.Signature, &hash, 8);
    // xxhash only gives us 8 bytes, so put some fixed data in the other half.
    memcpy(&buildId->buildId->PDB70.Signature[8], "LLD PDB.", 8);
  }

  if (debugDirectory)
    debugDirectory->setTimeDateStamp(timestamp);

  uint8_t *buf = buffer->getBufferStart();
  buf += dosStubSize + sizeof(PEMagic);
  object::coff_file_header *coffHeader =
      reinterpret_cast<coff_file_header *>(buf);
  coffHeader->TimeDateStamp = timestamp;
}

// Sort .pdata section contents according to PE/COFF spec 5.5.
template <typename T>
void Writer::sortExceptionTable(ChunkRange &exceptionTable) {
  if (!exceptionTable.first)
    return;

  // We assume .pdata contains function table entries only.
  auto bufAddr = [&](Chunk *c) {
    OutputSection *os = ctx.getOutputSection(c);
    return buffer->getBufferStart() + os->getFileOff() + c->getRVA() -
           os->getRVA();
  };
  uint8_t *begin = bufAddr(exceptionTable.first);
  uint8_t *end = bufAddr(exceptionTable.last) + exceptionTable.last->getSize();
  if ((end - begin) % sizeof(T) != 0) {
    Fatal(ctx) << "unexpected .pdata size: " << (end - begin)
               << " is not a multiple of " << sizeof(T);
  }

  parallelSort(MutableArrayRef<T>(reinterpret_cast<T *>(begin),
                                  reinterpret_cast<T *>(end)),
               [](const T &a, const T &b) { return a.begin < b.begin; });
}

// Sort .pdata section contents according to PE/COFF spec 5.5.
void Writer::sortExceptionTables() {
  llvm::TimeTraceScope timeScope("Sort exception table");

  struct EntryX64 {
    ulittle32_t begin, end, unwind;
  };
  struct EntryArm {
    ulittle32_t begin, unwind;
  };

  switch (ctx.config.machine) {
  case AMD64:
    sortExceptionTable<EntryX64>(pdata);
    break;
  case ARM64EC:
  case ARM64X:
    sortExceptionTable<EntryX64>(hybridPdata);
    [[fallthrough]];
  case ARMNT:
  case ARM64:
    sortExceptionTable<EntryArm>(pdata);
    break;
  default:
    if (pdata.first)
      ctx.e.errs() << "warning: don't know how to handle .pdata\n";
    break;
  }
}

// The CRT section contains, among other things, the array of function
// pointers that initialize every global variable that is not trivially
// constructed. The CRT calls them one after the other prior to invoking
// main().
//
// As per C++ spec, 3.6.2/2.3,
// "Variables with ordered initialization defined within a single
// translation unit shall be initialized in the order of their definitions
// in the translation unit"
//
// It is therefore critical to sort the chunks containing the function
// pointers in the order that they are listed in the object file (top to
// bottom), otherwise global objects might not be initialized in the
// correct order.
void Writer::sortCRTSectionChunks(std::vector<Chunk *> &chunks) {
  auto sectionChunkOrder = [](const Chunk *a, const Chunk *b) {
    auto sa = dyn_cast<SectionChunk>(a);
    auto sb = dyn_cast<SectionChunk>(b);
    assert(sa && sb && "Non-section chunks in CRT section!");

    StringRef sAObj = sa->file->mb.getBufferIdentifier();
    StringRef sBObj = sb->file->mb.getBufferIdentifier();

    return sAObj == sBObj && sa->getSectionNumber() < sb->getSectionNumber();
  };
  llvm::stable_sort(chunks, sectionChunkOrder);

  if (ctx.config.verbose) {
    for (auto &c : chunks) {
      auto sc = dyn_cast<SectionChunk>(c);
      Log(ctx) << "  " << sc->file->mb.getBufferIdentifier().str()
               << ", SectionID: " << sc->getSectionNumber();
    }
  }
}

OutputSection *Writer::findSection(StringRef name) {
  for (OutputSection *sec : ctx.outputSections)
    if (sec->name == name)
      return sec;
  return nullptr;
}

uint32_t Writer::getSizeOfInitializedData() {
  uint32_t res = 0;
  for (OutputSection *s : ctx.outputSections)
    if (s->header.Characteristics & IMAGE_SCN_CNT_INITIALIZED_DATA)
      res += s->getRawSize();
  return res;
}

// Add base relocations to .reloc section.
void Writer::addBaserels() {
  if (!ctx.config.relocatable)
    return;
  std::vector<Baserel> v;
  for (OutputSection *sec : ctx.outputSections) {
    if (sec->header.Characteristics & IMAGE_SCN_MEM_DISCARDABLE)
      continue;
    llvm::TimeTraceScope timeScope("Base relocations: ", sec->name);
    // Collect all locations for base relocations.
    for (Chunk *c : sec->chunks)
      c->getBaserels(&v);
    // Add the addresses to .reloc section.
    if (!v.empty())
      addBaserelBlocks(v);
    v.clear();
  }
}

// Add addresses to .reloc section. Note that addresses are grouped by page.
void Writer::addBaserelBlocks(std::vector<Baserel> &v) {
  const uint32_t mask = ~uint32_t(pageSize - 1);
  uint32_t page = v[0].rva & mask;
  size_t i = 0, j = 1;
  llvm::sort(v,
             [](const Baserel &x, const Baserel &y) { return x.rva < y.rva; });
  for (size_t e = v.size(); j < e; ++j) {
    uint32_t p = v[j].rva & mask;
    if (p == page)
      continue;
    relocSec->addChunk(make<BaserelChunk>(page, &v[i], &v[0] + j));
    i = j;
    page = p;
  }
  if (i == j)
    return;
  relocSec->addChunk(make<BaserelChunk>(page, &v[i], &v[0] + j));
}

void Writer::createDynamicRelocs() {
  if (ctx.config.machine != ARM64X)
    return;

  // Adjust the Machine field in the COFF header to AMD64.
  ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint16_t),
                         coffHeaderOffset + offsetof(coff_file_header, Machine),
                         AMD64);

  if (ctx.symtab.entry != ctx.hybridSymtab->entry ||
      pdata.first != hybridPdata.first) {
    chpeSym = cast_or_null<DefinedRegular>(
        ctx.symtab.findUnderscore("__chpe_metadata"));
    if (!chpeSym)
      Warn(ctx) << "'__chpe_metadata' is missing for ARM64X target";
  }

  if (ctx.symtab.entry != ctx.hybridSymtab->entry) {
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           peHeaderOffset +
                               offsetof(pe32plus_header, AddressOfEntryPoint),
                           cast_or_null<Defined>(ctx.symtab.entry));

    // Swap the alternate entry point in the CHPE metadata.
    if (chpeSym)
      ctx.dynamicRelocs->add(
          IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
          Arm64XRelocVal(chpeSym, offsetof(chpe_metadata, AlternateEntryPoint)),
          cast_or_null<Defined>(ctx.hybridSymtab->entry));
  }

  if (ctx.symtab.edataStart != ctx.hybridSymtab->edataStart) {
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           dataDirOffset64 +
                               EXPORT_TABLE * sizeof(data_directory) +
                               offsetof(data_directory, RelativeVirtualAddress),
                           ctx.symtab.edataStart);
    // The Size value is assigned after addresses are finalized.
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           dataDirOffset64 +
                               EXPORT_TABLE * sizeof(data_directory) +
                               offsetof(data_directory, Size));
  }

  if (pdata.first != hybridPdata.first) {
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           dataDirOffset64 +
                               EXCEPTION_TABLE * sizeof(data_directory) +
                               offsetof(data_directory, RelativeVirtualAddress),
                           hybridPdata.first);
    // The Size value is assigned after addresses are finalized.
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           dataDirOffset64 +
                               EXCEPTION_TABLE * sizeof(data_directory) +
                               offsetof(data_directory, Size));

    // Swap ExtraRFETable in the CHPE metadata.
    if (chpeSym) {
      ctx.dynamicRelocs->add(
          IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
          Arm64XRelocVal(chpeSym, offsetof(chpe_metadata, ExtraRFETable)),
          pdata.first);
      // The Size value is assigned after addresses are finalized.
      ctx.dynamicRelocs->add(
          IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
          Arm64XRelocVal(chpeSym, offsetof(chpe_metadata, ExtraRFETableSize)));
    }
  }

  // Set the hybrid load config to the EC load config.
  ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                         dataDirOffset64 +
                             LOAD_CONFIG_TABLE * sizeof(data_directory) +
                             offsetof(data_directory, RelativeVirtualAddress),
                         ctx.symtab.loadConfigSym);
  ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                         dataDirOffset64 +
                             LOAD_CONFIG_TABLE * sizeof(data_directory) +
                             offsetof(data_directory, Size),
                         ctx.symtab.loadConfigSize);

  auto nativeTlsUsed =
      dyn_cast_or_null<Defined>(ctx.hybridSymtab->findUnderscore("_tls_used"));
  auto ecTlsUsed =
      dyn_cast_or_null<Defined>(ctx.symtab.findUnderscore("_tls_used"));
  if (nativeTlsUsed || ecTlsUsed) {
    ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
                           dataDirOffset64 +
                               TLS_TABLE * sizeof(data_directory) +
                               offsetof(data_directory, RelativeVirtualAddress),
                           Arm64XRelocVal(ecTlsUsed));
    if (!nativeTlsUsed || !ecTlsUsed)
      ctx.dynamicRelocs->add(
          IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE, sizeof(uint32_t),
          dataDirOffset64 + TLS_TABLE * sizeof(data_directory) +
              offsetof(data_directory, Size),
          ecTlsUsed ? sizeof(coff_tls_directory64) : 0);
  }
}

PartialSection *Writer::createPartialSection(StringRef name,
                                             uint32_t outChars) {
  PartialSection *&pSec = partialSections[{name, outChars}];
  if (pSec)
    return pSec;
  pSec = make<PartialSection>(name, outChars);
  return pSec;
}

PartialSection *Writer::findPartialSection(StringRef name, uint32_t outChars) {
  auto it = partialSections.find({name, outChars});
  if (it != partialSections.end())
    return it->second;
  return nullptr;
}

void Writer::fixTlsAlignment(SymbolTable &symtab) {
  Defined *tlsSym =
      dyn_cast_or_null<Defined>(symtab.findUnderscore("_tls_used"));
  if (!tlsSym)
    return;

  OutputSection *sec = ctx.getOutputSection(tlsSym->getChunk());
  assert(sec && tlsSym->getRVA() >= sec->getRVA() &&
         "no output section for _tls_used");

  uint8_t *secBuf = buffer->getBufferStart() + sec->getFileOff();
  uint64_t tlsOffset = tlsSym->getRVA() - sec->getRVA();
  uint64_t directorySize = ctx.config.is64()
                               ? sizeof(object::coff_tls_directory64)
                               : sizeof(object::coff_tls_directory32);

  if (tlsOffset + directorySize > sec->getRawSize())
    Fatal(ctx) << "_tls_used sym is malformed";

  if (ctx.config.is64()) {
    object::coff_tls_directory64 *tlsDir =
        reinterpret_cast<object::coff_tls_directory64 *>(&secBuf[tlsOffset]);
    tlsDir->setAlignment(tlsAlignment);
  } else {
    object::coff_tls_directory32 *tlsDir =
        reinterpret_cast<object::coff_tls_directory32 *>(&secBuf[tlsOffset]);
    tlsDir->setAlignment(tlsAlignment);
  }
}

void Writer::prepareLoadConfig() {
  ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
    if (!symtab.loadConfigSym)
      return;

    OutputSection *sec = ctx.getOutputSection(symtab.loadConfigSym->getChunk());
    uint8_t *secBuf = buffer->getBufferStart() + sec->getFileOff();
    uint8_t *symBuf = secBuf + (symtab.loadConfigSym->getRVA() - sec->getRVA());

    if (ctx.config.is64())
      prepareLoadConfig(symtab,
                        reinterpret_cast<coff_load_configuration64 *>(symBuf));
    else
      prepareLoadConfig(symtab,
                        reinterpret_cast<coff_load_configuration32 *>(symBuf));
  });
}

template <typename T>
void Writer::prepareLoadConfig(SymbolTable &symtab, T *loadConfig) {
  size_t loadConfigSize = loadConfig->Size;

#define RETURN_IF_NOT_CONTAINS(field)                                          \
  if (loadConfigSize < offsetof(T, field) + sizeof(T::field)) {                \
    Warn(ctx) << "'_load_config_used' structure too small to include " #field; \
    return;                                                                    \
  }

#define IF_CONTAINS(field)                                                     \
  if (loadConfigSize >= offsetof(T, field) + sizeof(T::field))

#define CHECK_VA(field, sym)                                                   \
  if (auto *s = dyn_cast<DefinedSynthetic>(symtab.findUnderscore(sym)))        \
    if (loadConfig->field != ctx.config.imageBase + s->getRVA())               \
      Warn(ctx) << #field " not set correctly in '_load_config_used'";

#define CHECK_ABSOLUTE(field, sym)                                             \
  if (auto *s = dyn_cast<DefinedAbsolute>(symtab.findUnderscore(sym)))         \
    if (loadConfig->field != s->getVA())                                       \
      Warn(ctx) << #field " not set correctly in '_load_config_used'";

  if (ctx.config.dependentLoadFlags) {
    RETURN_IF_NOT_CONTAINS(DependentLoadFlags)
    loadConfig->DependentLoadFlags = ctx.config.dependentLoadFlags;
  }

  if (ctx.dynamicRelocs) {
    IF_CONTAINS(DynamicValueRelocTableSection) {
      loadConfig->DynamicValueRelocTableSection = relocSec->sectionIndex;
      loadConfig->DynamicValueRelocTableOffset =
          ctx.dynamicRelocs->getRVA() - relocSec->getRVA();
    }
    else {
      Warn(ctx) << "'_load_config_used' structure too small to include dynamic "
                   "relocations";
    }
  }

  IF_CONTAINS(CHPEMetadataPointer) {
    // On ARM64X, only the EC version of the load config contains
    // CHPEMetadataPointer. Copy its value to the native load config.
    if (ctx.config.machine == ARM64X && !symtab.isEC() &&
        ctx.symtab.loadConfigSize >=
            offsetof(T, CHPEMetadataPointer) + sizeof(T::CHPEMetadataPointer)) {
      OutputSection *sec =
          ctx.getOutputSection(ctx.symtab.loadConfigSym->getChunk());
      uint8_t *secBuf = buffer->getBufferStart() + sec->getFileOff();
      auto hybridLoadConfig =
          reinterpret_cast<const coff_load_configuration64 *>(
              secBuf + (ctx.symtab.loadConfigSym->getRVA() - sec->getRVA()));
      loadConfig->CHPEMetadataPointer = hybridLoadConfig->CHPEMetadataPointer;
    }
  }

  if (ctx.config.guardCF == GuardCFLevel::Off)
    return;
  RETURN_IF_NOT_CONTAINS(GuardFlags)
  CHECK_VA(GuardCFFunctionTable, "__guard_fids_table")
  CHECK_ABSOLUTE(GuardCFFunctionCount, "__guard_fids_count")
  CHECK_ABSOLUTE(GuardFlags, "__guard_flags")
  IF_CONTAINS(GuardAddressTakenIatEntryCount) {
    CHECK_VA(GuardAddressTakenIatEntryTable, "__guard_iat_table")
    CHECK_ABSOLUTE(GuardAddressTakenIatEntryCount, "__guard_iat_count")
  }

  if (!(ctx.config.guardCF & GuardCFLevel::LongJmp))
    return;
  RETURN_IF_NOT_CONTAINS(GuardLongJumpTargetCount)
  CHECK_VA(GuardLongJumpTargetTable, "__guard_longjmp_table")
  CHECK_ABSOLUTE(GuardLongJumpTargetCount, "__guard_longjmp_count")

  if (!(ctx.config.guardCF & GuardCFLevel::EHCont))
    return;
  RETURN_IF_NOT_CONTAINS(GuardEHContinuationCount)
  CHECK_VA(GuardEHContinuationTable, "__guard_eh_cont_table")
  CHECK_ABSOLUTE(GuardEHContinuationCount, "__guard_eh_cont_count")

#undef RETURN_IF_NOT_CONTAINS
#undef IF_CONTAINS
#undef CHECK_VA
#undef CHECK_ABSOLUTE
}

void Writer::printSummary() {
  if (!ctx.config.showSummary)
    return;

  SmallString<256> buffer;
  raw_svector_ostream stream(buffer);

  stream << center_justify("Summary", 80) << '\n'
         << std::string(80, '-') << '\n';

  auto print = [&](uint64_t v, StringRef s) {
    stream << formatv("{0}",
                      fmt_align(formatv("{0:N}", v), AlignStyle::Right, 20))
           << " " << s << '\n';
  };

  bool hasStats = ctx.pdbStats.has_value();

  print(ctx.objFileInstances.size(),
        "Input OBJ files (expanded from all cmd-line inputs)");
  print(ctx.consumedInputsSize,
        "Size of all consumed OBJ files (non-lazy), in bytes");
  print(ctx.typeServerSourceMappings.size(), "PDB type server dependencies");
  print(ctx.precompSourceMappings.size(), "Precomp OBJ dependencies");
  print(hasStats ? ctx.pdbStats->nbTypeRecords : 0, "Input debug type records");
  print(hasStats ? ctx.pdbStats->nbTypeRecordsBytes : 0,
        "Size of all input debug type records, in bytes");
  print(hasStats ? ctx.pdbStats->nbTPIrecords : 0, "Merged TPI records");
  print(hasStats ? ctx.pdbStats->nbIPIrecords : 0, "Merged IPI records");
  print(hasStats ? ctx.pdbStats->strTabSize : 0, "Output PDB strings");
  print(hasStats ? ctx.pdbStats->globalSymbols : 0, "Global symbol records");
  print(hasStats ? ctx.pdbStats->moduleSymbols : 0, "Module symbol records");
  print(hasStats ? ctx.pdbStats->publicSymbols : 0, "Public symbol records");

  if (hasStats)
    stream << ctx.pdbStats->largeInputTypeRecs;

  Msg(ctx) << buffer;
}
