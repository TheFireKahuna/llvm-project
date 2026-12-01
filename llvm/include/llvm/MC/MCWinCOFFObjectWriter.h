//===- llvm/MC/MCWinCOFFObjectWriter.h - Win COFF Object Writer -*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_MC_MCWINCOFFOBJECTWRITER_H
#define LLVM_MC_MCWINCOFFOBJECTWRITER_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/MapVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/ADT/StringMap.h"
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
/// A machine's own types take the first literal kinds; the types from 0x8000
/// up take the last 256, which no x86-64 or AArch64 ELF type reaches: one
/// below 0x8080 the first 128 and a family the rest, its fixup's constant
/// stating which of the family's numbers it is.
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

/// The COFF relocation type, from 0x8000 up, that states the instruction at
/// a field whose fixup kind is that type, as a code emitter gives one for
/// Windows Itanium and NT-POSIX; 0 for any other kind.
constexpr uint16_t getCOFFSiteType(MCFixupKind Kind) {
  return Kind >> 15 ? Kind : 0;
}

/// The fixup kind of the LLVM type that .reloc names as \p Name on
/// \p Machine: a marker or a thread-local base, which the assembler checks.
/// The instruction states every other LLVM type.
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

  /// A fact of the SiteFacts group, of the first relocation at a label.
  struct SiteFact {
    const MCSymbol *At;
    uint64_t Fact, Value;
  };
  std::vector<SiteFact> SiteFacts;
  /// The labels of the fused markers in order, by which markers at one offset
  /// are told apart.
  std::vector<const MCSymbol *> FusedMarkers;
  /// The SiteForms group's entries as they are written, and their index.
  SmallString<0> SiteForms;
  StringMap<unsigned> SiteFormIndex;
  /// The index of the SiteForms entry \p Entry, an encoded form.
  unsigned addSiteForm(StringRef Entry);

  /// A span: the offset of its field, its COFF::SpanKind and operand.
  struct Span {
    uint32_t Offset;
    unsigned Kind;
    int64_t Operand;
  };
  /// The spans by the section of their fields and the section they measure.
  MapVector<std::pair<const MCSection *, const MCSection *>,
            SmallVector<Span, 0>>
      Spans;
  /// States the field of \p Fixup in \p F as a span over \p Code.
  void addSpan(const MCFragment &F, const MCFixup &Fixup, const MCSection &Code,
               unsigned Kind, int64_t Operand = 0);
  /// The COFF::SpanJump32 op of the jump that ends a fragment, where the
  /// instruction does not state it: one with a one-byte distance only, and a
  /// jmp that the jcc rel8 directly before it jumps over, the two being one
  /// jump. A jmp through a pointer that such a jcc jumps over is here too,
  /// and an ARM64 b that the branch of a short reach directly before it
  /// jumps over, by SpanOpPair plus that branch's op.
  DenseMap<const MCFragment *, unsigned> SpanJumpOps;

  /// A jump that ends a fragment of a section the linker may resize, to a
  /// point of that section: the distance its field holds; the bytes it loses
  /// as its shortest form; the operand of its SpanJump32 span where the
  /// linker chooses its form; the bits of the distance its shortest form
  /// holds; whether it has that form; and whether it is the linker's
  /// whatever its distance.
  struct SectionJump {
    MCFragment *F;
    const MCSymbol *To;
    int64_t Value, Own;
    unsigned Operand, Reach;
    bool Short, Always, Stated = false;
  };
  /// Decides, once the layout is done, which of a section's \p Jumps are the
  /// linker's: one in its shortest form is final where it holds with every
  /// site between it and its target at its longest and all padding the
  /// linker redoes at its most, and one in a longer form where the shortest
  /// would not hold with every site between at its shortest. A jump that is
  /// the linker's counts as a site between the points of the others, so the
  /// sites are the least fixed point. Adds the sizes of each such jump to
  /// its fragment, and leaves the fragments of the rest the assembler's.
  void stateJumps(MutableArrayRef<SectionJump> Jumps);

  /// Of a section with loops that a cache line keeps: the places 0, 16, 32
  /// and 48 bytes into a line (bits 0 to 3) the assembler bars it from, and
  /// each loop the linker bars by. The rest is a layout pass's: the last loop
  /// alignment met, the most places the loops listed bar, the last loop's end.
  struct LinePlace {
    uint8_t Places = 0;
    SmallVector<std::pair<uint32_t, uint8_t>, 0> Loops;
    unsigned Order = 0, Most = 0;
    uint64_t End = 0;
  };
  DenseMap<const MCSection *, LinePlace> LinePlaces;

  /// Sections with a value that depends on their layout and that no
  /// relocation states, which the linker may not resize.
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
