//===- LTO.cpp ------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "LTO.h"
#include "Binding.h"
#include "COFFLinkerContext.h"
#include "Config.h"
#include "InputFiles.h"
#include "Symbols.h"
#include "lld/Common/Args.h"
#include "lld/Common/CommonLinkerContext.h"
#include "lld/Common/Filesystem.h"
#include "lld/Common/Strings.h"
#include "lld/Common/TargetOptionsCommandFlags.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/ADT/Twine.h"
#include "llvm/Bitcode/BitcodeWriter.h"
#include "llvm/DTLTO/DTLTO.h"
#include "llvm/IR/DiagnosticPrinter.h"
#include "llvm/LTO/Config.h"
#include "llvm/LTO/LTO.h"
#include "llvm/Support/Caching.h"
#include "llvm/Support/CodeGen.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/raw_ostream.h"
#include <cstddef>
#include <memory>
#include <string>
#include <vector>

using namespace llvm;
using namespace llvm::object;
using namespace lld;
using namespace lld::coff;

static AddBufferFn
createAddBufferFn(std::vector<std::unique_ptr<MemoryBuffer>> &files,
                  std::vector<std::string> &filenames) {
  return [&files, &filenames](unsigned task, const Twine &moduleName,
                              std::unique_ptr<MemoryBuffer> mb) {
    files[task] = std::move(mb);
    filenames[task] = moduleName.str();
  };
}

std::string BitcodeCompiler::getThinLTOOutputFile(StringRef path) {
  return lto::getThinLTOOutputFile(path, ctx.config.thinLTOPrefixReplaceOld,
                                   ctx.config.thinLTOPrefixReplaceNew);
}

lto::Config BitcodeCompiler::createConfig() {
  lto::Config c;
  c.LibraryOptions = &ctx.config.libraryOptions;
  c.PTO = PipelineTuningOptions(c.LibraryOptions);
  c.Options = initTargetOptionsFromCodeGenFlags();
  c.Options.EmitAddrsig = true;
  for (StringRef C : ctx.config.mllvmOpts)
    c.MllvmArgs.emplace_back(C.str());

  // Always emit a section per function/datum with LTO. LLVM LTO should get most
  // of the benefit of linker GC, but there are still opportunities for ICF.
  c.Options.FunctionSections = true;
  c.Options.DataSections = true;

  // Use static reloc model on 32-bit x86 because it usually results in more
  // compact code, and because there are also known code generation bugs when
  // using the PIC model (see PR34306).
  if (ctx.config.machine == COFF::IMAGE_FILE_MACHINE_I386)
    c.RelocModel = Reloc::Static;
  else
    c.RelocModel = Reloc::PIC_;
#ifndef NDEBUG
  c.DisableVerify = false;
#else
  c.DisableVerify = true;
#endif
  c.DiagHandler = diagnosticHandler;
  c.DwoDir = ctx.config.dwoDir.str();
  c.OptLevel = ctx.config.ltoo;
  c.CPU = getCPUStr();
  c.MAttrs = getMAttrs();
  std::optional<CodeGenOptLevel> optLevelOrNone = CodeGenOpt::getLevel(
      ctx.config.ltoCgo.value_or(args::getCGOptLevel(ctx.config.ltoo)));
  assert(optLevelOrNone && "Invalid optimization level!");
  c.CGOptLevel = *optLevelOrNone;
  c.AlwaysEmitRegularLTOObj = !ctx.config.ltoObjPath.empty();
  c.DebugPassManager = ctx.config.ltoDebugPassManager;
  c.CSIRProfile = std::string(ctx.config.ltoCSProfileFile);
  c.RunCSIRInstr = ctx.config.ltoCSProfileGenerate;
  c.PGOWarnMismatch = ctx.config.ltoPGOWarnMismatch;
  c.HasWholeProgramVisibility = ctx.config.ltoWholeProgramVisibility;
  c.ValidateAllVtablesHaveTypeInfos =
      ctx.config.ltoValidateAllVtablesHaveTypeInfos;
  c.AllVtablesHaveTypeInfos = ctx.config.ltoAllVtablesHaveTypeInfos;
  c.SampleProfile = ctx.config.ltoSampleProfileName;
  c.TimeTraceEnabled = ctx.config.timeTraceEnabled;
  c.TimeTraceGranularity = ctx.config.timeTraceGranularity;
  c.RemarksFilename = ctx.config.optRemarksFilename;
  c.RemarksPasses = ctx.config.optRemarksPasses;
  c.RemarksWithHotness = ctx.config.optRemarksWithHotness;
  c.RemarksHotnessThreshold = ctx.config.optRemarksHotnessThreshold;
  c.RemarksFormat = ctx.config.optRemarksFormat;

  if (ctx.config.emit == EmitKind::LLVM) {
    c.PreCodeGenModuleHook = [this](size_t task, const Module &m) {
      if (std::unique_ptr<raw_fd_ostream> os =
              openLTOOutputFile(ctx.config.outputFile))
        WriteBitcodeToFile(m, *os, false);
      return false;
    };
  } else if (ctx.config.emit == EmitKind::ASM) {
    c.CGFileType = CodeGenFileType::AssemblyFile;
    c.Options.MCOptions.AsmVerbose = true;
  }

  if (!ctx.config.saveTempsArgs.empty())
    checkError(c.addSaveTemps(std::string(ctx.config.outputFile) + ".",
                              /*UseInputModulePath*/ true,
                              ctx.config.saveTempsArgs));

  c.PTO.LoopVectorization = c.OptLevel > 1;
  c.PTO.SLPVectorization = c.OptLevel > 1;

  return c;
}

BitcodeCompiler::BitcodeCompiler(COFFLinkerContext &c) : ctx(c) {
  // Initialize indexFile.
  if (!ctx.config.thinLTOIndexOnlyArg.empty())
    indexFile = openFile(ctx.config.thinLTOIndexOnlyArg);

  // Initialize ltoObj.
  lto::ThinBackend backend;
  if (ctx.config.thinLTOIndexOnly) {
    auto OnIndexWrite = [&](StringRef S) { thinIndices.erase(S); };
    backend = lto::createWriteIndexesThinBackend(
        llvm::hardware_concurrency(ctx.config.thinLTOJobs),
        std::string(ctx.config.thinLTOPrefixReplaceOld),
        std::string(ctx.config.thinLTOPrefixReplaceNew),
        std::string(ctx.config.thinLTOPrefixReplaceNativeObject),
        ctx.config.thinLTOEmitImportsFiles, indexFile.get(), OnIndexWrite);
  } else {
    backend = lto::createInProcessThinBackend(
        llvm::heavyweight_hardware_concurrency(ctx.config.thinLTOJobs));
  }

  if (ctx.config.dtltoDistributor.empty())
    ltoObj = std::make_unique<lto::LTO>(createConfig(), backend,
                                        ctx.config.ltoPartitions);
  else
    ltoObj = std::make_unique<lto::DTLTO>(
        createConfig(), ctx.config.ltoPartitions,
        llvm::lto::LTO::LTOKind::LTOK_Default, nullptr,
        ctx.config.thinLTOEmitImportsFiles, ctx.config.thinLTOIndexOnly,
        ctx.config.outputFile, ctx.config.dtltoDistributor,
        ctx.config.dtltoDistributorArgs, ctx.config.dtltoCompiler,
        ctx.config.dtltoCompilerPrependArgs, ctx.config.dtltoCompilerArgs,
        createAddBufferFn(files, file_names),
        !ctx.config.saveTempsArgs.empty());
}

BitcodeCompiler::~BitcodeCompiler() = default;

void BitcodeCompiler::waitForLTOCleanup() {
  if (ltoObj)
    ltoObj->waitForCleanup();
}

// The object that LTO generates refers to the symbol anew where it still
// does, so the bitcode's references ask the link for nothing more.
static void undefine(Symbol *s) {
  replaceSymbol<Undefined>(s, s->getName());
  s->isUsedInTypedObj = false;
}

void BitcodeCompiler::add(BitcodeFile &f) {
  lto::InputFile &obj = *f.obj;
  unsigned symNum = 0;
  std::vector<Symbol *> symBodies = f.getSymbols();
  std::vector<lto::SymbolResolution> resols(symBodies.size());

  if (ctx.config.thinLTOIndexOnly)
    thinIndices.insert(obj.getName());

  // Provide a resolution to the LTO API for each symbol.
  for (const lto::InputFile::Symbol &objSym : obj.symbols()) {
    Symbol *sym = symBodies[symNum];
    lto::SymbolResolution &r = resols[symNum];
    ++symNum;

    // Ideally we shouldn't check for SF_Undefined but currently IRObjectFile
    // reports two symbols for module ASM defined. Without this check, lld
    // flags an undefined in IR with a definition in ASM as prevailing.
    // Once IRObjectFile is fixed to report only one symbol this hack can
    // be removed.
    r.Prevailing = !objSym.isUndefined() && sym->getFile() == &f;
    // A name whose needs part ways is reached as the link binds it, and a
    // thread-local whose record something names is reached through that. A
    // vague entity that the image shows the images loaded with it, a DLL's
    // export or an executable's offer, is named once LTO has compiled, so
    // it stays, as does an overridable default with a slot, which the link
    // names in its table after LTO.
    // A function passed its thread pointer is what code generation makes
    // its plain entry from, which LTO resolves apart, so what reaches the
    // plain entry keeps it.
    const SymbolAux &aux = f.symtab.getAux(sym);
    bool shown = aux.scope >= Scope::Bound;
    StringRef body = sym->getName();
    Symbol *plain =
        f.typed && body.consume_back("$tp") ? f.symtab.find(body) : nullptr;
    r.VisibleToRegularObj = sym->isUsedInRegularObj || sym->split || shown ||
                            aux.slot >= 0 ||
                            (aux.record && aux.record->isUsedInRegularObj) ||
                            (plain && plain->isUsedInRegularObj);
    // What another image may bind is no candidate for whole-program
    // devirtualization.
    r.ExportDynamic = sym->isExported || shown ||
                      (ctx.config.exportDynamic &&
                       COFF::getSymbolVisibility(sym->visibility << 8) !=
                           COFF::SymbolVisibilityHidden);
    // A definition of the image's that every need of it shares is final
    // there: in an executable, and in a DLL where no other image's
    // definition can stand in its place, unless -wrap redirects it. An absolute symbol has no place
    // that code could reach from where it runs. A dllimport reference with
    // no alias reaches X through a pointer of the image's where X is the
    // image's, so it is final where X is; ARM64EC binds such a name through
    // thunks made after LTO.
    Symbol *def = sym;
    StringRef name = sym->getName();
    if (auto *u = dyn_cast<Undefined>(sym);
        u && !u->weakAlias && !f.symtab.isEC() && name.consume_front("__imp_"))
      def = f.symtab.find(name);
    r.FinalDefinitionInLinkageUnit =
        f.typed && sym->canInline && isa_and_nonnull<DefinedCOFF>(def) &&
        !def->split &&
        (!ctx.config.dll || COFF::getSymbolVisibility(def->visibility << 8) !=
                                COFF::SymbolVisibilityDefault);
    // Later files still see the definition; LTO's object defines it again.
    if (r.Prevailing)
      prevailing.push_back(sym);

    // We tell LTO to not apply interprocedural optimization for wrapped
    // (with -wrap) symbols because otherwise LTO would inline them while
    // their values are still not final, nor for a name whose calls the link
    // binds to another body, such as a DLL's replacement of a default.
    r.LinkerRedefined =
        !sym->canInline || (sym->split && aux.to[size_t(Need::Body)] != sym);
  }
  checkError(ltoObj->add(std::move(f.obj), resols));
}

// Merge all the bitcode files we have seen, codegen the result
// and return the resulting objects.
std::vector<InputFile *> BitcodeCompiler::compile() {
  llvm::TimeTraceScope timeScope("Bitcode compile");
  for (Symbol *sym : prevailing)
    undefine(sym);
  unsigned maxTasks = ltoObj->getMaxTasks();
  buf.resize(maxTasks);
  files.resize(maxTasks);
  file_names.resize(maxTasks);

  // The /lldltocache option specifies the path to a directory in which to cache
  // native object files for ThinLTO incremental builds. If a path was
  // specified, configure LTO to use it as the cache directory.
  FileCache cache;
  if (!ctx.config.ltoCache.empty())
    cache = check(localCache("ThinLTO", "Thin", ctx.config.ltoCache,
                             createAddBufferFn(files, file_names),
                             !ctx.config.dtltoDistributor.empty()));

  checkError(ltoObj->run(
      [&](size_t task, const Twine &moduleName) {
        buf[task].first = moduleName.str();
        return std::make_unique<CachedFileStream>(
            std::make_unique<raw_svector_ostream>(buf[task].second));
      },
      cache));

  // Emit empty index files for non-indexed files
  for (StringRef s : thinIndices) {
    std::string path = getThinLTOOutputFile(s);
    openFile(path + ".thinlto.bc");
    if (ctx.config.thinLTOEmitImportsFiles)
      openFile(path + ".imports");
  }

  // ThinLTO with index only option is required to generate only the index
  // files. After that, we exit from linker and ThinLTO backend runs in a
  // distributed environment.
  if (ctx.config.thinLTOIndexOnly) {
    if (!ctx.config.ltoObjPath.empty())
      saveBuffer(buf[0].second, ctx.config.ltoObjPath);
    if (indexFile)
      indexFile->close();
    return {};
  }

  if (!ctx.config.ltoCache.empty())
    check(pruneCache(ctx.config.ltoCache, ctx.config.ltoCachePolicy, files));

  std::vector<InputFile *> ret;
  bool emitASM = ctx.config.emit == EmitKind::ASM;
  const char *Ext = emitASM ? ".s" : ".obj";
  for (unsigned i = 0; i != maxTasks; ++i) {
    StringRef bitcodeFilePath;
    // Get the native object contents either from a MemoryBuffer, for example
    // from the cache or an external DTLTO backend compilation, or by reading
    // from memory. Do not use the provided MemoryBuffer directly, or the PDB
    // will not be deterministic.
    StringRef objBuf;
    if (files[i]) {
      objBuf = files[i]->getBuffer();
      bitcodeFilePath = file_names[i];
    } else {
      objBuf = buf[i].second;
      bitcodeFilePath = buf[i].first;
    }
    if (objBuf.empty())
      continue;

    // If the input bitcode file is path/to/a.obj, then the corresponding lto
    // object file name will look something like: path/to/main.exe.lto.a.obj.
    StringRef ltoObjName;
    if (bitcodeFilePath == "ld-temp.o") {
      ltoObjName =
          saver().save(Twine(ctx.config.outputFile) + ".lto" +
                       (i == 0 ? Twine("") : Twine('.') + Twine(i)) + Ext);
    } else {
      StringRef directory = sys::path::parent_path(bitcodeFilePath);
      StringRef baseName = sys::path::stem(bitcodeFilePath);
      StringRef outputFileBaseName = sys::path::filename(ctx.config.outputFile);
      SmallString<64> path;
      sys::path::append(path, directory,
                        outputFileBaseName + ".lto." + baseName + Ext);
      sys::path::remove_dots(path, true);
      ltoObjName = saver().save(path.str());
    }
    if (llvm::is_contained(ctx.config.saveTempsArgs, "prelink") || emitASM)
      saveBuffer(objBuf, ltoObjName);
    if (!emitASM)
      ret.push_back(ObjFile::create(ctx, MemoryBufferRef(objBuf, ltoObjName)));
  }

  return ret;
}

void BitcodeCompiler::setBitcodeLibFuncs(ArrayRef<StringRef> bitcodeLibFuncs) {
  ltoObj->setBitcodeLibFuncs(bitcodeLibFuncs);
}
