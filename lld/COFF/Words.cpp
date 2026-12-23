//===- Words.cpp ----------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What the link itself puts in the image: the words that hold addresses,
// each listed for the writer that fills it, and the bytes the link makes.
// One list per writer holds every such word, whatever made it one, and one
// placement, one run rule and one check serve them all.
//
//===----------------------------------------------------------------------===//

#include "Binding.h"
#include "COFFLinkerContext.h"
#include "Chunks.h"
#include "DLL.h"
#include "InputFiles.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "Target.h"
#include "Writer.h"
#include "lld/Common/Memory.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringMap.h"
#include "llvm/ADT/StringSet.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/Support/ConvertUTF.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/xxhash.h"

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

namespace {
// What a writer asks of its words and of the table that lists them.
struct WriterRule {
  // Adjacent words of one provider share an entry of the table.
  bool runs;
  // A zero word ends a run.
  bool terminated;
  // The partial sections that chunks of plain data holding the words move
  // to, those the program cannot write and those it can, so that the words
  // of chunks that hold one pointer each lie in runs. Where a zero word ends
  // a run, the chunks that move begin and end on a page, so that the pages
  // the writer makes writable while it binds hold nothing else.
  const char *section, *writable;
};
} // namespace

// By Writer. The loader binds a run of adjacent words with one import
// descriptor, and walks a delay-loaded DLL's run to its first zero word. The
// read-only chunks that hold the loader's words follow the import address
// tables, inside the one span of the image that it makes writable while it
// binds; writable ones end .data. Those of a DLL that loads at its first call
// end .rdata on pages of their own, which the loader opens as it binds a
// run, and hold a load thunk's address until then. Those of the image's own
// fill are a section of their own, which it alone opens.
static const WriterRule writerRules[numWriters] = {
    /* Link   */ {false, false, nullptr, nullptr},
    /* Loader */ {true, false, ".idata$5", ".data$~"},
    /* Delay  */ {true, true, ".rdata$~", nullptr},
    /* Fill   */ {false, false, ".sealed", nullptr},
    /* Kernel */ {false, false, nullptr, nullptr},
};

const char *lld::coff::getWordSection(const COFFLinkerContext &ctx,
                                      const Chunk *c) {
  // Only a section of plain data moves. One of a group, or of a section its
  // program names, keeps the place the program may walk it from. It moves for
  // the writer of its first word, among whose words its others then lie; a
  // chunk that holds none is the link's, whose words stay where they are.
  const WriterRule &rule = writerRules[size_t(ctx.wordChunks.lookup(c))];
  const uint32_t data = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  uint32_t flags = c ? c->getOutputCharacteristics() : 0;
  if (flags == data && c->getSectionName() == ".rdata")
    return rule.section;
  if (flags == (data | IMAGE_SCN_MEM_WRITE) && c->getSectionName() == ".data")
    return rule.writable;
  return nullptr;
}

uint64_t Word::getRVA() const {
  auto *sc = dyn_cast<SectionChunk>(chunk);
  return chunk->getRVA() + (sc ? mapOffset(*sc, offset) : offset);
}

uint32_t lld::coff::getRunTail(const SectionChunk &sc, uint32_t o,
                               uint32_t &pad) {
  ArrayRef<uint8_t> data = sc.getContents();
  ArrayRef<coff_relocation> rels = sc.getRelocs();
  pad = 0;
  for (uint32_t n = 0;; o += 8, ++n) {
    // The section's end: the zero is to follow it, past what is left of a
    // word.
    if (o >= data.size()) {
      pad = o + 8 - data.size();
      return n;
    }
    if (o + 8 > data.size())
      continue;
    // A relocation's field is at most a word.
    if (llvm::all_of(data.slice(o, 8), [](uint8_t b) { return !b; }) &&
        llvm::none_of(rels, [=](const coff_relocation &r) {
          return r.VirtualAddress < o + 8 && uint64_t(r.VirtualAddress) + 8 > o;
        }))
      return n;
  }
}

// The DLL that provides the import a word of a run names.
static StringRef getProvider(const Word &w) {
  return cast<DefinedImportData>(w.target)->getDLLName();
}

void lld::coff::formRuns(COFFLinkerContext &ctx) {
  unsigned size = ctx.config.wordsize;
  for (size_t k = 0; k != numWriters; ++k) {
    if (!writerRules[k].runs)
      continue;
    Words &words = ctx.words[k];
    // A chunk's place: those that keep theirs first, as the inputs have them,
    // then those that move, the writable before the read-only, each kind in
    // the order of its chunks' first words' DLLs.
    DenseMap<const Chunk *, uint32_t> places;
    // Chunks of one place keep the order of their first words, and a chunk's
    // words are in the order of their offsets, whatever the order of its
    // relocations.
    DenseMap<const Chunk *, size_t> order;
    // A chunk moves for the writer of its first word alone, and a word that
    // is exchanged is in no run, wherever it lies.
    for (const Word &w : words) {
      order.try_emplace(w.chunk, order.size());
      const char *section = ctx.wordChunks.lookup(w.chunk) == WordWriter(k)
                                ? getWordSection(ctx, w.chunk)
                                : nullptr;
      places.try_emplace(
          w.chunk, w.kind == DelayWord::Exchange ? 3 << 24
                   : section
                       ? (section == writerRules[k].writable ? 1 : 2) << 24 |
                             ctx.config.dllOrder[getProvider(w).lower()]
                       : 0);
    }
    llvm::stable_sort(words, [&](const Word &a, const Word &b) {
      return std::make_tuple(places[a.chunk], order[a.chunk], a.offset) <
             std::make_tuple(places[b.chunk], order[b.chunk], b.offset);
    });
    // Two relocations of one word are one word.
    words.erase(llvm::unique(words,
                             [](const Word &a, const Word &b) {
                               return a.chunk == b.chunk &&
                                      a.offset == b.offset;
                             }),
                words.end());
    // A run goes on at the next word of its chunk, and into the next chunk
    // where both move and the second follows the first with no padding. A
    // run that a zero word ends goes on so only from a chunk that holds no
    // other, which would count the words of both chunks as its own.
    size_t runs = 0;
    for (size_t i = 0, e = words.size(); i != e; ++i) {
      Word &w = words[i];
      w.startsRun = true;
      if (w.kind == DelayWord::Exchange)
        continue;
      // An import that the loader binds in a word needs no entry in an import
      // address table where every use of its pointer reads all of it: its
      // pointer is then the first such word that code can rely on, one the
      // program cannot write, aligned, in a section no option renames or
      // re-protects; or any such word where nothing reads the pointer.
      ImportFile *file = cast<DefinedImportData>(w.target)->file;
      uint8_t bits = file->symtab.getAux(file->impSym).demand;
      StringRef section = w.chunk->getSectionName().split('$').first;
      bool reads = (bits & Demand::Read) ||
                   (file->thunkSym &&
                    cast<ImportThunkChunk>(file->thunkSym->getChunk())->live);
      bool reliable =
          !(w.chunk->getOutputCharacteristics() & IMAGE_SCN_MEM_WRITE) &&
          !(w.offset % size) && w.chunk->getAlignment() >= size &&
          !ctx.config.merge.count(section) &&
          !ctx.config.section.count(section);
      if (k == size_t(WordWriter::Loader) && !file->inSlot &&
          !(bits & Demand::Cell) && (!reads || reliable)) {
        file->location = w.chunk;
        file->offset = w.offset;
        file->inSlot = true;
      }
      const Word *prev = i ? &words[i - 1] : nullptr;
      if (prev && getProvider(w).equals_insensitive(getProvider(*prev)))
        w.startsRun =
            prev->chunk == w.chunk
                ? w.offset != prev->offset + size
                : !places[w.chunk] || w.offset ||
                      prev->offset + size != prev->chunk->getSize() ||
                      w.chunk->getAlignment() > prev->chunk->getAlignment() ||
                      prev->chunk->getSize() % w.chunk->getAlignment() ||
                      (writerRules[k].terminated && runs != 1);
      runs = prev && prev->chunk == w.chunk ? runs + w.startsRun : 1;
    }
    // The loader counts such a run from its first word to a zero word. The
    // words before that zero which hold no address of the run are stated as
    // its tail, and a chunk that ends before any zero is followed by one,
    // unless the run goes on in the next. The chunks that move fill pages of
    // their own.
    Chunk *first = nullptr, *last = nullptr;
    for (size_t i = 0, run = 0, e = words.size();
         writerRules[k].terminated && i != e; ++i) {
      const Word &w = words[i];
      if (w.kind == DelayWord::Exchange)
        break;
      if (w.startsRun)
        run = i;
      if (places[w.chunk]) {
        first = first ? first : w.chunk;
        last = w.chunk;
      }
      if (i + 1 != e && !words[i + 1].startsRun)
        continue;
      uint32_t pad;
      words[run].tail =
          getRunTail(*cast<SectionChunk>(w.chunk), w.offset + size, pad);
      if (pad && (i + 1 == e || words[i + 1].chunk != w.chunk))
        cast<SectionChunk>(w.chunk)->allocateAux().pads.push_back(make<Blob>(
            ctx, w.chunk->getSectionName(), w.chunk->getOutputCharacteristics(),
            SmallVector<uint8_t, 16>(pad), 1));
    }
    if (first) {
      first->setAlignment(std::max(0x1000u, first->getAlignment()));
      cast<SectionChunk>(last)->allocateAux().pads.push_back(make<Blob>(
          ctx, last->getSectionName(), last->getOutputCharacteristics(),
          ArrayRef<uint8_t>(), 0x1000));
    }
  }
}

void lld::coff::placeCells(COFFLinkerContext &ctx) {
  for (Word &w : ctx.words[size_t(WordWriter::Fill)])
    if (!w.chunk) {
      ImportFile *file = cast<DefinedImportData>(w.target)->file;
      w.chunk = file->location;
      w.offset = file->offset;
    }
}

void lld::coff::checkWords(COFFLinkerContext &ctx, uint64_t begin,
                           uint64_t end) {
  unsigned size = ctx.config.wordsize;
  // The kernel writes a branch's distance as it finds it, with no check that
  // the distance fits.
  if (ctx.config.machine == ARM64)
    for (const Selection &sel : ctx.selections)
      for (auto [c, body] : zip_equal(sel.candidates, sel.bodies)) {
        int64_t to = body->getRVA();
        for (const Word &w : ctx.words[size_t(WordWriter::Kernel)])
          if (w.target == sel.body && !isInt<28>(to - int64_t(w.getRVA())))
            Err(ctx) << "function override " << sel.body << ": candidate " << c
                     << " is out of range of the branch at RVA 0x"
                     << utohexstr(w.getRVA());
      }
  for (size_t k = 0; k != size_t(WordWriter::Kernel); ++k) {
    const WriterRule &rule = writerRules[k];
    ArrayRef<Word> words = ctx.words[k];
    for (size_t i = 0, e = words.size(); i != e; ++i) {
      const Word &w = words[i];
      OutputSection *os = ctx.getOutputSection(w.chunk);
      uint32_t flags = os ? os->header.Characteristics : 0;
      uint64_t rva = w.getRVA();
      StringRef fault;
      auto *sc = dyn_cast<SectionChunk>(w.chunk);
      const SectionAux *pads = sc ? sc->getAux() : nullptr;
      if (ctx.typedImage && sc && isTlsChunk(sc) && !(pads && pads->tlsOffset))
        fault = "lies in the loader's thread-local template, which threads "
                "copy before the image's fill runs";
      // The fill writes a word of the image's template as a word, which the
      // registration then copies into every thread.
      else if (k == size_t(WordWriter::Fill) && pads && pads->tlsOffset &&
               (*pads->tlsOffset + w.offset) % 8)
        fault = "lies at an offset from the start of the thread-local "
                "template that is not a multiple of 8 bytes";
      else if (!os ||
               (flags & (IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_DISCARDABLE)))
        fault = "lies in a section that is code or is discarded, where "
                "nothing can write it";
      else if (k == size_t(WordWriter::Loader) &&
               !(flags & IMAGE_SCN_MEM_WRITE) &&
               (rva < begin || rva + size > end))
        fault = "lies in a read-only section outside the import address "
                "table, where the loader cannot write it; keep its section "
                "apart from /merge and /section, or make it writable";
      else if (rule.runs && !w.startsRun && rva != words[i - 1].getRVA() + size)
        fault = "does not follow the word before it in its run";
      else if (rule.terminated && bool(flags & IMAGE_SCN_MEM_WRITE) !=
                                      (w.kind == DelayWord::Exchange))
        fault = w.kind == DelayWord::Exchange
                    ? "lies in a read-only section, where nothing can "
                      "exchange it for the address once its DLL has loaded; "
                      "keep its section apart from /merge and /section"
                    : "lies in a section the program can write, where the "
                      "loader binds no run; keep its section apart from "
                      "/merge and /section";
      // The zero that ends a chunk's last run lies right after the chunk.
      if (fault.empty() && rule.terminated && pads && !pads->pads.empty() &&
          (i + 1 == e || words[i + 1].chunk != w.chunk) &&
          pads->pads.front()->getSize() &&
          pads->pads.front()->getRVA() !=
              w.chunk->getRVA() + w.chunk->getSize())
        fault = "ends a run that the zero word after its section does not "
                "follow";
      // Code reads a pointer that left the tables from its word, which merged
      // sections and options decide the place of only now.
      ImportFile *file = k == size_t(WordWriter::Loader)
                             ? cast<DefinedImportData>(w.target)->file
                             : nullptr;
      if (fault.empty() && file && file->inSlot && file->location == w.chunk &&
          file->offset == w.offset &&
          (file->symtab.getAux(file->impSym).demand & Demand::Read) &&
          ((flags & IMAGE_SCN_MEM_WRITE) || rva % size))
        fault = "is the only pointer to it that code reads, but is writable "
                "or misaligned; keep its section apart from /merge and "
                "/section";
      // A word of an object is told where its object has it.
      if (!fault.empty() && sc)
        Err(ctx) << sc->file << ": " << sc->getSectionName() << "+0x"
                 << utohexstr(w.offset)
                 << ": the word, which holds the address of " << w.target
                 << ", " << fault;
      else if (!fault.empty())
        Err(ctx) << "the word at RVA 0x" << utohexstr(rva)
                 << ", which holds the address of " << w.target << ", "
                 << fault;
    }
  }
}

// The list opens with the numbers of ranges, of cells, of words and of name
// words, the bounds of the section of what the fill writes in read-only
// memory, a DLL's entry for itself in its own table of what it keeps, and
// the number of pointers to vague entities.
// Then come the ranges, each the first to the last word of a read-only
// section that the fill opens around its stores, and the words, 16 bytes
// each: the word, its source with its kind in the low bits of that 8-aligned
// address, and its addend. A cell has no source: it states its kind and use,
// the top of its entity's key, the image's own entry for the entity and,
// above that, the image's own instance where the cell is the image's pointer
// to it, or the name that a name word holds; a resolver's word whether it
// waits for the others to be in place. The words are in the order the
// fill computes them: the pointers to vague entities, the name words, the
// other cells, imports bound by name, what a function returns, thread-local
// offsets that those decide, values and addresses, and last what resolvers
// return, which may read any of them, each kind by address.
void lld::coff::writeFillList(COFFLinkerContext &ctx) {
  if (!ctx.fillList)
    return;
  Words &words = ctx.words[size_t(WordWriter::Fill)];
  static const uint8_t rank[] = {5, 4, 2, 1, 0, 3, 6, 4};
  llvm::sort(words, [](const Word &a, const Word &b) {
    return std::make_tuple(rank[a.kind & 7], a.kind, a.getRVA()) <
           std::make_tuple(rank[b.kind & 7], b.kind, b.getRVA());
  });
  // An import's pointer that came to lie in a word of data is that word's
  // cell.
  words.erase(llvm::unique(words,
                           [](const Word &a, const Word &b) {
                             return (a.kind & 7) == FillWord::Cell &&
                                    a.kind == b.kind &&
                                    a.getRVA() == b.getRVA();
                           }),
              words.end());
  // The fill gives whole pages a protection, which only a section that
  // begins on a page of its own stands.
  OutputSection *sealed =
      ctx.fillDone ? ctx.getOutputSection(ctx.fillDone) : nullptr;
  if (sealed && ctx.config.align < 0x1000)
    Err(ctx) << "/align:" << ctx.config.align
             << ": the image writes read-only data as it starts, a page at a "
                "time, so its sections are aligned to 4096 bytes or more";
  MapVector<OutputSection *, std::pair<uint32_t, uint32_t>> ranges;
  uint32_t cells = 0, nameWords = 0, vague = 0;
  for (const Word &w : words) {
    cells += (w.kind & 7) == FillWord::Cell;
    nameWords += w.kind == FillWord::NameCell;
    vague += w.kind == FillWord::VagueCell;
    OutputSection *os = ctx.getOutputSection(w.chunk);
    if (!os || os == sealed ||
        (os->header.Characteristics & IMAGE_SCN_MEM_WRITE))
      continue;
    uint32_t rva = w.getRVA();
    auto it = ranges.try_emplace(os, rva, rva).first;
    it->second = {std::min(it->second.first, rva),
                  std::max(it->second.second, rva + 8)};
  }
  // A resolver runs before the fill's other words are in place, and its word
  // commits with theirs, unless code it can reach reads one of them: a call's
  // cell, which reaches what the program chose either way, aside. The walk
  // ends at another image, whose own fill has run.
  DenseSet<const Chunk *> written;
  for (const Word &w : words)
    if (w.kind != FillWord::CallCell)
      written.insert(w.chunk);
  for (Word &w : words) {
    if (w.kind != FillWord::Resolver)
      continue;
    Defined *resolver =
        cast<DefinedLocalImport>(w.target)->getChunk()->getTarget();
    SmallVector<Chunk *, 16> work = {resolver->getChunk()};
    DenseSet<const Chunk *> seen = {work.front()};
    while (!work.empty() && !w.addend) {
      auto *sc = dyn_cast_or_null<SectionChunk>(work.pop_back_val());
      if (!sc)
        continue;
      const SectionAux *aux = sc->getAux();
      ArrayRef<coff_relocation> rels = sc->getRelocs();
      for (size_t i = 0; i != rels.size() && !w.addend; ++i) {
        Symbol *t = aux && i < aux->relocs.size() ? aux->relocs[i].sym
                                                  : sc->getRelocTarget(rels[i]);
        // A pointer of the link's own reaches what it points to, and an
        // import's entry is the word that holds it.
        auto *li = dyn_cast_or_null<DefinedLocalImport>(t);
        auto *d =
            li ? li->getChunk()->getTarget() : dyn_cast_or_null<Defined>(t);
        w.addend = (li && written.count(li->getChunk())) ||
                   (d && written.count(d->getChunk()));
        if (d && seen.insert(d->getChunk()).second)
          work.push_back(d->getChunk());
      }
    }
  }
  uint8_t *list = ctx.fillList->data.data();
  uint64_t names = ctx.fillList->getRVA() + ctx.fillNames;
  assert(32 + 8 * ranges.size() + 16 * words.size() <= ctx.fillNames &&
         "more ranges than sections of fill words");
  write32le(list, ranges.size());
  write32le(list + 4, cells);
  write32le(list + 8, words.size());
  write32le(list + 12, nameWords);
  write32le(list + 16, sealed ? sealed->getRVA() : 0);
  write32le(list + 20, sealed ? sealed->getVirtualSize() : 0);
  if (ctx.config.dll && ctx.offerTable && ctx.offerSelf)
    write32le(list + 24, ctx.offerTable->getRVA() + ctx.offerSelf);
  write32le(list + 28, vague);
  list += 32;
  for (auto &[os, range] : ranges) {
    write32le(list, range.first);
    write32le(list + 4, range.second - range.first);
    list += 8;
  }
  for (const Word &w : words) {
    uint64_t source = 0, addend = w.addend;
    auto *own = dyn_cast<DefinedLocalImport>(w.target);
    if (w.kind == FillWord::Import) {
      // An import that the fill binds has no source, and the places of its
      // names are counted from where the names begin.
      uint64_t where = addend >> 32;
      addend = (where < 2 ? where : names + where - 2) << 32 |
               (names + uint32_t(addend));
    } else if (w.kind >= FillWord::CallCell) {
      // A default's cell states its slot, which an import's cell holds, and
      // the image's own the RVA of the default, which it holds until the fill
      // writes it.
      Defined *x = own ? own->getChunk()->getTarget() : nullptr;
      int slot = x ? ctx.symtab.getAux(x).slot : int(w.addend);
      source = uint64_t(slot) << 8;
      addend = x ? x->getRVA() : 0;
    } else if ((w.kind & 7) == FillWord::Cell) {
      uint32_t entry = ctx.symtab.getAux(w.target).offerEntry;
      Symbol *held =
          own ? own->getChunk()->getTarget()
          : w.kind == FillWord::NameCell
              ? ctx.symtab.find(
                    ("_ZTS" + w.target->getName().drop_front(strlen("_ZTI")))
                        .str())
              : nullptr;
      source = read64le(ctx.offerTable->data.data() + entry) >> 40 << 8;
      addend = (held ? cast<Defined>(held)->getRVA() : 0) << 32 |
               (ctx.offerTable->getRVA() + entry);
    } else {
      source = cast<Defined>(w.target)->getRVA();
      if (source % 8)
        Err(ctx) << "the word at RVA 0x" << utohexstr(w.getRVA())
                 << " is computed as the image starts from " << w.target
                 << ", which is not aligned to 8 bytes";
    }
    write32le(list, w.getRVA());
    write32le(list + 4, source | w.kind);
    write64le(list + 8, addend);
    list += 16;
  }
}

std::vector<uint8_t> lld::coff::makeSelections(const COFFLinkerContext &ctx) {
  // The entries' size, the entries, then the diagrams, each held once, which
  // entries whose diagrams are alike share.
  std::vector<uint8_t> out(4), diagrams;
  StringMap<uint32_t> placed;
  uint8_t type = ctx.config.machine == AMD64
                     ? IMAGE_FUNCTION_OVERRIDE_X64_REL32
                     : IMAGE_FUNCTION_OVERRIDE_ARM64_BRANCH26;
  for (const Selection &sel : ctx.selections) {
    if (!sel.body->isLive())
      continue;
    std::vector<Baserel> sites;
    for (const Word &w : ctx.words[size_t(WordWriter::Kernel)])
      if (w.target == sel.body)
        sites.emplace_back(w.getRVA(), type);
    llvm::sort(sites, [](const Baserel &a, const Baserel &b) {
      return a.rva < b.rva;
    });
    // Windows refuses every entry of an image where one has no site.
    if (sites.empty())
      continue;
    auto [at, added] =
        placed.try_emplace(toStringRef(sel.diagram), diagrams.size());
    if (added)
      llvm::append_range(diagrams, sel.diagram);
    // The body, its diagram, its candidates and its sites, by page as base
    // relocations are.
    size_t entry = out.size(), blocks = entry + 16 + 4 * sel.candidates.size();
    out.resize(blocks);
    write32le(&out[entry], sel.body->getRVA());
    write32le(&out[entry + 4], at->second);
    write32le(&out[entry + 8], 4 * sel.candidates.size());
    for (size_t i = 0; i != sel.candidates.size(); ++i)
      write32le(&out[entry + 16 + 4 * i], sel.bodies[i]->getRVA());
    for (size_t i = 0, j = 0; i != sites.size(); i = j) {
      uint32_t page = sites[i].rva & ~uint32_t(0xfff);
      while (j != sites.size() && (sites[j].rva & ~uint32_t(0xfff)) == page)
        ++j;
      BaserelChunk block(page, &sites[i], sites.data() + j);
      size_t from = out.size();
      out.resize(from + block.getSize());
      block.writeTo(&out[from]);
    }
    write32le(&out[entry + 12], out.size() - blocks);
  }
  if (out.size() == 4)
    return {};
  write32le(out.data(), out.size() - 4);
  llvm::append_range(out, diagrams);
  return out;
}

// The table opens with its magic, the logarithm of its bucket count, its
// entry count and a word whose first bit says that an entry is a type_info
// object's. Its entries are in the order of their keys, the hash of each
// name, which only the link computes: the key, the name, the instance or
// the word that holds its address, the size, the flags and the logarithm of
// the alignment. Then come the buckets, each the index of the first entry
// whose key's top bits are its own or more, and one more that ends the
// last; and the names that nothing else in the image holds, which an
// import's entry of its name in the import tables does, and the export
// table for what the image exports.
Blob *lld::coff::makeOfferTable(COFFLinkerContext &ctx) {
  if (!ctx.self)
    return nullptr;
  std::vector<std::pair<uint64_t, size_t>> order;
  for (size_t i = 0; i != ctx.offers.size(); ++i)
    order.push_back({xxh3_64bits(ctx.offers[i].first.Name), i});
  llvm::sort(order);
  size_t n = order.size();
  unsigned log2 = n ? Log2_64_Ceil(n) : 0;
  uint32_t names = 16 + 24 * n + 4 * ((1u << log2) + 1);
  Blob *table = make<Blob>(ctx, ".rdata",
                           IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
                           SmallVector<uint8_t, 0>(names), 8);
  uint16_t rva = getTarget(ctx.config.machine).rvaRel;
  // The exports are in the order of the names they are exported by.
  ArrayRef<Export> exports = ctx.symtab.exports;
  SmallString<0> held;
  bool descriptors = false;
  uint32_t overrides = 0;
  for (size_t k = 0; k != n; ++k) {
    const auto &[e, at] = ctx.offers[order[k].second];
    uint32_t entry = 16 + 24 * k;
    uint8_t *buf = table->data.data() + entry;
    if (k && order[k].first == order[k - 1].first &&
        e.Name != ctx.offers[order[k - 1].second].first.Name)
      Err(ctx) << e.Name << " and "
               << ctx.offers[order[k - 1].second].first.Name
               << " have one key in the offer table; rename one of the two";
    auto *imp = dyn_cast_or_null<DefinedImportData>(at);
    const Export *exported =
        llvm::partition_point(exports, [name = e.Name](const Export &x) {
          return x.exportName < name;
        });
    if (imp && imp->file->hintName && imp->getExternalName() == e.Name) {
      table->fixups.push_back(
          {entry + 8, rva, nullptr, imp->file->hintName, 2});
    } else if (exported != exports.end() && exported->exportName == e.Name &&
               exported->nameChunk) {
      table->fixups.push_back({entry + 8, rva, nullptr, exported->nameChunk});
    } else {
      table->fixups.push_back(
          {entry + 8, rva, nullptr, table, int64_t(names + held.size())});
      held += e.Name;
      held += '\0';
    }
    if (at)
      table->fixups.push_back({entry + 12, rva, at});
    write64le(buf, order[k].first);
    write32le(buf + 16, e.Size);
    write16le(buf + 20, e.Flags);
    buf[22] = e.Log2Align;
    descriptors |= bool(e.Flags & LinkImageEntityDescriptor);
    overrides += bool(e.Flags & LinkImageEntityOverride);
    (at ? ctx.symtab.symAux[at].offerEntry : ctx.offerSelf) = entry;
  }
  uint8_t *buf = table->data.data();
  write32le(buf, OfferTableMagic);
  write32le(buf + 4, log2);
  write32le(buf + 8, n);
  write32le(buf + 12, descriptors ? OfferTableDescriptors : 0);
  for (size_t b = 0, k = 0; b <= size_t(1) << log2; ++b) {
    while (k != n && (order[k].first >> 1 >> (63 - log2)) < b)
      ++k;
    write32le(buf + 16 + 24 * n + 4 * b, k);
  }
  table->data.append(held.begin(), held.end());
  // The anchor names the table and counts its replacements by name.
  if (Blob *anchor = ctx.overrideAnchor) {
    anchor->fixups.push_back({12, rva, nullptr, table});
    write32le(anchor->data.data() + 16, overrides);
  }
  return ctx.offerTable = table;
}

Blob::Blob(COFFLinkerContext &ctx, StringRef section, uint32_t characteristics,
           ArrayRef<uint8_t> bytes, uint32_t align)
    : data(bytes.begin(), bytes.end()), ctx(ctx), section(section),
      characteristics(characteristics) {
  setAlignment(align);
}

MachineTypes Blob::getMachine() const { return ctx.config.machine; }

Blob *lld::coff::getBlob(COFFLinkerContext &ctx, StringRef section,
                         uint32_t characteristics, ArrayRef<uint8_t> bytes,
                         ArrayRef<Fixup> fixups, uint32_t align) {
  hash_code hash = hash_combine(section, characteristics,
                                hash_combine_range(bytes.begin(), bytes.end()));
  for (const Fixup &f : fixups)
    hash = hash_combine(hash, f.offset, f.type, f.sym, f.chunk, f.addend);
  SmallVector<Blob *, 1> &same = ctx.sharedBlobs[hash];
  for (Blob *blob : same)
    if (blob->getSectionName() == section &&
        blob->getOutputCharacteristics() == characteristics &&
        ArrayRef<uint8_t>(blob->data) == bytes &&
        ArrayRef<Fixup>(blob->fixups) == fixups)
      return blob;
  Blob *blob = make<Blob>(ctx, section, characteristics, bytes, align);
  blob->fixups.assign(fixups.begin(), fixups.end());
  same.push_back(blob);
  ctx.blobs.push_back(blob);
  return blob;
}

void Blob::writeTo(uint8_t *buf) const {
  memcpy(buf + leftOut, data.data() + leftOut, data.size() - leftOut);
  // A section-relative value is of a thread-local, its offset in its
  // template, the image's or the loader's, as a relocation's is.
  for (const Fixup &f : fixups) {
    uint64_t v = getFixupRVA(f);
    if (getRelocRow(ctx.config.machine, f.type)->Expr == RelocExpr::SecRel) {
      auto *sc =
          dyn_cast_or_null<SectionChunk>(cast<Defined>(f.sym)->getChunk());
      const SectionAux *aux = sc ? sc->getAux() : nullptr;
      std::optional<uint64_t> start = getLoaderTlsStart(ctx, v);
      v = aux && aux->tlsOffset ? getConstant(ctx, f.sym)
          : start               ? v - *start
          : sc                  ? v - ctx.getOutputSection(sc)->getRVA()
                                : v;
    }
    if (!applyValue(ctx.config.machine, buf + f.offset, f.type, v,
                    getRVA() + f.offset, ctx.config.imageBase))
      Err(ctx) << getSectionName() << "+0x" << utohexstr(f.offset) << ": "
               << getRelocRow(ctx.config.machine, f.type)->Name
               << " relocation in code the link makes is out of range";
  }
}

void Blob::getBaserels(std::vector<Baserel> *res) {
  // A field of an absolute value holds no address for the loader to adjust.
  for (const Fixup &f : fixups)
    if (getRelocRow(ctx.config.machine, f.type)->has(RelocFlag::Based) &&
        !isa_and_nonnull<DefinedAbsolute>(f.sym))
      res->emplace_back(getRVA() + f.offset, ctx.config.machine);
}

static void makeGuards(COFFLinkerContext &ctx) {
  // A DLL that a word waits on has a gate, which its list of words ends with,
  // and a site that waits on DLLs runs their gates first: in its own bytes
  // where it holds the tests, with or without a guard that those reach, and
  // else in a guard that it reaches in place of its target. A site whose
  // instruction went needs none, and takes the forms of one that waits on
  // nothing.
  for (const Word &word : ctx.words[size_t(WordWriter::Delay)])
    getDelayGate(ctx, cast<DefinedImportData>(word.target)->file);
  for (auto [sc, i] : ctx.guarded) {
    Relocation &r = sc->getAux()->relocs[i];
    if (!r.gates)
      continue;
    Symbol *guard = nullptr;
    if (!r.is(Mode::Dead) && !r.is(Mode::None)) {
      // The gates are those of the target's import's DLL, or of the DLLs
      // whose loading gives the words of the section that defines it, and
      // are found once for all the sites of a target.
      SymbolAux &wait = sc->file->symtab.symAux[r.sym];
      Facet f = wait.gates.empty()
                    ? bind(sc->file->symtab, r.sym, Need::Address)
                    : Facet();
      if (auto *imp = dyn_cast_or_null<DefinedImportData>(f.cell))
        wait.gates.push_back(getDelayGate(ctx, imp->file));
      else if (f.here)
        for (const ImportFile *file :
             cast<SectionChunk>(f.here->getChunk())->getAux()->delayDlls)
          wait.gates.push_back(getDelayGate(ctx, file));
      guard = getTarget(sc->getMachine()).makeGuard(ctx, *sc, i, wait.gates);
      SymbolAux *guardAux =
          guard && guard != r.sym ? &sc->file->symtab.symAux[guard] : nullptr;
      if (guardAux && guardAux->gates.empty()) {
        guardAux->gates = wait.gates;
        guardAux->guarded = r.sym;
      }
    }
    if (guard)
      r.sym = guard;
    else
      r.gates = r.rung = 0;
  }
}

void lld::coff::provide(COFFLinkerContext &ctx) {
  limitGrowth(ctx);
  // What a root names is held as what a site demands is.
  SymbolTable &symtab = ctx.symtab;
  for (Symbol *root : ctx.config.gcroot)
    symtab.symAux[root].demand |= Demand::Cell | Demand::Stub;
  // An executable whose template holds a word the fill writes holds its
  // place word, through which the fill registers it again once the word is
  // written, so that every thread then holds it.
  if (!ctx.config.dll && ctx.tlsPlaceWord)
    for (const Word &w : ctx.words[size_t(WordWriter::Fill)])
      if (auto *sc = dyn_cast_or_null<SectionChunk>(w.chunk);
          sc && sc->getAux() && sc->getAux()->tlsOffset) {
        symtab.symAux[ctx.tlsPlaceWord].demand |= Demand::Cell;
        break;
      }
  // What the link makes for a name is in the image where something names
  // it, as is what that names in turn; and the link's own pointer names
  // what it points to.
  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  Words &filled = ctx.words[size_t(WordWriter::Fill)];
  SmallVector<Symbol *, 0> named;
  SmallVector<std::pair<Symbol *, SymbolAux *>, 0> held;
  for (auto &[sym, aux] : symtab.symAux)
    if (aux.demand)
      named.push_back(sym);
  for (size_t i = 0; i != named.size(); ++i) {
    SymbolAux &aux = symtab.symAux[named[i]];
    if (aux.isMade())
      held.push_back({named[i], &aux});
    for (Symbol *name : aux.names) {
      uint8_t &bits = symtab.symAux[name].demand;
      if (!bits)
        named.push_back(name);
      bits |= Demand::Cell | Demand::Read;
    }
    if (auto *pointer = dyn_cast<DefinedLocalImport>(named[i])) {
      uint8_t &bits = symtab.symAux[pointer->getChunk()->getTarget()].demand;
      if (!bits)
        named.push_back(pointer->getChunk()->getTarget());
      bits |= Demand::Cell;
    }
  }
  llvm::sort(held, [](const auto &a, const auto &b) {
    return std::make_pair(a.second->rank, a.first->getName()) <
           std::make_pair(b.second->rank, b.first->getName());
  });
  Blob *first = nullptr;
  for (auto [sym, made] : held) {
    if (made->fault)
      Err(ctx) << made->fault;
    llvm::append_range(filled, made->words);
    if (made->blob)
      ctx.blobs.push_back(made->blob);
    if (!made->rank)
      first = made->blob;
  }
  // Those are the symbols that something demands: an import's entry, its
  // stub, the link's own pointers and compilers' cells are in the image for
  // the sites that still read them, whatever referred to them before.
  for (Symbol *sym : named) {
    uint8_t bits = symtab.symAux[sym].demand;
    if (auto *thunk = dyn_cast<DefinedImportThunk>(sym)) {
      // A stub reads its import's entry.
      cast<ImportThunkChunk>(thunk->getChunk())->live = true;
      thunk->wrappedSym->file->live = true;
    } else if (auto *imp = dyn_cast<DefinedImportData>(sym)) {
      imp->file->live |=
          bool(bits & (Demand::Cell | Demand::Read | Demand::InWord));
    } else if (auto *li = dyn_cast<DefinedLocalImport>(sym)) {
      li->getChunk()->live = true;
    } else if (symtab.getAux(sym).pointerCell) {
      cast<DefinedRegular>(sym)->getChunk()->live = true;
    }
  }
  // What a DLL imports of an entity that its provider reaches so that
  // another image's instance may stand for it follows the program's choice
  // too, as what it imports of an overridable default does: the import's
  // pointer, and each word of data that the loader binds with the import, is
  // a cell; the image's table names an entity's pointer, and the pointer of
  // the second import of a default, which its calls read, takes what they
  // reach.
  Words &loaded = ctx.words[size_t(WordWriter::Loader)];
  for (ImportFile *file : ctx.importFileInstances) {
    // An import named only through addresses inside it is not in the image,
    // and its symbol lies where the scan found the first of them; one the
    // image keeps lies at the start of its entry until a word takes its place.
    if (file->live)
      file->offset = 0;
    if (!ctx.config.dll || !file->live ||
        file->getWriter() != WordWriter::Loader)
      continue;
    StringRef name = file->impSym->getName().substr(strlen("__imp_"));
    const COFFLinkImage::Entity *kept = file->getKept(name);
    bool vague = kept && (kept->Flags & LinkImageEntityPreemptible) &&
                 !(kept->Flags & LinkImageEntityDescriptor);
    int slot = file->symtab.findOverrideSlot(file->externalName);
    if (!vague && slot < 0)
      continue;
    uint8_t kind = vague ? FillWord::VagueCell
                   : file->impSym->getName().contains(LinkOverrideCallPrefix)
                       ? FillWord::CallCell
                       : FillWord::AddressCell;
    if (vague) {
      COFFLinkImage::Entity entry = *kept;
      entry.Flags |= LinkImageEntityIndirect;
      ctx.offers.push_back({entry, file->impSym});
    }
    // A default's cell holds its slot until the list is written. Its
    // import's entry is a cell only where more than the words that the
    // loader binds in place read it. A word of the thread-local template is
    // a default's cell too, which the fill writes before the registration
    // that copies the template; a vague entity's stays the loader's.
    if (vague || ((file->symtab.getAux(file->impSym).demand |
                   file->symtab.getAux(file->thunkSym).demand) &
                  ~(Demand::Named | Demand::InWord)))
      filled.push_back({nullptr, 0, file->impSym, slot, kind});
    for (size_t i = 0, e = loaded.size(); i != e; ++i)
      if (loaded[i].target == file->impSym &&
          (!vague || !isTlsChunk(loaded[i].chunk)))
        filled.push_back(
            {loaded[i].chunk, loaded[i].offset, file->impSym, slot, kind});
  }
  // A word's chunk goes where its writer's words lie.
  for (size_t w = 0; w != numWriters; ++w)
    for (const Word &word : ctx.words[w])
      if (word.chunk)
        ctx.wordChunks.try_emplace(word.chunk, WordWriter(w));
  // What the image's own fill computes it is told of in a list, sized here
  // with room for a range for each section of read-only words that stays
  // where it is; and where it writes read-only memory at all, a word that it
  // sets once it has opens the section of what it writes.
  // The pointer of an import that the fill binds by name is a word of its
  // own section, in place of an entry of an import address table. The
  // list's entry for it states the import's name and where to look for it:
  // 0 in the executable that loads the image, 1 the same for a weak import,
  // and else the name of the weak import's DLL, as the loader takes names.
  // The names follow the list, which the entry counts their places from
  // until the list has its own.
  SmallVector<uint8_t, 0> names;
  StringMap<uint32_t> dlls;
  for (ImportFile *file : ctx.importFileInstances) {
    if (!file->live || file->getWriter() != WordWriter::Fill)
      continue;
    if (file->externalName.empty())
      Err(ctx) << file->impSym << ", imported from " << file->dllName
               << " by ordinal, is bound by name as the image starts; import "
                  "it by name";
    uint64_t where = file->weak;
    SmallVector<UTF16, 32> wide;
    if (!file->isHost() && !convertUTF8ToUTF16String(file->dllName, wide))
      Err(ctx) << "the name of " << file->dllName << " is not UTF-8";
    if (!file->isHost()) {
      // A name of 16-bit units begins at an even offset.
      names.resize(alignTo(names.size(), 2));
      auto [it, added] = dlls.try_emplace(file->dllName, names.size() + 2);
      where = it->second;
      wide.push_back(0);
      if (added)
        names.append(reinterpret_cast<const uint8_t *>(wide.begin()),
                     reinterpret_cast<const uint8_t *>(wide.end()));
    }
    Blob *pointer =
        make<Blob>(ctx, ".sealed", rdata, SmallVector<uint8_t, 8>(8), 8);
    file->location = pointer;
    ctx.blobs.push_back(pointer);
    filled.push_back({pointer, 0, file->impSym,
                      int64_t(where << 32 | names.size()), FillWord::Import});
    names.append(file->externalName.bytes_begin(),
                 file->externalName.bytes_end());
    names.push_back(0);
  }
  // An import's pointer lies with the import address tables, which begin
  // the image's read-only data. A chunk that moves for its first word lies
  // where that word's writer puts it.
  StringSet<> kept;
  bool moved = false;
  for (const Word &word : filled) {
    const char *to = word.chunk ? getWordSection(ctx, word.chunk) : ".rdata";
    StringRef name = to ? StringRef(to) : word.chunk->getSectionName();
    if (name == ".sealed")
      moved = true;
    else if (!word.chunk ||
             !(word.chunk->getOutputCharacteristics() & IMAGE_SCN_MEM_WRITE))
      kept.insert(name.split('$').first);
  }
  // The runtime looks for what lies first in .sealed past the word a fill
  // sets, whose place an image with no fill leaves empty.
  bool seals = moved || !kept.empty();
  if (seals || (first && first->getSectionName() == ".sealed"))
    ctx.blobs.insert(
        ctx.blobs.begin(),
        make<Blob>(ctx, ".sealed", rdata, SmallVector<uint8_t, 8>(8), 8));
  if (seals)
    ctx.fillDone = ctx.blobs.front();
  if (!filled.empty()) {
    ctx.fillList = make<Blob>(
        ctx, ".rdata", rdata,
        SmallVector<uint8_t, 0>(32 + 8 * kept.size() + 16 * filled.size()), 8);
    ctx.fillNames = ctx.fillList->data.size();
    ctx.fillList->data.append(names.begin(), names.end());
    ctx.blobs.push_back(ctx.fillList);
    replaceSymbol<DefinedSynthetic>(ctx.symtab.find("__llvm_fill_list"),
                                    "__llvm_fill_list", ctx.fillList);
  }
  makeGuards(ctx);
}
