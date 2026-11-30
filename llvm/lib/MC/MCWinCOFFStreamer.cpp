//===- llvm/MC/MCWinCOFFStreamer.cpp --------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file contains an implementation of a Windows COFF object file streamer.
//
//===----------------------------------------------------------------------===//

#include "llvm/MC/MCWinCOFFStreamer.h"
#include "llvm/ADT/SaveAndRestore.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/Twine.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/MC/MCAsmBackend.h"
#include "llvm/MC/MCAssembler.h"
#include "llvm/MC/MCCodeEmitter.h"
#include "llvm/MC/MCCodeView.h"
#include "llvm/MC/MCContext.h"
#include "llvm/MC/MCExpr.h"
#include "llvm/MC/MCFixup.h"
#include "llvm/MC/MCInst.h"
#include "llvm/MC/MCObjectFileInfo.h"
#include "llvm/MC/MCObjectStreamer.h"
#include "llvm/MC/MCObjectWriter.h"
#include "llvm/MC/MCRegisterInfo.h"
#include "llvm/MC/MCSectionCOFF.h"
#include "llvm/MC/MCSymbolCOFF.h"
#include "llvm/MC/MCTargetOptions.h"
#include "llvm/MC/MCValue.h"
#include "llvm/MC/MCWinCOFFObjectWriter.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/LEB128.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/SMLoc.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/TargetParser/Triple.h"
#include <algorithm>
#include <cstdint>

using namespace llvm;

#define DEBUG_TYPE "WinCOFFStreamer"

/// MCExpr that represents the physical number for the sections that contains
/// a symbol.
class MCCOFFSectionNumberTargetExpr final : public MCTargetExpr {
  const MCSymbol &SectionSymbol;
  const WinCOFFObjectWriter &Writer;

  MCCOFFSectionNumberTargetExpr(const MCSymbol &SectionSymbol_,
                                const WinCOFFObjectWriter &Writer_)
      : SectionSymbol(SectionSymbol_), Writer(Writer_) {}

public:
  static MCCOFFSectionNumberTargetExpr *
  create(const MCSymbol &SectionSymbol, const WinCOFFObjectWriter &Writer,
         MCContext &Ctx) {
    return new (Ctx) MCCOFFSectionNumberTargetExpr(SectionSymbol, Writer);
  }

  void printImpl(raw_ostream &OS, const MCAsmInfo *MAI) const override {
    OS << ":secnum:";
    SectionSymbol.print(OS, MAI);
  }

  bool evaluateAsRelocatableImpl(MCValue &Res,
                                 const MCAssembler *Asm) const override {
    auto sectionNumber = Writer.getSectionNumber(SectionSymbol.getSection());
    assert(sectionNumber != 0 &&
           "Containing section was not assigned a number");
    Res = MCValue::get(sectionNumber);
    return true;
  }

  void visitUsedExpr(MCStreamer &Streamer) const override {
    // Contains no sub-expressions.
  }

  MCFragment *findAssociatedFragment() const override {
    return SectionSymbol.getFragment();
  }
};

/// MCExpr that represents the offset to a symbol from the beginning of its
/// section.
class MCCOFFSectionOffsetTargetExpr final : public MCTargetExpr {
  const MCSymbol &Symbol;

  MCCOFFSectionOffsetTargetExpr(const MCSymbol &Symbol_) : Symbol(Symbol_) {}

public:
  static MCCOFFSectionOffsetTargetExpr *create(const MCSymbol &Symbol,
                                               MCContext &Ctx) {
    return new (Ctx) MCCOFFSectionOffsetTargetExpr(Symbol);
  }

  void printImpl(raw_ostream &OS, const MCAsmInfo *MAI) const override {
    OS << ":secoffset:";
    Symbol.print(OS, MAI);
  }

  bool evaluateAsRelocatableImpl(MCValue &Res,
                                 const MCAssembler *Asm) const override {
    uint64_t CallsiteOffset = 0;
    if (!Asm->getSymbolOffset(Symbol, CallsiteOffset)) {
      return true;
    }
    Res = MCValue::get(CallsiteOffset);
    return true;
  }

  void visitUsedExpr(MCStreamer &Streamer) const override {
    // Contains no sub-expressions.
  }

  MCFragment *findAssociatedFragment() const override {
    return Symbol.getFragment();
  }
};

MCWinCOFFStreamer::MCWinCOFFStreamer(MCContext &Context,
                                     std::unique_ptr<MCAsmBackend> MAB,
                                     std::unique_ptr<MCCodeEmitter> CE,
                                     std::unique_ptr<MCObjectWriter> OW)
    : MCObjectStreamer(Context, std::move(MAB), std::move(OW), std::move(CE)),
      CurSymbol(nullptr) {
  if (Context.getTargetOptions().MCIncrementalLinkerCompatible)
    getWriter().setIncrementalLinkerCompatible(true);
}

WinCOFFObjectWriter &MCWinCOFFStreamer::getWriter() {
  return static_cast<WinCOFFObjectWriter &>(getAssembler().getWriter());
}

void MCWinCOFFStreamer::initSections(const MCSubtargetInfo &STI) {
  // FIXME: this is identical to the ELF one.
  // This emulates the same behavior of GNU as. This makes it easier
  // to compare the output as the major sections are in the same order.
  switchSection(getContext().getObjectFileInfo()->getTextSection());
  emitCodeAlignment(Align(4), STI);

  switchSection(getContext().getObjectFileInfo()->getDataSection());
  emitCodeAlignment(Align(4), STI);

  switchSection(getContext().getObjectFileInfo()->getBSSSection());
  emitCodeAlignment(Align(4), STI);

  switchSection(getContext().getObjectFileInfo()->getTextSection());
}

void MCWinCOFFStreamer::changeSection(MCSection *Section, uint32_t Subsection) {
  MCObjectStreamer::changeSection(Section, Subsection);
  // Ensure that the first and the second symbols relative to the section are
  // the section symbol and the COMDAT symbol.
  getAssembler().registerSymbol(*Section->getBeginSymbol());
  if (auto *Sym =
          static_cast<const MCSectionCOFF *>(Section)->getCOMDATSymbol())
    getAssembler().registerSymbol(*Sym);
}

void MCWinCOFFStreamer::emitLabel(MCSymbol *S, SMLoc Loc) {
  auto *Symbol = static_cast<MCSymbolCOFF *>(S);
  MCObjectStreamer::emitLabel(Symbol, Loc);
}

void MCWinCOFFStreamer::emitCVLocDirective(unsigned FunctionId,
                                           unsigned FileNo, unsigned Line,
                                           unsigned Column, bool PrologueEnd,
                                           bool IsStmt, StringRef FileName,
                                           SMLoc Loc) {
  SaveAndRestore Line(LineLabel, true);
  MCObjectStreamer::emitCVLocDirective(FunctionId, FileNo, Line, Column,
                                       PrologueEnd, IsStmt, FileName, Loc);
}

bool MCWinCOFFStreamer::emitSymbolAttribute(MCSymbol *S,
                                            MCSymbolAttr Attribute) {
  auto *Symbol = static_cast<MCSymbolCOFF *>(S);

  // An object for Windows Itanium or NT-POSIX states a symbol's visibility,
  // and what tells a link whether an image exports a definition, in the
  // symbol's entry. Stating either gives the symbol no entry: a declaration
  // that nothing refers to has none, as on ELF.
  uint16_t Visibility = 0, Mask = COFF::SymbolVisibilityMask;
  switch (Attribute) {
  default:
    break;
  case MCSA_Hidden:
    Visibility = COFF::SymbolVisibilityHidden;
    break;
  case MCSA_Protected:
    Visibility = COFF::SymbolVisibilityProtected;
    break;
  case MCSA_Exported:
    Visibility = Mask = COFF::SymbolExported;
    break;
  case MCSA_WeakDefAutoPrivate:
    Visibility = Mask = COFF::SymbolLinkOnce;
    break;
  case MCSA_ELF_TypeGnuUniqueObject:
    Visibility = Mask = COFF::SymbolUnique;
    break;
  }
  if (Visibility &&
      getContext().getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment()) {
    Symbol->setVisibility(Visibility, Mask);
    return true;
  }

  getAssembler().registerSymbol(*Symbol);

  switch (Attribute) {
  default: return false;
  case MCSA_WeakReference:
  case MCSA_Weak:
    Symbol->setWeakExternalCharacteristics(COFF::IMAGE_WEAK_EXTERN_SEARCH_ALIAS);
    Symbol->setExternal(true);
    break;
  case MCSA_WeakDefinition:
    // GNU as's form of a weak definition.
    Symbol->setWeakExternalCharacteristics(
        COFF::IMAGE_WEAK_EXTERN_SEARCH_NOLIBRARY);
    Symbol->setExternal(true);
    break;
  case MCSA_WeakAntiDep:
    Symbol->setWeakExternalCharacteristics(COFF::IMAGE_WEAK_EXTERN_ANTI_DEPENDENCY);
    Symbol->setExternal(true);
    Symbol->setIsWeakExternal(true);
    break;
  case MCSA_Global:
    Symbol->setExternal(true);
    break;
  case MCSA_AltEntry:
    llvm_unreachable("COFF doesn't support the .alt_entry attribute");
  }

  return true;
}

void MCWinCOFFStreamer::emitSymbolDesc(MCSymbol *Symbol, unsigned DescValue) {
  llvm_unreachable("not implemented");
}

void MCWinCOFFStreamer::beginCOFFSymbolDef(MCSymbol const *S) {
  if (CurSymbol)
    Error("starting a new symbol definition without completing the "
          "previous one");
  CurSymbol = static_cast<MCSymbolCOFF *>(const_cast<MCSymbol *>(S));
}

void MCWinCOFFStreamer::emitCOFFSymbolStorageClass(int StorageClass) {
  if (!CurSymbol) {
    Error("storage class specified outside of symbol definition");
    return;
  }

  if (StorageClass & ~COFF::SSC_Invalid) {
    Error("storage class value '" + Twine(StorageClass) +
               "' out of range");
    return;
  }

  getAssembler().registerSymbol(*CurSymbol);
  static_cast<MCSymbolCOFF *>(CurSymbol)->setClass((uint16_t)StorageClass);
}

void MCWinCOFFStreamer::emitCOFFSymbolType(int Type) {
  if (!CurSymbol) {
    Error("symbol type specified outside of a symbol definition");
    return;
  }

  if (Type & ~0xffff) {
    Error("type value '" + Twine(Type) + "' out of range");
    return;
  }

  getAssembler().registerSymbol(*CurSymbol);
  static_cast<const MCSymbolCOFF *>(CurSymbol)->setType((uint16_t)Type);
}

void MCWinCOFFStreamer::endCOFFSymbolDef() {
  if (!CurSymbol)
    Error("ending symbol definition without starting one");
  CurSymbol = nullptr;
}

void MCWinCOFFStreamer::emitELFSize(MCSymbol *Symbol, const MCExpr *Value) {
  if (getContext().getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment())
    static_cast<MCSymbolCOFF *>(Symbol)->setSize(Value);
}

void MCWinCOFFStreamer::emitCOFFSafeSEH(MCSymbol const *Symbol) {
  // SafeSEH is a feature specific to 32-bit x86.  It does not exist (and is
  // unnecessary) on all platforms which use table-based exception dispatch.
  if (getContext().getTargetTriple().getArch() != Triple::x86)
    return;

  auto *CSymbol = static_cast<const MCSymbolCOFF *>(Symbol);
  if (CSymbol->isSafeSEH())
    return;

  MCSection *SXData = getContext().getObjectFileInfo()->getSXDataSection();
  pushSection();
  switchSection(SXData);
  SXData->ensureMinAlignment(Align(4));

  newSpecialFragment<MCSymbolIdFragment>(Symbol);
  getAssembler().registerSymbol(*Symbol);
  CSymbol->setIsSafeSEH();

  // The Microsoft linker requires that the symbol type of a handler be
  // function. Go ahead and oblige it here.
  CSymbol->setType(COFF::IMAGE_SYM_DTYPE_FUNCTION
                   << COFF::SCT_COMPLEX_TYPE_SHIFT);
  popSection();
}

void MCWinCOFFStreamer::emitCOFFLinkFact(const MCSymbol *Symbol, uint64_t Tag,
                                         ArrayRef<const MCExpr *> Operands) {
  // A fact names its symbols by their index in the symbol table.
  getAssembler().registerSymbol(*Symbol);
  for (const MCExpr *Operand : Operands)
    visitUsedExpr(*Operand);
  getWriter().LinkFacts.push_back(
      {Symbol, Tag, {Operands.begin(), Operands.end()}});
}

void MCWinCOFFStreamer::emitCOFFSiteFact(uint64_t Fact, uint64_t Value) {
  // Two facts the assembler states, once checked, in a relocation's type.
  if (Fact == COFF::SiteFactOnlyNextReads) {
    OnlyNextReads = true;
    return;
  }
  if (Fact == COFF::SiteFactIndexedRead) {
    if (FusedSite.Offset && FusedSite.Use == COFF::FusedUse::Access)
      FusedSite.IndexedRead = true;
    else
      getContext().reportError(FusedSite.Offset ? FusedSite.Loc : SMLoc(),
                               "site fact 9 is of no fused access");
    return;
  }
  // The marker of a fused site is a label that moves with the site.
  MCValue Site;
  const MCSymbol *At = nullptr;
  int Slot = getWriter().SiteFacts.size();
  if (!FusedSite.Offset) {
    MCSymbol *Here = getContext().createTempSymbol();
    emitLabel(Here);
    At = Here;
  } else if (FusedSite.Offset->evaluateAsRelocatable(Site, nullptr) &&
             !Site.getSubSym() && !Site.getConstant()) {
    At = Site.getAddSym();
    // The instruction of the site states the rest of each value.
    if (Fact == COFF::SiteFactIndex) {
      Value &= 15 | COFF::SiteFactViaFirst;
      FusedSite.Index = Value;
      FusedSite.IndexFact = Slot;
    } else if (Fact == COFF::SiteFactThreadPointer) {
      Value &= 31;
      FusedSite.ThreadPointer = Value;
      FusedSite.ThreadPointerFact = Slot;
    }
    // A value a record chain derived leaves the marker to its reader.
    uint64_t Code = Value & ~COFF::SiteFactViaFirst;
    bool IsDerived = Fact == COFF::SiteFactIndex &&
                     FusedSite.Use == COFF::FusedUse::Index &&
                     Code >= COFF::SiteFactIndexPlace &&
                     Code <= COFF::SiteFactIndexForm;
    if (IsDerived)
      DerivedSites.push_back(FusedSite);
    else if (Behind.Offset)
      reportMisplacedFusedSite();
    if (IsDerived || Behind.Offset) {
      FusedSite = Behind;
      Behind.Offset = nullptr;
    }
  }
  if (At)
    getWriter().SiteFacts.push_back({At, Fact, Value});
  else
    getContext().reportError(FusedSite.Loc,
                             "site fact is of a marker that is at no label");
}

void MCWinCOFFStreamer::emitCOFFSymbolIndex(MCSymbol const *Symbol) {
  MCSection *Sec = getCurrentSectionOnly();
  Sec->ensureMinAlignment(Align(4));

  newSpecialFragment<MCSymbolIdFragment>(Symbol);
  getAssembler().registerSymbol(*Symbol);
}

void MCWinCOFFStreamer::emitCOFFSectionIndex(const MCSymbol *Symbol) {
  visitUsedSymbol(*Symbol);
  const MCSymbolRefExpr *SRE = MCSymbolRefExpr::create(Symbol, getContext());
  ensureHeadroom(2);
  addFixup(SRE, FK_SecRel_2);
  appendContents(2, 0);
}

void MCWinCOFFStreamer::emitCOFFSecRel32(const MCSymbol *Symbol,
                                         uint64_t Offset) {
  visitUsedSymbol(*Symbol);
  // Create Symbol A for the relocation relative reference.
  const MCExpr *MCE = MCSymbolRefExpr::create(Symbol, getContext());
  // Add the constant offset, if given.
  if (Offset)
    MCE = MCBinaryExpr::createAdd(
        MCE, MCConstantExpr::create(Offset, getContext()), getContext());
  ensureHeadroom(4);
  addFixup(MCE, FK_SecRel_4);
  // Emit 4 bytes (zeros) to the object file.
  appendContents(4, 0);
}

void MCWinCOFFStreamer::emitCOFFImgRel32(const MCSymbol *Symbol,
                                         int64_t Offset) {
  visitUsedSymbol(*Symbol);
  // Create Symbol A for the relocation relative reference.
  const MCExpr *MCE = MCSymbolRefExpr::create(
      Symbol, MCSymbolRefExpr::VK_COFF_IMGREL32, getContext());
  // Add the constant offset, if given.
  if (Offset)
    MCE = MCBinaryExpr::createAdd(
        MCE, MCConstantExpr::create(Offset, getContext()), getContext());
  ensureHeadroom(4);
  addFixup(MCE, FK_Data_4);
  // Emit 4 bytes (zeros) to the object file.
  appendContents(4, 0);
}

void MCWinCOFFStreamer::emitCOFFSecNumber(MCSymbol const *Symbol) {
  visitUsedSymbol(*Symbol);
  // Create Symbol for section number.
  const MCExpr *MCE = MCCOFFSectionNumberTargetExpr::create(
      *Symbol, this->getWriter(), getContext());
  ensureHeadroom(4);
  addFixup(MCE, FK_Data_4);
  // Emit 4 bytes (zeros) to the object file.
  appendContents(4, 0);
}

void MCWinCOFFStreamer::emitCOFFSecOffset(MCSymbol const *Symbol) {
  visitUsedSymbol(*Symbol);
  // Create Symbol for section offset.
  const MCExpr *MCE =
      MCCOFFSectionOffsetTargetExpr::create(*Symbol, getContext());
  ensureHeadroom(4);
  addFixup(MCE, FK_Data_4);
  // Emit 4 bytes (zeros) to the object file.
  appendContents(4, 0);
}

void MCWinCOFFStreamer::emitCommonSymbol(MCSymbol *S, uint64_t Size,
                                         Align ByteAlignment) {
  auto *Symbol = static_cast<MCSymbolCOFF *>(S);

  const Triple &T = getContext().getTargetTriple();
  if (T.isWindowsMSVCEnvironment()) {
    if (ByteAlignment > 32)
      report_fatal_error("alignment is limited to 32-bytes");

    // Round size up to alignment so that we will honor the alignment request.
    Size = std::max(Size, ByteAlignment.value());
  }

  getAssembler().registerSymbol(*Symbol);
  Symbol->setExternal(true);
  Symbol->setCommon(Size, ByteAlignment);

  if (!T.isWindowsMSVCEnvironment() && ByteAlignment > 1) {
    SmallString<128> Directive;
    raw_svector_ostream OS(Directive);
    const MCObjectFileInfo *MFI = getContext().getObjectFileInfo();

    OS << " -aligncomm:\"" << Symbol->getName() << "\","
       << Log2_32_Ceil(ByteAlignment.value());

    pushSection();
    switchSection(MFI->getDrectveSection());
    emitBytes(Directive);
    popSection();
  }
}

void MCWinCOFFStreamer::emitLocalCommonSymbol(MCSymbol *S, uint64_t Size,
                                              Align ByteAlignment) {
  auto *Symbol = static_cast<MCSymbolCOFF *>(S);

  MCSection *Section = getContext().getObjectFileInfo()->getBSSSection();
  pushSection();
  switchSection(Section);
  emitValueToAlignment(ByteAlignment, 0, 1, 0);
  emitLabel(Symbol);
  Symbol->setExternal(false);
  emitZeros(Size);
  popSection();
}

// Hack: Used by llvm-ml to implement the alias directive.
void MCWinCOFFStreamer::emitWeakReference(MCSymbol *AliasS,
                                          const MCSymbol *Symbol) {
  auto *Alias = static_cast<MCSymbolCOFF *>(AliasS);
  emitSymbolAttribute(Alias, MCSA_Weak);
  Alias->setIsWeakExternal(true);

  getAssembler().registerSymbol(*Symbol);
  Alias->setVariableValue(MCSymbolRefExpr::create(Symbol, getContext()));
}

// TODO: Implement this if you want to emit .comment section in COFF obj files.
void MCWinCOFFStreamer::emitIdent(StringRef IdentString) {
  llvm_unreachable("not implemented");
}

void MCWinCOFFStreamer::emitWinEHHandlerData(SMLoc Loc) {
  llvm_unreachable("not implemented");
}

void MCWinCOFFStreamer::emitCGProfileEntry(const MCSymbolRefExpr *From,
                                           const MCSymbolRefExpr *To,
                                           uint64_t Count) {
  // Ignore temporary symbols for now.
  if (!From->getSymbol().isTemporary() && !To->getSymbol().isTemporary())
    getWriter().getCGProfile().push_back({From, To, Count});
}

void MCWinCOFFStreamer::finalizeCGProfileEntry(const MCSymbolRefExpr *&SRE) {
  const MCSymbol *S = &SRE->getSymbol();
  if (getAssembler().registerSymbol(*S))
    static_cast<const MCSymbolCOFF *>(S)->setExternal(true);
}

static uint16_t getMachine(const MCContext &Context) {
  return Context.getTargetTriple().isX86_64() ? COFF::IMAGE_FILE_MACHINE_AMD64
                                              : COFF::IMAGE_FILE_MACHINE_ARM64;
}

// What a fused site is called, by how it reads its register.
static const char *const FusedKinds[] = {"",    "",       "call",  "jump",
                                         "add", "access", "index", "test"};

// Whether the marker at \p Offset, which \p Site receives, is a label at
// offset \p Size of \p F.
static bool isLabelAt(const MCExpr &Offset, const MCFragment *F, uint64_t Size,
                      MCValue &Site) {
  return Offset.evaluateAsRelocatable(Site, nullptr) && Site.getAddSym() &&
         !Site.getSubSym() && Site.getAddSym()->getFragment() == F &&
         Site.getAddSym()->getOffset() + Site.getConstant() == Size;
}

unsigned MCWinCOFFStreamer::addSiteForm(ArrayRef<SiteFormPiece> Pieces) {
  SmallString<32> Entry;
  raw_svector_ostream OS(Entry);
  encodeULEB128(Pieces.size(), OS);
  for (const SiteFormPiece &Piece : Pieces) {
    encodeULEB128(Piece.Tag, OS);
    if (Piece.Tag == COFF::SiteFormTail || Piece.Tag == COFF::SiteFormWordInsn)
      encodeULEB128(Piece.Operand, OS);
    else if (Piece.Tag != COFF::SiteFormBytes)
      encodeSLEB128(Piece.Operand, OS);
    if (Piece.Tag == COFF::SiteFormBytes ||
        Piece.Tag == COFF::SiteFormWordInsn) {
      encodeULEB128(Piece.Bytes.size(), OS);
      OS << Piece.Bytes;
    }
  }
  return getWriter().addSiteForm(Entry);
}

void MCWinCOFFStreamer::reportMisplacedFusedSite() {
  getContext().reportError(
      FusedSite.Loc,
      Twine("fused ") + FusedKinds[size_t(FusedSite.Use)] +
          (COFF::relocationNamesNoSymbol(getMachine(getContext()),
                                         FusedSite.Type)
               ? " is not at a "
               : " does not name a pointer at a ") +
          FusedForms[size_t(FusedSite.Use)]);
}

void MCWinCOFFStreamer::endResizableCode(MCFragment *From) {
  MCFragment *Last = getCurrentFragment();
  if (!From)
    From = Last;
  MCSection *Sec = From->getParent();
  if (!Sec->isLinkerRelaxable())
    Sec->setFirstLinkerRelaxable(From->getLayoutOrder());
  for (MCFragment *F = From; F != Last; F = F->getNext())
    F->setLinkerRelaxable();
  Last->setLinkerRelaxable();
  newFragment();
}

void MCWinCOFFStreamer::finishInstruction(bool Resizable, MCFragment *From) {
  if (SiteInsts && !--SiteInsts)
    Resizable = true;
  if (Resizable)
    endResizableCode(From);
}

void MCWinCOFFStreamer::addMarkerSizes() {
  uint16_t Machine = getMachine(getContext());
  for (const auto &Reloc : getAssembler().getRelocDirectives()) {
    MCValue At, Value;
    if (!MCII || !mc::isRelocRelocation(Reloc.Kind) ||
        !Reloc.Offset.evaluateAsRelocatable(At, nullptr) || !At.getAddSym() ||
        At.getConstant() || !At.getAddSym()->getFragment() ||
        !Reloc.Expr->evaluateAsRelocatable(Value, nullptr))
      continue;
    MCFragment &F = *At.getAddSym()->getFragment();
    uint16_t Type = getCOFFRelocType(Reloc.Kind);
    if (COFF::getRelocFamilyIndex(Type) >= 0)
      Type += Value.getConstant();
    COFF::SiteExtent Site =
        COFF::getSiteExtent(Machine, Type, Value.getConstant());
    F.setLinkerSizes(F.getLinkerGoes() + Site.Before + Site.After -
                         Site.Shortest,
                     F.getLinkerGrows() + Site.Longest - Site.Before -
                         Site.After);
  }
}

void MCWinCOFFStreamer::emitRelocDirective(const MCExpr &Offset, StringRef Name,
                                           const MCExpr *Expr, SMLoc Loc) {
  std::optional<MCFixupKind> Kind =
      getAssembler().getBackend().getFixupKind(Name);
  uint16_t Machine = getMachine(getContext());
  uint16_t Type =
      Kind && mc::isRelocRelocation(*Kind) ? getCOFFRelocType(*Kind) : 0;
  COFF::FusedUse Use =
      MCII ? COFF::getFusedMarkerUse(Machine, Type) : COFF::FusedUse::None;
  // A marker's site records it, with the type that the site's instruction
  // and unwind frame complete.
  if (Use == COFF::FusedUse::None)
    MCObjectStreamer::emitRelocDirective(Offset, Name, Expr, Loc);
  // A thread-local base is at its site, whose instructions the linker may
  // resize.
  if (MCII && Type == COFF::IMAGE_REL_LLVM_TLS_BASE) {
    MCValue Site;
    if (!isLabelAt(Offset, getCurrentFragment(), getCurFragSize(), Site))
      getContext().reportError(Loc, Name + " marks code that the linker may "
                                           "resize and is not at that code");
    else
      SiteInsts = TlsBaseInsts;
  }
  if (Use == COFF::FusedUse::None)
    return;
  MCValue At;
  if (Offset.evaluateAsRelocatable(At, nullptr) && At.getAddSym() &&
      !At.getSubSym() && !At.getConstant())
    getWriter().FusedMarkers.push_back(At.getAddSym());
  if (FusedSite.Offset && Use == COFF::FusedUse::Index && !Behind.Offset)
    Behind = FusedSite;
  else if (FusedSite.Offset)
    reportMisplacedFusedSite();
  auto *Pointer = dyn_cast_or_null<MCSymbolRefExpr>(Expr);
  FusedSite = {
      &Offset, Pointer ? &Pointer->getSymbol() : nullptr, Loc, Type, Use, Expr,
      -1};
  FusedSite.Order = MarkerCount++;
}

void MCWinCOFFStreamer::selectFusedIndex(const MCInst &Inst,
                                         COFF::FusedUse &Use,
                                         unsigned &RegOp) const {
  if (!FusedSite.Offset || FusedSite.Use != COFF::FusedUse::Index)
    return;
  int Word = FusedSite.Index & ~int(COFF::SiteFactViaFirst);
  if (Word == 0)
    Use = Use == COFF::FusedUse::Access ? COFF::FusedUse::Index
                                        : COFF::FusedUse::None;
  else if (!COFF::getTlsRecordWordSize(Word))
    Use = COFF::FusedUse::None;
  else if (Use == COFF::FusedUse::Index &&
           !(FusedSite.Index & COFF::SiteFactViaFirst))
    RegOp = COFF::getFusedIndexOperand(Inst, RegOp);
}

// Whether \p Inst reads the register of its operand \p RegOp in that operand
// alone, or as a test in the two it tests against each other.
static bool readsFusedRegisterOnce(const MCInst &Inst, const MCInstrDesc &Desc,
                                   const MCRegisterInfo &MRI,
                                   COFF::FusedUse Use, unsigned RegOp) {
  MCRegister Reg = Inst.getOperand(RegOp).getReg();
  if (any_of(Desc.implicit_uses(), [&](MCPhysReg Implicit) {
        return MRI.regsOverlap(Implicit, Reg);
      }))
    return false;
  for (unsigned I = Desc.getNumDefs(), E = Inst.getNumOperands(); I != E; ++I)
    if (I != RegOp && (Use != COFF::FusedUse::Test || I != RegOp + 1) &&
        Inst.getOperand(I).isReg() && Inst.getOperand(I).getReg() &&
        MRI.regsOverlap(Inst.getOperand(I).getReg(), Reg))
      return false;
  return true;
}

// The linker rewrites a fused site as its type says, so each is checked
// against the instructions the run shows; what wrote a register before the
// run began rests on whoever states the type.
MCSymbol *MCWinCOFFStreamer::checkFused(const MCInst &Inst,
                                        const MCSubtargetInfo &STI,
                                        COFF::FusedUse Use, unsigned RegOp,
                                        const MCSymbol *Load, bool IsRead,
                                        bool Tail) {
  const MCRegisterInfo &MRI = *getContext().getRegisterInfo();
  MCSymbol *Marker = nullptr;
  const MCSymbol *WordOf = nullptr;
  if (RunSection != getCurrentSection())
    RunWrites.clear();
  RunSection = getCurrentSection();
  const MCInstrDesc &Desc = MCII->get(Inst.getOpcode());
  Reads.clear();
  Writes.clear();
  for (unsigned I = 0, E = Inst.getNumOperands(); I != E; ++I)
    if (Inst.getOperand(I).isReg() && Inst.getOperand(I).getReg())
      (I < Desc.getNumDefs() ? Writes : Reads)
          .push_back(Inst.getOperand(I).getReg());
  Reads.append(Desc.implicit_uses().begin(), Desc.implicit_uses().end());
  Writes.append(Desc.implicit_defs().begin(), Desc.implicit_defs().end());
  // Where a marker is, which must be a label at the instruction.
  MCValue At;
  // A reader of a value a record chain derived reads it in its first register
  // source where the code says ViaFirst, and otherwise in its second or only
  // one; it holds what the chain derived from the marker's pointer, or for
  // the place, the form and the key a word that an index or an access through
  // that pointer loaded. What it writes the chain derived as well.
  if (Behind.Offset) {
    reportMisplacedFusedSite();
    Behind.Offset = nullptr;
  }
  const MCSymbol *DerivedFrom = nullptr, *OffsetOf = nullptr;
  SmallVector<MCRegister, 2> Marked;
  uint16_t Machine = getMachine(getContext());
  // The markers of the instruction, in their order, each with the type its
  // instruction gives it and what the instruction states of its facts.
  struct Stated {
    PendingMarker Site;
    FusedSiteForm Form;
  };
  SmallVector<Stated, 3> Sites;
  for (const PendingMarker &Site : DerivedSites) {
    SmallVector<unsigned, 3> Sources;
    for (unsigned I = Desc.getNumDefs(), E = Inst.getNumOperands(); I != E; ++I)
      if (Inst.getOperand(I).isReg() && Inst.getOperand(I).getReg())
        Sources.push_back(I);
    uint64_t Code = Site.Index & ~COFF::SiteFactViaFirst;
    bool First = Site.Index & COFF::SiteFactViaFirst;
    if (!isLabelAt(*Site.Offset, getCurrentFragment(), getCurFragSize(),
                   At) ||
        !Site.Pointer || Sources.empty()) {
      getContext().reportError(Site.Loc, "fused index of a derived value is "
                                         "not at an instruction that reads "
                                         "it");
      Sites.push_back({Site, {Site.Type}});
      continue;
    }
    unsigned Source = Sources[First || Sources.size() == 1 ? 0 : 1];
    MCRegister Reg = Inst.getOperand(Source).getReg();
    Sites.push_back({Site, getFusedSiteForm(Inst, STI, Site, Source)});
    if (any_of(MRI.regunits(Reg), [&](MCRegUnit Unit) {
          auto Write = RunWrites.find(static_cast<unsigned>(Unit));
          return Write != RunWrites.end() && !MRI.isArtificialRegUnit(Unit) &&
                 (Write->second.getPointer() != Site.Pointer ||
                  (Write->second.getInt() != Derived &&
                   (Code == COFF::SiteFactIndexBase ||
                    Code == COFF::SiteFactIndexWide ||
                    Write->second.getInt() != Word)));
        }))
      getContext().reportError(Site.Loc,
                               Twine("fused index reads ") + MRI.getName(Reg) +
                                   ", which no record chain of '" +
                                   Site.Pointer->getName() + "' derived");
    Marked.push_back(Reg);
    // The linker may resize the instruction, or delete it with its chain.
    SiteInsts = 1;
    if (!DerivedFrom || Code != COFF::SiteFactIndexKey)
      DerivedFrom = Site.Pointer;
    getWriter().LinkRecordsFlags |= COFF::LinkRecordsFusedChecked;
  }
  DerivedSites.clear();
  // A fused site begins at its marker, reads its register as the marker's
  // type says, in one operand only, but a test against itself, and reads
  // there what a load of the marker's pointer last wrote, which only an
  // access may read through a copy, and an index a word through one.
  if (FusedSite.Offset) {
    MCRegister Reg = Use != COFF::FusedUse::None
                         ? Inst.getOperand(RegOp).getReg()
                         : MCRegister();
    bool IsSite = Use == FusedSite.Use &&
                  readsFusedRegisterOnce(Inst, Desc, MRI, Use, RegOp);
    const char *Kind = FusedKinds[size_t(FusedSite.Use)];
    bool Here =
        (FusedSite.Pointer ||
         COFF::relocationNamesNoSymbol(Machine, FusedSite.Type)) &&
        isLabelAt(*FusedSite.Offset, getCurrentFragment(), getCurFragSize(),
                  At);
    if (Here && !At.getConstant())
      Marker = const_cast<MCSymbol *>(At.getAddSym());
    // A marker that names no symbol is its target's to record, with the
    // index its site gives.
    FusedSiteForm Form{FusedSite.Type};
    if (Here && IsSite)
      Form = getFusedSiteForm(Inst, STI, FusedSite, RegOp);
    if (FusedSite.Use == COFF::FusedUse::Jump)
      Form.Type = IsSite && Tail ? COFF::IMAGE_REL_LLVM_FUSED_JUMP_TAIL
                                 : COFF::IMAGE_REL_LLVM_FUSED_JUMP;
    if (!COFF::relocationNamesNoSymbol(Machine, FusedSite.Type))
      Sites.push_back({FusedSite, Form});
    if (!Here || !IsSite)
      reportMisplacedFusedSite();
    else if (FusedSite.Pointer &&
             any_of(MRI.regunits(Reg), [&](MCRegUnit Unit) {
               // A write of a register's low half writes all of it.
               auto Write = RunWrites.find(static_cast<unsigned>(Unit));
               if (Write == RunWrites.end() || MRI.isArtificialRegUnit(Unit))
                 return false;
               const MCSymbol *Pointer = Write->second.getPointer();
               switch (Write->second.getInt()) {
               case Loaded:
                 return Use == COFF::FusedUse::Index ||
                        Pointer != FusedSite.Pointer;
               case Copied:
                 return Use != COFF::FusedUse::Access ||
                        (Pointer && Pointer != FusedSite.Pointer);
               case Word:
                 return Use != COFF::FusedUse::Index ||
                        Pointer != FusedSite.Pointer;
               case Derived:
                 return true;
               }
               llvm_unreachable("a register holds a pointer in four ways");
             }))
      getContext().reportError(
          FusedSite.Loc, Twine("fused ") + Kind + " reads " + MRI.getName(Reg) +
                             ", which no load of '" +
                             FusedSite.Pointer->getName() + "' last wrote");
    if (Here && IsSite) {
      // An access, and an index of the place word's address, load a word of
      // what the pointer names (the place, on ARM64 the form beside it, or
      // the loader's TLS index); an index of an offset may read the base.
      int SiteWord = FusedSite.Index & ~int(COFF::SiteFactViaFirst);
      if (Use == COFF::FusedUse::Access ||
          (Use == COFF::FusedUse::Index && SiteWord == 0))
        WordOf = FusedSite.Pointer;
      if (Use == COFF::FusedUse::Index &&
          COFF::getTlsRecordWordSize(SiteWord) == 4)
        OffsetOf = FusedSite.Pointer;
      // The linker may resize a site of one instruction with it.
      if (Use != COFF::FusedUse::Jump &&
          COFF::relocationMayResizeCode(
              Machine, Form.Type,
              FusedSite.Pointer ? FusedSite.Pointer->getName() : ""))
        SiteInsts = 1;
    }
    FusedSite.Offset = nullptr;
    getWriter().LinkRecordsFlags |= COFF::LinkRecordsFusedChecked;
  }
  // The markers are relocations in the order assembly stated them. One of a
  // family names its number in its addend. The fact of a fused index states
  // its step of a record chain: the second marker of one pointer at an
  // instruction states only that; the first of two is the chain's select;
  // and the instruction tells the steps that read one value apart.
  stable_sort(Sites, [](const Stated &A, const Stated &B) {
    return A.Site.Order < B.Site.Order;
  });
  for (size_t I = 0, E = Sites.size(); I != E; ++I) {
    const PendingMarker &Site = Sites[I].Site;
    const FusedSiteForm &Form = Sites[I].Form;
    uint16_t Family = COFF::getRelocFamily(Form.Type);
    const MCExpr *Expr = Site.Expr;
    if (Expr && Form.Type != Family)
      Expr = MCBinaryExpr::createAdd(
          Expr, MCConstantExpr::create(Form.Type - Family, getContext()),
          getContext(), Site.Loc);
    MCObjectStreamer::emitRelocDirective(
        *Site.Offset, COFF::getLLVMRelocName(Machine, Family), Expr, Site.Loc);
    MCValue At;
    if (!Form.FormFacts.empty() &&
        Site.Offset->evaluateAsRelocatable(At, nullptr) && At.getAddSym())
      for (uint64_t Value : Form.FormFacts)
        getWriter().SiteFacts.push_back(
            {At.getAddSym(), COFF::SiteFactForm, Value});
    if (Site.IndexFact >= 0) {
      unsigned Code = Site.Index & 15, Refine = 0;
      if (Code <= COFF::SiteFactIndexForm) {
        // Whether the marker before this one, and the one after it, is a
        // fused index of the same pointer.
        bool HasPrev = I && Sites[I - 1].Site.IndexFact >= 0 &&
                       Sites[I - 1].Site.Pointer == Site.Pointer;
        bool HasNext = I + 1 != E && Sites[I + 1].Site.IndexFact >= 0 &&
                       Sites[I + 1].Site.Pointer == Site.Pointer;
        if (HasPrev)
          Refine = 3;
        else if (Code > COFF::SiteFactIndexPlace && HasNext)
          Refine = 2;
        else if (Code != COFF::SiteFactIndexBase &&
                 Code != COFF::SiteFactIndexForm)
          Refine = Form.SecondStep;
      }
      getWriter().SiteFacts[Site.IndexFact].Value =
          Site.Index | Refine << COFF::SiteFactIndexStepShift | Form.IndexBits;
    }
    if (Site.ThreadPointerFact >= 0)
      getWriter().SiteFacts[Site.ThreadPointerFact].Value =
          Site.ThreadPointer | Form.ThreadPointerBits;
  }
  if (IsRead)
    getWriter().LinkRecordsFlags |= COFF::LinkRecordsFusedChecked;
  // Every reader of a value a record chain derived says so: one marker for
  // each value, but the base that an index of an offset reads. A write of a
  // register's low half writes all of it.
  for (MCRegister Reg : Reads) {
    if (is_contained(Marked, Reg))
      continue;
    for (MCRegUnit Unit : MRI.regunits(Reg)) {
      auto Write = RunWrites.find(static_cast<unsigned>(Unit));
      if (Write == RunWrites.end() || MRI.isArtificialRegUnit(Unit) ||
          Write->second.getInt() != Derived ||
          Write->second.getPointer() == OffsetOf)
        continue;
      getContext().reportError(Inst.getLoc(),
                               Twine("instruction reads ") + MRI.getName(Reg) +
                                   ", which a record chain of '" +
                                   Write->second.getPointer()->getName() +
                                   "' derived, with no fused index of it");
      break;
    }
  }
  // A copy holds what every unit of its source does, and a marked access
  // writes a word of what its pointer names.
  Held Holds(Load, Loaded);
  if (WordOf)
    Holds = {WordOf, Word};
  if (DerivedFrom)
    Holds = {DerivedFrom, Derived};
  if (Use == COFF::FusedUse::Copy && !DerivedFrom) {
    bool First = true;
    for (MCRegUnit Unit : MRI.regunits(Inst.getOperand(RegOp).getReg())) {
      if (MRI.isArtificialRegUnit(Unit))
        continue;
      auto Write = RunWrites.find(static_cast<unsigned>(Unit));
      Held From = Write == RunWrites.end()      ? Held(nullptr, Copied)
                  : !Write->second.getPointer() ? Held(nullptr, Loaded)
                  : Write->second.getInt() == Word
                      ? Write->second
                      : Held(Write->second.getPointer(), Copied);
      Holds = First || From == Holds ? From : Held(nullptr, Loaded);
      First = false;
    }
  }
  // A write of a constant register, a compare's on ARM64, holds nothing, nor
  // does an implicit one.
  if (Desc.isCall() || Desc.isBarrier() || Desc.isTrap())
    RunWrites.clear();
  else
    for (MCRegister Reg : Writes)
      if (!MRI.isConstant(Reg))
        for (MCRegUnit Unit : MRI.regunits(Reg))
          RunWrites[static_cast<unsigned>(Unit)] =
              Desc.hasImplicitDefOfPhysReg(Reg) ? Held() : Holds;
  return Marker;
}

// COFF has no symbol versions: the versioned name is an external alias of
// the symbol, which a linker may export under it, and which an object for
// Windows Itanium or NT-POSIX states. "@@@" is the default version of a
// symbol the object defines, "@@".
void MCWinCOFFStreamer::emitELFSymverDirective(const MCSymbol *OriginalSym,
                                               StringRef Name, bool) {
  size_t Default = Name.find("@@@");
  auto *Alias = static_cast<MCSymbolCOFF *>(getContext().getOrCreateSymbol(
      Default == StringRef::npos
          ? Twine(Name)
          : Name.take_front(Default) + Name.substr(Default + 1)));
  emitAssignment(Alias, MCSymbolRefExpr::create(OriginalSym, getContext()));
  emitSymbolAttribute(Alias, MCSA_Global);
  if (getContext().getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment())
    Alias->setVisibility(COFF::SymbolNamedExport, COFF::SymbolNamedExport);
  Symvers.push_back(OriginalSym);
}

void MCWinCOFFStreamer::finishImpl() {
  if (FusedSite.Offset)
    reportMisplacedFusedSite();
  // An alias of an undefined symbol would be an undefined symbol of the
  // versioned name, which nothing defines.
  for (const MCSymbol *Sym : Symvers)
    if (Sym->isUndefined())
      getContext().reportError(
          SMLoc(), ".symver of '" + Sym->getName() +
                       "', which this object does not define: a COFF "
                       "reference cannot name a version");
  getContext().getCVContext().finish();
  MCAssembler &Asm = getAssembler();
  if (Asm.getWriter().getEmitAddrsigSection()) {
    // Register the section.
    switchSection(Asm.getContext().getCOFFSection(".llvm_addrsig",
                                                  COFF::IMAGE_SCN_LNK_REMOVE));
  }
  if (getContext().getTargetTriple().isWindowsItaniumOrNTPOSIXEnvironment()) {
    // An object for these environments carries link records, and names the
    // symbol that only a linker which reads them defines.
    switchSection(getContext().getObjectFileInfo()->getDrectveSection());
    emitBytes(" /INCLUDE:__llvm_link_records_v1");
    // It states the owned thread-local model, by its runtime and the
    // revision of its constants, of which an image has one.
    emitBytes(getContext().getTargetTriple().isWindowsNTPOSIXEnvironment()
                  ? " /FAILIFMISMATCH:_TLS_MODEL=ntposix.1"
                  : " /FAILIFMISMATCH:_TLS_MODEL=wincrt.1");
    switchSection(Asm.getContext().getCOFFSection(".llvm_link_records",
                                                  COFF::IMAGE_SCN_LNK_INFO));
    // Register the tables of address-taken functions and import pointers,
    // which the writer fills from the object's relocations.
    const MCObjectFileInfo *OFI = getContext().getObjectFileInfo();
    for (MCSection *Table : {OFI->getGFIDsSection(), OFI->getGIATsSection()}) {
      switchSection(Table);
      Table->ensureMinAlignment(Align(4));
    }
  }
  if (!Asm.getWriter().getCGProfile().empty()) {
    for (auto &E : Asm.getWriter().getCGProfile()) {
      finalizeCGProfileEntry(E.From);
      finalizeCGProfileEntry(E.To);
    }
    switchSection(Asm.getContext().getCOFFSection(".llvm.call-graph-profile",
                                                  COFF::IMAGE_SCN_LNK_REMOVE));
  }
  // A section the linker may not resize is laid out as one.
  for (MCSection &Sec : Asm)
    if (getWriter().keepsSize(Sec, false))
      Sec.setFirstLinkerRelaxable(-1u);

  MCObjectStreamer::finishImpl();
}

void MCWinCOFFStreamer::Error(const Twine &Msg) const {
  getContext().reportError(SMLoc(), Msg);
}
