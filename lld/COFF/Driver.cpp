//===- Driver.cpp ---------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Driver.h"
#include "Binding.h"
#include "COFFLinkerContext.h"
#include "Config.h"
#include "DLL.h"
#include "DebugTypes.h"
#include "ICF.h"
#include "InputFiles.h"
#include "MarkLive.h"
#include "MinGW.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "Writer.h"
#include "lld/Common/Args.h"
#include "lld/Common/CommonLinkerContext.h"
#include "lld/Common/Filesystem.h"
#include "lld/Common/Timer.h"
#include "lld/Common/Version.h"
#include "lld/Common/VtableTypeInfos.h"
#include "llvm/ADT/IntrusiveRefCntPtr.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/BinaryFormat/ELF.h"
#include "llvm/BinaryFormat/Magic.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/LTO/LTO.h"
#include "llvm/Object/COFFImportFile.h"
#include "llvm/Object/IRObjectFile.h"
#include "llvm/Option/Arg.h"
#include "llvm/Option/ArgList.h"
#include "llvm/Option/Option.h"
#include "llvm/Remarks/HotnessThresholdParser.h"
#include "llvm/Support/BinaryStreamReader.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/Parallel.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Process.h"
#include "llvm/Support/TarWriter.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/ToolDrivers/llvm-lib/LibDriver.h"
#include <algorithm>
#include <future>
#include <memory>
#include <optional>
#include <tuple>

using namespace lld;
using namespace lld::coff;
using namespace llvm;
using namespace llvm::object;
using namespace llvm::COFF;
using namespace llvm::sys;

COFFSyncStream::COFFSyncStream(COFFLinkerContext &ctx, DiagLevel level)
    : SyncStream(ctx.e, level), ctx(ctx) {}

COFFSyncStream coff::Log(COFFLinkerContext &ctx) {
  return {ctx, DiagLevel::Log};
}
COFFSyncStream coff::Msg(COFFLinkerContext &ctx) {
  return {ctx, DiagLevel::Msg};
}
COFFSyncStream coff::Warn(COFFLinkerContext &ctx) {
  return {ctx, DiagLevel::Warn};
}
COFFSyncStream coff::Err(COFFLinkerContext &ctx) {
  return {ctx, DiagLevel::Err};
}
COFFSyncStream coff::Fatal(COFFLinkerContext &ctx) {
  return {ctx, DiagLevel::Fatal};
}
uint64_t coff::errCount(COFFLinkerContext &ctx) { return ctx.e.errorCount; }

namespace lld::coff {

bool link(ArrayRef<const char *> args, llvm::raw_ostream &stdoutOS,
          llvm::raw_ostream &stderrOS, bool exitEarly, bool disableOutput) {
  // This driver-specific context will be freed later by unsafeLldMain().
  auto *ctx = new COFFLinkerContext;

  ctx->e.initialize(stdoutOS, stderrOS, exitEarly, disableOutput);
  ctx->e.logName = args::getFilenameWithoutExe(args[0]);
  ctx->e.errorLimitExceededMsg = "too many errors emitted, stopping now"
                                 " (use /errorlimit:0 to see all errors)";

  ctx->driver.linkerMain(args);

  return errCount(*ctx) == 0;
}

// Parse options of the form "old;new".
static std::pair<StringRef, StringRef>
getOldNewOptions(COFFLinkerContext &ctx, opt::InputArgList &args, unsigned id) {
  auto *arg = args.getLastArg(id);
  if (!arg)
    return {"", ""};

  StringRef s = arg->getValue();
  std::pair<StringRef, StringRef> ret = s.split(';');
  if (ret.second.empty())
    Err(ctx) << arg->getSpelling() << " expects 'old;new' format, but got "
             << s;
  return ret;
}

// Parse options of the form "old;new[;extra]".
static std::tuple<StringRef, StringRef, StringRef>
getOldNewOptionsExtra(COFFLinkerContext &ctx, opt::InputArgList &args,
                      unsigned id) {
  auto [oldDir, second] = getOldNewOptions(ctx, args, id);
  auto [newDir, extraDir] = second.split(';');
  return {oldDir, newDir, extraDir};
}

// Drop directory components and replace extension with
// ".exe", ".dll" or ".sys".
static std::string getOutputPath(StringRef path, bool isDll, bool isDriver) {
  StringRef ext = ".exe";
  if (isDll)
    ext = ".dll";
  else if (isDriver)
    ext = ".sys";

  return (sys::path::stem(path) + ext).str();
}

// Returns true if S matches /crtend.?\.o$/.
static bool isCrtend(StringRef s) {
  if (!s.consume_back(".o"))
    return false;
  if (s.ends_with("crtend"))
    return true;
  return !s.empty() && s.drop_back().ends_with("crtend");
}

// ErrorOr is not default constructible, so it cannot be used as the type
// parameter of a future.
// FIXME: We could open the file in createFutureForFile and avoid needing to
// return an error here, but for the moment that would cost us a file descriptor
// (a limited resource on Windows) for the duration that the future is pending.
using MBErrPair = std::pair<std::unique_ptr<MemoryBuffer>, std::error_code>;

// Create a std::future that opens and maps a file using the best strategy for
// the host platform.
static std::future<MBErrPair> createFutureForFile(std::string path,
                                                  bool prefetchInputs) {
#if _WIN64
  // On Windows, file I/O is relatively slow so it is best to do this
  // asynchronously.  But 32-bit has issues with potentially launching tons
  // of threads
  auto strategy = std::launch::async;
#else
  auto strategy = std::launch::deferred;
#endif
  return std::async(strategy, [=]() {
    auto mbOrErr = MemoryBuffer::getFile(path, /*IsText=*/false,
                                         /*RequiresNullTerminator=*/false);
    if (!mbOrErr)
      return MBErrPair{nullptr, mbOrErr.getError()};
    // Prefetch memory pages in the background as we will need them soon enough.
    if (prefetchInputs)
      (*mbOrErr)->willNeedIfMmap();
    return MBErrPair{std::move(*mbOrErr), std::error_code()};
  });
}

llvm::Triple::ArchType LinkerDriver::getArch() {
  return getMachineArchType(ctx.config.machine);
}

std::vector<Chunk *> LinkerDriver::getChunks() const {
  std::vector<Chunk *> res;
  for (ObjFile *file : ctx.objFileInstances) {
    ArrayRef<Chunk *> v = file->getChunks();
    res.insert(res.end(), v.begin(), v.end());
  }
  return res;
}

static bool compatibleMachineType(COFFLinkerContext &ctx, MachineTypes mt) {
  if (mt == IMAGE_FILE_MACHINE_UNKNOWN)
    return true;
  switch (ctx.config.machine) {
  case ARM64:
    return mt == ARM64 || mt == ARM64X;
  case ARM64EC:
  case ARM64X:
    return isAnyArm64(mt) || mt == AMD64;
  case IMAGE_FILE_MACHINE_UNKNOWN:
    return true;
  default:
    return ctx.config.machine == mt;
  }
}

void LinkerDriver::addFile(InputFile *file) {
  Log(ctx) << "Reading " << toString(file);
  if (file->lazy) {
    if (auto *f = dyn_cast<BitcodeFile>(file))
      f->parseLazy();
    else
      cast<ObjFile>(file)->parseLazy();
  } else {
    ctx.consumedInputsSize += file->mb.getBufferSize();
    file->parse();
    if (auto *f = dyn_cast<ObjFile>(file)) {
      ctx.objFileInstances.push_back(f);
    } else if (auto *f = dyn_cast<BitcodeFile>(file)) {
      if (ltoCompilationDone) {
        Err(ctx) << "LTO object file " << toString(file)
                 << " linked in after "
                    "doing LTO compilation.";
      }
      f->symtab.bitcodeFileInstances.push_back(f);
    } else if (auto *f = dyn_cast<ImportFile>(file)) {
      ctx.importFileInstances.push_back(f);
    }
  }

  MachineTypes mt = file->getMachineType();
  // The ARM64EC target must be explicitly specified and cannot be inferred.
  if (mt == ARM64EC &&
      (ctx.config.machine == IMAGE_FILE_MACHINE_UNKNOWN ||
       (ctx.config.machineInferred &&
        (ctx.config.machine == ARM64 || ctx.config.machine == AMD64)))) {
    Err(ctx) << toString(file)
             << ": machine type arm64ec is ambiguous and cannot be "
                "inferred, use /machine:arm64ec or /machine:arm64x";
    return;
  }
  if (!compatibleMachineType(ctx, mt)) {
    Err(ctx) << toString(file) << ": machine type " << machineToStr(mt)
             << " conflicts with " << machineToStr(ctx.config.machine);
    return;
  }
  if (ctx.config.machine == IMAGE_FILE_MACHINE_UNKNOWN &&
      mt != IMAGE_FILE_MACHINE_UNKNOWN) {
    ctx.config.machineInferred = true;
    setMachine(mt);
  }

  parseDirectives(file);
}

MemoryBufferRef LinkerDriver::takeBuffer(std::unique_ptr<MemoryBuffer> mb) {
  MemoryBufferRef mbref = *mb;
  make<std::unique_ptr<MemoryBuffer>>(std::move(mb)); // take ownership

  if (ctx.driver.tar)
    ctx.driver.tar->append(relativeToRoot(mbref.getBufferIdentifier()),
                           mbref.getBuffer());
  return mbref;
}

InputFile *LinkerDriver::addObjectFile(COFFLinkerContext &ctx,
                                       MemoryBufferRef mb,
                                       StringRef archiveName,
                                       uint64_t offsetInArchive, bool lazy) {
  std::unique_ptr<COFFObjectFile> coffObj = ObjFile::createCOFFObject(ctx, mb);
  InputFile *obj = nullptr;

  // On ARM64EC, check for a hybrid object section and use it for the EC object.
  if (ctx.symtab.isEC()) {
    if (std::optional<MemoryBufferRef> hybridSec =
            coffObj->findHybridObjectSection()) {
      InputFile *hybridObj =
          addObjectFile(ctx, *hybridSec, archiveName, offsetInArchive, lazy);
      // For the ARM64X target, continue processing the native file.
      if (ctx.config.machine != ARM64X)
        return hybridObj;
    }
  }

  if (ctx.config.fatLTOObjects) {
    Expected<MemoryBufferRef> fatLTOData =
        IRObjectFile::findBitcodeInObject(*coffObj);

    if (!errorToBool(fatLTOData.takeError())) {
      obj = BitcodeFile::create(ctx, *fatLTOData, archiveName, offsetInArchive,
                                lazy);
    }
  }

  if (!obj)
    obj = ObjFile::create(ctx, coffObj.release(), lazy);
  obj->parentName = archiveName;
  addFile(obj);
  return obj;
}

void LinkerDriver::addBuffer(std::unique_ptr<MemoryBuffer> mb,
                             InputOpt inputOpt, bool lazy) {
  bool wholeArchive =
      inputOpt == InputOpt::WholeArchive ||
      (inputOpt == InputOpt::None && ctx.config.wholeArchive);
  StringRef filename = mb->getBufferIdentifier();

  MemoryBufferRef mbref = takeBuffer(std::move(mb));

  // File type is detected by contents, not by file extension.
  switch (identify_magic(mbref.getBuffer())) {
  case file_magic::windows_resource:
    resources.push_back(mbref);
    break;
  case file_magic::archive: {
    std::unique_ptr<Archive> file =
        CHECK(Archive::create(mbref), filename + ": failed to parse archive");
    // A directive may have asked for every member of the archive. And
    // --exclude-libs names an archive by its file name, as ld.lld matches
    // it, or without the extension, as GNU ld also does for a PE image. The
    // symbols of its members are then no part of the image's interface.
    StringRef lib = sys::path::filename(filename);
    wholeArchive |= wholeArchiveNames.erase(lib.lower());
    DenseSet<StringRef> &excluded = ctx.config.excludedLibs;
    if (excluded.contains("ALL") || excluded.contains(lib) ||
        excluded.contains(lib.substr(0, lib.rfind('.'))))
      excluded.insert(filename);

    // On ARM64EC/ARM64X, the archive may contain both, potentially conflicting,
    // native and EC symbols in the symbol table. Regular archives handle this
    // using the extended archive format, which stores the EC symbol table in a
    // separate section, but it is not available for thin archives.
    // Work around this limitation by lazily parsing all thin archive members
    // instead of relying on the archive symbol table.
    bool allMembers = wholeArchive || (ctx.symtab.isEC() && file->isThin());
    auto *f = make<ArchiveFile>(ctx, mbref, file);
    archives.push_back({f, inputOpt == InputOpt::None});
    if (allMembers) {
      f->addAllMembers(!wholeArchive);
      return;
    }
    addFile(f);
    break;
  }
  case file_magic::bitcode:
    addFile(BitcodeFile::create(ctx, mbref, "", 0, lazy));
    break;
  case file_magic::coff_object: {
    addObjectFile(ctx, mbref, "", 0, lazy);
    break;
  }
  case file_magic::coff_import_library:
    addFile(ObjFile::create(ctx, mbref, lazy));
    break;
  case file_magic::pdb:
    addFile(make<PDBInputFile>(ctx, mbref));
    break;
  case file_magic::coff_cl_gl_object:
    Err(ctx) << filename
             << ": is not a native COFF file. Recompile without /GL";
    break;
  case file_magic::pecoff_executable:
    if (ctx.config.mingw) {
      std::unique_ptr<COFFObjectFile> obj =
          ObjFile::createCOFFObject(ctx, mbref);
      if (ctx.symtab.isEC()) {
        // When importing an ARM64X image, add both the native and EC views.
        if (std::unique_ptr<MemoryBuffer> hybridView =
                obj->getHybridObjectView()) {
          std::unique_ptr<COFFObjectFile> hybridObj =
              ObjFile::createCOFFObject(ctx, takeBuffer(std::move(hybridView)));
          addFile(make<DLLFile>(ctx.symtab, hybridObj));
          addFile(make<DLLFile>(*ctx.hybridSymtab, obj));
          break;
        }
      }
      auto machine = static_cast<MachineTypes>(obj->getMachine());
      addFile(make<DLLFile>(ctx.getSymtab(machine), obj));
      break;
    }
    if (filename.ends_with_insensitive(".dll")) {
      Err(ctx) << filename
               << ": bad file type. Did you specify a DLL instead of an "
                  "import library?";
      break;
    }
    [[fallthrough]];
  default:
    Err(ctx) << mbref.getBufferIdentifier() << ": unknown file type";
    break;
  }
}

void LinkerDriver::handleReproFile(StringRef path, InputOpt inputOpt) {
  if (!reproFile)
    return;

  *reproFile << '"';
  if (inputOpt == InputOpt::DefaultLib)
    *reproFile << "/defaultlib:";
  else if (inputOpt == InputOpt::WholeArchive)
    *reproFile << "/wholearchive:";

  SmallString<128> absPath = path;
  std::error_code ec = sys::fs::make_absolute(absPath);
  if (ec)
    Err(ctx) << "cannot find absolute path for reproFile for " << absPath
             << ": " << ec.message();
  sys::path::remove_dots(absPath, true);
  *reproFile << absPath << "\"\n";
}

void LinkerDriver::enqueuePath(StringRef path, bool lazy, InputOpt inputOpt) {
  auto future = std::make_shared<std::future<MBErrPair>>(
      createFutureForFile(std::string(path), ctx.config.prefetchInputs));
  std::string pathStr = std::string(path);
  enqueueTask([=]() {
    llvm::TimeTraceScope timeScope("File: ", path);
    auto [mb, ec] = future->get();
    if (ec) {
      // Retry reading the file (synchronously) now that we may have added
      // winsysroot search paths from SymbolTable::addFile().
      // Retrying synchronously is important for keeping the order of inputs
      // consistent.
      // This makes it so that if the user passes something in the winsysroot
      // before something we can find with an architecture, we won't find the
      // winsysroot file.
      if (std::optional<StringRef> retryPath = findFileIfNew(pathStr)) {
        auto retryMb = MemoryBuffer::getFile(*retryPath, /*IsText=*/false,
                                             /*RequiresNullTerminator=*/false);
        ec = retryMb.getError();
        if (!ec) {
          mb = std::move(*retryMb);
          // Prefetch memory pages in the background as we will need them soon
          // enough.
          if (ctx.config.prefetchInputs)
            mb->willNeedIfMmap();
        }
      } else {
        // We've already handled this file.
        return;
      }
    }
    if (ec) {
      std::string msg = "could not open '" + pathStr + "': " + ec.message();
      // Check if the filename is a typo for an option flag. OptTable thinks
      // that all args that are not known options and that start with / are
      // filenames, but e.g. `/nodefaultlibs` is more likely a typo for
      // the option `/nodefaultlib` than a reference to a file in the root
      // directory.
      std::string nearest;
      if (ctx.optTable.findNearest(pathStr, nearest) > 1)
        Err(ctx) << msg;
      else
        Err(ctx) << msg << "; did you mean '" << nearest << "'";
    } else {
      handleReproFile(pathStr, inputOpt);
      ctx.driver.addBuffer(std::move(mb), inputOpt, lazy);
    }
  });
}

void LinkerDriver::addArchiveBuffer(MemoryBufferRef mb, StringRef symName,
                                    StringRef parentName,
                                    uint64_t offsetInArchive, bool lazy) {
  file_magic magic = identify_magic(mb.getBuffer());
  if (magic == file_magic::coff_import_library) {
    InputFile *imp = make<ImportFile>(ctx, mb);
    imp->parentName = parentName;
    addFile(imp);
    return;
  }

  InputFile *obj;
  if (magic == file_magic::coff_object) {
    obj = addObjectFile(ctx, mb, parentName, offsetInArchive, lazy);
  } else if (magic == file_magic::bitcode) {
    obj = BitcodeFile::create(ctx, mb, parentName, offsetInArchive, lazy);
    obj->parentName = parentName;
    addFile(obj);
  } else if (magic == file_magic::coff_cl_gl_object) {
    Err(ctx) << mb.getBufferIdentifier()
             << ": is not a native COFF file. Recompile without /GL?";
    return;
  } else {
    Err(ctx) << "unknown file type: " << mb.getBufferIdentifier();
    return;
  }

  Log(ctx) << "Loaded " << obj << " for " << symName;
}

void LinkerDriver::addThinArchiveBuffer(MemoryBufferRef mb, StringRef symName,
                                        bool lazy) {
  // Pass an empty string as the archive name and an offset of 0 so that
  // the original filename is used as the buffer identifier. This is
  // useful for DTLTO, where having the member identifier be the actual
  // path on disk enables distribution of bitcode files during ThinLTO.
  addArchiveBuffer(mb, symName, /*parentName=*/"", /*OffsetInArchive=*/0, lazy);
}

void LinkerDriver::enqueueArchiveMember(const Archive::Child &c,
                                        const Archive::Symbol &sym,
                                        StringRef parentName) {

  auto reportBufferError = [=](Error &&e) {
    StringRef childName = CHECK(
        c.getName(), "could not get child name for archive " + parentName +
                         " while loading symbol " + toCOFFString(ctx, sym));
    Fatal(ctx) << "could not get the buffer for the member defining symbol "
               << &sym << ": " << parentName << "(" << childName
               << "): " << std::move(e);
  };

  if (!c.getParent()->isThin()) {
    uint64_t offsetInArchive = c.getChildOffset();
    Expected<MemoryBufferRef> mbOrErr = c.getMemoryBufferRef();
    if (!mbOrErr)
      reportBufferError(mbOrErr.takeError());
    MemoryBufferRef mb = mbOrErr.get();
    enqueueTask([=]() {
      llvm::TimeTraceScope timeScope("Archive: ", mb.getBufferIdentifier());
      ctx.driver.addArchiveBuffer(mb, toCOFFString(ctx, sym), parentName,
                                  offsetInArchive, false);
    });
    return;
  }

  std::string childName =
      CHECK(c.getFullName(),
            "could not get the filename for the member defining symbol " +
                toCOFFString(ctx, sym));
  auto future = std::make_shared<std::future<MBErrPair>>(
      createFutureForFile(childName, ctx.config.prefetchInputs));
  enqueueTask([=]() {
    auto mbOrErr = future->get();
    if (mbOrErr.second)
      reportBufferError(errorCodeToError(mbOrErr.second));
    llvm::TimeTraceScope timeScope("Archive: ",
                                   mbOrErr.first->getBufferIdentifier());
    ctx.driver.addThinArchiveBuffer(takeBuffer(std::move(mbOrErr.first)),
                                    toCOFFString(ctx, sym), false);
  });
}

void LinkerDriver::addWholeArchives(StringRef lib) {
  if (lib.empty()) {
    for (auto [f, named] : archives)
      if (named)
        enqueueTask([file = f] { file->addAllMembers(/*lazy=*/false); });
    return;
  }
  // lib is the first library of its file name read or queued, else the one
  // found as /defaultlib finds one, but despite /nodefaultlib.
  StringRef path = findLib(lib);
  std::string name = sys::path::filename(path).lower();
  if (!visitedLibs.count(name))
    if (std::optional<StringRef> newPath = findFileIfNew(path))
      return enqueuePath(*newPath, false, InputOpt::WholeArchive);
  for (auto [f, named] : archives)
    if (sys::path::filename(f->getName()).equals_insensitive(name))
      return enqueueTask([file = f] { file->addAllMembers(/*lazy=*/false); });
  wholeArchiveNames.insert(name);
}

bool LinkerDriver::isDecorated(StringRef sym) {
  return sym.starts_with("@") || sym.contains("@@") || sym.starts_with("?") ||
         (!ctx.config.mingw && sym.contains('@'));
}

// Parses .drectve section contents and returns a list of files
// specified by /defaultlib.
void LinkerDriver::parseDirectives(InputFile *file) {
  StringRef s = file->getDirectives();
  if (s.empty())
    return;

  Log(ctx) << "Directives: " << file << ": " << s;

  ArgParser parser(ctx);
  // .drectve is always tokenized using Windows shell rules.
  // /EXPORT: option can appear too many times, processing in fastpath.
  ParsedDirectives directives = parser.parseDirectives(s);

  bool excluded = ctx.config.excludedLibs.contains(file->parentName);
  for (StringRef e : directives.exports) {
    // If a common header file contains dllexported function
    // declarations, many object files may end up with having the
    // same /EXPORT options. In order to save cost of parsing them,
    // we dedup them first.
    if (excluded || !file->symtab.directivesExports.insert(e).second)
      continue;

    Export exp = parseExport(e);
    if (ctx.config.machine == I386 && ctx.config.mingw) {
      if (!isDecorated(exp.name))
        exp.name = saver().save("_" + exp.name);
      if (!exp.extName.empty() && !isDecorated(exp.extName))
        exp.extName = saver().save("_" + exp.extName);
    }
    exp.source = ExportSource::Directives;
    if (admitExport(file->symtab, exp))
      file->symtab.exports.push_back(exp);
  }

  // Handle /include: in bulk.
  for (StringRef inc : directives.includes)
    file->symtab.addGCRoot(inc);

  // Handle /exclude-symbols: in bulk.
  for (StringRef e : directives.excludes) {
    SmallVector<StringRef, 2> vec;
    e.split(vec, ',');
    for (StringRef sym : vec)
      excludedSymbols.insert(file->symtab.mangle(sym));
  }

  // https://docs.microsoft.com/en-us/cpp/preprocessor/comment-c-cpp?view=msvc-160
  for (auto *arg : directives.args) {
    switch (arg->getOption().getID()) {
    case OPT_aligncomm:
      file->symtab.parseAligncomm(arg->getValue());
      break;
    case OPT_alternatename:
      file->symtab.parseAlternateName(arg->getValue());
      break;
    case OPT_arm64xsameaddress:
      if (file->symtab.isEC())
        parseSameAddress(arg->getValue());
      else
        Warn(ctx) << arg->getSpelling()
                  << " is not allowed in non-ARM64EC files (" << toString(file)
                  << ")";
      break;
    case OPT_defaultlib:
      if (std::optional<StringRef> path = findLibIfNew(arg->getValue()))
        enqueuePath(*path, false, InputOpt::DefaultLib);
      break;
    case OPT_entry:
      if (!arg->getValue()[0])
        Fatal(ctx) << "missing entry point symbol name";
      ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
        symtab.entry = symtab.addGCRoot(symtab.mangle(arg->getValue()), true);
      });
      break;
    case OPT_failifmismatch:
      checkFailIfMismatch(arg->getValue(), file);
      break;
    case OPT_incl:
      file->symtab.addGCRoot(arg->getValue());
      break;
    case OPT_manifestdependency:
      ctx.config.manifestDependencies.insert(arg->getValue());
      break;
    case OPT_merge:
      parseMerge(arg->getValue());
      break;
    case OPT_nodefaultlib:
      ctx.config.noDefaultLibs.insert(findLib(arg->getValue()).lower());
      break;
    case OPT_release:
      ctx.config.writeCheckSum = true;
      break;
    case OPT_section:
      parseSection(arg->getValue());
      break;
    case OPT_stack:
      parseNumbers(arg->getValue(), &ctx.config.stackReserve,
                   &ctx.config.stackCommit);
      break;
    case OPT_subsystem: {
      bool gotVersion = false;
      parseSubsystem(arg->getValue(), &ctx.config.subsystem,
                     &ctx.config.majorSubsystemVersion,
                     &ctx.config.minorSubsystemVersion, &gotVersion);
      if (gotVersion) {
        ctx.config.majorOSVersion = ctx.config.majorSubsystemVersion;
        ctx.config.minorOSVersion = ctx.config.minorSubsystemVersion;
      }
      break;
    }
    // Only add flags here that link.exe accepts in
    // `#pragma comment(linker, "/flag")`-generated sections.
    case OPT_coffsecttopdbstrm:
    case OPT_didatownsection:
    case OPT_icfsection:
    case OPT_includecoffsection:
    case OPT_nofunctionpadsection:
      parseSectionOption(arg);
      break;
    case OPT_wholearchive_file:
      addWholeArchives(arg->getValue());
      break;
    case OPT_wrap:
      // The renaming runs once the link has resolved, so a later object's
      // wrap still reaches every reference.
      file->symtab.directiveWraps.push_back(arg->getValue());
      if (file->symtab.wrapsAdded)
        addWrappedSymbol(file->symtab, arg->getValue(),
                         /*fromDirective=*/true);
      break;
    case OPT_wholearchive_flag:
      // As in link.exe, it applies to the libraries the command line names.
      ctx.config.wholeArchive = true;
      addWholeArchives();
      break;
    case OPT_guardsym:
      guardSyms.push_back({arg->getValue(), file});
      break;
    case OPT_editandcontinue:
    case OPT_throwingnew:
    case OPT_inferasanlibs:
    case OPT_inferasanlibs_no:
      break;
    default:
      Err(ctx) << arg->getSpelling() << " is not allowed in .drectve ("
               << toString(file) << ")";
    }
  }
}

// Find file from search paths. You can omit ".obj", this function takes
// care of that. Note that the returned path is not guaranteed to exist.
StringRef LinkerDriver::findFile(StringRef filename) {
  auto getFilename = [this](StringRef filename) -> StringRef {
    if (ctx.config.vfs)
      if (auto statOrErr = ctx.config.vfs->status(filename))
        return saver().save(statOrErr->getName());
    return filename;
  };

  if (sys::path::is_absolute(filename))
    return getFilename(filename);
  bool hasExt = filename.contains('.');
  for (StringRef dir : searchPaths) {
    SmallString<128> path = dir;
    sys::path::append(path, filename);
    path = SmallString<128>{getFilename(path.str())};
    if (sys::fs::exists(path.str()))
      return saver().save(path.str());
    if (!hasExt) {
      path.append(".obj");
      path = SmallString<128>{getFilename(path.str())};
      if (sys::fs::exists(path.str()))
        return saver().save(path.str());
    }
  }
  // The MSVC and Windows SDK library directories come last in the search
  // order, so they matter only once a search misses every other path. Unless
  // the command line names them, detecting them, which can query the registry
  // and the Visual Studio setup COM server, waits for that miss and for the
  // machine type, on which they depend.
  if (pendingWinSysRootArgs &&
      ctx.config.machine != IMAGE_FILE_MACHINE_UNKNOWN) {
    size_t numSearchPaths = searchPaths.size();
    detectWinSysRoot(*std::exchange(pendingWinSysRootArgs, nullptr));
    addWinSysRootLibSearchPaths();
    if (searchPaths.size() != numSearchPaths)
      return findFile(filename);
  }
  return filename;
}

static std::optional<sys::fs::UniqueID> getUniqueID(StringRef path) {
  sys::fs::UniqueID ret;
  if (sys::fs::getUniqueID(path, ret))
    return std::nullopt;
  return ret;
}

// Resolves a file path. This never returns the same path
// (in that case, it returns std::nullopt).
std::optional<StringRef> LinkerDriver::findFileIfNew(StringRef filename) {
  StringRef path = findFile(filename);

  if (std::optional<sys::fs::UniqueID> id = getUniqueID(path)) {
    bool seen = !visitedFiles.insert(*id).second;
    if (seen)
      return std::nullopt;
  }

  if (path.ends_with_insensitive(".lib"))
    visitedLibs.insert(std::string(sys::path::filename(path).lower()));
  return path;
}

// MinGW specific. If an embedded directive specified to link to
// foo.lib, but it isn't found, try libfoo.a instead.
StringRef LinkerDriver::findLibMinGW(StringRef filename) {
  if (filename.contains('/') || filename.contains('\\'))
    return filename;

  SmallString<128> s = filename;
  sys::path::replace_extension(s, ".a");
  StringRef libName = saver().save("lib" + s.str());
  return findFile(libName);
}

// Find library file from search path.
StringRef LinkerDriver::findLib(StringRef filename) {
  // Add ".lib" to Filename if that has no file extension.
  bool hasExt = filename.contains('.');
  if (!hasExt)
    filename = saver().save(filename + ".lib");
  StringRef ret = findFile(filename);
  // For MinGW, if the find above didn't turn up anything, try
  // looking for a MinGW formatted library name.
  if (ctx.config.mingw && ret == filename)
    return findLibMinGW(filename);
  return ret;
}

// Resolves a library path. /nodefaultlib options are taken into
// consideration. This never returns the same path (in that case,
// it returns std::nullopt).
std::optional<StringRef> LinkerDriver::findLibIfNew(StringRef filename) {
  if (ctx.config.noDefaultLibAll)
    return std::nullopt;
  if (!visitedLibs.insert(filename.lower()).second)
    return std::nullopt;

  StringRef path = findLib(filename);
  if (ctx.config.noDefaultLibs.contains(path.lower()))
    return std::nullopt;

  if (std::optional<sys::fs::UniqueID> id = getUniqueID(path))
    if (!visitedFiles.insert(*id).second)
      return std::nullopt;
  return path;
}

void LinkerDriver::setMachine(MachineTypes machine) {
  assert(ctx.config.machine == IMAGE_FILE_MACHINE_UNKNOWN);
  assert(machine != IMAGE_FILE_MACHINE_UNKNOWN);

  ctx.config.machine = machine;

  if (!isArm64EC(machine)) {
    ctx.symtab.machine = machine;
  } else {
    // Set up a hybrid symbol table on ARM64EC/ARM64X. This is primarily useful
    // on ARM64X, where both the native and EC symbol tables are meaningful.
    // However, since ARM64EC can include native object files, we also need to
    // support a hybrid symbol table there.
    ctx.symtab.machine = ARM64EC;
    ctx.hybridSymtab.emplace(ctx, ARM64);
  }

  if (!pendingWinSysRootArgs)
    addWinSysRootLibSearchPaths();
}

void LinkerDriver::detectWinSysRoot(const opt::InputArgList &Args) {
  IntrusiveRefCntPtr<vfs::FileSystem> VFS = vfs::getRealFileSystem();

  // Check the command line first, that's the user explicitly telling us what to
  // use. Check the environment next, in case we're being invoked from a VS
  // command prompt. Failing that, just try to find the newest Visual Studio
  // version we can and use its default VC toolchain.
  std::optional<StringRef> VCToolsDir, VCToolsVersion, WinSysRoot;
  if (auto *A = Args.getLastArg(OPT_vctoolsdir))
    VCToolsDir = A->getValue();
  if (auto *A = Args.getLastArg(OPT_vctoolsversion))
    VCToolsVersion = A->getValue();
  if (auto *A = Args.getLastArg(OPT_winsysroot))
    WinSysRoot = A->getValue();
  if (!findVCToolChainViaCommandLine(*VFS, VCToolsDir, VCToolsVersion,
                                     WinSysRoot, vcToolChainPath, vsLayout) &&
      (Args.hasArg(OPT_lldignoreenv) ||
       !findVCToolChainViaEnvironment(*VFS, vcToolChainPath, vsLayout)) &&
      !findVCToolChainViaSetupConfig(*VFS, {}, vcToolChainPath, vsLayout) &&
      !findVCToolChainViaRegistry(vcToolChainPath, vsLayout))
    return;

  // If the VC environment hasn't been configured (perhaps because the user did
  // not run vcvarsall), try to build a consistent link environment.  If the
  // environment variable is set however, assume the user knows what they're
  // doing. If the user passes /vctoolsdir or /winsdkdir, trust that over env
  // vars.
  if (const auto *A = Args.getLastArg(OPT_diasdkdir, OPT_winsysroot)) {
    diaPath = A->getValue();
    if (A->getOption().getID() == OPT_winsysroot)
      path::append(diaPath, "DIA SDK");
  }
  useWinSysRootLibPath = !Process::GetEnv("LIB") ||
                         Args.hasArg(OPT_lldignoreenv, OPT_vctoolsdir,
                                     OPT_vctoolsversion, OPT_winsysroot);
  if (!Process::GetEnv("LIB") ||
      Args.hasArg(OPT_lldignoreenv, OPT_winsdkdir, OPT_winsdkversion,
                  OPT_winsysroot)) {
    std::optional<StringRef> WinSdkDir, WinSdkVersion;
    if (auto *A = Args.getLastArg(OPT_winsdkdir))
      WinSdkDir = A->getValue();
    if (auto *A = Args.getLastArg(OPT_winsdkversion))
      WinSdkVersion = A->getValue();

    if (useUniversalCRT(vsLayout, vcToolChainPath, getArch(), *VFS)) {
      std::string UniversalCRTSdkPath;
      std::string UCRTVersion;
      if (getUniversalCRTSdkDir(*VFS, WinSdkDir, WinSdkVersion, WinSysRoot,
                                UniversalCRTSdkPath, UCRTVersion)) {
        universalCRTLibPath = UniversalCRTSdkPath;
        path::append(universalCRTLibPath, "Lib", UCRTVersion, "ucrt");
      }
    }

    std::string sdkPath;
    std::string windowsSDKIncludeVersion;
    std::string windowsSDKLibVersion;
    if (getWindowsSDKDir(*VFS, WinSdkDir, WinSdkVersion, WinSysRoot, sdkPath,
                         sdkMajor, windowsSDKIncludeVersion,
                         windowsSDKLibVersion)) {
      windowsSdkLibPath = sdkPath;
      path::append(windowsSdkLibPath, "Lib");
      if (sdkMajor >= 8)
        path::append(windowsSdkLibPath, windowsSDKLibVersion, "um");
    }
  }
}

void LinkerDriver::addClangLibSearchPaths(const std::string &argv0) {
  std::string lldBinary = sys::fs::getMainExecutable(argv0.c_str(), nullptr);
  SmallString<128> binDir(lldBinary);
  sys::path::remove_filename(binDir);                 // remove lld-link.exe
  StringRef rootDir = sys::path::parent_path(binDir); // remove 'bin'

  SmallString<128> libDir(rootDir);
  sys::path::append(libDir, "lib");

  // Add the resource dir library path
  SmallString<128> runtimeLibDir(rootDir);
  sys::path::append(runtimeLibDir, "lib", "clang",
                    std::to_string(LLVM_VERSION_MAJOR), "lib");
  // Resource dir + osname, which is hardcoded to windows since we are in the
  // COFF driver.
  SmallString<128> runtimeLibDirWithOS(runtimeLibDir);
  sys::path::append(runtimeLibDirWithOS, "windows");

  searchPaths.push_back(saver().save(runtimeLibDirWithOS.str()));
  searchPaths.push_back(saver().save(runtimeLibDir.str()));
  searchPaths.push_back(saver().save(libDir.str()));
}

void LinkerDriver::addWinSysRootLibSearchPaths() {
  if (!diaPath.empty()) {
    // The DIA SDK always uses the legacy vc arch, even in new MSVC versions.
    path::append(diaPath, "lib", archToLegacyVCArch(getArch()));
    searchPaths.push_back(saver().save(diaPath.str()));
  }
  if (useWinSysRootLibPath) {
    searchPaths.push_back(saver().save(getSubDirectoryPath(
        SubDirectoryType::Lib, vsLayout, vcToolChainPath, getArch())));
    searchPaths.push_back(saver().save(
        getSubDirectoryPath(SubDirectoryType::Lib, vsLayout, vcToolChainPath,
                            getArch(), "atlmfc")));
  }
  if (!universalCRTLibPath.empty()) {
    StringRef ArchName = archToWindowsSDKArch(getArch());
    if (!ArchName.empty()) {
      path::append(universalCRTLibPath, ArchName);
      searchPaths.push_back(saver().save(universalCRTLibPath.str()));
    }
  }
  if (!windowsSdkLibPath.empty()) {
    std::string path;
    if (appendArchToWindowsSDKLibPath(sdkMajor, windowsSdkLibPath, getArch(),
                                      path))
      searchPaths.push_back(saver().save(path));
  }

  // Libraries specified by `/nodefaultlib:` may not be found in incomplete
  // search paths before lld infers a machine type from input files.
  llvm::StringSet<> noDefaultLibs;
  for (auto &iter : ctx.config.noDefaultLibs)
    noDefaultLibs.insert(findLib(iter.first()).lower());
  ctx.config.noDefaultLibs = std::move(noDefaultLibs);
}

// Parses LIB environment which contains a list of search paths.
void LinkerDriver::addLibSearchPaths() {
  std::optional<std::string> envOpt = Process::GetEnv("LIB");
  if (!envOpt)
    return;
  StringRef env = saver().save(*envOpt);
  while (!env.empty()) {
    StringRef path;
    std::tie(path, env) = env.split(';');
    searchPaths.push_back(path);
  }
}

uint64_t LinkerDriver::getDefaultImageBase() {
  if (ctx.config.is64())
    return ctx.config.dll ? 0x180000000 : 0x140000000;
  return ctx.config.dll ? 0x10000000 : 0x400000;
}

static std::string rewritePath(StringRef s) {
  if (fs::exists(s))
    return relativeToRoot(s);
  return std::string(s);
}

// Reconstructs command line arguments so that so that you can re-run
// the same command with the same inputs. This is for --reproduce.
static std::string createResponseFile(const opt::InputArgList &args,
                                      ArrayRef<StringRef> searchPaths) {
  SmallString<0> data;
  raw_svector_ostream os(data);

  for (auto *arg : args) {
    switch (arg->getOption().getID()) {
    case OPT_linkrepro:
    case OPT_reproduce:
    case OPT_libpath:
    case OPT_winsysroot:
      break;
    case OPT_INPUT:
      os << quote(rewritePath(arg->getValue())) << "\n";
      break;
    case OPT_wholearchive_file:
      os << arg->getSpelling() << quote(rewritePath(arg->getValue())) << "\n";
      break;
    case OPT_call_graph_ordering_file:
    case OPT_deffile:
    case OPT_manifestinput:
    case OPT_natvis:
      os << arg->getSpelling() << quote(rewritePath(arg->getValue())) << '\n';
      break;
    case OPT_order: {
      StringRef orderFile = arg->getValue();
      orderFile.consume_front("@");
      os << arg->getSpelling() << '@' << quote(rewritePath(orderFile)) << '\n';
      break;
    }
    case OPT_pdbstream: {
      const std::pair<StringRef, StringRef> nameFile =
          StringRef(arg->getValue()).split("=");
      os << arg->getSpelling() << nameFile.first << '='
         << quote(rewritePath(nameFile.second)) << '\n';
      break;
    }
    case OPT_implib:
    case OPT_manifestfile:
    case OPT_pdb:
    case OPT_pdbstripped:
    case OPT_out:
      os << arg->getSpelling() << sys::path::filename(arg->getValue()) << "\n";
      break;
    default:
      os << toString(*arg) << "\n";
    }
  }

  for (StringRef path : searchPaths) {
    std::string relPath = relativeToRoot(path);
    os << "/libpath:" << quote(relPath) << "\n";
  }

  return std::string(data);
}

static unsigned parseDebugTypes(COFFLinkerContext &ctx,
                                const opt::InputArgList &args) {
  unsigned debugTypes = static_cast<unsigned>(DebugType::None);

  if (auto *a = args.getLastArg(OPT_debugtype)) {
    SmallVector<StringRef, 3> types;
    StringRef(a->getValue())
        .split(types, ',', /*MaxSplit=*/-1, /*KeepEmpty=*/false);

    for (StringRef type : types) {
      unsigned v = StringSwitch<unsigned>(type.lower())
                       .Case("cv", static_cast<unsigned>(DebugType::CV))
                       .Case("pdata", static_cast<unsigned>(DebugType::PData))
                       .Case("fixup", static_cast<unsigned>(DebugType::Fixup))
                       .Default(0);
      if (v == 0) {
        Warn(ctx) << "/debugtype: unknown option '" << type << "'";
        continue;
      }
      debugTypes |= v;
    }
    return debugTypes;
  }

  // Default debug types
  debugTypes = static_cast<unsigned>(DebugType::CV);
  if (args.hasArg(OPT_driver))
    debugTypes |= static_cast<unsigned>(DebugType::PData);
  if (args.hasArg(OPT_profile))
    debugTypes |= static_cast<unsigned>(DebugType::Fixup);

  return debugTypes;
}

std::string LinkerDriver::getMapFile(const opt::InputArgList &args,
                                     opt::OptSpecifier os,
                                     opt::OptSpecifier osFile) {
  auto *arg = args.getLastArg(os, osFile);
  if (!arg)
    return "";
  if (arg->getOption().getID() == osFile.getID())
    return arg->getValue();

  assert(arg->getOption().getID() == os.getID());
  StringRef outFile = ctx.config.outputFile;
  return (outFile.substr(0, outFile.rfind('.')) + ".map").str();
}

std::string LinkerDriver::getImplibPath() {
  if (!ctx.config.implib.empty())
    return std::string(ctx.config.implib);
  SmallString<128> out = StringRef(ctx.config.outputFile);
  sys::path::replace_extension(out, ".lib");
  return std::string(out);
}

// The import name is calculated as follows:
//
//        | LIBRARY w/ ext |   LIBRARY w/o ext   | no LIBRARY
//   -----+----------------+---------------------+------------------
//   LINK | {value}        | {value}.{.dll/.exe} | {output name}
//    LIB | {value}        | {value}.dll         | {output name}.dll
//
std::string LinkerDriver::getImportName(bool asLib) {
  SmallString<128> out;

  if (ctx.config.importName.empty()) {
    out.assign(sys::path::filename(ctx.config.outputFile));
    if (asLib)
      sys::path::replace_extension(out, ".dll");
  } else {
    out.assign(ctx.config.importName);
    if (!sys::path::has_extension(out))
      sys::path::replace_extension(out,
                                   (ctx.config.dll || asLib) ? ".dll" : ".exe");
  }

  return std::string(out);
}

void LinkerDriver::createImportLibrary(bool asLib) {
  llvm::TimeTraceScope timeScope("Create import library");
  std::vector<COFFShortExport> exports, nativeExports;

  auto getExports = [](SymbolTable &symtab,
                       std::vector<COFFShortExport> &exports) {
    // A member that imports by name carries a hint rather than an ordinal: the
    // export's index in the export name table, whose order fixupExports has
    // set. An EXPORTAS alias imports the name, and so the hint, of the export
    // it repeats.
    StringMap<uint16_t> hints;
    for (Export &e1 : concat<Export>(symtab.exports, symtab.exportAsAliases)) {
      COFFShortExport e2;
      e2.Name = std::string(e1.name);
      e2.SymbolName = std::string(e1.symbolName);
      e2.ExtName = std::string(e1.extName);
      e2.ExportAs = std::string(e1.exportAs);
      e2.ImportName = std::string(e1.importName);
      e2.Ordinal =
          e1.noname
              ? e1.ordinal
              : hints.try_emplace(e1.exportName, hints.size()).first->second;
      e2.Noname = e1.noname;
      e2.Data = e1.data;
      e2.Private = e1.isPrivate;
      e2.Constant = e1.constant;
      // An instance that the image passes on is imported from the DLL that
      // keeps it, as the library that this link read imports it.
      if (e1.owner) {
        e2.DLLName = e1.owner->dllName;
        e2.Noname = e1.owner->externalName.empty();
        if (e1.owner->externalName != e1.name)
          e2.ExportAs = std::string(e1.owner->externalName);
        e2.Ordinal = e1.owner->hdr->OrdinalHint;
      }
      exports.push_back(e2);
    }
  };

  getExports(ctx.symtab, exports);
  if (ctx.config.machine == ARM64X)
    getExports(*ctx.hybridSymtab, nativeExports);

  std::string libName = getImportName(asLib);
  std::string path = getImplibPath();

  // The library states the image and those loaded with it, each with the
  // images it imports from and what it keeps of the entities that images
  // share, so that a link which reads it sees them for images whose own
  // libraries it does not read. They are a member that no link loads: an
  // object of one section, which holds the records, and one absolute symbol,
  // which the library's index lists.
  SmallString<0> payload;
  if (ctx.self) {
    // The groups: the images, each naming those it imports from by their
    // places in the list; the overridable defaults that the link knows of,
    // its own and those the libraries it read state, so that a link which
    // reads only this library knows every slot; and the KCFI types that the
    // image's code range holds, by which the thunks of an image that imports
    // it choose the ranges they test.
    uint64_t kinds[] = {LinkRecordImages, LinkRecordOverrides,
                        LinkRecordImageCode};
    SmallString<0> groups[3];
    raw_svector_ostream imagesOS(groups[0]), overridesOS(groups[1]),
        codeOS(groups[2]);
    std::vector<COFFLinkImage> images;
    for (const LoadedImage *image : ctx.loaded) {
      images.push_back(image->stated);
      for (auto import : image->imports)
        images.back().Imports.push_back(import.getPointer()->order * 2 +
                                        import.getInt());
    }
    writeCOFFLinkImages(imagesOS, images);
    // A default that the DLL defines but does not export is none that
    // another image replaces.
    DenseSet<Symbol *> exported;
    for (Export &e : ctx.symtab.exports)
      exported.insert(e.sym);
    COFFLinkOverrides overrides = ctx.symtab.overrides;
    for (COFFLinkOverrides::Default &d : overrides.Slots)
      if (Symbol *s = d.Name.empty() ? nullptr : ctx.symtab.find(d.Name);
          isa_and_nonnull<DefinedRegular>(s) && !exported.contains(s))
        d = {};
    writeCOFFLinkOverrides(overridesOS, overrides);
    writeCOFFLinkImageCode(codeOS, ctx.codeTypes);
    raw_svector_ostream os(payload);
    encodeLinkRecordsHeader(os, 0);
    for (auto [kind, group] : zip_equal(kinds, groups))
      if (!group.empty())
        encodeLinkRecordGroup(os, kind, group);
  }

  if (!ctx.config.incremental) {
    checkError(writeImportLibrary(libName, path, exports, ctx.config.machine,
                                  ctx.config.mingw, nativeExports, payload));
    return;
  }

  // If the import library already exists, replace it only if the contents
  // have changed.
  ErrorOr<std::unique_ptr<MemoryBuffer>> oldBuf = MemoryBuffer::getFile(
      path, /*IsText=*/false, /*RequiresNullTerminator=*/false);
  if (!oldBuf) {
    checkError(writeImportLibrary(libName, path, exports, ctx.config.machine,
                                  ctx.config.mingw, nativeExports, payload));
    return;
  }

  SmallString<128> tmpName;
  if (std::error_code ec =
          sys::fs::createUniqueFile(path + ".tmp-%%%%%%%%.lib", tmpName))
    Fatal(ctx) << "cannot create temporary file for import library " << path
               << ": " << ec.message();

  if (Error e =
          writeImportLibrary(libName, tmpName, exports, ctx.config.machine,
                             ctx.config.mingw, nativeExports, payload)) {
    checkError(std::move(e));
    return;
  }

  std::unique_ptr<MemoryBuffer> newBuf = check(MemoryBuffer::getFile(
      tmpName, /*IsText=*/false, /*RequiresNullTerminator=*/false));
  if ((*oldBuf)->getBuffer() != newBuf->getBuffer()) {
    oldBuf->reset();
    checkError(errorCodeToError(sys::fs::rename(tmpName, path)));
  } else {
    sys::fs::remove(tmpName);
  }
}

void LinkerDriver::enqueueTask(std::function<void()> task) {
  taskQueue.push_back(std::move(task));
}

bool LinkerDriver::run() {
  llvm::TimeTraceScope timeScope("Read input files");
  ScopedTimer t(ctx.inputFileTimer);

  bool didWork = !taskQueue.empty();
  while (!taskQueue.empty()) {
    taskQueue.front()();
    taskQueue.pop_front();
  }
  return didWork;
}

// Parse an /order file. If an option is given, the linker places
// COMDAT sections in the same order as their names appear in the
// given file.
void LinkerDriver::parseOrderFile(StringRef arg) {
  // For some reason, the MSVC linker requires a filename to be
  // preceded by "@".
  if (!arg.starts_with("@")) {
    Err(ctx) << "malformed /order option: '@' missing";
    return;
  }

  // Get a list of all comdat sections for error checking.
  DenseSet<StringRef> set;
  for (Chunk *c : ctx.driver.getChunks())
    if (auto *sec = dyn_cast<SectionChunk>(c))
      if (sec->sym)
        set.insert(sec->sym->getName());

  // Open a file.
  StringRef path = arg.substr(1);
  std::unique_ptr<MemoryBuffer> mb =
      CHECK(MemoryBuffer::getFile(path, /*IsText=*/false,
                                  /*RequiresNullTerminator=*/false,
                                  /*IsVolatile=*/true),
            "could not open " + path);

  // Parse a file. An order file contains one symbol per line.
  // All symbols that were not present in a given order file are
  // considered to have the lowest priority 0 and are placed at
  // end of an output section.
  for (StringRef arg : args::getLines(mb->getMemBufferRef())) {
    std::string s(arg);
    if (ctx.config.machine == I386 && !isDecorated(s))
      s = "_" + s;

    if (!set.contains(s)) {
      if (ctx.config.warnMissingOrderSymbol)
        Warn(ctx) << "/order:" << arg << ": missing symbol: " << s
                  << " [LNK4037]";
    } else
      ctx.config.order[s] = INT_MIN + ctx.config.order.size();
  }

  // Include in /reproduce: output if applicable.
  ctx.driver.takeBuffer(std::move(mb));
}

void LinkerDriver::parseCallGraphFile(StringRef path) {
  std::unique_ptr<MemoryBuffer> mb =
      CHECK(MemoryBuffer::getFile(path, /*IsText=*/false,
                                  /*RequiresNullTerminator=*/false,
                                  /*IsVolatile=*/true),
            "could not open " + path);

  // Build a map from symbol name to section.
  DenseMap<StringRef, Symbol *> map;
  for (ObjFile *file : ctx.objFileInstances)
    for (Symbol *sym : file->getSymbols())
      if (sym)
        map[sym->getName()] = sym;

  auto findSection = [&](StringRef name) -> SectionChunk * {
    Symbol *sym = map.lookup(name);
    if (!sym) {
      if (ctx.config.warnMissingOrderSymbol)
        Warn(ctx) << path << ": no such symbol: " << name;
      return nullptr;
    }

    if (DefinedCOFF *dr = dyn_cast_or_null<DefinedCOFF>(sym))
      return dyn_cast_or_null<SectionChunk>(dr->getChunk());
    return nullptr;
  };

  for (StringRef line : args::getLines(*mb)) {
    SmallVector<StringRef, 3> fields;
    line.split(fields, ' ');
    uint64_t count;

    if (fields.size() != 3 || !to_integer(fields[2], count)) {
      Err(ctx) << path << ": parse error";
      return;
    }

    if (SectionChunk *from = findSection(fields[0]))
      if (SectionChunk *to = findSection(fields[1]))
        ctx.config.callGraphProfile[{from, to}] += count;
  }

  // Include in /reproduce: output if applicable.
  ctx.driver.takeBuffer(std::move(mb));
}

static void readCallGraphsFromObjectFiles(COFFLinkerContext &ctx) {
  for (ObjFile *obj : ctx.objFileInstances) {
    if (obj->callgraphSec) {
      ArrayRef<uint8_t> contents;
      cantFail(
          obj->getCOFFObj()->getSectionContents(obj->callgraphSec, contents));
      BinaryStreamReader reader(contents, llvm::endianness::little);
      while (!reader.empty()) {
        uint32_t fromIndex, toIndex;
        uint64_t count;
        if (Error err = reader.readInteger(fromIndex))
          Fatal(ctx) << toString(obj) << ": Expected 32-bit integer";
        if (Error err = reader.readInteger(toIndex))
          Fatal(ctx) << toString(obj) << ": Expected 32-bit integer";
        if (Error err = reader.readInteger(count))
          Fatal(ctx) << toString(obj) << ": Expected 64-bit integer";
        auto *fromSym = dyn_cast_or_null<Defined>(obj->getSymbol(fromIndex));
        auto *toSym = dyn_cast_or_null<Defined>(obj->getSymbol(toIndex));
        if (!fromSym || !toSym)
          continue;
        auto *from = dyn_cast_or_null<SectionChunk>(fromSym->getChunk());
        auto *to = dyn_cast_or_null<SectionChunk>(toSym->getChunk());
        if (from && to)
          ctx.config.callGraphProfile[{from, to}] += count;
      }
    }
  }
}

static void markAddrsig(Symbol *s) {
  if (auto *d = dyn_cast_or_null<Defined>(s))
    if (SectionChunk *c = dyn_cast_or_null<SectionChunk>(d->getChunk()))
      c->keepUnique = true;
}

// The address of a function that another image provides is significant
// where an object may take it: one that the object's table of
// address-significant symbols lists, or else its table of address-taken
// functions, and any that an object with neither refers to; and one whose
// import's entry another producer's object lists as address-taken. A typed
// object's table of functions holds those whose address is not significant
// too, and so says nothing.
static void markTaken(Symbol *s) {
  auto *imp = dyn_cast_or_null<DefinedImportData>(s);
  if (auto *thunk = dyn_cast_or_null<DefinedImportThunk>(s))
    imp = thunk->wrappedSym;
  if (imp)
    imp->file->addressTaken = true;
}

static void findKeepUniqueSections(COFFLinkerContext &ctx) {
  llvm::TimeTraceScope timeScope("Find keep unique sections");

  // Exported symbols could be address-significant in other executables or DSOs,
  // so we conservatively mark them as address-significant.
  ctx.forEachSymtab([](SymbolTable &symtab) {
    for (Export &r : symtab.exports)
      markAddrsig(r.sym);
  });

  // Visit the address-significance table in each object file and mark each
  // referenced symbol as address-significant.
  for (ObjFile *obj : ctx.objFileInstances) {
    ArrayRef<Symbol *> syms = obj->getSymbols();
    if (obj->addrsigSec) {
      for (Symbol *s : obj->getAddrsigSymbols()) {
        markAddrsig(s);
        markTaken(s);
      }
    } else {
      // If an object file does not have an address-significance table,
      // conservatively mark all of its symbols as address-significant.
      bool taken = obj->typed || obj->getGuardFidChunks().empty();
      for (Symbol *s : syms) {
        markAddrsig(s);
        if (taken)
          markTaken(s);
      }
    }
    if (obj->typed)
      continue;
    // Beside typed objects, what another producer's guard tables list keeps
    // its own code as well.
    SmallVector<SectionChunk *, 2> lists(obj->getGuardIATChunks());
    llvm::append_range(lists, obj->getGuardFidChunks());
    for (Symbol *s : obj->getListedSymbols(lists)) {
      if (ctx.typedImage)
        markAddrsig(s);
      markTaken(s);
    }
  }
}

// link.exe replaces each %foo% in altPath with the contents of environment
// variable foo, and adds the two magic env vars _PDB (expands to the basename
// of pdb's output path) and _EXT (expands to the extension of the output
// binary).
// lld only supports %_PDB% and %_EXT% and warns on references to all other env
// vars.
void LinkerDriver::parsePDBAltPath() {
  SmallString<128> buf;
  StringRef pdbBasename =
      sys::path::filename(ctx.config.pdbPath, sys::path::Style::windows);
  StringRef binaryExtension =
      sys::path::extension(ctx.config.outputFile, sys::path::Style::windows);
  if (!binaryExtension.empty())
    binaryExtension = binaryExtension.substr(1); // %_EXT% does not include '.'.

  // Invariant:
  //   +--------- cursor ('a...' might be the empty string).
  //   |   +----- firstMark
  //   |   |   +- secondMark
  //   v   v   v
  //   a...%...%...
  size_t cursor = 0;
  while (cursor < ctx.config.pdbAltPath.size()) {
    size_t firstMark, secondMark;
    if ((firstMark = ctx.config.pdbAltPath.find('%', cursor)) ==
            StringRef::npos ||
        (secondMark = ctx.config.pdbAltPath.find('%', firstMark + 1)) ==
            StringRef::npos) {
      // Didn't find another full fragment, treat rest of string as literal.
      buf.append(ctx.config.pdbAltPath.substr(cursor));
      break;
    }

    // Found a full fragment. Append text in front of first %, and interpret
    // text between first and second % as variable name.
    buf.append(ctx.config.pdbAltPath.substr(cursor, firstMark - cursor));
    StringRef var =
        ctx.config.pdbAltPath.substr(firstMark, secondMark - firstMark + 1);
    if (var.equals_insensitive("%_pdb%"))
      buf.append(pdbBasename);
    else if (var.equals_insensitive("%_ext%"))
      buf.append(binaryExtension);
    else {
      Warn(ctx) << "only %_PDB% and %_EXT% supported in /pdbaltpath:, keeping "
                << var << " as literal";
      buf.append(var);
    }

    cursor = secondMark + 1;
  }

  ctx.config.pdbAltPath = std::move(buf);
}

/// Convert resource files and potentially merge input resource object
/// trees into one resource tree.
/// Call after ObjFile::Instances is complete.
void LinkerDriver::convertResources() {
  llvm::TimeTraceScope timeScope("Convert resources");
  std::vector<ObjFile *> resourceObjFiles;

  for (ObjFile *f : ctx.objFileInstances) {
    if (f->isResourceObjFile())
      resourceObjFiles.push_back(f);
  }

  if (!ctx.config.mingw &&
      (resourceObjFiles.size() > 1 ||
       (resourceObjFiles.size() == 1 && !resources.empty()))) {
    Err(ctx) << (!resources.empty()
                     ? "internal .obj file created from .res files"
                     : toString(resourceObjFiles[1]))
             << ": more than one resource obj file not allowed, already got "
             << resourceObjFiles.front();
    return;
  }

  if (resources.empty() && resourceObjFiles.size() <= 1) {
    // No resources to convert, and max one resource object file in
    // the input. Keep that preconverted resource section as is.
    for (ObjFile *f : resourceObjFiles)
      f->includeResourceChunks();
    return;
  }
  ObjFile *f =
      ObjFile::create(ctx, convertResToCOFF(resources, resourceObjFiles));
  addFile(f);
  f->includeResourceChunks();
}

void LinkerDriver::maybeCreateECExportThunk(StringRef name, Symbol *&sym) {
  if (!sym)
    return;
  Defined *def = sym->getDefined();
  if (!def)
    return;

  if (def->getChunk()->getArm64ECRangeType() != chpe_range_type::Arm64EC)
    return;
  StringRef expName;
  if (auto mangledName = getArm64ECMangledFunctionName(name))
    expName = saver().save("EXP+" + *mangledName);
  else
    expName = saver().save("EXP+" + name);
  sym = ctx.symtab.addGCRoot(expName);
  if (auto undef = dyn_cast<Undefined>(sym)) {
    if (!undef->getWeakAlias()) {
      auto thunk = make<ECExportThunkChunk>(def);
      replaceSymbol<DefinedSynthetic>(undef, undef->getName(), thunk);
    }
  }
}

void LinkerDriver::createECExportThunks() {
  // Check if EXP+ symbols have corresponding $hp_target symbols and use them
  // to create export thunks when available.
  for (Symbol *s : ctx.symtab.expSymbols) {
    if (!s->isUsedInRegularObj)
      continue;
    assert(s->getName().starts_with("EXP+"));
    std::string targetName =
        (s->getName().substr(strlen("EXP+")) + "$hp_target").str();
    Symbol *sym = ctx.symtab.find(targetName);
    if (!sym)
      continue;
    Defined *targetSym = sym->getDefined();
    if (!targetSym)
      continue;

    auto *undef = dyn_cast<Undefined>(s);
    if (undef && !undef->getWeakAlias()) {
      auto thunk = make<ECExportThunkChunk>(targetSym);
      replaceSymbol<DefinedSynthetic>(undef, undef->getName(), thunk);
    }
    if (!targetSym->isGCRoot) {
      targetSym->isGCRoot = true;
      ctx.config.gcroot.push_back(targetSym);
    }
  }

  if (ctx.symtab.entry)
    maybeCreateECExportThunk(ctx.symtab.entry->getName(), ctx.symtab.entry);
  for (Export &e : ctx.symtab.exports) {
    if (!e.data)
      maybeCreateECExportThunk(e.extName.empty() ? e.name : e.extName, e.sym);
  }
}

void LinkerDriver::pullArm64ECIcallHelper() {
  if (!ctx.config.arm64ECIcallHelper)
    ctx.config.arm64ECIcallHelper =
        ctx.symtab.addGCRoot("__icall_helper_arm64ec");
}

// Returns the pattern with no wildcard that gives a symbol its version, the
// earlier of the plain one and the extern "C++" one. A script names symbols as
// the source does, so name loses the underscore that x86 adds to it.
LinkerDriver::ScriptName *LinkerDriver::findScriptName(StringRef &name) {
  if (ctx.config.machine == I386)
    name.consume_front("_");
  if (versionDefinitions.empty())
    return nullptr;
  auto it = scriptNames[0].find(CachedHashStringRef(name));
  ScriptName *found = it == scriptNames[0].end() ? nullptr : &it->second;
  if (scriptNames[1].empty())
    return found;
  it = scriptNames[1].find(CachedHashStringRef(demangleForVersion(name)));
  if (it != scriptNames[1].end() && (!found || it->second.order < found->order))
    found = &it->second;
  return found;
}

uint16_t LinkerDriver::versionOf(StringRef name) {
  if (ScriptName *n = findScriptName(name))
    return n->id;
  return scriptWildcards.match(name).value_or(ELF::VER_NDX_GLOBAL);
}

bool LinkerDriver::isListed(StringRef name) {
  ScriptName *n = findScriptName(name);
  return (n && n->id != ELF::VER_NDX_LOCAL) ||
         (!listedNames.empty() &&
          listedNames.contains(CachedHashStringRef(name))) ||
         listedPatterns.match(name);
}

bool LinkerDriver::admitExport(SymbolTable &symtab, Export &e) {
  uint16_t version = versionOf(e.name);
  if (version == ELF::VER_NDX_LOCAL)
    return false;
  // The version in a symbol's own name comes first, as on ELF.
  if (version == ELF::VER_NDX_GLOBAL || !e.exportAs.empty() ||
      e.name.contains('@'))
    return true;
  symtab.exports.push_back(e);
  symtab.exports.back().isPrivate = true;
  e.exportAs = saver().save(e.name + "@" + versionDefinitions[version].name);
  return true;
}

Export *LinkerDriver::addExport(SymbolTable &symtab, StringRef name,
                                Symbol *sym, ExportSource source) {
  Export e;
  e.name = name;
  e.sym = sym;
  e.source = source;
  auto *def = dyn_cast<Defined>(sym);
  if (Chunk *c = def ? def->getChunk() : nullptr)
    e.data = !(c->getOutputCharacteristics() & IMAGE_SCN_MEM_EXECUTE);
  if (!admitExport(symtab, e))
    return nullptr;
  sym->isExported = true;
  symtab.exports.push_back(e);
  return &symtab.exports.back();
}

// Exports what the symbols themselves state, beside what an option, a
// module-definition file or a directive does. In MinGW, if no symbols are
// chosen to be exported, then all symbols are automatically exported by
// default. This behavior can be forced by the -export-all-symbols option, so
// that it happens even when exports are explicitly specified. The automatic
// behavior can be disabled using the -exclude-all-symbols option, so that
// lld-link behaves like link.exe rather than MinGW in the case that nothing is
// explicitly exported.
//
// A definition of a typed object or of bitcode is exported by ELF's rule for
// a dynamic symbol table instead: where it is not hidden and the source marks
// it, a dynamic list or a script's global names it or, under
// --export-dynamic, it is not link-once. Called again, once LTO has compiled,
// this decides afresh.
void LinkerDriver::exportSymbols(const opt::InputArgList &args) {
  bool all =
      ctx.config.mingw && (args.hasArg(OPT_export_all_symbols) ||
                           (ctx.config.dll && !ctx.symtab.hadExplicitExports &&
                            !(ctx.config.machine == ARM64X &&
                              ctx.hybridSymtab->hadExplicitExports) &&
                            !args.hasArg(OPT_exclude_all_symbols)));

  ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
    llvm::erase_if(symtab.exports, [](const Export &e) {
      if (e.source < ExportSource::ExportAll)
        return false;
      e.sym->isExported = false;
      return true;
    });

    std::optional<AutoExporter> exporter;
    if (all) {
      exporter.emplace(symtab, excludedSymbols);
      for (auto *arg : args.filtered(OPT_wholearchive_file))
        if (std::optional<StringRef> path = findLib(arg->getValue()))
          exporter->addWholeArchive(*path);

      for (auto *arg : args.filtered(OPT_exclude_symbols)) {
        SmallVector<StringRef, 2> vec;
        StringRef(arg->getValue()).split(vec, ',');
        for (StringRef sym : vec)
          exporter->addExcludedSymbol(symtab.mangle(sym));
      }
    }

    symtab.forEachSymbol([&](Symbol *s) {
      uint16_t bits = s->visibility << 8;
      uint16_t visibility = getSymbolVisibility(bits);
      InputFile *file = s->getFile();
      // A reference compiled as hidden or protected names what the image
      // defines, and no import serves it. Only a typed input states a
      // visibility, and a typed image decides last once LTO has compiled.
      if (ltoCompilationDone && visibility != SymbolVisibilityDefault &&
          (isa<DefinedImportThunk>(s) || isa<DefinedImportData>(s)))
        Err(ctx) << s << " is declared "
                 << (visibility == SymbolVisibilityHidden ? "hidden"
                                                          : "protected")
                 << ", so this image must define it, but only "
                 << toString(file) << " does";

      auto *def = dyn_cast<Defined>(s);
      ExportSource source = ExportSource::ExportAll;
      if (file && file->typed) {
        // An absolute symbol has no place in the image to export.
        if (!isa<DefinedCOFF>(s) || visibility == SymbolVisibilityHidden ||
            !((bits & SymbolExported) ||
              (ctx.config.exportDynamic && !(bits & SymbolLinkOnce)) ||
              isListed(s->getName())))
          return;
        // A thread-local variable is reached through its record, which the
        // image exports in its place; with no record nothing reaches it from
        // another image.
        auto *reg = dyn_cast<DefinedRegular>(s);
        if (Symbol *record = symtab.getAux(s).record)
          def = cast<Defined>(record);
        else if (reg && isa<ObjFile>(file) && isTlsChunk(reg->getChunk()))
          return;
        // What an option or the name itself already exports, no mark adds
        // to.
        if (def->isExported)
          return;
        source = ExportSource::Symbol;
      } else if (!all || !exporter->shouldExport(def)) {
        return;
      }
      if (ctx.config.excludedLibs.contains(file->parentName) ||
          !addExport(symtab, def->getName(), def, source))
        return;

      // What the image exports stays in it, and LTO keeps it.
      if (!def->isGCRoot) {
        def->isGCRoot = true;
        ctx.config.gcroot.push_back(def);
      }
      def->isUsedInRegularObj = true;
    });
  });
}

// lld has a feature to create a tar file containing all input files as well as
// all command line options, so that other people can run lld again with exactly
// the same inputs. This feature is accessible via /linkrepro and /reproduce.
//
// /linkrepro and /reproduce are very similar, but /linkrepro takes a directory
// name while /reproduce takes a full path. We have /linkrepro for compatibility
// with Microsoft link.exe.
std::optional<std::string> getReproduceFile(const opt::InputArgList &args) {
  if (auto *arg = args.getLastArg(OPT_reproduce))
    return std::string(arg->getValue());

  if (auto *arg = args.getLastArg(OPT_linkrepro)) {
    SmallString<64> path = StringRef(arg->getValue());
    sys::path::append(path, "repro.tar");
    return std::string(path);
  }

  // This is intentionally not guarded by OPT_lldignoreenv since writing
  // a repro tar file doesn't affect the main output.
  if (auto *path = getenv("LLD_REPRODUCE"))
    return std::string(path);

  return std::nullopt;
}

static std::unique_ptr<llvm::vfs::FileSystem>
getVFS(COFFLinkerContext &ctx, const opt::InputArgList &args) {
  using namespace llvm::vfs;

  const opt::Arg *arg = args.getLastArg(OPT_vfsoverlay);
  if (!arg)
    return nullptr;

  auto bufOrErr = llvm::MemoryBuffer::getFile(arg->getValue());
  if (!bufOrErr) {
    checkError(errorCodeToError(bufOrErr.getError()));
    return nullptr;
  }

  if (auto ret = vfs::getVFSFromYAML(std::move(*bufOrErr),
                                     /*DiagHandler*/ nullptr, arg->getValue()))
    return ret;

  Err(ctx) << "Invalid vfs overlay";
  return nullptr;
}

static StringRef DllDefaultEntryPoint(MachineTypes machine, bool mingw) {
  if (mingw) {
    return (machine == I386) ? "_DllMainCRTStartup@12" : "DllMainCRTStartup";
  } else {
    return (machine == I386) ? "__DllMainCRTStartup@12" : "_DllMainCRTStartup";
  }
}

constexpr const char *lldsaveTempsValues[] = {
    "resolution", "preopt",     "promote", "internalize",  "import",
    "opt",        "precodegen", "prelink", "combinedindex"};

void LinkerDriver::linkerMain(ArrayRef<const char *> argsArr) {
  ScopedTimer rootTimer(ctx.rootTimer);
  Configuration *config = &ctx.config;

  // Needed for LTO.
  InitializeAllTargetInfos();
  InitializeAllTargets();
  InitializeAllTargetMCs();
  InitializeAllAsmParsers();
  InitializeAllAsmPrinters();

  // If the first command line argument is "/lib", link.exe acts like lib.exe.
  // We call our own implementation of lib.exe that understands bitcode files.
  if (argsArr.size() > 1 &&
      (StringRef(argsArr[1]).equals_insensitive("/lib") ||
       StringRef(argsArr[1]).equals_insensitive("-lib"))) {
    if (llvm::libDriverMain(argsArr.slice(1)) != 0)
      Fatal(ctx) << "lib failed";
    return;
  }

  // Parse command line options.
  ArgParser parser(ctx);
  opt::InputArgList args = parser.parse(argsArr);

  // Initialize time trace profiler.
  config->timeTraceEnabled = args.hasArg(OPT_time_trace_eq);
  config->timeTraceGranularity =
      args::getInteger(args, OPT_time_trace_granularity_eq, 500);

  if (config->timeTraceEnabled)
    timeTraceProfilerInitialize(config->timeTraceGranularity, argsArr[0]);

  llvm::TimeTraceScope timeScope("COFF link");

  // Parse and evaluate -mllvm options.
  std::vector<const char *> v;
  v.push_back("lld-link (LLVM option parsing)");
  for (const auto *arg : args.filtered(OPT_mllvm)) {
    v.push_back(arg->getValue());
    config->mllvmOpts.emplace_back(arg->getValue());
  }
  {
    llvm::TimeTraceScope timeScope2("Parse cl::opt");
    cl::ResetAllOptionOccurrences();
    cl::parseCommandLineOptions(config->libraryOptions, v);
  }

  // Handle /errorlimit early, because error() depends on it.
  if (auto *arg = args.getLastArg(OPT_errorlimit)) {
    int n = 20;
    StringRef s = arg->getValue();
    if (s.getAsInteger(10, n))
      Err(ctx) << arg->getSpelling() << " number expected, but got " << s;
    ctx.e.errorLimit = n;
  }

  config->vfs = getVFS(ctx, args);

  // Handle /help
  if (args.hasArg(OPT_help)) {
    printHelp(argsArr[0]);
    return;
  }

  // /threads: takes a positive integer and provides the default value for
  // /opt:lldltojobs=.
  if (auto *arg = args.getLastArg(OPT_threads)) {
    StringRef v(arg->getValue());
    unsigned threads = 0;
    if (!llvm::to_integer(v, threads, 0) || threads == 0)
      Err(ctx) << arg->getSpelling()
               << ": expected a positive integer, but got '" << arg->getValue()
               << "'";
    parallel::strategy = hardware_concurrency(threads);
    config->thinLTOJobs = v.str();
  }

  if (args.hasArg(OPT_show_timing))
    config->showTiming = true;

  config->showSummary = args.hasArg(OPT_summary);
  config->printSearchPaths = args.hasArg(OPT_print_search_paths);

  // Handle --version, which is an lld extension. This option is a bit odd
  // because it doesn't start with "/", but we deliberately chose "--" to
  // avoid conflict with /version and for compatibility with clang-cl.
  if (args.hasArg(OPT_dash_dash_version)) {
    Msg(ctx) << getLLDVersion();
    return;
  }

  // Handle /lldmingw early, since it can potentially affect how other
  // options are handled.
  config->mingw = args.hasArg(OPT_lldmingw);

  config->exportDynamic = args.hasArg(OPT_export_dynamic);
  // Whether another image's instance of a vague entity may stand for the
  // image's own is asked as an import library's members are read.
  if (auto *arg = args.getLastArg(
          OPT_Bno_symbolic, OPT_Bsymbolic_non_weak_functions,
          OPT_Bsymbolic_functions, OPT_Bsymbolic_non_weak, OPT_Bsymbolic))
    config->bsymbolic = getBsymbolicKind(arg->getOption().getName());
  // A dynamic list binds what it does not name, as on ELF.
  if (args.hasArg(OPT_dynamic_list))
    config->bsymbolic = BsymbolicKind::All;
  for (auto *arg : args.filtered(OPT_delayload))
    config->delayLoads.insert(StringRef(arg->getValue()).lower());
  config->functionOverride = args.hasArg(OPT_funcoverride);
  for (auto *arg : args.filtered(OPT_funcoverridedisablefunc))
    for (StringRef name : llvm::split(arg->getValue(), ','))
      config->disabledFunctionOverrides.insert(name);
  if (args.hasArg(OPT_funcoverrideemitcand))
    Warn(ctx) << "/funcoverrideemitcand is ignored: the image as linked "
                 "branches to each function's default body, and Windows "
                 "writes the body it selects";
  for (auto *arg : args.filtered(OPT_ignore_offers))
    config->ignoredOffers.insert(StringRef(arg->getValue()).lower());
  for (auto *arg : args.filtered(OPT_ignore_function_address_equality,
                                 OPT_ignore_function_address_equality_all))
    config->ignoreFunctionAddressEquality.insert(
        StringRef(arg->getNumValues() ? arg->getValue() : "").lower());
  for (auto *arg : args.filtered(OPT_allow_vague_duplicate)) {
    StringRef a = arg->getValue();
    config->allowedDuplicates.push_back(
        a.starts_with("@") ? saver().save(a.lower()) : a);
  }
  config->offersBaseline = args.getLastArgValue(OPT_offers_baseline);
  config->offersEpoch = args.hasArg(OPT_offers_epoch);
  // The last of -unresolved-host-imports, --no-undefined and -z defs decides.
  for (auto *arg :
       args.filtered(OPT_unresolved_host_imports, OPT_no_undefined, OPT_z)) {
    if (arg->getOption().matches(OPT_z) && arg->getValue() != StringRef("defs"))
      Warn(ctx) << "unknown -z value: " << arg->getValue();
    else
      config->unresolvedHostImports =
          arg->getOption().matches(OPT_unresolved_host_imports);
  }
  // The archives whose symbols are no part of the image's interface, and the
  // version scripts and dynamic lists, are known before any input is read,
  // since an object's directives export as it is read. The scripts and lists
  // are ELF's, read with its parser; COFF asks them of each name as an export
  // is stated, where ELF gives each pattern's version to the symbols it finds
  // once all are known.
  SmallVector<SymbolVersion, 0> listed;
  for (auto *arg : args.filtered(OPT_version_script, OPT_dynamic_list,
                                 OPT_export_dynamic_symbol,
                                 OPT_export_dynamic_symbol_list)) {
    StringRef path = arg->getValue();
    if (arg->getOption().matches(OPT_export_dynamic_symbol)) {
      listed.push_back({path, /*isExternCpp=*/false, hasWildcard(path)});
      continue;
    }
    bool isScript = arg->getOption().matches(OPT_version_script);
    if (isScript && versionDefinitions.empty()) {
      versionDefinitions.push_back({"local", ELF::VER_NDX_LOCAL, {}, {}});
      versionDefinitions.push_back({"global", ELF::VER_NDX_GLOBAL, {}, {}});
    }
    std::unique_ptr<MemoryBuffer> mb =
        CHECK(MemoryBuffer::getFile(path), "could not open " + path);
    VersionScriptParser parser(ctx, takeBuffer(std::move(mb)),
                               /*isUnderSysroot=*/false, versionDefinitions);
    if (isScript)
      parser.readVersionScript();
    else
      parser.readDynamicList(listed);
  }
  for (const SymbolVersion &pat : listed) {
    if (pat.hasWildcard || pat.isExternCpp)
      listedPatterns.add(pat, ELF::VER_NDX_GLOBAL);
    else
      listedNames.insert(CachedHashStringRef(pat.name));
  }

  // A name keeps the first version given to it, the globals of a node before
  // its locals.
  uint32_t order = 0;
  for (const VersionDefinition &v : versionDefinitions) {
    for (auto [i, pat] : enumerate(concat<const SymbolVersion>(
             v.nonLocalPatterns, v.localPatterns))) {
      uint16_t id = i < v.nonLocalPatterns.size() ? v.id : ELF::VER_NDX_LOCAL;
      if (pat.hasWildcard)
        continue;
      auto [it, inserted] = scriptNames[pat.isExternCpp].try_emplace(
          CachedHashStringRef(pat.name), ScriptName{order++, id});
      if (!inserted && it->second.id != id)
        Warn(ctx) << "attempt to reassign symbol '" << pat.name << "' of "
                  << getVersionName(versionDefinitions, it->second.id) << " to "
                  << getVersionName(versionDefinitions, id);
    }
  }
  if (!versionDefinitions.empty())
    scriptWildcards = VersionPatternMatcher(ctx, versionDefinitions);
  config->excludedLibs = args::getExcludeLibs(args, OPT_exclude_libs);
  if (config->mingw)
    ctx.e.errorLimitExceededMsg = "too many errors emitted, stopping now"
                                  " (use --error-limit=0 to see all errors)";

  // Handle /linkrepro and /reproduce.
  {
    llvm::TimeTraceScope timeScope2("Reproducer");
    if (std::optional<std::string> path = getReproduceFile(args)) {
      Expected<std::unique_ptr<TarWriter>> errOrWriter =
          TarWriter::create(*path, sys::path::stem(*path));

      if (errOrWriter) {
        tar = std::move(*errOrWriter);
      } else {
        Err(ctx) << "/linkrepro: failed to open " << *path << ": "
                 << toString(errOrWriter.takeError());
      }
    }
  }
  // Handle /linkreprofullpathrsp
  if (auto *arg = args.getLastArg(OPT_linkreprofullpathrsp)) {
    std::error_code ec;
    reproFile = std::make_unique<raw_fd_ostream>(arg->getValue(), ec);
    if (ec) {
      Err(ctx) << "cannot open " << arg->getValue() << ": " << ec.message();
      reproFile.reset();
    }
  }

  if (!args.hasArg(OPT_INPUT, OPT_wholearchive_file)) {
    if (args.hasArg(OPT_deffile))
      config->noEntry = true;
    else
      Fatal(ctx) << "no input files";
  }

  // Construct search path list.
  {
    llvm::TimeTraceScope timeScope2("Search paths");
    searchPaths.emplace_back("");
    for (auto *arg : args.filtered(OPT_libpath))
      searchPaths.push_back(arg->getValue());
    if (!config->mingw) {
      // Prefer the Clang provided builtins over the ones bundled with MSVC.
      // In MinGW mode, the compiler driver passes the necessary libpath
      // options explicitly.
      addClangLibSearchPaths(argsArr[0]);
      // Don't automatically deduce the lib path from the environment or MSVC
      // installations when operating in mingw mode. (This also makes LLD ignore
      // winsysroot and vctoolsdir arguments.)
      if (args.hasArg(OPT_winsysroot, OPT_vctoolsdir, OPT_winsdkdir))
        detectWinSysRoot(args);
      else
        pendingWinSysRootArgs = &args;
      if (!args.hasArg(OPT_lldignoreenv, OPT_winsysroot, OPT_vctoolsdir,
                       OPT_vctoolsversion, OPT_winsdkdir, OPT_winsdkversion))
        addLibSearchPaths();
    } else {
      if (args.hasArg(OPT_vctoolsdir, OPT_winsysroot))
        Warn(ctx) << "ignoring /vctoolsdir or /winsysroot flags in MinGW mode";
    }
  }

  // Handle /ignore
  for (auto *arg : args.filtered(OPT_ignore)) {
    SmallVector<StringRef, 8> vec;
    StringRef(arg->getValue()).split(vec, ',');
    for (StringRef s : vec) {
      if (s == "4037")
        config->warnMissingOrderSymbol = false;
      else if (s == "4099")
        config->warnDebugInfoUnusable = false;
      else if (s == "4217")
        config->warnLocallyDefinedImported = false;
      else if (s == "longsections")
        config->warnLongSectionNames = false;
      else if (s == "importeddllmain")
        config->warnImportedDllMain = false;
      // Other warning numbers are ignored.
    }
  }

  // Handle /out
  if (auto *arg = args.getLastArg(OPT_out))
    config->outputFile = arg->getValue();

  // Handle /verbose
  if (args.hasArg(OPT_verbose))
    config->verbose = true;
  ctx.e.verbose = config->verbose;

  // Handle /force or /force:unresolved
  if (args.hasArg(OPT_force, OPT_force_unresolved))
    config->forceUnresolved = true;

  // Handle /force or /force:multiple
  if (args.hasArg(OPT_force, OPT_force_multiple))
    config->forceMultiple = true;

  // Handle /force or /force:multipleres
  if (args.hasArg(OPT_force, OPT_force_multipleres))
    config->forceMultipleRes = true;

  // Don't warn about long section names, such as .debug_info, for mingw (or
  // when -debug:dwarf is requested, handled below).
  if (config->mingw)
    config->warnLongSectionNames = false;

  bool doGC = true;

  // Handle /debug
  bool shouldCreatePDB = false;
  for (auto *arg : args.filtered(OPT_debug, OPT_debug_opt)) {
    std::string str;
    if (arg->getOption().getID() == OPT_debug)
      str = "full";
    else
      str = StringRef(arg->getValue()).lower();
    SmallVector<StringRef, 1> vec;
    StringRef(str).split(vec, ',');
    for (StringRef s : vec) {
      if (s == "fastlink") {
        Warn(ctx) << "/debug:fastlink unsupported; using /debug:full";
        s = "full";
      }
      if (s == "none") {
        config->debug = false;
        config->incremental = false;
        config->includeDwarfChunks = false;
        config->debugGHashes = false;
        config->writeSymtab = false;
        shouldCreatePDB = false;
        doGC = true;
      } else if (s == "full" || s == "ghash" || s == "noghash") {
        config->debug = true;
        config->incremental = true;
        config->includeDwarfChunks = true;
        if (s == "full" || s == "ghash")
          config->debugGHashes = true;
        shouldCreatePDB = true;
        doGC = false;
      } else if (s == "dwarf") {
        config->debug = true;
        config->incremental = true;
        config->includeDwarfChunks = true;
        config->writeSymtab = true;
        config->warnLongSectionNames = false;
        doGC = false;
      } else if (s == "nodwarf") {
        config->includeDwarfChunks = false;
      } else if (s == "symtab") {
        config->writeSymtab = true;
        doGC = false;
      } else if (s == "nosymtab") {
        config->writeSymtab = false;
      } else {
        Err(ctx) << "/debug: unknown option: " << s;
      }
    }
  }

  // Handle /demangle
  config->demangle = args.hasFlag(OPT_demangle, OPT_demangle_no, true);

  // Handle /debugtype
  config->debugTypes = parseDebugTypes(ctx, args);

  // Handle /driver[:uponly|:wdm].
  config->driverUponly = args.hasArg(OPT_driver_uponly) ||
                         args.hasArg(OPT_driver_uponly_wdm) ||
                         args.hasArg(OPT_driver_wdm_uponly);
  config->driverWdm = args.hasArg(OPT_driver_wdm) ||
                      args.hasArg(OPT_driver_uponly_wdm) ||
                      args.hasArg(OPT_driver_wdm_uponly);
  config->driver =
      config->driverUponly || config->driverWdm || args.hasArg(OPT_driver);

  // Handle /pdb
  if (shouldCreatePDB) {
    if (auto *arg = args.getLastArg(OPT_pdb))
      config->pdbPath = arg->getValue();
    if (auto *arg = args.getLastArg(OPT_pdbaltpath))
      config->pdbAltPath = arg->getValue();
    if (auto *arg = args.getLastArg(OPT_pdbpagesize))
      parsePDBPageSize(arg->getValue());
    if (args.hasArg(OPT_natvis))
      config->natvisFiles = args.getAllArgValues(OPT_natvis);
    if (args.hasArg(OPT_pdbstream)) {
      for (const StringRef value : args.getAllArgValues(OPT_pdbstream)) {
        const std::pair<StringRef, StringRef> nameFile = value.split("=");
        const StringRef name = nameFile.first;
        const std::string file = nameFile.second.str();
        config->namedStreams[name] = file;
      }
    }

    if (auto *arg = args.getLastArg(OPT_pdb_source_path))
      config->pdbSourcePath = arg->getValue();
  }

  // Handle /pdbstripped
  if (args.hasArg(OPT_pdbstripped))
    Warn(ctx) << "ignoring /pdbstripped flag, it is not yet supported";

  // Handle /noentry
  if (args.hasArg(OPT_noentry)) {
    if (args.hasArg(OPT_dll))
      config->noEntry = true;
    else
      Err(ctx) << "/noentry must be specified with /dll";
  }

  // Handle /dll
  if (args.hasArg(OPT_dll)) {
    config->dll = true;
    config->manifestID = 2;
  }

  // Handle /dynamicbase and /fixed. We can't use hasFlag for /dynamicbase
  // because we need to explicitly check whether that option or its inverse was
  // present in the argument list in order to handle /fixed.
  auto *dynamicBaseArg = args.getLastArg(OPT_dynamicbase, OPT_dynamicbase_no);
  if (dynamicBaseArg &&
      dynamicBaseArg->getOption().getID() == OPT_dynamicbase_no)
    config->dynamicBase = false;

  // MSDN claims "/FIXED:NO is the default setting for a DLL, and /FIXED is the
  // default setting for any other project type.", but link.exe defaults to
  // /FIXED:NO for exe outputs as well. Match behavior, not docs.
  bool fixed = args.hasFlag(OPT_fixed, OPT_fixed_no, false);
  if (fixed) {
    if (dynamicBaseArg &&
        dynamicBaseArg->getOption().getID() == OPT_dynamicbase) {
      Err(ctx) << "/fixed must not be specified with /dynamicbase";
    } else {
      config->relocatable = false;
      config->dynamicBase = false;
    }
  }

  // Handle /appcontainer
  config->appContainer =
      args.hasFlag(OPT_appcontainer, OPT_appcontainer_no, false);

  // Handle /machine
  {
    llvm::TimeTraceScope timeScope2("Machine arg");
    if (auto *arg = args.getLastArg(OPT_machine)) {
      MachineTypes machine = getMachineType(arg->getValue());
      if (machine == IMAGE_FILE_MACHINE_UNKNOWN)
        Fatal(ctx) << "unknown /machine argument: " << arg->getValue();
      setMachine(machine);
    }
  }

  // Handle /nodefaultlib:<filename>
  {
    llvm::TimeTraceScope timeScope2("Nodefaultlib");
    for (auto *arg : args.filtered(OPT_nodefaultlib))
      config->noDefaultLibs.insert(findLib(arg->getValue()).lower());
  }

  // Handle /nodefaultlib
  if (args.hasArg(OPT_nodefaultlib_all))
    config->noDefaultLibAll = true;

  // Handle /base
  if (auto *arg = args.getLastArg(OPT_base))
    parseNumbers(arg->getValue(), &config->imageBase);

  // Handle /filealign
  if (auto *arg = args.getLastArg(OPT_filealign)) {
    parseNumbers(arg->getValue(), &config->fileAlign);
    if (!isPowerOf2_64(config->fileAlign))
      Err(ctx) << "/filealign: not a power of two: " << config->fileAlign;
  }

  // Handle /stack
  if (auto *arg = args.getLastArg(OPT_stack))
    parseNumbers(arg->getValue(), &config->stackReserve, &config->stackCommit);

  // Handle /guard:cf
  if (auto *arg = args.getLastArg(OPT_guard))
    parseGuard(arg->getValue());

  // Handle /heap
  if (auto *arg = args.getLastArg(OPT_heap))
    parseNumbers(arg->getValue(), &config->heapReserve, &config->heapCommit);

  // Handle /version
  if (auto *arg = args.getLastArg(OPT_version))
    parseVersion(arg->getValue(), &config->majorImageVersion,
                 &config->minorImageVersion);

  // Handle /subsystem. As link.exe does, a later one without a version keeps
  // the version an earlier one gave.
  for (auto *arg : args.filtered(OPT_subsystem))
    parseSubsystem(arg->getValue(), &config->subsystem,
                   &config->majorSubsystemVersion,
                   &config->minorSubsystemVersion);

  // Handle /osversion
  if (auto *arg = args.getLastArg(OPT_osversion)) {
    parseVersion(arg->getValue(), &config->majorOSVersion,
                 &config->minorOSVersion);
  } else {
    config->majorOSVersion = config->majorSubsystemVersion;
    config->minorOSVersion = config->minorSubsystemVersion;
  }

  // Handle /timestamp
  if (llvm::opt::Arg *arg = args.getLastArg(OPT_timestamp, OPT_repro)) {
    if (arg->getOption().getID() == OPT_repro) {
      config->timestamp = 0;
      config->repro = true;
    } else {
      config->repro = false;
      StringRef value(arg->getValue());
      if (value.getAsInteger(0, config->timestamp))
        Fatal(ctx) << "invalid timestamp: " << value
                   << ".  Expected 32-bit integer";
    }
  } else {
    config->repro = false;
    if (std::optional<std::string> epoch =
            Process::GetEnv("SOURCE_DATE_EPOCH")) {
      StringRef value(*epoch);
      if (value.getAsInteger(0, config->timestamp))
        Fatal(ctx) << "invalid SOURCE_DATE_EPOCH timestamp: " << value
                   << ".  Expected 32-bit integer";
    } else {
      config->timestamp = time(nullptr);
    }
  }

  // Handle /alternatename
  for (auto *arg : args.filtered(OPT_alternatename))
    ctx.symtab.parseAlternateName(arg->getValue());

  // Handle /include
  for (auto *arg : args.filtered(OPT_incl))
    ctx.symtab.addGCRoot(arg->getValue());

  // Handle /implib
  if (auto *arg = args.getLastArg(OPT_implib))
    config->implib = arg->getValue();

  config->noimplib = args.hasArg(OPT_noimplib);

  if (args.hasArg(OPT_profile))
    doGC = true;
  // Handle /opt.
  std::optional<ICFLevel> icfLevel;
  if (args.hasArg(OPT_profile))
    icfLevel = ICFLevel::None;
  unsigned tailMerge = 1;
  bool ltoDebugPM = false;
  for (auto *arg : args.filtered(OPT_opt)) {
    std::string str = StringRef(arg->getValue()).lower();
    SmallVector<StringRef, 1> vec;
    StringRef(str).split(vec, ',');
    for (StringRef s : vec) {
      if (s == "ref") {
        doGC = true;
      } else if (s == "noref") {
        doGC = false;
      } else if (s == "icf" || s.starts_with("icf=")) {
        icfLevel = ICFLevel::All;
      } else if (s == "safeicf") {
        icfLevel = ICFLevel::Safe;
      } else if (s == "noicf") {
        icfLevel = ICFLevel::None;
      } else if (s == "lldtailmerge") {
        tailMerge = 2;
      } else if (s == "nolldtailmerge") {
        tailMerge = 0;
      } else if (s == "ltodebugpassmanager") {
        ltoDebugPM = true;
      } else if (s == "noltodebugpassmanager") {
        ltoDebugPM = false;
      } else if (s.consume_front("lldlto=")) {
        if (s.getAsInteger(10, config->ltoo) || config->ltoo > 3)
          Err(ctx) << "/opt:lldlto: invalid optimization level: " << s;
      } else if (s.consume_front("lldltocgo=")) {
        config->ltoCgo.emplace();
        if (s.getAsInteger(10, *config->ltoCgo) || *config->ltoCgo > 3)
          Err(ctx) << "/opt:lldltocgo: invalid codegen optimization level: "
                   << s;
      } else if (s.consume_front("lldltojobs=")) {
        if (!get_threadpool_strategy(s))
          Err(ctx) << "/opt:lldltojobs: invalid job count: " << s;
        config->thinLTOJobs = s.str();
      } else if (s.consume_front("lldltopartitions=")) {
        if (s.getAsInteger(10, config->ltoPartitions) ||
            config->ltoPartitions == 0)
          Err(ctx) << "/opt:lldltopartitions: invalid partition count: " << s;
      } else if (s != "lbr" && s != "nolbr")
        Err(ctx) << "/opt: unknown option: " << s;
    }
  }

  if (!icfLevel)
    icfLevel = doGC ? ICFLevel::All : ICFLevel::None;
  config->doGC = doGC;
  config->doICF = *icfLevel;
  config->tailMerge =
      (tailMerge == 1 && config->doICF != ICFLevel::None) || tailMerge == 2;
  config->ltoDebugPassManager = ltoDebugPM;

  // Handle /lldsavetemps
  if (args.hasArg(OPT_lldsavetemps)) {
    config->saveTempsArgs.insert_range(lldsaveTempsValues);
  } else {
    for (auto *arg : args.filtered(OPT_lldsavetemps_colon)) {
      StringRef s = arg->getValue();
      if (llvm::is_contained(lldsaveTempsValues, s))
        config->saveTempsArgs.insert(s);
      else
        Err(ctx) << "unknown /lldsavetemps value: " << s;
    }
  }

  // Handle /lldemit
  if (auto *arg = args.getLastArg(OPT_lldemit)) {
    StringRef s = arg->getValue();
    if (s == "obj")
      config->emit = EmitKind::Obj;
    else if (s == "llvm")
      config->emit = EmitKind::LLVM;
    else if (s == "asm")
      config->emit = EmitKind::ASM;
    else
      Err(ctx) << "/lldemit: unknown option: " << s;
  }

  // Handle /kill-at
  if (args.hasArg(OPT_kill_at))
    config->killAt = true;

  // Handle /lldltocache
  if (auto *arg = args.getLastArg(OPT_lldltocache))
    config->ltoCache = arg->getValue();

  // Handle /lldsavecachepolicy
  if (auto *arg = args.getLastArg(OPT_lldltocachepolicy))
    config->ltoCachePolicy = CHECK(
        parseCachePruningPolicy(arg->getValue()),
        Twine("/lldltocachepolicy: invalid cache policy: ") + arg->getValue());

  // Handle /failifmismatch
  for (auto *arg : args.filtered(OPT_failifmismatch))
    checkFailIfMismatch(arg->getValue(), nullptr);

  // Handle /merge
  for (auto *arg : args.filtered(OPT_merge))
    parseMerge(arg->getValue());

  // Handle /discard-section
  for (auto *arg : args.filtered(OPT_discard_section))
    config->discardSection.insert(arg->getValue());

  // Add default section merging rules after user rules. User rules take
  // precedence, but we will emit a warning if there is a conflict.
  config->merge.insert({".idata", ".rdata"});
  config->merge.insert({".didat", ".rdata"});
  parseMerge(".edata=.rdata");
  parseMerge(".xdata=.rdata");
  parseMerge(".00cfg=.rdata");
  parseMerge(".bss=.data");

  if (isArm64EC(config->machine))
    parseMerge(".wowthk=.text");

  if (config->mingw) {
    parseMerge(".ctors=.rdata");
    parseMerge(".dtors=.rdata");
    parseMerge(".CRT=.rdata");
    parseMerge(".data_cygwin_nocopy=.data");
  }

  // Handle /section
  for (auto *arg : args.filtered(OPT_section))
    parseSection(arg->getValue());
  // Handle /sectionlayout
  if (auto *arg = args.getLastArg(OPT_sectionlayout))
    parseSectionLayout(arg->getValue());

  // Handle /align
  if (auto *arg = args.getLastArg(OPT_align)) {
    parseNumbers(arg->getValue(), &config->align);
    if (!isPowerOf2_64(config->align))
      Err(ctx) << "/align: not a power of two: " << StringRef(arg->getValue());
    if (!args.hasArg(OPT_driver))
      Warn(ctx) << "/align specified without /driver; image may not run";
  }

  // Handle /aligncomm
  for (auto *arg : args.filtered(OPT_aligncomm))
    ctx.symtab.parseAligncomm(arg->getValue());

  // Handle /manifestdependency.
  for (auto *arg : args.filtered(OPT_manifestdependency))
    config->manifestDependencies.insert(arg->getValue());

  // Handle /manifest and /manifest:
  if (auto *arg = args.getLastArg(OPT_manifest, OPT_manifest_colon)) {
    if (arg->getOption().getID() == OPT_manifest)
      config->manifest = Configuration::SideBySide;
    else
      parseManifest(arg->getValue());
  }

  // Handle /manifestuac
  if (auto *arg = args.getLastArg(OPT_manifestuac))
    parseManifestUAC(arg->getValue());

  // Handle /manifestfile
  if (auto *arg = args.getLastArg(OPT_manifestfile))
    config->manifestFile = arg->getValue();

  // Handle /manifestinput
  for (auto *arg : args.filtered(OPT_manifestinput))
    config->manifestInput.push_back(arg->getValue());

  // Handle /thinlto-distributor:<path>
  config->dtltoDistributor = args.getLastArgValue(OPT_thinlto_distributor);

  // Handle /thinlto-distributor-arg:<arg>
  config->dtltoDistributorArgs =
      args::getStrings(args, OPT_thinlto_distributor_arg);

  // Handle /thinlto-remote-compiler:<path>
  config->dtltoCompiler = args.getLastArgValue(OPT_thinlto_remote_compiler);
  if (!config->dtltoDistributor.empty() && config->dtltoCompiler.empty())
    Err(ctx) << "A value must be specified for /thinlto-remote-compiler if "
                "/thinlto-distributor is specified.";

  // Handle /thinlto-remote-compiler-prepend-arg:<arg>
  config->dtltoCompilerPrependArgs =
      args::getStrings(args, OPT_thinlto_remote_compiler_prepend_arg);

  // Handle /thinlto-remote-compiler-arg:<arg>
  config->dtltoCompilerArgs =
      args::getStrings(args, OPT_thinlto_remote_compiler_arg);

  // Handle /fat-lto-objects
  config->fatLTOObjects =
      args.hasFlag(OPT_fat_lto_objects, OPT_fat_lto_objects_no, false);

  // Handle /dwodir
  config->dwoDir = args.getLastArgValue(OPT_dwodir);

  config->thinLTOEmitImportsFiles = args.hasArg(OPT_thinlto_emit_imports_files);
  config->thinLTOIndexOnly = args.hasArg(OPT_thinlto_index_only) ||
                             args.hasArg(OPT_thinlto_index_only_arg);
  config->thinLTOIndexOnlyArg =
      args.getLastArgValue(OPT_thinlto_index_only_arg);
  std::tie(config->thinLTOPrefixReplaceOld, config->thinLTOPrefixReplaceNew,
           config->thinLTOPrefixReplaceNativeObject) =
      getOldNewOptionsExtra(ctx, args, OPT_thinlto_prefix_replace);
  config->thinLTOObjectSuffixReplace =
      getOldNewOptions(ctx, args, OPT_thinlto_object_suffix_replace);
  config->ltoObjPath = args.getLastArgValue(OPT_lto_obj_path);
  config->ltoCSProfileGenerate = args.hasArg(OPT_lto_cs_profile_generate);
  config->ltoCSProfileFile = args.getLastArgValue(OPT_lto_cs_profile_file);
  config->ltoSampleProfileName = args.getLastArgValue(OPT_lto_sample_profile);
  // Handle miscellaneous boolean flags.
  config->ltoPGOWarnMismatch = args.hasFlag(OPT_lto_pgo_warn_mismatch,
                                            OPT_lto_pgo_warn_mismatch_no, true);
  config->ltoWholeProgramVisibility =
      args.hasFlag(OPT_lto_whole_program_visibility,
                   OPT_lto_whole_program_visibility_no, false);
  config->ltoValidateAllVtablesHaveTypeInfos =
      args.hasFlag(OPT_lto_validate_all_vtables_have_type_infos,
                   OPT_lto_validate_all_vtables_have_type_infos_no, false);
  config->allowBind = args.hasFlag(OPT_allowbind, OPT_allowbind_no, true);
  config->allowIsolation =
      args.hasFlag(OPT_allowisolation, OPT_allowisolation_no, true);
  config->incremental =
      args.hasFlag(OPT_incremental, OPT_incremental_no,
                   !config->doGC && config->doICF == ICFLevel::None &&
                       !args.hasArg(OPT_order) && !args.hasArg(OPT_profile));
  config->integrityCheck =
      args.hasFlag(OPT_integritycheck, OPT_integritycheck_no, false);
  config->cetCompat = args.hasFlag(OPT_cetcompat, OPT_cetcompat_no, false);
  config->cetCompatStrict =
      args.hasFlag(OPT_cetcompatstrict, OPT_cetcompatstrict_no, false);
  config->cetCompatIpValidationRelaxed = args.hasFlag(
      OPT_cetipvalidationrelaxed, OPT_cetipvalidationrelaxed_no, false);
  config->cetCompatDynamicApisInProcOnly = args.hasFlag(
      OPT_cetdynamicapisinproc, OPT_cetdynamicapisinproc_no, false);
  config->hotpatchCompat =
      args.hasFlag(OPT_hotpatchcompatible, OPT_hotpatchcompatible_no, false);
  config->nxCompat = args.hasFlag(OPT_nxcompat, OPT_nxcompat_no, true);
  for (auto *arg : args.filtered(OPT_swaprun))
    parseSwaprun(arg->getValue());
  config->terminalServerAware =
      !config->dll && args.hasFlag(OPT_tsaware, OPT_tsaware_no, true);
  config->autoImport =
      args.hasFlag(OPT_auto_import, OPT_auto_import_no, config->mingw);
  config->pseudoRelocs = args.hasFlag(
      OPT_runtime_pseudo_reloc, OPT_runtime_pseudo_reloc_no, config->mingw);
  config->stdcallFixup =
      args.hasFlag(OPT_stdcall_fixup, OPT_stdcall_fixup_no, config->mingw);
  config->warnStdcallFixup = !args.hasArg(OPT_stdcall_fixup);

  if (args.hasFlag(OPT_inferasanlibs, OPT_inferasanlibs_no, false))
    Warn(ctx) << "ignoring '/inferasanlibs', this flag is not supported";

  if (args.hasArg(OPT_rpath))
    Warn(ctx) << "ignoring '-rpath', a PE image has no run-time library "
                 "search path";

  if (config->incremental && args.hasArg(OPT_profile)) {
    Warn(ctx) << "ignoring '/incremental' due to '/profile' specification";
    config->incremental = false;
  }

  if (config->incremental && args.hasArg(OPT_order)) {
    Warn(ctx) << "ignoring '/incremental' due to '/order' specification";
    config->incremental = false;
  }

  if (config->incremental && config->doGC) {
    Warn(ctx) << "ignoring '/incremental' because REF is enabled; use "
                 "'/opt:noref' to "
                 "disable";
    config->incremental = false;
  }

  if (config->incremental && config->doICF != ICFLevel::None) {
    Warn(ctx) << "ignoring '/incremental' because ICF is enabled; use "
                 "'/opt:noicf' to "
                 "disable";
    config->incremental = false;
  }

  if (args.hasFlag(OPT_prefetch_inputs, OPT_prefetch_inputs_no, false))
    config->prefetchInputs = true;

  config->optRemarksFilename = args.getLastArgValue(OPT_opt_remarks_filename);
  config->optRemarksPasses = args.getLastArgValue(OPT_opt_remarks_passes);
  config->optRemarksFormat = args.getLastArgValue(OPT_opt_remarks_format);
  config->optRemarksWithHotness = args.hasArg(OPT_opt_remarks_with_hotness);
  if (auto *arg = args.getLastArg(OPT_opt_remarks_hotness_threshold)) {
    auto resultOrErr = remarks::parseHotnessThresholdOption(arg->getValue());
    if (!resultOrErr)
      Err(ctx) << arg->getSpelling() << ": invalid argument '"
               << arg->getValue() << "', only integer or 'auto' is supported";
    else
      config->optRemarksHotnessThreshold = *resultOrErr;
  }

  if (errCount(ctx))
    return;

  SmallSet<sys::fs::UniqueID, 0> wholeArchives;
  for (auto *arg : args.filtered(OPT_wholearchive_file))
    if (std::optional<StringRef> path = findLib(arg->getValue()))
      if (std::optional<sys::fs::UniqueID> id = getUniqueID(*path))
        wholeArchives.insert(*id);

  // A predicate returning true if a given path is an argument for
  // /wholearchive:, or /wholearchive is enabled globally.
  // This function is a bit tricky because "foo.obj /wholearchive:././foo.obj"
  // needs to be handled as "/wholearchive:foo.obj foo.obj".
  auto isWholeArchive = [&](StringRef path) -> bool {
    if (args.hasArg(OPT_wholearchive_flag))
      return true;
    if (std::optional<sys::fs::UniqueID> id = getUniqueID(path))
      return wholeArchives.contains(*id);
    return false;
  };

  // Create a list of input files. These can be given as OPT_INPUT options
  // and OPT_wholearchive_file options, and we also need to track OPT_start_lib
  // and OPT_end_lib.
  {
    llvm::TimeTraceScope timeScope2("Parse & queue inputs");
    bool inLib = false;
    for (auto *arg : args) {
      switch (arg->getOption().getID()) {
      case OPT_end_lib:
        if (!inLib)
          Err(ctx) << "stray " << arg->getSpelling();
        inLib = false;
        break;
      case OPT_start_lib:
        if (inLib)
          Err(ctx) << "nested " << arg->getSpelling();
        inLib = true;
        break;
      case OPT_wholearchive_file:
        if (std::optional<StringRef> path =
                findFileIfNew(findLib(arg->getValue())))
          enqueuePath(*path, inLib, InputOpt::WholeArchive);
        break;
      case OPT_INPUT:
        if (std::optional<StringRef> path = findFileIfNew(arg->getValue()))
          enqueuePath(*path, inLib,
                      isWholeArchive(*path) ? InputOpt::WholeArchive
                                            : InputOpt::None);
        break;
      default:
        // Ignore other options.
        break;
      }
    }
  }

  // Read all input files given via the command line.
  run();
  if (errorCount())
    return;

  // We should have inferred a machine type by now from the input files, but if
  // not we assume x64.
  if (config->machine == IMAGE_FILE_MACHINE_UNKNOWN) {
    Warn(ctx) << "/machine is not specified. x64 is assumed";
    setMachine(AMD64);
  }
  config->wordsize = config->is64() ? 8 : 4;

  if (config->printSearchPaths) {
    SmallString<256> buffer;
    raw_svector_ostream stream(buffer);
    stream << "Library search paths:\n";

    for (StringRef path : searchPaths) {
      if (path == "")
        path = "(cwd)";
      stream << "  " << path << "\n";
    }

    Msg(ctx) << buffer;
  }

  // Process files specified as /defaultlib. These must be processed after
  // addWinSysRootLibSearchPaths(), which is why they are in a separate loop.
  for (auto *arg : args.filtered(OPT_defaultlib))
    if (std::optional<StringRef> path = findLibIfNew(arg->getValue()))
      enqueuePath(*path, false, InputOpt::DefaultLib);
  run();
  if (errorCount())
    return;

  // Handle /RELEASE
  if (args.hasArg(OPT_release))
    config->writeCheckSum = true;

  // Handle /safeseh, x86 only, on by default, except for mingw.
  if (config->machine == I386) {
    config->safeSEH = args.hasFlag(OPT_safeseh, OPT_safeseh_no, !config->mingw);
    config->noSEH = args.hasArg(OPT_noseh);
  }

  // Handle /stub
  if (auto *arg = args.getLastArg(OPT_stub))
    parseDosStub(arg->getValue());

  // Handle /functionpadmin
  for (auto *arg : args.filtered(OPT_functionpadmin, OPT_functionpadmin_opt))
    parseFunctionPadMin(arg);

  // Handle /coffsecttopdbstrm, /didatownsection, /icfsection,
  // /includecoffsection and /nofunctionpadsection
  for (auto *arg :
       args.filtered(OPT_coffsecttopdbstrm, OPT_didatownsection, OPT_icfsection,
                     OPT_includecoffsection, OPT_nofunctionpadsection))
    parseSectionOption(arg);

  // MS link.exe compatibility, at least 6 bytes of function padding is
  // required if hotpatchable
  if (config->hotpatchCompat && config->functionPadMin < 6)
    Err(ctx)
        << "/hotpatchcompatible: requires at least 6 bytes of /functionpadmin";

  // Handle /dependentloadflag
  for (auto *arg :
       args.filtered(OPT_dependentloadflag, OPT_dependentloadflag_opt))
    parseDependentLoadFlags(arg);

  for (auto *arg : args.filtered(OPT_arm64xsameaddress)) {
    if (ctx.hybridSymtab)
      parseSameAddress(arg->getValue());
    else
      Warn(ctx) << arg->getSpelling() << " is allowed only on EC targets";
  }

  if (tar) {
    llvm::TimeTraceScope timeScope("Reproducer: response file");
    tar->append(
        "response.txt",
        createResponseFile(args, ArrayRef<StringRef>(searchPaths).slice(1)));
  }

  // Handle /largeaddressaware
  config->largeAddressAware = args.hasFlag(
      OPT_largeaddressaware, OPT_largeaddressaware_no, config->is64());

  // Handle /highentropyva
  config->highEntropyVA =
      config->is64() &&
      args.hasFlag(OPT_highentropyva, OPT_highentropyva_no, true);

  // Handle /nodbgdirmerge
  config->mergeDebugDirectory = !args.hasArg(OPT_nodbgdirmerge);

  if (!config->dynamicBase &&
      (config->machine == ARMNT || isAnyArm64(config->machine)))
    Err(ctx) << "/dynamicbase:no is not compatible with "
             << machineToStr(config->machine);

  // Handle /export
  {
    llvm::TimeTraceScope timeScope("Parse /export");
    for (auto *arg : args.filtered(OPT_export)) {
      Export e = parseExport(arg->getValue());
      if (config->machine == I386) {
        if (!isDecorated(e.name))
          e.name = saver().save("_" + e.name);
        if (!e.extName.empty() && !isDecorated(e.extName))
          e.extName = saver().save("_" + e.extName);
      }
      ctx.symtab.exports.push_back(e);
    }
  }

  // Handle /def
  if (auto *arg = args.getLastArg(OPT_deffile)) {
    // parseModuleDefs mutates Config object.
    ctx.symtab.parseModuleDefs(arg->getValue());
    if (ctx.config.machine == ARM64X) {
      // MSVC ignores the /defArm64Native argument on non-ARM64X targets.
      // It is also ignored if the /def option is not specified.
      if (auto *arg = args.getLastArg(OPT_defarm64native))
        ctx.hybridSymtab->parseModuleDefs(arg->getValue());
    }
  }

  // Handle generation of import library from a def file.
  if (!args.hasArg(OPT_INPUT, OPT_wholearchive_file)) {
    ctx.forEachSymtab([](SymbolTable &symtab) { symtab.fixupExports(); });
    if (!config->noimplib)
      createImportLibrary(/*asLib=*/true);
    return;
  }

  // Windows specific -- if no /subsystem is given, we need to infer
  // that from entry point name.  Must happen before /entry handling,
  // and after the early return when just writing an import library.
  if (config->subsystem == IMAGE_SUBSYSTEM_UNKNOWN) {
    llvm::TimeTraceScope timeScope("Infer subsystem");
    config->subsystem = ctx.symtab.inferSubsystem();
    if (config->subsystem == IMAGE_SUBSYSTEM_UNKNOWN)
      Fatal(ctx) << "subsystem must be defined";
  }

  // Handle /entry and /dll
  ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
    llvm::TimeTraceScope timeScope("Entry point");
    if (auto *arg = args.getLastArg(OPT_entry)) {
      if (!arg->getValue()[0])
        Fatal(ctx) << "missing entry point symbol name";
      symtab.entry = symtab.addGCRoot(symtab.mangle(arg->getValue()), true);
    } else if (!symtab.entry && !config->noEntry) {
      if (args.hasArg(OPT_dll)) {
        StringRef s = DllDefaultEntryPoint(config->machine, config->mingw);
        // A typed DLL starts at an entry of its own, or has none where its
        // link defines none.
        Symbol *sym = symtab.find(s);
        auto *lazy = dyn_cast_or_null<LazyArchive>(sym);
        if (ctx.typedImage &&
            (lazy ? identify_magic(lazy->getMemberBuffer().getBuffer()) ==
                        file_magic::coff_import_library
                  : !isa_and_nonnull<DefinedRegular, LazyObject>(sym)))
          config->noEntry = true;
        else
          symtab.entry = symtab.addGCRoot(s, true);
      } else if (config->driverWdm) {
        // /driver:wdm implies /entry:_NtProcessStartup
        symtab.entry =
            symtab.addGCRoot(symtab.mangle("_NtProcessStartup"), true);
      } else {
        // Windows specific -- If entry point name is not given, we need to
        // infer that from user-defined entry name.
        StringRef s = symtab.findDefaultEntry();
        if (s.empty())
          Fatal(ctx) << "entry point must be defined";
        symtab.entry = symtab.addGCRoot(s, true);
        Log(ctx) << "Entry name inferred: " << s;
      }
    }
  });

  // Handle /delayload
  {
    llvm::TimeTraceScope timeScope("Delay load");
    if (!config->delayLoads.empty()) {
      ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
        if (symtab.machine == I386) {
          symtab.delayLoadHelper = symtab.addGCRoot("___delayLoadHelper2@8");
        } else {
          symtab.delayLoadHelper = symtab.addGCRoot("__delayLoadHelper2", true);
        }
      });
      // The runtime binds the words that hold a delay-loaded DLL's own
      // address of a function; a library that offers it is asked for it. Code
      // that observes that address first calls the runtime's routine, through
      // an x86-64 image's own stub that hands it the DLL's list.
      if (config->machine == AMD64 || config->machine == ARM64)
        ctx.symtab.delayResolve =
            ctx.symtab.addUndefined("__llvm_delay_ensure");
    }
    for (auto *arg : args.filtered(OPT_delay)) {
      StringRef s = arg->getValue();
      if (s.equals_insensitive("unload"))
        config->delayUnload = true;
      else if (s.consume_front_insensitive("nocanonical:") && !s.empty())
        config->delayNoCanonical.insert(s.lower());
      else if (!s.equals_insensitive("nobind"))
        Err(ctx) << "/delay: invalid argument: " << arg->getValue();
    }
    config->noOptDidat = args.hasArg(OPT_nooptdidat);
  }

  // Set default image name if neither /out or /def set it.
  if (config->outputFile.empty()) {
    config->outputFile = getOutputPath(
        (*args.filtered(OPT_INPUT, OPT_wholearchive_file).begin())->getValue(),
        config->dll, config->driver);
  }

  // Fail early if an output file is not writable.
  if (auto e = tryCreateFile(config->outputFile)) {
    Err(ctx) << "cannot open output file " << config->outputFile << ": "
             << e.message();
    return;
  }

  config->lldmapFile = getMapFile(args, OPT_lldmap, OPT_lldmap_file);
  config->mapFile = getMapFile(args, OPT_map, OPT_map_file);

  if (config->mapFile != "" && args.hasArg(OPT_map_info)) {
    for (auto *arg : args.filtered(OPT_map_info)) {
      std::string s = StringRef(arg->getValue()).lower();
      if (s == "exports")
        config->mapInfo = true;
      else
        Err(ctx) << "unknown option: /mapinfo:" << s;
    }
  }

  if (config->lldmapFile != "" && config->lldmapFile == config->mapFile) {
    Warn(ctx) << "/lldmap and /map have the same output file '"
              << config->mapFile << "'.\n>>> ignoring /lldmap";
    config->lldmapFile.clear();
  }

  // If should create PDB, use the hash of PDB content for build id. Otherwise,
  // generate using the hash of executable content.
  if (args.hasFlag(OPT_build_id, OPT_build_id_no, false))
    config->buildIDHash = BuildIDHash::Binary;

  if (shouldCreatePDB) {
    // Put the PDB next to the image if no /pdb flag was passed.
    if (config->pdbPath.empty()) {
      config->pdbPath = config->outputFile;
      sys::path::replace_extension(config->pdbPath, ".pdb");
    }

    // The embedded PDB path should be the absolute path to the PDB if no
    // /pdbaltpath flag was passed.
    if (config->pdbAltPath.empty()) {
      config->pdbAltPath = config->pdbPath;

      // It's important to make the path absolute and remove dots.  This path
      // will eventually be written into the PE header, and certain Microsoft
      // tools won't work correctly if these assumptions are not held.
      sys::fs::make_absolute(config->pdbAltPath);
      sys::path::remove_dots(config->pdbAltPath);
    } else {
      // Don't do this earlier, so that ctx.OutputFile is ready.
      parsePDBAltPath();
    }
    config->buildIDHash = BuildIDHash::PDB;
  }

  // Set default image base if /base is not given.
  if (config->imageBase == uint64_t(-1))
    config->imageBase = getDefaultImageBase();

  ctx.forEachSymtab([&](SymbolTable &symtab) {
    symtab.addSynthetic(symtab.mangle("__ImageBase"), nullptr);
    // An object names this where it holds a record whose meaning a linker
    // may not ignore, so that one which does not know the records fails.
    symtab.addAbsolute("__llvm_link_records_v1", 0);
    if (symtab.machine == I386) {
      symtab.addAbsolute("___safe_se_handler_table", 0);
      symtab.addAbsolute("___safe_se_handler_count", 0);
    }

    symtab.addAbsolute(symtab.mangle("__guard_fids_count"), 0);
    symtab.addAbsolute(symtab.mangle("__guard_fids_table"), 0);
    symtab.addAbsolute(symtab.mangle("__guard_flags"), 0);
    symtab.addAbsolute(symtab.mangle("__guard_iat_count"), 0);
    symtab.addAbsolute(symtab.mangle("__guard_iat_table"), 0);
    symtab.addAbsolute(symtab.mangle("__guard_longjmp_count"), 0);
    symtab.addAbsolute(symtab.mangle("__guard_longjmp_table"), 0);
    // Needed for MSVC 2017 15.5 CRT.
    symtab.addAbsolute(symtab.mangle("__enclave_config"), 0);
    // Needed for MSVC 2019 16.8 CRT.
    symtab.addAbsolute(symtab.mangle("__guard_eh_cont_count"), 0);
    symtab.addAbsolute(symtab.mangle("__guard_eh_cont_table"), 0);

    if (symtab.isEC()) {
      symtab.addAbsolute("__arm64x_extra_rfe_table", 0);
      symtab.addAbsolute("__arm64x_extra_rfe_table_size", 0);
      symtab.addAbsolute("__arm64x_redirection_metadata", 0);
      symtab.addAbsolute("__arm64x_redirection_metadata_count", 0);
      symtab.addAbsolute("__hybrid_auxiliary_delayload_iat_copy", 0);
      symtab.addAbsolute("__hybrid_auxiliary_delayload_iat", 0);
      symtab.addAbsolute("__hybrid_auxiliary_iat", 0);
      symtab.addAbsolute("__hybrid_auxiliary_iat_copy", 0);
      symtab.addAbsolute("__hybrid_code_map", 0);
      symtab.addAbsolute("__hybrid_code_map_count", 0);
      symtab.addAbsolute("__hybrid_image_info_bitfield", 0);
      symtab.addAbsolute("__x64_code_ranges_to_entry_points", 0);
      symtab.addAbsolute("__x64_code_ranges_to_entry_points_count", 0);
      symtab.addSynthetic("__guard_check_icall_a64n_fptr", nullptr);
      symtab.addSynthetic("__arm64x_native_entrypoint", nullptr);
    }

    if (config->pseudoRelocs) {
      symtab.addAbsolute(symtab.mangle("__RUNTIME_PSEUDO_RELOC_LIST__"), 0);
      symtab.addAbsolute(symtab.mangle("__RUNTIME_PSEUDO_RELOC_LIST_END__"), 0);
    }
    if (config->mingw) {
      symtab.addAbsolute(symtab.mangle("__CTOR_LIST__"), 0);
      symtab.addAbsolute(symtab.mangle("__DTOR_LIST__"), 0);
      symtab.addAbsolute("__data_start__", 0);
      symtab.addAbsolute("__data_end__", 0);
      symtab.addAbsolute("__bss_start__", 0);
      symtab.addAbsolute("__bss_end__", 0);
    }
    if (config->debug || config->buildIDHash != BuildIDHash::None)
      if (symtab.findUnderscore("__buildid"))
        symtab.addUndefined(symtab.mangle("__buildid"));
  });

  // This code may add new undefined symbols to the link, which may enqueue more
  // symbol resolution tasks, so we need to continue executing tasks until we
  // converge.
  {
    llvm::TimeTraceScope timeScope("Add unresolved symbols");
    bool more;
    do {
      ctx.forEachSymtab([&](SymbolTable &symtab) {
        // Windows specific -- if entry point is not found,
        // search for its mangled names.
        if (symtab.entry)
          symtab.mangleMaybe(symtab.entry);

        // An export of a thread-local of the loader's template, under
        // link.exe's /experimental:tlsDllInterface, is of its offset in the
        // template, __tls_offset_X, with the index and the function that
        // reads it, which an importer's access reads.
        for (size_t i = 0, n = symtab.exports.size(); i != n; ++i) {
          if (!symtab.exports[i].threadData)
            continue;
          Export &e = symtab.exports[i];
          e.threadData = false;
          auto *offset =
              make<Blob>(ctx, ".rdata",
                         IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
                         SmallVector<uint8_t, 4>(4), 4);
          Symbol *x = symtab.addGCRoot(e.name);
          offset->fixups.push_back(
              {0,
               uint16_t(config->machine == ARM64 ? IMAGE_REL_ARM64_SECREL
                                                 : IMAGE_REL_AMD64_SECREL),
               x});
          ctx.blobs.push_back(offset);
          e.name = saver().save("__tls_offset_" + e.name);
          e.data = true;
          symtab.addSynthetic(e.name, offset);
          Export index, get;
          index.source = get.source = e.source;
          symtab.threadData.push_back(x);
          if (symtab.threadData.size() != 1)
            continue;
          index.name = "_tls_index";
          index.data = true;
          get.name = "__safe_get_tls_index";
          get.exportAs = "__tls_safe_get_tls_index";
          symtab.exports.push_back(index);
          symtab.exports.push_back(get);
        }

        // Windows specific -- Make sure we resolve all dllexported symbols.
        for (Export &e : symtab.exports) {
          if (!e.forwardTo.empty())
            continue;
          e.sym = symtab.addGCRoot(e.name, !e.data);
          e.sym->isExported = true;
          if (e.source != ExportSource::Directives)
            e.symbolName = symtab.mangleMaybe(e.sym);
        }
        symtab.addNamedExports();

        symtab.resolveAlternateNames();
      });

      ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
        // If any inputs are bitcode files, the LTO code generator may create
        // references to library functions that are not explicit in the bitcode
        // file's symbol table. If any of those library functions are defined in
        // a bitcode file in an archive member, we need to arrange to use LTO to
        // compile those archive members by adding them to the link beforehand.
        if (!symtab.bitcodeFileInstances.empty()) {
          llvm::Triple TT(
              symtab.bitcodeFileInstances.front()->obj->getTargetTriple());
          for (auto *s : lto::LTO::getRuntimeLibcallSymbols(TT))
            symtab.addLibcall(s);
        }

        // Windows specific -- if __load_config_used can be resolved, resolve
        // it.
        if (symtab.findUnderscore("_load_config_used"))
          symtab.addGCRoot(symtab.mangle("_load_config_used"));

        // A typed image may hold words that only it can compute, which the
        // runtime's entry writes from a list the link gives it before it
        // runs the entry the image was linked with; a library that offers
        // that entry is asked for it.
        if (ctx.typedImage && !symtab.fill &&
            (config->machine == AMD64 || config->machine == ARM64)) {
          symtab.fill = symtab.addUndefined(config->dll ? "__llvm_fill_dll"
                                                        : "__llvm_fill_exe");
          symtab.addSynthetic("__llvm_fill_list", nullptr);
          symtab.addSynthetic("__llvm_fill_target", nullptr);
        }

        if (args.hasArg(OPT_include_optional)) {
          // Handle /includeoptional
          for (auto *arg : args.filtered(OPT_include_optional))
            if (isa_and_nonnull<LazyArchive>(symtab.find(arg->getValue())))
              symtab.addGCRoot(arg->getValue());
        }
      });
      more = run();
      // Once the ordinary loads have settled, so that an import library
      // offering __imp_X keeps precedence, a typed object loads the partners
      // of its references to X and __imp_X.
      if (!more && ctx.typedImage)
        ctx.forEachSymtab(
            [&](SymbolTable &symtab) { more |= symtab.loadMinGWSymbols(); });
    } while (more);
  }

  // Handle /includeglob
  for (StringRef pat : args::getStrings(args, OPT_incl_glob))
    ctx.forEachActiveSymtab(
        [&](SymbolTable &symtab) { symtab.addUndefinedGlob(pat); });

  // Create wrapped symbols for -wrap option.
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    // Load more object files that might be needed for wrapped symbols. They
    // may refer to a symbol whose wrap waits for a reference.
    while (addWrappedSymbols(symtab, args))
      while (run())
        ;
  });

  if (config->autoImport || config->stdcallFixup) {
    // MinGW specific.
    // Load any further object files that might be needed for doing automatic
    // imports, and do stdcall fixups.
    //
    // For cases with no automatically imported symbols, this iterates once
    // over the symbol table and doesn't do anything.
    //
    // For the normal case with a few automatically imported symbols, this
    // should only need to be run once, since each new object file imported
    // is an import library and wouldn't add any new undefined references,
    // but there's nothing stopping the __imp_ symbols from coming from a
    // normal object file as well (although that won't be used for the
    // actual autoimport later on). If this pass adds new undefined references,
    // we won't iterate further to resolve them.
    //
    // If stdcall fixups only are needed for loading import entries from
    // a DLL without import library, this also just needs running once.
    // If it ends up pulling in more object files from static libraries,
    // (and maybe doing more stdcall fixups along the way), this would need
    // to loop these two calls.
    ctx.forEachSymtab([](SymbolTable &symtab) { symtab.loadMinGWSymbols(); });
    run();
  }

  // At this point, we should not have any symbols that cannot be resolved.
  // If we are going to do codegen for link-time optimization, check for
  // unresolvable symbols first, so we don't spend time generating code that
  // will fail to link anyway. What a DLL may import from the executable that
  // loads it is not unresolvable.
  if (!config->forceUnresolved &&
      !(config->unresolvedHostImports && config->dll))
    ctx.forEachSymtab([](SymbolTable &symtab) {
      if (!symtab.bitcodeFileInstances.empty())
        symtab.reportUnresolvable();
    });
  if (errorCount())
    return;

  ctx.forEachSymtab([](SymbolTable &symtab) {
    symtab.hadExplicitExports = !symtab.exports.empty();
  });
  // LTO is told what the image exports and which definitions are final in
  // it, which follows from who provides each name.
  bool lto =
      !ctx.symtab.bitcodeFileInstances.empty() ||
      (ctx.hybridSymtab && !ctx.hybridSymtab->bitcodeFileInstances.empty());
  if (config->mingw || (lto && ctx.typedImage))
    exportSymbols(args);
  if (lto)
    bindNames(ctx);

  // Do LTO by compiling bitcode input files to a set of native COFF files then
  // link those files (unless -thinlto-index-only was given, in which case we
  // resolve symbols and write indices, but don't generate native code or link).
  ltoCompilationDone = true;
  // Whole program visibility is safe where each vtable defined outside the
  // bitcode, by a native object or another image, has a type info, as on ELF.
  if (config->ltoValidateAllVtablesHaveTypeInfos) {
    VtableTypeInfoCheck typeInfos;
    for (ObjFile *f : ctx.objFileInstances)
      for (SymbolRef s : f->getCOFFObj()->symbols())
        if (COFFSymbolRef sym = f->getCOFFObj()->getCOFFSymbol(s);
            sym.isExternal() && !sym.isUndefined())
          typeInfos.addSymbol(check(f->getCOFFObj()->getSymbolName(sym)));
    for (ImportFile *f : ctx.importFileInstances)
      if (f->impSym)
        typeInfos.addSymbol(f->impSym->getName().drop_front(strlen("__imp_")));
    config->ltoAllVtablesHaveTypeInfos =
        typeInfos.run(ctx, args::getStrings(args, OPT_lto_known_safe_vtables));
  }
  size_t numObjFiles = ctx.objFileInstances.size();
  ctx.forEachSymtab([](SymbolTable &symtab) { symtab.compileBitcodeFiles(); });
  // The directives of LTO's objects repeat the bitcode's, which were read,
  // but for the functions that code generation suppresses as call targets
  // and the thread-local model that it states; nothing else in them is read.
  for (ObjFile *file : ArrayRef(ctx.objFileInstances).drop_front(numObjFiles)) {
    SmallVector<const char *, 16> tokens;
    cl::TokenizeWindowsCommandLine(file->getDirectives(), saver(), tokens);
    unsigned missingIndex, missingCount;
    opt::InputArgList d =
        ctx.optTable.ParseArgs(tokens, missingIndex, missingCount);
    for (auto *arg : d.filtered(OPT_guardsym))
      if (llvm::none_of(guardSyms, [&](const auto &g) {
            return g.first == arg->getValue();
          }))
        guardSyms.push_back({arg->getValue(), file});
    for (auto *arg : d.filtered(OPT_failifmismatch))
      checkFailIfMismatch(arg->getValue(), file);
  }
  for (auto *arg : args.filtered(OPT_guardsym))
    addGuardSym(arg->getValue(), nullptr);

  ctx.forEachSymtab([&](SymbolTable &symtab) {
    if (Defined *d =
            dyn_cast_or_null<Defined>(symtab.findUnderscore("_tls_used")))
      config->gcroot.push_back(d);
  });

  // If -thinlto-index-only is given, we should create only "index
  // files" and not object files. Index file creation is already done
  // in addCombinedLTOObject, so we are done if that's the case.
  // Likewise, don't emit object files for other /lldemit options.
  if (config->emit != EmitKind::Obj || config->thinLTOIndexOnly)
    return;

  // If we generated native object files from bitcode files, this resolves
  // references to the symbols we use from them. A library call that LTO made
  // may ask for a partner, whose member may ask for another, or export what
  // it defines.
  bool more;
  do {
    run();
    more = false;
    for (Export &e : ctx.symtab.exports)
      if (!e.sym && e.forwardTo.empty()) {
        e.sym = ctx.symtab.addGCRoot(e.name, !e.data);
        e.sym->isExported = more = true;
      }
    if (!more && ctx.typedImage)
      ctx.forEachSymtab(
          [&](SymbolTable &symtab) { more |= symtab.loadMinGWSymbols(); });
  } while (more);

  // A definition that replaced an import's thunk, in whatever order the two
  // were loaded, takes the import's pointer too.
  for (ImportFile *file : ctx.importFileInstances)
    if (file->yieldsToDefinition(file->impSym)) {
      replaceSymbol<Undefined>(file->impSym, file->impSym->getName());
      file->impSym = nullptr;
      file->live = file->referenced = false;
    }

  // Apply symbol renames for -wrap.
  ctx.forEachSymtab([](SymbolTable &symtab) {
    if (!symtab.wrapped.empty())
      wrapSymbols(symtab);
  });

  if (isArm64EC(config->machine))
    createECExportThunks();

  // Define the section bounds that GNU linkers define.
  if (config->mingw || ctx.typedImage)
    ctx.forEachSymtab(
        [](SymbolTable &symtab) { symtab.addStartStopSymbols(); });

  makeNamedDelayGates(ctx);

  // The code range of an image with typed objects is the link's, which the
  // writer defines once it knows what the image holds.
  if (ctx.typedImage)
    for (StringRef bound : {TypeName::CodeStart, TypeName::CodeEnd})
      ctx.typeNames.push_back({ctx.symtab.addAbsolute(bound, 0), TypeName()});

  // Resolve remaining undefined symbols and warn about imported locals.
  std::vector<Undefined *> aliases;
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    symtab.resolveRemainingUndefines(aliases);
    // An image's entry is its own code, never another image's by import.
    if (ctx.typedImage &&
        isa_and_nonnull<DefinedImportThunk, DefinedImportData>(symtab.entry))
      Err(ctx) << "entry point " << symtab.entry->getName()
               << " is an import; an image's entry is its own";
  });

  // Bind each SECTION-class symbol to the first section of its name in an
  // object of its object's name, as the members of an import library are.
  if (!ctx.sectionSymbols.empty()) {
    DenseMap<std::pair<StringRef, StringRef>, SectionChunk *> sections;
    for (ObjFile *file : ctx.objFileInstances)
      for (Chunk *c : file->getChunks())
        if (auto *sc = dyn_cast<SectionChunk>(c))
          sections.try_emplace({file->getName(), sc->getSectionName()}, sc);
    for (DefinedRegular *d : ctx.sectionSymbols) {
      if (SectionChunk *sc =
              sections.lookup({d->getFile()->getName(), d->getName()}))
        d->data = &sc->repl;
      else
        Err(ctx) << d->getFile() << ": no object named like it defines section "
                 << d->getName();
    }
  }

  if (errorCount())
    return;

  if (ctx.hybridSymtab) {
    // On ARM64X, merge tls chunks, there may be only one true _tls_start and
    // _tls_end chunk.
    auto maybeReplaceWithNative = [&](StringRef name) {
      auto nativeSym = dyn_cast_or_null<DefinedRegular>(
          ctx.hybridSymtab->findUnderscore(name));
      if (!nativeSym)
        return;
      if (auto ecSym =
              dyn_cast_or_null<DefinedRegular>(ctx.symtab.findUnderscore(name)))
        nativeSym->getChunk()->replace(ecSym->getChunk());
    };
    maybeReplaceWithNative("_tls_start");
    maybeReplaceWithNative("_tls_end");
  }

  ctx.forEachActiveSymtab([](SymbolTable &symtab) {
    symtab.initializeECThunks();
    symtab.initializeLoadConfig();
  });

  // Every name is resolved: who provides each, on which what a reference
  // keeps alive and what its site becomes both rest. An export of a name
  // that another DLL provides then forwards to it.
  if (ctx.typedImage)
    exportSymbols(args);
  for (auto [name, file] : guardSyms)
    addGuardSym(name, file);
  bindNames(ctx);
  bindDefaults(ctx);
  bindChosenBodies(ctx);
  bindCellCopies(ctx);
  ctx.forEachActiveSymtab(
      [](SymbolTable &symtab) { symtab.forwardImportedExports(); });

  // The relocation scan decides the link's sites where a typed object states
  // them or Windows selects a body, and on AArch64 where the link reads its
  // own pointers or compilers' cells, whose loads every producer writes alike.
  ctx.scanDecides =
      !ctx.hybridSymtab && !isArm64EC(config->machine) &&
      (ctx.typedImage || !ctx.selections.empty() ||
       (config->machine == ARM64 &&
        (ctx.pointerCells || !ctx.symtab.localImportChunks.empty())));

  // Identify unreferenced COMDAT sections.
  if (config->doGC) {
    if (config->mingw) {
      // markLive doesn't traverse .eh_frame, but the personality function is
      // only reached that way. The proper solution would be to parse and
      // traverse the .eh_frame section, like the ELF linker does.
      // For now, just manually try to retain the known possible personality
      // functions. This doesn't bring in more object files, but only marks
      // functions that already have been included to be retained.
      ctx.forEachSymtab([&](SymbolTable &symtab) {
        for (const char *n : {"__gxx_personality_v0", "__gcc_personality_v0",
                              "rust_eh_personality"}) {
          Defined *d = dyn_cast_or_null<Defined>(symtab.findUnderscore(n));
          if (d && !d->isGCRoot) {
            d->isGCRoot = true;
            config->gcroot.push_back(d);
          }
        }
      });
    }

    markLive(ctx);
  }
  // The form of the image's thread-locals follows from what is live, as
  // does what the image keeps of the entities that images share, and the
  // image's import library states both.
  placeThreadLocals(ctx);
  makeThreadLocalRecords(ctx);
  showEntities(ctx);
  joinEntities(ctx);

  ctx.symtab.initializeSameAddressThunks();
  for (auto alias : aliases) {
    // A name that a loaded image provides was bound to it, and is no weak
    // alias any more.
    if (alias->kind() != Symbol::UndefinedKind)
      continue;
    Defined *d = alias->getDefinedWeakAlias();
    if (!alias->resolveWeakAlias() || !alias->split)
      continue;
    // A copy of a default whose needs part ways stands for the default to
    // each of them.
    SymbolTable &symtab =
        ctx.hybridSymtab && ctx.hybridSymtab->find(alias->getName()) == alias
            ? *ctx.hybridSymtab
            : ctx.symtab;
    llvm::fill(symtab.symAux[alias].to, d);
  }

  if (config->mingw) {
    // Make sure the crtend.o object is the last object file. This object
    // file can contain terminating section chunks that need to be placed
    // last. GNU ld processes files and static libraries explicitly in the
    // order provided on the command line, while lld will pull in needed
    // files from static libraries only after the last object file on the
    // command line.
    for (auto i = ctx.objFileInstances.begin(), e = ctx.objFileInstances.end();
         i != e; i++) {
      ObjFile *file = *i;
      if (isCrtend(file->getName())) {
        ctx.objFileInstances.erase(i);
        ctx.objFileInstances.push_back(file);
        break;
      }
    }
  }

  // Windows specific -- when we are creating a .dll file, we also
  // need to create a .lib file. In MinGW mode, we only do that when the
  // -implib option is given explicitly, for compatibility with GNU ld.
  bool hasExports =
      config->dll || !ctx.symtab.exports.empty() ||
      (ctx.config.machine == ARM64X && !ctx.hybridSymtab->exports.empty());
  if (hasExports) {
    llvm::TimeTraceScope timeScope("Create .lib exports");
    // A global name of a script that no export has names no definition,
    // which is reported.
    ctx.forEachActiveSymtab([&](SymbolTable &symtab) {
      for (const Export &e : symtab.exports) {
        // A definition of f@V is what a node V says of f.
        auto [name, version] = e.name.split('@');
        if (ScriptName *n = findScriptName(name);
            n && (version.empty() ||
                  versionDefinitions[n->id].name == version.ltrim('@')))
          n->exported = true;
      }
    });
    for (const VersionDefinition &v : versionDefinitions)
      for (const SymbolVersion &pat : v.nonLocalPatterns)
        if (!pat.hasWildcard)
          if (const ScriptName &n =
                  scriptNames[pat.isExternCpp][CachedHashStringRef(pat.name)];
              n.id == v.id && !n.exported)
            Warn(ctx) << "version script assignment of '" << v.name
                      << "' to symbol '" << pat.name
                      << "' failed: symbol not exported";

    // A DLL with typed objects exports the bounds of its code range, which
    // the KCFI thunks of an image that imports it test. They import under
    // names of the DLL's own, <bound>$<dll>, which an importer binds beside
    // those of other DLLs.
    if (config->dll && ctx.typedImage)
      for (StringRef bound : {TypeName::CodeStart, TypeName::CodeEnd}) {
        Export e;
        e.sym = ctx.symtab.find(bound);
        e.name = saver().save(bound + "$" + getImportName(/*asLib=*/false));
        e.exportAs = bound;
        e.data = true;
        ctx.symtab.exports.push_back(e);
      }
    ctx.forEachActiveSymtab([](SymbolTable &symtab) { symtab.fixupExports(); });
    ctx.forEachActiveSymtab(
        [](SymbolTable &symtab) { symtab.assignExportOrdinals(); });
  }

  // Handle /output-def (MinGW specific).
  if (auto *arg = args.getLastArg(OPT_output_def))
    writeDefFile(ctx, arg->getValue(), ctx.symtab.exports);

  // Set extra alignment for .comm symbols
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    for (auto pair : symtab.alignComm) {
      StringRef name = pair.first;
      uint32_t alignment = pair.second;

      Symbol *sym = symtab.find(name);
      if (!sym) {
        Warn(ctx) << "/aligncomm symbol " << name << " not found";
        continue;
      }

      // If the symbol isn't common, it must have been replaced with a regular
      // symbol, which will carry its own alignment.
      auto *dc = dyn_cast<DefinedCommon>(sym);
      if (!dc)
        continue;

      CommonChunk *c = dc->getChunk();
      c->setAlignment(std::max(c->getAlignment(), alignment));
    }
  });

  // An executable that holds an object for Windows Itanium or NT-POSIX embeds
  // its manifest, so that neither .local redirection nor a loose manifest
  // changes what the loader binds, and a .res manifest merges into it.
  bool embeds = ctx.typedImage && !config->dll;
  if (embeds && config->manifest == Configuration::No)
    Err(ctx) << "/manifest:no: an executable that holds an object for Windows "
                "Itanium or NT-POSIX embeds its manifest; remove /manifest:no";
  if (embeds && config->manifest == Configuration::Default)
    config->manifest = Configuration::Embed;
  if (!config->manifestInput.empty() &&
      config->manifest != Configuration::Embed)
    Fatal(ctx) << "/manifestinput: requires /manifest:embed";

  // Windows specific -- Create an embedded or side-by-side manifest.
  // /manifestdependency: enables /manifest unless an explicit /manifest:no is
  // also passed.
  if (config->manifest == Configuration::Embed)
    addBuffer(createManifestRes(), InputOpt::None, false);
  else if (config->manifest == Configuration::SideBySide ||
           (config->manifest == Configuration::Default &&
            !config->manifestDependencies.empty()))
    createSideBySideManifest();

  // Handle /order. We want to do this at this moment because we
  // need a complete list of comdat sections to warn on nonexistent
  // functions.
  if (auto *arg = args.getLastArg(OPT_order)) {
    if (args.hasArg(OPT_call_graph_ordering_file))
      Err(ctx) << "/order and /call-graph-order-file may not be used together";
    parseOrderFile(arg->getValue());
  }

  // Handle /call-graph-ordering-file and /call-graph-profile-sort, ELF's
  // cdsort by default in an image of typed objects and else hfsort, and no
  // sort under /order.
  StringRef sort = args.getLastArgValue(OPT_call_graph_profile_sort,
                                        ctx.typedImage ? "cdsort" : "hfsort");
  config->callGraphProfileSort = sort == "cdsort"   ? CGProfileSortKind::Cdsort
                                 : sort == "hfsort" ? CGProfileSortKind::Hfsort
                                                    : CGProfileSortKind::None;
  if (sort != "cdsort" && sort != "hfsort" && sort != "none" && sort != "no")
    Err(ctx) << "unknown /call-graph-profile-sort: value: " << sort;
  if (args.hasArg(OPT_order))
    config->callGraphProfileSort = CGProfileSortKind::None;
  if (config->callGraphProfileSort != CGProfileSortKind::None) {
    llvm::TimeTraceScope timeScope("Call graph");
    if (auto *arg = args.getLastArg(OPT_call_graph_ordering_file))
      parseCallGraphFile(arg->getValue());
    else
      readCallGraphsFromObjectFiles(ctx);
  }

  // Handle /print-symbol-order.
  if (auto *arg = args.getLastArg(OPT_print_symbol_order))
    config->printSymbolOrder = arg->getValue();

  // Needs to happen after the last call to addFile().
  convertResources();

  // Identify identical COMDAT sections to merge them. A function whose
  // address nothing takes may also lose the jump that is all of it, so an
  // image with a typed object finds those functions whether it folds or not.
  if (config->doICF != ICFLevel::None || ctx.typedImage)
    findKeepUniqueSections(ctx);
  if (config->doICF != ICFLevel::None)
    doICF(ctx);

  // Decide what each relocation's site does, and make what the image must
  // hold for the sites that reach a symbol through a cell or a stub.
  if (scanRelocations(ctx))
    provide(ctx);
  nameImages(ctx);
  if (errCount(ctx))
    return;

  // Write the result, and then the import library, whose records state what
  // the layout decided.
  writeResult(ctx);
  if (hasExports && !config->noimplib &&
      (!config->mingw || !config->implib.empty()))
    createImportLibrary(/*asLib=*/false);
  // LTO cleanup may create time trace events. Wait for it to complete before
  // writing the time trace data.
  ctx.forEachSymtab([](SymbolTable &symtab) { symtab.waitForLTOCleanup(); });

  // Stop early so we can print the results.
  rootTimer.stop();
  if (config->showTiming)
    ctx.rootTimer.print();

  // Clean up /linkreprofullpathrsp file
  reproFile.reset();

  if (config->timeTraceEnabled) {
    // Manually stop the topmost "COFF link" scope, since we're shutting down.
    timeTraceProfilerEnd();

    checkError(timeTraceProfilerWrite(
        args.getLastArgValue(OPT_time_trace_eq).str(), config->outputFile));
    timeTraceProfilerCleanup();
  }
}

} // namespace lld::coff
