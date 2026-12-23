//===- Target.cpp ---------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// What runs a machine's rows: for a site, to choose, measure and write its
// form; for a guard, to make its code and its function table entries.
//
//===----------------------------------------------------------------------===//

#include "Target.h"
#include "COFFLinkerContext.h"
#include "SymbolTable.h"
#include "Symbols.h"
#include "lld/Common/Memory.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFFSites.h"
#include "llvm/Support/Endian.h"
#include "llvm/Transforms/Utils/KCFIHash.h"

using namespace llvm;
using namespace llvm::COFF;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace lld;
using namespace lld::coff;

// The size of a row that a site decides.
static constexpr uint8_t sited = 0xff;

void Target::setRows(ArrayRef<FormRow> own) {
  // A LEB128 of n bytes holds 7n bits, which as a signed number of one bit
  // more are the values that are not negative. It is the zero of its length
  // until its section's spans are written.
  for (uint8_t n = 1; n != 6; ++n)
    for (unsigned cls : {FormClass::Uleb, FormClass::Sleb})
      rows.push_back({on(cls),
                      anyMode,
                      0,
                      uint8_t(7 * n + (cls == FormClass::Uleb)),
                      {lit(0x0080808080 >> 8 * (5 - n), n)}});
  rows.insert(rows.end(), own.begin(), own.end());
  // A row's bytes are its pieces' where each states its own.
  for (const FormRow &f : rows) {
    unsigned size = f.flags & FormRow::Stated ? sited : 0;
    for (const FormPiece &c : f.code) {
      bool reads =
          c.kind == PieceKind::Head || c.kind == PieceKind::Each ||
          c.kind == PieceKind::Own ||
          (!c.n && (c.kind == PieceKind::Keep || c.kind >= PieceKind::Op ||
                    (c.kind == PieceKind::Field && !c.x)));
      size = size == sited || reads ? sited : size + c.n;
    }
    sizes.push_back(size);
    // A guard's parts lie the bytes of one that is not the last apart.
    if ((f.classes >> FormClass::GuardPart & 1) && !(f.flags & FormRow::Last))
      partSize += size;
  }
  for (unsigned cls = 0; cls != FormClass::None; ++cls)
    for (unsigned mode = 0; mode != 8; ++mode)
      for (unsigned gated = 0; gated != 3; ++gated) {
        Rungs &l = ladders[cls][mode][gated];
        l.first = order.size();
        for (size_t k = 0; k != rows.size(); ++k)
          if ((rows[k].classes >> cls & 1) && (rows[k].modes >> mode & 1) &&
              bool(rows[k].flags & FormRow::Gated) == bool(gated) &&
              (!(rows[k].flags & FormRow::Waits) || gated == 2))
            order.push_back(k);
        l.count = order.size() - l.first;
        formed[gated] |= uint64_t(l.count != 0) << cls;
      }
}

// A site keeps the bytes it had where its section keeps its size, where it
// is none that its object's assembler ended a stretch of code with for the
// link to resize, and where it states that it keeps them. The assembler ends
// one with every jump of a section that resizes, with what its type lets the
// link resize, and with a site whose forms its object states. One that
// waits where it does not, and whose guard gives no value of its own, may
// call a guard that only waits. A LEB128 is the bytes it has. An instruction
// that holds its field has its register in its low bits; any other's is read
// where its type says it lies, of a site that overwrites it, which alone the
// link's own code may use.
Site Target::getSite(const SectionChunk &sc, size_t i,
                     const Relocation &r) const {
  const coff_relocation &rel = sc.getRelocs()[i];
  const RelocRow *row = getRelocRow(machine, r.type);
  unsigned cls = getFormClass(machine, r.type);
  bool jump = getRelocFamily(r.type) == IMAGE_REL_LLVM_JUMP;
  Symbol *named =
      sc.resizable && row && !jump ? sc.getRelocTarget(rel) : nullptr;
  auto *def = dyn_cast_or_null<Defined>(named);
  // A field of 32 bits may hold what its type says its instruction's flags
  // are and no addend.
  uint32_t field = row && row->Field == RelocField::S32 &&
                           rel.VirtualAddress + 4 <= sc.getContents().size()
                       ? support::endian::read32le(sc.getContents().data() +
                                                   rel.VirtualAddress)
                       : 0;
  bool keeps =
      !sc.resizable || !row ||
      !(jump ||
        isResizableSite(machine, r.type, field, named ? named->getName() : "",
                        !def || def->getChunk() != &sc) ||
        (cls == FormClass::Stated &&
         sc.file->getSiteFact(sc, i, SiteFactForm))) ||
      sc.file->getSiteFact(sc, i, SiteFactKeepsSize);
  unsigned gated = !r.gates ? 0 : keeps || isValueSite(r.type) ? 1 : 2;
  Site s = {&sc,     i,           row,
            r.type,  r.getMode(), uint8_t(cls),
            r.gates, keeps,       getRungs(cls, r.getMode(), gated)};
  // An ARM64 jump has its long form where it inverts, to a point of its
  // section; a thunk extends any other.
  if (machine != IMAGE_FILE_MACHINE_AMD64 &&
      getRelocFamily(r.type) == IMAGE_REL_LLVM_JUMP &&
      (!getJump(r.type - IMAGE_REL_LLVM_JUMP).Inverts || !isOwnEntry(rel)))
    s.rungs = s.rungs.take_front(1);
  if (!(formed[gated] >> cls & 1))
    return s;
  SiteExtent e = getSiteExtent(machine, r.type, rel.SymbolTableIndex);
  // A site whose type states bytes that its section lacks has no form, nor
  // has one applied against an absolute symbol, which no distance from the
  // image reaches, nor one whose symbol went with a discarded section, which
  // is reported: it stays as compiled and is applied as its type says.
  if (r.offset < e.Before || r.offset + e.After > sc.getContents().size() ||
      (r.is(Mode::Apply) && isa_and_nonnull<DefinedAbsolute>(r.sym)) ||
      (!isOwnEntry(rel) && !relocationNamesNoSymbol(machine, rel.Type) &&
       !sc.getRelocTarget(rel))) {
    s.cls = FormClass::None;
    s.rungs = ArrayRef<uint8_t>();
    return s;
  }
  ArrayRef<uint8_t> from = sc.getContents().drop_front(r.offset - e.Before);
  bool leb = cls == FormClass::Uleb || cls == FormClass::Sleb;
  s.old = from.take_front(leb ? COFF::detail::getLEB128Size(from)
                              : e.Before + e.After);
  s.before = e.Before;
  if (cls == FormClass::Stated)
    s.form = sc.file->getSiteForm(sc, i, s.mode == Mode::Direct);
  if (cls == FormClass::Tls) {
    TlsBaseSite base = getTlsBaseSite(machine, rel.SymbolTableIndex);
    s.reg[1] = base.Base;
    s.reg[2] = base.ThreadPointer;
  } else if (machine != IMAGE_FILE_MACHINE_AMD64) {
    // The register an instruction writes is in its low bits, and of the two
    // it reads the form keeps the first or the second.
    uint32_t insn = e.After ? support::endian::read32le(&s.old[e.Before]) : 0;
    s.reg[0] = s.reg[1] = insn & 31;
    s.reg[2] = insn >> (r.second ? 16 : 5) & 31;
  } else if (cls == FormClass::Record) {
    s.reg[0] = getSiteField(r.type, SiteField::Dest);
  } else if (isSiteRegFree(r.type)) {
    s.reg[0] = getSiteReg(r.type, s.old.take_front(e.Before));
  }
  return s;
}

ArrayRef<FormPiece> Target::getCode(const FormRow &f, const Site &s) const {
  if (!(f.flags & FormRow::Stated))
    return f.code;
  return s.form ? ArrayRef<FormPiece>(s.form->pieces) : ArrayRef<FormPiece>();
}

// A site that keeps its size has the first of its forms from its rung that
// fits it where code is of one width, a narrower form there being fewer
// instructions and no-operations, and else the widest that fits it; any
// other site has the one at its rung. A form that fills its site must fit
// it; one that holds tests grows, and one that an object states is of the
// object's size.
const FormRow *Target::getRow(const Site &s, unsigned rung) const {
  const FormRow *row = nullptr;
  ArrayRef<uint8_t> rungs = s.keeps ? s.rungs : s.rungs.slice(rung, 1);
  for (size_t j = 0; j != rungs.size(); ++j) {
    const FormRow &f = rows[rungs[j]];
    if (!(s.keeps || (f.flags & FormRow::Keeps)) ||
        (!(f.flags & (FormRow::Tests | FormRow::Stated)) &&
         getCodeSize(rungs[j], s) <= s.old.size())) {
      row = &f;
      if (s.keeps && oneWidth && j >= rung)
        break;
    }
  }
  return row;
}

unsigned Target::getCodeSize(size_t k, const Site &s) const {
  return sizes[k] != sited ? sizes[k] : run(getCode(rows[k], s), s, nullptr, 0);
}

unsigned Target::getSize(const Site &s, unsigned rung) const {
  uint8_t k = s.rungs[rung];
  return s.keeps || (rows[k].flags & FormRow::Keeps) ? s.old.size()
                                                     : getCodeSize(k, s);
}

unsigned Target::getReach(const Site &s, unsigned rung) const {
  uint8_t reach = rows[s.rungs[rung]].reach;
  return reach == FormRow::ByField
             ? getBranchReach(getRelocField(*s.row, s.type))
             : reach;
}

// A distance counts from where the machine counts it in the form's last
// instruction; one of a form of no bytes is that of the instruction then at
// the site's place. A constant is judged as it is, and a form that holds one
// from zero, or changes the flags, serves only a site whose object lets it.
bool Target::reaches(const Site &s, unsigned rung, uint64_t begin, int64_t to,
                     bool constant) const {
  const FormRow &f = rows[s.rungs[rung]];
  if (((f.flags & FormRow::Unsigned) && (to < 0 || !isSiteRegFree(s.type))) ||
      ((f.flags & FormRow::Clobbers) &&
       !mayPutCodeBefore(s.type,
                         support::endian::read32le(s.old.data() + s.before))))
    return false;
  unsigned reach = getReach(s, rung);
  if (!reach)
    return true;
  unsigned from = std::max<unsigned>(getSize(s, rung), reachFrom) - reachFrom;
  int64_t d = constant ? to : to - int64_t(begin + from);
  return isIntN(reach, d) &&
         isIntN(reach, d + maskTrailingOnes<uint32_t>(f.more)) &&
         !(d & maskTrailingOnes<uint32_t>(f.align));
}

// The form is run as it is written, into bytes that nothing keeps, with its
// fields noted instead of applied.
unsigned Target::getFieldOffset(const Site &s, unsigned rung) const {
  const FormRow *f = getRow(s, rung);
  SmallVector<Fixup, 8> fixups;
  SmallVector<uint8_t, 16> code(getSize(s, rung));
  FormOut o = {code.data(), 0, 0, 0, getCodeSize(f - rows.data(), s)};
  o.spare = code.size() - o.total;
  o.fixups = &fixups;
  run(getCode(*f, s), s, &o, 0);
  return fixups.front().offset;
}

// The code an object states for a site is one for its direct mode and one for
// the others.
bool Target::hasForm(Site s, Mode mode, int64_t v) const {
  if (s.cls == FormClass::Stated &&
      (mode == Mode::Direct) != (s.mode == Mode::Direct))
    s.form = s.sc->file->getSiteForm(*s.sc, s.i, mode == Mode::Direct);
  s.mode = mode;
  s.rungs = getRungs(s.cls, mode, false);
  const FormRow *f = s.rungs.empty() ? nullptr
                     : s.keeps       ? getRow(s, s.rungs.size() - 1)
                                     : &rows[s.rungs.back()];
  const SiteForm *stated = f && (f->flags & FormRow::Stated) ? s.form : nullptr;
  v += stated ? stated->added : 0;
  return f &&
         (mode != Mode::Const ||
          (isIntN(f->reach, v) &&
           !(v & maskTrailingOnes<uint64_t>(f->align))) ||
          ((f->flags & FormRow::Shifts) &&
           (isUInt<12>(v) || isShiftedUInt<12, 12>(v)))) &&
         (s.reg[1] | s.reg[2]) <= maxBaseReg &&
         (!(f->flags & FormRow::Stated) ||
          (stated && (stated->modes & bit(mode))));
}

bool Target::readsPage(unsigned cls, Mode mode) const {
  ArrayRef<uint8_t> rungs = getRungs(cls, mode, false);
  return !rungs.empty() && (rows[rungs.back()].flags & FormRow::InPage);
}

// The RVA that a fixup's field reaches: an offset into a section of code is
// where its byte lies as laid out.
uint64_t lld::coff::getFixupRVA(const Fixup &f) {
  auto *sc = dyn_cast_or_null<SectionChunk>(f.chunk);
  return f.sym     ? cast<Defined>(f.sym)->getRVA() + f.addend
         : sc      ? sc->getRVA() + mapOffset(*sc, f.addend)
         : f.chunk ? f.chunk->getRVA() + f.addend
                   : f.addend;
}

void Target::apply(const FormPiece &c, const Site &s, const FormOut &o,
                   unsigned off) const {
  Fixup f = o.to[c.to];
  f.offset = off;
  f.type = c.type ? c.type : s.type;
  f.addend += c.add;
  if (o.fixups)
    o.fixups->push_back(f);
  else if (!applyValue(machine, o.buf + off, f.type, getFixupRVA(f), o.p + off,
                       o.imageBase))
    reportRange(s, f.type, f.sym);
}

void Target::reportRange(const Site &s, uint16_t type, Symbol *sym) const {
  COFFLinkerContext &ctx = s.sc->file->symtab.ctx;
  Err(ctx) << s.sc->file << ": " << s.sc->getSectionName() << "+0x"
           << utohexstr(s.sc->getAux()->relocs[s.i].offset) << ": "
           << getRelocRow(machine, type)->Name << " relocation"
           << (sym ? " against " + toString(ctx, *sym) : std::string())
           << " is out of range";
}

unsigned lld::coff::getFormJump(const Site &s) {
  unsigned over = getJumpOver(s.type);
  return s.mode == Mode::Apply ? s.type - IMAGE_REL_LLVM_JUMP
         : over                ? makeJump(JumpShape::Flags, over - 1, JumpOver)
                               : makeJump(JumpShape::Jmp, 0);
}

unsigned Target::runRows(unsigned cls, const Site &s, const FormOut *o,
                         unsigned off, bool last) const {
  uint16_t family = getRelocFamily(s.type);
  // A guard of a load whose object states its helper register dead saves
  // none.
  bool free =
      (family == IMAGE_REL_LLVM_MEM_LOAD ||
       family == IMAGE_REL_LLVM_FUSED_READ) &&
      s.old.size() >= s.before + 4u &&
      (support::endian::read32le(s.old.data() + s.before) & LoadHelperDead);
  unsigned n = 0;
  for (uint8_t k : getRungs(cls, s.mode, false))
    if (!(rows[k].flags & (last ? FormRow::NotLast : FormRow::Last)) &&
        !(rows[k].flags & (free ? FormRow::Saves : FormRow::Frees)))
      n += o ? run(rows[k].code, s, o, off + n) : getCodeSize(k, s);
  return n;
}

unsigned Target::run(ArrayRef<FormPiece> code, const Site &s, const FormOut *o,
                     unsigned off) const {
  unsigned in = 0, n = 0, spare = o ? o->spare : 0;
  // Where the last rows that ran for each gate began, and the bytes of one
  // gate's.
  int64_t before = 0, beforeSize = 0;
  for (const FormPiece &c : code) {
    uint8_t *at = o ? o->buf + off + n : nullptr;
    unsigned m = c.n;
    switch (c.kind) {
    case PieceKind::End:
      return n;
    case PieceKind::Lit:
    case PieceKind::Imm: {
      // A value takes the place of the site's field.
      bool value = c.kind == PieceKind::Imm;
      support::ulittle64_t v(value && o ? o->to[c.to].addend + c.add : c.bits);
      if (o)
        memcpy(at, &v, m);
      in += value ? m : 0;
      break;
    }
    case PieceKind::Head:
    case PieceKind::Keep:
      m = c.kind == PieceKind::Head ? s.before - c.n - in
          : c.n                     ? c.n
                                    : s.old.size() - in;
      if (o)
        memcpy(at, s.old.data() + in, m);
      in += m;
      break;
    case PieceKind::Tail:
      if (o)
        memcpy(at, s.old.end() - c.x, m);
      break;
    case PieceKind::Field:
      // The site's own field keeps what it held, which its type adds to or
      // not; a new one holds nothing yet; and one of bytes already written
      // is applied to them.
      if (!c.type)
        m = getRelocFieldSize(s.row->Field);
      if (o) {
        if (c.type)
          memset(at, 0, m);
        else
          memcpy(at, s.old.data() + in, m);
        apply(c, s, *o, off + n - c.x);
      }
      in += m;
      break;
    case PieceKind::Fill:
      // A call takes one spare byte as its prefix and no more, and an
      // instruction takes prefixes up to the fifteen bytes one may have,
      // those after them being the code's less what is written of it.
      m = FormPad(c.x) == FormPad::CallPrefix ? spare == 1 : spare;
      spare -= m;
      if (!m)
        break;
      // A dead read that keeps its bytes is segment overrides on the
      // instruction its field states follows it, by its length and whether
      // it transfers control, where the two are at most fifteen bytes and
      // such an instruction gains no crossing of 32 bytes; else, or where
      // the field states none, one no-operation.
      if (FormPad(c.x) == FormPad::Overrides) {
        uint32_t next = support::endian::read32le(s.old.data() + s.before) & 31;
        uint64_t start = o->p + off + n;
        if (!next || m + (next >> 1) > 15 ||
            ((next & 1) && start >> 5 != (start + m) >> 5)) {
          writePadding(at, m, 15 << 5);
          break;
        }
      }
      if (FormPad(c.x) == FormPad::Nops ||
          (FormPad(c.x) == FormPad::Jump &&
           getJump(getFormJump(s)).Shape != JumpShape::Jmp) ||
          (FormPad(c.x) == FormPad::Prefixes &&
           o->total + o->spare - spare - n > 15))
        writePadding(at, m, 15 << 5);
      else
        memset(at, padBytes[c.x], m);
      break;
    case PieceKind::Each: {
      // Each gate's rows, with what they reach: the gate's own symbols, its
      // part of the site's guard, its rows of the next such piece, which
      // lie past the bytes between the two, and the end of its rows of the
      // one before.
      bool one = s.numGates == 1;
      unsigned size = runRows(c.x, s, nullptr, 0, one);
      m = s.numGates
              ? (s.numGates - 1) * size + runRows(c.x, s, nullptr, 0, true)
              : 0;
      const FormPiece *next = &c + 1;
      while (o && next != code.end() && next->kind != PieceKind::Each)
        ++next;
      unsigned there = !o ? 0
                          : n + s.numGates * size +
                                run(ArrayRef(&c + 1, next), s, nullptr, 0),
               step = !o || next == code.end()
                          ? 0
                          : runRows(next->x, s, nullptr, 0, one);
      FormOut b = o ? *o : FormOut();
      b.spare = 0;
      for (unsigned g = 0; o && g != s.numGates; ++g) {
        if (b.gates) {
          b.to[To::Thunk].sym = b.gates[g].thunk;
          b.to[To::Slot].sym = b.gates[g].slot;
          b.to[To::Ensure].sym = b.gates[g].ensure;
          b.to[To::List].chunk = b.gates[g].list;
        }
        int64_t end = n + (g + 1) * size;
        b.to[To::Part].addend = b.to[To::Guard].addend + g * partSize;
        b.to[To::Skip].addend = there + g * step - end;
        b.to[To::Back].addend = before + (g + 1) * beforeSize - end;
        runRows(c.x, s, &b, off + n + g * size, g + 1 == s.numGates);
      }
      before = n;
      beforeSize = size;
      break;
    }
    case PieceKind::Own: {
      // The widest of the forms the site has where it waits on nothing, and
      // with none, the site as its type applies it.
      static constexpr FormPiece applied[] = {head(0), field(0, 0), keep(0)};
      ArrayRef<uint8_t> rungs = getRungs(s.cls, s.mode, false);
      FormOut b = o ? *o : FormOut();
      b.spare = 0;
      m = run(rungs.empty() ? ArrayRef<FormPiece>(applied)
                            : getCode(rows[rungs.back()], s),
              s, o ? &b : nullptr, off + n);
      break;
    }
    case PieceKind::Mark:
      if (o && o->marks)
        o->marks->push_back({off + n, c.x});
      break;
    default:
      m = encode(c, in, s, o, off + n);
    }
    n += m;
  }
  return n;
}

// A site that waits reaches its guard, and what it reached before is what
// the guard was made for. A constant is a value and no place in the image.
bool Target::write(uint8_t *loc, const Site &s, uint64_t to, uint64_t p,
                   unsigned size) const {
  COFFLinkerContext &ctx = s.sc->file->symtab.ctx;
  Relocation &r = s.sc->getAux()->relocs[s.i];
  uint64_t value = getConstant(ctx, r.sym), base = ctx.config.imageBase;
  // A site in a section that the layout does not resize climbs here, where
  // its form chooses no size, to the first form that reaches as the image is
  // laid out; the sites after it, written after it, read its rung.
  bool constant = r.is(Mode::Const);
  while (oneWidth && !s.sc->getAux()->resize && r.rung + 1u < s.rungs.size() &&
         !reaches(s, r.rung, p, constant ? value : to, constant))
    ++r.rung;
  const FormRow *f = getRow(s, r.rung);
  if (!f)
    return false;
  const SymbolAux &wait = s.sc->file->symtab.getAux(r.gates ? r.sym : nullptr);
  Symbol *target = wait.guarded;
  FormOut o = {loc,
               p,
               base,
               0,
               getCodeSize(f - rows.data(), s),
               wait.gates.empty() ? nullptr : wait.gates.data()};
  assert(o.total <= size && "a form larger than the bytes laid out for it");
  o.spare = size - o.total;
  o.to[To::Guard].addend = to;
  // The second instruction of a pair that stays as compiled holds none of
  // what its adrp adds to their symbol, behind a guard as elsewhere.
  int64_t added = target && isPairSite(machine, s.type) && r.is(Mode::Apply)
                      ? s.sc->getAddend(s.sc->getRelocs()[s.i])
                      : 0;
  o.to[To::Target] = {0, 0, target, nullptr,
                      int64_t(target              ? added
                              : r.is(Mode::Const) ? value - base
                                                  : to)};
  o.to[To::Constant].addend = value;
  run(getCode(*f, s), s, &o, 0);
  return true;
}

Blob *Target::makeBlob(COFFLinkerContext &ctx, ArrayRef<unsigned> classes,
                       const Site &s, ArrayRef<FormOut> outs, StringRef section,
                       uint32_t characteristics, uint32_t align) const {
  SmallVector<Fixup, 8> fixups;
  unsigned size = 0;
  for (unsigned cls : classes)
    size += runRows(cls, s, nullptr, 0, false);
  SmallVector<uint8_t, 96> code(size);
  size = 0;
  for (auto [i, cls] : enumerate(classes)) {
    FormOut o = outs[outs.size() == 1 ? 0 : i];
    o.buf = code.data();
    o.fixups = &fixups;
    size += runRows(cls, s, &o, size, false);
  }
  return getBlob(ctx, section, characteristics, code, fixups, align);
}

// Why a site can have no guard, by Fault.
static const char *const faults[] = {
    "a delay-loaded DLL gives, in an instruction that has no room to wait "
    "for it",
    "a delay-loaded DLL gives, in an instruction that uses the stack pointer, "
    "which the link cannot guard",
    "more than five delay-loaded DLLs gives, where the flags are live, which "
    "one guard cannot test",
    "a delay-loaded DLL gives, in a function whose unwind data is neither its "
    "own nor packed, which a guard cannot extend",
};

// A guard is the rows of the class its machine names, with a function table
// entry for each stretch that unwinds in a way of its own.
Symbol *Target::makeGuard(COFFLinkerContext &ctx, const SectionChunk &sc,
                          size_t i, ArrayRef<DelayGate> gates) const {
  const uint32_t text = IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_READ |
                        IMAGE_SCN_MEM_EXECUTE,
                 rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  const Relocation &r = sc.getAux()->relocs[i];
  Site s = getSite(sc, i, r);
  SmallVector<std::pair<uint32_t, uint8_t>, 8> marks;
  SmallVector<uint8_t, 12> unwind;
  FormOut o = {};
  o.gates = gates.data();
  o.marks = &marks;
  o.to[To::Target].sym = r.sym;
  o.to[To::Site] = {0, 0, nullptr, const_cast<SectionChunk *>(&sc), r.offset};
  const FormRow *f = getRow(s, r.rung);
  unsigned cls = f ? getGuard(s, o, *f, unwind) : unsigned(Fault::NoRoom);
  // A site at a prologue's or epilogue's edge keeps its widest form.
  if (s.edge)
    sc.getAux()->relocs[i].rung = s.rungs.size() - 1;
  if (cls == FormClass::None)
    return r.sym;
  if (cls >= Fault::NoRoom) {
    Err(ctx) << sc.file << ": " << sc.getSectionName() << "+0x"
             << utohexstr(r.offset) << ": " << s.row->Name << " reaches "
             << r.sym << ", whose value the loading of "
             << faults[cls - Fault::NoRoom];
    return nullptr;
  }
  Blob *guard =
      makeBlob(ctx, cls, s, o, guardInText ? ".text" : sc.getSectionName(),
               text, codeAlign);
  // A guard that an earlier site made has its symbol and its entries.
  if (guard->sym)
    return guard->sym;
  o.marks = nullptr;
  marks.push_back({uint32_t(guard->getSize()), 0});
  for (size_t k = 0; k + 1 != marks.size(); ++k) {
    if (!marks[k].second)
      continue;
    o.to[To::Begin] = {0, 0, nullptr, guard, marks[k].first};
    o.to[To::End] = {0, 0, nullptr, guard, marks[k + 1].first};
    makeBlob(ctx, getEntry(ctx, marks[k].second, s, o, unwind), s, o, ".pdata",
             rdata, 4);
  }
  return guard->sym =
             make<DefinedSynthetic>("__delay_guard", guard, guardEntry);
}

SmallVector<uint8_t, 32> Target::getTypePrefix(const COFFLinkerContext &ctx,
                                               uint32_t type) const {
  unsigned patch = ctx.typePrefix->second * codeAlign;
  SmallVector<uint8_t, 32> prefix(12 + patch);
  write64le(prefix.data(), getTypePrefixPattern(ctx.typePrefix->first, 0));
  write32le(prefix.data() + 8, type);
  writePadding(prefix.data() + 12, patch, 1 << 5);
  return prefix;
}

Blob *Target::makeOverrideThunk(COFFLinkerContext &ctx,
                                ArrayRef<uint8_t> prefix, unsigned move,
                                Symbol *target) const {
  Site s = {};
  s.mode = isa_and_nonnull<DefinedImportData>(target) ? Mode::Indirect
                                                      : Mode::Direct;
  unsigned entry = alignTo(prefix.size(), 16),
           moves = runRows(move, s, nullptr, 0, false),
           jump =
               target ? runRows(FormClass::Override, s, nullptr, 0, false) : 0;
  // Nothing runs into the bytes before the prefix, which the image leaves
  // out.
  auto *thunk = make<Blob>(
      ctx, ".text",
      IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_READ | IMAGE_SCN_MEM_EXECUTE,
      SmallVector<uint8_t, 48>(entry + moves + jump,
                               padBytes[size_t(FormPad::Jump)]),
      16);
  uint8_t *code = thunk->data.data();
  llvm::copy(prefix, code + entry - prefix.size());
  FormOut o = {};
  o.buf = code;
  o.fixups = &thunk->fixups;
  o.to[To::Target].sym = target;
  runRows(move, s, &o, entry, false);
  if (target)
    runRows(FormClass::Override, s, &o, entry + moves, false);
  if (!prefix.empty())
    thunk->leftOut = entry - prefix.size();
  thunk->sym = make<DefinedSynthetic>("__ovr_thunk", thunk, entry);
  return thunk;
}

Defined *Target::getStandThunk(COFFLinkerContext &ctx,
                               std::optional<uint32_t> type, uint8_t drops,
                               Defined *to) const {
  Blob *&thunk = ctx.standThunks[{type, to, drops}];
  if (!thunk) {
    // Liveness does not follow a thunk to what it reaches. A System V
    // convention passes the argument after the dropped one in another
    // register.
    if (isa<DefinedRegular>(to))
      ctx.symtab.addGCRoot(to->getName());
    unsigned move = FormClass::None;
    if (drops == 2)
      move = ctx.config.tlsModel.starts_with("ntposix")
                 ? FormClass::OverrideMoveSysV
                 : FormClass::OverrideMove;
    SmallVector<uint8_t, 32> prefix;
    if (type && ctx.typePrefix)
      prefix = getTypePrefix(ctx, *type);
    thunk = makeOverrideThunk(ctx, prefix, move, to);
    ctx.blobs.push_back(thunk);
  }
  return cast<Defined>(thunk->sym);
}

// The x86-64 records are version 2, each with its epilogue: push rcx; push
// r11; sub rsp, 28h, the epilogue 10 bytes from the end; or sub rsp, 28h, the
// epilogue at the end. The ARM64 record is packed: the part's instructions, a
// frame record of 16 bytes that x29 points to, and the epilogue its mirror.
void Target::addFrameEntry(COFFLinkerContext &ctx, Blob *code, uint32_t from,
                           bool r11) const {
  static const uint8_t pushes[] = {0x02, 0x07, 0x05, 0x00, 0x08, 0x06,
                                   0x0A, 0x06, 0x07, 0x42, 0x03, 0xB0,
                                   0x01, 0x10, 0x00, 0x00};
  static const uint8_t frame[] = {0x02, 0x04, 0x03, 0x00, 0x08, 0x16,
                                  0x00, 0x06, 0x04, 0x42, 0x00, 0x00};
  const uint32_t rdata = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  uint32_t end = code->getSize();
  if (machine != IMAGE_FILE_MACHINE_AMD64) {
    static const uint8_t frameRecord[] = {0x01, 0x00, 0xe0, 0x00};
    makeUnwindEntry(ctx, code, from, toStringRef(ArrayRef(frameRecord)));
    return;
  }
  static const uint8_t entry[12] = {};
  Blob *info = getBlob(ctx, ".rdata", rdata,
                       r11 ? ArrayRef(pushes) : ArrayRef(frame), {}, 4);
  getBlob(ctx, ".pdata", rdata, entry,
          {{0, IMAGE_REL_AMD64_ADDR32NB, nullptr, code, from},
           {4, IMAGE_REL_AMD64_ADDR32NB, nullptr, code, end},
           {8, IMAGE_REL_AMD64_ADDR32NB, nullptr, info}},
          4);
}

StringRef Target::getUnwindAt(const SectionChunk &sc, size_t i) const {
  const coff_relocation &rel = sc.getRelocs()[i];
  Site s = getSite(sc, i, {rel.VirtualAddress, rel.Type, 0, 0, 0, 0, 0});
  FormOut o = {};
  SmallVector<uint8_t, 12> unwind;
  unsigned cls = getGuard(s, o, rows[0], unwind);
  if (cls != FormClass::Guard ||
      (unwind.size() == 4 && !support::endian::read32le(&unwind[0])))
    return {};
  return saver().save(toStringRef(unwind));
}

Blob *Target::makeUnwindEntry(COFFLinkerContext &ctx, Chunk *code,
                              uint32_t from, StringRef unwind) const {
  Site s = {};
  FormOut o = {};
  o.to[To::Begin] = {0, 0, nullptr, code, from};
  o.to[To::End] = {0, 0, nullptr, code, int64_t(code->getSize())};
  return makeBlob(ctx, getEntry(ctx, Body, s, o, arrayRefFromStringRef(unwind)),
                  s, o, ".pdata",
                  IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ, 4);
}

void Target::makeChosenStub(COFFLinkerContext &ctx, DefinedRegular *x,
                            ObjFile *file, DefinedRegular *body) const {
  SectionChunk *c = x->getChunk();
  uint32_t at = x->getValue();
  ArrayRef<uint8_t> prefix;
  std::string label = ("__cfi_" + x->getName()).str();
  for (Symbol *other : file->getSymbols())
    if (auto *cfi = dyn_cast_or_null<DefinedRegular>(other);
        cfi && cfi->getChunk() == c && cfi->getValue() <= at &&
        cfi->getName() == label)
      prefix = c->getContents().slice(cfi->getValue(), at - cfi->getValue());
  if (c->sym == x)
    c->sym = body;
  Blob *blob = makeOverrideThunk(ctx, prefix, FormClass::None, body);
  ctx.blobs.push_back(blob);
  ctx.words[size_t(WordWriter::Kernel)].push_back(
      {blob, blob->fixups.back().offset, body});
  replaceSymbol<DefinedSynthetic>(x, x->getName(), blob,
                                  alignTo(prefix.size(), 16));
}
