//===- MCWinCOFFStreamer.h - COFF Object File Interface ---------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_MC_MCWINCOFFSTREAMER_H
#define LLVM_MC_MCWINCOFFSTREAMER_H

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
    Markers.clear();
    Labels = 0;
    Prev = {};
    JumpsOver = false;
    OnlyNextReads = false;
    Dead = 0;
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
  /// object's fused relocation types are completed.
  std::unique_ptr<const MCInstrInfo> MCII;
  /// A marker, from its .reloc until the next instruction, which completes
  /// its type and at whose start it becomes a fixup: a fused site's, or a
  /// thread-local base's. Expr is the pointer it names; Index and
  /// ThreadPointer are what COFF::SiteFactIndex and
  /// COFF::SiteFactThreadPointer state, or -1; Facts are the rest stated of
  /// it.
  struct PendingMarker {
    const MCSymbol *Pointer;
    SMLoc Loc;
    uint16_t Type;
    COFF::FusedUse Use;
    const MCExpr *Expr;
    int Index = -1;
    int ThreadPointer = -1;
    bool IndexedRead = false;
    SmallVector<std::pair<uint64_t, uint64_t>, 1> Facts;
  };
  /// The markers of the next instruction, in the order assembly stated them.
  SmallVector<PendingMarker, 2> Markers;
  /// Assembly stated COFF::SiteFactOnlyNextReads of the next instruction.
  bool OnlyNextReads = false;
  /// What assembly stated dead at the next instruction (COFF::SiteFactDead).
  uint32_t Dead = 0;
  /// A label emitted now is that of a line of debug information, which
  /// nothing jumps to: one a line directive emits, and any that the emission
  /// of an instruction does.
  bool LineLabel = false;

  /// What a target states of the instruction at a fused marker: the marker's
  /// type, what a type that names no symbol holds in its index, and the bits
  /// of its COFF::SiteFactIndex and COFF::SiteFactThreadPointer values beyond
  /// what assembly states. SecondStep says that a record chain's instruction
  /// is the second of the two steps that read one value; FormFacts are the
  /// marker's COFF::SiteFactForm values.
  struct FusedSiteForm {
    uint16_t Type;
    uint32_t Number = 0;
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

  /// The instructions still to come of a thread-local base's site.
  unsigned SiteInsts = 0;
  /// Ends the current fragment as code the linker may resize, so that the
  /// assembler resolves no distance across it; with padding between, the code
  /// begins in \p From.
  void endResizableCode(MCFragment *From = nullptr);
  /// Where the current instruction began, the fixups of its fragment and the
  /// site facts then, whether it directly follows the last, and whether a
  /// label that something may jump to is between them.
  MCFragment *BeginFrag = nullptr;
  unsigned BeginFixups = 0, BeginFacts = 0;
  bool Follows = false, Labeled = false;
  /// Such labels since the last instruction, but those of markers.
  unsigned Labels = 0;
  /// The last instruction, with which the next one directly after it may be
  /// a pair: its last fixup, the relocation type that fixup states, the
  /// register it writes, and whether assembly stated that the next alone
  /// reads that register. A target's pairs are read from the type.
  struct {
    MCFragment *Frag = nullptr;
    unsigned Fixup = 0;
    uint16_t Type = 0;
    MCRegister Reg;
    bool OnlyNextReads = false;
  } Prev;
  /// Assembly stated COFF::SiteFactJumpOver of the next instruction.
  bool JumpsOver = false;
  /// The JUMP number of the conditional that the jmp or b emitted next is one
  /// jump with, as assembly stated, or 0.
  unsigned takeJumpOver();
  /// A target calls this before it emits an instruction, and
  /// finishInstruction once it has emitted \p Inst. \p Resizable says that
  /// the instruction ends a pair the linker may resize, which began in
  /// \p From.
  void beginInstruction();
  void finishInstruction(const MCInst &Inst, bool Resizable,
                         MCFragment *From = nullptr);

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

  void reportMisplacedFusedSite(const PendingMarker &Site);
  /// Completes the types of the markers from \p Inst, just emitted at
  /// \p Offset of \p F, which reads the register of operand \p RegOp as
  /// \p Use, is a fused read with \p IsRead, and with \p Tail is a jump the
  /// linker may delete once direct; and makes each a fixup there.
  void checkFused(const MCInst &Inst, const MCSubtargetInfo &STI,
                  COFF::FusedUse Use, unsigned RegOp, bool IsRead, bool Tail,
                  MCFragment &F, uint64_t Offset);
  /// The marker of the next instruction's own site, if it has one: a fused
  /// one whose fact names no value a record chain derived.
  const PendingMarker *getFusedSite() const;
  /// Before checkFused: a fused index of the TLS index's address is the
  /// access through it, and any other reads the register of the two that
  /// \p Inst adds that its fact names.
  void selectFusedIndex(const MCInst &Inst, COFF::FusedUse &Use,
                        unsigned &RegOp) const;

  void finalizeCGProfileEntry(const MCSymbolRefExpr *&S);

private:
  void Error(const Twine &Msg) const;
};

} // end namespace llvm

#endif // LLVM_MC_MCWINCOFFSTREAMER_H
