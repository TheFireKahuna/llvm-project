//===- CallGraphSort.cpp --------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
///
/// Orders sections by the call graph profile with lld's shared sort, which
/// places frequently executed code together. In an image of typed objects a
/// section that ends in a jump to the entry of another lies directly before
/// it, so that the jump goes.
///
//===----------------------------------------------------------------------===//

#include "CallGraphSort.h"
#include "Binding.h"
#include "COFFLinkerContext.h"
#include "InputFiles.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "lld/Common/CallGraphSort.h"
#include "llvm/Support/FileSystem.h"
#include <optional>

using namespace llvm;
using namespace llvm::COFF;
using namespace lld;
using namespace lld::coff;

using SectionPair = std::pair<const SectionChunk *, const SectionChunk *>;

DenseMap<const SectionChunk *, int>
coff::computeCallGraphProfileOrder(COFFLinkerContext &ctx) {
  const MapVector<SectionPair, uint64_t> &profile = ctx.config.callGraphProfile;
  CGProfileSortKind kind = ctx.config.callGraphProfileSort;
  // The jumps that end sections at the entry of another of their group, the
  // heaviest first and then in the objects' order, chain each section to one
  // after it and one before it, none closing on itself. No chain is made
  // where /order lays sections out.
  SmallVector<std::pair<SectionChunk *, SectionChunk *>, 0> jumps;
  for (ObjFile *file : ctx.objFileInstances)
    for (Chunk *c :
         ctx.config.order.empty() ? file->getChunks() : ArrayRef<Chunk *>())
      if (auto *sc = dyn_cast<SectionChunk>(c); sc && sc->live)
        if (Relocation *r = getEndJump(*sc)) {
          SectionChunk *to = cast<DefinedRegular>(r->sym)->getChunk();
          if (to != sc && to->getSectionName() == sc->getSectionName())
            jumps.push_back({sc, to});
        }
  llvm::stable_sort(jumps, [&](const auto &a, const auto &b) {
    return profile.lookup(a) > profile.lookup(b);
  });
  DenseMap<const SectionChunk *, SectionChunk *> next;
  DenseSet<const SectionChunk *> chained;
  for (auto [from, to] : jumps) {
    SectionChunk *last = to;
    while (SectionChunk *n = next.lookup(last))
      last = n;
    if (last != from && !next.count(from) && chained.insert(to).second)
      next[from] = to;
  }

  // A chain is one node of the graph, its sections at their offsets in it,
  // and any other section of the profile is one of its own.
  SmallVector<SectionChunk *, 0> nodes;
  SmallVector<uint64_t, 0> sizes;
  DenseMap<const SectionChunk *, std::pair<uint64_t, uint64_t>> place;
  for (auto [from, to] : jumps) {
    if (chained.count(from) || !next.count(from) || place.count(from))
      continue;
    uint64_t at = 0;
    for (SectionChunk *s = from; s; s = next.lookup(s)) {
      place[s] = {nodes.size(), at};
      at += s->getSize();
    }
    nodes.push_back(from);
    sizes.push_back(at);
  }

  // A pair whose sections an order cannot lay together, being of two
  // output sections, or in an image of typed objects of two groups of one,
  // is no edge. The calls of the pair that its typed caller states share its
  // count, each at its place in the caller's node.
  SmallVector<CallGraphEdge, 0> edges;
  for (const auto &[pair, weight] : profile) {
    auto *from = cast<SectionChunk>(pair.first->repl);
    auto *to = cast<SectionChunk>(pair.second->repl);
    if (ctx.getOutputSection(from) != ctx.getOutputSection(to) ||
        (ctx.typedImage && !ctx.config.mingw &&
         from->getSectionName() != to->getSectionName()) ||
        (kind == CGProfileSortKind::Cdsort && !weight))
      continue;
    for (SectionChunk *s : {from, to})
      if (place.try_emplace(s, nodes.size(), 0).second) {
        nodes.push_back(s);
        sizes.push_back(s->getSize());
      }
    auto [f, at] = place[from];
    uint64_t t = place[to].first;
    SmallVector<uint64_t, 2> calls;
    const SectionAux *aux = from->file->typed ? from->getAux() : nullptr;
    for (const Relocation &r :
         aux ? ArrayRef(aux->relocs) : ArrayRef<Relocation>()) {
      const RelocRow *row = getRelocRow(from->getMachine(), r.type);
      auto *d = dyn_cast_or_null<DefinedRegular>(r.sym);
      if (row && d && d->getChunk()->repl == to &&
          (row->Site == RelocSite::Branch || row->Site == RelocSite::Call ||
           row->Site == RelocSite::Jump))
        calls.push_back(at + r.offset);
    }
    if (calls.empty())
      edges.push_back({f, t, weight});
    for (uint64_t call : calls)
      edges.push_back({f, t, weight / calls.size(), call});
  }

  // A node's sections follow one another where the sort puts it, and the
  // chains that it does not place follow in the objects' order. Each COMDAT
  // symbol that names a section is printed in that order.
  std::vector<uint64_t> order;
  if (kind != CGProfileSortKind::None && !edges.empty())
    order = sortByCallGraph(kind, sizes, edges, 1024 * 1024);
  for (size_t i = 0; i != nodes.size() && next.count(nodes[i]); ++i)
    order.push_back(i);
  std::error_code ec;
  std::optional<raw_fd_ostream> os;
  if (!ctx.config.printSymbolOrder.empty())
    os.emplace(ctx.config.printSymbolOrder, ec, sys::fs::OF_None);
  if (ec)
    Err(ctx) << "cannot open " << ctx.config.printSymbolOrder << ": "
             << ec.message();
  DenseMap<const SectionChunk *, int> orderMap;
  int cur = INT_MIN;
  for (uint64_t i : order)
    for (SectionChunk *s = nodes[i]; s && !orderMap.count(s);
         s = next.lookup(s)) {
      orderMap[s] = cur++;
      for (Symbol *sym :
           os && !ec ? s->file->getSymbols() : ArrayRef<Symbol *>())
        if (auto *d = dyn_cast_or_null<DefinedCOFF>(sym))
          if (d->isCOMDAT && !d->getCOFFSymbol().isSection() &&
              s == d->getChunk())
            *os << sym->getName() << "\n";
    }
  return orderMap;
}
