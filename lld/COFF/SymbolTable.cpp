//===- SymbolTable.cpp ----------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "SymbolTable.h"
#include "COFFLinkerContext.h"
#include "Config.h"
#include "Driver.h"
#include "LTO.h"
#include "PDB.h"
#include "Symbols.h"
#include "lld/Common/ErrorHandler.h"
#include "lld/Common/Memory.h"
#include "lld/Common/Strings.h"
#include "lld/Common/Timer.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/DebugInfo/DIContext.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Mangler.h"
#include "llvm/LTO/LTO.h"
#include "llvm/Object/COFFModuleDefinition.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/GlobPattern.h"
#include "llvm/Support/Parallel.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Transforms/Utils/KCFIHash.h"
#include <utility>

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace llvm::support;

namespace lld::coff {

StringRef ltrim1(StringRef s, const char *chars) {
  if (!s.empty() && strchr(chars, s[0]))
    return s.substr(1);
  return s;
}

static COFFSyncStream errorOrWarn(COFFLinkerContext &ctx) {
  return {ctx, ctx.config.forceUnresolved ? DiagLevel::Warn : DiagLevel::Err};
}

// Causes the file associated with a lazy symbol to be linked in.
static void forceLazy(Symbol *s) {
  s->pendingArchiveLoad = true;
  switch (s->kind()) {
  case Symbol::Kind::LazyArchiveKind: {
    auto *l = cast<LazyArchive>(s);
    l->file->addMember(l->sym);
    break;
  }
  case Symbol::Kind::LazyObjectKind: {
    InputFile *file = cast<LazyObject>(s)->file;
    // FIXME: Remove this once we resolve all defineds before all undefineds in
    //        ObjFile::initializeSymbols().
    if (!file->lazy)
      return;
    file->lazy = false;
    file->symtab.ctx.driver.addFile(file);
    break;
  }
  case Symbol::Kind::LazyDLLSymbolKind: {
    auto *l = cast<LazyDLLSymbol>(s);
    l->file->makeImport(l->sym);
    break;
  }
  default:
    llvm_unreachable(
        "symbol passed to forceLazy is not a LazyArchive or LazyObject");
  }
}

// Returns the symbol in SC whose value is <= Addr that is closest to Addr.
// This is generally the global variable or function whose definition contains
// Addr. A typed object's label marks a point inside one and names nothing.
static Symbol *getSymbol(SectionChunk *sc, uint32_t addr) {
  DefinedRegular *candidate = nullptr;

  for (Symbol *s : sc->file->getSymbols()) {
    auto *d = dyn_cast_or_null<DefinedRegular>(s);
    if (!d || !d->data || d->file != sc->file || d->getChunk() != sc ||
        d->getValue() > addr ||
        (sc->file->typed &&
         d->getCOFFSymbol().getStorageClass() == IMAGE_SYM_CLASS_LABEL) ||
        (candidate && d->getValue() < candidate->getValue()))
      continue;

    candidate = d;
  }

  return candidate;
}

static std::vector<std::string> getSymbolLocations(BitcodeFile *file) {
  std::string res("\n>>> referenced by ");
  StringRef source = file->obj->getSourceFileName();
  if (!source.empty())
    res += source.str() + "\n>>>               ";
  res += toString(file);
  return {res};
}

static std::optional<std::pair<StringRef, uint32_t>>
getFileLineDwarf(const SectionChunk *c, uint32_t addr) {
  std::optional<DILineInfo> optionalLineInfo =
      c->file->getDILineInfo(addr, c->getSectionNumber() - 1);
  if (!optionalLineInfo)
    return std::nullopt;
  const DILineInfo &lineInfo = *optionalLineInfo;
  if (lineInfo.FileName == DILineInfo::BadString)
    return std::nullopt;
  return std::make_pair(saver().save(lineInfo.FileName), lineInfo.Line);
}

static std::optional<std::pair<StringRef, uint32_t>>
getFileLine(const SectionChunk *c, uint32_t addr) {
  // MinGW can optionally use codeview, even if the default is dwarf.
  std::optional<std::pair<StringRef, uint32_t>> fileLine =
      getFileLineCodeView(c, addr);
  // If codeview didn't yield any result, check dwarf in MinGW mode.
  if (!fileLine && c->file->symtab.ctx.config.mingw)
    fileLine = getFileLineDwarf(c, addr);
  return fileLine;
}

// Given a file and the index of a symbol in that file, returns a description
// of all references to that symbol from that file. If no debug information is
// available, returns just the name of the file, else one string per actual
// reference as described in the debug info.
// Returns up to maxStrings string descriptions, along with the total number of
// locations found.
static std::pair<std::vector<std::string>, size_t>
getSymbolLocations(ObjFile *file, uint32_t symIndex, size_t maxStrings) {
  struct Location {
    Symbol *sym;
    std::pair<StringRef, uint32_t> fileLine;
  };
  std::vector<Location> locations;
  size_t numLocations = 0;

  for (Chunk *c : file->getChunks()) {
    auto *sc = dyn_cast<SectionChunk>(c);
    if (!sc)
      continue;
    for (const coff_relocation &r : sc->getRelocs()) {
      if (r.SymbolTableIndex != symIndex)
        continue;
      numLocations++;
      if (locations.size() >= maxStrings)
        continue;

      std::optional<std::pair<StringRef, uint32_t>> fileLine =
          getFileLine(sc, r.VirtualAddress);
      Symbol *sym = getSymbol(sc, r.VirtualAddress);
      if (fileLine)
        locations.push_back({sym, *fileLine});
      else if (sym)
        locations.push_back({sym, {"", 0}});
    }
  }

  if (maxStrings == 0)
    return std::make_pair(std::vector<std::string>(), numLocations);

  if (numLocations == 0)
    return std::make_pair(
        std::vector<std::string>{"\n>>> referenced by " + toString(file)}, 1);

  std::vector<std::string> symbolLocations(locations.size());
  size_t i = 0;
  for (Location loc : locations) {
    llvm::raw_string_ostream os(symbolLocations[i++]);
    os << "\n>>> referenced by ";
    if (!loc.fileLine.first.empty())
      os << loc.fileLine.first << ":" << loc.fileLine.second
         << "\n>>>               ";
    os << toString(file);
    if (loc.sym)
      os << ":(" << toString(file->symtab.ctx, *loc.sym) << ')';
  }
  return std::make_pair(symbolLocations, numLocations);
}

std::vector<std::string> getSymbolLocations(ObjFile *file, uint32_t symIndex) {
  return getSymbolLocations(file, symIndex, SIZE_MAX).first;
}

static std::pair<std::vector<std::string>, size_t>
getSymbolLocations(InputFile *file, uint32_t symIndex, size_t maxStrings) {
  if (auto *o = dyn_cast<ObjFile>(file))
    return getSymbolLocations(o, symIndex, maxStrings);
  if (auto *b = dyn_cast<BitcodeFile>(file)) {
    std::vector<std::string> symbolLocations = getSymbolLocations(b);
    size_t numLocations = symbolLocations.size();
    if (symbolLocations.size() > maxStrings)
      symbolLocations.resize(maxStrings);
    return std::make_pair(symbolLocations, numLocations);
  }
  llvm_unreachable("unsupported file type passed to getSymbolLocations");
  return std::make_pair(std::vector<std::string>(), (size_t)0);
}

// For an undefined symbol, stores all files referencing it and the index of
// the undefined symbol in each file.
struct UndefinedDiag {
  Symbol *sym;
  struct File {
    InputFile *file;
    uint32_t symIndex;
  };
  std::vector<File> files;
};

void SymbolTable::reportUndefinedSymbol(const UndefinedDiag &undefDiag) {
  auto diag = errorOrWarn(ctx);
  diag << "undefined symbol: " << printSymbol(undefDiag.sym);

  const size_t maxUndefReferences = 3;
  size_t numDisplayedRefs = 0, numRefs = 0;
  for (const UndefinedDiag::File &ref : undefDiag.files) {
    auto [symbolLocations, totalLocations] = getSymbolLocations(
        ref.file, ref.symIndex, maxUndefReferences - numDisplayedRefs);

    numRefs += totalLocations;
    numDisplayedRefs += symbolLocations.size();
    for (const std::string &s : symbolLocations)
      diag << s;
  }
  if (numDisplayedRefs < numRefs)
    diag << "\n>>> referenced " << numRefs - numDisplayedRefs << " more times";

  // Hints
  StringRef name = undefDiag.sym->getName();
  StringRef var = name;
  var.consume_front("__imp_");
  var.consume_back("$tls");
  if (Symbol *offset = find(("__imp___tls_offset_" + var).str()))
    diag << "\nNOTE: " << toString(offset->getFile()) << " offers " << var
         << " as a thread-local of the loader's template, through "
            "link.exe's /experimental:tlsDllInterface (__tls_offset_"
         << var << "), which only foreign code can reach.";
  // The link writes the record of a variable it defines from what the
  // definition states, and a hidden or foreign one states none.
  if (isTlsRecordPointerName(name))
    if (auto *d = dyn_cast_or_null<Defined>(find(var)))
      diag << "\nNOTE: the definition of " << var << " in "
           << toString(d->getFile())
           << " states no record: it is hidden there, or of an object that "
              "states no thread-local model";
  if (Symbol *record = find(("__imp_" + name + "$tls").str()))
    diag << "\nNOTE: " << name << " is a thread-local of "
         << toString(record->getFile())
         << ", which other images reach through its record " << name
         << "$tls, as code compiled without -fdirect-access-external-data "
            "does";
  if (name.consume_front("__imp_")) {
    Symbol *imp = find(name);
    if (imp && imp->isLazy()) {
      diag << "\nNOTE: a relevant symbol '" << imp->getName()
           << "' is available in " << toString(imp->getFile())
           << " but cannot be used because it is not an import library.";
    }
  }
}

bool SymbolTable::loadMinGWSymbols() {
  bool loaded = false;
  for (Symbol *sym : getSymbols()) {
    auto *undef = dyn_cast<Undefined>(sym);
    if (!undef || undef->getWeakAlias())
      continue;
    StringRef name = undef->getName();

    // A foreign importer's index function of X, under link.exe's
    // /experimental:tlsDllInterface, is that of the DLL that offers X's
    // offset, one import for each such DLL.
    if (StringRef x = name;
        x.consume_front("__imp___tls_safe_get_tls_index_")) {
      Symbol *offset = find(("__imp___tls_offset_" + x).str());
      if (offset && offset->isLazy() && !offset->pendingArchiveLoad) {
        forceLazy(offset);
        loaded = true;
      } else if (auto *o = dyn_cast_or_null<DefinedImportData>(offset)) {
        StringRef dll = o->getDLLName();
        undef->setWeakAlias(findImport("__imp___tls_safe_get_tls_index$" + dll,
                                       "the index of " + x, dll, true,
                                       "__tls_safe_get_tls_index"));
      }
      continue;
    }

    // A KCFI thunk that the image's calls name tests the code range of each
    // DLL of ours whose code holds its type, through that DLL's own names for
    // the range's bounds, which are asked for.
    if (TypeName t = COFF::parseKCFITypeName(name);
        t.Form && t.Form != TypeName::Extent && !t.Local && !ctx.hybridSymtab &&
        !isEC()) {
      uint32_t id = machine == AMD64 ? getX86KCFIType(t.Id) : t.Id;
      for (const LoadedImage &image : ctx.images) {
        if (!llvm::is_contained(llvm::make_first_range(image.code), id))
          continue;
        for (StringRef bound :
             {"__imp___llvm_code_start$", "__imp___llvm_code_end$"}) {
          std::string of = (bound + image.stated.Name).str();
          if (find(of))
            continue;
          addUndefined(saver().save(of));
          loaded = true;
        }
      }
      continue;
    }

    if (machine == I386 && ctx.config.stdcallFixup) {
      // Check if we can resolve an undefined decorated symbol by finding
      // the intended target as an undecorated symbol (only with a leading
      // underscore).
      StringRef origName = name;
      StringRef baseName = name;
      // Trim down stdcall/fastcall/vectorcall symbols to the base name.
      baseName = ltrim1(baseName, "_@");
      baseName = baseName.substr(0, baseName.find('@'));
      // Add a leading underscore, as it would be in cdecl form.
      std::string newName = ("_" + baseName).str();
      Symbol *l;
      if (newName != origName && (l = find(newName)) != nullptr) {
        // If we found a symbol and it is lazy; load it.
        if (l->isLazy() && !l->pendingArchiveLoad) {
          Log(ctx) << "Loading lazy " << l->getName() << " from "
                   << l->getFile()->getName() << " for stdcall fixup";
          forceLazy(l);
        }
        // If it's lazy or already defined, hook it up as weak alias.
        if (l->isLazy() || isa<Defined>(l)) {
          if (ctx.config.warnStdcallFixup)
            Warn(ctx) << "Resolving " << origName << " by linking to "
                      << newName;
          else
            Log(ctx) << "Resolving " << origName << " by linking to "
                     << newName;
          undef->setWeakAlias(l);
          continue;
        }
      }
    }

    // If we have an undefined symbol, but we have a lazy symbol we could
    // load, load it. A typed object's undefined __imp_X also loads what
    // defines X, which binds to it through a local pointer, and its X the
    // record of another image's thread-local. A strong __imp_X refers to X
    // strongly, which ends another object's weak reference to X.
    bool isImp = name.starts_with("__imp_");
    if (auto *x = dyn_cast_or_null<Undefined>(isImp && undef->keepsNoWeakDefault
                                                  ? find(name.substr(6))
                                                  : nullptr);
        x && x->weakAlias && (x->isUsedInTypedObj || undef->isUsedInTypedObj)) {
      addStrongReference(x);
      loaded |= !x->weakAlias && x->pendingArchiveLoad;
    }
    if (!sym->isUsedInTypedObj && (isImp || !ctx.config.autoImport))
      continue;
    // A typed object's __imp_X$tls or __imp_X$val reads what X's member
    // defines with X.
    StringRef local = name.substr(isImp ? 6 : 0);
    if (isImp && sym->isUsedInTypedObj && !local.consume_back("$tls"))
      local.consume_back("$val");
    Symbol *l = find(isImp ? local : ("__imp_" + name).str());
    if (!l && !isImp && sym->isUsedInTypedObj)
      l = find(("__imp_" + name + "$tls").str());
    if (!l || l->pendingArchiveLoad || !l->isLazy()) {
      // X$tp, the entry passed the thread pointer, is X where nothing
      // offers it: another producer's function has X alone.
      if (StringRef plain = name; ctx.typedImage && !sym->pendingArchiveLoad &&
                                  plain.consume_back("$tp")) {
        Symbol *x = find(plain);
        if (x && x->isLazy() && !x->pendingArchiveLoad) {
          forceLazy(x);
          loaded = true;
        } else if (auto *d = dyn_cast_or_null<Defined>(x)) {
          undef->setWeakAlias(d);
        }
      }
      continue;
    }
    Log(ctx) << "Loading lazy " << l->getName() << " from "
             << l->getFile()->getName() << " for "
             << (isImp ? name : "automatic import");
    forceLazy(l);
    loaded = true;
  }

  // An executable that imports the thread-local runtime's release keeps
  // wincrt's last TLS callback, which calls it after the executable's own,
  // where a callback of its own or a thread-local destructor may read
  // thread-locals at a thread's end. The slot's own archive is wincrt's.
  auto *slot =
      dyn_cast_or_null<LazyArchive>(find(mangle("__wincrt_thread_end_slot")));
  Symbol *end = find(mangle("__wincrt_thread_end"));
  auto *offered = dyn_cast_or_null<LazyArchive>(end);
  if (slot && !ctx.config.dll &&
      (isa_and_nonnull<DefinedImportThunk, DefinedImportData>(end) ||
       (offered && identify_magic(offered->getMemberBuffer().getBuffer()) ==
                       file_magic::coff_import_library))) {
    bool reads = false;
    for (StringRef name :
         {"__cxa_thread_atexit", "__cxa_thread_atexit$tp",
          "__cxa_thread_atexit_impl", "__cxa_thread_atexit_impl$tp"})
      if (Symbol *s = find(mangle(name)))
        reads |= s->isUsedInRegularObj;
    for (ObjFile *f : ctx.objFileInstances)
      reads |= f->callbacks && f->parentName != slot->file->getName();
    for (BitcodeFile *f : bitcodeFileInstances)
      reads |= f->callbacks && f->parentName != slot->file->getName();
    if (reads) {
      forceLazy(slot);
      loaded = true;
    }
  }
  return loaded;
}

Defined *SymbolTable::impSymbol(StringRef name) {
  if (name.starts_with("__imp_"))
    return nullptr;
  return dyn_cast_or_null<Defined>(find(("__imp_" + name).str()));
}

bool SymbolTable::handleMinGWAutomaticImport(Symbol *sym, StringRef name) {
  Defined *imp = impSymbol(name);
  if (!imp)
    return false;

  // Replace the reference directly to a variable with a reference
  // to the import address table instead. This obviously isn't right,
  // but we mark the symbol as isRuntimePseudoReloc, and a later pass
  // will add runtime pseudo relocations for every relocation against
  // this Symbol. The runtime pseudo relocation framework expects the
  // reference itself to point at the IAT entry.
  size_t impSize = 0;
  if (isa<DefinedImportData>(imp)) {
    Log(ctx) << "Automatically importing " << name << " from "
             << cast<DefinedImportData>(imp)->getDLLName();
    impSize = sizeof(DefinedImportData);
  } else if (isa<DefinedRegular>(imp)) {
    Log(ctx) << "Automatically importing " << name << " from "
             << toString(cast<DefinedRegular>(imp)->file);
    impSize = sizeof(DefinedRegular);
  } else {
    Warn(ctx) << "unable to automatically import " << name << " from "
              << imp->getName() << " from " << imp->getFile()
              << "; unexpected symbol type";
    return false;
  }
  sym->replaceKeepingName(imp, impSize);
  sym->isRuntimePseudoReloc = true;

  // There may exist symbols named .refptr.<name> which only consist
  // of a single pointer to <name>. If it turns out <name> is
  // automatically imported, we don't need to keep the .refptr.<name>
  // pointer at all, but redirect all accesses to it to the IAT entry
  // for __imp_<name> instead, and drop the whole .refptr.<name> chunk.
  DefinedRegular *refptr =
      dyn_cast_or_null<DefinedRegular>(find((".refptr." + name).str()));
  if (refptr && refptr->getChunk()->getSize() == ctx.config.wordsize) {
    SectionChunk *sc = dyn_cast_or_null<SectionChunk>(refptr->getChunk());
    if (sc && sc->getRelocs().size() == 1 && *sc->symbols().begin() == sym) {
      Log(ctx) << "Replacing .refptr." << name << " with " << imp->getName();
      refptr->getChunk()->live = false;
      refptr->replaceKeepingName(imp, impSize);
    }
  }
  return true;
}

/// Helper function for reportUnresolvable and resolveRemainingUndefines.
/// This function emits an "undefined symbol" diagnostic for each symbol in
/// undefs. If localImports is not nullptr, it also emits a "locally
/// defined symbol imported" diagnostic for symbols in localImports.
/// objFiles and bitcodeFiles (if not nullptr) are used to report where
/// undefined symbols are referenced.
void SymbolTable::reportProblemSymbols(
    const SmallPtrSetImpl<Symbol *> &undefs,
    const DenseMap<Symbol *, Symbol *> *localImports, bool needBitcodeFiles) {
  // Return early if there is nothing to report (which should be
  // the common case).
  if (undefs.empty() && (!localImports || localImports->empty()))
    return;

  for (Symbol *b : ctx.config.gcroot) {
    if (undefs.contains(b))
      errorOrWarn(ctx) << "<root>: undefined symbol: " << printSymbol(b);
    if (localImports)
      if (Symbol *imp = localImports->lookup(b))
        Warn(ctx) << "<root>: locally defined symbol imported: "
                  << printSymbol(imp) << " (defined in "
                  << toString(imp->getFile()) << ") [LNK4217]";
  }

  std::vector<UndefinedDiag> undefDiags;
  DenseMap<Symbol *, int> firstDiag;

  auto processFile = [&](InputFile *file, ArrayRef<Symbol *> symbols) {
    uint32_t symIndex = (uint32_t)-1;
    for (Symbol *sym : symbols) {
      ++symIndex;
      if (!sym)
        continue;
      if (undefs.contains(sym)) {
        auto [it, inserted] = firstDiag.try_emplace(sym, undefDiags.size());
        if (inserted)
          undefDiags.push_back({sym, {{file, symIndex}}});
        else
          undefDiags[it->second].files.push_back({file, symIndex});
      }
      if (localImports)
        if (Symbol *imp = localImports->lookup(sym))
          Warn(ctx) << file
                    << ": locally defined symbol imported: " << printSymbol(imp)
                    << " (defined in " << imp->getFile() << ") [LNK4217]";
    }
  };

  for (ObjFile *file : ctx.objFileInstances)
    processFile(file, file->getSymbols());

  if (needBitcodeFiles)
    for (BitcodeFile *file : bitcodeFileInstances)
      processFile(file, file->getSymbols());

  for (const UndefinedDiag &undefDiag : undefDiags)
    reportUndefinedSymbol(undefDiag);
}

void SymbolTable::reportUnresolvable() {
  SmallPtrSet<Symbol *, 8> undefs;
  for (Symbol *sym : getSymbols()) {
    auto *undef = dyn_cast<Undefined>(sym);
    if (!undef || sym->deferUndefined)
      continue;
    if (undef->getWeakAlias())
      continue;
    StringRef name = undef->getName();
    if (name.starts_with("__imp_")) {
      Symbol *imp = find(name.substr(strlen("__imp_")));
      if (Defined *def = imp ? imp->getDefined() : nullptr) {
        def->isUsedInRegularObj = true;
        continue;
      }
    }
    if (name.contains("_PchSym_"))
      continue;
    // What the link defines only once code is generated: a sealed value that
    // a typed object reads, and the bounds of the loader's template.
    if ((sym->isUsedInTypedObj && name.starts_with("__imp_") &&
         (name.ends_with("$init") || name.ends_with("$val"))) ||
        (ctx.typedImage && (name == "_tls_start" || name == "_tls_end")))
      continue;
    if ((ctx.config.autoImport || sym->isUsedInTypedObj) && impSymbol(name))
      continue;
    if (sym->isUsedInTypedObj && isa_and_nonnull<DefinedImportData>(
                                     find(("__imp_" + name + "$tls").str())))
      continue;
    undefs.insert(sym);
  }

  reportProblemSymbols(undefs, /*localImports=*/nullptr, true);
}

void SymbolTable::addStartStopSymbols() {
  for (StringRef name : {"_etext", "etext", "_edata", "edata", "_end", "end"}) {
    Symbol *sym = find(mangle(name));
    if (!isa_and_nonnull<Undefined>(sym) || !sym->isUsedInRegularObj)
      continue;
    // A plain reference, or a weak one, which resolves to its zero default.
    Symbol *alias = cast<Undefined>(sym)->getWeakAlias();
    if (alias && !isAbsoluteZero(alias))
      continue;
    if (!alias)
      replaceSymbol<DefinedSynthetic>(sym, sym->getName(), nullptr);
    boundarySymbols.push_back(sym);
  }

  // So is the loader's thread-local template in an image with typed objects:
  // the .tls sections of objects that state no thread-local model, which
  // _tls_start and _tls_end bound.
  MapVector<StringRef, SectionRun> runs;
  for (Chunk *c : ctx.driver.getChunks())
    if (auto *sc = dyn_cast<SectionChunk>(c); sc && &sc->file->symtab == this)
      if (StringRef name = sc->getSectionName().split('$').first;
          isValidCIdentifier(name) ||
          (name == ".tls" && ctx.typedImage && !sc->file->tlsModel))
        runs[name].chunks.push_back(sc);
  if (ctx.typedImage)
    runs.try_emplace(".tls");

  for (auto &[name, run] : runs) {
    // A bound is the link's where an object refers to it and nothing defines
    // it, unless an input defines the other. An object of the owned model
    // defines no bound of the loader's template.
    bool tls = name == ".tls";
    Symbol *start =
        find(mangle(tls ? "_tls_start" : ("__start_" + name).str()));
    Symbol *stop = find(mangle(tls ? "_tls_end" : ("__stop_" + name).str()));
    for (Symbol *bound : {start, stop})
      if (auto *d = dyn_cast_or_null<DefinedRegular>(bound);
          tls && d && d->getFile()->tlsModel)
        Err(ctx) << d->getFile() << ": defines " << d->getName()
                 << ", the bound of the loader's thread-local template, "
                    "which the linker defines";
    bool isStart =
        isa_and_nonnull<Undefined>(start) && start->isUsedInRegularObj;
    bool isStop = isa_and_nonnull<Undefined>(stop) && stop->isUsedInRegularObj;
    if (!isStart && !isStop)
      continue;
    if (Symbol *other = isStart ? stop : start;
        isStart != isStop && isa_and_nonnull<Defined>(other)) {
      Err(ctx) << (isStart ? start : stop)->getName()
               << " cannot be defined by the linker: " << other->getName()
               << " is defined by an input";
      continue;
    }
    run.name = name;
    run.start = isStart ? start : nullptr;
    run.stop = isStop ? stop : nullptr;
    for (Symbol *sym : {run.start, run.stop})
      if (sym)
        replaceSymbol<DefinedSynthetic>(sym, sym->getName(), nullptr);
    // Folding a section of the run away would drop an entry.
    for (SectionChunk *sc : run.chunks)
      sc->keepDistinct = true;
    if (tls)
      ctx.tlsEnd = run.stop;
    sectionRuns.push_back(std::move(run));
  }
}

void SymbolTable::resolveRemainingUndefines(std::vector<Undefined *> &aliases) {
  llvm::TimeTraceScope timeScope("Resolve remaining undefined symbols");
  SmallPtrSet<Symbol *, 8> undefs;
  DenseMap<Symbol *, Symbol *> localImports;
  SmallVector<Undefined *, 0> sealed;
  // In an image of the owned thread-local model the word of its place is the
  // link's own: three words that it makes where a site or a thread-local's
  // record names them, once it knows the place.
  StringRef placeName = COFF::TP::RegisterImport;
  Symbol *place =
      !ctx.config.tlsModel.empty() && !isEC() ? find(placeName) : nullptr;
  // Where the relocations are scanned, a cell that a compiler made to hold
  // X's address alone, .refptr.X, one 64-bit word with no addend, is a
  // pointer to X as the link's own is, where X's instance is the image's
  // own: a site that reads it reaches X, and the cell, its own storage,
  // stays only where a site still reads it, or where another name reaches
  // its section, which then keeps it, with or without /opt:ref. On x86-64
  // only a typed object's sites take other forms.
  bool scanned =
      !ctx.hybridSymtab && !isEC() && (ctx.typedImage || machine == ARM64);
  uint16_t word =
      machine == ARM64 ? IMAGE_REL_ARM64_ADDR64 : IMAGE_REL_AMD64_ADDR64;

  for (Symbol *sym : getSymbols()) {
    auto *cell = scanned ? dyn_cast<DefinedRegular>(sym) : nullptr;
    SectionChunk *sc = cell ? cell->getChunk() : nullptr;
    ArrayRef<coff_relocation> rels =
        sc ? sc->getRelocs() : ArrayRef<coff_relocation>();
    auto *x =
        rels.size() == 1 && cell->getName().starts_with(".refptr.") &&
                (machine == ARM64 || sc->file->typed) && rels[0].Type == word &&
                !rels[0].VirtualAddress && sc->getSize() == 8 &&
                llvm::count(sc->getContents(), 0) == 8
            ? dyn_cast_or_null<DefinedRegular>(sc->getRelocTarget(rels[0]))
            : nullptr;
    if (x && getScope(*this, x) != Scope::Preemptible &&
        !(sc->getAux() && sc->getAux()->named)) {
      sc->live = false;
      split(*this, cell, x);
      SymbolAux &aux = symAux[cell];
      aux.pointerCell = true;
      aux.names = {x};
      ctx.pointerCells = true;
      continue;
    }
    // X$tp follows X: another DLL's X$tp, where the image defines X or
    // imports it from a DLL of its own, stands for nothing but X.
    auto *tp = dyn_cast<DefinedImportThunk>(sym);
    StringRef plain = tp ? tp->getName() : "";
    if (Symbol *x = plain.consume_back("$tp") ? find(plain) : nullptr;
        ctx.typedImage && x &&
        (isa<DefinedCOFF>(x) ||
         (isa<DefinedImportThunk>(x) &&
          !cast<DefinedImportThunk>(x)
               ->wrappedSym->getDLLName()
               .equals_insensitive(tp->wrappedSym->getDLLName())))) {
      split(*this, tp->wrappedSym, x, x);
      continue;
    }
    auto *undef = dyn_cast<Undefined>(sym);
    if (!undef || sym == place)
      continue;
    if (!sym->isUsedInRegularObj)
      continue;

    StringRef name = undef->getName();

    // A weak alias may have been resolved, so check for that.
    if (undef->getWeakAlias()) {
      aliases.push_back(undef);
      continue;
    }

    // A KCFI type's thunk or extent is the link's, which the writer defines
    // once it knows what the image holds.
    if (TypeName t = COFF::parseKCFITypeName(name); t.Form) {
      replaceSymbol<DefinedAbsolute>(sym, ctx, name, uint64_t(0));
      ctx.typeNames.push_back({sym, t});
      continue;
    }

    // __kcfi_typeid_<f> is the KCFI type of f's calls, which an object that
    // takes f's address states, for assembly that names it.
    if (StringRef f = name; f.consume_front("__kcfi_typeid_")) {
      for (const COFFLinkerContext::TypeFlow &t : ctx.typeFlows)
        if (t.when == COFFLinkerContext::TypeFlow::Taken &&
            t.sym->getName() == f) {
          replaceSymbol<DefinedAbsolute>(sym, ctx, name, t.types[0]);
          break;
        }
      if (isa<DefinedAbsolute>(sym))
        continue;
    }

    // If we can resolve a symbol by removing __imp_ prefix, do that.
    // This odd rule is for compatibility with MSVC linker.
    if (name.starts_with("__imp_")) {
      // A typed object reads a sealed value, __imp_X$val or __imp_X$init, as
      // it reads a pointer of the image's own, which is made below.
      if (sym->isUsedInTypedObj &&
          (name.ends_with("$init") || name.ends_with("$val"))) {
        sealed.push_back(undef);
        continue;
      }
      auto findLocalSym = [&](StringRef n) {
        Symbol *sym = find(n);
        return sym ? sym->getDefined() : nullptr;
      };

      // The pointer to X$tp, where nothing offers X$tp, is X's.
      StringRef impName = name.substr(strlen("__imp_"));
      Defined *imp = findLocalSym(impName);
      if (StringRef plain = impName;
          !imp && ctx.typedImage && plain.consume_back("$tp"))
        imp = findLocalSym(plain);
      if (!imp && isEC()) {
        // Try to use the mangled symbol on ARM64EC.
        std::optional<std::string> mangledName =
            getArm64ECMangledFunctionName(impName);
        if (mangledName)
          imp = findLocalSym(*mangledName);
        if (!imp && impName.consume_front("aux_")) {
          // If it's a __imp_aux_ symbol, try skipping the aux_ prefix.
          imp = findLocalSym(impName);
          if (!imp && (mangledName = getArm64ECMangledFunctionName(impName)))
            imp = findLocalSym(*mangledName);
        }
      }
      // A strong reference never binds to the default of a weak one.
      auto *x = dyn_cast_or_null<Undefined>(find(impName));
      bool weak = x && (x->weakKind == Symbol::NoLibrary ||
                        x->weakKind == Symbol::Library);
      if (sym->keepsNoWeakDefault && weak &&
          (x->isUsedInTypedObj || sym->isUsedInTypedObj))
        imp = nullptr;
      // Nor does a weak one where a DLL imports what nothing defines: the
      // executable that loads it binds it, or it is null.
      if (weak && !sym->keepsNoWeakDefault &&
          ctx.config.unresolvedHostImports && ctx.config.dll &&
          !COFF::getSymbolVisibility(x->visibility << 8)) {
        undefs.insert(sym);
        continue;
      }
      // For a typed object, __imp_X of a weak external X whose default is an
      // import is that import's entry, as X is its thunk or the variable it
      // points to.
      auto *thunk = dyn_cast_or_null<DefinedImportThunk>(imp);
      Symbol *entry = thunk ? thunk->wrappedSym
                      : isa_and_nonnull<DefinedImportData>(imp)
                          ? impSymbol(imp->getName())
                          : nullptr;
      if (entry && sym->isUsedInTypedObj) {
        undef->setWeakAlias(entry);
        aliases.push_back(undef);
        continue;
      }
      if (imp) {
        // A function whose calls reach what its resolver returns reads this,
        // its cell, through the compiler's stub, which is its address. The
        // image's fill writes the cell with what the resolver returns, which
        // it calls through a pointer of its own; until then the cell holds
        // the body that the resolver names last, or zero.
        const SymbolAux &fact = getAux(imp);
        auto *resolver = dyn_cast_or_null<Defined>(fact.resolver.first);
        auto *serves = dyn_cast_or_null<Defined>(fact.resolver.second);
        DefinedLocalImport *call =
            resolver ? addLocalImport("__imp_" + resolver->getName(), resolver)
                     : nullptr;
        if (resolver && !serves)
          serves = make<DefinedAbsolute>(ctx, "__llvm_null", 0);
        DefinedLocalImport *pointer =
            resolver ? addLocalImport(name, serves, FillWord::Resolver, call)
                     : addLocalImport(name, imp);
        // The pointer to a weak reference's default imports nothing.
        pointer->getChunk()->reported = !weak;
        if (!weak)
          localImports[sym] = imp;
        if (resolver) {
          symAux[pointer].names = {call, imp};
          split(*this, pointer, imp, pointer);
          split(*this, imp, imp, pointer);
          symAux[pointer].kept = symAux[imp].kept = true;
        }
        continue;
      }
    }

    // We don't want to report missing Microsoft precompiled headers symbols.
    // A proper message will be emitted instead in PDBLinker::aquirePrecompObj
    if (name.contains("_PchSym_"))
      continue;

    if ((ctx.config.autoImport || sym->isUsedInTypedObj) &&
        handleMinGWAutomaticImport(sym, name))
      continue;

    // Another image's thread-local, which only a GOTTPOFF names, is read
    // through the word of its offset that its record gives.
    if (sym->isUsedInTypedObj && isa_and_nonnull<DefinedImportData>(
                                     find(("__imp_" + name + "$tls").str())))
      continue;

    undefs.insert(sym);
  }

  // The fill asks the runtime for the place, and a wide DLL's for the key.
  if (place && !isa<Defined>(place)) {
    findImport(placeName.drop_back(5), "the image's thread-local place");
    findImport(StringRef(COFF::TP::KeyImport).drop_back(4),
               "the key of the image's thread-locals");
  }
  // A sealed value is a word that the image's fill writes with the word that
  // import X holds, or with what X returns, and that holds zero until then;
  // the word an image itself defines holds its own value.
  for (Undefined *undef : sealed) {
    Symbol *sym = undef;
    if (!isa<Undefined>(sym))
      continue;
    StringRef name = undef->getName();
    bool init = name.ends_with("$init");
    StringRef pointer = name.drop_back(init ? 5 : 4);
    auto *own = dyn_cast_or_null<DefinedRegular>(find(pointer.substr(6)));
    if (own && !init) {
      undef->setWeakAlias(own);
      aliases.push_back(undef);
      continue;
    }
    Defined *source = findImport(pointer, "the word " + name);
    if (!source) {
      undefs.insert(sym);
      continue;
    }
    // What the word holds the fill knows and the link does not, so every
    // site that names the word reads it. The fill writes what a function
    // returns before what an import holds.
    Defined *zero = make<DefinedAbsolute>(ctx, name, 0);
    addLocalImport(name, zero, init ? FillWord::Init : FillWord::Value, source);
    SymbolAux &word = symAux[sym];
    word.names.push_back(source);
    word.rank = init ? 1 : 2;
    split(*this, zero, sym);
    symAux[zero].kept = true;
  }

  // Lay the pointers out by what they hold, so that reordering the inputs
  // moves none.
  llvm::stable_sort(localImportChunks, [](Chunk *a, Chunk *b) {
    return cast<LocalImportChunk>(a)->getTarget()->getName() <
           cast<LocalImportChunk>(b)->getTarget()->getName();
  });

  // A DLL linked as a shared object is on ELF imports what nothing defines
  // from the executable that loads it, by name: as a function where an object
  // refers to one, and as data otherwise.
  if (ctx.config.unresolvedHostImports && ctx.config.dll && !undefs.empty()) {
    DenseSet<StringRef> functions;
    for (ObjFile *file : ctx.objFileInstances)
      for (const SymbolRef &ref : file->getCOFFObj()->symbols())
        if (COFFSymbolRef s = file->getCOFFObj()->getCOFFSymbol(ref);
            s.isAnyUndefined() &&
            s.getComplexType() == IMAGE_SYM_DTYPE_FUNCTION)
          functions.insert(check(file->getCOFFObj()->getSymbolName(s)));
    StringSet<> imported;
    for (Symbol *sym : undefs) {
      StringRef name = sym->getName();
      name.consume_front("__imp_");
      if (imported.insert(name).second)
        ctx.driver.addFile(ImportFile::create(
            ctx, machine, name, "",
            functions.contains(name) ? IMPORT_CODE : IMPORT_DATA, IMPORT_NAME));
    }
    // What an object refers to directly, weakly too, is read through its
    // pointer where the import defines no thunk for it.
    undefs.remove_if([&](Symbol *sym) {
      return !isa<Undefined>(sym) ||
             handleMinGWAutomaticImport(sym, sym->getName());
    });
    llvm::erase_if(aliases, [&](Undefined *u) {
      return !isa<Undefined>(static_cast<Symbol *>(u)) ||
             (imported.contains(u->getName()) &&
              handleMinGWAutomaticImport(u, u->getName()));
    });
  }

  // Remaining undefined symbols are not fatal if /force is specified. They are
  // replaced with dummy defined symbols once none is left to automatically
  // import X, which would otherwise find __imp_X's dummy.
  if (ctx.config.forceUnresolved)
    for (Symbol *sym : undefs)
      replaceSymbol<DefinedAbsolute>(sym, ctx, sym->getName(), 0);

  // Where the relocations are scanned, the scan reports the pointers that
  // code still reads once it has decided each site.
  reportProblemSymbols(undefs,
                       ctx.config.warnLocallyDefinedImported && !scanned
                           ? &localImports
                           : nullptr,
                       false);
}

std::pair<Symbol *, bool> SymbolTable::insert(StringRef name) {
  CachedHashStringRef key(name);
  auto [it, inserted] = symMap.try_emplace(key, symVector.size());
  if (!inserted)
    return {symVector[it->second], false};

  Symbol *sym = reinterpret_cast<Symbol *>(make<SymbolUnion>());
  sym->isUsedInRegularObj = false;
  sym->pendingArchiveLoad = false;
  sym->canInline = true;
  symVector.push_back(sym);
  if (isEC() && name.starts_with("EXP+"))
    expSymbols.push_back(sym);

  if (auto ai = archiveSymbols.find(key); ai != archiveSymbols.end()) {
    replaceSymbol<LazyArchive>(sym, ai->second.first, ai->second.second);
    return {sym, false};
  }
  return {sym, true};
}

std::pair<Symbol *, bool> SymbolTable::insert(StringRef name, InputFile *file) {
  std::pair<Symbol *, bool> result = insert(name);
  if (!file || !isa<BitcodeFile>(file))
    result.first->isUsedInRegularObj = true;
  return result;
}

void SymbolTable::initializeLoadConfig() {
  auto sym =
      dyn_cast_or_null<DefinedRegular>(findUnderscore("_load_config_used"));
  if (!sym) {
    if (isEC()) {
      Warn(ctx) << "EC version of '_load_config_used' is missing";
      return;
    }
    if (ctx.config.machine == ARM64X) {
      Warn(ctx) << "native version of '_load_config_used' is missing for "
                   "ARM64X target";
      return;
    }
    if (ctx.config.guardCF & GuardCFLevel::CF)
      Warn(ctx)
          << "Control Flow Guard is enabled but '_load_config_used' is missing";
    if (ctx.config.dependentLoadFlags)
      Warn(ctx) << "_load_config_used not found, /dependentloadflag will have "
                   "no effect";
    return;
  }

  SectionChunk *sc = sym->getChunk();
  if (!sc->hasData) {
    Err(ctx) << "_load_config_used points to uninitialized data";
    return;
  }
  uint64_t offsetInChunk = sym->getValue();
  if (offsetInChunk + 4 > sc->getSize()) {
    Err(ctx) << "_load_config_used section chunk is too small";
    return;
  }

  ArrayRef<uint8_t> secContents = sc->getContents();
  loadConfigSize =
      *reinterpret_cast<const ulittle32_t *>(&secContents[offsetInChunk]);
  if (offsetInChunk + loadConfigSize > sc->getSize()) {
    Err(ctx) << "_load_config_used specifies a size larger than its containing "
                "section chunk";
    return;
  }

  uint32_t expectedAlign = ctx.config.is64() ? 8 : 4;
  if (sc->getAlignment() < expectedAlign)
    Warn(ctx) << "'_load_config_used' is misaligned (expected alignment to be "
              << expectedAlign << " bytes, got " << sc->getAlignment()
              << " instead)";
  else if (!isAligned(Align(expectedAlign), offsetInChunk))
    Warn(ctx) << "'_load_config_used' is misaligned (section offset is 0x"
              << Twine::utohexstr(sym->getValue()) << " not aligned to "
              << expectedAlign << " bytes)";

  loadConfigSym = sym;
}

void SymbolTable::addEntryThunk(Symbol *from, Symbol *to) {
  entryThunks.push_back({from, to});
}

void SymbolTable::addExitThunk(Symbol *from, Symbol *to) {
  exitThunks[from] = to;
}

void SymbolTable::initializeECThunks() {
  if (!isArm64EC(ctx.config.machine))
    return;

  for (auto it : entryThunks) {
    Defined *to = it.second->getDefined();
    if (!to)
      continue;
    auto *from = dyn_cast_or_null<DefinedRegular>(it.first->getDefined());
    // We need to be able to add padding to the function and fill it with an
    // offset to its entry thunks. To ensure that padding the function is
    // feasible, functions are required to be COMDAT symbols with no offset.
    if (!from || !from->getChunk()->isCOMDAT() ||
        cast<DefinedRegular>(from)->getValue()) {
      Err(ctx) << "non COMDAT symbol '" << from->getName() << "' in hybrid map";
      continue;
    }
    from->getChunk()->setEntryThunk(to);
  }

  for (ImportFile *file : ctx.importFileInstances) {
    if (!file->impchkThunk)
      continue;

    Symbol *sym = exitThunks.lookup(file->thunkSym);
    if (!sym)
      sym = exitThunks.lookup(file->impECSym);
    if (sym)
      file->impchkThunk->exitThunk = sym->getDefined();
  }

  // On ARM64EC, the __imp_ symbol references the auxiliary IAT, while the
  // __imp_aux_ symbol references the regular IAT. However, x86_64 code expects
  // both to reference the regular IAT, so adjust the symbol if necessary.
  parallelForEach(ctx.objFileInstances, [&](ObjFile *file) {
    if (file->getMachineType() != AMD64)
      return;
    for (auto &sym : file->getMutableSymbols()) {
      auto impSym = dyn_cast_or_null<DefinedImportData>(sym);
      if (impSym && impSym->file->impchkThunk && sym == impSym->file->impECSym)
        sym = impSym->file->impSym;
    }
  });
}

void SymbolTable::initializeSameAddressThunks() {
  for (auto iter : ctx.config.sameAddresses) {
    auto sym = dyn_cast_or_null<DefinedRegular>(iter.first->getDefined());
    if (!sym || !sym->isLive())
      continue;
    auto nativeSym =
        dyn_cast_or_null<DefinedRegular>(iter.second->getDefined());
    if (!nativeSym || !nativeSym->isLive())
      continue;
    Defined *entryThunk = sym->getChunk()->getEntryThunk();
    if (!entryThunk)
      continue;

    // Replace symbols with symbols referencing the thunk. Store the original
    // symbol as equivalent DefinedSynthetic instances for use in the thunk
    // itself.
    auto symClone = make<DefinedSynthetic>(sym->getName(), sym->getChunk(),
                                           sym->getValue());
    auto nativeSymClone = make<DefinedSynthetic>(
        nativeSym->getName(), nativeSym->getChunk(), nativeSym->getValue());
    SameAddressThunkARM64EC *thunk =
        make<SameAddressThunkARM64EC>(nativeSymClone, symClone, entryThunk);
    sameAddressThunks.push_back(thunk);

    replaceSymbol<DefinedSynthetic>(sym, sym->getName(), thunk);
    replaceSymbol<DefinedSynthetic>(nativeSym, nativeSym->getName(), thunk);
  }
}

Symbol *SymbolTable::addUndefined(StringRef name, InputFile *f,
                                  bool overrideLazy) {
  auto [s, wasInserted] = insert(name, f);
  if (f && f->typed)
    s->isUsedInTypedObj = true;
  if (wasInserted || (s->isLazy() && overrideLazy)) {
    // A strong reference to a weak external still finds the lazy object. An
    // archive's symbol stays in archiveSymbols, whence every one enters.
    if (auto *l = dyn_cast<LazyObject>(s))
      lazyObjects.try_emplace(CachedHashStringRef(l->getName()), l->file);
    replaceSymbol<Undefined>(s, name);
    return s;
  }
  if (s->isLazy())
    forceLazy(s);
  return s;
}

// A strong reference drops a NOLIBRARY or LIBRARY weak alias and loads the
// archive member or lazy object the weak external kept out, and makes an
// import that it names one the loader binds.
void SymbolTable::addStrongReference(Symbol *s) {
  if (auto *thunk = dyn_cast<DefinedImportThunk>(s))
    thunk->wrappedSym->file->weak = false;
  auto *u = dyn_cast<Undefined>(s);
  if (!u || !u->weakAlias ||
      (u->weakKind != Symbol::NoLibrary && u->weakKind != Symbol::Library))
    return;
  u->setWeakAlias(nullptr);
  if (s->pendingArchiveLoad)
    return;
  CachedHashStringRef key(s->getName());
  if (auto it = archiveSymbols.find(key); it != archiveSymbols.end()) {
    s->pendingArchiveLoad = true;
    it->second.first->addMember(it->second.second);
  } else if (InputFile *f = lazyObjects.lookup(key); f && f->lazy) {
    s->pendingArchiveLoad = true;
    f->lazy = false;
    ctx.driver.addFile(f);
  }
}

Symbol *SymbolTable::addGCRoot(StringRef name, bool aliasEC) {
  Symbol *b = addUndefined(name);
  if (!b->isGCRoot) {
    b->isGCRoot = true;
    ctx.config.gcroot.push_back(b);
  }

  // On ARM64EC, a symbol may be defined in either its mangled or demangled form
  // (or both). Define an anti-dependency symbol that binds both forms, similar
  // to how compiler-generated code references external functions.
  if (aliasEC && isEC()) {
    if (std::optional<std::string> mangledName =
            getArm64ECMangledFunctionName(name)) {
      auto u = dyn_cast<Undefined>(b);
      if (u && !u->weakAlias) {
        Symbol *t = addUndefined(saver().save(*mangledName));
        u->setWeakAlias(t, Symbol::AntiDependency);
      }
    } else if (std::optional<std::string> demangledName =
                   getArm64ECDemangledFunctionName(name)) {
      Symbol *us = addUndefined(saver().save(*demangledName));
      auto u = dyn_cast<Undefined>(us);
      if (u && !u->weakAlias)
        u->setWeakAlias(b, Symbol::AntiDependency);
    }
  }
  return b;
}

// On ARM64EC, a function symbol may appear in both mangled and demangled forms:
// - ARM64EC archives contain only the mangled name, while the demangled symbol
//   is defined by the object file as an alias.
// - x86_64 archives contain only the demangled name (the mangled name is
//   usually defined by an object referencing the symbol as an alias to a guess
//   exit thunk).
// - ARM64EC import files contain both the mangled and demangled names for
//   thunks.
// If more than one archive defines the same function, this could lead
// to different libraries being used for the same function depending on how they
// are referenced. Avoid this by checking if the paired symbol is already
// defined before adding a symbol to the table.
template <typename T>
bool checkLazyECPair(SymbolTable *symtab, StringRef name, InputFile *f) {
  if (name.starts_with("__imp_"))
    return true;
  std::string pairName;
  if (std::optional<std::string> mangledName =
          getArm64ECMangledFunctionName(name))
    pairName = std::move(*mangledName);
  else if (std::optional<std::string> demangledName =
               getArm64ECDemangledFunctionName(name))
    pairName = std::move(*demangledName);
  else
    return true;

  Symbol *sym = symtab->find(pairName);
  if (!sym)
    return true;
  if (sym->pendingArchiveLoad)
    return false;
  if (auto u = dyn_cast<Undefined>(sym))
    return !u->weakAlias || u->isAntiDep();
  // If the symbol is lazy, allow it only if it originates from the same
  // archive.
  auto lazy = dyn_cast<T>(sym);
  return lazy && lazy->file == f;
}

// Returns whether the definition f offers for s is loaded. A weak alias keeps
// it out, except a LIBRARY one and an ARM64EC anti-dependency.
bool SymbolTable::loadsLazy(Symbol *s, InputFile *f) {
  auto *u = dyn_cast<Undefined>(s);
  if (!u || s->pendingArchiveLoad)
    return false;
  if (!u->weakAlias || u->isECAlias(machine) || u->weakKind == Symbol::Library)
    return true;
  if (u->weakKind == Symbol::WeakDefinition)
    warnWeakDefinition(s, f, u->weakAlias->getFile());
  return false;
}

// GNU ld loads an archive member that defines a weak definition's name.
void SymbolTable::warnWeakDefinition(Symbol *s, InputFile *lazy,
                                     InputFile *weak) {
  Warn(ctx) << lazy << " defines " << toString(ctx, *s)
            << ", whose weak definition in " << weak << " is used";
}

void SymbolTable::addLazyArchive(ArchiveFile *f, const Archive::Symbol &sym) {
  StringRef name = sym.getName();
  if (isEC() && !checkLazyECPair<LazyArchive>(this, name, f))
    return;
  CachedHashStringRef key(name);
  auto it = symMap.find(key);
  // The TLS directory of an image of the owned thread-local model is the one
  // that a member stating the model offers, whichever library comes first:
  // no other library's member that offers it is loaded.
  if (name == "_tls_used") {
    MemoryBufferRef mb =
        CHECK(CHECK(sym.getMember(), f).getMemoryBufferRef(), f);
    bool model = false;
    if (identify_magic(mb.getBuffer()) == file_magic::coff_object)
      if (auto obj = expectedToOptional(COFFObjectFile::create(mb)))
        for (const SectionRef &sec : (*obj)->sections())
          if (expectedToOptional(sec.getName()) == ".drectve")
            model = expectedToOptional(sec.getContents())
                        .value_or("")
                        .contains("_TLS_MODEL=");
    if (!tlsDirectory.empty()) {
      f->dropMember(sym);
      return;
    }
    if (model) {
      tlsDirectory =
          saver().save(f->getName() + "(" + mb.getBufferIdentifier() + ")");
      if (auto ai = archiveSymbols.find(key); ai != archiveSymbols.end()) {
        ai->second.first->dropMember(ai->second.second);
        ai->second = {f, sym};
      }
      if (auto *l = it == symMap.end()
                        ? nullptr
                        : dyn_cast<LazyArchive>(symVector[it->second])) {
        l->file->dropMember(l->sym);
        replaceSymbol<LazyArchive>(l, f, sym);
        return;
      }
    }
  }
  if (it == symMap.end()) {
    archiveSymbols.try_emplace(key, f, sym);
    // Hybrid links check each lazy symbol against its counterpart as they
    // enter it, and before the machine is known the link may become one.
    if (ctx.config.machine == IMAGE_FILE_MACHINE_UNKNOWN || ctx.hybridSymtab)
      insert(name);
    return;
  }
  Symbol *s = symVector[it->second];
  if (!loadsLazy(s, f)) {
    // A later strong reference to a weak external finds the member.
    if (isa<Undefined>(s))
      archiveSymbols.try_emplace(key, f, sym);
    return;
  }
  s->pendingArchiveLoad = true;
  f->addMember(sym);
}

void SymbolTable::addLazyObject(InputFile *f, StringRef n) {
  assert(f->lazy);
  if (isEC() && !checkLazyECPair<LazyObject>(this, n, f))
    return;
  auto [s, wasInserted] = insert(n, f);
  if (wasInserted) {
    replaceSymbol<LazyObject>(s, f, n);
    return;
  }
  if (!loadsLazy(s, f)) {
    if (isa<Undefined>(s))
      lazyObjects.try_emplace(CachedHashStringRef(n), f);
    return;
  }
  s->pendingArchiveLoad = true;
  f->lazy = false;
  ctx.driver.addFile(f);
}

void SymbolTable::addLazyDLLSymbol(DLLFile *f, DLLFile::Symbol *sym,
                                   StringRef n) {
  auto [s, wasInserted] = insert(n);
  if (wasInserted) {
    replaceSymbol<LazyDLLSymbol>(s, f, sym, n);
    return;
  }
  if (!loadsLazy(s, f))
    return;
  s->pendingArchiveLoad = true;
  f->makeImport(sym);
}

static std::string getSourceLocationBitcode(BitcodeFile *file) {
  std::string res("\n>>> defined at ");
  StringRef source = file->obj->getSourceFileName();
  if (!source.empty())
    res += source.str() + "\n>>>            ";
  res += toString(file);
  return res;
}

static std::string getSourceLocationObj(ObjFile *file, SectionChunk *sc,
                                        uint32_t offset, StringRef name) {
  std::optional<std::pair<StringRef, uint32_t>> fileLine;
  if (sc)
    fileLine = getFileLine(sc, offset);
  if (!fileLine)
    fileLine = file->getVariableLocation(name);

  std::string res;
  llvm::raw_string_ostream os(res);
  os << "\n>>> defined at ";
  if (fileLine)
    os << fileLine->first << ":" << fileLine->second << "\n>>>            ";
  os << toString(file);
  return res;
}

static std::string getSourceLocation(InputFile *file, SectionChunk *sc,
                                     uint32_t offset, StringRef name) {
  if (!file)
    return "";
  if (auto *o = dyn_cast<ObjFile>(file))
    return getSourceLocationObj(o, sc, offset, name);
  if (auto *b = dyn_cast<BitcodeFile>(file))
    return getSourceLocationBitcode(b);
  return "\n>>> defined at " + toString(file);
}

// Construct and print an error message in the form of:
//
//   lld-link: error: duplicate symbol: foo
//   >>> defined at bar.c:30
//   >>>            bar.o
//   >>> defined at baz.c:563
//   >>>            baz.o
void SymbolTable::reportDuplicate(Symbol *existing, InputFile *newFile,
                                  SectionChunk *newSc,
                                  uint32_t newSectionOffset) {
  COFFSyncStream diag(ctx, ctx.config.forceMultiple ? DiagLevel::Warn
                                                    : DiagLevel::Err);
  diag << "duplicate symbol: " << printSymbol(existing);

  DefinedRegular *d = dyn_cast<DefinedRegular>(existing);
  if (d && isa<ObjFile>(d->getFile())) {
    diag << getSourceLocation(d->getFile(), d->getChunk(), d->getValue(),
                              existing->getName());
  } else {
    diag << getSourceLocation(existing->getFile(), nullptr, 0, "");
  }
  diag << getSourceLocation(newFile, newSc, newSectionOffset,
                            existing->getName());
}

Symbol *SymbolTable::addAbsolute(StringRef n, COFFSymbolRef sym) {
  auto [s, wasInserted] = insert(n, nullptr);
  s->isUsedInRegularObj = true;
  if (wasInserted || isa<Undefined>(s) || s->isLazy())
    replaceSymbol<DefinedAbsolute>(s, ctx, n, sym);
  else if (auto *da = dyn_cast<DefinedAbsolute>(s)) {
    if (da->getVA() != sym.getValue())
      reportDuplicate(s, nullptr);
  } else if (!isa<DefinedCOFF>(s))
    reportDuplicate(s, nullptr);
  return s;
}

Symbol *SymbolTable::addAbsolute(StringRef n, uint64_t va) {
  auto [s, wasInserted] = insert(n, nullptr);
  s->isUsedInRegularObj = true;
  if (wasInserted || isa<Undefined>(s) || s->isLazy())
    replaceSymbol<DefinedAbsolute>(s, ctx, n, va);
  else if (auto *da = dyn_cast<DefinedAbsolute>(s)) {
    if (da->getVA() != va)
      reportDuplicate(s, nullptr);
  } else if (!isa<DefinedCOFF>(s))
    reportDuplicate(s, nullptr);
  return s;
}

Symbol *SymbolTable::addSynthetic(StringRef n, Chunk *c) {
  auto [s, wasInserted] = insert(n, nullptr);
  s->isUsedInRegularObj = true;
  if (wasInserted || isa<Undefined>(s) || s->isLazy())
    replaceSymbol<DefinedSynthetic>(s, n, c);
  else if (!isa<DefinedCOFF>(s))
    reportDuplicate(s, nullptr);
  return s;
}

Symbol *SymbolTable::addTlsRecord(Symbol *var, Symbol *guard, InputFile *file) {
  StringRef name = saver().save(var->getName() + "$tls");
  auto [s, wasInserted] = insert(name);
  // The record's bytes are the link's, which sizes and fills them once it
  // knows what reaches the record.
  if (wasInserted || isa<Undefined>(s) || s->isLazy()) {
    replaceSymbol<DefinedSynthetic>(
        s, name,
        make<Blob>(ctx, ".rdata",
                   IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
                   ArrayRef<uint8_t>(), 8));
    tlsRecords.push_back({s, file});
  } else if (getAux(s).variable != var) {
    reportDuplicate(s, file);
    return nullptr;
  }
  symAux[var].record = s;
  SymbolAux &e = symAux[s];
  e.variable = var;
  // Every copy of the variable names one guard: a second, of a copy that
  // the link discarded, would be of an initialization that never runs.
  if (guard && e.guard && e.guard != guard)
    Err(ctx) << "thread-local variable " << printSymbol(var)
             << " has the guard " << printSymbol(e.guard) << " and in " << file
             << " the guard " << printSymbol(guard);
  else if (guard)
    e.guard = guard;
  return s;
}

void SymbolTable::addOverrideDefault(unsigned slot,
                                     const COFFLinkOverrides::Default &d,
                                     StringRef key, const Twine &from) {
  bool typed = d.TypeId.has_value();
  for (auto [i, other] : enumerate(overrides.Slots)) {
    bool same = i == slot && other.Name == d.Name &&
                other.Forward == d.Forward && other.Drops == d.Drops &&
                (!typed || !other.TypeId || other.TypeId == d.TypeId);
    // A default of this image states no key: its key is the image's own.
    if (other.Name.empty() || same ||
        (i != slot && other.Name != d.Name &&
         (!typed || !other.TypeId || key.empty() ||
          overrides.PrefixKey.empty() || overrides.PrefixKey == key)))
      continue;
    Err(ctx) << from << ": overridable default " << d.Name << " of slot "
             << slot << " is not stated as " << other.Name << " of slot " << i
             << " is";
    return;
  }
  COFFLinkOverrides::Default &to = overrides.Slots[slot];
  if (!to.TypeId)
    to = d;
  if (typed && !key.empty())
    overrides.PrefixKey = key;
}

int SymbolTable::findOverrideSlot(StringRef name) const {
  for (auto [slot, d] : enumerate(overrides.Slots))
    if (!d.Name.empty() && d.Name == name)
      return slot;
  return -1;
}

Symbol *SymbolTable::addRegular(InputFile *f, StringRef n,
                                const coff_symbol_generic *sym, SectionChunk *c,
                                uint32_t sectionOffset, bool isWeak) {
  auto [s, wasInserted] = insert(n, f);
  if (wasInserted || !isa<DefinedRegular>(s) || s->isWeak)
    replaceSymbol<DefinedRegular>(s, f, n, /*IsCOMDAT*/ false,
                                  /*IsExternal*/ true, sym, c, isWeak);
  else if (!isWeak)
    reportDuplicate(s, f, c, sectionOffset);
  return s;
}

std::pair<DefinedRegular *, bool>
SymbolTable::addComdat(InputFile *f, StringRef n,
                       const coff_symbol_generic *sym) {
  auto [s, wasInserted] = insert(n, f);
  if (wasInserted || !isa<DefinedRegular>(s)) {
    replaceSymbol<DefinedRegular>(s, f, n, /*IsCOMDAT*/ true,
                                  /*IsExternal*/ true, sym, nullptr);
    return {cast<DefinedRegular>(s), true};
  }
  auto *existingSymbol = cast<DefinedRegular>(s);
  if (!existingSymbol->isCOMDAT)
    reportDuplicate(s, f);
  return {existingSymbol, false};
}

Symbol *SymbolTable::addCommon(InputFile *f, StringRef n, uint64_t size,
                               const coff_symbol_generic *sym, CommonChunk *c) {
  auto [s, wasInserted] = insert(n, f);
  if (wasInserted || !isa<DefinedCOFF>(s))
    replaceSymbol<DefinedCommon>(s, f, n, size, sym, c);
  else if (auto *dc = dyn_cast<DefinedCommon>(s))
    if (size > dc->getSize())
      replaceSymbol<DefinedCommon>(s, f, n, size, sym, c);
  return s;
}

DefinedImportData *SymbolTable::addImportData(StringRef n, ImportFile *f,
                                              Chunk *&location) {
  auto [s, wasInserted] = insert(n, nullptr);
  s->isUsedInRegularObj = true;
  if (wasInserted || isa<Undefined>(s) || s->isLazy()) {
    replaceSymbol<DefinedImportData>(s, n, f, location);
    return cast<DefinedImportData>(s);
  }

  reportDuplicate(s, f);
  return nullptr;
}

Defined *SymbolTable::addImportThunk(StringRef name, DefinedImportData *id,
                                     ImportThunkChunk *chunk) {
  auto [s, wasInserted] = insert(name, nullptr);
  s->isUsedInRegularObj = true;
  if (wasInserted || isa<Undefined>(s) || s->isLazy()) {
    replaceSymbol<DefinedImportThunk>(s, ctx, name, id, chunk);
    return cast<Defined>(s);
  }

  reportDuplicate(s, id->file);
  return nullptr;
}

void SymbolTable::addLibcall(StringRef name) {
  Symbol *sym = findUnderscore(name);
  if (!sym)
    return;

  if (auto *l = dyn_cast<LazyArchive>(sym)) {
    MemoryBufferRef mb = l->getMemberBuffer();
    if (isBitcode(mb))
      addUndefined(sym->getName());
  } else if (LazyObject *o = dyn_cast<LazyObject>(sym)) {
    if (isBitcode(o->file->mb))
      addUndefined(sym->getName());
  }
}

Symbol *SymbolTable::find(StringRef name) {
  CachedHashStringRef key(name);
  if (auto it = symMap.find(key); it != symMap.end())
    return symVector[it->second];
  // An archive's symbol enters under the archive's copy of the name, which
  // outlives the link.
  auto it = archiveSymbols.find(key);
  return it == archiveSymbols.end() ? nullptr : insert(it->first.val()).first;
}

DefinedLocalImport *SymbolTable::addLocalImport(const Twine &name,
                                                Defined *holds, int kind,
                                                Symbol *source) {
  std::string n = name.str();
  Symbol *s = find(n);
  if (!s || !isa<DefinedLocalImport>(s)) {
    // Where a definition has the name, the pointer has none in the table.
    if (s && isa<Defined>(s)) {
      s = make<DefinedLocalImport>(ctx, s->getName(), holds);
    } else {
      StringRef saved = s ? s->getName() : saver().save(n);
      s = s ? s : insert(saved).first;
      replaceSymbol<DefinedLocalImport>(s, ctx, saved, holds);
    }
    localImportChunks.push_back(cast<DefinedLocalImport>(s)->getChunk());
  }
  auto *li = cast<DefinedLocalImport>(s);
  li->getChunk()->setTarget(holds);
  if (kind >= 0)
    symAux[li].words.push_back(
        {li->getChunk(), 0, source ? source : li, 0, uint8_t(kind)});
  return li;
}

DefinedImportData *SymbolTable::findImport(const Twine &name, const Twine &why,
                                           StringRef dll, bool code,
                                           StringRef as) {
  StringRef n = saver().save(name.str());
  Symbol *s = find(n);
  if (auto *bound = dyn_cast_or_null<DefinedImportData>(s)) {
    if (dll.empty() || bound->getDLLName().equals_insensitive(dll))
      return bound;
    llvm::erase(ctx.importFileInstances, bound->file);
    if (Symbol *thunk = bound->file->thunkSym)
      replaceSymbol<Undefined>(thunk, thunk->getName());
    replaceSymbol<Undefined>(bound, n);
  }
  auto *l = dyn_cast_or_null<LazyArchive>(s);
  ArchiveFile *from = dll.empty() ? nullptr : ctx.getImage(dll).library;
  if (dll.empty() && l && !s->pendingArchiveLoad &&
      identify_magic(l->getMemberBuffer().getBuffer()) ==
          file_magic::coff_import_library)
    from = l->file;
  if (from && from->load(n)) {
    Log(ctx) << "Loading lazy " << n << " from " << from->getName() << " for "
             << why;
    if (auto *imp = dyn_cast_or_null<DefinedImportData>(find(n)))
      return imp;
  }
  if (dll.empty())
    return nullptr;
  ImportFile *file =
      ImportFile::create(ctx, machine, n.drop_front(strlen("__imp_")), dll,
                         code ? IMPORT_CODE : IMPORT_DATA,
                         as.empty() ? IMPORT_NAME : IMPORT_NAME_EXPORTAS, as);
  ctx.driver.addFile(file);
  return file->impSym;
}

Symbol *SymbolTable::findUnderscore(StringRef name) {
  if (machine == I386)
    return find(("_" + name).str());
  return find(name);
}

std::vector<Symbol *>
SymbolTable::findAll(function_ref<bool(StringRef)> match) {
  for (auto &i : archiveSymbols)
    if (match(i.first.val()))
      insert(i.first.val());
  std::vector<Symbol *> syms;
  for (Symbol *sym : symVector)
    if (match(sym->getName()))
      syms.push_back(sym);
  return syms;
}

Symbol *SymbolTable::findMangle(StringRef name) {
  if (Symbol *sym = find(name)) {
    if (auto *u = dyn_cast<Undefined>(sym)) {
      // We're specifically looking for weak aliases that ultimately resolve to
      // defined symbols, hence the call to getWeakAlias() instead of just using
      // the weakAlias member variable. This matches link.exe's behavior.
      if (Symbol *weakAlias = u->getWeakAlias())
        return weakAlias;
    } else {
      return sym;
    }
  }

  // Efficient fuzzy string lookup is impossible with a hash table, so iterate
  // the symbol table once and collect all possibly matching symbols into this
  // vector: those that start with name, possibly ignoring the first character
  // of name or of the symbol. Then compare each possibly matching symbol with
  // each possible mangling.
  std::vector<Symbol *> syms = findAll([&](StringRef s) {
    return s.starts_with(name) || s.starts_with(name.drop_front()) ||
           s.drop_front().starts_with(name) ||
           s.drop_front().starts_with(name.drop_front());
  });
  auto findByPrefix = [&syms](const Twine &t) -> Symbol * {
    std::string prefix = t.str();
    for (auto *s : syms)
      if (s->getName().starts_with(prefix))
        return s;
    return nullptr;
  };

  // For non-x86, just look for C++ functions.
  if (machine != I386)
    return findByPrefix("?" + name + "@@Y");

  if (!name.starts_with("_"))
    return nullptr;
  // Search for x86 stdcall function.
  if (Symbol *s = findByPrefix(name + "@"))
    return s;
  // Search for x86 fastcall function.
  if (Symbol *s = findByPrefix("@" + name.substr(1) + "@"))
    return s;
  // Search for x86 vectorcall function.
  if (Symbol *s = findByPrefix(name.substr(1) + "@@"))
    return s;
  // Search for x86 C++ non-member function.
  return findByPrefix("?" + name.substr(1) + "@@Y");
}

bool SymbolTable::findUnderscoreMangle(StringRef sym) {
  Symbol *s = findMangle(mangle(sym));
  return s && !isa<Undefined>(s);
}

// Symbol names are mangled by prepending "_" on x86.
StringRef SymbolTable::mangle(StringRef sym) {
  assert(machine != IMAGE_FILE_MACHINE_UNKNOWN);
  if (machine == I386)
    return saver().save("_" + sym);
  return sym;
}

StringRef SymbolTable::mangleMaybe(Symbol *s) {
  // If the plain symbol name has already been resolved, do nothing.
  Undefined *unmangled = dyn_cast<Undefined>(s);
  if (!unmangled)
    return "";

  // Otherwise, see if a similar, mangled symbol exists in the symbol table.
  Symbol *mangled = findMangle(unmangled->getName());
  if (!mangled)
    return "";

  // If we find a similar mangled symbol, make this an alias to it and return
  // its name.
  Log(ctx) << unmangled->getName() << " aliased to " << mangled->getName();
  unmangled->setWeakAlias(addUndefined(mangled->getName()));
  return mangled->getName();
}

// Windows specific -- find default entry point name.
//
// There are four different entry point functions for Windows executables,
// each of which corresponds to a user-defined "main" function. This function
// infers an entry point from a user-defined "main" function.
StringRef SymbolTable::findDefaultEntry() {
  assert(ctx.config.subsystem != IMAGE_SUBSYSTEM_UNKNOWN &&
         "must handle /subsystem before calling this");

  if (ctx.config.mingw)
    return mangle(ctx.config.subsystem == IMAGE_SUBSYSTEM_WINDOWS_GUI
                      ? "WinMainCRTStartup"
                      : "mainCRTStartup");

  if (ctx.config.subsystem == IMAGE_SUBSYSTEM_WINDOWS_GUI) {
    if (findUnderscoreMangle("wWinMain")) {
      if (!findUnderscoreMangle("WinMain"))
        return mangle("wWinMainCRTStartup");
      Warn(ctx) << "found both wWinMain and WinMain; using latter";
    }
    return mangle("WinMainCRTStartup");
  }
  if (findUnderscoreMangle("wmain")) {
    if (!findUnderscoreMangle("main"))
      return mangle("wmainCRTStartup");
    Warn(ctx) << "found both wmain and main; using latter";
  }
  return mangle("mainCRTStartup");
}

WindowsSubsystem SymbolTable::inferSubsystem() {
  if (ctx.config.dll)
    return IMAGE_SUBSYSTEM_WINDOWS_GUI;
  if (ctx.config.mingw)
    return IMAGE_SUBSYSTEM_WINDOWS_CUI;
  // Note that link.exe infers the subsystem from the presence of these
  // functions even if /entry: or /nodefaultlib are passed which causes them
  // to not be called.
  bool haveMain = findUnderscoreMangle("main");
  bool haveWMain = findUnderscoreMangle("wmain");
  bool haveWinMain = findUnderscoreMangle("WinMain");
  bool haveWWinMain = findUnderscoreMangle("wWinMain");
  if (haveMain || haveWMain) {
    if (haveWinMain || haveWWinMain) {
      Warn(ctx) << "found " << (haveMain ? "main" : "wmain") << " and "
                << (haveWinMain ? "WinMain" : "wWinMain")
                << "; defaulting to /subsystem:console";
    }
    return IMAGE_SUBSYSTEM_WINDOWS_CUI;
  }
  if (haveWinMain || haveWWinMain)
    return IMAGE_SUBSYSTEM_WINDOWS_GUI;
  return IMAGE_SUBSYSTEM_UNKNOWN;
}

void SymbolTable::addUndefinedGlob(StringRef arg) {
  Expected<GlobPattern> pat = GlobPattern::create(arg);
  if (!pat) {
    Err(ctx) << "/includeglob: " << toString(pat.takeError());
    return;
  }

  for (Symbol *sym : findAll([&](StringRef name) { return pat->match(name); }))
    addGCRoot(sym->getName());
}

// Convert stdcall/fastcall style symbols into unsuffixed symbols,
// with or without a leading underscore. (MinGW specific.)
static StringRef killAt(StringRef sym, bool prefix) {
  if (sym.empty())
    return sym;
  // Strip any trailing stdcall suffix
  sym = sym.substr(0, sym.find('@', 1));
  if (!sym.starts_with("@")) {
    if (prefix && !sym.starts_with("_"))
      return saver().save("_" + sym);
    return sym;
  }
  // For fastcall, remove the leading @ and replace it with an
  // underscore, if prefixes are used.
  sym = sym.substr(1);
  if (prefix)
    sym = saver().save("_" + sym);
  return sym;
}

static StringRef exportSourceName(ExportSource s) {
  switch (s) {
  case ExportSource::Directives:
    return "source file (directives)";
  case ExportSource::Export:
    return "/export";
  case ExportSource::ModuleDefinition:
    return "/def";
  case ExportSource::ExportAll:
    return "/export-all-symbols";
  case ExportSource::Symbol:
    return "source file (symbol)";
  default:
    llvm_unreachable("unknown ExportSource");
  }
}

static int exportSourcePriority(ExportSource s) {
  switch (s) {
  // What a symbol states of itself yields to a directive, which may give the
  // export an ordinal or another name, as a directive yields to an option.
  case ExportSource::Symbol:
    return 0;
  case ExportSource::Directives:
    return 1;
  case ExportSource::ExportAll:
    // Give directives (embedded in object files, from dllexport attributes)
    // and linker generated exports (from /export-all-symbols) differing
    // priority, to avoid warnings about conflicts between the two. In
    // practice, there shouldn't be any conflicts between the two, as both
    // should set the DATA flag consistently. Both have lower priority than
    // def files and explicit export arguments.
    return 2;
  case ExportSource::Export:
  case ExportSource::ModuleDefinition:
    // Give the same priority to export arguments and def files; this produces
    // warnings if they are duplicate and if they differ.
    return 3;
  default:
    llvm_unreachable("unknown ExportSource");
  }
}

// Performs error checking on all /export arguments.
// It also sets ordinals.
void SymbolTable::fixupExports() {
  llvm::TimeTraceScope timeScope("Fixup exports");
  // Symbol ordinals must be unique.
  std::set<uint16_t> ords;
  for (Export &e : exports) {
    if (e.ordinal == 0)
      continue;
    if (!ords.insert(e.ordinal).second)
      Fatal(ctx) << "duplicate export ordinal: " << e.name;
  }

  for (Export &e : exports) {
    if (!e.exportAs.empty()) {
      e.exportName = e.exportAs;
      continue;
    }

    StringRef sym =
        !e.forwardTo.empty() || e.extName.empty() ? e.name : e.extName;
    if (machine == I386 && sym.starts_with("_")) {
      // In MSVC mode, a fully decorated stdcall function is exported
      // as-is with the leading underscore (with type IMPORT_NAME).
      // In MinGW mode, a decorated stdcall function gets the underscore
      // removed, just like normal cdecl functions.
      if (ctx.config.mingw || !sym.contains('@')) {
        e.exportName = sym.substr(1);
        continue;
      }
    }
    if (isEC() && !e.data && !e.constant) {
      if (std::optional<std::string> demangledName =
              getArm64ECDemangledFunctionName(sym)) {
        e.exportName = saver().save(*demangledName);
        continue;
      }
    }
    e.exportName = sym;
  }

  if (ctx.config.killAt && machine == I386) {
    for (Export &e : exports) {
      e.name = killAt(e.name, true);
      e.exportName = killAt(e.exportName, false);
      e.extName = killAt(e.extName, true);
      e.symbolName = killAt(e.symbolName, true);
    }
  }

  // Uniquefy by name.
  DenseMap<StringRef, std::pair<Export *, unsigned>> map(exports.size());
  std::vector<Export> v;
  for (Export &e : exports) {
    auto pair = map.insert(std::make_pair(e.exportName, std::make_pair(&e, 0)));
    bool inserted = pair.second;
    if (inserted) {
      pair.first->second.second = v.size();
      v.push_back(e);
      continue;
    }
    Export *existing = pair.first->second.first;
    if (e == *existing)
      continue;
    if (e.name != existing->name) {
      // As in link.exe, the import library offers the symbol of an export
      // that takes another's name through EXPORTAS, importing that name, which
      // the export table holds once. A NONAME export names nothing, so beside
      // one, such an export is an export of its own.
      if (e.exportAs.empty() && existing->exportAs.empty())
        continue;
      if (e.noname || existing->noname) {
        v.push_back(e);
      } else if (!e.exportAs.empty()) {
        exportAsAliases.push_back(e);
      } else {
        exportAsAliases.push_back(*existing);
        *existing = e;
        v[pair.first->second.second] = e;
      }
      continue;
    }
    // If the existing export comes from .OBJ directives, we are allowed to
    // overwrite it with /DEF: or /EXPORT without any warning, as MSVC link.exe
    // does.
    // Also silently override exports from /export-all-symbols with ones from
    // def files and /EXPORT.
    int existingPriority = exportSourcePriority(existing->source);
    int newPriority = exportSourcePriority(e.source);
    if (existingPriority < newPriority) {
      // New definition with higher priority; don't warn, and replace the
      // existing definition with this one.
      *existing = e;
      v[pair.first->second.second] = e;
      continue;
    }
    if (existingPriority > newPriority) {
      // New definition with lower priority; ignore the new one silently
      // without warning.
      continue;
    }

    if (existing->source == e.source) {
      Warn(ctx) << "duplicate " << exportSourceName(existing->source)
                << " option: " << e.name;
    } else {
      Warn(ctx) << "duplicate export: " << e.name << " first seen in "
                << exportSourceName(existing->source) << ", now in "
                << exportSourceName(e.source);
    }
  }
  exports = std::move(v);

  // Sort by name.
  llvm::sort(exports, [](const Export &a, const Export &b) {
    return a.exportName < b.exportName;
  });
}

// A typed object states an export in the name of a definition in two ways.
//
// f@V is version V of f, exported under that name. f@@V is f's default
// version: the export table names it f@V, an import library gives it to a
// reference to f, so that a binary keeps the version it was linked against,
// the plain name f is exported beside it for what looks names up by hand,
// and in the image f binds it, as on ELF, where a definition of f itself is
// then a duplicate. A name whose version is digits alone is a calling
// convention's, and no version.
//
// X$so<K> and X$ap<K> are addresses K bytes inside X. An export of X that an
// option or a module-definition file states carries them with it, under the
// names it gives X; where a mark or a directive exports X, each of them has
// its own.
void SymbolTable::addNamedExports() {
  DenseMap<StringRef, SmallVector<Symbol *, 2>> interiors;
  for (Symbol *s : namedExports) {
    auto *d = dyn_cast<DefinedRegular>(s);
    if (!d)
      continue;
    StringRef name = s->getName();
    size_t at = name.find('@');
    if (at == StringRef::npos) {
      auto [base, offset] = name.rsplit('$');
      if (!base.empty() &&
          (offset.consume_front("so") || offset.consume_front("ap")) &&
          !offset.empty() && all_of(offset, isDigit))
        interiors[base].push_back(s);
      continue;
    }
    StringRef plain = name.take_front(at), version = name.substr(at + 1);
    bool isDefault = version.consume_front("@");
    if (plain.empty() || plain.starts_with("?") || version.empty() ||
        version.contains('@') || all_of(version, isDigit))
      continue;
    // The name states the export, which no mark adds to.
    d->isExported = true;
    Export e;
    e.name = name;
    e.sym = addGCRoot(name);
    e.data =
        !(d->getChunk()->getOutputCharacteristics() & IMAGE_SCN_MEM_EXECUTE);
    e.source = ExportSource::Directives;
    if (!isDefault) {
      exports.push_back(e);
      continue;
    }
    e.extName = plain;
    Export bare = e;
    bare.isPrivate = true;
    e.exportAs = saver().save(plain + "@" + version);
    exports.push_back(bare);
    exports.push_back(e);
    StringRef &bound = alternateNames.try_emplace(plain, name).first->second;
    if (bound != name)
      Err(ctx) << "duplicate default version of " << plain << ": " << bound
               << " and " << name;
    defaultVersions.emplace_back(plain, d);
  }
  namedExports.clear();
  // A default version stays listed until its plain name is seen to have a
  // definition of its own, which is reported once.
  size_t kept = 0;
  for (auto [plain, version] : defaultVersions) {
    if (auto *own = dyn_cast_or_null<Defined>(find(plain)))
      reportDuplicate(own, version->getFile(), version->getChunk(),
                      version->getValue());
    else
      defaultVersions[kept++] = {plain, version};
  }
  defaultVersions.resize(kept);
  if (interiors.empty())
    return;
  // An export made here is not looked at again: it is a version's, or one of
  // the addresses themselves.
  for (size_t i = 0, end = exports.size(); i != end; ++i) {
    // The addresses' own exports are appended while the list is walked.
    Export x = exports[i];
    auto it = interiors.find(x.symbolName.empty() ? x.name : x.symbolName);
    if (it == interiors.end() || x.source == ExportSource::Directives ||
        x.source == ExportSource::Symbol || !x.forwardTo.empty())
      continue;
    for (Symbol *s : it->second) {
      StringRef suffix = s->getName().substr(it->first.size());
      Export e;
      e.name = e.symbolName = s->getName();
      if (!x.extName.empty())
        e.extName = saver().save(x.extName + suffix);
      if (!x.exportAs.empty())
        e.exportAs = saver().save(x.exportAs + suffix);
      e.sym = addGCRoot(e.name);
      e.noname = x.noname;
      e.data = true;
      e.isPrivate = x.isPrivate;
      e.source = x.source;
      exports.push_back(e);
    }
  }
}

// An export of a name whose address another DLL provides becomes a forwarder
// to that DLL's export and roots nothing, so the image holds no thunk for it:
// a typed object's weak external that binds to that DLL's function, such as
// a destructor over an imported base, and a name whose instance the image
// takes from that DLL, which it so passes on. The image's import library
// then imports the name from the DLL that provides it. A foreign object's
// export of an import keeps link.exe's thunk. A DLL exports the cell of a
// function whose calls read one, as data, so that an importer's calls can
// read a copy of it.
void SymbolTable::forwardImportedExports() {
  DenseSet<Symbol *> forwarded;
  for (size_t i = 0, n = exports.size(); i != n; ++i) {
    Export &e = exports[i];
    const SymbolAux &fact = getAux(e.sym);
    if (auto *cell = fact.resolver.first ? dyn_cast_or_null<DefinedLocalImport>(
                                               fact.to[size_t(Need::Body)])
                                         : nullptr) {
      if (ctx.config.dll &&
          ctx.driver.addExport(*this, saver().save(e.sym->getName() + "$cell"),
                               cell))
        ctx.config.gcroot.push_back(cell);
      continue;
    }
    auto *u = dyn_cast_or_null<Undefined>(e.sym);
    Symbol *bound = u && u->isUsedInTypedObj ? u->getWeakAlias() : e.sym;
    if (!bound || !e.forwardTo.empty() ||
        !(u || e.sym->split || isa<DefinedImportData>(e.sym)))
      continue;
    auto *owner = dyn_cast_or_null<DefinedImportData>(
        bind(*this, bound, Need::Address).cell);
    if (!owner)
      continue;
    // The loader takes what follows a forwarder's last dot as the name, or
    // as the ordinal after a number sign.
    StringRef to = owner->getExternalName();
    if (to.contains('.')) {
      Err(ctx) << owner->file << ": cannot forward the export of "
               << toString(ctx, *e.sym) << ", which " << owner->getDLLName()
               << " exports as " << to << ", a name with a dot";
      continue;
    }
    e.forwardTo = saver().save(
        owner->getDLLName() + "." +
        (to.empty() ? "#" + Twine(owner->getOrdinal()) : Twine(to)));
    e.owner = owner->file;
    e.data = owner->file->hdr->getType() != IMPORT_CODE;
    // An importer names the export, not the alternate that /export found.
    forwarded.insert(e.sym);
    e.sym = nullptr;
    e.symbolName = "";
  }
  // The export roots nothing: an import that only it named is not imported.
  if (!forwarded.empty())
    llvm::erase_if(ctx.config.gcroot,
                   [&](Symbol *s) { return forwarded.contains(s); });
}

void SymbolTable::assignExportOrdinals() {
  // Assign unique ordinals if default (= 0).
  uint32_t max = 0;
  for (Export &e : exports)
    max = std::max(max, (uint32_t)e.ordinal);
  for (Export &e : exports)
    if (e.ordinal == 0)
      e.ordinal = ++max;
  if (max <= std::numeric_limits<uint16_t>::max())
    return;

  // Name the files that define the most exported symbols, which are where the
  // export set has to be narrowed.
  MapVector<InputFile *, uint32_t> counts;
  for (Export &e : exports)
    if (e.sym)
      ++counts[e.sym->getFile()];
  auto byCount = counts.takeVector();
  llvm::stable_sort(byCount, [](const auto &a, const auto &b) {
    return a.second > b.second;
  });
  auto diag = Fatal(ctx);
  diag << "too many exported symbols (got " << max << ", max "
       << Twine(std::numeric_limits<uint16_t>::max()) << ")";
  constexpr size_t maxFiles = 10;
  for (const auto &[file, count] : ArrayRef(byCount).take_front(maxFiles))
    diag << "\n>>> " << count << " defined in " << file;
  if (byCount.size() > maxFiles)
    diag << "\n>>> and " << byCount.size() - maxFiles << " more files";
}

void SymbolTable::parseModuleDefs(StringRef path) {
  llvm::TimeTraceScope timeScope("Parse def file");
  std::unique_ptr<MemoryBuffer> mb =
      CHECK(MemoryBuffer::getFile(path, /*IsText=*/false,
                                  /*RequiresNullTerminator=*/false,
                                  /*IsVolatile=*/true),
            "could not open " + path);
  COFFModuleDefinition m = check(parseCOFFModuleDefinition(
      mb->getMemBufferRef(), machine, ctx.config.mingw));

  // Include in /reproduce: output if applicable.
  ctx.driver.takeBuffer(std::move(mb));

  if (ctx.config.outputFile.empty())
    ctx.config.outputFile = std::string(saver().save(m.OutputFile));
  ctx.config.importName = std::string(saver().save(m.ImportName));
  if (m.ImageBase)
    ctx.config.imageBase = m.ImageBase;
  if (m.StackReserve)
    ctx.config.stackReserve = m.StackReserve;
  if (m.StackCommit)
    ctx.config.stackCommit = m.StackCommit;
  if (m.HeapReserve)
    ctx.config.heapReserve = m.HeapReserve;
  if (m.HeapCommit)
    ctx.config.heapCommit = m.HeapCommit;
  if (m.MajorImageVersion)
    ctx.config.majorImageVersion = m.MajorImageVersion;
  if (m.MinorImageVersion)
    ctx.config.minorImageVersion = m.MinorImageVersion;
  if (m.MajorOSVersion)
    ctx.config.majorOSVersion = m.MajorOSVersion;
  if (m.MinorOSVersion)
    ctx.config.minorOSVersion = m.MinorOSVersion;

  for (COFFShortExport e1 : m.Exports) {
    Export e2;
    // Renamed exports are parsed and set as "ExtName = Name". If Name has
    // the form "OtherDll.Func", it shouldn't be a normal exported
    // function but a forward to another DLL instead. This is supported
    // by both MS and GNU linkers.
    if (!e1.ExtName.empty() && e1.ExtName != e1.Name &&
        StringRef(e1.Name).contains('.')) {
      e2.name = saver().save(e1.ExtName);
      e2.forwardTo = saver().save(e1.Name);
    } else {
      e2.name = saver().save(e1.Name);
      e2.extName = saver().save(e1.ExtName);
    }
    e2.exportAs = saver().save(e1.ExportAs);
    e2.importName = saver().save(e1.ImportName);
    e2.ordinal = e1.Ordinal;
    e2.noname = e1.Noname;
    e2.data = e1.Data;
    e2.isPrivate = e1.Private;
    e2.constant = e1.Constant;
    e2.source = ExportSource::ModuleDefinition;
    exports.push_back(e2);
  }
}

// Parse a string of the form of "<from>=<to>".
void SymbolTable::parseAlternateName(StringRef s) {
  auto [from, to] = s.split('=');
  if (from.empty() || to.empty())
    Fatal(ctx) << "/alternatename: invalid argument: " << s;
  auto it = alternateNames.find(from);
  if (it != alternateNames.end() && it->second != to)
    Fatal(ctx) << "/alternatename: conflicts: " << s;
  alternateNames.insert(it, std::make_pair(from, to));
}

void SymbolTable::resolveAlternateNames() {
  // Add weak aliases. Weak aliases is a mechanism to give remaining
  // undefined symbols final chance to be resolved successfully.
  for (auto pair : alternateNames) {
    StringRef from = pair.first;
    StringRef to = pair.second;
    Symbol *sym = find(from);
    // For a typed object, an undefined __imp_A binds as a reference to A
    // would: to __imp_B where B is an import, and otherwise through a local
    // pointer to A's alternate.
    if (!sym) {
      auto *imp = dyn_cast_or_null<Undefined>(find(("__imp_" + from).str()));
      if (!imp || !imp->isUsedInTypedObj || imp->weakAlias)
        continue;
      Symbol *impTo = find(("__imp_" + to).str());
      if (impTo && (impTo->isLazy() || isa<Defined>(impTo))) {
        sym = imp;
        to = impTo->getName();
      } else if (Symbol *toSym = find(to); toSym && !isa<Undefined>(toSym)) {
        sym = addUndefined(from);
      } else {
        continue;
      }
    }
    if (auto *u = dyn_cast<Undefined>(sym)) {
      if (u->weakAlias) {
        // On ARM64EC, anti-dependency aliases are treated as undefined
        // symbols unless a demangled symbol aliases a defined one, which
        // is part of the implementation.
        if (!isEC() || !u->isAntiDep())
          continue;
        if (!isa<Undefined>(u->weakAlias) &&
            !isArm64ECMangledFunctionName(u->getName()))
          continue;
      }

      // Check if the destination symbol is defined. If not, skip it.
      // It may still be resolved later if more input files are added.
      // Also skip anti-dependency targets, as they can't be chained anyway.
      Symbol *toSym = find(to);
      if (!toSym)
        continue;
      auto toUndef = dyn_cast<Undefined>(toSym);
      if (toUndef && (!toUndef->weakAlias || toUndef->isAntiDep()))
        continue;
      toSym->isUsedInRegularObj = true;
      if (toSym->isLazy())
        forceLazy(toSym);
      u->setWeakAlias(toSym);
    }
  }
}

// Parses /aligncomm option argument.
void SymbolTable::parseAligncomm(StringRef s) {
  auto [name, align] = s.split(',');
  if (name.empty() || align.empty()) {
    Err(ctx) << "/aligncomm: invalid argument: " << s;
    return;
  }
  int v;
  if (align.getAsInteger(0, v)) {
    Err(ctx) << "/aligncomm: invalid argument: " << s;
    return;
  }
  alignComm[std::string(name)] = std::max(alignComm[std::string(name)], 1 << v);
}

Symbol *SymbolTable::addUndefined(StringRef name) {
  return addUndefined(name, nullptr, false);
}

std::string SymbolTable::printSymbol(Symbol *sym) const {
  std::string name = maybeDemangleSymbol(ctx, sym->getName());
  if (ctx.hybridSymtab)
    return name + (isEC() ? " (EC symbol)" : " (native symbol)");
  return name;
}

void SymbolTable::compileBitcodeFiles() {
  if (bitcodeFileInstances.empty())
    return;

  // Collect the bitcode library functions that are not safe to call because
  // they were not yet brought in the link. (Such symbols are lazy.)
  llvm::BumpPtrAllocator alloc;
  llvm::StringSaver saver(alloc);
  SmallVector<StringRef> bitcodeLibFuncs;
  // Triple must be captured before the bitcode is moved into the compiler.
  // Note that the below assumes that the set of possible libfuncs is roughly
  // equivalent for all bitcode translation units.
  llvm::Triple tt =
      llvm::Triple(bitcodeFileInstances.front()->obj->getTargetTriple());
  for (StringRef libFunc : lto::LTO::getLibFuncSymbols(tt, saver)) {
    if (Symbol *sym = find(libFunc)) {
      if (auto *l = dyn_cast<LazyArchive>(sym)) {
        if (isBitcode(l->getMemberBuffer()))
          bitcodeLibFuncs.push_back(libFunc);
      } else if (auto *o = dyn_cast<LazyObject>(sym)) {
        if (isBitcode(o->file->mb))
          bitcodeLibFuncs.push_back(libFunc);
      }
    }
  }

  ScopedTimer t(ctx.ltoTimer);
  lto.reset(new BitcodeCompiler(ctx));
  lto->setBitcodeLibFuncs(bitcodeLibFuncs);
  {
    llvm::TimeTraceScope addScope("Add bitcode file instances");
    for (BitcodeFile *f : bitcodeFileInstances)
      lto->add(*f);
  }

  for (InputFile *newObj : lto->compile()) {
    ObjFile *obj = cast<ObjFile>(newObj);
    obj->parse();
    ctx.objFileInstances.push_back(obj);
  }
  for (auto [sym, file, bytes] : exactMatchCopies)
    if (auto *d = dyn_cast<DefinedRegular>(sym);
        d && d->getChunk()->getContents() != bytes)
      reportDuplicate(sym, file);
}

void SymbolTable::waitForLTOCleanup() {
  if (lto)
    lto->waitForLTOCleanup();
}

} // namespace lld::coff
