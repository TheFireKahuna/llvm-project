//===- Chunks.cpp ---------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "Chunks.h"
#include "Binding.h"
#include "COFFLinkerContext.h"
#include "InputFiles.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "Writer.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFRelocField.h"
#include "llvm/Object/COFF.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <iterator>

using namespace llvm;
using namespace llvm::object;
using namespace llvm::support;
using namespace llvm::support::endian;
using namespace llvm::COFF;
using llvm::support::ulittle32_t;

namespace lld::coff {
SectionChunk::SectionChunk(ObjFile *f, const coff_section *h, Kind k)
    : Chunk(k), file(f), header(h), resizable(false), keepDistinct(false),
      repl(this) {
  // Initialize relocs.
  if (file)
    setRelocs(file->getCOFFObj()->getRelocations(header));

  // Initialize sectionName.
  StringRef sectionName;
  if (file) {
    if (Expected<StringRef> e = file->getCOFFObj()->getSectionName(header))
      sectionName = *e;
  }
  sectionNameData = sectionName.data();
  sectionNameSize = sectionName.size();

  setAlignment(header->getAlignment());

  hasData = !(header->Characteristics & IMAGE_SCN_CNT_UNINITIALIZED_DATA);

  // If linker GC is disabled, every chunk starts out alive.  If linker GC is
  // enabled, treat non-comdat sections as roots. Generally optimized object
  // files will be built with -ffunction-sections or /Gy, so most things worth
  // stripping will be in a comdat.
  if (file)
    live = !file->symtab.ctx.config.doGC || !isCOMDAT();
  else
    live = true;
}

MachineTypes SectionChunk::getMachine() const {
  MachineTypes machine = file->getMachineType();
  // On ARM64EC, the IMAGE_SCN_GPREL flag is repurposed to indicate that section
  // code is x86_64. This enables embedding x86_64 code within ARM64EC object
  // files. MSVC uses this for export thunks in .exp files.
  if (isArm64EC(machine) && (header->Characteristics & IMAGE_SCN_GPREL))
    machine = AMD64;
  return machine;
}

// SectionChunk is one of the most frequently allocated classes, so it is
// important to keep it as compact as possible. As of this writing, the number
// below is the size of this class on x64 platforms.
static_assert(sizeof(SectionChunk) <= 88, "SectionChunk grew unexpectedly");

static void or16(uint8_t *p, uint16_t v) { write16le(p, read16le(p) | v); }
static void or32(uint8_t *p, uint32_t v) { write32le(p, read32le(p) | v); }

static void applyMOV(uint8_t *off, uint16_t v) {
  write16le(off, (read16le(off) & 0xfbf0) | ((v & 0x800) >> 1) | ((v >> 12) & 0xf));
  write16le(off + 2, (read16le(off + 2) & 0x8f00) | ((v & 0x700) << 4) | (v & 0xff));
}

static uint16_t readMOV(uint8_t *off, bool movt) {
  uint16_t op1 = read16le(off);
  if ((op1 & 0xfbf0) != (movt ? 0xf2c0 : 0xf240))
    error("unexpected instruction in " + Twine(movt ? "MOVT" : "MOVW") +
          " instruction in MOV32T relocation");
  uint16_t op2 = read16le(off + 2);
  if ((op2 & 0x8000) != 0)
    error("unexpected instruction in " + Twine(movt ? "MOVT" : "MOVW") +
          " instruction in MOV32T relocation");
  return (op2 & 0x00ff) | ((op2 >> 4) & 0x0700) | ((op1 << 1) & 0x0800) |
         ((op1 & 0x000f) << 12);
}

void applyMOV32T(uint8_t *off, uint32_t v) {
  uint16_t immW = readMOV(off, false);    // read MOVW operand
  uint16_t immT = readMOV(off + 4, true); // read MOVT operand
  uint32_t imm = immW | (immT << 16);
  v += imm;                         // add the immediate offset
  applyMOV(off, v);           // set MOVW operand
  applyMOV(off + 4, v >> 16); // set MOVT operand
}

void applyBranch24T(uint8_t *off, int32_t v) {
  if (!isInt<25>(v))
    error("relocation out of range");
  uint32_t s = v < 0 ? 1 : 0;
  uint32_t j1 = ((~v >> 23) & 1) ^ s;
  uint32_t j2 = ((~v >> 22) & 1) ^ s;
  or16(off, (s << 10) | ((v >> 12) & 0x3ff));
  // Clear out the J1 and J2 bits which may be set.
  write16le(off + 2, (read16le(off + 2) & 0xd000) | (j1 << 13) | (j2 << 11) | ((v >> 1) & 0x7ff));
}

// Interpret the existing immediate value as a byte offset to the
// target symbol, then update the instruction with the immediate as
// the page offset from the current instruction to the target.
void applyArm64Addr(uint8_t *off, uint64_t s, uint64_t p, int shift) {
  uint32_t orig = read32le(off);
  int64_t imm =
      SignExtend64<21>(((orig >> 29) & 0x3) | ((orig >> 3) & 0x1FFFFC));
  s += imm;
  imm = (s >> shift) - (p >> shift);
  uint32_t immLo = (imm & 0x3) << 29;
  uint32_t immHi = (imm & 0x1FFFFC) << 3;
  uint64_t mask = (0x3 << 29) | (0x1FFFFC << 3);
  write32le(off, (orig & ~mask) | immLo | immHi);
}

// Update the immediate field in a AARCH64 ldr, str, and add instruction.
// Optionally limit the range of the written immediate by one or more bits
// (rangeLimit).
void applyArm64Imm(uint8_t *off, uint64_t imm, uint32_t rangeLimit) {
  uint32_t orig = read32le(off);
  imm += (orig >> 10) & 0xFFF;
  orig &= ~(0xFFF << 10);
  write32le(off, orig | ((imm & (0xFFF >> rangeLimit)) << 10));
}

void applyArm64Branch26(uint8_t *off, int64_t v) {
  if (!isInt<28>(v))
    error("relocation out of range");
  or32(off, (v & 0x0FFFFFFC) >> 2);
}

bool applyValue(uint16_t machine, uint8_t *loc, uint16_t type, uint64_t s,
                uint64_t p, uint64_t imageBase) {
  const COFF::RelocRow *row = COFF::getRelocRow(machine, type);
  return row &&
         COFF::applyReloc(
             *row, type,
             {loc, COFF::getRelocFieldSize(COFF::getRelocField(*row, type))}, s,
             p, imageBase) == COFF::RelocFit::Fits;
}

static void maybeReportRelocationToDiscarded(const SectionChunk *fromChunk,
                                             Defined *sym,
                                             const coff_relocation &rel,
                                             bool isMinGW) {
  // Don't report these errors when the relocation comes from a debug info
  // section or in mingw mode. MinGW mode object files (built by GCC) can
  // have leftover sections with relocations against discarded comdat
  // sections. Such sections are left as is, with relocations untouched.
  if (fromChunk->isCodeView() || fromChunk->isDWARF() || isMinGW)
    return;

  // Get the name of the symbol. If it's null, it was discarded early, so we
  // have to go back to the object file.
  ObjFile *file = fromChunk->file;
  std::string name;
  if (sym) {
    name = toString(file->symtab.ctx, *sym);
  } else {
    COFFSymbolRef coffSym =
        check(file->getCOFFObj()->getSymbol(rel.SymbolTableIndex));
    name = maybeDemangleSymbol(
        file->symtab.ctx, check(file->getCOFFObj()->getSymbolName(coffSym)));
  }

  std::vector<std::string> symbolLocations =
      getSymbolLocations(file, rel.SymbolTableIndex);

  std::string out;
  llvm::raw_string_ostream os(out);
  os << "relocation against symbol in discarded section: " + name;
  for (const std::string &s : symbolLocations)
    os << s;
  error(out);
}

void SectionChunk::writeTo(uint8_t *buf) const {
  if (!hasData)
    return;
  if (SectionAux *s = getAux(); s && !s->relocs.empty())
    return writeScanned(*this, buf);
  // Copy section contents from source object file to output file.
  ArrayRef<uint8_t> a = getContents().drop_front(leftOut);
  if (!a.empty())
    memcpy(buf + leftOut, a.data(), a.size());

  // Apply relocations.
  size_t inputSize = getSize();
  for (const coff_relocation &rel : getRelocs()) {
    // Check for an invalid relocation offset. This check isn't perfect, because
    // we don't have the relocation size, which is only known after checking the
    // machine and relocation type. As a result, a relocation may overwrite the
    // beginning of the following input section.
    if (rel.VirtualAddress >= inputSize) {
      error("relocation points beyond the end of its parent section");
      continue;
    }

    applyRelocation(buf + rel.VirtualAddress, rel, rel.VirtualAddress, nullptr);
  }
  // A field that holds a distance in code the link resized holds it as
  // that code now lies.
  if (file->typed)
    writeSpans(*this, buf);
}

// Returns the PAIR naming the second operand B of rel, whose value is then
// A - B: a span and its PAIR at the same offset, or an ARM64 page offset
// followed by a PAIR.
const coff_relocation *SectionChunk::getPair(const coff_relocation &rel) const {
  const coff_relocation *next = &rel + 1;
  if (next == relocsData + relocsSize ||
      !COFF::hasRelocFlag(getMachine(), next->Type, COFF::RelocFlag::Pair))
    return nullptr;
  const COFF::RelocRow *row = COFF::getRelocRow(getMachine(), rel.Type);
  if (!row || !row->has(COFF::RelocFlag::Paired))
    return nullptr;
  return row->Expr != COFF::RelocExpr::Span ||
                 rel.VirtualAddress == next->VirtualAddress
             ? next
             : nullptr;
}

int64_t SectionChunk::getAddend(const coff_relocation &rel) const {
  if (SectionAux *s = getAux())
    if (auto spanned = s->spanAddends.find(rel.VirtualAddress);
        spanned != s->spanAddends.end())
      return spanned->second;
  const COFF::RelocRow *row = COFF::getRelocRow(getMachine(), rel.Type);
  if (!row || row->has(COFF::RelocFlag::NoAddend))
    return 0;
  ArrayRef<uint8_t> data = getContents();
  COFF::RelocField field = COFF::getRelocField(*row, rel.Type);
  return field == COFF::RelocField::None ||
                 rel.VirtualAddress + COFF::getRelocFieldSize(field) >
                     data.size()
             ? 0
             : COFF::readRelocField(field, data.drop_front(rel.VirtualAddress));
}

Symbol *SectionChunk::getRelocTarget(const coff_relocation &rel) const {
  if (isOwnEntry(rel) || relocationNamesNoSymbol(getMachine(), rel.Type) ||
      (!file->typed &&
       COFF::hasRelocFlag(getMachine(), rel.Type, COFF::RelocFlag::Pair)))
    return nullptr;
  return file->getSymbol(rel.SymbolTableIndex);
}

// A symbol is discarded if it was discarded early, when it is null, or late,
// when its chunk has no output section, unless it is an absolute or synthetic
// symbol.
static bool isDiscarded(COFFLinkerContext &ctx, Defined *d) {
  Chunk *c = d ? d->getChunk() : nullptr;
  return !d || (!(c && ctx.getOutputSection(c)) && !isa<DefinedAbsolute>(d) &&
                !isa<DefinedSynthetic>(d));
}

// Every type applies by its row. off is the field, at offset in the section
// as written, and r the scan's relocation where the scan kept one, which
// names the target, the PAIR's being the next.
void SectionChunk::applyRelocation(uint8_t *off, const coff_relocation &rel,
                                   uint32_t offset, const Relocation *r) const {
  COFFLinkerContext &ctx = file->symtab.ctx;
  const COFF::RelocRow *row = COFF::getRelocRow(getMachine(), rel.Type);
  // A value that is no site's and that no field of the type states keeps
  // what its object computed, which a section the link resizes does not.
  if (!row || row->has(COFF::RelocFlag::Unsupported) ||
      (row->Field == COFF::RelocField::None &&
       row->Site == COFF::RelocSite::None && row->After && resizable)) {
    Err(ctx) << "unsupported relocation type 0x" << Twine::utohexstr(rel.Type)
             << " in " << file;
    return;
  }
  // A PAIR is applied with the relocation before it, and a type with no field
  // writes nothing: it marks a place or a fact.
  if (row->has(COFF::RelocFlag::Pair)) {
    if (&rel == relocsData || getPair(*(&rel - 1)) != &rel)
      Err(ctx) << file << ": PAIR relocation in " << getSectionName()
               << " follows no relocation it pairs with";
    return;
  }
  // A thread-local base that no scan formed is of an object that states no
  // site, which no form of the image reaches.
  if (row->Field == COFF::RelocField::None) {
    if (!r && rel.Type == IMAGE_REL_LLVM_TLS_BASE)
      Err(ctx) << file << ": IMAGE_REL_LLVM_TLS_BASE relocation in "
               << getSectionName()
               << " of an object that LLVM did not make for Windows Itanium "
                  "or NT-POSIX";
    return;
  }

  auto *sym = dyn_cast_or_null<Defined>(
      r ? r->sym : file->getSymbol(rel.SymbolTableIndex));
  // Data that only describes code, which the scan does not bind, describes the
  // image's own definition of a name whose needs part ways.
  if (!r && sym && sym->split &&
      (header->Characteristics & IMAGE_SCN_MEM_DISCARDABLE))
    if (Defined *own = bind(file->symtab, sym, Need::Value).here)
      sym = own;
  const coff_relocation *pair = getPair(rel);
  auto *b = pair ? dyn_cast_or_null<Defined>(
                       r ? r[1].sym : file->getSymbol(pair->SymbolTableIndex))
                 : nullptr;
  if (isDiscarded(ctx, sym)) {
    maybeReportRelocationToDiscarded(this, sym, rel, ctx.config.mingw);
    return;
  }
  if (pair && isDiscarded(ctx, b)) {
    maybeReportRelocationToDiscarded(this, b, *pair, ctx.config.mingw);
    return;
  }
  uint64_t p = rva + offset;
  StringRef typeName = file->getCOFFObj()->getRelocationTypeName(rel.Type);
  ArrayRef<uint8_t> field = getContents().drop_front(rel.VirtualAddress);

  // A pair's value is A - B. It overwrites a span's field, which must hold it,
  // a LEB128 keeping its assembled length, and is added to an ARM64 page
  // offset's immediate, a byte offset that must stay in the page.
  if (pair) {
    int64_t v = sym->getRVA() - b->getRVA();
    if (row->Expr != COFF::RelocExpr::Span)
      v += COFF::readRelocField(row->Field, field);
    bool aligned;
    if (!COFF::relocFieldFits(row->Field, v, field, aligned) || !aligned)
      Err(ctx) << file << ": " << typeName << " relocation against "
               << toString(ctx, *sym) << " with a PAIR against "
               << toString(ctx, *b)
               << (aligned ? " is out of range" : " is misaligned");
    else
      COFF::writeRelocField(row->Field, {off, field.size()}, v);
    return;
  }
  if (row->Expr == COFF::RelocExpr::Span) {
    Err(ctx) << "unsupported relocation type 0x" << Twine::utohexstr(rel.Type)
             << " in " << file;
    return;
  }

  // ARM64's PC-relative page addresses cannot reach an absolute value, and its
  // immediate forms hold nothing else.
  bool absolute = isa<DefinedAbsolute>(sym);
  bool immediate = row->Field == COFF::RelocField::Movw16 ||
                   row->Field == COFF::RelocField::LogImm;
  if (absolute ? row->Field == COFF::RelocField::Adr21 : immediate) {
    Err(ctx) << file << ": "
             << (absolute ? "PC-relative relocation against absolute symbol "
                          : typeName + " relocation against ")
             << toString(ctx, *sym)
             << (absolute ? "" : ", which is not an absolute symbol");
    return;
  }

  // A field's addend is an offset from its symbol in the object. Where the
  // link resized the symbol's section, the two together reach where that
  // point of the object now lies, as a debug record's start does that names
  // its section's symbol and an offset, less what the field adds to it.
  COFF::RelocField at = COFF::getRelocField(*row, rel.Type);
  uint64_t s =
      getPointRVA(*sym, getAddend(rel)) -
      (row->has(COFF::RelocFlag::NoAddend) ? 0
                                           : COFF::readRelocField(at, field));
  // No ARM64 branch reaches absolute zero from an image, which
  // /force:unresolved resolves an undefined symbol to too. In an object LLVM
  // made for Windows Itanium or NT-POSIX one goes to the next instruction
  // instead, as lld/ELF resolves a branch to an undefined weak symbol for the
  // AArch64 ABI.
  bool zero = isAbsoluteZero(sym);
  bool zeroBranch =
      zero && getArch() == Triple::aarch64 && COFF::getBranchReach(at);
  if (zeroBranch)
    s = p + 4;

  // A section-relative value counts from the target's output section, and
  // of a thread-local from its template, the image's or the loader's; an
  // index is that section's, and a pointer to Thumb code has bit 0 set.
  Chunk *c = sym->getChunk();
  OutputSection *os = c ? ctx.getOutputSection(c) : nullptr;
  auto *tsc = dyn_cast_or_null<SectionChunk>(c);
  SectionAux *aux = tsc ? tsc->getAux() : nullptr;
  bool image = aux && aux->tlsOffset, loader = !image && tsc && isTlsChunk(tsc);
  if (row->Expr == COFF::RelocExpr::SecRel) {
    if (!os) {
      if (!isCodeView())
        Err(ctx) << "SECREL relocation cannot be applied to absolute symbols";
      return;
    }
    std::optional<uint64_t> start = getLoaderTlsStart(ctx, s);
    s = image ? getConstant(ctx, sym) : s - (start ? *start : os->getRVA());
  } else if (row->Expr == COFF::RelocExpr::SecIdx) {
    s = os ? os->sectionIndex : ctx.outputSections.size() + 1;
  } else if (row->Expr == COFF::RelocExpr::TpOff) {
    // An offset from the thread pointer is the target's offset in the
    // image's own thread-local template plus the image's place; the scan
    // reports one that reaches the loader's template, and once those of a
    // wide executable.
    if (!ctx.tlsPlace || !image) {
      if (!loader && ctx.tlsForm != TlsForm::ExeWide)
        Err(ctx) << file << ": " << typeName << " relocation against "
                 << toString(ctx, *sym)
                 << (ctx.tlsPlace ? ", which is not a thread-local of the image"
                                  : " needs an image whose thread-local place "
                                    "the link knows");
      return;
    }
    s = getConstant(ctx, sym) + *ctx.tlsPlace;
  } else if (row->has(COFF::RelocFlag::Thumb) && os &&
             (os->header.Characteristics & IMAGE_SCN_MEM_EXECUTE)) {
    s |= 1;
  }
  // An x86-64 address in 32 bits is written truncated where it does not fit,
  // as it always has been, and reported: code sign-extends it.
  if (getMachine() == AMD64 && rel.Type == IMAGE_REL_AMD64_ADDR32 &&
      !isUInt<31>(SignExtend64<32>(read32le(off)) + s + ctx.config.imageBase))
    Warn(ctx) << file << ": ADDR32 relocation against " << toString(ctx, *sym)
              << " is out of range";
  COFF::RelocFit fit =
      zeroBranch && !file->typed
          ? COFF::RelocFit::OutOfRange
          : COFF::applyReloc(*row, rel.Type, {off, COFF::getRelocFieldSize(at)},
                             s, p, ctx.config.imageBase);
  if (fit == COFF::RelocFit::Fits)
    return;
  bool outOfRange = fit == COFF::RelocFit::OutOfRange;
  COFFSyncStream(ctx, outOfRange && zero && ctx.config.forceUnresolved
                          ? DiagLevel::Warn
                          : DiagLevel::Err)
      << file << ": " << typeName << " relocation against "
      << toString(ctx, *sym)
      << (!outOfRange ? fit == COFF::RelocFit::Misaligned
                            ? " is misaligned"
                            : " is not on the instructions its type names"
          : rel.Type == IMAGE_REL_LLVM_LOGIMM ? " is not a bitmask immediate"
          : zero ? " is out of range: it resolves to address 0, as a weak "
                   "external nothing defines does; reference it through a "
                   "pointer, or define it"
                 : " is out of range");
}

// Defend against unsorted relocations. This may be overly conservative.
void SectionChunk::sortRelocations() {
  auto cmpByVa = [](const coff_relocation &l, const coff_relocation &r) {
    return l.VirtualAddress < r.VirtualAddress;
  };
  if (llvm::is_sorted(getRelocs(), cmpByVa))
    return;
  warn("some relocations in " + file->getName() + " are not sorted");
  MutableArrayRef<coff_relocation> newRelocs(
      bAlloc().Allocate<coff_relocation>(relocsSize), relocsSize);
  memcpy(newRelocs.data(), relocsData, relocsSize * sizeof(coff_relocation));
  llvm::stable_sort(newRelocs, cmpByVa);
  setRelocs(newRelocs);
}

// Similar to writeTo, but suitable for relocating a subsection of the overall
// section.
void SectionChunk::writeAndRelocateSubsection(ArrayRef<uint8_t> sec,
                                              ArrayRef<uint8_t> subsec,
                                              uint32_t &nextRelocIndex,
                                              uint8_t *buf) const {
  assert(!subsec.empty() && !sec.empty());
  assert(sec.begin() <= subsec.begin() && subsec.end() <= sec.end() &&
         "subsection is not part of this section");
  size_t vaBegin = std::distance(sec.begin(), subsec.begin());
  size_t vaEnd = std::distance(sec.begin(), subsec.end());
  memcpy(buf, subsec.data(), subsec.size());
  for (; nextRelocIndex < relocsSize; ++nextRelocIndex) {
    const coff_relocation &rel = relocsData[nextRelocIndex];
    // Only apply relocations that apply to this subsection. These checks
    // assume that all subsections completely contain their relocations.
    // Relocations must not straddle the beginning or end of a subsection.
    if (rel.VirtualAddress < vaBegin)
      continue;
    if (rel.VirtualAddress + 1 >= vaEnd)
      break;
    applyRelocation(&buf[rel.VirtualAddress - vaBegin], rel, rel.VirtualAddress,
                    nullptr);
  }
  // A debug record's distance in code the link resized is that code's now.
  if (file->typed)
    writeSpans(*this, buf, vaBegin, vaEnd);
}

void SectionChunk::addAssociative(SectionChunk *child) {
  // Insert the child section into the list of associated children. Keep the
  // list ordered by section name so that ICF does not depend on section order.
  assert(child->assocChildren == nullptr &&
         "associated sections cannot have their own associated children");
  SectionChunk *prev = this;
  SectionChunk *next = assocChildren;
  for (; next != nullptr; prev = next, next = next->assocChildren) {
    if (next->getSectionName() <= child->getSectionName())
      break;
  }

  // Insert child between prev and next.
  assert(prev->assocChildren == next);
  prev->assocChildren = child;
  child->assocChildren = next;
}

static uint8_t getBaserelType(const coff_relocation &rel,
                              Triple::ArchType arch) {
  switch (arch) {
  case Triple::x86_64:
    if (rel.Type == IMAGE_REL_AMD64_ADDR64)
      return IMAGE_REL_BASED_DIR64;
    if (rel.Type == IMAGE_REL_AMD64_ADDR32)
      return IMAGE_REL_BASED_HIGHLOW;
    return IMAGE_REL_BASED_ABSOLUTE;
  case Triple::x86:
    if (rel.Type == IMAGE_REL_I386_DIR32)
      return IMAGE_REL_BASED_HIGHLOW;
    return IMAGE_REL_BASED_ABSOLUTE;
  case Triple::thumb:
    if (rel.Type == IMAGE_REL_ARM_ADDR32)
      return IMAGE_REL_BASED_HIGHLOW;
    if (rel.Type == IMAGE_REL_ARM_MOV32T)
      return IMAGE_REL_BASED_ARM_MOV32T;
    return IMAGE_REL_BASED_ABSOLUTE;
  case Triple::aarch64:
    if (rel.Type == IMAGE_REL_ARM64_ADDR64)
      return IMAGE_REL_BASED_DIR64;
    return IMAGE_REL_BASED_ABSOLUTE;
  case Triple::mipsel:
    return IMAGE_REL_BASED_ABSOLUTE;
  default:
    llvm_unreachable("unknown machine type");
  }
}

// Windows-specific.
// Collect all locations that contain absolute addresses, which need to be
// fixed by the loader if load-time relocation is needed.
// Only called when base relocation is enabled.
void SectionChunk::getBaserels(std::vector<Baserel> *res) {
  ArrayRef<coff_relocation> rels = getRelocs();
  const SectionAux *s = getAux();
  s = s && !s->relocs.empty() ? s : nullptr;
  for (size_t i = 0, e = rels.size(); i != e; ++i) {
    const coff_relocation &rel = rels[i];
    uint8_t ty = getBaserelType(rel, getArch());
    // An instruction that holds a whole address has the loader adjust it as
    // it does a word, where the site kept that code.
    const COFF::RelocRow *row = COFF::getRelocRow(getMachine(), rel.Type);
    if (ty == IMAGE_REL_BASED_ABSOLUTE && s && row &&
        row->has(COFF::RelocFlag::Based) && s->relocs[i].is(Mode::Apply))
      ty = row->Field == COFF::RelocField::S64 ? IMAGE_REL_BASED_DIR64
                                               : IMAGE_REL_BASED_HIGHLOW;
    // So does a site that took the code its object states for reaching its
    // target, where that holds the address in a field of 32 bits, as only
    // an image all of whose addresses fit one has.
    const SiteForm *form = ty == IMAGE_REL_BASED_ABSOLUTE && s && row &&
                                   row->has(COFF::RelocFlag::Forms) &&
                                   s->relocs[i].is(Mode::Direct) &&
                                   !file->symtab.ctx.config.largeAddressAware
                               ? file->getSiteForm(*this, i, true)
                               : nullptr;
    if (form && form->absolute >= 0)
      res->emplace_back(
          rva + rel.VirtualAddress -
              (s->resize && i ? s->resize->relocDeltas[i - 1] : 0) +
              form->absolute,
          IMAGE_REL_BASED_HIGHLOW);
    if (ty == IMAGE_REL_BASED_ABSOLUTE)
      continue;
    // A word that a writer fills once the image is mapped holds no address
    // for the loader to adjust, but for one that a DLL loaded at its first
    // call binds, which holds its stub's until then; nor does a site that
    // has become the call of its guard.
    Symbol *target =
        s ? s->relocs[i].sym : file->getSymbol(rel.SymbolTableIndex);
    if (!isa_and_nonnull<Defined>(target) || isa<DefinedAbsolute>(target) ||
        (s && (s->relocs[i].gates ||
               (s->relocs[i].is(Mode::Word) &&
                WordWriter(s->relocs[i].rung) != WordWriter::Delay))))
      continue;
    res->emplace_back(rva + mapOffset(*this, rel.VirtualAddress), ty);
  }

  // Insert a 64-bit relocation for CHPEMetadataPointer in the native load
  // config of a hybrid ARM64X image. Its value will be set in prepareLoadConfig
  // to match the value in the EC load config, which is expected to be
  // a relocatable pointer to the __chpe_metadata symbol.
  COFFLinkerContext &ctx = file->symtab.ctx;
  if (ctx.config.machine == ARM64X && ctx.hybridSymtab->loadConfigSym &&
      ctx.hybridSymtab->loadConfigSym->getChunk() == this &&
      ctx.symtab.loadConfigSym &&
      ctx.hybridSymtab->loadConfigSize >=
          offsetof(coff_load_configuration64, CHPEMetadataPointer) +
              sizeof(coff_load_configuration64::CHPEMetadataPointer))
    res->emplace_back(
        ctx.hybridSymtab->loadConfigSym->getRVA() +
            offsetof(coff_load_configuration64, CHPEMetadataPointer),
        IMAGE_REL_BASED_DIR64);
}

// MinGW specific.
// Check whether a static relocation of type Type can be deferred and
// handled at runtime as a pseudo relocation (for references to a module
// local variable, which turned out to actually need to be imported from
// another DLL) This returns the size the relocation is supposed to update,
// in bits, or 0 if the relocation cannot be handled as a runtime pseudo
// relocation.
static int getRuntimePseudoRelocSize(uint16_t type, Triple::ArchType arch) {
  // Relocations that either contain an absolute address, or a plain
  // relative offset, since the runtime pseudo reloc implementation
  // adds 8/16/32/64 bit values to a memory address.
  //
  // Given a pseudo relocation entry,
  //
  // typedef struct {
  //   DWORD sym;
  //   DWORD target;
  //   DWORD flags;
  // } runtime_pseudo_reloc_item_v2;
  //
  // the runtime relocation performs this adjustment:
  //     *(base + .target) += *(base + .sym) - (base + .sym)
  //
  // This works for both absolute addresses (IMAGE_REL_*_ADDR32/64,
  // IMAGE_REL_I386_DIR32, where the memory location initially contains
  // the address of the IAT slot, and for relative addresses (IMAGE_REL*_REL32),
  // where the memory location originally contains the relative offset to the
  // IAT slot.
  //
  // This requires the target address to be writable, either directly out of
  // the image, or temporarily changed at runtime with VirtualProtect.
  // Since this only operates on direct address values, it doesn't work for
  // ARM/ARM64 relocations, other than the plain ADDR32/ADDR64 relocations.
  switch (arch) {
  case Triple::x86_64:
    switch (type) {
    case IMAGE_REL_AMD64_ADDR64:
      return 64;
    case IMAGE_REL_AMD64_ADDR32:
    case IMAGE_REL_AMD64_REL32:
    case IMAGE_REL_AMD64_REL32_1:
    case IMAGE_REL_AMD64_REL32_2:
    case IMAGE_REL_AMD64_REL32_3:
    case IMAGE_REL_AMD64_REL32_4:
    case IMAGE_REL_AMD64_REL32_5:
      return 32;
    default:
      return 0;
    }
  case Triple::x86:
    switch (type) {
    case IMAGE_REL_I386_DIR32:
    case IMAGE_REL_I386_REL32:
      return 32;
    default:
      return 0;
    }
  case Triple::thumb:
    switch (type) {
    case IMAGE_REL_ARM_ADDR32:
      return 32;
    default:
      return 0;
    }
  case Triple::aarch64:
    switch (type) {
    case IMAGE_REL_ARM64_ADDR64:
      return 64;
    case IMAGE_REL_ARM64_ADDR32:
      return 32;
    default:
      return 0;
    }
  default:
    llvm_unreachable("unknown machine type");
  }
}

// MinGW specific.
// Append information to the provided vector about all relocations that
// need to be handled at runtime as runtime pseudo relocations (references
// to a module local variable, which turned out to actually need to be
// imported from another DLL).
void SectionChunk::getRuntimePseudoRelocs(
    std::vector<RuntimePseudoReloc> &res) {
  // A typed object takes none: the scan binds or refuses each of its sites.
  if (file->typed)
    return;
  ArrayRef<coff_relocation> rels = getRelocs();
  const SectionAux *s = getAux();
  s = s && !s->relocs.empty() ? s : nullptr;
  for (size_t i = 0, e = rels.size(); i != e; ++i) {
    const coff_relocation &rel = rels[i];
    auto *target = dyn_cast_or_null<Defined>(getRelocTarget(rel));
    // A word its writer fills, and code that the scan made load the address,
    // take none.
    if (!target || !target->isRuntimePseudoReloc ||
        (s && (s->relocs[i].is(Mode::Word) || s->relocs[i].is(Mode::Indirect))))
      continue;
    // If the target doesn't have a chunk allocated, it may be a
    // DefinedImportData symbol which ended up unnecessary after GC.
    // Normally we wouldn't eliminate section chunks that are referenced, but
    // references within DWARF sections don't count for keeping section chunks
    // alive. Thus such dangling references in DWARF sections are expected.
    if (!target->getChunk())
      continue;
    int sizeInBits = getRuntimePseudoRelocSize(rel.Type, getArch());
    if (sizeInBits == 0) {
      error("unable to automatically import from " + target->getName() +
            " with relocation type " +
            file->getCOFFObj()->getRelocationTypeName(rel.Type) + " in " +
            toString(file));
      continue;
    }
    int addressSizeInBits = file->symtab.ctx.config.is64() ? 64 : 32;
    if (sizeInBits < addressSizeInBits) {
      warn("runtime pseudo relocation in " + toString(file) + " against " +
           "symbol " + target->getName() + " is too narrow (only " +
           Twine(sizeInBits) + " bits wide); this can fail at runtime " +
           "depending on memory layout");
    }
    // sizeInBits is used to initialize the Flags field; currently no
    // other flags are defined.
    res.emplace_back(target, this, rel.VirtualAddress, sizeInBits);
  }
}

bool SectionChunk::isCOMDAT() const {
  return header->Characteristics & IMAGE_SCN_LNK_COMDAT;
}

void SectionChunk::printDiscardedMessage() const {
  // Removed by dead-stripping. If it's removed by ICF, ICF already
  // printed out the name, so don't repeat that here.
  if (sym && this == repl)
    log("Discarded " + sym->getName());
}

StringRef SectionChunk::getDebugName() const {
  if (sym)
    return sym->getName();
  return "";
}

ArrayRef<uint8_t> SectionChunk::getContents() const {
  ArrayRef<uint8_t> a;
  cantFail(file->getCOFFObj()->getSectionContents(header, a));
  return a;
}

ArrayRef<uint8_t> SectionChunk::consumeDebugMagic() {
  assert(isCodeView());
  return consumeDebugMagic(getContents(), getSectionName());
}

ArrayRef<uint8_t> SectionChunk::consumeDebugMagic(ArrayRef<uint8_t> data,
                                                  StringRef sectionName) {
  if (data.empty())
    return {};

  // First 4 bytes are section magic.
  if (data.size() < 4)
    fatal("the section is too short: " + sectionName);

  if (!sectionName.starts_with(".debug$"))
    fatal("invalid section: " + sectionName);

  uint32_t magic = support::endian::read32le(data.data());
  uint32_t expectedMagic = sectionName == ".debug$H"
                               ? DEBUG_HASHES_SECTION_MAGIC
                               : DEBUG_SECTION_MAGIC;
  if (magic != expectedMagic) {
    warn("ignoring section " + sectionName + " with unrecognized magic 0x" +
         utohexstr(magic));
    return {};
  }
  return data.slice(4);
}

SectionChunk *SectionChunk::findByName(ArrayRef<SectionChunk *> sections,
                                       StringRef name) {
  for (SectionChunk *c : sections)
    if (c->getSectionName() == name)
      return c;
  return nullptr;
}

void SectionChunk::replace(SectionChunk *other) {
  p2Align = std::max(p2Align, other->p2Align);
  other->repl = repl;
  other->live = false;
}

uint32_t SectionChunk::getSectionNumber() const {
  DataRefImpl r;
  r.p = reinterpret_cast<uintptr_t>(header);
  SectionRef s(r, file->getCOFFObj());
  return s.getIndex() + 1;
}

CommonChunk::CommonChunk(const COFFSymbolRef s) : live(false), sym(s) {
  // The value of a common symbol is its size. Align all common symbols smaller
  // than 32 bytes naturally, i.e. round the size up to the next power of two.
  // This is what MSVC link.exe does.
  setAlignment(std::min(32U, uint32_t(PowerOf2Ceil(sym.getValue()))));
  hasData = false;
}

uint32_t CommonChunk::getOutputCharacteristics() const {
  return IMAGE_SCN_CNT_UNINITIALIZED_DATA | IMAGE_SCN_MEM_READ |
         IMAGE_SCN_MEM_WRITE;
}

void StringChunk::writeTo(uint8_t *buf) const {
  memcpy(buf, str.data(), str.size());
  buf[str.size()] = '\0';
}

ImportThunkChunk::ImportThunkChunk(COFFLinkerContext &ctx, Defined *s)
    : NonSectionCodeChunk(ImportThunkKind), live(!ctx.config.doGC),
      impSymbol(s), ctx(ctx) {}

ImportThunkChunkX64::ImportThunkChunkX64(COFFLinkerContext &ctx, Defined *s)
    : ImportThunkChunk(ctx, s) {
  // Intel Optimization Manual says that all branch targets
  // should be 16-byte aligned. MSVC linker does this too.
  setAlignment(16);
}

void ImportThunkChunkX64::writeTo(uint8_t *buf) const {
  memcpy(buf, importThunkX86, sizeof(importThunkX86));
  // The first two bytes is a JMP instruction. Fill its operand.
  write32le(buf + 2, impSymbol->getRVA() - rva - getSize());
}

void ImportThunkChunkX86::getBaserels(std::vector<Baserel> *res) {
  res->emplace_back(getRVA() + 2, ctx.config.machine);
}

void ImportThunkChunkX86::writeTo(uint8_t *buf) const {
  memcpy(buf, importThunkX86, sizeof(importThunkX86));
  // The first two bytes is a JMP instruction. Fill its operand.
  write32le(buf + 2, impSymbol->getRVA() + ctx.config.imageBase);
}

void ImportThunkChunkARM::getBaserels(std::vector<Baserel> *res) {
  res->emplace_back(getRVA(), IMAGE_REL_BASED_ARM_MOV32T);
}

void ImportThunkChunkARM::writeTo(uint8_t *buf) const {
  memcpy(buf, importThunkARM, sizeof(importThunkARM));
  // Fix mov.w and mov.t operands.
  applyMOV32T(buf, impSymbol->getRVA() + ctx.config.imageBase);
}

bool ImportThunkChunkARM64::near() const {
  return !far && machine == ARM64 && ctx.typedImage;
}

size_t ImportThunkChunkARM64::getSize() const {
  return near() ? 8 : sizeof(importThunkARM64);
}

void ImportThunkChunkARM64::writeTo(uint8_t *buf) const {
  if (near()) {
    write32le(buf, 0x58000010); // ldr x16, literal
    memcpy(buf + 4, importThunkARM64 + 8, 4);
    // The layout gave the thunk this form only where the load reaches.
    applyValue(ARM64, buf, IMAGE_REL_LLVM_LDR_LITERAL, impSymbol->getRVA(),
               rva);
    return;
  }
  int64_t off = impSymbol->getRVA() & 0xfff;
  memcpy(buf, importThunkARM64, sizeof(importThunkARM64));
  applyArm64Addr(buf, impSymbol->getRVA(), rva, 12);
  COFF::writeRelocField(COFF::RelocField::Imm12Ldr, {buf + 4, 4}, off);
}

// A Thumb2, PIC, non-interworking range extension thunk.
const uint8_t armThunk[] = {
    0x40, 0xf2, 0x00, 0x0c, // P:  movw ip,:lower16:S - (P + (L1-P) + 4)
    0xc0, 0xf2, 0x00, 0x0c, //     movt ip,:upper16:S - (P + (L1-P) + 4)
    0xe7, 0x44,             // L1: add  pc, ip
};

size_t RangeExtensionThunkARM::getSize() const {
  assert(ctx.config.machine == ARMNT);
  (void)&ctx;
  return sizeof(armThunk);
}

void RangeExtensionThunkARM::writeTo(uint8_t *buf) const {
  assert(ctx.config.machine == ARMNT);
  uint64_t offset = target->getRVA() - rva - 12;
  memcpy(buf, armThunk, sizeof(armThunk));
  applyMOV32T(buf, uint32_t(offset));
}

// A position independent ARM64 adrp+add thunk, with a maximum range of
// +/- 4 GB, which is enough for any PE-COFF.
const uint8_t arm64Thunk[] = {
    0x10, 0x00, 0x00, 0x90, // adrp x16, Dest
    0x10, 0x02, 0x00, 0x91, // add  x16, x16, :lo12:Dest
    0x00, 0x02, 0x1f, 0xd6, // br   x16
};

size_t RangeExtensionThunkARM64::getSize() const { return sizeof(arm64Thunk); }

void RangeExtensionThunkARM64::writeTo(uint8_t *buf) const {
  memcpy(buf, arm64Thunk, sizeof(arm64Thunk));
  uint64_t to = getPointRVA(*target, addend);
  applyArm64Addr(buf + 0, to, rva, 12);
  applyArm64Imm(buf + 4, to & 0xfff, 0);
}

void SameAddressThunkARM64EC::setDynamicRelocs(COFFLinkerContext &ctx) const {
  // Add ARM64X relocations replacing adrp/add instructions with a version using
  // the hybrid target.
  RangeExtensionThunkARM64 hybridView(ARM64EC, hybridTarget);
  uint8_t buf[sizeof(arm64Thunk)];
  hybridView.setRVA(rva);
  hybridView.writeTo(buf);
  uint32_t addrp = *reinterpret_cast<ulittle32_t *>(buf);
  uint32_t add = *reinterpret_cast<ulittle32_t *>(buf + sizeof(uint32_t));
  ctx.dynamicRelocs->set(this, addrp);
  ctx.dynamicRelocs->set(Arm64XRelocVal(this, sizeof(uint32_t)), add);
}

LocalImportChunk::LocalImportChunk(COFFLinkerContext &c, Defined *s)
    : sym(s), ctx(c) {
  setAlignment(ctx.config.wordsize);
}

void LocalImportChunk::getBaserels(std::vector<Baserel> *res) {
  // A pointer to an absolute symbol holds a value that does not move with
  // the image.
  if (!isa<DefinedAbsolute>(sym))
    res->emplace_back(getRVA(), ctx.config.machine);
}

size_t LocalImportChunk::getSize() const { return ctx.config.wordsize; }

void LocalImportChunk::writeTo(uint8_t *buf) const {
  if (ctx.config.is64()) {
    write64le(buf, sym->getRVA() + ctx.config.imageBase);
  } else {
    uint32_t bit = 0;
    // Pointer to thumb code must have the LSB set, so adjust it. Only code is
    // adjusted: dllimport of a locally defined variable is valid, and the
    // pointer to such a variable must stay unmodified.
    if (ctx.config.machine == ARMNT && sym->getChunk() &&
        (sym->getChunk()->getOutputCharacteristics() & IMAGE_SCN_MEM_EXECUTE))
      bit = 1;
    write32le(buf, (sym->getRVA() + ctx.config.imageBase) | bit);
  }
}

size_t RVATableChunk::settle() {
  for (const ChunkAndOffset &co : syms) {
    auto *sc = dyn_cast<SectionChunk>(co.inputChunk);
    uint32_t rva =
        co.inputChunk->getRVA() + (sc ? mapOffset(*sc, co.offset) : co.offset);
    uint8_t flag = flags.lookup(co);
    // Windows suppresses an export only where it begins a 16-byte block.
    if (flag == uint8_t(GuardFidFlags::EXPORT_SUPPRESSED) && rva % 16)
      flag = 0;
    entries.push_back(uint64_t(rva) << 8 | flag);
  }
  llvm::sort(entries);
  // Code that the layout resized may bring two symbols to one address. It is
  // a target where any of them is, and else takes the greatest flag, the
  // first in order having the least: an export's, which the loader may
  // still make a target, over a suppressed function's.
  size_t n = 0;
  for (uint64_t e : entries) {
    if (n && entries[n - 1] >> 8 == e >> 8) {
      if (entries[n - 1] & 0xff)
        entries[n - 1] = e;
      continue;
    }
    entries[n++] = e;
  }
  entries.resize(n);
  return n;
}

void RVATableChunk::writeTo(uint8_t *buf) const {
  size_t stride = hasFlag ? 5 : 4;
  for (size_t i = 0; i != entries.size(); ++i) {
    write32le(buf + i * stride, entries[i] >> 8);
    if (hasFlag)
      buf[i * stride + 4] = entries[i];
  }
  // The count stops short of what the table holds room for.
  memset(buf + entries.size() * stride, 0, getSize() - entries.size() * stride);
}

size_t ECCodeMapChunk::getSize() const {
  return map.size() * sizeof(chpe_range_entry);
}

void ECCodeMapChunk::writeTo(uint8_t *buf) const {
  auto table = reinterpret_cast<chpe_range_entry *>(buf);
  for (uint32_t i = 0; i < map.size(); i++) {
    const ECCodeMapEntry &entry = map[i];
    uint32_t start = entry.first->getRVA() & ~0xfff;
    table[i].StartOffset = start | entry.type;
    table[i].Length = entry.last->getRVA() + entry.last->getSize() - start;
  }
}

// MinGW specific, for the "automatic import of variables from DLLs" feature.
size_t PseudoRelocTableChunk::getSize() const {
  if (relocs.empty())
    return 0;
  return 12 + 12 * relocs.size();
}

// MinGW specific.
void PseudoRelocTableChunk::writeTo(uint8_t *buf) const {
  if (relocs.empty())
    return;

  ulittle32_t *table = reinterpret_cast<ulittle32_t *>(buf);
  // This is the list header, to signal the runtime pseudo relocation v2
  // format.
  table[0] = 0;
  table[1] = 0;
  table[2] = 1;

  size_t idx = 3;
  for (const RuntimePseudoReloc &rpr : relocs) {
    table[idx + 0] = rpr.sym->getRVA();
    table[idx + 1] = rpr.target->getRVA() + rpr.targetOffset;
    table[idx + 2] = rpr.flags;
    idx += 3;
  }
}

// Windows-specific. This class represents a block in .reloc section.
// The format is described here.
//
// On Windows, each DLL is linked against a fixed base address and
// usually loaded to that address. However, if there's already another
// DLL that overlaps, the loader has to relocate it. To do that, DLLs
// contain .reloc sections which contain offsets that need to be fixed
// up at runtime. If the loader finds that a DLL cannot be loaded to its
// desired base address, it loads it to somewhere else, and add <actual
// base address> - <desired base address> to each offset that is
// specified by the .reloc section. In ELF terms, .reloc sections
// contain relative relocations in REL format (as opposed to RELA.)
//
// This already significantly reduces the size of relocations compared
// to ELF .rel.dyn, but Windows does more to reduce it (probably because
// it was invented for PCs in the late '80s or early '90s.)  Offsets in
// .reloc are grouped by page where the page size is 12 bits, and
// offsets sharing the same page address are stored consecutively to
// represent them with less space. This is very similar to the page
// table which is grouped by (multiple stages of) pages.
//
// For example, let's say we have 0x00030, 0x00500, 0x00700, 0x00A00,
// 0x20004, and 0x20008 in a .reloc section for x64. The uppermost 4
// bits have a type IMAGE_REL_BASED_DIR64 or 0xA. In the section, they
// are represented like this:
//
//   0x00000  -- page address (4 bytes)
//   16       -- size of this block (4 bytes)
//     0xA030 -- entries (2 bytes each)
//     0xA500
//     0xA700
//     0xAA00
//   0x20000  -- page address (4 bytes)
//   12       -- size of this block (4 bytes)
//     0xA004 -- entries (2 bytes each)
//     0xA008
//
// Usually we have a lot of relocations for each page, so the number of
// bytes for one .reloc entry is close to 2 bytes on average.
BaserelChunk::BaserelChunk(uint32_t page, Baserel *begin, Baserel *end) {
  // Block header consists of 4 byte page RVA and 4 byte block size.
  // Each entry is 2 byte. Last entry may be padding.
  data.resize(alignTo((end - begin) * 2 + 8, 4));
  uint8_t *p = data.data();
  write32le(p, page);
  write32le(p + 4, data.size());
  p += 8;
  for (Baserel *i = begin; i != end; ++i) {
    write16le(p, (i->type << 12) | (i->rva - page));
    p += 2;
  }
}

void BaserelChunk::writeTo(uint8_t *buf) const {
  memcpy(buf, data.data(), data.size());
}

uint8_t Baserel::getDefaultType(llvm::COFF::MachineTypes machine) {
  return is64Bit(machine) ? IMAGE_REL_BASED_DIR64 : IMAGE_REL_BASED_HIGHLOW;
}

MergeChunk::MergeChunk(uint32_t alignment)
    : builder(StringTableBuilder::RAW, llvm::Align(alignment)) {
  setAlignment(alignment);
}

void MergeChunk::addSection(COFFLinkerContext &ctx, SectionChunk *c) {
  assert(isPowerOf2_32(c->getAlignment()));
  uint8_t p2Align = llvm::Log2_32(c->getAlignment());
  assert(p2Align < std::size(ctx.mergeChunkInstances));
  auto *&mc = ctx.mergeChunkInstances[p2Align];
  if (!mc)
    mc = make<MergeChunk>(c->getAlignment());
  mc->sections.push_back(c);
}

void MergeChunk::finalizeContents() {
  assert(!finalized && "should only finalize once");
  for (SectionChunk *c : sections)
    if (c->live)
      builder.add(toStringRef(c->getContents()));
  builder.finalize();
  finalized = true;
}

void MergeChunk::assignSubsectionRVAs() {
  for (SectionChunk *c : sections) {
    if (!c->live)
      continue;
    size_t off = builder.getOffset(toStringRef(c->getContents()));
    c->setRVA(rva + off);
  }
}

uint32_t MergeChunk::getOutputCharacteristics() const {
  return IMAGE_SCN_MEM_READ | IMAGE_SCN_CNT_INITIALIZED_DATA;
}

size_t MergeChunk::getSize() const {
  return builder.getSize();
}

void MergeChunk::writeTo(uint8_t *buf) const {
  builder.write(buf);
}

// MinGW specific.
size_t AbsolutePointerChunk::getSize() const {
  return symtab.ctx.config.wordsize;
}

void AbsolutePointerChunk::writeTo(uint8_t *buf) const {
  if (symtab.ctx.config.is64()) {
    write64le(buf, value);
  } else {
    write32le(buf, value);
  }
}

MachineTypes AbsolutePointerChunk::getMachine() const { return symtab.machine; }

void ECExportThunkChunk::writeTo(uint8_t *buf) const {
  memcpy(buf, ECExportThunkCode, sizeof(ECExportThunkCode));
  write32le(buf + 10, target->getRVA() - rva - 14);
}

size_t CHPECodeRangesChunk::getSize() const {
  return exportThunks.size() * sizeof(chpe_code_range_entry);
}

void CHPECodeRangesChunk::writeTo(uint8_t *buf) const {
  auto ranges = reinterpret_cast<chpe_code_range_entry *>(buf);

  for (uint32_t i = 0; i < exportThunks.size(); i++) {
    Chunk *thunk = exportThunks[i].first;
    uint32_t start = thunk->getRVA();
    ranges[i].StartRva = start;
    ranges[i].EndRva = start + thunk->getSize();
    ranges[i].EntryPoint = start;
  }
}

size_t CHPERedirectionChunk::getSize() const {
  // Add an extra +1 for a terminator entry.
  return (exportThunks.size() + 1) * sizeof(chpe_redirection_entry);
}

void CHPERedirectionChunk::writeTo(uint8_t *buf) const {
  auto entries = reinterpret_cast<chpe_redirection_entry *>(buf);

  for (uint32_t i = 0; i < exportThunks.size(); i++) {
    entries[i].Source = exportThunks[i].first->getRVA();
    entries[i].Destination = exportThunks[i].second->getRVA();
  }
}

ImportThunkChunkARM64EC::ImportThunkChunkARM64EC(ImportFile *file)
    : ImportThunkChunk(file->symtab.ctx, file->impSym), file(file) {}

size_t ImportThunkChunkARM64EC::getSize() const {
  if (!extended)
    return sizeof(importThunkARM64EC);
  // The last instruction is replaced with an inline range extension thunk.
  return sizeof(importThunkARM64EC) + sizeof(arm64Thunk) - sizeof(uint32_t);
}

void ImportThunkChunkARM64EC::writeTo(uint8_t *buf) const {
  memcpy(buf, importThunkARM64EC, sizeof(importThunkARM64EC));
  applyArm64Addr(buf, file->impSym->getRVA(), rva, 12);
  COFF::writeRelocField(COFF::RelocField::Imm12Ldr, {buf + 4, 4},
                        file->impSym->getRVA() & 0xfff);

  // The exit thunk may be missing. This can happen if the application only
  // references a function by its address (in which case the thunk is never
  // actually used, but is still required to fill the auxiliary IAT), or in
  // cases of hand-written assembly calling an imported ARM64EC function (where
  // the exit thunk is ignored by __icall_helper_arm64ec). In such cases, MSVC
  // link.exe uses 0 as the RVA.
  uint32_t exitThunkRVA = exitThunk ? exitThunk->getRVA() : 0;
  applyArm64Addr(buf + 8, exitThunkRVA, rva + 8, 12);
  applyArm64Imm(buf + 12, exitThunkRVA & 0xfff, 0);

  Defined *helper = cast<Defined>(file->symtab.ctx.config.arm64ECIcallHelper);
  if (extended) {
    // Replace last instruction with an inline range extension thunk.
    memcpy(buf + 16, arm64Thunk, sizeof(arm64Thunk));
    applyArm64Addr(buf + 16, helper->getRVA(), rva + 16, 12);
    applyArm64Imm(buf + 20, helper->getRVA() & 0xfff, 0);
  } else {
    applyArm64Branch26(buf + 16, helper->getRVA() - rva - 16);
  }
}

bool ImportThunkChunkARM64::verifyRanges() {
  return !near() || isInt<21>(int64_t(impSymbol->getRVA() - rva));
}

uint32_t ImportThunkChunkARM64::extendRanges() {
  if (verifyRanges())
    return 0;
  far = true;
  return sizeof(importThunkARM64) - 8;
}

bool ImportThunkChunkARM64EC::verifyRanges() {
  if (extended)
    return true;
  auto helper = cast<Defined>(file->symtab.ctx.config.arm64ECIcallHelper);
  return isInt<28>(helper->getRVA() - rva - 16);
}

uint32_t ImportThunkChunkARM64EC::extendRanges() {
  if (extended || verifyRanges())
    return 0;
  extended = true;
  // The last instruction is replaced with an inline range extension thunk.
  return sizeof(arm64Thunk) - sizeof(uint32_t);
}

// An ARM64 blob that ends in a b to a function reaches one beyond the b's
// range through an inline range extension thunk in its place, as a call may
// clobber x16. A b that Windows rewrites stays one. A guard's bl, which
// follows its save of x30 and of the site's register R, reaches beyond its
// range through a veneer after the blob's end, the adrp, add and br of R,
// which no unwind record covers and which touches neither x16 nor x17.
static bool isGuardCall(ArrayRef<uint8_t> data, const Fixup &f) {
  return f.offset >= 4 && read32le(&data[f.offset]) >> 26 == 0x25 &&
         (read32le(&data[f.offset - 4]) & ~(31u << 10)) == 0xa9bf03fe;
}

bool Blob::verifyRanges() {
  if (!isAnyArm64(getMachine()))
    return true;
  for (const Fixup &f : fixups)
    if (f.type == IMAGE_REL_ARM64_BRANCH26 && f.sym &&
        (f.offset + 4 == data.size() || isGuardCall(data, f)) &&
        !isInt<28>(int64_t(getFixupRVA(f)) - int64_t(getRVA() + f.offset)))
      return false;
  return true;
}

uint32_t Blob::extendRanges() {
  if (verifyRanges())
    return 0;
  uint32_t size = data.size();
  bool rewritten = false;
  for (const Word &w : ctx.words[size_t(WordWriter::Kernel)])
    rewritten |= w.chunk == this;
  // The b at the end first, in its place; then each guard call's veneer
  // after the end.
  for (size_t i = 0; i != fixups.size(); ++i) {
    Fixup f = fixups[i];
    if (f.type != IMAGE_REL_ARM64_BRANCH26 || !f.sym ||
        f.offset + 4 != data.size() || rewritten ||
        isInt<28>(int64_t(getFixupRVA(f)) - int64_t(getRVA() + f.offset)))
      continue;
    fixups.erase(fixups.begin() + i);
    data.resize(f.offset);
    data.append(std::begin(arm64Thunk), std::end(arm64Thunk));
    fixups.push_back(
        {f.offset, IMAGE_REL_ARM64_PAGEBASE_REL21, f.sym, f.chunk, f.addend});
    fixups.push_back({f.offset + 4, IMAGE_REL_ARM64_PAGEOFFSET_12A, f.sym,
                      f.chunk, f.addend});
    break;
  }
  for (size_t i = 0, e = fixups.size(); i != e; ++i) {
    Fixup f = fixups[i];
    if (f.type != IMAGE_REL_ARM64_BRANCH26 || !f.sym || !isGuardCall(data, f) ||
        isInt<28>(int64_t(getFixupRVA(f)) - int64_t(getRVA() + f.offset)))
      continue;
    uint32_t r = read32le(&data[f.offset - 4]) >> 10 & 31, at = data.size();
    data.resize(at + 12);
    // adrp r, target; add r, r, :lo12:target; br r
    write32le(&data[at], 0x90000000 | r);
    write32le(&data[at + 4], 0x91000000 | r << 5 | r);
    write32le(&data[at + 8], 0xd61f0000 | r << 5);
    fixups[i] = {f.offset, IMAGE_REL_ARM64_BRANCH26, nullptr, this, at};
    fixups.push_back(
        {at, IMAGE_REL_ARM64_PAGEBASE_REL21, f.sym, f.chunk, f.addend});
    fixups.push_back(
        {at + 4, IMAGE_REL_ARM64_PAGEOFFSET_12A, f.sym, f.chunk, f.addend});
  }
  return data.size() - size;
}

uint64_t Arm64XRelocVal::get() const {
  return (sym ? sym->getRVA() : 0) + (chunk ? chunk->getRVA() : 0) + value;
}

size_t Arm64XDynamicRelocEntry::getSize() const {
  switch (type) {
  case IMAGE_DVRT_ARM64X_FIXUP_TYPE_ZEROFILL:
    return sizeof(uint16_t); // Just a header.
  case IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE:
    return sizeof(uint16_t) + size; // A header and a payload.
  case IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA:
    return 2 * sizeof(uint16_t); // A header and a delta.
  }
  llvm_unreachable("invalid type");
}

void Arm64XDynamicRelocEntry::writeTo(uint8_t *buf) const {
  auto out = reinterpret_cast<ulittle16_t *>(buf);
  *out = (offset.get() & 0xfff) | (type << 12);

  switch (type) {
  case IMAGE_DVRT_ARM64X_FIXUP_TYPE_ZEROFILL:
    *out |= ((bit_width(size) - 1) << 14); // Encode the size.
    break;
  case IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE:
    *out |= ((bit_width(size) - 1) << 14); // Encode the size.
    switch (size) {
    case 2:
      out[1] = value.get();
      break;
    case 4:
      *reinterpret_cast<ulittle32_t *>(out + 1) = value.get();
      break;
    case 8:
      *reinterpret_cast<ulittle64_t *>(out + 1) = value.get();
      break;
    default:
      llvm_unreachable("invalid size");
    }
    break;
  case IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA:
    int delta = value.get();
    // Negative offsets use a sign bit in the header.
    if (delta < 0) {
      *out |= 1 << 14;
      delta = -delta;
    }
    // Depending on the value, the delta is encoded with a shift of 2 or 3 bits.
    if (delta & 7) {
      assert(!(delta & 3));
      delta >>= 2;
    } else {
      *out |= (1 << 15);
      delta >>= 3;
    }
    out[1] = delta;
    assert(!(delta & ~0xffff));
    break;
  }
}

void DynamicRelocsChunk::finalize() {
  llvm::stable_sort(arm64xRelocs, [=](const Arm64XDynamicRelocEntry &a,
                                      const Arm64XDynamicRelocEntry &b) {
    return a.offset.get() < b.offset.get();
  });

  size = sizeof(coff_dynamic_reloc_table) +
         (arm64xRelocs.empty() ? 0 : sizeof(coff_dynamic_relocation64)) +
         (functionOverrides.empty()
              ? 0
              : sizeof(coff_dynamic_relocation64) + functionOverrides.size());
  uint32_t prevPage = 0xfff;

  for (const Arm64XDynamicRelocEntry &entry : arm64xRelocs) {
    uint32_t page = entry.offset.get() & ~0xfff;
    if (page != prevPage) {
      size = alignTo(size, sizeof(uint32_t)) +
             sizeof(coff_base_reloc_block_header);
      prevPage = page;
    }
    size += entry.getSize();
  }

  size = alignTo(size, sizeof(uint32_t));
}

// Set the reloc value. The reloc entry must be allocated beforehand.
void DynamicRelocsChunk::set(Arm64XRelocVal offset, Arm64XRelocVal value) {
  uint32_t rva = offset.get();
  auto entry =
      llvm::find_if(arm64xRelocs, [rva](const Arm64XDynamicRelocEntry &e) {
        return e.offset.get() == rva;
      });
  assert(entry != arm64xRelocs.end());
  assert(!entry->value.get());
  entry->value = value;
}

void DynamicRelocsChunk::writeTo(uint8_t *buf) const {
  auto table = reinterpret_cast<coff_dynamic_reloc_table *>(buf);
  table->Version = 1;
  table->Size = size - sizeof(*table);
  buf += sizeof(*table);

  // The function-override record follows the ARM64X record, where there is
  // one.
  if (!functionOverrides.empty()) {
    auto header = reinterpret_cast<coff_dynamic_relocation64 *>(
        buf + size - sizeof(*table) - sizeof(coff_dynamic_relocation64) -
        functionOverrides.size());
    header->Symbol = IMAGE_DYNAMIC_RELOCATION_FUNCTION_OVERRIDE;
    header->BaseRelocSize = functionOverrides.size();
    memcpy(header + 1, functionOverrides.data(), functionOverrides.size());
  }
  if (arm64xRelocs.empty())
    return;

  auto header = reinterpret_cast<coff_dynamic_relocation64 *>(buf);
  header->Symbol = IMAGE_DYNAMIC_RELOCATION_ARM64X;
  buf += sizeof(*header);

  coff_base_reloc_block_header *pageHeader = nullptr;
  size_t relocSize = 0;
  for (const Arm64XDynamicRelocEntry &entry : arm64xRelocs) {
    uint32_t page = entry.offset.get() & ~0xfff;
    if (!pageHeader || page != pageHeader->PageRVA) {
      relocSize = alignTo(relocSize, sizeof(uint32_t));
      if (pageHeader)
        pageHeader->BlockSize =
            buf + relocSize - reinterpret_cast<uint8_t *>(pageHeader);
      pageHeader =
          reinterpret_cast<coff_base_reloc_block_header *>(buf + relocSize);
      pageHeader->PageRVA = page;
      relocSize += sizeof(*pageHeader);
    }

    entry.writeTo(buf + relocSize);
    relocSize += entry.getSize();
  }
  relocSize = alignTo(relocSize, sizeof(uint32_t));
  pageHeader->BlockSize =
      buf + relocSize - reinterpret_cast<uint8_t *>(pageHeader);

  header->BaseRelocSize = relocSize;
}

} // namespace lld::coff
