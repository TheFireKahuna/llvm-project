//===- llvm/MC/MCWinCOFFObjectWriter.h - Win COFF Object Writer -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_MC_MCWINCOFFOBJECTWRITER_H
#define LLVM_MC_MCWINCOFFOBJECTWRITER_H

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/MC/MCFixup.h"
#include "llvm/MC/MCObjectWriter.h"
#include <memory>

namespace llvm {

class MCAsmBackend;
class MCContext;
class MCFixup;
class MCValue;
class raw_pwrite_stream;

/// The fixup kind that states COFF relocation type \p Type, as .reloc does.
/// A machine's own types take the first literal kinds. The types from 0x8000
/// up take the last 256, which no ELF type of x86-64 or AArch64 reaches, so
/// that code shared with ELF never takes one of its kinds for one of them:
/// a type below 0x8080 one of the first 128 and a family, by its first
/// number, one of the rest. A fixup of a family's kind states which of the
/// family's numbers it is in its value's constant.
constexpr MCFixupKind getCOFFRelocFixupKind(unsigned Type) {
  if (!(Type >> 15))
    return FirstLiteralRelocationKind + (Type & 0xFF);
  int Family = COFF::getRelocFamilyIndex(Type);
  return FK_NONE - 0x100 + (Family < 0 ? Type & 0x7F : 0x80 + Family);
}

/// The COFF relocation type a literal fixup kind states, a family's first.
constexpr unsigned getCOFFRelocType(MCFixupKind Kind) {
  if (Kind < FK_NONE - 0x100)
    return Kind - FirstLiteralRelocationKind;
  unsigned Slot = Kind - (FK_NONE - 0x100);
  return Slot < 0x80 ? 0x8000 | Slot : COFF::RelocFamilies[Slot - 0x80].Base;
}

/// The fixup kind of the type of LLVM's own that .reloc names as \p Name in
/// an object for \p Machine: a marker, whose instruction the assembler
/// checks, or a thread-local base, whose form the writer checks. The
/// instruction states every other such type, which .reloc does not name.
inline std::optional<MCFixupKind> getCOFFMarkerFixupKind(uint16_t Machine,
                                                         StringRef Name) {
  uint16_t Type = COFF::getLLVMRelocType(Machine, Name);
  if (Type == COFF::IMAGE_REL_LLVM_TLS_BASE ||
      COFF::getFusedMarkerUse(Machine, Type) != COFF::FusedUse::None)
    return getCOFFRelocFixupKind(Type);
  return std::nullopt;
}

class MCWinCOFFObjectTargetWriter : public MCObjectTargetWriter {
  virtual void anchor();

  const unsigned Machine;

protected:
  MCWinCOFFObjectTargetWriter(unsigned Machine_);

public:
  ~MCWinCOFFObjectTargetWriter() override = default;

  Triple::ObjectFormatType getFormat() const override { return Triple::COFF; }
  static bool classof(const MCObjectTargetWriter *W) {
    return W->getFormat() == Triple::COFF;
  }

  unsigned getMachine() const { return Machine; }
  virtual unsigned getRelocType(MCContext &Ctx, const MCValue &Target,
                                const MCFixup &Fixup, bool IsCrossSection,
                                const MCAsmBackend &MAB) const = 0;
  virtual bool recordRelocation(const MCFixup &) const { return true; }
};

class WinCOFFWriter;

class WinCOFFObjectWriter final : public MCObjectWriter {
  friend class WinCOFFWriter;

  std::unique_ptr<MCWinCOFFObjectTargetWriter> TargetObjectWriter;
  std::unique_ptr<WinCOFFWriter> ObjWriter, DwoWriter;
  bool IncrementalLinkerCompatible = false;

public:
  /// A fact that the Symbols group of the object's link records states.
  struct LinkFact {
    const MCSymbol *Symbol;
    uint64_t Tag;
    SmallVector<const MCExpr *, 2> Operands;
  };
  std::vector<LinkFact> LinkFacts;
  /// The flags of the object's link records.
  uint64_t LinkRecordsFlags = 0;

  /// A fact that the SiteFacts group of the object's link records states of
  /// the first relocation at or after a label.
  struct SiteFact {
    const MCSymbol *At;
    uint64_t Fact, Value;
  };
  std::vector<SiteFact> SiteFacts;
  /// The labels of the fused markers, in order: markers at one offset are the
  /// fused relocations there in that order, each stating its own facts.
  std::vector<const MCSymbol *> FusedMarkers;
  /// The fields, each by its fragment and its offset there, of the ARM64
  /// adds whose relocation types state that the instruction after them
  /// alone reads them (COFF::getFoldType).
  DenseSet<std::pair<const MCFragment *, uint32_t>> FoldedParts;

  /// A dispatch through a jump table that the Sections group of the object's
  /// link records states: its branch, table, base and load, and the count and
  /// type of the table's entries.
  struct SwitchTable {
    const MCSymbol *Symbols[4];
    uint64_t Count, Type, Flags;
  };
  std::vector<SwitchTable> SwitchTables;

  /// A value that the Spans group of the object's link records states: the
  /// offset of its field, its COFF::SpanKind and that kind's operand.
  struct Span {
    uint32_t Offset;
    unsigned Kind;
    int64_t Operand;
  };
  /// The spans by the section of their fields and the code section they
  /// depend on. A code section with a list of its own fields is one the
  /// linker only compacts: no label or relocation states a value in or of it
  /// that a span can.
  MapVector<std::pair<const MCSection *, const MCSection *>,
            SmallVector<Span, 0>>
      Spans;
  bool statesSpans(const MCSection &Sec) const;
  /// States the field of \p Fixup in \p F as a span over \p Code.
  void addSpan(const MCFragment &F, const MCFixup &Fixup, const MCSection &Code,
               unsigned Kind, int64_t Operand = 0);

  /// What the Sections group states of a section with loops that a cache
  /// line is to keep: the places 0, 16, 32 and 48 bytes into a line, as bits
  /// 0 to 3, that the assembler bars it from, and the offset and size of each
  /// loop the linker bars by. The rest is a layout pass's: the last alignment
  /// of a loop it met, the most places the loops listed bar, and the end of
  /// the last loop kept.
  struct LinePlace {
    uint8_t Places = 0;
    SmallVector<std::pair<uint32_t, uint8_t>, 0> Loops;
    unsigned Order = 0, Most = 0;
    uint64_t End = 0;
  };
  DenseMap<const MCSection *, LinePlace> LinePlaces;

  /// Sections with a value that depends on their layout and that no
  /// relocation states. The link records do not list them as resizable.
  SmallPtrSet<const MCSection *, 0> FixedSizeSections;
  /// Whether the linker may not resize \p Sec, which it otherwise may, as
  /// far as is known before layout or, with \p Laid, after it.
  bool keepsSize(const MCSection &Sec, bool Laid) const;

  WinCOFFObjectWriter(std::unique_ptr<MCWinCOFFObjectTargetWriter> MOTW,
                      raw_pwrite_stream &OS);
  WinCOFFObjectWriter(std::unique_ptr<MCWinCOFFObjectTargetWriter> MOTW,
                      raw_pwrite_stream &OS, raw_pwrite_stream &DwoOS);

  // MCObjectWriter interface implementation.
  void reset() override;
  void setAssembler(MCAssembler *Asm) override;
  void setIncrementalLinkerCompatible(bool Value) {
    IncrementalLinkerCompatible = Value;
  }
  void executePostLayoutBinding() override;
  bool isSymbolRefDifferenceFullyResolvedImpl(const MCSymbol &SymA,
                                              const MCFragment &FB, bool InSet,
                                              bool IsPCRel) const override;
  void recordRelocation(const MCFragment &F, const MCFixup &Fixup,
                        MCValue Target, uint64_t &FixedValue) override;
  uint64_t writeObject() override;
  int getSectionNumber(const MCSection &Section) const;
};

/// Construct a new Win COFF writer instance.
///
/// \param MOTW - The target specific WinCOFF writer subclass.
/// \param OS - The stream to write to.
/// \returns The constructed object writer.
LLVM_ABI std::unique_ptr<MCObjectWriter>
createWinCOFFObjectWriter(std::unique_ptr<MCWinCOFFObjectTargetWriter> MOTW,
                          raw_pwrite_stream &OS);

LLVM_ABI std::unique_ptr<MCObjectWriter>
createWinCOFFDwoObjectWriter(std::unique_ptr<MCWinCOFFObjectTargetWriter> MOTW,
                             raw_pwrite_stream &OS, raw_pwrite_stream &DwoOS);
} // end namespace llvm

#endif // LLVM_MC_MCWINCOFFOBJECTWRITER_H
