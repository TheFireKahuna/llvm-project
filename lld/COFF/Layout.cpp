//===- Layout.cpp ---------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// The size of each site, and the writing of a scanned section. A site's mode
// gives it encodings, smallest first; the layout starts each at its smallest
// and climbs to the next while one does not reach, so sizes only grow and the
// passes end. Layout knows sizes and distances, and no site's form.
//
//===----------------------------------------------------------------------===//

#include "Binding.h"
#include "COFFLinkerContext.h"
#include "InputFiles.h"
#include "Symbols.h"
#include "Target.h"
#include "Writer.h"
#include "lld/Common/Memory.h"
#include "lld/Common/Relaxation.h"
#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/MC/MCWin64EH.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Parallel.h"
#include "llvm/Support/xxhash.h"
#include <atomic>

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

// The padding that the padding span of index asks for at pos, an offset in a
// section aligned to at least it: to its alignment, bits 0 to 4, unless that
// skips more than its most, bits 9 to 20, or, where it keeps a boundary out
// of the span after it, bit 21, of the bytes of bits 22 to 26 less those the
// span lost, that span would neither cross a boundary nor end on one. A
// loop's padding, bit 27, is the object's.
static uint32_t getAlignPadding(uint32_t index, uint64_t pos, int shrink = 0) {
  unsigned log2 = index & 31, most = index >> 9 & 0xfff;
  unsigned span = (index >> 22 & 31) - shrink;
  if (index >> 27 & 1)
    return span;
  uint64_t mask = (uint64_t(1) << log2) - 1;
  uint32_t pad = -pos & mask;
  if (index >> 21 & 1)
    return span && (pos >> log2 != (pos + span - 1) >> log2 ||
                    !((pos + span) & mask))
               ? pad
               : 0;
  return most && pad > most ? 0 : pad;
}

// Bars a section from the places within a 64-byte line, 0, 16, 32 and 48
// bytes into it, at which a loop of size bytes that the layout leaves at
// begin would cross a line, behind the least padding, of at most most, that
// leaves the section a place. Returns the padding.
static unsigned keepLoop(unsigned &barred, uint64_t begin, unsigned size,
                         unsigned most) {
  for (unsigned pad = 0;; ++pad) {
    unsigned places = barred;
    for (uint64_t i = 0, at = begin + pad; i != 4; ++i, at += 16)
      places |= (at / 64 != (at + size - 1) / 64) << i;
    if (places != 15 || pad == most) {
      barred = places;
      return pad;
    }
  }
}

namespace {
// A pass over the loops that a section's object lists for a line to keep:
// where the last began in the object, and of the one the pass is in, where
// it begins as laid out and where it ends in the object.
struct LoopWalk {
  const uint8_t *at, *end;
  unsigned barred;
  uint32_t begin = 0, loopEnd = 0;
  int64_t laidOut = -1;
};
} // namespace

// Bars by the listed loops that end before offset, each where the removed
// bytes gone before it leave it and as long as those gone in it leave it,
// and which take no padding.
static void keepLoops(LoopWalk &walk, uint32_t offset, int64_t removed) {
  for (unsigned n;; walk.at += n) {
    if (walk.laidOut >= 0 && walk.loopEnd <= offset) {
      keepLoop(walk.barred, walk.laidOut, walk.loopEnd - removed - walk.laidOut,
               0);
      walk.laidOut = -1;
    }
    if (walk.laidOut >= 0 || walk.at == walk.end)
      return;
    uint64_t head = decodeULEB128(walk.at, &n, walk.end);
    if (walk.begin + (head >> 5) >= offset)
      return;
    walk.begin += head >> 5;
    walk.laidOut = walk.begin - removed;
    walk.loopEnd = walk.begin + (head & 31) + 1;
  }
}

// The RVA of what r, the site of rel in sc, reaches, and 0 for one that
// reaches nothing in the image. A load reaches what the lea after it, of a
// constant from the load's register, formed, where the scan left that lea
// dead. A jump that its section's spans state goes to the point of the
// section that its entry holds, which lies where the layout leaves it. Any
// other jump goes to its symbol and addend, the point the link's form of it
// reaches.
static uint64_t getTargetRVA(const SectionChunk &sc, const coff_relocation &rel,
                             const Relocation &r) {
  bool jump = getRelocFamily(r.type) == IMAGE_REL_LLVM_JUMP;
  if (jump && isOwnEntry(rel))
    return sc.getRVA() + mapOffset(sc, rel.SymbolTableIndex & ~OwnEntry);
  auto *d = dyn_cast_or_null<Defined>(r.sym);
  uint32_t add = sc.getMachine() == AMD64 && &rel + 1 != sc.getRelocs().end() &&
                         (&r)[1].is(Mode::Dead) &&
                         (&r)[1].type == IMAGE_REL_LLVM_FUSED_ADD
                     ? (&rel)[1].SymbolTableIndex >> 4
                     : 0;
  // A pair that stays as compiled reaches what its adrp names and adds, of
  // which its second instruction holds nothing.
  bool point =
      jump || (isPairSite(sc.getMachine(), r.type) && r.is(Mode::Apply));
  return !d || isa<DefinedAbsolute>(d) ? 0
         : point ? getPointRVA(*d, sc.getAddend(rel))
                 : d->getRVA() + int32_t(add >> 1 ^ -(add & 1));
}

SectionAux *SectionChunk::getAux() const {
  return aux ? &file->sectionAux[aux - 1] : nullptr;
}

SectionAux &SectionChunk::allocateAux() {
  if (!aux) {
    file->sectionAux.emplace_back(this);
    aux = file->sectionAux.size();
  }
  return file->sectionAux[aux - 1];
}

size_t SectionChunk::getResizedSize() const {
  const SectionAux *s = getAux();
  return s && s->resize ? s->resize->size : header->SizeOfRawData;
}

// Whether r, which site is, waits on gates and holds their tests in the form
// it has.
static bool testsGates(const Target &target, const Relocation &r,
                       const Site &site) {
  return r.gates && !site.rungs.empty() &&
         (target.rows[site.rungs[r.rung]].flags & FormRow::Tests);
}

void lld::coff::limitGrowth(COFFLinkerContext &ctx) {
  const SectionChunk *last = nullptr;
  for (auto [sc, unused] : ctx.guarded) {
    if (sc == last || !sc->resizable)
      continue;
    last = sc;
    SectionAux &s = *sc->getAux();
    const Target &target = getTarget(sc->getMachine());
    ArrayRef<coff_relocation> rels = sc->getRelocs();
    size_t e = s.relocs.size();
    // A site that cannot hold the tests of its gates calls its guard. Each
    // site's ladder, which only its rung changes in.
    SmallVector<Site, 0> sites;
    for (size_t i = 0; i != e; ++i) {
      Site &site = sites.emplace_back(target.getSite(*sc, i, s.relocs[i]));
      if (testsGates(target, s.relocs[i], site) && !target.holdsTests(*sc, i))
        s.relocs[i].rung = site.rungs.size() - 1;
    }
    // Each field that the section's spans state as no site, and that is
    // narrower than any distance in a section, holds its value with every
    // site between its two points at its largest and all padding there at
    // its most. Where it would not, the site between that tests the most
    // gates calls its guard; then all are judged again. A jump is a site.
    for (bool again = true; again;) {
      again = false;
      for (const SpanList &list : sc->file->spanLists) {
        if (list.target != sc)
          continue;
        for (const Span &span : list.spans) {
          RelocField field = span.field;
          bool leb = field == RelocField::ULEB || field == RelocField::SLEB;
          if (field == RelocField::None ||
              (leb ? list.fields->resizable
                   : field == RelocField::S32 || field == RelocField::S64 ||
                         field == RelocField::Br26))
            continue;
          int64_t value = int64_t(span.to) - span.from, growth = 0;
          uint32_t low = std::min(span.from, span.to),
                   high = std::max(span.from, span.to);
          size_t first = llvm::partition_point(s.relocs,
                                               [=](const Relocation &r) {
                                                 return r.offset < low;
                                               }) -
                         s.relocs.begin();
          Relocation *held = nullptr;
          unsigned heldLast = 0;
          for (size_t i = first; i != e && s.relocs[i].offset < high; ++i) {
            Relocation &r = s.relocs[i];
            const Site &site = sites[i];
            // Padding is at most its alignment less one byte, or the most
            // its object lets it skip; a loop's never exceeds its object's.
            uint32_t index = rels[i].SymbolTableIndex,
                     skip = index >> 9 & 0xfff;
            bool pad = r.type == IMAGE_REL_LLVM_SPAN_PAD;
            unsigned extent = pad ? getAlignPadding(index, r.offset)
                                  : site.old.size(),
                     largest = extent;
            if (pad && !(index >> 27 & 1))
              largest = std::max(extent, std::min((1u << (index & 31)) - 1,
                                                  skip ? skip : ~0u));
            // A site that waits has the forms the pass has left it, from
            // the one it starts at.
            for (unsigned k = r.gates ? r.rung : 0; k < site.rungs.size(); ++k)
              largest = std::max(largest, target.getSize(site, k));
            // A load that gives a page may come to form the address itself.
            if (r.is(Mode::Page)) {
              Relocation whole = r;
              whole.mode = uint8_t(Mode::Direct);
              Site formed = target.getSite(*sc, i, whole);
              for (unsigned k = 0; k < formed.rungs.size(); ++k)
                largest = std::max(largest, target.getSize(formed, k));
            }
            growth += largest - extent;
            if (testsGates(target, r, site) &&
                (!held || r.gates > held->gates)) {
              held = &r;
              heldLast = site.rungs.size() - 1;
            }
          }
          bool aligned;
          if (held && !relocFieldFits(
                          field, value < 0 ? value - growth : value + growth,
                          list.fields->getContents().drop_front(span.offset),
                          aligned)) {
            held->rung = heldLast;
            again = true;
          }
        }
      }
    }
  }
}

Relocation *lld::coff::getEndJump(const SectionChunk &sc) {
  SectionAux *s = sc.resizable ? sc.getAux() : nullptr;
  if (!s || !s->resize || s->relocs.empty())
    return nullptr;
  // The jump is the section's last site: a direct one that is applied as it
  // is, or one through a pointer that the scan made direct, with nothing
  // added to where it goes, to a function's entry. One to a body that
  // Windows selects is a field that it rewrites, and stays.
  Relocation &r = s->relocs.back();
  const coff_relocation &rel = sc.getRelocs().back();
  Site site = getTarget(sc.getMachine()).getSite(sc, s->relocs.size() - 1, r);
  auto *to = dyn_cast_or_null<DefinedRegular>(r.sym);
  Jump jump = getJump(r.type - IMAGE_REL_LLVM_JUMP);
  bool direct = getRelocFamily(r.type) == IMAGE_REL_LLVM_JUMP &&
                jump.Shape == JumpShape::Jmp && jump.Flag && r.is(Mode::Apply);
  bool bound = r.is(Mode::Direct) && !r.gates && !getJumpOver(r.type) &&
               (getRelocFamily(r.type) == IMAGE_REL_LLVM_MEM_JUMP_TAIL ||
                r.type == IMAGE_REL_LLVM_FUSED_JUMP_TAIL);
  if ((!direct && !bound) || !to || to->getValue() ||
      sc.file->symtab.getAux(to).selected ||
      r.offset - site.before + site.old.size() != sc.getContents().size() ||
      sc.getAddend(rel) ||
      // A function that is only the jump would begin where its target
      // does, so it goes only where nothing takes its address.
      (r.offset == site.before && sc.keepUnique))
    return nullptr;
  return &r;
}

void lld::coff::dropEndJumps(COFFLinkerContext &ctx) {
  for (OutputSection *os : ctx.outputSections)
    for (size_t k = 0; k + 1 < os->chunks.size(); ++k) {
      auto *sc = dyn_cast<SectionChunk>(os->chunks[k]);
      Relocation *r = sc ? getEndJump(*sc) : nullptr;
      if (!r || cast<DefinedRegular>(r->sym)->getChunk() != os->chunks[k + 1])
        continue;
      r->mode = uint8_t(Mode::Dead);
      r->rung = 0;
      sc->getAux()->resize->fallsThrough = true;
    }
}

// Decides each group of sites that share a page, before any code is sized.
// An access holds the offset that its own adds to the target's in the page,
// aligned to what it accesses. The loads give the page of the target where
// every access then holds its offset, or that of the target plus the least
// offset where every sum lies in it: as the target is placed, where no
// layout moves it, since a section begins on a page and nothing that the
// layout resizes or folds lies before it there; and else wherever the target
// comes to lie, its chunk aligned to a, where its offset in its page is at
// most v mod a + 4096 - a, or every sum lies in one aligned block of a bytes
// or a page. Where neither serves, a greater alignment of the chunk makes
// the second hold, in a section that nothing walks as an array: padding goes
// before plain data and common symbols alone. And else the loads form the
// address and the accesses stay as compiled. True where an alignment grew,
// so that the addresses are assigned again before the groups are decided.
static bool decidePages(COFFLinkerContext &ctx) {
  // Where each section's chunks cease to lie where the first layout leaves
  // them: from the first that the layout resizes or folds, and past the
  // first whose branch may come to need a thunk, which goes after it. A
  // section of code moves throughout, and one that begins on no page whole.
  DenseMap<const OutputSection *, uint64_t> moves;
  for (OutputSection *os : ctx.outputSections) {
    uint64_t &from = moves[os] =
        ctx.config.align < 4096 || os->isCodeSection() ? 0 : UINT64_MAX;
    for (size_t k = 0; from == UINT64_MAX && k != os->chunks.size(); ++k) {
      auto *sc = dyn_cast<SectionChunk>(os->chunks[k]);
      if (!sc)
        continue;
      bool branches =
          llvm::any_of(sc->getRelocs(), [&](const coff_relocation &rel) {
            const RelocRow *row = getRelocRow(sc->getMachine(), rel.Type);
            return row && row->has(RelocFlag::Branch);
          });
      if (sc->resizable || (sc->getAux() && !sc->getAux()->spans.empty()))
        from = sc->getRVA();
      else if (branches)
        from = sc->getRVA() + 1;
    }
  }
  enum : uint8_t { Plain, Biased, Exact };
  // Each group's form, and the place in its chunk whose page a biased one's
  // loads give.
  SmallVector<std::pair<uint8_t, uint64_t>, 0> forms;
  bool grew = false;
  for (PageGroup &g : ctx.pageGroups) {
    const Target &target = getTarget(g.uses[0].first->getMachine());
    auto *def = cast<Defined>(g.page);
    auto *reg = dyn_cast<DefinedRegular>(g.page);
    // A target in code that the link resizes may move in its chunk.
    Chunk *chunk =
        reg && reg->getChunk()->resizable ? nullptr : def->getChunk();
    uint64_t to = def->getRVA(), least = UINT64_MAX, most = 0, widest = 0,
             v = reg                                      ? reg->getValue()
                 : isa<DefinedSynthetic>(g.page) && chunk ? to - chunk->getRVA()
                                                          : 0;
    int64_t c, room = INT64_MAX;
    uint64_t size, range;
    // Whether every sum is aligned to what its site accesses, in the chunk
    // and as placed; whether every field holds any offset in a page; and
    // whether each holds its own from the target's as placed.
    bool fits = true, aligned = true, any = true, holds = true;
    for (auto [sc, i] : g.uses) {
      if (!target.getPageOffset(*sc, sc->getRelocs()[i], c, size, range))
        continue;
      fits &= c >= 0 && !((v + c) % size);
      aligned &= c >= 0 && !((to + c) % size);
      holds &= int64_t(to & 0xfff) <= range - c;
      least = std::min<uint64_t>(least, c);
      most = std::max<uint64_t>(most, c);
      widest = std::max(widest, size);
      room = std::min<int64_t>(room, range - c);
      any &= range >= 4095;
    }
    auto &[form, at] = forms.emplace_back(Plain, v + least);
    const OutputSection *os = chunk ? ctx.getOutputSection(chunk) : nullptr;
    bool stays = os && chunk->getRVA() < moves.lookup(os);
    if (!widest || (stays && aligned && holds))
      continue;
    form = Biased;
    if (stays && aligned && any && (to + most) >> 12 == (to + least) >> 12)
      continue;
    form = Exact;
    if (!chunk || !fits)
      continue;
    auto *data = dyn_cast<SectionChunk>(chunk);
    StringRef name = chunk->getSectionName(), base = name.split('$').first;
    bool pads =
        !data || ((base == ".rdata" || base == ".data" || base == ".bss") &&
                  (name == base || data->isCOMDAT()));
    for (uint32_t align = chunk->getAlignment(); form == Exact; align *= 2) {
      uint64_t block = std::min<uint32_t>(align, 4096);
      bool plain = align >= widest && int64_t(v % block + 4096 - block) <= room;
      bool biased =
          align >= widest && any && (v + most) / block == (v + least) / block;
      if (plain || biased) {
        form = plain ? Plain : Biased;
        grew |= align > chunk->getAlignment();
        chunk->setAlignment(align);
      } else if (align >= 4096 || !pads) {
        break;
      }
    }
  }
  if (grew)
    return true;
  for (size_t k = 0; k != forms.size(); ++k) {
    PageGroup &g = ctx.pageGroups[k];
    auto [form, at] = forms[k];
    // The page of the target plus an offset is that of a name at that place.
    Symbol *gives = g.page;
    if (form == Biased)
      gives = make<DefinedSynthetic>(g.page->getName(),
                                     cast<Defined>(g.page)->getChunk(), at);
    for (auto [sc, i] : g.uses) {
      Relocation &r = sc->getAux()->relocs[i];
      if (!r.is(Mode::Direct))
        continue;
      r.biased = form == Biased;
      if (form != Exact)
        continue;
      r.mode = uint8_t(Mode::Apply);
      r.sym = g.ptr;
    }
    // A load that waits keeps the rung of its gates' tests, which its two
    // ladders have alike.
    for (auto [sc, i] : g.loads) {
      Relocation &r = sc->getAux()->relocs[i];
      r.sym = gives;
      if (form != Exact)
        continue;
      r.mode = uint8_t(Mode::Direct);
      r.rung = r.gates ? r.rung : 0;
    }
  }
  ctx.pageGroups.clear();
  return false;
}

bool lld::coff::relaxOnce(COFFLinkerContext &ctx) {
  if (!ctx.pageGroups.empty() && decidePages(ctx))
    return true;
  std::atomic<bool> changed = false;
  // Code comes first. A table measures code, so its fields are decided on
  // the layout that code has in a pass that changes none of it, and then to
  // the table's own fixed point, since its distances are offsets in
  // sections and read no address.
  bool tables = false;
  auto relax = [&](SectionChunk *sc) {
    SectionAux &s = *sc->getAux();
    Resize &z = *s.resize;
    const Target &target = getTarget(sc->getMachine());
    ArrayRef<coff_relocation> rels = sc->getRelocs();
    size_t e = s.relocs.size();
    bool table = !(sc->header->Characteristics & IMAGE_SCN_CNT_CODE);
    // Every section is first laid out with its sites at their smallest,
    // before there is a layout to judge a reach by.
    if (z.settled || (z.laidOut ? table != tables : tables) ||
        (table && z.decided == ctx.codeLayouts + 1))
      return;
    // A section whose every site that may grow reaches a point of the
    // section itself has a layout that its own offsets give, which the
    // first pass over it brings to its fixed point: no address changes it
    // after.
    // Each site, which no pass changes but in its rung. A site may grow by
    // an address where its smallest form reaches from 1 to 31 bits.
    SmallVector<Site, 0> sites;
    bool own = tables || (!table && !z.laidOut);
    for (size_t i = 0; i != e; ++i) {
      const Site &site =
          sites.emplace_back(target.getSite(*sc, i, s.relocs[i]));
      own &= table || site.rungs.size() < 2 || isOwnEntry(rels[i]) ||
             s.relocs[i].is(Mode::Const) || target.getReach(site, 0) - 1u >= 31;
    }
    do {
      // A site climbs to the first of its forms that reaches in the whole
      // layout that stands; nothing moves while the sites are judged.
      bool climbed = false;
      for (size_t i = 0; z.laidOut && !table && i != e; ++i) {
        Relocation &r = s.relocs[i];
        ArrayRef<uint8_t> rungs = sites[i].rungs;
        if (rungs.size() < 2)
          continue;
        uint64_t begin = sc->getRVA() + r.offset - sites[i].before -
                         (i ? z.relocDeltas[i - 1] : 0);
        bool constant = r.is(Mode::Const);
        int64_t to = constant ? int64_t(getConstant(ctx, r.sym))
                              : getTargetRVA(*sc, rels[i], r);
        for (; r.rung + 1u != rungs.size() &&
               !target.reaches(sites[i], r.rung, begin, to, constant);
             ++r.rung)
          climbed = true;
      }
      // A table's field holds the distance between the two points its
      // span states, in the section the span's list measures.
      for (const SpanList &list :
           z.laidOut &&table ? s.spans : ArrayRef<SpanList>()) {
        const SectionChunk &t = *list.target->repl;
        size_t i = 0;
        for (const Span &span : list.spans) {
          while (i != e && s.relocs[i].offset < span.offset)
            ++i;
          if (i == e || s.relocs[i].offset != span.offset ||
              getRelocFamily(s.relocs[i].type) != IMAGE_REL_LLVM_SPAN_LEB)
            continue;
          Relocation &r = s.relocs[i];
          ArrayRef<uint8_t> rungs = sites[i].rungs;
          int64_t distance =
              int64_t(mapOffset(t, span.to)) - mapOffset(t, span.from);
          while (r.rung + 1u != rungs.size() &&
                 !isIntN(target.rows[rungs[r.rung]].reach, distance)) {
            ++r.rung;
            climbed = true;
          }
        }
      }
      if (z.laidOut && !climbed)
        break;
      // The bytes each site removes in the form it has, and padding at
      // the place that leaves it. The loops that a line is to keep bar
      // the section from the places where they would cross one.
      int64_t delta;
      LoopWalk walk = {s.loops.bytes_begin(), s.loops.bytes_end(), s.stated};
      relaxSection(
          z, MutableArrayRef<Relocation>(s.relocs), delta,
          [&](size_t i, Relocation &r, int64_t removed) -> int64_t {
            keepLoops(walk, r.offset, removed);
            if (r.type != IMAGE_REL_LLVM_SPAN_PAD)
              return sites[i].rungs.empty()
                         ? 0
                         : int64_t(sites[i].old.size()) -
                               target.getSize(sites[i], r.rung);
            // A loop's padding is the least that leaves the section a
            // place, of at most what its object has, which is the loop
            // less its last byte.
            uint32_t index = rels[i].SymbolTableIndex;
            unsigned extent = getAlignPadding(index, r.offset);
            if (index >> 27 & 1)
              return int64_t(extent) - keepLoop(walk.barred, r.offset - removed,
                                                extent + 1, extent);
            // What the sites of a span that a boundary is kept out of
            // lost shortens it.
            int shrink = 0;
            for (size_t j = i + 1;
                 (index >> 21 & 1) && j != e &&
                 s.relocs[j].offset < r.offset + extent + (index >> 22 & 31);
                 ++j) {
              if (!sites[j].rungs.empty())
                shrink += sites[j].old.size() -
                          target.getSize(sites[j], s.relocs[j].rung);
            }
            return int64_t(extent) -
                   getAlignPadding(index, r.offset - removed, shrink);
          });
      keepLoops(walk, UINT32_MAX, delta);
      s.barred = walk.barred == 15 ? 0 : walk.barred;
      changed = true;
      z.laidOut = true;
      z.size = sc->getContents().size() - delta;
    } while (own);
    z.settled = own && !table;
    z.decided = table ? ctx.codeLayouts + 1 : 0;
  };
  parallelForEach(ctx.resized, relax);
  if (changed) {
    ++ctx.codeLayouts;
    return true;
  }
  tables = true;
  parallelForEach(ctx.resized, relax);
  return changed;
}

// Whether the tables a and b hold the same bytes as the layout stands: the
// same contents and relocations in their objects, to the same places, and
// for each distance in code that their spans state the same distance now.
static bool eqTables(COFFLinkerContext &ctx, const SectionChunk &a,
                     const SectionChunk &b) {
  ArrayRef<coff_relocation> ra = a.getRelocs(), rb = b.getRelocs();
  const SectionAux *xa = a.getAux(), *xb = b.getAux();
  ArrayRef<SpanList> la = xa ? xa->spans : ArrayRef<SpanList>(),
                     lb = xb ? xb->spans : ArrayRef<SpanList>();
  if (a.getContents() != b.getContents() || a.getSize() != b.getSize() ||
      a.getMachine() != b.getMachine() ||
      ctx.getOutputSection(&a) != ctx.getOutputSection(&b) ||
      ra.size() != rb.size() || la.size() != lb.size() ||
      (xa && !xa->facts.empty()) || (xb && !xb->facts.empty()))
    return false;
  for (size_t i = 0; i != ra.size(); ++i) {
    Symbol *sa = a.getRelocTarget(ra[i]), *sb = b.getRelocTarget(rb[i]);
    auto *da = dyn_cast_or_null<DefinedRegular>(sa);
    auto *db = dyn_cast_or_null<DefinedRegular>(sb);
    if (ra[i].Type != rb[i].Type ||
        ra[i].VirtualAddress != rb[i].VirtualAddress ||
        (sa || sb
             ? sa != sb && !(da && db && da->getValue() == db->getValue() &&
                             da->getChunk() == db->getChunk())
             : ra[i].SymbolTableIndex != rb[i].SymbolTableIndex))
      return false;
  }
  for (size_t k = 0; k != la.size(); ++k) {
    const SectionChunk &ta = *la[k].target->repl, &tb = *lb[k].target->repl;
    if (la[k].spans != lb[k].spans)
      return false;
    // The two lists are the same spans, and their fields hold the same
    // values in the two objects.
    for (const Span &span : &ta == &tb ? ArrayRef<Span>() : la[k].spans)
      if (!isDataSpan(a.getMachine(), span.kind) || span.kind == SpanAddend32 ||
          mapOffset(ta, span.to) - mapOffset(ta, span.from) !=
              mapOffset(tb, span.to) - mapOffset(tb, span.from))
        return false;
  }
  return true;
}

bool lld::coff::foldTables(COFFLinkerContext &ctx) {
  if (ctx.config.doICF == ICFLevel::None)
    return false;
  bool changed = false;
  if (ctx.tablesFolded) {
    // A record that no longer matches comes back beside the one that stood
    // for it, and is not folded again.
    for (ObjFile *file : ctx.objFileInstances)
      for (SectionAux &aux : file->sectionAux) {
        SectionChunk *sc = aux.sc;
        if (!aux.folded || eqTables(ctx, *sc->repl, *sc))
          continue;
        std::vector<Chunk *> &chunks = ctx.getOutputSection(sc)->chunks;
        chunks.insert(llvm::find(chunks, sc->repl) + 1, sc);
        sc->repl = sc;
        sc->live = true;
        aux.folded = false;
        changed = true;
      }
    for (ObjFile *file : ctx.objFileInstances)
      for (SectionAux &aux : file->sectionAux)
        if (aux.foldedFrom && aux.foldedFrom->repl == aux.foldedFrom)
          aux.sc->repl = std::exchange(aux.foldedFrom, nullptr);
    return changed;
  }
  ctx.tablesFolded = true;
  // The records are the tables with spans: any other folded with the rest
  // of the image, before there was a layout.
  DenseMap<uint64_t, SmallVector<SectionChunk *, 1>> seen;
  for (ObjFile *file : ctx.objFileInstances) {
    SectionChunk *last = nullptr;
    for (const SpanList &list : file->spanLists) {
      SectionChunk *sc = list.fields;
      if (sc == std::exchange(last, sc) || !sc->live || sc->repl != sc ||
          !sc->isCOMDAT() || sc->keepDistinct || !ctx.getOutputSection(sc) ||
          !sc->getSectionName().starts_with(".xdata"))
        continue;
      SmallVector<SectionChunk *, 1> &same =
          seen[xxh3_64bits(sc->getContents())];
      SectionChunk **kept = llvm::find_if(same, [&](SectionChunk *other) {
        return eqTables(ctx, *other, *sc);
      });
      if (kept == same.end()) {
        same.push_back(sc);
        continue;
      }
      (*kept)->replace(sc);
      sc->getAux()->folded = changed = true;
    }
  }
  if (!changed)
    return false;
  // A section that ICF folded into a record folded now follows it on, so
  // that its symbols reach a record the image holds.
  for (ObjFile *file : ctx.objFileInstances)
    for (Chunk *c : file->getChunks())
      if (auto *sc = dyn_cast_or_null<SectionChunk>(c);
          sc && sc->repl->repl != sc->repl) {
        sc->allocateAux().foldedFrom = sc->repl;
        sc->repl = sc->repl->repl;
      }
  for (OutputSection *os : ctx.outputSections)
    llvm::erase_if(os->chunks, [](Chunk *c) {
      auto *sc = dyn_cast<SectionChunk>(c);
      return sc && sc->repl != sc;
    });
  return true;
}

bool lld::coff::expandPacked(COFFLinkerContext &ctx, OutputSection *rdata) {
  bool changed = false;
  for (ObjFile *file : ctx.objFileInstances)
    for (const SpanList &list : file->spanLists) {
      SectionChunk *sc = list.fields;
      const SectionChunk &t = *list.target->repl;
      if (!sc->live || !isAnyArm64(sc->getMachine()) || !t.getAux() ||
          !t.getAux()->resize)
        continue;
      for (const Span &span : list.spans) {
        if (span.kind != SpanPacked ||
            ctx.packedRecords.count({sc, span.offset}))
          continue;
        uint32_t length = mapOffset(t, span.to) - mapOffset(t, span.from);
        // A word with no full record is left to report that its length does
        // not fit.
        SmallVector<uint8_t, 64> record;
        if (length / 4 <= 0x7ff ||
            !Win64EH::expandPackedARM64(
                read32le(sc->getContents().data() + span.offset), length,
                record))
          continue;
        Chunk *blob = make<Blob>(
            ctx, ".xdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
            record, 4);
        rdata->addChunk(blob);
        ctx.packedRecords[{sc, span.offset}] = blob;
        changed = true;
      }
    }
  return changed;
}

uint32_t lld::coff::mapOffset(const SectionChunk &sc, uint32_t o, bool end) {
  // A section's start never moves in it, and most symbols name one.
  const SectionAux *s = o ? sc.getAux() : nullptr;
  if (!s || !s->resize)
    return o;
  // What lies before o is what the relocations before it removed, and the
  // padding at o where the point is what the padding aligns.
  size_t i = llvm::partition_point(
                 s->relocs, [=](const Relocation &r) { return r.offset < o; }) -
             s->relocs.begin();
  while (!end && i != s->relocs.size() && s->relocs[i].offset == o &&
         s->relocs[i].type == IMAGE_REL_LLVM_SPAN_PAD)
    ++i;
  // A point at the jmp that the jcc before it took over lies past the one
  // jump the two became, which a long jcc may cover.
  if (i != s->relocs.size() && sc.getMachine() == AMD64) {
    const Relocation &r = s->relocs[i];
    unsigned family = getRelocFamily(r.type);
    SiteExtent e;
    if (getJumpOver(r.type) ||
        (family == IMAGE_REL_LLVM_JUMP && getJump(r.type - family).Over))
      e = getSiteExtent(AMD64, r.type, sc.getRelocs()[i].SymbolTableIndex);
    if (o + e.Before > r.offset &&
        !getTarget(AMD64).getSite(sc, i, r).rungs.empty())
      return r.offset + e.After - s->resize->relocDeltas[i];
  }
  return i ? o - s->resize->relocDeltas[i - 1] : o;
}

uint64_t lld::coff::getPointRVA(Defined &sym, int64_t addend) {
  auto *reg = dyn_cast<DefinedRegular>(&sym);
  int64_t at = reg ? reg->getValue() + addend : -1;
  return at >= 0 && uint64_t(at) <= reg->getChunk()->getContents().size()
             ? reg->getChunk()->getRVA() + mapOffset(*reg->getChunk(), at)
             : sym.getRVA() + addend;
}

void lld::coff::writeScanned(const SectionChunk &sc, uint8_t *buf) {
  const SectionAux &s = *sc.getAux();
  const Target &target = getTarget(sc.getMachine());
  ArrayRef<uint8_t> old = sc.getContents();
  ArrayRef<coff_relocation> rels = sc.getRelocs();
  bool code = sc.header->Characteristics & IMAGE_SCN_CNT_CODE;
  // The sites that take a form, with the object's bytes between them. Each
  // has the bytes the layout gave it, past those the image leaves out.
  uint32_t copied = sc.leftOut, testEnd = 0;
  uint8_t *out = buf + copied, *test = nullptr;
  BitVector formed(s.relocs.size());
  for (size_t i = 0, e = s.relocs.size(); i != e; ++i) {
    const Relocation &r = s.relocs[i];
    bool align = r.type == IMAGE_REL_LLVM_SPAN_PAD && s.resize;
    Site site = target.getSite(sc, i, r);
    formed[i] = !site.rungs.empty();
    if (!align && !formed[i])
      continue;
    unsigned extent = align
                          ? getAlignPadding(rels[i].SymbolTableIndex, r.offset)
                          : site.old.size();
    uint32_t begin = r.offset - site.before;
    memcpy(out, old.data() + copied, begin - copied);
    out += begin - copied;
    unsigned size = s.resize ? extent - (s.resize->relocDeltas[i] -
                                         (i ? s.resize->relocDeltas[i - 1] : 0))
                             : extent;
    // A test that the link decided and the je or jne directly after it,
    // which alone reads it, are one stretch where they keep their size: the
    // jmp at its start, which nothing runs past, or one no-operation.
    if (test && begin == testEnd && site.cls == FormClass::Jmp &&
        !r.is(Mode::Apply)) {
      unsigned back = out - test;
      site.old = ArrayRef(site.old.data() - back, site.old.size() + back);
      size += back;
      out = test;
    }
    test = site.keeps && site.cls == FormClass::Test && r.is(Mode::Dead)
               ? out
               : nullptr;
    testEnd = begin + extent;
    // Padding in code is no-operations, and in a table zeros. A site with
    // no form that fits it stays as its object has it.
    if (align && code)
      target.writePadding(out, size, rels[i].SymbolTableIndex);
    else if (align)
      memset(out, 0, size);
    else if (!target.write(out, site, getTargetRVA(sc, rels[i], r),
                           sc.getRVA() + (out - buf), size))
      memcpy(out, site.old.data(), site.old.size());
    out += size;
    copied = begin + extent;
  }
  memcpy(out, old.data() + copied, old.size() - copied);
  // The fields that are applied as their types say, each where the bytes
  // removed before it leave it, and the words, which hold what their writers
  // expect to find: the loader the import's lookup entry, the image's own
  // fill a value that no address is, what loads a DLL at its first call the
  // thunk that calls it, and the kernel a branch to the default body. A
  // marker takes nothing, and a site that was written in a form of its own
  // has its field already.
  for (size_t i = 0, e = s.relocs.size(); i != e; ++i) {
    const Relocation &r = s.relocs[i];
    // A word is written whole by its writer, so all of it lies in the
    // section.
    WordWriter w = r.is(Mode::Word) ? WordWriter(r.rung) : WordWriter::Link;
    if (r.offset >= old.size() ||
        (w != WordWriter::Link &&
         r.offset + getRelocFieldSize(getRelocField(
                        *getRelocRow(sc.getMachine(), r.type), r.type)) >
             old.size())) {
      Err(sc.file->symtab.ctx)
          << "relocation points beyond the end of its parent section";
      continue;
    }
    uint32_t at = r.offset - (s.resize && i ? s.resize->relocDeltas[i - 1] : 0);
    if ((r.is(Mode::Apply) || w == WordWriter::Kernel) && !r.gates &&
        !formed[i])
      sc.applyRelocation(buf + at, rels[i], at, &r);
    else if (w == WordWriter::Loader)
      write64le(buf + at, cast<DefinedImportData>(r.sym)->getLookupEntry());
    else if (w == WordWriter::Fill)
      memset(buf + at, 0xf1, 8);
    else if (w == WordWriter::Delay)
      write64le(buf + at,
                cast<DefinedImportData>(r.sym)->loadThunkSym->getRVA() +
                    sc.file->symtab.ctx.config.imageBase);
  }
  writeSpans(sc, buf);
}

void lld::coff::writeSpans(const SectionChunk &sc, uint8_t *buf, uint32_t begin,
                           uint32_t end) {
  uint16_t machine = sc.getMachine();
  const SectionAux *own = sc.getAux();
  for (const SpanList &list : own ? own->spans : ArrayRef<SpanList>()) {
    // What a list measures is the section the link kept of it. Where the
    // link resized nothing there, every field holds its distance already.
    const SectionChunk &t = *list.target->repl;
    const SectionAux *measured = t.getAux();
    if (!measured || !measured->resize)
      continue;
    // A list holds its spans in the order of their fields. A zero distance
    // ends an x86-64 version 2 epilogue list, where it is so only the last
    // epilogue's, which ends the function.
    uint32_t zeroAt = ~0u;
    for (const Span &span : make_range(
             llvm::partition_point(
                 list.spans, [=](const Span &s) { return s.offset < begin; }),
             list.spans.end())) {
      if (span.offset >= end)
        break;
      if (span.field == RelocField::None)
        continue;
      uint32_t pos = mapOffset(sc, span.offset);
      uint8_t *at = buf + pos - begin;
      // A packed unwind word the layout made too long names its full record.
      if (machine != IMAGE_FILE_MACHINE_AMD64 && span.kind == SpanPacked)
        if (Chunk *record =
                sc.file->symtab.ctx.packedRecords.lookup({&sc, span.offset})) {
          write32le(at, record->getRVA());
          continue;
        }
      // A point inside a site whose size the layout changed is none of the
      // section as it is laid out.
      bool data = isDataSpan(machine, span.kind), inside = false,
           epilogue =
               data && span.kind < SpanAddend32 &&
               getSpanType(machine, span.kind) == IMAGE_REL_LLVM_SSPAN_EPILOGV2;
      uint32_t points[] = {span.to, span.from};
      for (uint32_t o : ArrayRef(points).take_front(data ? 2 : 1)) {
        ArrayRef<Relocation> rs = measured->relocs;
        size_t i = llvm::partition_point(
                       rs, [=](const Relocation &r) { return r.offset < o; }) -
                   rs.begin();
        for (size_t j = i ? i - 1 : 0; j != rs.size() && j <= i; ++j) {
          SiteExtent e = getSiteExtent(t.getMachine(), rs[j].type,
                                       t.getRelocs()[j].SymbolTableIndex);
          inside |= rs[j].offset - e.Before < o && o < rs[j].offset + e.After &&
                    (j ? measured->resize->relocDeltas[j - 1] : 0) !=
                        measured->resize->relocDeltas[j];
        }
      }
      if (inside) {
        Err(sc.file->symtab.ctx)
            << sc.file << ": " << sc.getSectionName() << "+0x"
            << utohexstr(span.offset) << ": a span names no point of "
            << t.getSectionName() << " that the link keeps";
        continue;
      }
      // A field of an instruction counts from where it did relative to the
      // field, and one of data from the point its span states.
      int64_t value =
          int64_t(mapOffset(t, span.to)) -
          (data ? mapOffset(t, span.from) : pos + span.from - span.offset);
      // A LEB128 that is a site of its table has the length the layout gave
      // it, which its bytes there state, and any other the one it had.
      MutableArrayRef<uint8_t> to(at, std::min<size_t>(end, sc.getSize()) - pos);
      bool aligned;
      if (!relocFieldFits(span.field, value, to, aligned) || !aligned ||
          (epilogue && zeroAt + 2 == span.offset))
        Err(sc.file->symtab.ctx) << sc.file << ": " << sc.getSectionName()
                                 << "+0x" << utohexstr(span.offset)
                                 << ": a span's value does not fit its field";
      else
        writeRelocField(span.field, to, value);
      if (epilogue && !value)
        zeroAt = span.offset;
    }
  }
}
