//===- MarkLive.cpp -------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Binding.h"
#include "COFFLinkerContext.h"
#include "Chunks.h"
#include "Symbols.h"
#include "lld/Common/Timer.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/Support/TimeProfiler.h"

namespace lld::coff {

// Set live bit on for each reachable chunk. Unmarked (unreachable)
// COMDAT chunks will be ignored by Writer, so they will be excluded
// from the final output.
void markLive(COFFLinkerContext &ctx, ArrayRef<Symbol *> late,
              SmallVector<SectionChunk *, 8> *added) {
  llvm::TimeTraceScope timeScope("Mark live");
  ScopedTimer t(ctx.gcTimer);

  // We build up a worklist of sections which have been marked as live. We only
  // push into the worklist when we discover an unmarked section, and we mark
  // as we push, so sections never appear twice in the list.
  SmallVector<SectionChunk *, 256> worklist;

  // COMDAT section chunks are dead by default. Add non-COMDAT chunks. Do not
  // traverse DWARF sections. They are live, but they should not keep other
  // sections alive.
  // /includecoffsection keeps a section as if it were not a COMDAT.
  for (Chunk *c : ctx.driver.getChunks())
    if (auto *sc = dyn_cast<SectionChunk>(c)) {
      if (ctx.config.includeCoffSections.contains(sc->getSectionName()))
        sc->live = true;
      // What is live already has been walked where the roots are late.
      if (sc->live && !sc->isDWARF() && late.empty())
        worklist.push_back(sc);
    }

  // A section whose entity's instance the image takes from another has
  // nothing to keep.
  auto enqueue = [&](SectionChunk *c) {
    const SectionAux *aux = c->getAux();
    if (c->live || (aux && aux->preempted))
      return;
    c->live = true;
    if (added)
      added->push_back(c);
    worklist.push_back(c);
  };

  // A reference to a run's bounds keeps none of its sections, as under ELF's
  // -z start-stop-gc, except for runs named __libc_*: C libraries fill them
  // with entries that nothing else references.
  llvm::DenseMap<Symbol *, ArrayRef<SectionChunk *>> runs;
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    for (SymbolTable::SectionRun &run : symtab.sectionRuns)
      if (run.name.starts_with("__libc_"))
        for (Symbol *bound : {run.start, run.stop})
          if (bound)
            runs[bound] = run.chunks;
  });

  std::function<void(Symbol *)> addSym;

  // What refers to an import, and its stub, keeps them where the relocation
  // scan does not decide what the image holds of them.
  auto addImportFile = [&](ImportFile *file) {
    file->referenced = true;
    file->live |= !ctx.scanDecides;
    if (file->impchkThunk && file->impchkThunk->exitThunk)
      addSym(file->impchkThunk->exitThunk);
  };

  // A name that leads to other names is walked once: those of a stub and of
  // its body lead to each other.
  llvm::DenseSet<Defined *> walked;
  addSym = [&](Symbol *s) {
    Defined *b = s->getDefined();
    if (!b || ((b->split || isa<DefinedLocalImport, DefinedSynthetic>(b)) &&
               !walked.insert(b).second))
      return;
    if (auto *sym = dyn_cast<DefinedRegular>(b)) {
      // A compiler's cell that the scan reads as a pointer keeps what it
      // points to, and itself only where a site still reads it.
      if (!ctx.symtab.getAux(b).pointerCell)
        enqueue(sym->getChunk());
    } else if (auto *sym = dyn_cast<DefinedImportData>(b)) {
      addImportFile(sym->file);
    } else if (auto *sym = dyn_cast<DefinedImportThunk>(b)) {
      addImportFile(sym->wrappedSym->file);
      sym->getChunk()->live |= !ctx.scanDecides;
    } else if (isa<DefinedSynthetic>(b)) {
      for (SectionChunk *c : runs.lookup(b))
        enqueue(c);
      // A thread-local's record states where the variable and its guard
      // lie.
      const SymbolAux &record = ctx.symtab.getAux(b);
      for (Symbol *part : {record.variable, record.guard})
        if (part)
          addSym(part);
      // A live reference to the name of a delay-loaded DLL's gate makes the
      // gate, which binds an import of the DLL.
      if (const ImportFile *file = record.gateOf) {
        getDelayGate(ctx, file);
        file->symtab.symAux[file->impSym].demand |= Demand::InWord;
      }
    } else if (auto *sym = dyn_cast<DefinedLocalImport>(b)) {
      // A cell of the link's own holds the image's instance until its writer
      // finds another, and where it finds none.
      addSym(sym->getChunk()->getTarget());
    }
    // What the link made or learned of a symbol names what the image then
    // holds too: a stub its body, a body that Windows selects its
    // candidates, and a resolver's cell what computes it and the stub that
    // calls reach where they cannot read it.
    if (b->split || isa<DefinedLocalImport>(b))
      for (Symbol *name : ctx.symtab.getAux(b).names)
        addSym(name);
  };

  // Add GC root chunks.
  for (Symbol *b : late.empty() ? ArrayRef<Symbol *>(ctx.config.gcroot) : late)
    addSym(b);

  while (!worklist.empty()) {
    SectionChunk *sc = worklist.pop_back_val();
    assert(sc->live && "We mark as live when pushing onto the worklist!");

    // Mark what each relocation of this section reaches as the image binds
    // it: a function reached only through the link's own pointer to it is
    // live, and of a symbol whose address another image provides, only a
    // call or jump reaches the image's copy.
    for (const coff_relocation &rel : sc->getRelocs())
      if (Symbol *b = getBound(*sc, rel))
        addSym(b);

    // Mark associative sections if any.
    for (SectionChunk &c : sc->children())
      enqueue(&c);

    // Mark EC entry thunks.
    if (Defined *entryThunk = sc->getEntryThunk())
      addSym(entryThunk);
  }
}
}
