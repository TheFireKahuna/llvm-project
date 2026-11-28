//===- Writer.cpp ---------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Writer.h"
#include "COFFLinkerContext.h"
#include "CallGraphSort.h"
#include "Config.h"
#include "DLL.h"
#include "ICF.h"
#include "InputFiles.h"
#include "LLDMapFile.h"
#include "MapFile.h"
#include "PDB.h"
#include "Relocations.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "lld/Common/ErrorHandler.h"
#include "lld/Common/Memory.h"
#include "lld/Common/Timer.h"
#include "lld/Common/X86Instructions.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/ScopeExit.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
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

// The unwind data of the ARM64 range thunks that a branch inside an unwind
// frame reaches, which ntdll would otherwise unwind as a leaf with the frame
// open: in .rdata, for each set of codes, a record that runs them at each of
// a thunk's three words; in .pdata, an entry for each thunk.
class ThunkUnwindChunk : public NonSectionChunk {
public:
  explicit ThunkUnwindChunk(ThunkUnwindChunk *records = nullptr)
      : records(records) {
    setAlignment(records ? 4 : 1);
  }
  size_t getSize() const override {
    return records ? 8 * thunks.size() : bytes.size();
  }
  void writeTo(uint8_t *buf) const override {
    if (!records)
      return (void)memcpy(buf, bytes.data(), bytes.size());
    for (auto [thunk, at] : thunks) {
      write32le(buf, thunk->getRVA());
      write32le(buf + 4, records->getRVA() + at);
      buf += 8;
    }
  }
  void add(Chunk *thunk, StringRef codes) {
    auto [it, fresh] = records->offsets.insert({codes, records->bytes.size()});
    if (fresh)
      llvm::append_range(records->bytes,
                         getBodyRecord(thunk->getSize() / 4, codes));
    records->setAlignment(4);
    thunks.push_back({thunk, it->second});
  }
  void clear() {
    thunks.clear();
    records->offsets.clear();
    records->bytes.clear();
  }

  ThunkUnwindChunk *records;
  std::vector<std::pair<Chunk *, uint32_t>> thunks;
  DenseMap<StringRef, uint32_t> offsets;
  std::vector<uint8_t> bytes;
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
  uint64_t getIatSize() const;
  void placeImportSlots();
  void placeDelayWords();
  void placeFillWords();
  void findFillRanges();
  void placeImportSlotSections();
  bool placesImportTablesFirst() const;
  void checkImportSlots();
  void appendImportThunks();
  void locateImportTables();
  void createExportTable();
  StringRef getMergeDestination(StringRef fromSection, StringRef toSection);
  void mergeSection(const std::map<StringRef, StringRef>::value_type &p);
  void mergeSections();
  void sortECChunks();
  void appendECImportTables();
  void removeUnusedSections();
  void layoutSections();
  void assignAddresses();
  using ThunkMap = DenseMap<std::pair<uint64_t, StringRef>, Defined *>;
  std::pair<Defined *, bool> getThunk(ThunkMap &lastThunks, Defined *target,
                                      StringRef codes, uint64_t p,
                                      const COFF::RelocRow &range, int margin,
                                      MachineTypes machine);
  bool createThunks(OutputSection *os, int margin);
  uint64_t getImageSpan();
  bool verifyRanges();
  void createECCodeMap();
  void finalizeAddresses();
  void countRVATableEntries();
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
  void markSymbolsWithRelocations(ObjFile *file, const SymbolRVASet &guardSlots,
                                  SymbolRVASet &usedSymbols,
                                  std::vector<Symbol *> &giatsSymbols);
  void addEHContTargets(ObjFile *file, SymbolRVASet &targets);
  void createGuardCFTables();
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
  void writePEChecksum();
  void sortSections();
  template <typename T> void sortExceptionTable(ChunkRange &exceptionTable);
  void sortExceptionTables();
  void createFixups();
  void sortCRTSectionChunks(std::vector<Chunk *> &chunks);
  void addSyntheticIdata();
  void sortBySectionOrder(std::vector<Chunk *> &chunks);
  // The places the call graph's order gives sections.
  DenseMap<const SectionChunk *, int> callGraphOrder;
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
  void createFunctionOverrides();
  void checkFunctionOverrides();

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
  // A word that an image with a TLS directory and no import states as its
  // import address table.
  Chunk *tlsGate = nullptr;
  // The last chunk of the import address table directory where it holds
  // read-only in-place slots, which follow the tables.
  Chunk *iatEnd = nullptr;
  // The sections that hold in-place slots and are laid out apart from the
  // rest of their sections: read-only ones after the import address tables,
  // writable ones at the end of .data.
  std::vector<Chunk *> slotRdata, slotData;
  // The read-only sections that hold in-place slots and keep their place, and
  // whether some are $ groups of .rdata.
  SmallPtrSet<Chunk *, 0> slotSections;
  // The sections of .rdata that hold a word the image's fill writes, which
  // leave for .sealed.
  SetVector<Chunk *> sealedChunks;
  bool slotRdataGroups = false;
  DelayLoadContents delayIdata;
  bool setNoSEHCharacteristic = false;
  // The alignments of the loader's thread-local template and the image's.
  uint32_t tlsAlignment = 0;
  uint32_t tlsImageAlignment = 0;
  // The guard tables, each with the symbol that holds its entry count.
  std::vector<std::pair<RVATableChunk *, StringRef>> rvaTables;
  // The scanned relocations range thunks redirected, with their targets.
  std::vector<std::pair<Relocation *, Symbol *>> thunkRedirects;
  // The narrow ARM64 branches, by section and relocation, that a layout left
  // out of reach.
  DenseSet<std::pair<const SectionChunk *, uint32_t>> narrowMisses;
  ThunkUnwindChunk *thunkUnwind = nullptr;

  DebugDirectoryChunk *debugDirectory = nullptr;
  std::vector<std::pair<COFF::DebugType, Chunk *>> debugRecords;
  CVDebugRecordChunk *buildId = nullptr;
  ArrayRef<uint8_t> sectionTable;

  // A record of the PDB's Fixup Data stream: a relocation's type, what its
  // target is, and where the two are in the image.
  struct Fixup {
    ulittle16_t type;
    ulittle16_t flags;
    ulittle32_t rva;
    ulittle32_t target;
  };
  std::vector<Fixup> fixups;

  // List of Arm64EC export thunks.
  std::vector<std::pair<Chunk *, Defined *>> exportThunks;

  uint64_t fileSize;
  uint32_t pointerToSymbolTable = 0;
  uint64_t sizeOfImage;
  uint64_t sizeOfHeaders;

  uint32_t dosStubSize;
  // The size of the DOS header and what follows it before the DOS program.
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
  OutputSection *ovraSec;
  OutputSection *didatSec;
  OutputSection *sealedSec;
  DelayIatPlacement delayIatPlacement = DelayIatPlacement::Data;
  OutputSection *a64xrmSec;
  OutputSection *rsrcSec;
  OutputSection *relocSec;
  // Whether assignAddresses leaves .reloc as it is.
  bool deferBaserels = false;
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

// The row of the branch by which relocation i of a section of machine m, of
// the given type, is ranged, or null where it reaches the whole image: the
// marker of a fused ARM64 call or jump that the scan made direct is a bl or b.
static const COFF::RelocRow *getRange(MachineTypes m, const ScannedSection *s,
                                      size_t i, uint16_t type) {
  const COFF::RelocRow *row = COFF::getRelocRow(m, type);
  if (!row)
    return nullptr;
  if (row->Use != COFF::FusedUse::None && s && isAnyArm64(m) &&
      (s->relocs[i].expr == R_LOCAL_CALL || s->relocs[i].expr == R_LOCAL_JUMP))
    return COFF::getRelocRow(m, IMAGE_REL_ARM64_BRANCH26);
  return COFF::getBranchReach(row->Field) ? row : nullptr;
}

// Whether a branch of the given range at p reaches s, with margin bytes to
// spare on either side.
static bool reaches(const COFF::RelocRow &range, uint64_t s, uint64_t p,
                    int margin = 0) {
  if (range.Expr == COFF::RelocExpr::PCEnd)
    p += COFF::getRelocFieldSize(range.Field) + range.K;
  return AbsoluteDifference(s, p) + margin <
         uint64_t(1) << (COFF::getBranchReach(range.Field) - 1);
}

// Whether a branch of the given range is a narrow ARM64 one: a conditional
// branch, a test and branch or a literal load.
static bool isNarrow(const COFF::RelocRow &range) {
  return range.Field == COFF::RelocField::Br19 ||
         range.Field == COFF::RelocField::Br14;
}

// Calls fn(i, range, target, p) for each relocation i of sc, of the table
// rels, that a layout may leave out of its target's reach, p being the
// address the layout gives it. No two addresses of the image, nor an address
// and the estimate of another, are bound bytes apart, so a branch to the
// image that reaches that far is left out. So is a narrow branch to its own
// chunk in resizable code, which keeps its size where the branch misses
// (fixMisfits), unless the scan took it past jumps, and a branch to absolute
// zero: the write reports it, or in a fork object makes it go to the next
// instruction, and no thunk reaches it either.
template <typename Fn>
static void forEachBranch(COFFLinkerContext &ctx, const SectionChunk &sc,
                          ScannedSection *ss, ArrayRef<coff_relocation> rels,
                          const uint64_t &bound, Fn fn) {
  MachineTypes m = sc.getMachine();
  bool arm64 = isAnyArm64(m);
  bool resized = sc.resizable && ss && ss->aux && ss->aux->resized;
  bool retargets = ss && !ctx.retargets.empty();
  for (size_t i = 0, e = rels.size(); i != e; ++i) {
    const coff_relocation &rel = rels[i];
    const COFF::RelocRow *range = getRange(m, ss, i, rel.Type);
    if (!range || isDeleted(ss, i))
      continue;
    auto *sym = dyn_cast_or_null<Defined>(ss ? ss->relocs[i].sym
                                             : sc.getRelocTarget(rel));
    if (!sym)
      continue;
    if (auto *a = dyn_cast<DefinedAbsolute>(sym);
        a ? arm64 && !a->getVA()
          : !(bound >> (COFF::getBranchReach(range->Field) - 1)))
      continue;
    if (auto *d = dyn_cast<DefinedRegular>(sym);
        d && sc.resizable && isNarrow(*range) && d->getChunk() == &sc &&
        !(retargets && ctx.retargets.contains(&ss->relocs[i])))
      continue;
    uint32_t off = rel.VirtualAddress;
    fn(i, *range, sym,
       sc.getRVA() + (resized ? getOutputOffset(sc, *ss, off) : off));
  }
}

// The ARM64 unwind codes in effect at a branch of sc at offset, r its scanned
// relocation if any, that does not call: those of a frame that covers it,
// which a thunk it reaches is inside too.
static StringRef getBranchCodes(const SectionChunk &sc, uint32_t offset,
                                const Relocation *r) {
  bool edge;
  std::optional<std::string> codes;
  if (sc.getArch() == Triple::aarch64 && !(r && r->expr == R_LOCAL_CALL) &&
      read32(sc, offset) >> 26 != 0x25)
    codes = getUnwindCodesAt(sc, offset, edge);
  return codes ? saver().save(*codes) : StringRef();
}

// Whether a narrow branch of sc at p that misses its target takes no thunk:
// one to its own chunk in resizable code, which keeps its size instead
// (fixMisfits), and one that a thunk after sc would not reach either.
static bool isNarrowMiss(const SectionChunk &sc, bool own, uint64_t p,
                         const COFF::RelocRow &range) {
  return own ? sc.resizable : !reaches(range, sc.getRVA() + sc.getSize(), p);
}

// The end of the image's last section.
uint64_t Writer::getImageSpan() {
  uint64_t end = 0;
  for (OutputSection *sec : ctx.outputSections)
    end = std::max(end, sec->getRVA() + sec->getVirtualSize());
  return end;
}

// Whether c ends in a deleted jump and falls into the chunk after it.
static bool fallsThrough(const Chunk *c) {
  auto *sc = dyn_cast<SectionChunk>(c);
  ScannedSection *s = sc && sc->resizable ? sc->getScanned() : nullptr;
  return s && s->aux && s->aux->fallsThrough;
}

// Sends r, a branch the scan took past jumps, back to the first jump.
static void untarget(COFFLinkerContext &ctx, Relocation *r) {
  auto it = ctx.retargets.find(r);
  r->sym = it->second;
  ctx.retargets.erase(it);
}

// Return the last thunk for the given target and unwind codes if a branch of
// the given range at p reaches it, or create a new one.
std::pair<Defined *, bool> Writer::getThunk(ThunkMap &lastThunks,
                                            Defined *target, StringRef codes,
                                            uint64_t p,
                                            const COFF::RelocRow &range,
                                            int margin, MachineTypes machine) {
  Defined *&lastThunk = lastThunks[{target->getRVA(), codes}];
  if (lastThunk && reaches(range, lastThunk->getRVA(), p, margin))
    return {lastThunk, false};
  Chunk *c;
  switch (getMachineArchType(machine)) {
  case Triple::thumb:
    c = make<RangeExtensionThunkARM>(ctx, target);
    break;
  case Triple::aarch64:
    c = make<RangeExtensionThunkARM64>(machine, target);
    if (!codes.empty())
      thunkUnwind->add(c, codes);
    break;
  default:
    llvm_unreachable("Unexpected architecture");
  }
  Defined *d = make<DefinedSynthetic>("range_extension_thunk", c);
  lastThunk = d;
  return {d, true};
}

// This checks all branches, and for any branch which isn't in range it adds a
// thunk after the section chunk that contains it. If the latest thunk for the
// specific target is in range, that is used instead of creating a new thunk.
// All range checks are done with the specified margin, to make sure that
// branches that originally are in range, but only barely, also get thunks - in
// case other added thunks makes the target go out of range.
//
// After adding thunks, we verify that all branches are in range (with no
// extra margin requirements). If this failed, we restart (throwing away the
// previously created thunks) and retry with a wider margin.
bool Writer::createThunks(OutputSection *os, int margin) {
  bool addressesChanged = false;
  ThunkMap lastThunks;
  DenseMap<std::pair<ObjFile *, Defined *>, uint32_t> thunkSymtabIndices;
  size_t thunksSize = 0;
  SmallVector<std::tuple<Relocation *, uint64_t, const COFF::RelocRow *,
                         const SectionChunk *, uint32_t>,
              0>
      late;
  // An estimate of P is off by thunksSize at most, and Thumb's P is the
  // instruction's end.
  uint64_t span = getImageSpan() + 4 + margin, bound = span;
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
    // The relocations of the object: an unscanned section's current ones may
    // name the thunks of a pass that was thrown away.
    ObjFile *file = sc->file;
    ArrayRef<coff_relocation> originalRelocs =
        file->getCOFFObj()->getRelocations(sc->header);
    if (originalRelocs.empty())
      continue;
    MachineTypes machine = sc->getMachine();
    ScannedSection *ss = sc->getScanned();
    // Where the section's thunks go, once it has one: after it, but not
    // between a chunk and the one it falls into. The estimate of their RVA is
    // offset by the size of the thunks added so far.
    size_t thunkInsertionSpot = 0;
    size_t thunkInsertionRVA = sc->getRVA() + sc->getSize() + thunksSize;
    SmallVector<std::pair<uint32_t, uint32_t>, 0> relocReplacements;
    forEachBranch(
        ctx, *sc, ss, originalRelocs, bound,
        [&](size_t j, const COFF::RelocRow &range, Defined *sym, uint64_t p) {
          // The estimate of the source address P + thunksSize should be pretty
          // accurate, but we don't know whether the target Symbol address
          // should be offset by thunksSize or not (or by some of it), giving us
          // some uncertainty once we have added one thunk.
          uint64_t s = sym->getRVA();
          if (reaches(range, s, p) && reaches(range, s, p + thunksSize, margin))
            return;

          // No thunk changes the distance to a target in the site's own chunk.
          // A narrow branch is judged by its distance until a layout leaves it
          // out of reach.
          auto *d = dyn_cast<DefinedRegular>(sym);
          bool own = d && d->getChunk() == sc;
          bool retargeted = ss && ctx.retargets.contains(&ss->relocs[j]);
          bool narrow = isNarrow(range);
          if (narrow && !retargeted && isNarrowMiss(*sc, own, p, range))
            return;
          if (own || (narrow && !narrowMisses.contains({sc, uint32_t(j)}))
                  ? reaches(range, s, p)
                  : reaches(range, s, p + thunksSize, margin))
            return;

          // A branch the scan took past jumps waits for the pass's thunks.
          uint32_t offset = originalRelocs[j].VirtualAddress;
          if (retargeted) {
            late.push_back(
                {&ss->relocs[j], p + thunksSize, &range, sc, offset});
            return;
          }
          StringRef codes =
              thunkUnwind
                  ? getBranchCodes(*sc, offset, ss ? &ss->relocs[j] : nullptr)
                  : StringRef();

          // If the target isn't in range, hook it up to an existing or new
          // thunk.
          auto [thunk, wasNew] = getThunk(
              lastThunks, sym, codes, p + thunksSize, range, margin, machine);
          if (wasNew) {
            if (!thunkInsertionSpot) {
              thunkInsertionSpot = i + 1;
              while (thunkInsertionSpot != os->chunks.size() &&
                     fallsThrough(os->chunks[thunkInsertionSpot - 1]))
                ++thunkInsertionSpot;
            }
            Chunk *thunkChunk = thunk->getChunk();
            thunkChunk->setRVA(thunkInsertionRVA);
            os->chunks.insert(os->chunks.begin() + thunkInsertionSpot++,
                              thunkChunk);
            thunksSize += thunkChunk->getSize();
            thunkInsertionRVA += thunkChunk->getSize();
            bound = span + thunksSize;
            addressesChanged = true;
          }

          // A scanned relocation is redirected in place, and back where the
          // thunks are thrown away.
          if (ss) {
            thunkRedirects.emplace_back(&ss->relocs[j], ss->relocs[j].sym);
            ss->relocs[j].sym = thunk;
            return;
          }

          // To redirect the relocation, add a symbol to the parent object
          // file's symbol table, and replace the relocation symbol table index
          // with the new index.
          auto insertion = thunkSymtabIndices.insert({{file, thunk}, ~0U});
          uint32_t &thunkSymbolIndex = insertion.first->second;
          if (insertion.second)
            thunkSymbolIndex = file->addRangeThunkSymbol(thunk);
          relocReplacements.emplace_back(j, thunkSymbolIndex);
        });

    // A section this pass redirects nothing of takes the object's
    // relocations back.
    if (ss)
      continue;
    if (relocReplacements.empty()) {
      sc->setRelocs(originalRelocs);
      continue;
    }

    // Get a writable copy of this section's relocations so they can be
    // modified. If the relocations point into the object file, allocate new
    // memory. Otherwise, this must be previously allocated memory that can be
    // modified in place.
    ArrayRef<coff_relocation> curRelocs = sc->getRelocs();
    MutableArrayRef<coff_relocation> newRelocs;
    if (originalRelocs.data() == curRelocs.data()) {
      newRelocs = MutableArrayRef(
          bAlloc().Allocate<coff_relocation>(originalRelocs.size()),
          originalRelocs.size());
    } else {
      newRelocs = MutableArrayRef(
          const_cast<coff_relocation *>(curRelocs.data()), curRelocs.size());
    }

    // Copy each relocation, but replace the symbol table indices which need
    // thunks.
    llvm::copy(originalRelocs, newRelocs.begin());
    for (auto [j, index] : relocReplacements)
      newRelocs[j].SymbolTableIndex = index;
    sc->setRelocs(newRelocs);
  }
  // Then each takes a thunk of its target that it reaches, and otherwise goes
  // back to the first jump, which reaches the target and costs no thunk. A
  // pass that adds no thunk moves nothing.
  int m = thunksSize ? margin : 0;
  for (auto [r, p, range, sc, offset] : late) {
    auto *to = cast<Defined>(r->sym);
    Defined *thunk =
        lastThunks.empty()
            ? nullptr
            : lastThunks.lookup(
                  {to->getRVA(),
                   thunkUnwind ? getBranchCodes(*sc, offset, r) : StringRef()});
    if (thunk && reaches(*range, thunk->getRVA(), p, m)) {
      thunkRedirects.emplace_back(r, to);
      r->sym = thunk;
    } else if (!reaches(*range, to->getRVA(), p, m)) {
      untarget(ctx, r);
    }
  }
  return addressesChanged || !late.empty();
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

// Verify that all branches are in range, with no extra margin requirements.
// Each narrow branch out of reach is noted; one that no thunk after its
// section reaches is an error, and one to its own chunk in resizable code is
// its fit check's. Where no other branch misses, a branch the scan took past
// jumps that misses its target goes back to the first jump, which moves
// nothing.
bool Writer::verifyRanges() {
  bool ok = true;
  // Thumb's P is the instruction's end.
  uint64_t bound = getImageSpan() + 4;
  SmallVector<std::tuple<Relocation *, const COFF::RelocRow *, uint64_t>, 0>
      late;
  for (OutputSection *os : ctx.outputSections) {
    for (Chunk *c : os->chunks) {
      SectionChunk *sc = dyn_cast<SectionChunk>(c);
      if (!sc) {
        ok &= cast<NonSectionChunk>(c)->verifyRanges();
        continue;
      }
      ArrayRef<coff_relocation> relocs = sc->getRelocs();
      if (relocs.empty())
        continue;
      ScannedSection *ss = sc->getScanned();
      forEachBranch(
          ctx, *sc, ss, relocs, bound,
          [&](size_t i, const COFF::RelocRow &range, Defined *sym, uint64_t p) {
            if (reaches(range, sym->getRVA(), p))
              return;
            if (ss && ctx.retargets.contains(&ss->relocs[i])) {
              late.push_back({&ss->relocs[i], &range, p});
              return;
            }
            if (isNarrow(range)) {
              auto *d = dyn_cast<DefinedRegular>(sym);
              bool own = d && d->getChunk() == sc;
              bool first = narrowMisses.insert({sc, uint32_t(i)}).second;
              if (isNarrowMiss(*sc, own, p, range)) {
                if (first && !own)
                  errAt(*sc, relocs[i].VirtualAddress)
                      << "a branch to " << toString(ctx, *sym)
                      << " is out of range, and so is a range extension thunk "
                         "after the section";
                return;
              }
            }
            ok = false;
          });
    }
  }
  if (!ok)
    return false;
  for (auto [r, range, p] : late) {
    untarget(ctx, r);
    if (auto *d = dyn_cast_or_null<Defined>(r->sym))
      ok &= reaches(*range, d->getRVA(), p);
  }
  return ok;
}

// Assign addresses and add thunks if necessary.
void Writer::finalizeAddresses() {
  // Base relocations follow from the final layout alone. Where relaxation may
  // assign addresses again, .reloc is built once they are final, provided
  // that nothing the image loads lies after it, whose address would follow
  // its size.
  auto after = llvm::find(ctx.outputSections, relocSec);
  deferBaserels =
      ctx.hasForkObject &&
      std::all_of(after, ctx.outputSections.end(), [](OutputSection *sec) {
        return sec->header.Characteristics & IMAGE_SCN_MEM_DISCARDABLE;
      });
  llvm::scope_exit build([&] {
    if (std::exchange(deferBaserels, false))
      assignAddresses();
  });
  assignAddresses();
  // The loader reads an exported address inside the export directory as a
  // forwarder string. Nothing is defined inside LLD's directory, but an export
  // can end where it starts: a gap goes between them.
  bool gap = false;
  ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
    Chunk *dir = symtab.edataStart;
    if (!dir || isa<SectionChunk>(dir) ||
        llvm::none_of(symtab.exports, [&](const Export &e) {
          return !e.forwardChunk &&
                 cast<Defined>(e.sym)->getRVA() == dir->getRVA();
        }))
      return;
    for (OutputSection *sec : ctx.outputSections) {
      auto it = llvm::find(sec->chunks, dir);
      if (it != sec->chunks.end())
        sec->chunks.insert(it, make<EmptyChunk>(dir->getAlignment()));
    }
    gap = true;
  });
  if (gap)
    assignAddresses();

  // Relaxation and range thunks run in one loop. Relaxation starts every
  // section at its smallest, and each pass lengthens the jumps and unfolds the
  // ARM64 address pairs whose targets the layout left out of reach; none
  // shortens or folds again, so the passes end.
  bool relax = initRelax(ctx);
  bool thunks = ctx.config.machine == ARMNT || isAnyArm64(ctx.config.machine);
  if (!relax && !thunks)
    return;
  if (relax)
    assignAddresses();

  size_t origNumChunks = 0;
  for (OutputSection *sec : ctx.outputSections) {
    sec->origChunks = sec->chunks;
    origNumChunks += sec->chunks.size();
  }

  int pass = 0;
  int margin = 1024 * 100;
  // Once the layout has settled, every span has its value and the unwind
  // records of two functions may be equal. Folding them moves what follows
  // them. Where that changes a choice the passes made, a folded record may no
  // longer describe its function, so the records are unfolded, for good, and
  // the passes go on.
  bool merged = false, refolded = false;
  UnwindFolds folds;
  std::vector<std::vector<Chunk *>> unfolded;
  auto unfold = [&] {
    if (unfolded.empty())
      return false;
    for (auto [c, repl] : folds) {
      c->repl = repl;
      c->live = c == repl;
    }
    for (size_t i = 0, e = unfolded.size(); i != e; ++i) {
      origNumChunks +=
          unfolded[i].size() - ctx.outputSections[i]->chunks.size();
      ctx.outputSections[i]->chunks = std::move(unfolded[i]);
    }
    unfolded.clear();
    Log(ctx) << "unfolded the unwind records";
    assignAddresses();
    return true;
  };
  while (true) {
    if (relax && relaxOnce(ctx)) {
      if (!unfold())
        assignAddresses();
      continue;
    }

    // First check whether we need thunks at all, or if the previous pass of
    // adding them turned out ok.
    bool rangesOk = true;
    if (thunks) {
      llvm::TimeTraceScope timeScope3("Verify ranges");
      rangesOk = verifyRanges();
    }
    if (rangesOk) {
      if (fixMisfits(ctx)) {
        if (!unfold())
          assignAddresses();
        continue;
      }
      // An ARM64 fold that an earlier layout unfolded may reach in this one,
      // where code grew towards data that did not move: once, it folds again.
      if (relax && !std::exchange(refolded, true) && relaxOnce(ctx, true)) {
        assignAddresses();
        continue;
      }
      if (relax && !merged) {
        merged = true;
        folds = mergeUnwindRecords(ctx);
        if (!folds.empty()) {
          size_t removed = 0;
          for (OutputSection *sec : ctx.outputSections) {
            unfolded.push_back(sec->chunks);
            llvm::erase_if(sec->chunks, [](Chunk *c) {
              auto *sc = dyn_cast<SectionChunk>(c);
              return sc && !sc->live;
            });
            removed += unfolded.back().size() - sec->chunks.size();
          }
          origNumChunks -= removed;
          Log(ctx) << "folded " << removed << " unwind records";
          assignAddresses();
          continue;
        }
      }
      if (pass > 0) {
        size_t numChunks = 0;
        for (OutputSection *sec : ctx.outputSections)
          numChunks += sec->chunks.size();
        Log(ctx) << "Added " << (numChunks - origNumChunks) << " thunks with "
                 << "margin " << margin << " in " << pass << " passes";
      }
      return;
    }

    llvm::TimeTraceScope timeScope2("Add thunks pass");
    if (unfold())
      continue;
    if (pass >= 10)
      Fatal(ctx) << "adding thunks hasn't converged after " << pass
                 << " passes";

    if (pass > 0) {
      // If the previous pass didn't work out, reset everything back to the
      // original conditions before retrying with a wider margin. This should
      // ideally never happen under real circumstances.
      for (OutputSection *sec : ctx.outputSections)
        sec->chunks = sec->origChunks;
      for (auto [r, sym] : thunkRedirects)
        r->sym = sym;
      thunkRedirects.clear();
      if (thunkUnwind)
        thunkUnwind->clear();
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
    // If the verification above thought we needed thunks, we should have
    // added some.
    assert(addressesChanged);
    (void)addressesChanged;

    // Recalculate the layout for the whole image (and verify the ranges at
    // the start of the next round).
    assignAddresses();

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

    selectDelayBoundImports(ctx);
    scanRelocations(ctx);
    calculateStubDependentSizes();
    if (ctx.config.machine == ARM64X)
      ctx.dynamicRelocs = make<DynamicRelocsChunk>();
    createImportTables();
    createSections();
    appendImportThunks();
    if (!ctx.fill.empty())
      createFill(ctx, rdataSec, sealedSec);
    createFunctionOverrides();
    // Import thunks and function-override stubs must be added before the
    // Control Flow Guard tables are added.
    createMiscChunks();
    createExportTable();
    mergeSections();
    // The offer table goes last, after what /merge moved into .rdata.
    if (OfferTableChunk *t = ctx.symtab.offerTable) {
      t->finalizeContents(ctx);
      rdataSec->addChunk(t);
    }
    findFillRanges();
    sortECChunks();
    appendECImportTables();
    placeImportSlotSections();
    createDynamicRelocs();
    removeUnusedSections();
    layoutSections();
    finalizeAddresses();
    countRVATableEntries();
    removeEmptySections();
    assignOutputSectionIndices();
    placeStartStopSymbols();
    setSectionPermissions();
    checkImportSlots();
    delayIdata.checkWords();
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
    checkFunctionOverrides();
    prepareLoadConfig();
    sortExceptionTables();
    createFixups();

    // Fix up the alignment in the TLS Directory's characteristic field,
    // if a specific alignment value is needed
    if (tlsAlignment)
      ctx.forEachSymtab([&](SymbolTable &symtab) { fixTlsAlignment(symtab); });
  }

  if (!ctx.config.pdbPath.empty() && ctx.config.debug) {
    assert(buildId);
    createPDB(ctx, sectionTable,
              {reinterpret_cast<const uint8_t *>(fixups.data()),
               fixups.size() * sizeof(Fixup)},
              buildId->buildId);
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

// For /order and the call graph's order.
void Writer::sortBySectionOrder(std::vector<Chunk *> &chunks) {
  auto getPriority = [&](const Chunk *c) {
    if (auto *sec = dyn_cast<SectionChunk>(c)) {
      if (int priority = callGraphOrder.lookup(sec))
        return priority;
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

  if (PartialSection *importAddresses = findPartialSection(".idata$5", rdata)) {
    if (!importAddresses->chunks.empty())
      iatStart = importAddresses->chunks.front();
    for (Chunk *c : importAddresses->chunks)
      iatSize += c->getSize();
    if (!slotRdata.empty())
      iatEnd = slotRdata.back();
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

// The template's groups in partial-section order, each aligned. An image of
// more than a block is wide; the runtime states its place, and a direct
// executable has the room of its block past the wide area where its
// thread-locals fit it, else its slot of the first plane.
void lld::coff::setTlsForm(COFFLinkerContext &ctx) {
  std::vector<std::pair<StringRef, SectionChunk *>> groups;
  for (Chunk *c : ctx.driver.getChunks())
    if (auto *sc = dyn_cast<SectionChunk>(c);
        sc && sc->live && sc->file->tlsModel &&
        sc->getSectionName().split('$').first == ".tls")
      groups.push_back({sc->getSectionName(), sc});
  llvm::stable_sort(groups, llvm::less_first());
  for (auto [name, sc] : groups)
    ctx.tlsSize = alignTo(ctx.tlsSize, sc->getAlignment()) + sc->getSize();
  ctx.tlsWide = ctx.tlsSize > TP_BLOCK;
  Symbol *place = ctx.symtab.find(COFF::TP::Place);
  if (isa_and_nonnull<Defined>(place) && ctx.tlsRuntime().empty())
    Err(ctx) << COFF::TP::Place << " is defined in an image where no "
             << "object states the owned thread-local model, which has no "
                "place";
  if (auto *d = dyn_cast_or_null<DefinedAbsolute>(place)) {
    ctx.tlsPlace = d->getVA();
    if (ctx.tlsWide)
      Err(ctx) << COFF::TP::Place << ": the runtime's thread-locals "
               << "exceed " << TP_BLOCK << " bytes; it has " << ctx.tlsSize;
  } else if (!ctx.config.dll && !groups.empty() && !ctx.tlsWide) {
    ctx.tlsPlace =
        ctx.tlsSize <= TP_BLOCK - TP_EXE_PLACE ? TP_EXE_PLACE : TP_PLANE;
  }
}

void Writer::sortSections() {
  // The section that follows each one a jump chains.
  DenseMap<const Chunk *, const Chunk *> chainNext;
  // The profile is read only where a sort is chosen, and jumps join chains
  // without one, though not under /order.
  if (!ctx.config.callGraphProfile.empty() ||
      (ctx.hasForkObject && ctx.config.order.empty()))
    callGraphOrder = computeCallGraphProfileOrder(ctx, chainNext);
  if (!callGraphOrder.empty() || !ctx.config.order.empty())
    for (auto it : partialSections)
      sortBySectionOrder(it.second->chunks);

  // A chain is laid out in a row where its first section is. Its sections
  // have one name, so they are all in one group.
  DenseSet<const Chunk *> follows;
  for (auto [c, next] : chainNext)
    follows.insert(next);
  for (auto it : partialSections) {
    std::vector<Chunk *> &chunks = it.second->chunks;
    if (llvm::none_of(chunks, [&](Chunk *c) { return follows.contains(c); }))
      continue;
    std::vector<Chunk *> row;
    row.reserve(chunks.size());
    for (const Chunk *c : chunks)
      if (!follows.contains(c))
        for (; c; c = chainNext.lookup(c))
          row.push_back(const_cast<Chunk *>(c));
    chunks = std::move(row);
  }
}

// The size of the import address table directory: the tables, and the
// read-only in-place slots laid out with them.
uint64_t Writer::getIatSize() const {
  return iatEnd ? iatEnd->getRVA() + iatEnd->getSize() - iatStart->getRVA()
                : iatSize;
}

namespace {
// A section that holds words of runs: its words, its name less any suffix that
// the output strips, its output section's name and its characteristics.
struct RunSection {
  SectionChunk *sc;
  ArrayRef<ImportSlot> own;
  StringRef name, outName;
  uint32_t chars;
};
} // namespace

// The sections that the words of slots lie in, but those /streams names.
static SmallVector<RunSection, 0> getRunSections(COFFLinkerContext &ctx,
                                                 ArrayRef<ImportSlot> slots) {
  SmallVector<RunSection, 0> v;
  while (!slots.empty()) {
    SectionChunk *sc = slots[0].chunk;
    ArrayRef<ImportSlot> own =
        slots.take_while([&](const ImportSlot &s) { return s.chunk == sc; });
    slots = slots.drop_front(own.size());
    StringRef name = sc->getSectionName();
    if (ctx.config.sectionStreams.contains(name))
      continue;
    if (shouldStripSectionSuffix(sc, name, ctx.config.mingw))
      name = name.split('$').first;
    v.push_back({sc, own, name, getOutputSectionName(name, ctx.config.mingw),
                 sc->getOutputCharacteristics()});
  }
  return v;
}

// Decides where the sections that hold in-place import slots are laid out,
// and forms the runs: slots of one DLL a word apart, each run the address
// table of an import descriptor. The loader makes only the import address
// table directory writable while it binds, so a read-only slot lies inside
// it: a section of .rdata follows the tables, and any other read-only section
// keeps its place in a section that placeImportSlotSections lays out beside
// them. A writable section of .data goes to its end. The sections laid out
// together are in the order of their first slots' DLLs, so that those holding
// one pointer each form one run a DLL.
void Writer::placeImportSlots() {
  if (ctx.importSlots.empty())
    return;
  const uint32_t data = IMAGE_SCN_CNT_INITIALIZED_DATA;
  const uint32_t r = IMAGE_SCN_MEM_READ;
  const uint32_t w = IMAGE_SCN_MEM_WRITE;
  struct Section {
    int dll;
    ArrayRef<ImportSlot> slots;
    // Whether code can read a pointer here: the section stays read-only and
    // in place for all the link knows.
    bool readable;
  };
  std::vector<Section> inPlace, writable, readOnly;
  for (const RunSection &rs : getRunSections(ctx, ctx.importSlots)) {
    SectionChunk *sc = rs.sc;
    ArrayRef<ImportSlot> own = rs.own;
    StringRef name = rs.name, outName = rs.outName;
    uint32_t chars = rs.chars;
    DefinedImportData *imp = own[0].sym;
    // The image's thread-local template is read-only.
    bool ro = !(chars & w) || outName == ".CRT" || outName == ".tls";
    auto report = [&] {
      COFFSyncStream err = Err(ctx);
      err << sc->file << ": " << sc->getSectionName()
          << " holds the address of " << imp->getName().substr(strlen("__imp_"))
          << ", imported from " << imp->getDLLName() << ", at offset 0x"
          << Twine::utohexstr(own[0].offset);
      return err;
    };
    if (outName == ".tls" && !sc->file->tlsModel) {
      report() << ", in the loader's thread-local template, which threads "
                  "copy before the image's fill runs";
      continue;
    }
    // Unwind data keeps its place among the image's tables.
    if (ro && outName == ".xdata") {
      report() << ", but is read-only and cannot be laid out with the import "
                  "address table; refer to "
               << imp->getName() << " there";
      continue;
    }
    Section s = {ctx.config.dllOrder.at(imp->getDLLName().lower()), own,
                 ro && sc->getAlignment() >= 8 &&
                     !ctx.config.merge.count(outName) &&
                     !ctx.config.section.count(outName)};
    // A section that leaves for .sealed keeps its place there, and the
    // directory covers it as it does any section that keeps its place.
    bool sealed = sealedChunks.contains(sc);
    if (ro && name == ".rdata" && chars == (data | r) && !sealed) {
      readOnly.push_back(s);
    } else if (!ro && name == ".data" && chars == (data | r | w)) {
      writable.push_back(s);
    } else {
      inPlace.push_back(s);
      if (ro) {
        slotSections.insert(sc);
        slotRdataGroups |= outName == ".rdata" && !sealed;
      }
    }
  }

  std::vector<ImportSlot> ordered;
  ordered.reserve(ctx.importSlots.size());
  for (std::vector<Section> *sections : {&inPlace, &writable, &readOnly}) {
    bool together = sections != &inPlace;
    if (together)
      llvm::stable_sort(*sections, [](const Section &a, const Section &b) {
        return a.dll < b.dll;
      });
    const ImportSlot *prev = nullptr;
    for (const Section &sec : *sections) {
      if (together)
        (sections == &writable ? slotData : slotRdata)
            .push_back(sec.slots[0].chunk);
      else
        prev = nullptr;
      for (ImportSlot s : sec.slots) {
        // A run goes on into the next section where that follows the last
        // word of this one with no padding.
        s.startsRun = !continuesRun(prev, s, /*across=*/true);
        ordered.push_back(s);
        prev = &ordered.back();
        // An import that a slot holds needs no entry in an import address
        // table where every use of its pointer reads all of it: its pointer
        // is then the first slot that code can read, or any slot where
        // nothing reads it, but never a slot of .sealed.
        ImportFile *file = s.sym->file;
        if (!file->slotOnly && !(file->uses & ImportFile::Keep) &&
            !sealedChunks.contains(s.chunk) &&
            (!(file->uses & ImportFile::Read) ||
             (sec.readable && s.offset % 8 == 0))) {
          file->location = s.chunk;
          file->offset = s.offset;
          file->slotOnly = true;
        }
      }
    }
  }
  ctx.importSlots = std::move(ordered);
}

// Sorts the words that hold the address of a delay-loaded function which is
// its DLL's own by who binds them. The loader binds a word of read-only data
// in place, opening the pages of its run, so the sections of .rdata that
// hold one leave their place for pages of their own, in the order of their
// first words' DLLs, as the sections of in-place slots are; any other
// read-only section keeps its place, with a zero word after it where it
// holds none after its last run. The runtime exchanges a word of writable
// data, atomically, so only one that is aligned. A word of thread-local
// data, which each thread copies, keeps its thunk, and so do those of a
// section that ends with a run and holds an in-place import slot, which
// decides what follows it.
void Writer::placeDelayWords() {
  if (ctx.delayWords.empty())
    return;
  SmallPtrSet<SectionChunk *, 8> slotted;
  for (const ImportSlot &s : ctx.importSlots)
    slotted.insert(s.chunk);
  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  struct Section {
    int dll;
    ArrayRef<ImportSlot> slots;
  };
  std::vector<Section> gathered;
  std::vector<ImportSlot> readOnly, inPlace, writable;
  for (const RunSection &rs : getRunSections(ctx, ctx.delayWords)) {
    SectionChunk *sc = rs.sc;
    ArrayRef<ImportSlot> own = rs.own;
    StringRef name = rs.name, outName = rs.outName;
    uint32_t chars = rs.chars;
    if (outName == ".tls")
      continue;
    if ((chars & IMAGE_SCN_MEM_WRITE) && outName != ".CRT")
      llvm::copy_if(own, std::back_inserter(writable),
                    [&](const ImportSlot &s) {
                      return sc->getAlignment() >= 8 && s.offset % 8 == 0;
                    });
    else if (!slotted.contains(sc) && !sealedChunks.contains(sc) &&
             name == ".rdata" && chars == rdata)
      gathered.push_back(
          {ctx.config.dllOrder.at(own[0].sym->getDLLName().lower()), own});
    else if (!slotted.contains(sc) ||
             !DelayLoadContents::endsSection(own.back()))
      llvm::append_range(inPlace, own);
    else
      Warn(ctx) << sc->file << ": the address of "
                << own[0].sym->getName().substr(strlen("__imp_"))
                << ", delay-loaded from " << own[0].sym->getDLLName()
                << ", at offset 0x" << Twine::utohexstr(own[0].offset) << " of "
                << sc->getSectionName()
                << " stays its thunk's: the section holds an import that the "
                   "loader binds in place, and no zero word after its last "
                   "address of a delay-loaded function";
  }
  llvm::stable_sort(gathered, [](const Section &a, const Section &b) {
    return a.dll < b.dll;
  });
  for (const Section &s : gathered)
    llvm::append_range(readOnly, s.slots);
  size_t count = readOnly.size();
  llvm::append_range(readOnly, inPlace);
  delayIdata.placeWords(std::move(readOnly), count, std::move(writable));
}

// Decides where the words that the image's fill writes are laid out. The fill
// opens read-only memory around its stores, so a section of .rdata that holds
// such a word leaves for .sealed, which holds nothing but what the fill
// writes: the sealed values, in the order of the fill's list, the pointers of
// the imports that it binds, and then those sections. Any other section keeps
// its place.
void Writer::placeFillWords() {
  // A section that /coffsecttopdbstrm moves into the PDB is not in the image.
  llvm::erase_if(ctx.fill.words, [&](const FillWord &w) {
    auto *sc = dyn_cast_or_null<SectionChunk>(w.chunk);
    return sc && ctx.config.sectionStreams.contains(sc->getSectionName());
  });
  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  for (FillWord &w : ctx.fill.words) {
    // A word of an overridable default is where the loader binds it, or the
    // image's own pointer, which goes in .sealed; a name word is in its
    // object.
    if (w.kind == FillWord::Cell && !isa_and_nonnull<SectionChunk>(w.chunk)) {
      if (isa_and_nonnull<DefinedLocalImport>(w.source)) {
        w.chunk = w.source->getChunk();
        createPartialSection(".sealed", rdata)->chunks.push_back(w.chunk);
      }
      continue;
    }
    // The place word's key is a word of the place word's chunk.
    auto *sc = dyn_cast<SectionChunk>(w.chunk);
    if (!sc) {
      if (!w.offset)
        createPartialSection(".sealed", rdata)->chunks.push_back(w.chunk);
      continue;
    }
    StringRef name = sc->getSectionName();
    if (shouldStripSectionSuffix(sc, name, ctx.config.mingw))
      name = name.split('$').first;
    if (name == ".rdata" && sc->getOutputCharacteristics() == rdata)
      sealedChunks.insert(sc);
  }
}

// Lists the read-only sections other than .sealed that hold a word the fill
// writes, each of which it opens around its stores, once /merge has decided
// them; a section has the permissions that /section gives it. The fill gives
// whole pages a protection, which only a section that begins on a page of
// its own, holds no code and is not left writable stands. An image in which
// it writes read-only memory has .sealed, which begins with the word that
// the fill sets once it has written.
void Writer::findFillRanges() {
  if (ctx.fill.empty())
    return;
  auto getPermissions = [&](OutputSection *sec) {
    auto i = ctx.config.section.find(sec->name);
    return i == ctx.config.section.end() ? sec->header.Characteristics
                                         : i->second;
  };
  DenseMap<Chunk *, const FillWord *> words;
  bool tables = false;
  for (FillWord &w : ctx.fill.words) {
    // An import's entry that holds the address of an overridable default is
    // in .rdata, where the address tables go once the fill's sections are
    // known.
    if (auto *imp = dyn_cast_or_null<DefinedImportData>(w.source);
        imp && w.kind == FillWord::Cell && !w.chunk) {
      w.chunk = imp->getChunk();
      w.offset = imp->file->offset;
      tables = true;
    }
    words.try_emplace(w.chunk, &w);
  }
  for (OutputSection *sec : ctx.outputSections) {
    auto c =
        llvm::find_if(sec->chunks, [&](Chunk *c) { return words.contains(c); });
    uint32_t perms = getPermissions(sec);
    if (sec == sealedSec ||
        (c == sec->chunks.end() && !(sec == rdataSec && tables)) ||
        (perms & IMAGE_SCN_MEM_WRITE))
      continue;
    if (c != sec->chunks.end() && (perms & IMAGE_SCN_MEM_EXECUTE))
      reportFillWord(ctx, *words.find(*c)->second)
          << ", in the executable section " << sec->name
          << ", where the image cannot write it as it starts; keep its "
             "section apart from /merge and /section";
    ctx.fill.ranges.push_back(sec);
  }
  if (sealedSec->chunks.empty() && ctx.fill.ranges.empty())
    return;
  sealedSec->insertChunkAtStart(make<EmptyChunk>(8));
  if (getPermissions(sealedSec) & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE))
    Err(ctx) << "/section: .sealed is read-only data, which the image writes "
                "as it starts and no later";
  if (ctx.config.align < pageSize)
    Err(ctx) << "/align:" << ctx.config.align << ": the image writes "
             << "read-only data as it starts, a page at a time, so its "
             << "sections are aligned to " << pageSize << " bytes or more";
}

// Whether the import address tables start .rdata: where a section holds an
// in-place import slot, and in every image with an object for Windows Itanium
// or NT-POSIX, whose ARM64 code then reaches an import's pointer from the end
// of .text, by one literal load within its megabyte. ARM64EC places its own.
bool Writer::placesImportTablesFirst() const {
  return !slotSections.empty() ||
         (ctx.hasForkObject && !isArm64EC(ctx.config.machine));
}

// Lays out the import address tables at the start of .rdata, and the
// read-only sections that hold in-place import slots and keep their place so
// that the import address table directory covers them with nothing else
// between: .rdata's $ groups follow the tables where one holds a slot, and
// each other read-only output section that holds one comes just before
// .rdata.
void Writer::placeImportSlotSections() {
  if (!placesImportTablesFirst())
    return;
  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  std::vector<Chunk *> start;
  std::vector<PartialSection *> contribs;
  // .idata$5 sorts before .rdata$, so the tables come first.
  for (auto &[key, pSec] : partialSections) {
    if (key.characteristics != rdata ||
        (key.name != ".idata$5" &&
         !(slotRdataGroups && key.name.starts_with(".rdata$"))))
      continue;
    start.insert(start.end(), pSec->chunks.begin(), pSec->chunks.end());
    contribs.push_back(pSec);
  }
  rdataSec->chunks.insert(rdataSec->chunks.begin(), start.begin(), start.end());
  rdataSec->contribSections.insert(rdataSec->contribSections.begin(),
                                   contribs.begin(), contribs.end());
  if (!start.empty()) {
    if (!iatStart)
      iatStart = start.front();
    iatEnd = start.back();
    // The loader writes the security cookie as it maps the image, and the
    // tables' pages as it binds the imports, so the cookie's chunk goes on a
    // page of theirs, which one private copy then serves: just after them,
    // or before them where they end a page.
    if (auto *cookie = dyn_cast_or_null<DefinedRegular>(
            ctx.symtab.findUnderscore("__security_cookie")))
      if (auto it = llvm::find(rdataSec->chunks, cookie->getChunk());
          it != rdataSec->chunks.end()) {
        uint64_t size = 0;
        for (Chunk *c : start)
          size = alignTo(size, c->getAlignment()) + c->getSize();
        std::rotate(rdataSec->chunks.begin() + (size % 4096 ? start.size() : 0),
                    it, std::next(it));
      }
  }

  // A section merged into a writable one holds writable slots.
  std::vector<OutputSection *> before;
  for (OutputSection *sec : ctx.outputSections)
    if (sec != rdataSec &&
        !(sec->header.Characteristics & IMAGE_SCN_MEM_WRITE) &&
        llvm::any_of(sec->chunks,
                     [&](Chunk *c) { return slotSections.contains(c); }))
      before.push_back(sec);
  if (before.empty())
    return;
  llvm::erase_if(ctx.outputSections, [&](OutputSection *sec) {
    return llvm::is_contained(before, sec);
  });
  ctx.outputSections.insert(llvm::find(ctx.outputSections, rdataSec),
                            before.begin(), before.end());
  iatStart = before.front()->chunks.front();
  if (!iatEnd)
    iatEnd = before.back()->chunks.back();
}

// The loader makes the import address table directory writable while it
// binds and restores one protection over all of it, so an in-place import
// slot is outside code, a read-only one is inside the directory, and the
// pages of the directory have one protection. Merged sections and /section
// decide these only once the image is laid out.
void Writer::checkImportSlots() {
  if (ctx.importSlots.empty())
    return;
  const uint32_t perms =
      IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE;
  uint64_t begin = iatStart ? iatStart->getRVA() : 0;
  uint64_t end = iatStart ? begin + getIatSize() : 0;
  uint64_t last = 0;
  for (const ImportSlot &s : ctx.importSlots) {
    OutputSection *os = ctx.getOutputSection(s.chunk);
    uint32_t chars = os->header.Characteristics;
    uint64_t rva = s.chunk->getRVA() + s.offset;
    auto report = [&] {
      COFFSyncStream err = Err(ctx);
      err << s.chunk->file << ": the address of "
          << s.sym->getName().substr(strlen("__imp_")) << ", imported from "
          << s.sym->getDLLName() << ", at offset 0x"
          << Twine::utohexstr(s.offset) << " of " << s.chunk->getSectionName();
      return err;
    };
    if (chars & IMAGE_SCN_MEM_EXECUTE)
      report() << " is in the executable section " << os->name
               << ", where the loader cannot write it";
    else if (!(chars & IMAGE_SCN_MEM_WRITE) && (rva < begin || rva + 8 > end)) {
      StringRef own =
          getOutputSectionName(s.chunk->getSectionName(), ctx.config.mingw);
      COFFSyncStream err = report();
      err << " is in the read-only section " << os->name;
      if (own != os->name)
        err << ", where /merge:" << own << "=" << os->name << " put it,";
      err << " outside the import address table, where the loader cannot "
             "write it; keep its section apart from /merge and /section, or "
             "make it writable";
    }
    if (!s.startsRun && rva != last + 8)
      report() << " does not follow the word before it in its run";
    last = rva;
  }
  // Code reads a pointer that left the tables from a slot, which the program
  // must not be able to write.
  for (ImportFile *file : ctx.importFileInstances) {
    if (!file->slotOnly || !(file->uses & ImportFile::Read))
      continue;
    OutputSection *os = ctx.getOutputSection(file->location);
    if ((os->header.Characteristics & IMAGE_SCN_MEM_WRITE) ||
        file->impSym->getRVA() % 8)
      Err(ctx) << "code reads the address of " << file->externalName
               << ", imported from " << file->dllName
               << ", from an in-place import slot in section " << os->name
               << ", which is writable or misaligned; keep the slot's "
                  "section apart from /merge and /section";
  }
  OutputSection *first = iatStart ? ctx.getOutputSection(iatStart) : nullptr;
  for (OutputSection *os : ctx.outputSections)
    if (first && os->getRVA() < alignTo(end, pageSize) &&
        os->getRVA() + os->getVirtualSize() > alignDown(begin, pageSize) &&
        ((os->header.Characteristics ^ first->header.Characteristics) & perms))
      Err(ctx) << "section " << os->name
               << " shares the pages of the import address table, which "
                  "holds in-place import slots, with section "
               << first->name << " but not its protection";
}

void Writer::calculateStubDependentSizes() {
  // An override table follows the DOS header: eight slots, its header and
  // the slots from the ninth on. The DOS program follows it at a paragraph,
  // where the DOS header's size says it is.
  if (OverrideAnchorChunk *anchor = ctx.symtab.overrideAnchor)
    dosHeaderSize = alignTo(anchor->getSlotOffset(anchor->count), 16);
  if (ctx.config.dosStub)
    dosStubSize = alignTo(ctx.config.dosStub->getBufferSize(), 8);
  else
    dosStubSize = dosHeaderSize + sizeof(dosProgram);

  coffHeaderOffset = dosStubSize + sizeof(PEMagic);
  peHeaderOffset = coffHeaderOffset + sizeof(coff_file_header);
  dataDirOffset64 = peHeaderOffset + sizeof(pe32plus_header);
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
  // Whether an object states the owned model, so the image has a template.
  bool ownedTls = !ctx.tlsRuntime().empty();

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
  sealedSec = createSection(".sealed", data | r);
  buildidSec = createSection(".buildid", data | r);
  cvinfoSec = createSection(".cvinfo", data | r);
  dataSec = createSection(".data", data | r | w);
  pdataSec = createSection(".pdata", data | r);
  idataSec = createSection(".idata", data | r);
  edataSec = createSection(".edata", data | r);
  ovraSec = createSection(OverrideAnchorSection, data | r);
  // A .didat that holds the IAT stays writable: the delay-load helper fails
  // otherwise.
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
    StringRef name = c->getSectionName();
    // /coffsecttopdbstrm moves the section into the PDB, if there is one.
    if (sc && ctx.config.sectionStreams.contains(name))
      continue;
    if (shouldStripSectionSuffix(sc, name, ctx.config.mingw))
      name = name.split('$').first;

    // The .tls groups of an object of the owned model are the image's
    // template, read-only, as the runtime copies it; a foreign object's are
    // the loader's, a read-only run of .rdata where the image has a template
    // of its own.
    uint32_t chars = c->getOutputCharacteristics();
    if (name.split('$').first == ".tls") {
      bool own = sc && sc->file->tlsModel;
      uint32_t &align = own ? tlsImageAlignment : tlsAlignment;
      align = std::max(align, c->getAlignment());
      if (own || ownedTls)
        chars = data | r;
      if (!own && ownedTls)
        name = saver().save(".rdata$" + name);
    }
    createPartialSection(name, chars)->chunks.push_back(c);
  }
  // The loader's template's bounds that the link defines are its first chunk
  // and its last group.
  for (int i = 0; i != 2; ++i)
    if (Chunk *c = ctx.tlsBounds[i]) {
      std::vector<Chunk *> &v =
          createPartialSection(ownedTls ? (i ? ".rdata$.tls$~" : ".rdata$.tls")
                                        : (i ? ".tls$~" : ".tls"),
                               data | r | (ownedTls ? 0 : w))
              ->chunks;
      v.insert(i ? v.end() : v.begin(), c);
    }

  fixPartialSectionChars(".rsrc", data | r);
  fixPartialSectionChars(".edata", data | r);
  if (iatInDidat)
    fixPartialSectionChars(".didat", data | r | w);
  // Even in non MinGW cases, we might need to link against GNU import
  // libraries.
  bool hasIdata = fixGnuImportChunks();
  if (!idata.empty())
    hasIdata = true;

  placeFillWords();
  placeImportSlots();
  placeDelayWords();
  if (hasIdata)
    addSyntheticIdata();

  sortSections();

  // Sections are in their final order within each group, so the ones that
  // hold in-place import slots and are laid out together can leave theirs.
  auto move = [&](ArrayRef<Chunk *> chunks, StringRef from, StringRef to,
                  uint32_t chars) {
    if (chunks.empty())
      return;
    SmallPtrSet<Chunk *, 0> moved(llvm::from_range, chunks);
    PartialSection *source = findPartialSection(from, chars);
    llvm::erase_if(source->chunks, [&](Chunk *c) { return moved.contains(c); });
    if (!to.empty())
      llvm::append_range(createPartialSection(to, chars)->chunks, chunks);
    if (source->chunks.empty())
      partialSections.erase({from, chars});
  };
  move(sealedChunks.getArrayRef(), ".rdata", ".sealed", data | r);
  move(slotRdata, ".rdata", ".idata$5", data | r);
  move(slotData, ".data", ".data", data | r | w);
  // The sections that hold the loader's delay-load runs leave .rdata, and the
  // delay-load tables add them.
  move(delayIdata.getRunChunks(), ".rdata", "", data | r);
  // A delay-load run's zero word, and an ARM64 delay-load guard, follow
  // their section, the guards in their sites' order.
  auto placeAfter = [&](SectionChunk *sc, Chunk *c) {
    StringRef name = sc->getSectionName();
    if (shouldStripSectionSuffix(sc, name, ctx.config.mingw))
      name = name.split('$').first;
    if (PartialSection *sec =
            findPartialSection(name, sc->getOutputCharacteristics()))
      if (auto i = llvm::find(sec->chunks, sc); i != sec->chunks.end())
        sec->chunks.insert(i + 1, c);
  };
  for (auto [sc, pad] : delayIdata.getPlacedPads())
    placeAfter(sc, pad);
  for (Chunk *c : llvm::reverse(ctx.delayGuardsA64))
    placeAfter(static_cast<DelayGuardA64Chunk *>(c)->sc, c);
  // Where every import is held in slots there may be no address table.
  if (PartialSection *iat = findPartialSection(".idata$5", data | r);
      iat && iat->chunks.empty())
    partialSections.erase({".idata$5", data | r});

  if (hasIdata)
    locateImportTables();

  for (auto thunk : ctx.symtab.sameAddressThunks)
    wowthkSec->addChunk(thunk);

  // Then create an OutputSection for each section.
  // '$' and all following characters in input section names are
  // discarded when determining output section. So, .text$foo
  // contributes to .text, for example. See PE/COFF spec 3.2.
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

    // The image's template's .tls header states its alignment, as it states
    // its bounds; each template's bounds are its groups' first chunks and the
    // last chunk of the image's (COFFLinkerContext::tlsOffset).
    bool loader =
        ownedTls ? pSec->name.starts_with(".rdata$.tls") : name == ".tls";
    if (name == ".tls" && ownedTls)
      outChars |= (Log2_32(tlsImageAlignment) + 1) * IMAGE_SCN_ALIGN_1BYTES;
    if ((loader || name == ".tls") && !pSec->chunks.empty()) {
      Chunk **t = loader ? ctx.tlsLoader : ctx.tlsImage;
      if (!t[0])
        t[0] = pSec->chunks.front();
      t[1] = loader ? pSec->chunks.front() : pSec->chunks.back();
    }

    // ARM64EC has specific placement and alignment requirements for the IAT.
    // Delay adding its chunks until appendECImportTables.
    if (isArm64EC(ctx.config.machine) &&
        (pSec->name == ".idata$5" || pSec->name == ".idata$9"))
      continue;

    // placeImportSlotSections puts the import address tables, and with them
    // .rdata's $ groups, at the start of .rdata.
    if (placesImportTablesFirst() && outChars == (data | r) &&
        (pSec->name == ".idata$5" ||
         (slotRdataGroups && pSec->name.starts_with(".rdata$"))))
      continue;

    OutputSection *sec = createSection(name, outChars);
    for (Chunk *c : pSec->chunks)
      sec->addChunk(c);

    sec->addContributingPartialSection(pSec);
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

  // The anchor of the override table, alone in its section, by whose name
  // an image finds it, and the thunks of forwarding defaults.
  if (OverrideAnchorChunk *anchor = ctx.symtab.overrideAnchor)
    ovraSec->addChunk(anchor);
  for (OverrideThunk *t : ctx.symtab.overrideThunks)
    textSec->addChunk(t);

  // Create thunks for locally-dllimported symbols.
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    if (!symtab.localImportChunks.empty()) {
      for (Chunk *c : symtab.localImportChunks)
        rdataSec->addChunk(c);
    }
    for (Chunk *c : symtab.threadDataOffsets)
      rdataSec->addChunk(c);
  });

  // Write the records of thread-local variables that are still named, by
  // name, so that reordering the inputs moves none. One that nothing names
  // takes no room, unless code that reads the variable for itself comes to
  // keep its size and goes through the record again.
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    std::vector<TlsRecordChunk *> records;
    for (auto [var, r] : symtab.tlsRecords)
      if (r->live)
        records.push_back(r);
    llvm::sort(records, [](TlsRecordChunk *a, TlsRecordChunk *b) {
      return a->sym->getName() < b->sym->getName();
    });
    for (TlsRecordChunk *r : records) {
      r->setNamed(r->isNamed());
      rdataSec->addChunk(r);
    }
    // A place word that the fill does not write is a constant, but a wide
    // executable's, the first of .sealed, whose key its runtime writes.
    if (TlsPlaceChunk *p = symtab.placeWord; p && !p->registers) {
      if (!ctx.tlsWide || ctx.config.dll)
        rdataSec->addChunk(p);
      else if (sealedSec->insertChunkAtStart(p); ctx.fill.empty())
        sealedSec->insertChunkAtStart(make<EmptyChunk>(TP_PLACE_IN_SEALED));
    }
    llvm::erase_if(records, [](TlsRecordChunk *r) { return !r->named; });
    // A record holds the address of the image's place word, which only an
    // image of the owned model has.
    if (!records.empty() && !symtab.placeWord)
      Err(ctx) << "thread-local record " << toString(ctx, *records[0]->sym)
               << " is of an image whose objects state no thread-local model";
  });

  // The loader reads an image's TLS directory only on the path that binds
  // its imports, which it takes where the import address table or the import
  // directory is stated. An image with thread-local data and no import
  // states one word as its table, which names no import.
  if (!importTableStart &&
      isa_and_nonnull<Defined>(ctx.symtab.findUnderscore("_tls_used"))) {
    tlsGate = make<EmptyChunk>(config->wordsize);
    rdataSec->addChunk(tlsGate);
  }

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

  createECChunks();

  if (config->autoImport || ctx.hasForkObject)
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
    if (!file->live)
      continue;

    std::string dll = StringRef(file->dllName).lower();
    ctx.config.dllOrder.try_emplace(dll, ctx.config.dllOrder.size());

    if (file->impSym && !isa<DefinedImportData>(file->impSym))
      Fatal(ctx) << file->symtab.printSymbol(file->impSym) << " was replaced";
    DefinedImportData *impSym = cast_or_null<DefinedImportData>(file->impSym);
    // The fill writes the pointer of an import that it binds, a word of
    // .sealed that selectFill made.
    if (file->binding)
      continue;
    if (ctx.config.delayLoads.contains(
                   StringRef(file->dllName).lower())) {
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
    for (Chunk *c : delayIdata.getRunChunks())
      rdataSec->addChunk(c);
    ArrayRef<Chunk *> iat = delayIdata.getAddresses();
    if (iatInDidat) {
      // The loader reopens only the IAT's pages, so it comes first and input
      // .didat starts on a page of its own.
      if (!didatSec->chunks.empty())
        didatSec->chunks.front()->setAlignment(
            std::max(0x1000u, didatSec->chunks.front()->getAlignment()));
      didatSec->chunks.insert(didatSec->chunks.begin(), iat.begin(), iat.end());
    } else {
      OutputSection *iatSec =
          delayIatPlacement == DelayIatPlacement::Idata ? idataSec : dataSec;
      for (Chunk *c : iat)
        iatSec->addChunk(c);
    }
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
    sym.Type = ref.getType();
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
  if (!pdataSec->chunks.empty() && ctx.config.machine == ARM64) {
    thunkUnwind = make<ThunkUnwindChunk>(make<ThunkUnwindChunk>());
    rdataSec->addChunk(thunkUnwind->records);
    pdataSec->addChunk(thunkUnwind);
  }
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

  // A .didat that holds the IAT stays its own section. The image's template
  // is its one .tls range, which the section's header describes.
  bool ownedTls = !ctx.tlsRuntime().empty();
  for (auto &p : ctx.config.merge) {
    if (ownedTls && (p.first == ".tls" || p.second == ".tls"))
      Err(ctx) << "/merge: cannot merge '.tls' with any section: it is the "
               << "image's thread-local template";
    else if (!ctx.fill.empty() &&
             (p.first == ".sealed" || p.second == ".sealed"))
      Err(ctx) << "/merge: cannot merge '.sealed' with any section: it holds "
               << "what the image writes as it starts and nothing else";
    else if (p.first != ".bss" &&
             !(p.first == ".didat" &&
               delayIatPlacement == DelayIatPlacement::Didat))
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
    if (sec == relocSec && !deferBaserels) {
      sec->chunks.clear();
      addBaserels();
      if (ctx.dynamicRelocs) {
        // Windows reads no table at offset 0, so it follows an empty block
        // where there are no base relocations, as link.exe writes.
        if (sec->chunks.empty())
          sec->addChunk(make<BaserelChunk>(0, nullptr, nullptr));
        ctx.dynamicRelocs->finalize();
        relocSec->addChunk(ctx.dynamicRelocs);
      }
    }
    uint64_t rawSize = 0, virtualSize = 0;
    sec->header.VirtualAddress = rva;

    // If /FUNCTIONPADMIN is used, functions are padded in order to create a
    // hotpatchable image.
    // As in link.exe, /nofunctionpadsection acts only beside a /section.
    uint32_t padding =
        sec->isCodeSection() &&
                (config->section.empty() ||
                 !config->noFunctionPadSections.contains(sec->name))
            ? config->functionPadMin
            : 0;
    std::optional<chpe_range_type> prevECRange;

    for (Chunk *c : sec->chunks) {
      // Alignment EC code range baudaries.
      if (isArm64EC(ctx.config.machine) && sec->isCodeSection()) {
        std::optional<chpe_range_type> rangeType = c->getArm64ECRangeType();
        if (rangeType != prevECRange) {
          virtualSize = alignTo(virtualSize, 4096);
          prevECRange = rangeType;
        }
      }
      uint64_t prevEnd = virtualSize;
      if (padding && c->isHotPatchable())
        virtualSize += padding;
      // If chunk has EC entry thunk, reserve a space for an offset to the
      // thunk.
      if (c->getEntryThunk())
        virtualSize += sizeof(uint32_t);
      // What a chunk leaves out overlaps the end of the chunk before it, and
      // nothing reserved between the two.
      if (virtualSize == prevEnd)
        virtualSize -= std::min<uint64_t>(virtualSize, c->getLeftOut());
      virtualSize = alignTo(virtualSize, c->getAlignment());
      // A chunk barred from places within a line takes the next that it is
      // not barred from, which puts it and every chunk after it no later
      // than any other choice would.
      if (auto *sc = dyn_cast<SectionChunk>(c))
        for (int n = 0;
             n != 3 && sc->linePlacesBarred >> (virtualSize / 16 % 4) & 1; ++n)
          virtualSize += std::max(c->getAlignment(), 16u);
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

  assert(!ctx.tlsImage[0] || ctx.tlsImage[1]->getRVA() +
                                     ctx.tlsImage[1]->getSize() -
                                     ctx.tlsImage[0]->getRVA() ==
                                 ctx.tlsSize);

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
  // exit list. Every copy of the runtime's termination registries finds it
  // through the image base and this {tag, RVA} in the header's reserved words.
  if (auto *state = dyn_cast_or_null<DefinedRegular>(
          ctx.symtab.findUnderscore("__wincrt_exit_state"));
      state && state->isLive() && !config->dll) {
    write32le(buffer->getBufferStart() + 0x30, 0x7E1A5C03);
    write32le(buffer->getBufferStart() + 0x34, state->getRVA());
  }

  if (OverrideAnchorChunk *anchor = ctx.symtab.overrideAnchor)
    anchor->writeTable(buffer->getBufferStart());
  // Other images' fills find the offer table through this reserved word.
  if (OfferTableChunk *t = ctx.symtab.offerTable)
    write32le(buffer->getBufferStart() + OfferTableHeaderWord, t->getRVA());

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
    dir[IAT].Size = getIatSize();
  } else if (tlsGate) {
    dir[IAT].RelativeVirtualAddress = tlsGate->getRVA();
    dir[IAT].Size = tlsGate->getSize();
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

// Two symbols may have the same RVA, but an RVA set cannot contain
// duplicates. Therefore, the set is uniqued by Chunk and the symbol's offset
// into that Chunk.
static std::optional<ChunkAndOffset> getChunkAndOffset(Defined *s) {
  Chunk *c = s->getChunk();
  if (!c)
    return std::nullopt;
  if (auto *sc = dyn_cast<SectionChunk>(c))
    c = sc->repl; // Look through ICF replacement.
  return ChunkAndOffset{c, uint32_t(s->getRVA() - c->getRVA())};
}

// Add a symbol to an RVA set.
static void addSymbolToRVASet(SymbolRVASet &rvaSet, Defined *s) {
  if (std::optional<ChunkAndOffset> c = getChunkAndOffset(s))
    rvaSet.insert(*c);
}

// Unwind data only describes the functions it names.
static bool isPData(SectionChunk *sc) {
  return sc->getSectionName().split('$').first == ".pdata";
}

// Given a symbol, add it to the GFIDs table if it is a live, defined, function
// symbol in an executable section.
static void maybeAddAddressTakenFunction(SymbolRVASet &addressTakenSyms,
                                         Symbol *s) {
  if (!s)
    return;

  switch (s->kind()) {
  case Symbol::DefinedLocalImportKind:
    // A local import's pointer takes its target's address.
    maybeAddAddressTakenFunction(addressTakenSyms,
                                 cast<DefinedLocalImport>(s)->getTarget());
    break;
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
    // For EC export thunks, mark both the thunk itself and its target. A
    // function override's stub is the function.
    if (auto expChunk = dyn_cast_or_null<ECExportThunkChunk>(
            cast<Defined>(s)->getChunk())) {
      addSymbolToRVASet(addressTakenSyms, cast<Defined>(s));
      addSymbolToRVASet(addressTakenSyms, expChunk->target);
    } else if (FunctionOverrideThunk::get(s)) {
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
    // Thunks are always code, include them, unless every reference holds
    // the function's own address in an in-place slot.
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

// Visit all relocations from all section contributions of this object file and
// mark the relocation target as address-taken.
void Writer::markSymbolsWithRelocations(ObjFile *file,
                                        const SymbolRVASet &guardSlots,
                                        SymbolRVASet &usedSymbols,
                                        std::vector<Symbol *> &giatsSymbols) {
  for (Chunk *c : file->getChunks()) {
    // We only care about live section chunks. Common chunks and other chunks
    // don't generally contain relocations.
    SectionChunk *sc = dyn_cast<SectionChunk>(c);
    if (!sc || !sc->live ||
        !COFFObjectFile::isGuardCFAddressTakingSection(sc->getSectionName()))
      continue;

    for (const coff_relocation &reloc : sc->getRelocs()) {
      if (!file->getCOFFObj()->isGuardCFAddressTakingRelocation(reloc.Type) ||
          guardSlots.contains({sc, reloc.VirtualAddress}))
        continue;

      Symbol *ref = sc->getRelocTarget(reloc);
      if (auto *di = dyn_cast_or_null<DefinedImportData>(ref)) {
        if (di->file->hdr->getType() == IMPORT_CODE)
          giatsSymbols.push_back(di);
      } else if (!(ref && ref->addressImported && takesAddress(*sc, reloc))) {
        maybeAddAddressTakenFunction(usedSymbols, ref);
      }
    }
  }
}

// Returns the symbol the relocation at offset off in sc names and the addend
// its 32-bit field holds.
static std::pair<Symbol *, uint32_t> getTargetAt(SectionChunk *sc,
                                                 uint32_t off) {
  ArrayRef<coff_relocation> rels = sc->getRelocs();
  const coff_relocation *rel = llvm::find_if(
      rels, [=](const coff_relocation &r) { return r.VirtualAddress == off; });
  ArrayRef<uint8_t> data = sc->getContents();
  if (rel == rels.end() || off + 4 > data.size())
    return {nullptr, 0};
  return {sc->getRelocTarget(*rel), read32le(&data[off])};
}

// Adds the slots the load configuration's guard pointers name. The loader
// overwrites them, so what they hold takes no address.
template <typename T>
static void addGuardSlots(SymbolTable &symtab, SymbolRVASet &slots) {
  DefinedRegular *config = symtab.loadConfigSym;
  for (size_t field :
       {offsetof(T, GuardCFCheckFunction), offsetof(T, GuardCFCheckDispatch),
        offsetof(T, GuardXFGCheckFunctionPointer),
        offsetof(T, GuardXFGDispatchFunctionPointer),
        offsetof(T, GuardXFGTableDispatchFunctionPointer),
        offsetof(T, CastGuardOsDeterminedFailureMode)}) {
    if (!config ||
        symtab.loadConfigSize < field + sizeof(T::GuardCFCheckFunction))
      continue;
    auto [sym, addend] =
        getTargetAt(config->getChunk(), config->getValue() + field);
    if (auto *slot = dyn_cast_or_null<DefinedRegular>(sym))
      slots.insert({slot->getChunk(), slot->getValue() + addend});
  }
}

// Adds an object's EH continuation targets, which its .gehcont$y lists. In an
// object without that metadata, code whose language handler can continue at
// an unlisted target is an error, except SEH in a COMDAT, whose __except
// targets are read from its C scope tables, with link.exe's warning.
void Writer::addEHContTargets(ObjFile *file, SymbolRVASet &targets) {
  if (file->hasGuardEHCont()) {
    markSymbolsForRVATable(file, file->getGuardEHContChunks(), targets);
    return;
  }
  StringRef handler;
  Symbol *localUnwind = file->symtab.find("_local_unwind");
  if (localUnwind && llvm::is_contained(file->getSymbols(), localUnwind))
    handler = "_local_unwind";
  bool sehInComdat = false;
  for (Chunk *c : file->getChunks()) {
    auto *pdata = dyn_cast<SectionChunk>(c);
    if (!handler.empty() || !pdata || !pdata->live || !isPData(pdata))
      continue;
    // A record ends with its unwind information's address, which a packed
    // ARM64 record has no relocation for.
    bool arm64 = pdata->getArch() == Triple::aarch64;
    for (const coff_relocation &rel : pdata->getRelocs()) {
      if (rel.VirtualAddress % (arm64 ? 8 : 12) != (arm64 ? 4 : 8) ||
          rel.VirtualAddress + 4 > pdata->getSize())
        continue;
      auto *unwind =
          dyn_cast_or_null<DefinedRegular>(pdata->getRelocTarget(rel));
      if (!unwind)
        continue;
      SectionChunk *xdata = unwind->getChunk();
      ArrayRef<uint8_t> x = xdata->getContents();
      uint32_t info = unwind->getValue() +
                      read32le(&pdata->getContents()[rel.VirtualAddress]);
      uint32_t handlerOff;
      if (info + 8 > x.size())
        continue;
      if (arm64) {
        ARM::WinEH::ExceptionDataRecord r(
            reinterpret_cast<const ulittle32_t *>(&x[info]), true);
        if (!r.X())
          continue;
        handlerOff = info + 4 * (ARM::WinEH::HeaderWords(r) + r.CodeWords() +
                                 (r.E() ? 0 : r.EpilogueCount()));
      } else {
        auto *u = reinterpret_cast<const Win64EH::UnwindInfo *>(&x[info]);
        if (!(u->getFlags() &
              (Win64EH::UNW_ExceptionHandler | Win64EH::UNW_TerminateHandler)))
          continue;
        handlerOff =
            static_cast<const uint8_t *>(u->getLanguageSpecificData()) -
            x.data();
      }
      Symbol *h = getTargetAt(xdata, handlerOff).first;
      if (!h || h->getName() == "__GSHandlerCheck")
        continue;
      if (h->getName() != "__C_specific_handler" || !pdata->isCOMDAT()) {
        handler = h->getName();
        break;
      }
      // A C scope table: a count, then {begin, end, filter, target} records.
      sehInComdat = true;
      uint32_t count =
          handlerOff + 8 <= x.size() ? read32le(&x[handlerOff + 4]) : 0;
      for (uint32_t i = 0; i < count; ++i) {
        auto [t, tOff] = getTargetAt(xdata, handlerOff + 20 + 16 * i);
        if (auto *target = dyn_cast_or_null<DefinedRegular>(t))
          targets.insert({target->getChunk(), target->getValue() + tOff});
      }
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
  // The suppression information is the address-taken IAT table.
  size_t iatEnd =
      config->is64()
          ? offsetof(coff_load_configuration64, GuardLongJumpTargetTable)
          : offsetof(coff_load_configuration32, GuardLongJumpTargetTable);
  // The flags also tell the loader where the delay-load IAT is.
  auto setGuardFlags = [&](uint32_t flags) {
    ctx.forEachSymtab([&](SymbolTable &symtab) {
      uint32_t f = flags | uint32_t(delayIatPlacement);
      if (cf && symtab.loadConfigSize >= iatEnd)
        f |= uint32_t(GuardFlags::CF_EXPORT_SUPPRESSION_INFO_PRESENT);
      cast<DefinedAbsolute>(symtab.findUnderscore("__guard_flags"))->setVA(f);
    });
  };

  if (!cf) {
    // MSVC marks the entire image as instrumented if any input object was
    // built with /guard:cf. /guard:nocf keeps the EH continuation table.
    uint32_t flags = 0;
    if (llvm::any_of(ctx.objFileInstances,
                     [](ObjFile *f) { return f->hasGuardCF(); }))
      flags = uint32_t(GuardFlags::CF_INSTRUMENTED);
    if (config->guardCF & GuardCFLevel::EHCont) {
      SymbolRVASet ehContTargets;
      for (ObjFile *file : ctx.objFileInstances)
        addEHContTargets(file, ehContTargets);
      maybeAddRVATable(std::move(ehContTargets), "__guard_eh_cont_table",
                       "__guard_eh_cont_count");
      flags |= uint32_t(GuardFlags::EH_CONTINUATION_TABLE_PRESENT);
    }
    setGuardFlags(flags);
    return;
  }

  SymbolRVASet guardSlots;
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    if (config->is64())
      addGuardSlots<coff_load_configuration64>(symtab, guardSlots);
    else
      addGuardSlots<coff_load_configuration32>(symtab, guardSlots);
  });

  SymbolRVASet addressTakenSyms;
  SymbolRVASet giatsRVASet;
  std::vector<Symbol *> giatsSymbols;
  SymbolRVASet longJmpTargets;
  SymbolRVASet ehContTargets;
  for (ObjFile *file : ctx.objFileInstances) {
    // If the object was compiled with /guard:cf, the address taken symbols
    // are in .gfids$y sections, the address-taken imports in .giats$y, and
    // the longjmp targets are in .gljmp$y sections. If the object was not
    // compiled with /guard:cf, we assume there were no setjmp targets, and
    // that all code symbols and code imports with relocations are possibly
    // address-taken.
    if (file->hasGuardCF()) {
      // A Windows Itanium or NT-POSIX object lists each undefined symbol whose
      // address it takes, since it cannot know which are functions: only one
      // that a function defines is a call target.
      if (file->forkObject) {
        std::vector<Symbol *> syms;
        getSymbolsFromSections(file, file->getGuardFidChunks(), syms);
        // Its address-takes of a function that a DLL offers read the DLL's
        // function's address, so the image's copy is no target of theirs.
        for (Symbol *s : syms)
          if (!s || !s->addressImported)
            maybeAddAddressTakenFunction(addressTakenSyms, s);
      } else {
        markSymbolsForRVATable(file, file->getGuardFidChunks(),
                               addressTakenSyms);
      }
      size_t first = giatsSymbols.size();
      getSymbolsFromSections(file, file->getGuardIATChunks(), giatsSymbols);
      // A Windows Itanium or NT-POSIX object lists import pointers by name,
      // so it may list a pointer to imported data, which is no call target.
      if (file->forkObject)
        giatsSymbols.erase(
            std::remove_if(giatsSymbols.begin() + first, giatsSymbols.end(),
                           [](Symbol *s) {
                             auto *di = dyn_cast<DefinedImportData>(s);
                             return di &&
                                    di->file->hdr->getType() != IMPORT_CODE;
                           }),
            giatsSymbols.end());
      markSymbolsForRVATable(file, file->getGuardLJmpChunks(), longJmpTargets);
    } else {
      markSymbolsWithRelocations(file, guardSlots, addressTakenSyms,
                                 giatsSymbols);
    }
    if (config->guardCF & GuardCFLevel::EHCont)
      addEHContTargets(file, ehContTargets);
  }

  // Mark the image entry as address-taken.
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    if (symtab.entry)
      maybeAddAddressTakenFunction(addressTakenSyms, symtab.entry);
  });

  // The anchor of the override table takes the address of what each slot
  // names, which a default in another image transfers to: a DLL's offer
  // through the executable's entry, which the loader then grants.
  if (OverrideAnchorChunk *anchor = ctx.symtab.overrideAnchor)
    for (Defined *slot : anchor->slots)
      if (slot)
        addSymbolToRVASet(isa<DefinedImportData>(slot) ? giatsRVASet
                                                       : addressTakenSyms,
                          slot);
  // A fill copies the address of a function that an offer table names into
  // other images' cells: an executable's own instance, or another image's
  // through the entry of its import, which the loader then grants.
  if (OfferTableChunk *t = ctx.symtab.offerTable)
    for (const OfferTableChunk::Entry &e : t->entries)
      if (e.flags & LinkImageEntityFunction) {
        if (isa<DefinedImportData>(e.at))
          addSymbolToRVASet(giatsRVASet, e.at);
        else if (!config->dll)
          maybeAddAddressTakenFunction(addressTakenSyms, e.at);
      }

  // An import's address is taken through its IAT entry, and through the load
  // thunk if it is delay-loaded; a local import's is its target's.
  for (Symbol *s : giatsSymbols) {
    auto *di = dyn_cast<DefinedImportData>(s);
    if (!di) {
      maybeAddAddressTakenFunction(addressTakenSyms, s);
      continue;
    }
    addSymbolToRVASet(giatsRVASet, di);
    if (di->loadThunkSym)
      addSymbolToRVASet(addressTakenSyms, di->loadThunkSym);
  }
  // Code that took an imported function's address loads it from the entry,
  // which holds the load thunk of a delay-loaded function until its DLL is
  // bound. The loader's grant for such a function's own address is that of
  // its entry, which other words take the address from.
  for (ImportFile *file : ctx.importFileInstances)
    if (file->live && ((file->uses & ImportFile::Loaded) || file->observed)) {
      addSymbolToRVASet(giatsRVASet, file->impSym);
      if (auto *di = dyn_cast<DefinedImportData>(file->impSym);
          di && di->loadThunkSym)
        addSymbolToRVASet(addressTakenSyms, di->loadThunkSym);
    }
  // The loader also writes a function's address into each in-place slot that
  // imports one.
  for (const ImportSlot &s : ctx.importSlots)
    if (s.sym->file->hdr->getType() == IMPORT_CODE)
      giatsRVASet.insert({s.chunk, s.offset});
  // So it does into each word of a delay-load run.
  for (const ImportSlot &s : delayIdata.getRunWords())
    giatsRVASet.insert({s.chunk, s.offset});

  // A DLL's function listed only because it is exported is export-suppressed
  // when 16-byte aligned, and a listed one /guardsym names is suppressed.
  DenseMap<ChunkAndOffset, uint8_t> flags;
  SymbolRVASet exported;
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    for (Export &e : symtab.exports)
      maybeAddAddressTakenFunction(exported, e.sym);
  });
  for (ChunkAndOffset c : exported)
    if (addressTakenSyms.insert(c).second && config->dll && c.offset % 16 == 0)
      flags[c] = uint8_t(GuardFidFlags::EXPORT_SUPPRESSED);
  for (Symbol *s : config->guardSuppressed)
    if (auto *d = dyn_cast<Defined>(s))
      if (std::optional<ChunkAndOffset> c = getChunkAndOffset(d);
          c && addressTakenSyms.contains(*c))
        flags[*c] = uint8_t(GuardFidFlags::FID_SUPPRESSED);
  bool hasFlag = !flags.empty();

  // Ensure sections referenced in the gfid table are 16-byte aligned.
  for (const ChunkAndOffset &c : addressTakenSyms)
    if (c.inputChunk->getAlignment() < 16)
      c.inputChunk->setAlignment(16);

  maybeAddRVATable(std::move(addressTakenSyms), "__guard_fids_table",
                   "__guard_fids_count", hasFlag, std::move(flags));

  // Add the Guard Address Taken IAT Entry Table (.giats).
  maybeAddRVATable(std::move(giatsRVASet), "__guard_iat_table",
                   "__guard_iat_count", hasFlag);

  // Add the longjmp target table unless the user told us not to.
  if (config->guardCF & GuardCFLevel::LongJmp)
    maybeAddRVATable(std::move(longJmpTargets), "__guard_longjmp_table",
                     "__guard_longjmp_count", hasFlag);

  // Add the ehcont target table unless the user told us not to.
  if (config->guardCF & GuardCFLevel::EHCont)
    maybeAddRVATable(std::move(ehContTargets), "__guard_eh_cont_table",
                     "__guard_eh_cont_count", hasFlag);

  // Set __guard_flags, which will be used in the load config to indicate that
  // /guard:cf was enabled.
  uint32_t guardFlags = uint32_t(GuardFlags::CF_INSTRUMENTED) |
                        uint32_t(GuardFlags::CF_FUNCTION_TABLE_PRESENT);
  if (config->guardCF & GuardCFLevel::LongJmp)
    guardFlags |= uint32_t(GuardFlags::CF_LONGJUMP_TABLE_PRESENT);
  if (config->guardCF & GuardCFLevel::EHCont)
    guardFlags |= uint32_t(GuardFlags::EH_CONTINUATION_TABLE_PRESENT);
  if (config->guardExportSuppress && !config->dll)
    guardFlags |= uint32_t(GuardFlags::CF_ENABLE_EXPORT_SUPPRESSION);
  if (hasFlag)
    guardFlags |= uint32_t(GuardFlags::CF_FUNCTION_TABLE_SIZE_5BYTES);
  setGuardFlags(guardFlags);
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
        // A local import's entry is its target's, which every load of the
        // pointer may reach without it.
        if (auto *imp = dyn_cast<DefinedLocalImport>(s))
          s = imp->getTarget();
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

  RVATableChunk *tableChunk;
  if (hasFlag)
    tableChunk =
        make<RVAFlagTableChunk>(std::move(tableSymbols), std::move(flags));
  else
    tableChunk = make<RVATableChunk>(std::move(tableSymbols));
  rdataSec->addChunk(tableChunk);
  rvaTables.push_back({tableChunk, countSym});

  ctx.forEachSymtab([&](SymbolTable &symtab) {
    Symbol *t = symtab.findUnderscore(tableSym);
    Symbol *c = symtab.findUnderscore(countSym);
    replaceSymbol<DefinedSynthetic>(t, t->getName(), tableChunk);
    cast<DefinedAbsolute>(c)->setVA(tableChunk->getSize() / (hasFlag ? 5 : 4));
  });
}

// A guard table holds an address once, and resizing may have brought two of
// its symbols to one, so its entries are counted once every address is final.
void Writer::countRVATableEntries() {
  if (!ctx.hasForkObject)
    return;
  for (const std::pair<RVATableChunk *, StringRef> &table : rvaTables) {
    std::vector<uint8_t> buf(table.first->getSize());
    size_t count = table.first->write(buf.data());
    ctx.forEachSymtab([&](SymbolTable &symtab) {
      cast<DefinedAbsolute>(symtab.findUnderscore(table.second))->setVA(count);
    });
  }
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
                                        first->getLeftOut());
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
void Writer::setSectionPermissions() {
  llvm::TimeTraceScope timeScope("Sections permissions");
  for (auto &p : ctx.config.section) {
    StringRef name = p.first;
    uint32_t perm = p.second;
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
    if ((sec->header.Characteristics & IMAGE_SCN_CNT_CODE) &&
        (ctx.config.machine == AMD64 || ctx.config.machine == I386)) {
      uint32_t prevEnd = 0;
      uint32_t rawSize = sec->getRawSize();
      for (Chunk *c : sec->chunks) {
        uint32_t off = c->getRVA() - sec->getRVA();
        // Chunks without data (e.g., .bss) have virtual addresses beyond
        // rawSize; stop filling when we reach the end of raw data.
        if (off >= rawSize)
          break;
        memset(secBuf + prevEnd, 0xCC, off + c->getLeftOut() - prevEnd);
        prevEnd = std::min(off + static_cast<uint32_t>(c->getSize()), rawSize);
      }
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
    // A chunk that falls into the next one runs the gap between them, which
    // holds no-operations, written once the chunks are.
    for (size_t i = 0; i + 1 < sec->chunks.size(); ++i) {
      Chunk *c = sec->chunks[i];
      if (!fallsThrough(c))
        continue;
      uint8_t *p = secBuf + c->getRVA() - sec->getRVA() + c->getSize();
      size_t gap = sec->chunks[i + 1]->getRVA() - c->getRVA() - c->getSize();
      if (c->getMachine() == AMD64)
        x86::writeNops(p, gap, 15);
      else
        for (size_t k = 0; k < gap; k += 4)
          write32le(p + k, 0xd503201f);
    }
  }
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

// Lists the image's relocations for the PDB's Fixup Data stream as link.exe
// does: one record for each relocation that names a symbol, a PAIR's at the
// site of the relocation it follows, none for x86-64's EHANDLER outside the
// exception table, and none where the target is absolute. The flags are the
// kind of the symbol the object names: 0x8000 a function, 0x4000 a label,
// and 0x2000 a section-relative reference into the thread-local groups. The
// exception table's records follow the others, and the last record is the
// debug directory's reference to the CodeView record.
void Writer::createFixups() {
  if (!(ctx.config.debugTypes & unsigned(coff::DebugType::Fixup)) || !buildId ||
      errorCount())
    return;
  std::vector<Fixup> tableFixups;
  for (OutputSection *os : ctx.outputSections) {
    for (Chunk *c : os->chunks) {
      auto *sc = dyn_cast<SectionChunk>(c);
      if (!sc)
        continue;
      const COFFObjectFile *obj = sc->file->getCOFFObj();
      ArrayRef<coff_relocation> rels = sc->getRelocs();
      ScannedSection *ss = rels.empty() ? nullptr : sc->getScanned();
      bool x64 = sc->getArch() == Triple::x86_64;

      // The exception table was sorted by its entries' first fields, so an
      // entry's relocations are recorded where the entry went.
      ChunkRange &table =
          x64 && ctx.config.machine != AMD64 ? hybridPdata : pdata;
      size_t entrySize = x64 ? 12 : 8;
      bool sorted = !rels.empty() && table.first &&
                    sc->getRVA() >= table.first->getRVA() &&
                    sc->getRVA() <= table.last->getRVA();
      std::vector<uint8_t> entries(sorted ? sc->getSize() : 0);
      if (sorted)
        sc->writeTo(entries.data());

      uint32_t site = 0;
      bool absolute = false;
      for (const coff_relocation &rel : rels) {
        if (relocationNamesNoSymbol(sc->getMachine(), rel.Type) ||
            isDeleted(ss, &rel - rels.begin()))
          continue;
        // A site is recorded where relaxation left it, under the type of
        // the form it took.
        uint16_t type = rel.Type;
        Symbol *target = ss ? ss->relocs[&rel - rels.begin()].sym
                            : sc->file->getSymbol(rel.SymbolTableIndex);
        if (!sc->isPair(rel.Type)) {
          site = getRelaxedSite(*sc, &rel - rels.begin(), type, target);
          absolute = !isa_and_nonnull<Defined>(target) ||
                     isa<DefinedAbsolute>(target);
        }
        auto *d = dyn_cast_or_null<Defined>(target);
        Chunk *tc = d ? d->getChunk() : nullptr;
        OutputSection *tos = tc ? ctx.getOutputSection(tc) : nullptr;
        if (absolute || !d || (tc && !tos) ||
            (x64 && rel.Type == IMAGE_REL_AMD64_EHANDLER && !sorted))
          continue;

        // A range extension thunk's symbol replaced the one the object names.
        uint32_t index = rel.SymbolTableIndex;
        if (index >= obj->getNumberOfSymbols())
          index = obj->getRelocations(sc->header)[&rel - rels.begin()]
                      .SymbolTableIndex;
        COFFSymbolRef ref = check(obj->getSymbol(index));
        uint16_t flags = 0;
        switch (ref.getStorageClass()) {
        case IMAGE_SYM_CLASS_EXTERNAL:
        case IMAGE_SYM_CLASS_STATIC:
        case IMAGE_SYM_CLASS_WEAK_EXTERNAL:
          if ((ref.getType() & 0x30) == IMAGE_SYM_DTYPE_FUNCTION << 4)
            flags = 0x8000;
          break;
        case IMAGE_SYM_CLASS_LABEL:
          flags = 0x4000;
        }

        uint32_t rva = sc->getRVA() + site;
        if (sorted) {
          uint32_t begin = read32le(&entries[site - site % entrySize]);
          const uint8_t *buf = buffer->getBufferStart() + os->getFileOff() +
                               table.first->getRVA() - os->getRVA();
          size_t count = (table.last->getRVA() + table.last->getSize() -
                          table.first->getRVA()) /
                         entrySize;
          size_t entry = 0;
          while (entry != count) {
            size_t mid = (entry + count) / 2;
            if (read32le(buf + mid * entrySize) < begin)
              entry = mid + 1;
            else
              count = mid;
          }
          rva = table.first->getRVA() + entry * entrySize + site % entrySize;
        } else if (const COFF::RelocRow *row =
                       COFF::getRelocRow(sc->getMachine(), rel.Type);
                   row && row->Expr == COFF::RelocExpr::SecRel &&
                   ctx.tlsOffset(d->getRVA(), /*loader=*/true)) {
          flags |= 0x2000;
        }
        (sorted ? tableFixups : fixups)
            .push_back({ulittle16_t(type), ulittle16_t(flags), ulittle32_t(rva),
                        ulittle32_t(d->getRVA())});
      }
    }
  }
  llvm::stable_sort(tableFixups, [](const Fixup &a, const Fixup &b) {
    return a.rva < b.rva;
  });
  llvm::append_range(fixups, tableFixups);

  // The CodeView record is the debug directory's first entry.
  uint16_t type = 0xffff;
  switch (ctx.config.machine) {
  case I386:
    type = IMAGE_REL_I386_DIR32NB;
    break;
  case AMD64:
  case ARM64EC:
    type = IMAGE_REL_AMD64_ADDR32NB;
    break;
  case ARM64:
  case ARM64X:
    type = IMAGE_REL_ARM64_ADDR32NB;
    break;
  default:
    break;
  }
  fixups.push_back({ulittle16_t(type), ulittle16_t(0),
                    ulittle32_t(debugDirectory->getRVA() +
                                offsetof(debug_directory, AddressOfRawData)),
                    ulittle32_t(buildId->getRVA())});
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

// Lays out each live function override's stub and lists the function in the
// dynamic value relocation table with its sites: the stub's branch and each
// branch to the default body that isFunctionOverrideSite finds.
void Writer::createFunctionOverrides() {
  std::vector<FunctionOverride *> fos;
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    for (FunctionOverride *fo : symtab.functionOverrides) {
      if (fo->stub ? !fo->stub->live : !fo->body->isLive())
        continue;
      if (fo->stub) {
        textSec->addChunk(fo->stub);
        fo->sites.emplace_back(fo->stub, fo->stub->getEntry() +
                                             (fo->stub->machine == AMD64));
      }
      // A candidate that is itself a function override means its body.
      for (Defined *&c : fo->candidates)
        if (FunctionOverrideThunk *t = FunctionOverrideThunk::get(c))
          c = t->fo.body;
      fos.push_back(fo);
    }
  });
  if (fos.empty())
    return;
  if (!ctx.dynamicRelocs)
    ctx.dynamicRelocs = make<DynamicRelocsChunk>();
  ctx.dynamicRelocs->functionOverrides = std::move(fos);
  for (OutputSection *sec : ctx.outputSections)
    for (Chunk *c : sec->chunks)
      if (auto *sc = dyn_cast<SectionChunk>(c)) {
        ArrayRef<coff_relocation> rels = sc->getRelocs();
        ScannedSection *s = rels.empty() ? nullptr : sc->getScanned();
        for (size_t i = 0, e = rels.size(); i != e; ++i)
          if (FunctionOverride *fo = FunctionOverride::get(sc->getTarget(i, s));
              fo && isFunctionOverrideSite(*sc, rels[i],
                                           s ? s->relocs[i].expr : R_TYPE))
            fo->sites.emplace_back(sc, i);
      }
}

// Windows writes a site's displacement over what the image holds there,
// which as written is the default body's, and on ARM64 without checking its
// range.
void Writer::checkFunctionOverrides() {
  if (!ctx.dynamicRelocs)
    return;
  bool arm64 = ctx.config.machine == ARM64;
  for (FunctionOverride *fo : ctx.dynamicRelocs->functionOverrides)
    for (auto site : fo->sites) {
      uint64_t p = fo->getSiteRVA(site);
      OutputSection *os = ctx.getOutputSection(site.first);
      uint32_t field = read32le(buffer->getBufferStart() + os->getFileOff() +
                                (p - os->getRVA()));
      if (fo->body->getRVA() !=
          (arm64 && (field & 0x7c000000) == 0x14000000
               ? p + SignExtend64<28>(uint64_t(field) << 2)
               : p + 4 + int32_t(field)))
        Err(ctx) << "function override " << fo->body->getName()
                 << ": the site at RVA 0x" << Twine::utohexstr(p)
                 << " does not branch to it";
      for (Defined *d : fo->candidates)
        if (arm64 && !isInt<28>(int64_t(d->getRVA()) - int64_t(p)))
          Err(ctx) << "function override " << fo->body->getName()
                   << ": candidate " << d->getName()
                   << " is out of range of the branch at RVA 0x"
                   << Twine::utohexstr(p);
    }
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
