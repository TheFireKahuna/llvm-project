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
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCDirectives.h"
#include "llvm/MC/MCInstrInfo.h"
#include "llvm/MC/MCObjectStreamer.h"

namespace llvm {

class MCAsmBackend;
class MCContext;
class MCCodeEmitter;
class MCInst;
class MCRegisterInfo;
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
    MovingSections.clear();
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
  void emitCOFFSwitchTable(const MCSymbol *Branch, const MCSymbol *Table,
                           const MCSymbol *Base, uint64_t Count, uint64_t Type,
                           const MCSymbol *Load, uint64_t Flags) override;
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

  /// Returns whether \p Inst, which \p Desc describes, reads the register of
  /// its operand \p RegOp in that operand alone, or as a test in the two it
  /// tests against each other, as a fused site of \p Use does.
  static bool readsFusedRegisterOnce(const MCInst &Inst,
                                     const MCInstrDesc &Desc,
                                     const MCRegisterInfo &MRI,
                                     COFF::FusedUse Use, unsigned RegOp);

protected:
  MCSymbol *CurSymbol;

  /// The symbols that .symver gave a versioned name, which the object has to
  /// define.
  SmallVector<const MCSymbol *, 0> Symvers;

  /// A Windows Itanium or NT-POSIX object's fused relocation types are checked
  /// against its instructions, whose descriptions these are, with what the
  /// target calls the instruction of a fused site, by how it reads its
  /// register.
  std::unique_ptr<const MCInstrInfo> MCII;
  StringRef FusedForms[size_t(COFF::FusedUse::Test) + 1];
  /// What each register unit that the current run wrote holds: the pointer a
  /// load of one read, or null, as the load wrote it, as a copy of the
  /// register that the load wrote, or as a word that a marked access through
  /// that register loaded or a copy of one, or as a value that a record chain
  /// derived from that pointer: what an index of the place word's address or
  /// a reader of such a value wrote. A copy of what the run did not write holds
  /// any pointer. A run is the instructions of one section since the last that
  /// execution does not fall through.
  enum HeldAs { Loaded, Copied, Word, Derived };
  using Held = PointerIntPair<const MCSymbol *, 2, HeldAs>;
  DenseMap<unsigned, Held> RunWrites;
  MCSectionSubPair RunSection;
  /// The marker of a fused site, until the instruction of its site is
  /// emitted, with how that reads its register. Its relocation is recorded
  /// with its site, which gives its type what the instruction's form and its
  /// unwind frame state, and Expr is the pointer it names.
  /// Index is what COFF::SiteFactIndex states of the site, or -1, and
  /// ThreadPointer COFF::SiteFactThreadPointer's register, or -1; IndexFact
  /// and ThreadPointerFact are where the object writer holds those facts.
  /// IndexedRead is COFF::SiteFactIndexedRead, and Order the marker's place
  /// among the object's. A marker of
  /// a derived value that follows another at its instruction waits in Behind
  /// for its fact, which hands it to DerivedSites.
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
  /// instruction reads, each with its pointer and SiteFactIndex's code as
  /// its Index. Such an instruction is of any form, and may carry another
  /// marker.
  SmallVector<PendingMarker, 2> DerivedSites;
  unsigned MarkerCount = 0;
  /// Assembly stated COFF::SiteFactOnlyNextReads of the next instruction.
  bool OnlyNextReads = false;

  /// What a target states of the instruction at a fused marker: the marker's
  /// type, and the bits of its COFF::SiteFactIndex and
  /// COFF::SiteFactThreadPointer values beyond what assembly states. At a
  /// fused index of a record chain's value, SecondStep says that the
  /// instruction is the second of the two steps that read such a value: of
  /// the place word's address the test of the form and not the load of the
  /// place, of the place the load of the wide word and not the forming of the
  /// base, and of the wide word or the key the decoding and not the rotation.
  struct FusedSiteForm {
    uint16_t Type;
    uint64_t IndexBits = 0;
    uint64_t ThreadPointerBits = 0;
    bool SecondStep = false;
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

  /// The instructions still to come of the site at a marker of code that the
  /// linker may resize, and the instructions of a thread-local base's site.
  unsigned SiteInsts = 0;
  unsigned TlsBaseInsts = 0;
  /// The sections with a site after which the linker moves the code, as
  /// COFF::relocationMovesCode says.
  SmallPtrSet<const MCSection *, 0> MovingSections;
  /// Ends the current fragment as code the linker may resize, as an
  /// instruction with a linker-relaxable fixup ends it, so that the assembler
  /// resolves no distance across it. The fragments from \p From on hold the
  /// code where padding came between.
  void endResizableCode(MCFragment *From = nullptr);
  /// A target calls this once it has emitted an instruction, which began in
  /// \p From. \p Resizable says that the linker may resize it or the site it
  /// ends.
  void finishInstruction(bool Resizable, MCFragment *From = nullptr);

  void reportMisplacedFusedSite();
  /// Checks the fused relocation types against \p Inst, which is emitted
  /// next for \p STI. \p Use says how it reads the register of its operand
  /// \p RegOp in the form of a fused site, as the target describes one, which
  /// the pending marker is to state. \p Load is the pointer it loads whole
  /// into the register it writes, and \p IsRead says that it does as a fused
  /// read. \p Tail says that the linker may delete a jump there once it has
  /// made it direct, which makes a fused jump a FUSED_JUMP_TAIL.
  /// Returns the label that is the pending marker where the site begins at
  /// \p Inst, which a target may move with the site.
  MCSymbol *checkFused(const MCInst &Inst, const MCSubtargetInfo &STI,
                       COFF::FusedUse Use, unsigned RegOp, const MCSymbol *Load,
                       bool IsRead, bool Tail = false);
  /// Before checkFused, where a fused index is pending: the index of the
  /// address of the TLS index is the access through it, and any other reads
  /// the first or the second of the registers that \p Inst adds, as its
  /// fact says.
  void selectFusedIndex(const MCInst &Inst, COFF::FusedUse &Use,
                        unsigned &RegOp) const;

  void finalizeCGProfileEntry(const MCSymbolRefExpr *&S);

private:
  void Error(const Twine &Msg) const;
};

} // end namespace llvm

#endif // LLVM_MC_MCWINCOFFSTREAMER_H
