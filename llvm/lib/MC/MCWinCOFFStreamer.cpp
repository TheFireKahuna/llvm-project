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
#include "llvm/Support/SaveAndRestore.h"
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
  Labels += !LineLabel;
  MCObjectStreamer::emitLabel(Symbol, Loc);
}

void MCWinCOFFStreamer::emitCVLocDirective(unsigned FunctionId, unsigned FileNo,
                                           unsigned Line, unsigned Column,
                                           bool PrologueEnd, bool IsStmt,
                                           StringRef FileName, SMLoc Loc) {
  SaveAndRestore InLine(LineLabel, true);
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
  // Four facts the assembler states in what it writes of the next
  // instruction.
  if (Fact == COFF::SiteFactOnlyNextReads) {
    OnlyNextReads = true;
    return;
  }
  if (Fact == COFF::SiteFactDead) {
    Dead = Value;
    return;
  }
  if (Fact == COFF::SiteFactJumpOver) {
    JumpsOver = true;
    return;
  }
  // A fact stated after a marker is the marker's; any other is that of the
  // first relocation at a label here, which is no way to anything.
  PendingMarker *Site = Markers.empty() ? nullptr : &Markers.back();
  if (Fact == COFF::SiteFactIndexedRead) {
    if (Site && Site->Use == COFF::FusedUse::Access)
      Site->IndexedRead = true;
    else
      getContext().reportError(Site ? Site->Loc : SMLoc(),
                               "site fact 9 is of no fused access");
  } else if (!Site) {
    MCSymbol *Here = getContext().createTempSymbol();
    MCObjectStreamer::emitLabel(Here);
    getWriter().SiteFacts.push_back({Here, Fact, Value});
  } else if (Fact == COFF::SiteFactIndex) {
    // The instruction of the site states the rest of each value.
    Site->Index = Value & (15 | COFF::SiteFactViaFirst);
  } else if (Fact == COFF::SiteFactThreadPointer) {
    Site->ThreadPointer = Value & 31;
  } else {
    Site->Facts.push_back({Fact, Value});
  }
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

// What a fused site is called, by how it reads its register, and the
// instruction it is at on AMD64 and on ARM64.
static constexpr struct {
  const char *Kind, *AMD64, *ARM64;
} FusedForms[] = {
    {"", "", ""},
    {"", "", ""},
    {"call", "", "blr"},
    {"jump", "", "br"},
    {"add", "lea of a constant directly after the load of a pointer",
     "64-bit add of an unshifted immediate"},
    {"access", "load or store through a register alone",
     "load or store with an offset that is a number"},
    {"index", "use of the word of a record that its fact states",
     "use of the word of a record that its fact states"},
    {"test", "test of a 64-bit register against itself",
     "cbz or cbnz of a 64-bit register"}};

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

void MCWinCOFFStreamer::reportMisplacedFusedSite(const PendingMarker &Site) {
  getContext().reportError(
      Site.Loc,
      Twine("fused ") + FusedForms[size_t(Site.Use)].Kind +
          (COFF::relocationNamesNoSymbol(getMachine(getContext()), Site.Type)
               ? " is not at a "
               : " does not name a pointer at a ") +
          (getMachine(getContext()) == COFF::IMAGE_FILE_MACHINE_AMD64
               ? FusedForms[size_t(Site.Use)].AMD64
               : FusedForms[size_t(Site.Use)].ARM64));
}

void MCWinCOFFStreamer::endResizableCode(MCFragment *From) {
  MCFragment *Last = getCurrentFragment();
  if (!From)
    From = Last;
  // The code's fixups state that the linker may resize it; which of the
  // section's fragments are the linker's is decided once the section is
  // complete.
  From->getParent()->setFirstLinkerRelaxable(
      MCSection::UndecidedLinkerRelaxable);
  for (MCFragment *F = From;; F = F->getNext()) {
    for (MCFixup &Fixup : concat<MCFixup>(F->getFixups(), F->getVarFixups()))
      Fixup.setLinkerRelaxable();
    if (F == Last)
      break;
  }
  newFragment();
}

void MCWinCOFFStreamer::beginInstruction() {
  BeginFrag = getCurrentFragment();
  BeginFixups = BeginFrag->getFixups().size();
  BeginFacts = getWriter().SiteFacts.size();
  Follows = getInstEnd() == std::pair(BeginFrag, getCurFragSize());
  Labeled = std::exchange(Labels, 0);
}

void MCWinCOFFStreamer::finishInstruction(const MCInst &Inst, bool Resizable,
                                          MCFragment *From) {
  // The fixups the instruction emitted follow those its first fragment held,
  // and a fragment whose size layout chooses holds only its own. The next
  // instruction pairs with its last. It ends a site where one states a site
  // or a jump, as the writer decides once the section is complete, and where
  // forms of it are stated.
  WinCOFFObjectWriter &W = getWriter();
  Prev = {nullptr, 0, 0,
          Inst.getNumOperands() && Inst.getOperand(0).isReg()
              ? Inst.getOperand(0).getReg()
              : MCRegister(),
          std::exchange(OnlyNextReads, false)};
  for (MCFragment *F = BeginFrag;; F = F->getNext()) {
    bool Var = !F->getVarFixups().empty();
    ArrayRef<MCFixup> Fixups = Var ? F->getVarFixups() : F->getFixups();
    for (size_t I = F == BeginFrag && !Var ? BeginFixups : 0;
         I != Fixups.size(); ++I) {
      MCValue Value;
      Prev.Frag = F;
      Prev.Fixup = I;
      Prev.Type = W.getSiteType(Fixups[I], Value);
      Resizable |= Prev.Type && (W.isSite(Prev.Type, Value, *F->getParent()) ||
                                 COFF::getRelocFamily(Prev.Type) ==
                                     COFF::IMAGE_REL_LLVM_JUMP);
    }
    if (F == getCurrentFragment())
      break;
  }
  for (size_t I = BeginFacts, E = W.SiteFacts.size(); I != E; ++I)
    Resizable |= W.SiteFacts[I].Fact == COFF::SiteFactForm && W.SiteFacts[I].At;
  if (SiteInsts && !--SiteInsts)
    Resizable = true;
  if (Resizable)
    endResizableCode(From);
}

unsigned MCWinCOFFStreamer::takeJumpOver() {
  // A conditional jump may be one jump with a jmp or b directly after it: on
  // AMD64 a jcc rel8, whose two bytes the linker deletes.
  unsigned Jump = Prev.Type - COFF::IMAGE_REL_LLVM_JUMP;
  COFF::Jump J = COFF::getJump(Jump);
  return std::exchange(JumpsOver, false) && Follows &&
                 COFF::getRelocFamily(Prev.Type) ==
                     COFF::IMAGE_REL_LLVM_JUMP &&
                 J.Inverts && !J.Over &&
                 (J.Short || getMachine(getContext()) !=
                                 COFF::IMAGE_FILE_MACHINE_AMD64)
             ? Jump
             : 0;
}

void MCWinCOFFStreamer::emitRelocDirective(const MCExpr &Offset, StringRef Name,
                                           const MCExpr *Expr, SMLoc Loc) {
  std::optional<MCFixupKind> Kind =
      getAssembler().getBackend().getFixupKind(Name);
  uint16_t Type =
      Kind && mc::isRelocRelocation(*Kind) ? getCOFFRelocType(*Kind) : 0;
  COFF::FusedUse Use = COFF::getFusedMarkerUse(getMachine(getContext()), Type);
  // A marker of a fused site or a thread-local base is a fixup at the start
  // of the next instruction, which completes its type; its label is no way
  // to that instruction.
  if (!MCII ||
      (Use == COFF::FusedUse::None && Type != COFF::IMAGE_REL_LLVM_TLS_BASE))
    return MCObjectStreamer::emitRelocDirective(Offset, Name, Expr, Loc);
  MCValue At;
  if (!isLabelAt(Offset, getCurrentFragment(), getCurFragSize(), At))
    return getContext().reportError(Loc, Name + " is not at the instruction "
                                                "it marks");
  Labels -= Labels != 0;
  // The linker may resize a thread-local base's instructions, the wide form:
  // on AMD64 two loads, the rotate and the key's xor; on ARM64 the place's
  // adrp and ldr, the word's ldr, the key's adrp and ldr, and the eor.
  if (Type == COFF::IMAGE_REL_LLVM_TLS_BASE)
    SiteInsts =
        getMachine(getContext()) == COFF::IMAGE_FILE_MACHINE_AMD64 ? 4 : 6;
  if (Expr)
    visitUsedExpr(*Expr);
  auto *Pointer = dyn_cast_or_null<MCSymbolRefExpr>(Expr);
  Markers.push_back({Pointer ? &Pointer->getSymbol() : nullptr,
                     Loc,
                     Type,
                     Use,
                     Expr,
                     -1,
                     -1,
                     false,
                     {}});
}

// Whether a marker of \p Use whose fact states \p Index marks a reader of a
// value a record chain derived, which leaves the marker to that reader.
static bool readsDerived(int Index, COFF::FusedUse Use) {
  return Use == COFF::FusedUse::Index &&
         (Index & 15) >= int(COFF::SiteFactIndexPlace) &&
         (Index & 15) <= int(COFF::SiteFactIndexForm);
}

const MCWinCOFFStreamer::PendingMarker *
MCWinCOFFStreamer::getFusedSite() const {
  for (const PendingMarker &Site : Markers)
    if (Site.Use != COFF::FusedUse::None && !readsDerived(Site.Index, Site.Use))
      return &Site;
  return nullptr;
}

void MCWinCOFFStreamer::selectFusedIndex(const MCInst &Inst,
                                         COFF::FusedUse &Use,
                                         unsigned &RegOp) const {
  const PendingMarker *Site = getFusedSite();
  if (!Site || Site->Use != COFF::FusedUse::Index)
    return;
  int Word = Site->Index & ~int(COFF::SiteFactViaFirst);
  if (Word == 0)
    Use = Use == COFF::FusedUse::Access ? COFF::FusedUse::Index
                                        : COFF::FusedUse::None;
  else if (!COFF::getTlsRecordWordSize(Word))
    Use = COFF::FusedUse::None;
  else if (Use == COFF::FusedUse::Index &&
           !(Site->Index & COFF::SiteFactViaFirst))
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

// The linker rewrites a fused site as its type says, which the instruction at
// its marker completes; that the instruction reads what the marker's load
// wrote is the statement of whoever writes the marker.
void MCWinCOFFStreamer::checkFused(const MCInst &Inst,
                                   const MCSubtargetInfo &STI,
                                   COFF::FusedUse Use, unsigned RegOp,
                                   bool IsRead, bool Tail, MCFragment &F,
                                   uint64_t Offset) {
  if (IsRead)
    getWriter().LinkRecordsFlags |= COFF::LinkRecordsFusedChecked;
  if (Markers.empty())
    return;
  const MCRegisterInfo &MRI = *getContext().getRegisterInfo();
  const MCInstrDesc &Desc = MCII->get(Inst.getOpcode());
  uint16_t Machine = getMachine(getContext());
  const PendingMarker *Own = getFusedSite();
  // The markers follow the fixups of the instruction's own fields that begin
  // where it does, in the order assembly stated them.
  unsigned Fixup = partition_point(F.getFixups(),
                                   [&](const MCFixup &Field) {
                                     return Field.getOffset() <= Offset;
                                   }) -
                   F.getFixups().begin();
  SmallVector<MCFixup, 2> Fixups;
  for (size_t I = 0, E = Markers.size(); I != E; ++I) {
    PendingMarker &Site = Markers[I];
    FusedSiteForm Form{Site.Type};
    // A fused site begins at its marker, and reads its register as the
    // marker's type says, in one operand only, but a test against itself.
    bool IsSite =
        &Site == Own && Use == Site.Use &&
        (Site.Pointer || COFF::relocationNamesNoSymbol(Machine, Site.Type)) &&
        readsFusedRegisterOnce(Inst, Desc, MRI, Use, RegOp);
    if (readsDerived(Site.Index, Site.Use)) {
      // A reader of a value a record chain derived reads it in its first
      // register source where the code says ViaFirst, and otherwise in its
      // second or only one. The linker may resize the instruction, or delete
      // it with its chain.
      SmallVector<unsigned, 3> Sources;
      for (unsigned I = Desc.getNumDefs(), E = Inst.getNumOperands(); I != E;
           ++I)
        if (Inst.getOperand(I).isReg() && Inst.getOperand(I).getReg())
          Sources.push_back(I);
      bool First = Site.Index & COFF::SiteFactViaFirst;
      if (!Site.Pointer || Sources.empty())
        getContext().reportError(Site.Loc, "fused index of a derived value is "
                                           "not at an instruction that reads "
                                           "it");
      else
        Form = getFusedSiteForm(Inst, STI, Site,
                                Sources[First || Sources.size() == 1 ? 0 : 1]);
    } else if (IsSite) {
      Form = getFusedSiteForm(Inst, STI, Site, RegOp);
    } else if (Site.Use != COFF::FusedUse::None) {
      // Nothing pairs with a site that is not one.
      reportMisplacedFusedSite(Site);
      Form.Type = 0;
    }
    if (Site.Use == COFF::FusedUse::Jump)
      Form.Type = IsSite && Tail ? COFF::IMAGE_REL_LLVM_FUSED_JUMP_TAIL
                                 : COFF::IMAGE_REL_LLVM_FUSED_JUMP;
    // The fact of a fused index states its step of a record chain: the second
    // marker of one pointer at an instruction states only that; the first of
    // two is the chain's select; and the instruction tells the steps that
    // read one value apart.
    if (Site.Index >= 0) {
      COFF::IndexSite Index = COFF::getIndexSite(
          Machine, Site.Index | Form.IndexBits |
                       uint64_t(Form.SecondStep)
                           << COFF::SiteFactIndexStepShift);
      bool HasPrev = I && Markers[I - 1].Index >= 0 &&
                     Markers[I - 1].Pointer == Site.Pointer;
      bool HasNext = I + 1 != E && Markers[I + 1].Index >= 0 &&
                     Markers[I + 1].Pointer == Site.Pointer;
      if (Index.Step != COFF::ChainStep::None && HasPrev)
        Index.Step = COFF::ChainStep::Second;
      else if (Index.Step != COFF::ChainStep::None &&
               Index.Word > COFF::SiteFactIndexPlace && HasNext)
        Index.Step = COFF::ChainStep::Select;
      Site.Facts.push_back(
          {COFF::SiteFactIndex, COFF::makeIndexSite(Machine, Index)});
    }
    if (Site.ThreadPointer >= 0)
      Site.Facts.push_back({COFF::SiteFactThreadPointer,
                            Site.ThreadPointer | Form.ThreadPointerBits});
    for (uint64_t Value : Form.FormFacts)
      Site.Facts.push_back({COFF::SiteFactForm, Value});
    // A family's member is the addend of the pointer it names; a type that
    // names no symbol holds its number in its index.
    uint16_t Family = COFF::getRelocFamily(Form.Type);
    const MCExpr *Expr = MCConstantExpr::create(Form.Number, getContext());
    if (Site.Expr && !COFF::relocationNamesNoSymbol(Machine, Form.Type))
      Expr = Form.Type == Family
                 ? Site.Expr
                 : MCBinaryExpr::createAdd(
                       Site.Expr,
                       MCConstantExpr::create(Form.Type - Family, getContext()),
                       getContext(), Site.Loc);
    Fixups.push_back(
        MCFixup::create(Offset, Expr, getCOFFRelocFixupKind(Family)));
    for (auto [Fact, Value] : Site.Facts)
      getWriter().SiteFacts.push_back(
          {nullptr, Fact, Value, &F, uint32_t(Fixup + I)});
    if (Site.Use != COFF::FusedUse::None)
      getWriter().LinkRecordsFlags |= COFF::LinkRecordsFusedChecked;
  }
  F.insertRelocFixups(Fixups);
  Markers.clear();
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
  for (const PendingMarker &Site : Markers)
    reportMisplacedFusedSite(Site);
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
  // An exception table whose LEB128 fields measure code the linker resizes
  // is a section it resizes too: each LEB128 of it is the linker's, so that
  // its own lengths are spans, and the padding after the first, which the
  // linker redoes, is stated.
  // It is decided once, as code is: unless something pins it, from its first
  // LEB128 on.
  for (MCSection &Sec : Asm) {
    if (!MCII || Sec.getName() != ".xdata")
      continue;
    bool Lists = false;
    unsigned First = -1u;
    for (const MCFragment &F : Sec) {
      MCValue Value;
      if (F.getKind() != MCFragment::FT_LEB)
        continue;
      First = std::min(First, F.getLayoutOrder());
      const MCSymbol *A = F.getLEBValue().evaluateAsRelocatable(Value, nullptr)
                              ? Value.getAddSym()
                              : nullptr;
      Lists |= A && A->isInSection() && A->getSection().isLinkerRelaxable() &&
               A->getSection().isText();
    }
    if (!Lists || getWriter().keepsSize(Sec, First))
      continue;
    Sec.setFirstLinkerRelaxable(First);
    for (MCFragment &F : Sec) {
      unsigned MaxSkip = F.getAlignMaxBytesToEmit() < F.getAlignment().value()
                             ? F.getAlignMaxBytesToEmit()
                             : 0;
      if (F.getKind() == MCFragment::FT_LEB)
        F.setLinkerRelaxable();
      else if (F.getKind() == MCFragment::FT_Align &&
               F.getLayoutOrder() > First && !F.hasAlignEmitNops() &&
               !F.getAlignFill() && isUInt<12>(MaxSkip))
        getWriter().stateAlign(F, F.getAlignment(), 0, MaxSkip);
    }
  }

  MCObjectStreamer::finishImpl();
}

void MCWinCOFFStreamer::Error(const Twine &Msg) const {
  getContext().reportError(SMLoc(), Msg);
}
