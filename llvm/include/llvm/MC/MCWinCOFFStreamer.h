//===- MCWinCOFFStreamer.h - COFF Object File Interface ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_MC_MCWINCOFFSTREAMER_H
#define LLVM_MC_MCWINCOFFSTREAMER_H

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/PointerIntPair.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCDirectives.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectStreamer.h"

namespace llvm {

class MCAsmBackend;
class MCContext;
class MCCodeEmitter;
class MCInst;
class MCSection;
class MCSubtargetInfo;
class MCSymbol;
class StringRef;
class WinCOFFObjectWriter;
class raw_pwrite_stream;

class LLVM_ABI MCWinCOFFStreamer : public MCObjectStreamer {
public:
  MCWinCOFFStreamer(MCContext &Context, std::unique_ptr<MCAsmBackend> MAB,
                    std::unique_ptr<MCCodeEmitter> CE,
                    std::unique_ptr<MCObjectWriter> OW);

  /// state management
  void reset() override {
    CurSymbol = nullptr;
    RunWrites.clear();
    FusedSite.Offset = Behind.Offset = nullptr;
    DerivedSites.clear();
    OnlyNextReads = false;
    MarkerCount = 0;
    Symvers.clear();
    MCObjectStreamer::reset();
  }

  WinCOFFObjectWriter &getWriter();

  /// \name MCStreamer interface
  /// \{

  void initSections(const MCSubtargetInfo &STI) override;
  void changeSection(MCSection *Section, uint32_t Subsection = 0) override;
  void emitLabel(MCSymbol *Symbol, SMLoc Loc = SMLoc()) override;
  void emitCVLocDirective(unsigned FunctionId, unsigned FileNo, unsigned Line,
                          unsigned Column, bool PrologueEnd, bool IsStmt,
                          StringRef FileName, SMLoc Loc) override;
  bool emitSymbolAttribute(MCSymbol *Symbol, MCSymbolAttr Attribute) override;
  void emitSymbolDesc(MCSymbol *Symbol, unsigned DescValue) override;
  void beginCOFFSymbolDef(MCSymbol const *Symbol) override;
  void emitCOFFSymbolStorageClass(int StorageClass) override;
  void emitCOFFSymbolType(int Type) override;
  void endCOFFSymbolDef() override;
  void emitCOFFSafeSEH(MCSymbol const *Symbol) override;
  void emitELFSize(MCSymbol *Symbol, const MCExpr *Value) override;
  void emitCOFFLinkFact(const MCSymbol *Symbol, uint64_t Tag,
                        ArrayRef<const MCExpr *> Operands) override;
  void emitCOFFSiteFact(uint64_t Fact, uint64_t Value) override;
  void emitCOFFSymbolIndex(MCSymbol const *Symbol) override;
  void emitCOFFSectionIndex(MCSymbol const *Symbol) override;
  void emitCOFFSecRel32(MCSymbol const *Symbol, uint64_t Offset) override;
  void emitCOFFImgRel32(MCSymbol const *Symbol, int64_t Offset) override;
  void emitCOFFSecNumber(MCSymbol const *Symbol) override;
  void emitCOFFSecOffset(MCSymbol const *Symbol) override;
  void emitCommonSymbol(MCSymbol *Symbol, uint64_t Size,
                        Align ByteAlignment) override;
  void emitLocalCommonSymbol(MCSymbol *Symbol, uint64_t Size,
                             Align ByteAlignment) override;
  void emitWeakReference(MCSymbol *Alias, const MCSymbol *Symbol) override;
  void emitELFSymverDirective(const MCSymbol *OriginalSym, StringRef Name,
                              bool KeepOriginalSym) override;
  void emitIdent(StringRef IdentString) override;
  void emitRelocDirective(const MCExpr &Offset, StringRef Name,
                          const MCExpr *Expr, SMLoc Loc = {}) override;
  void emitWinEHHandlerData(SMLoc Loc) override;
  void emitCGProfileEntry(const MCSymbolRefExpr *From,
                          const MCSymbolRefExpr *To, uint64_t Count) override;
  void finishImpl() override;

  /// \}

protected:
  MCSymbol *CurSymbol;

  /// The symbols that .symver gave a versioned name, which the object has to
  /// define.
  SmallVector<const MCSymbol *, 0> Symvers;

  /// The instruction descriptions against which a Windows Itanium or NT-POSIX
  /// object's fused relocation types are checked, and the target's name for
  /// the instruction of a fused site of each use.
  std::unique_ptr<const MCInstrInfo> MCII;
  StringRef FusedForms[size_t(COFF::FusedUse::Test) + 1];
  /// What each register unit that the current run wrote holds: the pointer a
  /// load read (or null), as loaded, as a copy, as a word that a marked access
  /// through it loaded, or as a value a record chain derived from it. A copy
  /// of what the run did not write holds any pointer. A run is the
  /// instructions of one section since the last one that does not fall
  /// through.
  enum HeldAs { Loaded, Copied, Word, Derived };
  using Held = PointerIntPair<const MCSymbol *, 2, HeldAs>;
  DenseMap<unsigned, Held> RunWrites;
  MCSectionSubPair RunSection;
  /// The registers that the instruction checkFused last saw reads, in its
  /// operands and implicitly, and writes, which a target's scan of what is
  /// dead at a site reads as well.
  SmallVector<MCRegister, 4> Reads, Writes;
  /// The marker of a fused site until its instruction is emitted, which
  /// completes its type. Expr is the pointer it names; Index and
  /// ThreadPointer are what COFF::SiteFactIndex and
  /// COFF::SiteFactThreadPointer state, or -1, and IndexFact and
  /// ThreadPointerFact where the writer holds those facts; Order is its place
  /// among the object's markers. A marker of a derived value behind another
  /// at one instruction waits in Behind for its fact.
  struct PendingMarker {
    const MCExpr *Offset = nullptr;
    const MCSymbol *Pointer;
    SMLoc Loc;
    uint16_t Type;
    COFF::FusedUse Use;
    const MCExpr *Expr;
    int Index;
    int ThreadPointer = -1;
    int IndexFact = -1, ThreadPointerFact = -1;
    bool IndexedRead = false;
    unsigned Order = 0;
  } FusedSite, Behind;
  /// The markers of the values a record chain derived that the next
  /// instruction, of any form, reads.
  SmallVector<PendingMarker, 2> DerivedSites;
  unsigned MarkerCount = 0;
  /// Assembly stated COFF::SiteFactOnlyNextReads of the next instruction.
  bool OnlyNextReads = false;
  /// A label emitted now is that of a line of debug information, which
  /// nothing jumps to: one a line directive emits, and any that the emission
  /// of an instruction does.
  bool LineLabel = false;

  /// What a target states of the instruction at a fused marker: the marker's
  /// type, and the bits of its COFF::SiteFactIndex and
  /// COFF::SiteFactThreadPointer values beyond what assembly states.
  /// SecondStep says that a record chain's instruction is the second of the
  /// two steps that read one value; FormFacts are the marker's
  /// COFF::SiteFactForm values.
  struct FusedSiteForm {
    uint16_t Type;
    uint64_t IndexBits = 0;
    uint64_t ThreadPointerBits = 0;
    bool SecondStep = false;
    SmallVector<uint64_t, 1> FormFacts;
  };
  /// Returns what \p Inst, which is emitted next for \p STI and reads the
  /// register of \p Site's pointer in its operand \p RegOp, states of the
  /// site.
  virtual FusedSiteForm getFusedSiteForm(const MCInst &Inst,
                                         const MCSubtargetInfo &STI,
                                         const PendingMarker &Site,
                                         unsigned RegOp) {
    return {Site.Type};
  }

  /// The instructions still to come of a resizable site, and the number in a
  /// thread-local base's site.
  unsigned SiteInsts = 0;
  unsigned TlsBaseInsts = 0;
  /// Ends the current fragment as code the linker may resize, so that the
  /// assembler resolves no distance across it; with padding between, the code
  /// begins in \p From.
  void endResizableCode(MCFragment *From = nullptr);
  /// A target calls this once it has emitted an instruction, which began in
  /// \p From. \p Resizable says that the linker may resize it or the site it
  /// ends.
  void finishInstruction(bool Resizable, MCFragment *From = nullptr);
  /// Gives the fragment of each marker that .reloc states the bytes the
  /// linker may take from and add to its site, which is the instruction the
  /// marker marks and ends the fragment: .reloc places the marker itself
  /// only once the layout is done.
  void addMarkerSizes();

  /// A piece of a SiteForms entry: a COFF::SiteFormPiece, its operand (a
  /// field's displacement, a count, or a relocation type) and its bytes.
  struct SiteFormPiece {
    uint64_t Tag;
    int64_t Operand;
    StringRef Bytes;
  };
  /// The index of the SiteForms entry of \p Pieces, the code the linker
  /// writes in the place of a site's instructions.
  unsigned addSiteForm(ArrayRef<SiteFormPiece> Pieces);

  void reportMisplacedFusedSite();
  /// Checks the fused relocation types against \p Inst, emitted next, which
  /// reads the register of operand \p RegOp as \p Use, loads \p Load whole
  /// (as a fused read with \p IsRead), and with \p Tail is a jump the linker
  /// may delete once direct. Returns the pending marker's label where the
  /// site begins at \p Inst, which a target may move with the site.
  MCSymbol *checkFused(const MCInst &Inst, const MCSubtargetInfo &STI,
                       COFF::FusedUse Use, unsigned RegOp, const MCSymbol *Load,
                       bool IsRead, bool Tail = false);
  /// Before checkFused: a pending fused index of the TLS index's address is
  /// the access through it, and any other reads the register of the two that
  /// \p Inst adds that its fact names.
  void selectFusedIndex(const MCInst &Inst, COFF::FusedUse &Use,
                        unsigned &RegOp) const;

  void finalizeCGProfileEntry(const MCSymbolRefExpr *&S);

private:
  void Error(const Twine &Msg) const;
};

} // end namespace llvm

#endif // LLVM_MC_MCWINCOFFSTREAMER_H
