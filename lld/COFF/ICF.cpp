//===- ICF.cpp ------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// ICF is short for Identical Code Folding. That is a size optimization to
// identify and merge two or more read-only sections (typically functions)
// that happened to have the same contents. It usually reduces output size
// by a few percent.
//
// On Windows, ICF is enabled by default.
//
// See ELF/ICF.cpp for the details about the algorithm.
//
//===----------------------------------------------------------------------===//

#include "ICF.h"
#include "Binding.h"
#include "COFFLinkerContext.h"
#include "Chunks.h"
#include "InputFiles.h"
#include "Symbols.h"
#include "lld/Common/Timer.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/Support/Parallel.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/xxhash.h"
#include <algorithm>
#include <atomic>
#include <vector>

using namespace llvm;

namespace lld::coff {

class ICF {
public:
  ICF(COFFLinkerContext &c) : ctx(c) {}
  void run();

private:
  template <bool constant> void segregate(size_t begin, size_t end);

  bool assocEquals(const SectionChunk *a, const SectionChunk *b);

  template <bool constant>
  bool sectionsEqual(const SectionChunk *a, const SectionChunk *b);

  bool isEligible(SectionChunk *c);

  size_t findBoundary(size_t begin, size_t end);

  void forEachClassRange(size_t begin, size_t end,
                         std::function<void(size_t, size_t)> fn);

  void forEachClass(std::function<void(size_t, size_t)> fn);

  std::vector<SectionChunk *> chunks;
  // The sections of the functions that /guardsym suppresses, whose entries
  // in the guard table differ from a valid function's.
  DenseSet<const SectionChunk *> suppressed;
  int cnt = 0;
  std::atomic<bool> repeat = {false};

  COFFLinkerContext &ctx;
};

// Returns true if section S is subject of ICF.
//
// Microsoft's documentation
// (https://msdn.microsoft.com/en-us/library/bxwfs976.aspx; visited April
// 2017) says that /opt:icf folds both functions and read-only data.
// Despite that, the MSVC linker folds only functions. We found
// a few instances of programs that are not safe for data merging.
// Therefore, we merge only functions just like the MSVC tool. However, we also
// merge read-only sections in a couple of cases where the address of the
// section is insignificant to the user program and the behaviour matches that
// of the Visual C++ linker.
bool ICF::isEligible(SectionChunk *c) {
  // Non-comdat chunks, dead chunks, writable chunks and chunks kept distinct
  // are not eligible.
  bool writable =
      c->getOutputCharacteristics() & llvm::COFF::IMAGE_SCN_MEM_WRITE;
  if (!c->isCOMDAT() || !c->live || writable || c->keepDistinct)
    return false;

  // Under regular (not safe) ICF, all code sections are eligible, but in a
  // link for Windows Itanium or NT-POSIX, where a function whose address is
  // significant keeps its own.
  if (ctx.config.doICF == ICFLevel::All && !ctx.typedImage &&
      c->getOutputCharacteristics() & llvm::COFF::IMAGE_SCN_MEM_EXECUTE)
    return true;

  // So is a read-only section an /icfsection names, as in link.exe.
  if (ctx.config.icfSections.contains(c->getSectionName()))
    return true;

  // .pdata and .xdata unwind info sections are eligible.
  StringRef outSecName = c->getSectionName().split('$').first;
  if (outSecName == ".pdata" || outSecName == ".xdata")
    return true;

  // So are vtables.
  const char *itaniumVtablePrefix =
      ctx.config.machine == I386 ? "__ZTV" : "_ZTV";
  if (c->sym && (c->sym->getName().starts_with("??_7") ||
                 c->sym->getName().starts_with(itaniumVtablePrefix)))
    return true;

  // Anything else not in an address-significance table is eligible.
  return !c->keepUnique;
}

// Split an equivalence class into smaller classes.
template <bool constant> void ICF::segregate(size_t begin, size_t end) {
  while (begin < end) {
    // Divide [Begin, End) into two. Let Mid be the start index of the
    // second group.
    auto bound = std::stable_partition(
        chunks.begin() + begin + 1, chunks.begin() + end, [&](SectionChunk *s) {
          return sectionsEqual<constant>(chunks[begin], s);
        });
    size_t mid = bound - chunks.begin();

    // Split [Begin, End) into [Begin, Mid) and [Mid, End). We use Mid as an
    // equivalence class ID because every group ends with a unique index.
    for (size_t i = begin; i < mid; ++i)
      chunks[i]->eqClass[(cnt + 1) % 2] = mid;

    // If we created a group, we need to iterate the main loop again.
    if (mid != end)
      repeat = true;

    begin = mid;
  }
}

// Returns true if two sections' associative children, i.e. exception handling
// metadata such as .pdata and .xdata, are equal.
bool ICF::assocEquals(const SectionChunk *a, const SectionChunk *b) {
  // Ignore associated metadata sections that don't participate in ICF, such as
  // debug info and CFGuard metadata.
  auto considerForICF = [](const SectionChunk &assoc) {
    StringRef Name = assoc.getSectionName();
    return !(Name.starts_with(".debug") || Name == ".gfids$y" ||
             Name == ".giats$y" || Name == ".gljmp$y");
  };
  auto ra = make_filter_range(a->children(), considerForICF);
  auto rb = make_filter_range(b->children(), considerForICF);
  return std::equal(ra.begin(), ra.end(), rb.begin(), rb.end(),
                    [&](const SectionChunk &ia, const SectionChunk &ib) {
                      return ia.eqClass[cnt % 2] == ib.eqClass[cnt % 2];
                    });
}

// Whether entry e1 of the forms that f1 states and entry e2 of f2's are the
// same code. A site names a form by its place among its own object's.
static bool eqForm(const ObjFile *f1, uint64_t e1, const ObjFile *f2,
                   uint64_t e2) {
  bool has1 = e1 < f1->siteForms.size(), has2 = e2 < f2->siteForms.size();
  return has1 == has2 &&
         (!has1 || f1->siteForms[e1].pieces == f2->siteForms[e2].pieces);
}

// Compare the "non-moving" or "moving" parts of two sections.
template <bool constant>
bool ICF::sectionsEqual(const SectionChunk *a, const SectionChunk *b) {
  if constexpr (constant)
    if (suppressed.contains(a) != suppressed.contains(b))
      return false;
  auto eqSym = [&](Symbol *b1, Symbol *b2) {
    if (b1 == b2)
      return true;
    auto *d1 = dyn_cast<DefinedRegular>(b1);
    auto *d2 = dyn_cast<DefinedRegular>(b2);
    if (!d1 || !d2)
      return false;
    if constexpr (constant)
      if (d1->getValue() != d2->getValue())
        return false;
    return d1->getChunk()->eqClass[cnt % 2] == d2->getChunk()->eqClass[cnt % 2];
  };

  auto eqReloc = [&](const coff_relocation &r1, const coff_relocation &r2) {
    if constexpr (constant) {
      // An x86-64 access through the register a pointer's load set names
      // its form in its type's number, beside its instruction's length.
      uint16_t family = COFF::getRelocFamily(r1.Type);
      bool formed = a->file->typed && b->file->typed &&
                    a->getMachine() == AMD64 &&
                    family == COFF::getRelocFamily(r2.Type) &&
                    (family == COFF::IMAGE_REL_LLVM_FUSED_ACCESS ||
                     family == COFF::IMAGE_REL_LLVM_FUSED_INDEX);
      // One whose number has no room for the form names it in a fact.
      unsigned f1 = COFF::getSiteField(r1.Type, COFF::SiteField::Form),
               f2 = COFF::getSiteField(r2.Type, COFF::SiteField::Form);
      bool none = f1 == COFF::NoSiteForm;
      if (r1.VirtualAddress != r2.VirtualAddress ||
          (formed ? COFF::getSiteField(r1.Type, COFF::SiteField::Length) !=
                            COFF::getSiteField(r2.Type,
                                               COFF::SiteField::Length) ||
                        none != (f2 == COFF::NoSiteForm) ||
                        (!none && !eqForm(a->file, f1, b->file, f2))
                  : r1.Type != r2.Type))
        return false;
    }
    // A relocation that names no symbol holds a number where another holds
    // its symbol's index.
    Symbol *s1 = a->getRelocTarget(r1), *s2 = b->getRelocTarget(r2);
    if (!s1 || !s2)
      return !s1 && !s2 && r1.SymbolTableIndex == r2.SymbolTableIndex;
    return eqSym(s1, s2);
  };
  if (!llvm::equal(a->getRelocs(), b->getRelocs(), eqReloc))
    return false;

  // What the two objects state of their sites is the same, a form by its
  // code.
  const SectionAux *xa = a->getAux(), *xb = b->getAux();
  auto eqFact = [&](const RelocFact &f1, const RelocFact &f2) {
    return f1.reloc == f2.reloc && f1.fact == f2.fact &&
           (f1.fact == COFF::SiteFactForm
                ? eqForm(a->file, f1.value, b->file, f2.value)
                : f1.value == f2.value);
  };
  if constexpr (constant)
    if (a->resizable != b->resizable ||
        !llvm::equal(xa ? xa->facts : ArrayRef<RelocFact>(),
                     xb ? xb->facts : ArrayRef<RelocFact>(), eqFact))
      return false;

  // The distances in code that the two hold are the same lists, over code
  // that folds alike or over the two sections themselves.
  auto eqSpans = [&](const SpanList &l1, const SpanList &l2) {
    if constexpr (constant)
      if (l1.spans != l2.spans)
        return false;
    return (l1.target == a && l2.target == b) ||
           l1.target->eqClass[cnt % 2] == l2.target->eqClass[cnt % 2];
  };
  if (!llvm::equal(xa ? xa->spans : ArrayRef<SpanList>(),
                   xb ? xb->spans : ArrayRef<SpanList>(), eqSpans))
    return false;

  if constexpr (constant) {
    return a->getOutputCharacteristics() == b->getOutputCharacteristics() &&
           a->getSectionName() == b->getSectionName() &&
           a->header->SizeOfRawData == b->header->SizeOfRawData &&
           a->getContents() == b->getContents() &&
           a->getMachine() == b->getMachine() && assocEquals(a, b);
  } else {
    Symbol *e1 = a->getEntryThunk();
    Symbol *e2 = b->getEntryThunk();
    if ((e1 || e2) && (!e1 || !e2 || !eqSym(e1, e2)))
      return false;

    // Check associated children sections, i.e. exception handling data, for
    // equality.
    return assocEquals(a, b);
  }
}

// Find the first Chunk after Begin that has a different class from Begin.
size_t ICF::findBoundary(size_t begin, size_t end) {
  for (size_t i = begin + 1; i < end; ++i)
    if (chunks[begin]->eqClass[cnt % 2] != chunks[i]->eqClass[cnt % 2])
      return i;
  return end;
}

void ICF::forEachClassRange(size_t begin, size_t end,
                            std::function<void(size_t, size_t)> fn) {
  while (begin < end) {
    size_t mid = findBoundary(begin, end);
    fn(begin, mid);
    begin = mid;
  }
}

// Call Fn on each class group.
void ICF::forEachClass(std::function<void(size_t, size_t)> fn) {
  // If the number of sections are too small to use threading,
  // call Fn sequentially.
  if (chunks.size() < 1024) {
    forEachClassRange(0, chunks.size(), fn);
    ++cnt;
    return;
  }

  // Shard into non-overlapping intervals, and call Fn in parallel.
  // The sharding must be completed before any calls to Fn are made
  // so that Fn can modify the Chunks in its shard without causing data
  // races.
  const size_t numShards = 256;
  size_t step = chunks.size() / numShards;
  size_t boundaries[numShards + 1];
  boundaries[0] = 0;
  boundaries[numShards] = chunks.size();
  parallelFor(1, numShards, [&](size_t i) {
    boundaries[i] = findBoundary((i - 1) * step, chunks.size());
  });
  parallelFor(1, numShards + 1, [&](size_t i) {
    if (boundaries[i - 1] < boundaries[i]) {
      forEachClassRange(boundaries[i - 1], boundaries[i], fn);
    }
  });
  ++cnt;
}

// Merge identical COMDAT sections.
// Two sections are considered the same if their section headers,
// contents and relocations are all the same.
void ICF::run() {
  llvm::TimeTraceScope timeScope("ICF");
  ScopedTimer t(ctx.icfTimer);

  for (Symbol *s : ctx.config.guardSuppressed)
    if (auto *d = dyn_cast<DefinedRegular>(s))
      suppressed.insert(d->getChunk());

  // Collect only mergeable sections and group by hash value.
  uint32_t nextId = 1;
  for (Chunk *c : ctx.driver.getChunks()) {
    if (auto *sc = dyn_cast<SectionChunk>(c)) {
      if (isEligible(sc))
        chunks.push_back(sc);
      else
        sc->eqClass[0] = nextId++;
    }
  }

  // Make sure that ICF doesn't merge sections that are being handled by string
  // tail merging.
  for (MergeChunk *mc : ctx.mergeChunkInstances)
    if (mc)
      for (SectionChunk *sc : mc->sections)
        sc->eqClass[0] = nextId++;

  // Initially, we use hash values to partition sections.
  parallelForEach(chunks, [&](SectionChunk *sc) {
    sc->eqClass[0] = xxh3_64bits(sc->getContents());
  });

  // Combine the hashes of the sections referenced by each section into its
  // hash.
  for (unsigned cnt = 0; cnt != 2; ++cnt) {
    parallelForEach(chunks, [&](SectionChunk *sc) {
      uint32_t hash = sc->eqClass[cnt % 2];
      for (Symbol *b : sc->symbols())
        if (auto *sym = dyn_cast_or_null<DefinedRegular>(b))
          hash += sym->getChunk()->eqClass[cnt % 2];
      // Set MSB to 1 to avoid collisions with non-hash classes.
      sc->eqClass[(cnt + 1) % 2] = hash | (1U << 31);
    });
  }

  // From now on, sections in Chunks are ordered so that sections in
  // the same group are consecutive in the vector.
  SmallVector<uint64_t, 0> keys(chunks.size());
  parallelFor(0, chunks.size(), [&](size_t i) {
    keys[i] = uint64_t(chunks[i]->eqClass[0]) << 32 | i;
  });
  parallelSort(keys.begin(), keys.end());
  std::vector<SectionChunk *> sorted;
  sorted.reserve(keys.size());
  for (uint64_t k : keys)
    sorted.push_back(chunks[uint32_t(k)]);
  chunks = std::move(sorted);

  // Compare static contents and assign unique IDs for each static content.
  forEachClass([&](size_t begin, size_t end) { segregate<true>(begin, end); });

  // Split groups by comparing relocations until convergence is obtained.
  do {
    repeat = false;
    forEachClass(
        [&](size_t begin, size_t end) { segregate<false>(begin, end); });
  } while (repeat);

  Log(ctx) << "ICF needed " << Twine(cnt) << " iterations";

  // Merge sections in the same classes.
  forEachClass([&](size_t begin, size_t end) {
    if (end - begin == 1)
      return;

    Log(ctx) << "Selected " << chunks[begin]->getDebugName();
    for (size_t i = begin + 1; i < end; ++i) {
      Log(ctx) << "  Removed " << chunks[i]->getDebugName();
      chunks[begin]->replace(chunks[i]);
    }
  });
}

// Entry point to ICF.
void doICF(COFFLinkerContext &ctx) { ICF(ctx).run(); }

} // namespace lld::coff
