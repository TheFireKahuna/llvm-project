//===- DLL.cpp ------------------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file defines various types of chunks for the DLL import or export
// descriptor tables. They are inherently Windows-specific.
// You need to read Microsoft PE/COFF spec to understand details
// about the data structures.
//
// If you are not particularly interested in linking against Windows
// DLL, you can skip this file, and you should still be able to
// understand the rest of the linker.
//
//===----------------------------------------------------------------------===//

#include "DLL.h"
#include "Binding.h"
#include "COFFLinkerContext.h"
#include "Chunks.h"
#include "SymbolTable.h"
#include "Target.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/MC/StringTableBuilder.h"
#include "llvm/Object/COFF.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Path.h"

using namespace llvm;
using namespace llvm::object;
using namespace llvm::support::endian;
using namespace llvm::COFF;

namespace lld::coff {
namespace {

// Import table

// A chunk for the import descriptor table.
class HintNameChunk : public NonSectionChunk {
public:
  HintNameChunk(StringRef n, uint16_t h) : name(n), hint(h) {}

  size_t getSize() const override {
    // Starts with 2 byte Hint field, followed by a null-terminated string,
    // ends with 0 or 1 byte padding.
    return alignTo(name.size() + 3, 2);
  }

  void writeTo(uint8_t *buf) const override {
    memset(buf, 0, getSize());
    write16le(buf, hint);
    memcpy(buf + 2, name.data(), name.size());
  }

private:
  StringRef name;
  uint16_t hint;
};

// A chunk for the import descriptor table.
class LookupChunk : public NonSectionChunk {
public:
  explicit LookupChunk(COFFLinkerContext &ctx, Chunk *c)
      : hintName(c), ctx(ctx) {
    setAlignment(ctx.config.wordsize);
  }
  size_t getSize() const override { return ctx.config.wordsize; }

  void writeTo(uint8_t *buf) const override {
    if (ctx.config.is64())
      write64le(buf, hintName->getRVA());
    else
      write32le(buf, hintName->getRVA());
  }

  Chunk *hintName;

private:
  COFFLinkerContext &ctx;
};

// A chunk for the import descriptor table.
// This chunk represent import-by-ordinal symbols.
// See Microsoft PE/COFF spec 7.1. Import Header for details.
class OrdinalOnlyChunk : public NonSectionChunk {
public:
  explicit OrdinalOnlyChunk(COFFLinkerContext &c, uint16_t v)
      : ordinal(v), ctx(c) {
    setAlignment(ctx.config.wordsize);
  }
  size_t getSize() const override { return ctx.config.wordsize; }

  void writeTo(uint8_t *buf) const override {
    // An import-by-ordinal slot has MSB 1 to indicate that
    // this is import-by-ordinal (and not import-by-name).
    if (ctx.config.is64()) {
      write64le(buf, (1ULL << 63) | ordinal);
    } else {
      write32le(buf, (1ULL << 31) | ordinal);
    }
  }

  uint16_t ordinal;

private:
  COFFLinkerContext &ctx;
};

// A chunk for the import descriptor table.
class ImportDirectoryChunk : public NonSectionChunk {
public:
  explicit ImportDirectoryChunk(Chunk *n) : dllName(n) { setAlignment(4); }
  size_t getSize() const override { return sizeof(ImportDirectoryTableEntry); }

  void writeTo(uint8_t *buf) const override {
    memset(buf, 0, getSize());

    auto *e = (coff_import_directory_table_entry *)(buf);
    e->ImportLookupTableRVA = lookupTab->getRVA() + lookupOffset;
    e->NameRVA = dllName->getRVA();
    e->ImportAddressTableRVA = addressTab->getRVA() + addressOffset;
  }

  Chunk *dllName;
  Chunk *lookupTab;
  Chunk *addressTab;
  // Where the tables start in those chunks: a pooled lookup table inside the
  // pool, and a run of words the loader binds in place inside its section.
  uint32_t lookupOffset = 0;
  uint32_t addressOffset = 0;
};

// A chunk representing null terminator in the import table.
// Contents of this chunk is always null bytes.
class NullChunk : public NonSectionChunk {
public:
  explicit NullChunk(size_t n, uint32_t align) : size(n) {
    setAlignment(align);
  }
  explicit NullChunk(COFFLinkerContext &ctx)
      : NullChunk(ctx.config.wordsize, ctx.config.wordsize) {}
  explicit NullChunk(COFFLinkerContext &ctx, size_t n)
      : NullChunk(n, ctx.config.wordsize) {}
  size_t getSize() const override { return size; }

  void writeTo(uint8_t *buf) const override {
    memset(buf, 0, size);
  }

private:
  size_t size;
};

// A chunk for ARM64EC auxiliary IAT.
class AuxImportChunk : public NonSectionChunk {
public:
  explicit AuxImportChunk(ImportFile *file) : file(file) {
    setAlignment(sizeof(uint64_t));
  }
  size_t getSize() const override { return sizeof(uint64_t); }

  void writeTo(uint8_t *buf) const override {
    uint64_t impchkVA = 0;
    if (file->impchkThunk)
      impchkVA =
          file->impchkThunk->getRVA() + file->symtab.ctx.config.imageBase;
    write64le(buf, impchkVA);
  }

  void getBaserels(std::vector<Baserel> *res) override {
    if (file->impchkThunk)
      res->emplace_back(rva, file->symtab.machine);
  }

private:
  ImportFile *file;
};

static std::vector<std::vector<DefinedImportData *>>
binImports(COFFLinkerContext &ctx,
           const std::vector<DefinedImportData *> &imports) {
  // Group DLL-imported symbols by DLL name because that's how
  // symbols are laid out in the import descriptor table.
  auto less = [&ctx](const std::string &a, const std::string &b) {
    return ctx.config.dllOrder[a] < ctx.config.dllOrder[b];
  };
  std::map<std::string, std::vector<DefinedImportData *>, decltype(less)> m(
      less);
  for (DefinedImportData *sym : imports)
    m[sym->getDLLName().lower()].push_back(sym);

  std::vector<std::vector<DefinedImportData *>> v;
  for (auto &kv : m) {
    // Sort symbols by name for each group.
    std::vector<DefinedImportData *> &syms = kv.second;
    llvm::sort(syms, [](DefinedImportData *a, DefinedImportData *b) {
      auto getBaseName = [](DefinedImportData *sym) {
        StringRef name = sym->getName();
        name.consume_front("__imp_");
        // Skip aux_ part of ARM64EC function symbol name.
        if (sym->file->impchkThunk)
          name.consume_front("aux_");
        return name;
      };
      // The bounds of a DLL's code range come first, the start before the
      // end, as one pair of entries that a thunk loads at once.
      StringRef x = getBaseName(a), y = getBaseName(b);
      bool xBound = x.starts_with("__llvm_code_"),
           yBound = y.starts_with("__llvm_code_");
      return std::pair(!xBound, xBound ? y : x) <
             std::pair(!yBound, yBound ? x : y);
    });
    v.push_back(std::move(syms));
  }
  return v;
}

// See Microsoft PE/COFF spec 4.3 for details.

// A chunk for the delay import descriptor table etnry.
class DelayDirectoryChunk : public NonSectionChunk {
public:
  explicit DelayDirectoryChunk(Chunk *n) : dllName(n) { setAlignment(4); }

  size_t getSize() const override {
    return sizeof(delay_import_directory_table_entry);
  }

  void writeTo(uint8_t *buf) const override {
    memset(buf, 0, getSize());

    auto *e = (delay_import_directory_table_entry *)(buf);
    e->Attributes = 1;
    e->Name = dllName->getRVA();
    e->ModuleHandle = moduleHandle->getRVA();
    e->DelayImportAddressTable = addressTab->getRVA() + addressOffset;
    e->DelayImportNameTable = nameTab->getRVA() + nameOffset;
    if (unloadTab)
      e->UnloadDelayImportTable = unloadTab->getRVA();
    if (list)
      e->BoundDelayImportTable = list->getRVA();
  }

  Chunk *dllName;
  Chunk *moduleHandle;
  Chunk *addressTab;
  Chunk *nameTab;
  Chunk *unloadTab = nullptr;
  // Where the tables start in those chunks: a run of words the loader binds
  // in place inside its section, and its name table inside the pool.
  uint32_t addressOffset = 0;
  uint32_t nameOffset = 0;
  // The list of the DLL whose gate the descriptor is for, which it names
  // where a bound table would be and with no time stamp, so that a helper
  // that resolves every descriptor of a DLL can tell the gate's and leave it
  // to the list's reader.
  Chunk *list = nullptr;
};

// Initial contents for delay-loaded functions.
// This code calls __delayLoadHelper2 function to resolve a symbol
// which then overwrites its jump table slot with the result
// for subsequent function calls.
static const uint8_t thunkX64[] = {
    0x48, 0x8D, 0x05, 0, 0, 0, 0,       // lea     rax, [__imp_<FUNCNAME>]
    0xE9, 0, 0, 0, 0,                   // jmp     __tailMerge_<lib>
};

static const uint8_t tailMergeX64[] = {
    0x48, 0x89, 0x4C, 0x24, 0x08,          // mov    qword ptr [rsp+8], rcx
    0x48, 0x89, 0x54, 0x24, 0x10,          // mov    qword ptr [rsp+10h], rdx
    0x4C, 0x89, 0x44, 0x24, 0x18,          // mov    qword ptr [rsp+18h], r8
    0x4C, 0x89, 0x4C, 0x24, 0x20,          // mov    qword ptr [rsp+20h], r9
    0x48, 0x83, 0xEC, 0x68,                // sub    rsp, 68h
    0x66, 0x0F, 0x7F, 0x44, 0x24, 0x20,    // movdqa xmmword ptr [rsp+20h], xmm0
    0x66, 0x0F, 0x7F, 0x4C, 0x24, 0x30,    // movdqa xmmword ptr [rsp+30h], xmm1
    0x66, 0x0F, 0x7F, 0x54, 0x24, 0x40,    // movdqa xmmword ptr [rsp+40h], xmm2
    0x66, 0x0F, 0x7F, 0x5C, 0x24, 0x50,    // movdqa xmmword ptr [rsp+50h], xmm3
    0x48, 0x8B, 0xD0,                      // mov    rdx, rax
    0x48, 0x8D, 0x0D, 0, 0, 0, 0,          // lea    rcx, [___DELAY_IMPORT_...]
    0xE8, 0, 0, 0, 0,                      // call   __delayLoadHelper2
    0x66, 0x0F, 0x6F, 0x44, 0x24, 0x20,    // movdqa xmm0, xmmword ptr [rsp+20h]
    0x66, 0x0F, 0x6F, 0x4C, 0x24, 0x30,    // movdqa xmm1, xmmword ptr [rsp+30h]
    0x66, 0x0F, 0x6F, 0x54, 0x24, 0x40,    // movdqa xmm2, xmmword ptr [rsp+40h]
    0x66, 0x0F, 0x6F, 0x5C, 0x24, 0x50,    // movdqa xmm3, xmmword ptr [rsp+50h]
    0x48, 0x8B, 0x4C, 0x24, 0x70,          // mov    rcx, qword ptr [rsp+70h]
    0x48, 0x8B, 0x54, 0x24, 0x78,          // mov    rdx, qword ptr [rsp+78h]
    0x4C, 0x8B, 0x84, 0x24, 0x80, 0, 0, 0, // mov    r8, qword ptr [rsp+80h]
    0x4C, 0x8B, 0x8C, 0x24, 0x88, 0, 0, 0, // mov    r9, qword ptr [rsp+88h]
    0x48, 0x83, 0xC4, 0x68,                // add    rsp, 68h
    0xFF, 0xE0,                            // jmp    rax
};

static const uint8_t tailMergeUnwindInfoX64[] = {
    0x01,       // Version=1, Flags=UNW_FLAG_NHANDLER
    0x18,       // Size of prolog
    0x01,       // Count of unwind codes
    0x00,       // No frame register
    0x18, 0xC2, // Offset 0x18: UWOP_ALLOC_SMALL(0x68)
    0x00, 0x00  // Padding to align on 32-bits
};

// The tail merge of an image of these targets. Every convention that calls a
// delay-loaded function reaches it, Win64's and System V's, and the helper
// keeps only what Win64 saves: it keeps every argument register of both in a
// frame of its own (System V's caller has no home space), ymm0 to ymm7 whole
// (the floor has AVX2), and al in rax. The load thunk leaves the function's
// index in its DLL's table in r11; the slot is the table's first plus 8 times
// it, and the tail merge leaves through r11.
// clang-format off
static const uint8_t tailMergeIndexX64[] = {
    0x48, 0x81, 0xEC, 0x58, 0x01, 0x00, 0x00,       // sub     rsp, 158h
    0x48, 0x89, 0x8C, 0x24, 0x20, 0x01, 0x00, 0x00, // mov     [rsp+120h], rcx
    0x48, 0x89, 0x94, 0x24, 0x28, 0x01, 0x00, 0x00, // mov     [rsp+128h], rdx
    0x4C, 0x89, 0x84, 0x24, 0x30, 0x01, 0x00, 0x00, // mov     [rsp+130h], r8
    0x4C, 0x89, 0x8C, 0x24, 0x38, 0x01, 0x00, 0x00, // mov     [rsp+138h], r9
    0x48, 0x89, 0x84, 0x24, 0x40, 0x01, 0x00, 0x00, // mov     [rsp+140h], rax
    0x4C, 0x89, 0x94, 0x24, 0x48, 0x01, 0x00, 0x00, // mov     [rsp+148h], r10
    0xC5, 0xFE, 0x7F, 0x44, 0x24, 0x20,             // vmovdqu [rsp+20h], ymm0
    0xC5, 0xFE, 0x7F, 0x4C, 0x24, 0x40,             // vmovdqu [rsp+40h], ymm1
    0xC5, 0xFE, 0x7F, 0x54, 0x24, 0x60,             // vmovdqu [rsp+60h], ymm2
    0xC5, 0xFE, 0x7F, 0x9C, 0x24, 0x80, 0, 0, 0,    // vmovdqu [rsp+80h], ymm3
    0xC5, 0xFE, 0x7F, 0xA4, 0x24, 0xA0, 0, 0, 0,    // vmovdqu [rsp+0A0h], ymm4
    0xC5, 0xFE, 0x7F, 0xAC, 0x24, 0xC0, 0, 0, 0,    // vmovdqu [rsp+0C0h], ymm5
    0xC5, 0xFE, 0x7F, 0xB4, 0x24, 0xE0, 0, 0, 0,    // vmovdqu [rsp+0E0h], ymm6
    0xC5, 0xFE, 0x7F, 0xBC, 0x24, 0x00, 1, 0, 0,    // vmovdqu [rsp+100h], ymm7
    0x48, 0x8D, 0x0D, 0, 0, 0, 0,                   // lea     rcx, [descriptor]
    0x48, 0x8D, 0x15, 0, 0, 0, 0,                   // lea     rdx, [first slot]
    0x4A, 0x8D, 0x14, 0xDA,                         // lea     rdx, [rdx+r11*8]
    0xE8, 0, 0, 0, 0,                               // call    __delayLoadHelper2
    0x49, 0x89, 0xC3,                               // mov     r11, rax
    0xC5, 0xFE, 0x6F, 0x44, 0x24, 0x20,             // vmovdqu ymm0, [rsp+20h]
    0xC5, 0xFE, 0x6F, 0x4C, 0x24, 0x40,             // vmovdqu ymm1, [rsp+40h]
    0xC5, 0xFE, 0x6F, 0x54, 0x24, 0x60,             // vmovdqu ymm2, [rsp+60h]
    0xC5, 0xFE, 0x6F, 0x9C, 0x24, 0x80, 0, 0, 0,    // vmovdqu ymm3, [rsp+80h]
    0xC5, 0xFE, 0x6F, 0xA4, 0x24, 0xA0, 0, 0, 0,    // vmovdqu ymm4, [rsp+0A0h]
    0xC5, 0xFE, 0x6F, 0xAC, 0x24, 0xC0, 0, 0, 0,    // vmovdqu ymm5, [rsp+0C0h]
    0xC5, 0xFE, 0x6F, 0xB4, 0x24, 0xE0, 0, 0, 0,    // vmovdqu ymm6, [rsp+0E0h]
    0xC5, 0xFE, 0x6F, 0xBC, 0x24, 0x00, 1, 0, 0,    // vmovdqu ymm7, [rsp+100h]
    0x48, 0x8B, 0x8C, 0x24, 0x20, 0x01, 0x00, 0x00, // mov     rcx, [rsp+120h]
    0x48, 0x8B, 0x94, 0x24, 0x28, 0x01, 0x00, 0x00, // mov     rdx, [rsp+128h]
    0x4C, 0x8B, 0x84, 0x24, 0x30, 0x01, 0x00, 0x00, // mov     r8, [rsp+130h]
    0x4C, 0x8B, 0x8C, 0x24, 0x38, 0x01, 0x00, 0x00, // mov     r9, [rsp+138h]
    0x48, 0x8B, 0x84, 0x24, 0x40, 0x01, 0x00, 0x00, // mov     rax, [rsp+140h]
    0x4C, 0x8B, 0x94, 0x24, 0x48, 0x01, 0x00, 0x00, // mov     r10, [rsp+148h]
    0x48, 0x81, 0xC4, 0x58, 0x01, 0x00, 0x00,       // add     rsp, 158h
    0x41, 0xFF, 0xE3,                               // jmp     r11
};
// clang-format on

// Its unwind record, version 2: the epilogue, the add and the jmp, which
// begins 10 bytes before the end and is 8 bytes long counting the jmp's first
// byte; and the frame's allocation of 158h bytes.
static const uint8_t tailMergeIndexUnwindInfoX64[] = {
    0x02, 0x07, 0x04, 0x00, // Version 2, prolog of 7 bytes, 4 codes
    0x08, 0x06,             // UWOP_EPILOG: the epilogue's size
    0x0A, 0x06,             // UWOP_EPILOG: the epilogue, 10 bytes from the end
    0x07, 0x01, 0x2B, 0x00, // Offset 7: UWOP_ALLOC_LARGE(0x158)
};

static const uint8_t thunkX86[] = {
    0xB8, 0, 0, 0, 0,  // mov   eax, offset ___imp__<FUNCNAME>
    0xE9, 0, 0, 0, 0,  // jmp   __tailMerge_<lib>
};

static const uint8_t tailMergeX86[] = {
    0x51,              // push  ecx
    0x52,              // push  edx
    0x50,              // push  eax
    0x68, 0, 0, 0, 0,  // push  offset ___DELAY_IMPORT_DESCRIPTOR_<DLLNAME>_dll
    0xE8, 0, 0, 0, 0,  // call  ___delayLoadHelper2@8
    0x5A,              // pop   edx
    0x59,              // pop   ecx
    0xFF, 0xE0,        // jmp   eax
};

static const uint8_t thunkARM[] = {
    0x40, 0xf2, 0x00, 0x0c, // mov.w   ip, #0 __imp_<FUNCNAME>
    0xc0, 0xf2, 0x00, 0x0c, // mov.t   ip, #0 __imp_<FUNCNAME>
    0x00, 0xf0, 0x00, 0xb8, // b.w     __tailMerge_<lib>
};

static const uint8_t tailMergeARM[] = {
    0x2d, 0xe9, 0x0f, 0x48, // push.w  {r0, r1, r2, r3, r11, lr}
    0x0d, 0xf2, 0x10, 0x0b, // addw    r11, sp, #16
    0x2d, 0xed, 0x10, 0x0b, // vpush   {d0, d1, d2, d3, d4, d5, d6, d7}
    0x61, 0x46,             // mov     r1, ip
    0x40, 0xf2, 0x00, 0x00, // mov.w   r0, #0 DELAY_IMPORT_DESCRIPTOR
    0xc0, 0xf2, 0x00, 0x00, // mov.t   r0, #0 DELAY_IMPORT_DESCRIPTOR
    0x00, 0xf0, 0x00, 0xd0, // bl      #0 __delayLoadHelper2
    0x84, 0x46,             // mov     ip, r0
    0xbd, 0xec, 0x10, 0x0b, // vpop    {d0, d1, d2, d3, d4, d5, d6, d7}
    0xbd, 0xe8, 0x0f, 0x48, // pop.w   {r0, r1, r2, r3, r11, lr}
    0x60, 0x47,             // bx      ip
};

static const uint8_t thunkARM64[] = {
    0x11, 0x00, 0x00, 0x90, // adrp    x17, #0      __imp_<FUNCNAME>
    0x31, 0x02, 0x00, 0x91, // add     x17, x17, #0 :lo12:__imp_<FUNCNAME>
    0x00, 0x00, 0x00, 0x14, // b       __tailMerge_<lib>
};

static const uint8_t tailMergeARM64[] = {
    0xfd, 0x7b, 0xb2, 0xa9, // stp     x29, x30, [sp, #-224]!
    0xfd, 0x03, 0x00, 0x91, // mov     x29, sp
    0xe0, 0x07, 0x01, 0xa9, // stp     x0, x1, [sp, #16]
    0xe2, 0x0f, 0x02, 0xa9, // stp     x2, x3, [sp, #32]
    0xe4, 0x17, 0x03, 0xa9, // stp     x4, x5, [sp, #48]
    0xe6, 0x1f, 0x04, 0xa9, // stp     x6, x7, [sp, #64]
    0xe8, 0x2b, 0x00, 0xf9, // str     x8,     [sp, #80]
    0xe0, 0x07, 0x03, 0xad, // stp     q0, q1, [sp, #96]
    0xe2, 0x0f, 0x04, 0xad, // stp     q2, q3, [sp, #128]
    0xe4, 0x17, 0x05, 0xad, // stp     q4, q5, [sp, #160]
    0xe6, 0x1f, 0x06, 0xad, // stp     q6, q7, [sp, #192]
    0xe1, 0x03, 0x11, 0xaa, // mov     x1, x17
    0x00, 0x00, 0x00, 0x90, // adrp    x0, #0     DELAY_IMPORT_DESCRIPTOR
    0x00, 0x00, 0x00, 0x91, // add     x0, x0, #0 :lo12:DELAY_IMPORT_DESCRIPTOR
    0x02, 0x00, 0x00, 0x90, // adrp    x2, #0     __delayLoadHelper2
    0x42, 0x00, 0x00, 0x91, // add     x2, x2, #0 :lo12:__delayLoadHelper2
    0x40, 0x00, 0x3f, 0xd6, // blr     x2
    0xf0, 0x03, 0x00, 0xaa, // mov     x16, x0
    0xe6, 0x1f, 0x46, 0xad, // ldp     q6, q7, [sp, #192]
    0xe4, 0x17, 0x45, 0xad, // ldp     q4, q5, [sp, #160]
    0xe2, 0x0f, 0x44, 0xad, // ldp     q2, q3, [sp, #128]
    0xe0, 0x07, 0x43, 0xad, // ldp     q0, q1, [sp, #96]
    0xe8, 0x2b, 0x40, 0xf9, // ldr     x8,     [sp, #80]
    0xe6, 0x1f, 0x44, 0xa9, // ldp     x6, x7, [sp, #64]
    0xe4, 0x17, 0x43, 0xa9, // ldp     x4, x5, [sp, #48]
    0xe2, 0x0f, 0x42, 0xa9, // ldp     x2, x3, [sp, #32]
    0xe0, 0x07, 0x41, 0xa9, // ldp     x0, x1, [sp, #16]
    0xfd, 0x7b, 0xce, 0xa8, // ldp     x29, x30, [sp], #224
    0x00, 0x02, 0x1f, 0xd6, // br      x16
};

// A DLL's ensure stub: it saves rax, points it at the DLL's list and enters
// the runtime's routine, which keeps every register, the flags and the
// extended state and returns past the saved rax.
static const uint8_t ensureX64[] = {
    0x50,                                     // push   rax
    0x48, 0x8D, 0x05, 0x00, 0x00, 0x00, 0x00, // lea    rax, [the list]
    0xE9, 0x00, 0x00, 0x00, 0x00,             // jmp    __llvm_delay_ensure
};

// Its unwind information, version 2 with no epilogue, since its jmp follows
// the push: the push of rax.
static const uint8_t ensureUnwindInfoX64[] = {0x02, 0x01, 0x01, 0x00,
                                              0x01, 0x02, 0x00, 0x00};

// A chunk for the delay import thunk.
class ThunkChunkX64 : public NonSectionCodeChunk {
public:
  ThunkChunkX64(Defined *i, Chunk *tm) : imp(i), tailMerge(tm) {}

  size_t getSize() const override { return sizeof(thunkX64); }
  MachineTypes getMachine() const override { return AMD64; }

  void writeTo(uint8_t *buf) const override {
    memcpy(buf, thunkX64, sizeof(thunkX64));
    write32le(buf + 3, imp->getRVA() - rva - 7);
    write32le(buf + 8, tailMerge->getRVA() - rva - 12);
  }

  Defined *imp = nullptr;
  Chunk *tailMerge = nullptr;
};

class TailMergeChunkX64 : public NonSectionCodeChunk {
public:
  TailMergeChunkX64(Chunk *d, Defined *h) : desc(d), helper(h) {}

  size_t getSize() const override {
    return slots ? sizeof(tailMergeIndexX64) : sizeof(tailMergeX64);
  }
  MachineTypes getMachine() const override { return AMD64; }

  void writeTo(uint8_t *buf) const override {
    if (slots) {
      memcpy(buf, tailMergeIndexX64, sizeof(tailMergeIndexX64));
      write32le(buf + 121, desc->getRVA() - rva - 125);
      write32le(buf + 128, slots->getRVA() - rva - 132);
      if (helper)
        write32le(buf + 137, helper->getRVA() - rva - 141);
      return;
    }
    memcpy(buf, tailMergeX64, sizeof(tailMergeX64));
    write32le(buf + 54, desc->getRVA() - rva - 58);
    if (helper)
      write32le(buf + 59, helper->getRVA() - rva - 63);
  }

  Chunk *desc = nullptr;
  Defined *helper = nullptr;
  // The DLL's first slot, where its load thunks state their indexes.
  Chunk *slots = nullptr;
};

class TailMergePDataChunkX64 : public NonSectionChunk {
public:
  TailMergePDataChunkX64(Chunk *tm, Chunk *unwind) : tm(tm), unwind(unwind) {
    // See
    // https://learn.microsoft.com/en-us/cpp/build/exception-handling-x64#struct-runtime_function
    setAlignment(4);
  }

  size_t getSize() const override { return 3 * sizeof(uint32_t); }
  MachineTypes getMachine() const override { return AMD64; }

  void writeTo(uint8_t *buf) const override {
    write32le(buf + 0, tm->getRVA()); // TailMergeChunk start RVA
    write32le(buf + 4, tm->getRVA() + tm->getSize()); // TailMergeChunk stop RVA
    write32le(buf + 8, unwind->getRVA());             // UnwindInfo RVA
  }

  Chunk *tm = nullptr;
  Chunk *unwind = nullptr;
};

class TailMergeUnwindInfoX64 : public NonSectionChunk {
public:
  TailMergeUnwindInfoX64(bool indexed) : indexed(indexed) {
    // See
    // https://learn.microsoft.com/en-us/cpp/build/exception-handling-x64#struct-unwind_info
    setAlignment(4);
  }

  size_t getSize() const override {
    return indexed ? sizeof(tailMergeIndexUnwindInfoX64)
                   : sizeof(tailMergeUnwindInfoX64);
  }
  MachineTypes getMachine() const override { return AMD64; }

  void writeTo(uint8_t *buf) const override {
    if (indexed)
      memcpy(buf, tailMergeIndexUnwindInfoX64,
             sizeof(tailMergeIndexUnwindInfoX64));
    else
      memcpy(buf, tailMergeUnwindInfoX64, sizeof(tailMergeUnwindInfoX64));
  }

  bool indexed;
};

class ThunkChunkX86 : public NonSectionCodeChunk {
public:
  ThunkChunkX86(COFFLinkerContext &ctx, Defined *i, Chunk *tm)
      : imp(i), tailMerge(tm), ctx(ctx) {}

  size_t getSize() const override { return sizeof(thunkX86); }
  MachineTypes getMachine() const override { return I386; }

  void writeTo(uint8_t *buf) const override {
    memcpy(buf, thunkX86, sizeof(thunkX86));
    write32le(buf + 1, imp->getRVA() + ctx.config.imageBase);
    write32le(buf + 6, tailMerge->getRVA() - rva - 10);
  }

  void getBaserels(std::vector<Baserel> *res) override {
    res->emplace_back(rva + 1, ctx.config.machine);
  }

  Defined *imp = nullptr;
  Chunk *tailMerge = nullptr;

private:
  const COFFLinkerContext &ctx;
};

class TailMergeChunkX86 : public NonSectionCodeChunk {
public:
  TailMergeChunkX86(COFFLinkerContext &ctx, Chunk *d, Defined *h)
      : desc(d), helper(h), ctx(ctx) {}

  size_t getSize() const override { return sizeof(tailMergeX86); }
  MachineTypes getMachine() const override { return I386; }

  void writeTo(uint8_t *buf) const override {
    memcpy(buf, tailMergeX86, sizeof(tailMergeX86));
    write32le(buf + 4, desc->getRVA() + ctx.config.imageBase);
    write32le(buf + 9, helper->getRVA() - rva - 13);
  }

  void getBaserels(std::vector<Baserel> *res) override {
    res->emplace_back(rva + 4, ctx.config.machine);
  }

  Chunk *desc = nullptr;
  Defined *helper = nullptr;

private:
  const COFFLinkerContext &ctx;
};

class ThunkChunkARM : public NonSectionCodeChunk {
public:
  ThunkChunkARM(COFFLinkerContext &ctx, Defined *i, Chunk *tm)
      : imp(i), tailMerge(tm), ctx(ctx) {
    setAlignment(2);
  }

  size_t getSize() const override { return sizeof(thunkARM); }
  MachineTypes getMachine() const override { return ARMNT; }

  void writeTo(uint8_t *buf) const override {
    memcpy(buf, thunkARM, sizeof(thunkARM));
    applyMOV32T(buf + 0, imp->getRVA() + ctx.config.imageBase);
    applyBranch24T(buf + 8, tailMerge->getRVA() - rva - 12);
  }

  void getBaserels(std::vector<Baserel> *res) override {
    res->emplace_back(rva + 0, IMAGE_REL_BASED_ARM_MOV32T);
  }

  Defined *imp = nullptr;
  Chunk *tailMerge = nullptr;

private:
  const COFFLinkerContext &ctx;
};

class TailMergeChunkARM : public NonSectionCodeChunk {
public:
  TailMergeChunkARM(COFFLinkerContext &ctx, Chunk *d, Defined *h)
      : desc(d), helper(h), ctx(ctx) {
    setAlignment(2);
  }

  size_t getSize() const override { return sizeof(tailMergeARM); }
  MachineTypes getMachine() const override { return ARMNT; }

  void writeTo(uint8_t *buf) const override {
    memcpy(buf, tailMergeARM, sizeof(tailMergeARM));
    applyMOV32T(buf + 14, desc->getRVA() + ctx.config.imageBase);
    applyBranch24T(buf + 22, helper->getRVA() - rva - 26);
  }

  void getBaserels(std::vector<Baserel> *res) override {
    res->emplace_back(rva + 14, IMAGE_REL_BASED_ARM_MOV32T);
  }

  Chunk *desc = nullptr;
  Defined *helper = nullptr;

private:
  const COFFLinkerContext &ctx;
};

class ThunkChunkARM64 : public NonSectionCodeChunk {
public:
  ThunkChunkARM64(Defined *i, Chunk *tm) : imp(i), tailMerge(tm) {
    setAlignment(4);
  }

  size_t getSize() const override { return sizeof(thunkARM64); }
  MachineTypes getMachine() const override { return ARM64; }

  void writeTo(uint8_t *buf) const override {
    memcpy(buf, thunkARM64, sizeof(thunkARM64));
    applyArm64Addr(buf + 0, imp->getRVA(), rva + 0, 12);
    applyArm64Imm(buf + 4, imp->getRVA() & 0xfff, 0);
    applyArm64Branch26(buf + 8, tailMerge->getRVA() - rva - 8);
  }

  Defined *imp = nullptr;
  Chunk *tailMerge = nullptr;
};

class TailMergeChunkARM64 : public NonSectionCodeChunk {
public:
  TailMergeChunkARM64(Chunk *d, Defined *h) : desc(d), helper(h) {
    setAlignment(4);
  }

  size_t getSize() const override {
    return sizeof(tailMergeARM64) + (slots ? 8 : 0);
  }
  MachineTypes getMachine() const override { return ARM64; }

  void writeTo(uint8_t *buf) const override {
    // Where the load thunk leaves its index in its DLL's table in x17, the
    // slot is the table's first plus 8 times it, in the place of mov x1, x17.
    uint32_t at = slots ? 8 : 0;
    memcpy(buf, tailMergeARM64, 44);
    memcpy(buf + 44 + at, tailMergeARM64 + 44, sizeof(tailMergeARM64) - 44);
    if (slots) {
      write32le(buf + 44, 0x90000001); // adrp x1, first slot
      write32le(buf + 48, 0x91000021); // add  x1, x1, :lo12:first slot
      write32le(buf + 52, 0x8b110c21); // add  x1, x1, x17, lsl #3
      applyArm64Addr(buf + 44, slots->getRVA(), rva + 44, 12);
      applyArm64Imm(buf + 48, slots->getRVA() & 0xfff, 0);
    }
    applyArm64Addr(buf + at + 48, desc->getRVA(), rva + at + 48, 12);
    applyArm64Imm(buf + at + 52, desc->getRVA() & 0xfff, 0);
    if (helper) {
      applyArm64Addr(buf + at + 56, helper->getRVA(), rva + at + 56, 12);
      applyArm64Imm(buf + at + 60, helper->getRVA() & 0xfff, 0);
    }
  }

  Chunk *desc = nullptr;
  Defined *helper = nullptr;
  // The DLL's first slot, where its load thunks state their indexes.
  Chunk *slots = nullptr;
};

// The load thunk of an image of these targets: the function's index in its
// DLL's table, in a register that no convention passes an argument in, and a
// branch to the DLL's tail merge, which forms the slot. An x86-64 thunk's jmp
// is of a byte where the tail merge, which follows the DLL's thunks, lies in
// its reach. A thunk whose target's type an object states follows the type's
// prefix, a chunk of its own, on 16 bytes.
class IndexThunkChunk : public NonSectionCodeChunk {
public:
  IndexThunkChunk(MachineTypes machine, uint32_t index, Chunk *tm)
      : machine(machine), index(index), tailMerge(tm) {
    setAlignment(machine == ARM64 ? 4 : 1);
  }

  size_t getSize() const override { return machine == ARM64 || near ? 8 : 11; }
  MachineTypes getMachine() const override { return machine; }

  void writeTo(uint8_t *buf) const override {
    int64_t to = int64_t(tailMerge->getRVA()) - int64_t(rva + getSize());
    if (machine == ARM64) {
      write32le(buf, 0x52800011 | index << 5); // movz w17, #index
      write32le(buf + 4, 0x14000000);          // b    tail merge
      applyArm64Branch26(buf + 4, tailMerge->getRVA() - rva - 4);
      return;
    }
    buf[0] = 0x41; // mov  r11d, index
    buf[1] = 0xBB;
    write32le(buf + 2, index);
    if (near) {
      buf[6] = 0xEB; // jmp  tail merge
      buf[7] = uint8_t(to);
    } else {
      buf[6] = 0xE9;
      write32le(buf + 7, uint32_t(to));
    }
  }

  MachineTypes machine;
  uint32_t index;
  Chunk *tailMerge;
  // The bytes of its type prefix's chunk, before it.
  uint32_t prefix = 0;
  bool near = false;
};

// A chunk for the import descriptor table.
class DelayAddressChunk : public NonSectionChunk {
public:
  explicit DelayAddressChunk(COFFLinkerContext &ctx, Chunk *c)
      : thunk(c), ctx(ctx) {
    setAlignment(ctx.config.wordsize);
  }
  size_t getSize() const override { return ctx.config.wordsize; }

  void writeTo(uint8_t *buf) const override {
    if (ctx.config.is64()) {
      write64le(buf, thunk->getRVA() + ctx.config.imageBase);
    } else {
      uint32_t bit = 0;
      // Pointer to thumb code must have the LSB set, so adjust it.
      if (ctx.config.machine == ARMNT)
        bit = 1;
      write32le(buf, (thunk->getRVA() + ctx.config.imageBase) | bit);
    }
  }

  void getBaserels(std::vector<Baserel> *res) override {
    res->emplace_back(rva, ctx.config.machine);
  }

  Chunk *thunk;

private:
  const COFFLinkerContext &ctx;
};

// Export table
// Read Microsoft PE/COFF spec 5.3 for details.

// A chunk for the export descriptor table.
class ExportDirectoryChunk : public NonSectionChunk {
public:
  ExportDirectoryChunk(int baseOrdinal, int maxOrdinal, int nameTabSize,
                       Chunk *d, Chunk *a, Chunk *n, Chunk *o)
      : baseOrdinal(baseOrdinal), maxOrdinal(maxOrdinal),
        nameTabSize(nameTabSize), dllName(d), addressTab(a), nameTab(n),
        ordinalTab(o) {}

  size_t getSize() const override {
    return sizeof(export_directory_table_entry);
  }

  void writeTo(uint8_t *buf) const override {
    memset(buf, 0, getSize());

    auto *e = (export_directory_table_entry *)(buf);
    e->NameRVA = dllName->getRVA();
    e->OrdinalBase = baseOrdinal;
    e->AddressTableEntries = (maxOrdinal - baseOrdinal) + 1;
    e->NumberOfNamePointers = nameTabSize;
    e->ExportAddressTableRVA = addressTab->getRVA();
    e->NamePointerRVA = nameTab->getRVA();
    e->OrdinalTableRVA = ordinalTab->getRVA();
  }

  uint16_t baseOrdinal;
  uint16_t maxOrdinal;
  uint16_t nameTabSize;
  Chunk *dllName;
  Chunk *addressTab;
  Chunk *nameTab;
  Chunk *ordinalTab;
};

class AddressTableChunk : public NonSectionChunk {
public:
  explicit AddressTableChunk(SymbolTable &symtab, size_t baseOrdinal,
                             size_t maxOrdinal)
      : baseOrdinal(baseOrdinal), size((maxOrdinal - baseOrdinal) + 1),
        symtab(symtab) {}
  size_t getSize() const override { return size * 4; }

  void writeTo(uint8_t *buf) const override {
    memset(buf, 0, getSize());
    uint64_t dirStart = symtab.edataStart->getRVA();
    uint64_t dirEnd = symtab.edataEnd->getRVA() + symtab.edataEnd->getSize();

    for (const Export &e : symtab.exports) {
      assert(e.ordinal >= baseOrdinal && "Export symbol has invalid ordinal");
      // Subtract the OrdinalBase to get the index.
      uint8_t *p = buf + (e.ordinal - baseOrdinal) * 4;
      uint32_t bit = 0;
      // Pointer to thumb code must have the LSB set, so adjust it.
      if (symtab.machine == ARMNT && !e.data)
        bit = 1;
      if (e.forwardChunk) {
        write32le(p, e.forwardChunk->getRVA() | bit);
      } else {
        uint64_t rva = cast<Defined>(e.sym)->getRVA();
        assert(rva != 0 && "Exported symbol unmapped");
        // The loader reads an address inside the export directory as a
        // forwarder string.
        if (rva - dirStart < dirEnd - dirStart)
          Err(symtab.ctx) << "exported symbol " << e.exportName
                          << " is inside the export directory";
        write32le(p, rva | bit);
      }
    }
  }

private:
  size_t baseOrdinal;
  size_t size;
  const SymbolTable &symtab;
};

class NamePointersChunk : public NonSectionChunk {
public:
  explicit NamePointersChunk(std::vector<Chunk *> &v) : chunks(v) {}
  size_t getSize() const override { return chunks.size() * 4; }

  void writeTo(uint8_t *buf) const override {
    for (Chunk *c : chunks) {
      write32le(buf, c->getRVA());
      buf += 4;
    }
  }

private:
  std::vector<Chunk *> chunks;
};

class ExportOrdinalChunk : public NonSectionChunk {
public:
  explicit ExportOrdinalChunk(const SymbolTable &symtab, size_t baseOrdinal,
                              size_t tableSize)
      : baseOrdinal(baseOrdinal), size(tableSize), symtab(symtab) {}
  size_t getSize() const override { return size * 2; }

  void writeTo(uint8_t *buf) const override {
    for (const Export &e : symtab.exports) {
      if (e.noname)
        continue;
      assert(e.ordinal >= baseOrdinal && "Export symbol has invalid ordinal");
      // This table stores unbiased indices, so subtract OrdinalBase.
      write16le(buf, e.ordinal - baseOrdinal);
      buf += 2;
    }
  }

private:
  size_t baseOrdinal;
  size_t size;
  const SymbolTable &symtab;
};

} // anonymous namespace

// Lookup tables that lie in one chunk, equal tables and a table that ends
// another once: those of the descriptors whose address tables are runs of
// words that a loader binds in place, and of others that are not a DLL's own.
class LookupPool {
public:
  // Adds the table of imports, followed by tail entries of an ordinal that no
  // DLL exports, so that the loader leaves the words they stand for as they
  // are. finish() sets tab and offset to where the table lies.
  void add(ArrayRef<DefinedImportData *> imports, uint32_t tail, Chunk *&tab,
           uint32_t &offset) {
    std::string table;
    char entry[8];
    for (DefinedImportData *s : imports) {
      // An import by name is known by its hint and name's place among them,
      // counted from one, until the hint and name lie somewhere.
      Chunk *hint = s->file->hintName;
      write64le(entry,
                hint ? hints.insert({hint, hints.size() + 1}).first->second
                     : s->getLookupEntry());
      table.append(entry, 8);
    }
    write64le(entry, (1ULL << 63) | 0xffff);
    for (; tail; --tail)
      table.append(entry, 8);
    table.append(8, 0);
    StringRef saved = saver().save(StringRef(table));
    pool.add(saved);
    uses.push_back({saved, &tab, &offset});
  }

  // Adds the table of the run of words that first begins, and returns how
  // many words the run has.
  uint32_t addRun(ArrayRef<Word> words, const Word *first, Chunk *&tab,
                  uint32_t &offset) {
    SmallVector<DefinedImportData *, 8> run;
    const Word *w = first;
    do
      run.push_back(cast<DefinedImportData>(w->target));
    while (++w != words.end() && !w->startsRun);
    add(run, first->tail, tab, offset);
    return run.size();
  }

  // Lays the tables out in a chunk of section, which it returns.
  Blob *finish(COFFLinkerContext &ctx, StringRef section) {
    pool.finalize();
    auto *chunk = make<Blob>(
        ctx, section, IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
        ArrayRef<uint8_t>(), 8);
    chunk->data.resize(pool.getSize());
    pool.write(chunk->data.data());
    uint16_t rva = getTarget(ctx.config.machine).rvaRel;
    for (uint32_t i = 0, e = chunk->data.size(); i != e; i += 8)
      if (uint64_t key = read64le(&chunk->data[i]); key && !(key >> 63)) {
        write64le(&chunk->data[i], 0);
        chunk->fixups.push_back(
            {i, rva, nullptr, (hints.begin() + key - 1)->first});
      }
    for (auto [table, tab, offset] : uses) {
      *tab = chunk;
      *offset = pool.getOffset(table);
    }
    return chunk;
  }

private:
  StringTableBuilder pool{StringTableBuilder::RAW, Align(8)};
  MapVector<Chunk *, uint64_t> hints;
  std::vector<std::tuple<StringRef, Chunk **, uint32_t *>> uses;
};

// The words that begin the runs of a writer's words, and its words that are
// in no run, by the order of the DLL whose import they name.
static std::map<int, SmallVector<const Word *, 1>>
getRuns(COFFLinkerContext &ctx, ArrayRef<Word> words) {
  std::map<int, SmallVector<const Word *, 1>> runs;
  for (const Word &w : words)
    if (w.startsRun)
      runs[ctx.config.dllOrder[cast<DefinedImportData>(w.target)
                                   ->getDLLName()
                                   .lower()]]
          .push_back(&w);
  return runs;
}

void IdataContents::create(COFFLinkerContext &ctx) {
  std::vector<std::vector<DefinedImportData *>> v = binImports(ctx, imports);
  // Each run of words that the loader binds in place is the address table of
  // an import descriptor of its own, with a lookup table of its own. With
  // runs, every descriptor's lookup table lies in one pool.
  ArrayRef<Word> slots = ctx.words[size_t(WordWriter::Loader)];
  LookupPool pool;
  StringMap<Chunk *> names;
  // A DLL whose every import is held in such words has no descriptor of its
  // own, and its first run's takes that place in the directory, so that the
  // order in which the loader meets the DLLs is the order of the inputs.
  StringMap<size_t> places;

  // In hybrid images, EC and native code are usually very similar,
  // resulting in a highly similar set of imported symbols. Consequently,
  // their import tables can be shared, with ARM64X relocations handling any
  // differences. Identify matching import files used by EC and native code, and
  // merge them into a single hybrid import entry.
  if (ctx.hybridSymtab) {
    for (std::vector<DefinedImportData *> &syms : v) {
      std::vector<DefinedImportData *> hybridSyms;
      ImportFile *prev = nullptr;
      for (DefinedImportData *sym : syms) {
        ImportFile *file = sym->file;
        // At this stage, symbols are sorted by base name, ensuring that
        // compatible import files, if present, are adjacent. Check if the
        // current symbol's file imports the same symbol as the previously added
        // one (if any and if it was not already merged). Additionally, verify
        // that one of them is native while the other is EC. In rare cases,
        // separate matching import entries may exist within the same namespace,
        // which cannot be merged.
        if (!prev || file->isEC() == prev->isEC() ||
            !file->isSameImport(prev)) {
          // We can't merge the import file, just add it to hybridSyms
          // and set prev to its file so that we can try to match the next
          // symbol.
          hybridSyms.push_back(sym);
          prev = file;
          continue;
        }

        // A matching symbol may appear in syms in any order. The native variant
        // exposes a subset of EC symbols and chunks, so always use the EC
        // variant as the hybrid import file. If the native file was already
        // added, replace it with the EC symbol in hybridSyms. Otherwise, the EC
        // variant is already pushed, so we can simply merge it.
        if (file->isEC()) {
          hybridSyms.pop_back();
          hybridSyms.push_back(sym);
        }

        // Merge import files by storing their hybrid form in the corresponding
        // file class.
        prev->hybridFile = file;
        file->hybridFile = prev;
        prev = nullptr; // A hybrid import file cannot be merged again.
      }

      // Sort symbols by type: native-only files first, followed by merged
      // hybrid files, and then EC-only files.
      llvm::stable_sort(hybridSyms,
                        [](DefinedImportData *a, DefinedImportData *b) {
                          if (a->file->hybridFile)
                            return !b->file->hybridFile && b->file->isEC();
                          return !a->file->isEC() && b->file->isEC();
                        });
      syms = std::move(hybridSyms);
    }
  }

  // Create .idata contents for each DLL.
  for (std::vector<DefinedImportData *> &syms : v) {
    // An import held in a word has no entry in its DLL's tables, only the
    // hint and name that the words' lookup entries point to.
    StringRef dll = syms[0]->getDLLName();
    size_t kept = 0;
    for (DefinedImportData *s : syms) {
      if (!s->file->inSlot)
        syms[kept++] = s;
      else if (!s->getExternalName().empty())
        hints.push_back(s->file->hintName = make<HintNameChunk>(
                            s->getExternalName(), s->getOrdinal()));
    }
    syms.resize(kept);
    if (syms.empty()) {
      places[dll.lower()] = dirs.size();
      dirs.push_back(nullptr);
      continue;
    }
    // Create lookup and address tables. If they have external names,
    // we need to create hintName chunks to store the names.
    // If they don't (if they are import-by-ordinals), we store only
    // ordinal values to the table.
    size_t base = lookups.size();
    Chunk *lookupsTerminator = nullptr, *addressesTerminator = nullptr;
    uint32_t nativeOnly = 0;
    for (DefinedImportData *s : syms) {
      uint16_t ord = s->getOrdinal();
      HintNameChunk *hintChunk = nullptr;
      Chunk *lookupsChunk, *addressesChunk;

      if (s->getExternalName().empty()) {
        lookupsChunk = make<OrdinalOnlyChunk>(ctx, ord);
        addressesChunk = make<OrdinalOnlyChunk>(ctx, ord);
      } else {
        hintChunk = make<HintNameChunk>(s->getExternalName(), ord);
        s->file->hintName = hintChunk;
        lookupsChunk = make<LookupChunk>(ctx, hintChunk);
        addressesChunk = make<LookupChunk>(ctx, hintChunk);
        hints.push_back(hintChunk);
      }

      // Detect the first EC-only import in the hybrid IAT. Emit null chunk
      // as a terminator for the native view, and add an ARM64X relocation to
      // replace it with the correct import for the EC view.
      //
      // Additionally, for MSVC compatibility, store the lookup and address
      // chunks and append them at the end of EC-only imports, where a null
      // terminator chunk would typically be placed. Since they appear after
      // the native terminator, they will be ignored in the native view.
      // In the EC view, they should act as terminators, so emit ZEROFILL
      // relocations overriding them.
      if (ctx.config.machine == ARM64X && !lookupsTerminator &&
          s->file->isEC() && !s->file->hybridFile) {
        lookupsTerminator = lookupsChunk;
        addressesTerminator = addressesChunk;
        lookupsChunk = make<NullChunk>(ctx);
        addressesChunk = make<NullChunk>(ctx);

        Arm64XRelocVal relocVal = hintChunk;
        if (!hintChunk)
          relocVal = (1ULL << 63) | ord;
        ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE,
                               sizeof(uint64_t), lookupsChunk, relocVal);
        ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_VALUE,
                               sizeof(uint64_t), addressesChunk, relocVal);
        ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_ZEROFILL,
                               sizeof(uint64_t), lookupsTerminator);
        ctx.dynamicRelocs->add(IMAGE_DVRT_ARM64X_FIXUP_TYPE_ZEROFILL,
                               sizeof(uint64_t), addressesTerminator);
      }

      // The pair of a code range's bounds lies on 16 bytes, which the
      // padding before it, after another DLL's null entry, gives.
      if (s->getName().starts_with("__imp___llvm_code_start$"))
        addressesChunk->setAlignment(16);
      lookups.push_back(lookupsChunk);
      addresses.push_back(addressesChunk);

      if (s->file->isEC()) {
        auto chunk = make<AuxImportChunk>(s->file);
        auxIat.push_back(chunk);
        s->file->impECSym->setLocation(chunk);

        chunk = make<AuxImportChunk>(s->file);
        auxIatCopy.push_back(chunk);
        s->file->auxImpCopySym->setLocation(chunk);
      } else if (ctx.hybridSymtab) {
        // Fill the auxiliary IAT with null chunks for native-only imports.
        auxIat.push_back(make<NullChunk>(ctx));
        auxIatCopy.push_back(make<NullChunk>(ctx));
        ++nativeOnly;
      }
    }
    // Terminate with null values.
    lookups.push_back(lookupsTerminator ? lookupsTerminator
                                        : make<NullChunk>(ctx));
    addresses.push_back(addressesTerminator ? addressesTerminator
                                            : make<NullChunk>(ctx));
    if (ctx.symtab.isEC()) {
      auxIat.push_back(make<NullChunk>(ctx));
      auxIatCopy.push_back(make<NullChunk>(ctx));
    }

    for (int i = 0, e = syms.size(); i < e; ++i) {
      syms[i]->setLocation(addresses[base + i]);
      if (syms[i]->file->hybridFile)
        syms[i]->file->hybridFile->impSym->setLocation(addresses[base + i]);
    }

    // Create the import table header.
    dllNames.push_back(make<StringChunk>(syms[0]->getDLLName()));
    auto *dir = make<ImportDirectoryChunk>(dllNames.back());

    if (ctx.hybridSymtab && nativeOnly) {
      if (ctx.config.machine != ARM64X)
        // On pure ARM64EC targets, skip native-only imports in the import
        // directory.
        base += nativeOnly;
      else if (nativeOnly) {
        // If native-only imports exist, they will appear as a prefix to all
        // imports. Emit ARM64X relocations to skip them in the EC view.
        ctx.dynamicRelocs->add(
            IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA, 0,
            Arm64XRelocVal(
                dir, offsetof(ImportDirectoryTableEntry, ImportLookupTableRVA)),
            nativeOnly * sizeof(uint64_t));
        ctx.dynamicRelocs->add(
            IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA, 0,
            Arm64XRelocVal(dir, offsetof(ImportDirectoryTableEntry,
                                         ImportAddressTableRVA)),
            nativeOnly * sizeof(uint64_t));
      }
    }

    dir->lookupTab = lookups[base];
    dir->addressTab = addresses[base];
    dirs.push_back(dir);
    if (!slots.empty()) {
      pool.add(syms, 0, dir->lookupTab, dir->lookupOffset);
      names[syms[0]->getDLLName().lower()] = dllNames.back();
    }
  }

  // The loader looks a descriptor's DLL up as it reaches it, and finds one
  // that this load brings in only once it is mapped, so the runs' descriptors
  // follow every DLL's own, in the order of the DLLs.
  for (auto &[order, firsts] : getRuns(ctx, slots))
    for (const Word *w : firsts) {
      StringRef dll = cast<DefinedImportData>(w->target)->getDLLName();
      Chunk *&name = names[dll.lower()];
      if (!name)
        dllNames.push_back(name = make<StringChunk>(dll));
      auto *dir = make<ImportDirectoryChunk>(name);
      dir->addressTab = w->chunk;
      dir->addressOffset = w->offset;
      pool.addRun(slots, w, dir->lookupTab, dir->lookupOffset);
      auto place = places.find(dll.lower());
      if (place == places.end()) {
        dirs.push_back(dir);
      } else {
        dirs[place->second] = dir;
        places.erase(place);
      }
    }
  // The pool is the image's one chunk of lookup tables.
  if (!slots.empty())
    lookups.assign(1, pool.finish(ctx, ".idata$4"));
  // Add null terminator.
  dirs.push_back(make<NullChunk>(sizeof(ImportDirectoryTableEntry), 4));
}

std::vector<Chunk *> DelayLoadContents::getChunks() {
  std::vector<Chunk *> v;
  v.insert(v.end(), dirs.begin(), dirs.end());
  v.insert(v.end(), names.begin(), names.end());
  v.insert(v.end(), hintNames.begin(), hintNames.end());
  v.insert(v.end(), dllNames.begin(), dllNames.end());
  v.insert(v.end(), unloads.begin(), unloads.end());
  return v;
}

// Only a GUI or console image without /nooptdidat protects the table. A
// helper whose own object defines __MSSafeDelayLoadIAT, for a subsystem above
// 6.3, has it protected beside the IAT, unless /didatownsection puts it alone
// in a writable .didat; otherwise /guard:cf puts it there, and else it is
// unprotected.
DelayIatPlacement getDelayIatPlacement(COFFLinkerContext &ctx) {
  Configuration &config = ctx.config;
  if (config.noOptDidat ||
      (config.subsystem != IMAGE_SUBSYSTEM_WINDOWS_GUI &&
       config.subsystem != IMAGE_SUBSYSTEM_WINDOWS_CUI))
    return DelayIatPlacement::Data;
  bool safe = true;
  ctx.forEachSymtab([&](SymbolTable &symtab) {
    auto *helper = dyn_cast_or_null<DefinedCOFF>(symtab.delayLoadHelper);
    auto *sym = dyn_cast_or_null<DefinedCOFF>(
        symtab.findUnderscore("__MSSafeDelayLoadIAT"));
    safe &= !symtab.delayLoadHelper ||
            (helper && sym && helper->getFile() == sym->getFile());
  });
  if (safe &&
      std::make_pair(config.majorSubsystemVersion,
                     config.minorSubsystemVersion) > std::make_pair(6u, 3u))
    return config.didatOwnSection ? DelayIatPlacement::Didat
                                  : DelayIatPlacement::Idata;
  return config.guardCF != GuardCFLevel::Off ? DelayIatPlacement::Didat
                                             : DelayIatPlacement::Data;
}

// The names of what the link gives a DLL's gate, in the order of DelayGate's
// members, each followed by the DLL's name in lower case.
static const char *const delayGateNames[] = {"__gate_", "__gate_thunk_",
                                             "__ensure_"};

const DelayGate &getDelayGate(COFFLinkerContext &ctx, const ImportFile *file) {
  std::string dll = StringRef(file->dllName).lower();
  auto it = ctx.delayGates.find(dll);
  if (it != ctx.delayGates.end())
    return it->second;
  // That the runtime's routine is defined is checked where it is found to
  // be needed.
  auto *resolve = dyn_cast_or_null<Defined>(ctx.symtab.delayResolve);
  const uint32_t data = IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ;
  bool x64 = ctx.config.machine == AMD64;
  // The list, which the delay-load tables fill.
  auto *list = make<Blob>(ctx, ".rdata", data, ArrayRef<uint8_t>(), 4);
  ctx.blobs.push_back(list);
  // On x86-64 the stub that hands the runtime's routine the list is the
  // DLL's own, with its function table entry: where it begins and ends, and
  // the unwind record every such stub shares. An AArch64 guard hands the
  // list to the routine itself.
  Chunk *ensure = nullptr;
  if (x64) {
    SmallVector<Fixup, 2> fixups = {{4, IMAGE_REL_AMD64_REL32, nullptr, list}};
    if (resolve)
      fixups.push_back({9, IMAGE_REL_AMD64_REL32, resolve});
    ensure = getBlob(ctx, ".text",
                     IMAGE_SCN_CNT_CODE | IMAGE_SCN_MEM_READ |
                         IMAGE_SCN_MEM_EXECUTE,
                     ensureX64, fixups, 1);
    static const uint8_t entry[12] = {};
    getBlob(ctx, ".pdata", data, entry,
            {{0, IMAGE_REL_AMD64_ADDR32NB, nullptr, ensure},
             {4, IMAGE_REL_AMD64_ADDR32NB, nullptr, ensure,
              sizeof(ensureX64)},
             {8, IMAGE_REL_AMD64_ADDR32NB, nullptr,
              getBlob(ctx, ".rdata", data, ensureUnwindInfoX64, {}, 4)}},
            4);
  }

  // The gate slot is placed after the DLL's own table, and the gate's thunk
  // is known, once the tables are made.
  auto *slot = make<Blob>(ctx, ".didat", data, ArrayRef<uint8_t>(), 8);
  slot->data.resize(8);
  Chunk *chunks[] = {slot, nullptr, ensure};
  DelayGate gate;
  gate.list = list;
  Symbol **syms[] = {&gate.slot, &gate.thunk, &gate.ensure};
  for (size_t i = 0; i != (x64 ? 3 : 2); ++i) {
    // A name that an object referred to stands already, with nothing behind
    // it, which the thunk keeps until the tables are made. An object may
    // refer to the names, which are the link's, but not define them.
    StringRef name = saver().save(delayGateNames[i] + dll);
    Symbol *s = ctx.symtab.find(name);
    if (!ctx.symtab.getAux(s).gateOf)
      s = ctx.symtab.addSynthetic(name, chunks[i]);
    else if (chunks[i])
      replaceSymbol<DefinedSynthetic>(s, name, chunks[i]);
    if (isa<DefinedCOFF>(s))
      ctx.symtab.reportDuplicate(s, nullptr);
    *syms[i] = s;
  }
  if (!x64)
    gate.ensure = ctx.symtab.delayResolve;
  // The slot holds the thunk until the loader binds it; on ARM64 the thunk
  // plus one, which no bound address is, so that a guard tests its bit 0.
  slot->fixups.push_back({0, getTarget(ctx.config.machine).symbolicRel,
                          gate.thunk, nullptr, x64 ? 0 : 1});
  return ctx.delayGates[saver().save(dll)] = gate;
}

void makeNamedDelayGates(COFFLinkerContext &ctx) {
  // Only an image with a typed object keeps a DLL's own address of a
  // function, and so has gates.
  if (!ctx.symtab.delayResolve || !ctx.typedImage)
    return;
  for (ImportFile *file : ctx.importFileInstances) {
    if (!file->image || !file->image->delayed)
      continue;
    std::string dll = file->image->key.str();
    if (ctx.symtab.getAux(ctx.symtab.find(delayGateNames[0] + dll)).gateOf)
      continue;
    // An AArch64 image has no stub of the DLL's own to name.
    ArrayRef<const char *> names =
        ArrayRef(delayGateNames).drop_back(ctx.config.machine != AMD64);
    bool named = false;
    for (const char *prefix : names)
      named |= ctx.symtab.find(prefix + dll) ||
               ctx.symtab.find(("__imp_" + Twine(prefix) + dll).str());
    if (!named)
      continue;
    // The names stand for nothing until something live refers to one: the
    // gate, its stub and the import it binds are the image's only then.
    for (const char *prefix : names)
      ctx.symtab.symAux[ctx.symtab.addSynthetic(saver().save(prefix + dll),
                                                nullptr)]
          .gateOf = file;
    // With no pass to say what is live, every reference is.
    if (!ctx.config.doGC) {
      getDelayGate(ctx, file);
      file->symtab.symAux[file->impSym].demand |= Demand::InWord;
    }
  }
}

uint64_t DelayLoadContents::getDirSize() {
  return dirs.size() * sizeof(delay_import_directory_table_entry);
}

// Whether symtab's load thunks state their indexes, the form of an image of
// these targets on x86-64 and ARM64 with one view.
static bool isIndexed(const COFFLinkerContext &ctx, const SymbolTable &symtab) {
  return ctx.typedImage && !ctx.hybridSymtab && !symtab.isEC() &&
         (symtab.machine == AMD64 || symtab.machine == ARM64);
}

void DelayLoadContents::create() {
  std::vector<std::vector<DefinedImportData *>> v = binImports(ctx, imports);
  // The types of the functions whose addresses objects take, whose prefixes
  // the load thunks of an image of these targets carry.
  DenseMap<Symbol *, uint32_t> types;
  for (const COFFLinkerContext::TypeFlow &f :
       ctx.typePrefix ? ArrayRef(ctx.typeFlows)
                      : ArrayRef<COFFLinkerContext::TypeFlow>())
    if (f.when == COFFLinkerContext::TypeFlow::Taken && f.sym)
      types.try_emplace(f.sym, uint32_t(f.types[0]));
  ArrayRef<Word> words = ctx.words[size_t(WordWriter::Delay)];
  std::map<int, SmallVector<const Word *, 1>> runs = getRuns(ctx, words);
  LookupPool pool;
  std::vector<Chunk *> runDirs;
  uint16_t rva = getTarget(ctx.config.machine).rvaRel;

  // Create .didat contents for each DLL.
  for (std::vector<DefinedImportData *> &syms : v) {
    // Create the delay import table header.
    dllNames.push_back(make<StringChunk>(syms[0]->getDLLName()));
    auto *dir = make<DelayDirectoryChunk>(dllNames.back());

    size_t base = addresses.size();
    ctx.forEachSymtab([&](SymbolTable &symtab) {
      if (symtab.isEC()) {
        if (ctx.config.machine == ARM64X) {
          // For hybrid images, emit null-terminated native import entries
          // followed by null-terminated EC entries. If a view is missing
          // imports for a given module, only terminators are emitted. Emit
          // ARM64X relocations to skip native entries in the EC view.
          ctx.dynamicRelocs->add(
              IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA, 0,
              Arm64XRelocVal(dir, offsetof(delay_import_directory_table_entry,
                                           DelayImportAddressTable)),
              (addresses.size() - base) * sizeof(uint64_t));
          ctx.dynamicRelocs->add(
              IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA, 0,
              Arm64XRelocVal(dir, offsetof(delay_import_directory_table_entry,
                                           DelayImportNameTable)),
              (addresses.size() - base) * sizeof(uint64_t));
          if (ctx.config.delayUnload)
            ctx.dynamicRelocs->add(
                IMAGE_DVRT_ARM64X_FIXUP_TYPE_DELTA, 0,
                Arm64XRelocVal(dir, offsetof(delay_import_directory_table_entry,
                                             UnloadDelayImportTable)),
                (addresses.size() - base) * sizeof(uint64_t));
        } else {
          base = addresses.size();
        }
      }

      Chunk *tm = nullptr;
      bool indexed = isIndexed(ctx, symtab);
      SmallVector<IndexThunkChunk *, 0> indexThunks;

      for (DefinedImportData *s : syms) {
        // Process only the symbols belonging to the current symtab.
        if (symtab.isEC() != s->file->isEC())
          continue;

        if (!tm) {
          tm = newTailMergeChunk(symtab, dir);
          Chunk *pdataChunk = newTailMergePDataChunk(symtab, tm);
          if (pdataChunk)
            pdata.push_back(pdataChunk);
        }

        Chunk *t;
        if (indexed) {
          auto *it = make<IndexThunkChunk>(symtab.machine,
                                           addresses.size() - base, tm);
          if (auto type = types.find(s->file->thunkSym); type != types.end()) {
            const Target &target = getTarget(symtab.machine);
            Blob *prefix = target.makeOverrideThunk(
                ctx, target.getTypePrefix(ctx, type->second), FormClass::None,
                nullptr);
            thunks.push_back(prefix);
            it->prefix = prefix->getSize();
            it->setAlignment(16);
          }
          indexThunks.push_back(it);
          t = it;
        } else {
          t = newThunkChunk(s, tm);
        }
        auto *a = make<DelayAddressChunk>(ctx, t);
        addresses.push_back(a);
        if (ctx.config.delayUnload)
          unloads.push_back(make<DelayAddressChunk>(ctx, t));
        s->setLocation(a);
        thunks.push_back(t);
        StringRef extName = s->getExternalName();
        if (extName.empty()) {
          names.push_back(make<OrdinalOnlyChunk>(ctx, s->getOrdinal()));
        } else {
          auto *c = make<HintNameChunk>(extName, s->getOrdinal());
          names.push_back(make<LookupChunk>(ctx, c));
          hintNames.push_back(c);
          s->file->hintName = c;
        }
        // Add a synthetic symbol for this load thunk, using the
        // "__imp___load" prefix, in case this thunk needs to be added to the
        // list of valid call targets for Control Flow Guard. An import by
        // ordinal takes its symbol's name.
        StringRef symName = saver().save(
            "__imp___load_" + (extName.empty()
                                   ? s->getName().substr(strlen("__imp_"))
                                   : extName));
        s->loadThunkSym =
            cast<DefinedSynthetic>(symtab.addSynthetic(symName, t));

        if (symtab.isEC()) {
          auto chunk = make<AuxImportChunk>(s->file);
          auxIat.push_back(chunk);
          s->file->impECSym->setLocation(chunk);

          chunk = make<AuxImportChunk>(s->file);
          auxIatCopy.push_back(chunk);
          s->file->auxImpCopySym->setLocation(chunk);
        } else if (ctx.config.machine == ARM64X) {
          // Fill the auxiliary IAT with null chunks for native imports.
          auxIat.push_back(make<NullChunk>(ctx));
          auxIatCopy.push_back(make<NullChunk>(ctx));
        }
      }

      if (tm && indexed) {
        // A jmp of a byte reaches the tail merge across what follows it, each
        // prefix with the most padding its alignment takes.
        uint32_t after = 0;
        for (IndexThunkChunk *it : llvm::reverse(indexThunks)) {
          it->near = after < 128;
          after += it->getSize() + (it->prefix ? it->prefix + 15 : 0);
        }
        if (symtab.machine == AMD64)
          static_cast<TailMergeChunkX64 *>(tm)->slots = addresses[base];
        else
          static_cast<TailMergeChunkARM64 *>(tm)->slots = addresses[base];
      }
      if (tm) {
        thunks.push_back(tm);
        StringRef tmName =
            saver().save("__tailMerge_" + syms[0]->getDLLName().lower());
        symtab.addSynthetic(tmName, tm);
      }

      // Skip terminators on pure ARM64EC target if there are no native imports.
      if (!tm && !symtab.isEC() && ctx.config.machine != ARM64X)
        return;

      // Terminate with null values.
      addresses.push_back(make<NullChunk>(ctx, 8));
      names.push_back(make<NullChunk>(ctx, 8));
      if (ctx.config.delayUnload)
        unloads.push_back(make<NullChunk>(ctx, 8));
      if (ctx.symtab.isEC()) {
        auxIat.push_back(make<NullChunk>(ctx, 8));
        auxIatCopy.push_back(make<NullChunk>(ctx, 8));
      }
    });

    auto *mh = make<NullChunk>(8, 8);
    moduleHandles.push_back(mh);

    // Fill the delay import table header fields.
    dir->moduleHandle = mh;
    dir->addressTab = addresses[base];
    dir->nameTab = names[base];
    // The unload tables copy each DLL's own entries, and no gate's slot.
    if (ctx.config.delayUnload)
      dir->unloadTab = unloads[base - addresses.size() + unloads.size()];
    dirs.push_back(dir);

    auto it = ctx.delayGates.find(syms[0]->getDLLName().lower());
    if (it == ctx.delayGates.end())
      continue;
    // The gate imports the first function whose address is the DLL's own,
    // else the DLL's first, and holds that function's thunk until bound: a
    // one-word table after the DLL's own, whose descriptor follows the DLL's,
    // so that the first descriptor's table is never a run's.
    const DelayGate &gate = it->second;
    DefinedImportData *first = syms[0];
    for (DefinedImportData *s : llvm::reverse(syms))
      if (s->file->ownAddress)
        first = s;
    replaceSymbol<DefinedSynthetic>(gate.thunk, gate.thunk->getName(),
                                    first->loadThunkSym->getChunk());
    // What the runtime resolves, in this order: the DLL's own table, the
    // tables of each run of its words that the loader binds in place, whose
    // descriptors follow every DLL's own, each word of its that the program
    // can write, which the runtime exchanges once the tables are bound, and
    // the gate's table.
    SmallVector<std::pair<DelayDirectoryChunk *, uint32_t>, 4> tables = {
        {dir, uint32_t(addresses.size() - base - 1)}};
    Word slot = {cast<DefinedSynthetic>(gate.slot)->getChunk(), 0, first, 0};
    addresses.push_back(slot.chunk);
    addresses.push_back(make<NullChunk>(ctx, 8));
    SmallVector<const Word *, 4> exchanged, firsts;
    for (const Word *w : runs[ctx.config.dllOrder[it->first.str()]])
      (w->kind == DelayWord::Exchange ? exchanged : firsts).push_back(w);
    firsts.push_back(&slot);
    for (const Word *w : firsts) {
      auto *d = make<DelayDirectoryChunk>(dir->dllName);
      d->moduleHandle = mh;
      d->addressTab = w->chunk;
      d->addressOffset = w->offset;
      tables.push_back(
          {d, pool.addRun(w == &slot ? ArrayRef(slot) : words, w, d->nameTab,
                          d->nameOffset)});
      (w == &slot ? dirs : runDirs).push_back(d);
    }
    // The list: the counts of tables and of words, each table as its
    // descriptor, first word and count, and each word with the function's
    // entry and the thunk it holds.
    auto *list = static_cast<Blob *>(gate.list);
    tables.back().first->list = list;
    uint32_t numTables = tables.size() - 1;
    list->data.resize(8 + 12 * (tables.size() + exchanged.size()));
    write32le(&list->data[0], numTables);
    write32le(&list->data[4], exchanged.size());
    for (auto [j, table] : llvm::enumerate(tables)) {
      // The gate's entry follows the words'.
      uint32_t at = j < numTables ? 8 + 12 * j : list->data.size() - 12;
      write32le(&list->data[at + 8], table.second);
      list->fixups.append({{at, rva, nullptr, table.first},
                           {at + 4, rva, nullptr, table.first->addressTab,
                            table.first->addressOffset}});
    }
    for (auto [j, w] : llvm::enumerate(exchanged)) {
      auto *imp = cast<DefinedImportData>(w->target);
      uint32_t at = 8 + 12 * (numTables + j);
      list->fixups.append({{at, rva, nullptr, w->chunk, w->offset},
                           {at + 4, rva, imp},
                           {at + 8, rva, imp->loadThunkSym}});
    }
  }
  if (!ctx.delayGates.empty())
    names.push_back(pool.finish(ctx, ".didat"));
  dirs.insert(dirs.end(), runDirs.begin(), runDirs.end());

  ctx.forEachSymtab([&](SymbolTable &symtab) {
    if (symtab.tailMergeUnwindInfoChunk)
      unwindinfo.push_back(symtab.tailMergeUnwindInfoChunk);
  });
  // Add null terminator.
  dirs.push_back(
      make<NullChunk>(sizeof(delay_import_directory_table_entry), 4));
}

Chunk *DelayLoadContents::newTailMergeChunk(SymbolTable &symtab, Chunk *dir) {
  auto helper = cast_or_null<Defined>(symtab.delayLoadHelper);
  switch (symtab.machine) {
  case AMD64:
  case ARM64EC:
    return make<TailMergeChunkX64>(dir, helper);
  case I386:
    return make<TailMergeChunkX86>(ctx, dir, helper);
  case ARMNT:
    return make<TailMergeChunkARM>(ctx, dir, helper);
  case ARM64:
    return make<TailMergeChunkARM64>(dir, helper);
  default:
    llvm_unreachable("unsupported machine type");
  }
}

Chunk *DelayLoadContents::newTailMergePDataChunk(SymbolTable &symtab,
                                                 Chunk *tm) {
  switch (symtab.machine) {
  case AMD64:
  case ARM64EC:
    if (!symtab.tailMergeUnwindInfoChunk)
      symtab.tailMergeUnwindInfoChunk =
          make<TailMergeUnwindInfoX64>(isIndexed(ctx, symtab));
    return make<TailMergePDataChunkX64>(tm, symtab.tailMergeUnwindInfoChunk);
  case ARM64: {
    // Packed: 29 instructions, or 31 that form the slot from an index, a
    // frame record of 224 bytes that x29 points to, and the one epilogue at
    // the end.
    uint8_t entry[] = {0, 0, 0, 0, 0x75, 0x00, 0x60, 0x07};
    if (isIndexed(ctx, symtab))
      entry[4] = 0x7d;
    auto *pdata = make<Blob>(
        ctx, ".pdata", IMAGE_SCN_CNT_INITIALIZED_DATA | IMAGE_SCN_MEM_READ,
        entry, 4);
    pdata->fixups.push_back({0, IMAGE_REL_ARM64_ADDR32NB, nullptr, tm});
    return pdata;
  }
    // FIXME: Add support for other architectures.
  default:
    return nullptr; // Just don't generate unwind info.
  }
}

Chunk *DelayLoadContents::newThunkChunk(DefinedImportData *s,
                                        Chunk *tailMerge) {
  switch (s->file->getMachineType()) {
  case AMD64:
  case ARM64EC:
    return make<ThunkChunkX64>(s, tailMerge);
  case I386:
    return make<ThunkChunkX86>(ctx, s, tailMerge);
  case ARMNT:
    return make<ThunkChunkARM>(ctx, s, tailMerge);
  case ARM64:
    return make<ThunkChunkARM64>(s, tailMerge);
  default:
    llvm_unreachable("unsupported machine type");
  }
}

void createEdataChunks(SymbolTable &symtab, std::vector<Chunk *> &chunks) {
  unsigned baseOrdinal = 1 << 16, maxOrdinal = 0;
  for (Export &e : symtab.exports) {
    baseOrdinal = std::min(baseOrdinal, (unsigned)e.ordinal);
    maxOrdinal = std::max(maxOrdinal, (unsigned)e.ordinal);
  }
  // Ordinals must start at 1 as suggested in:
  // https://learn.microsoft.com/en-us/cpp/build/reference/export-exports-a-function?view=msvc-170
  assert(baseOrdinal >= 1);

  auto *dllName =
      make<StringChunk>(sys::path::filename(symtab.ctx.config.outputFile));
  auto *addressTab = make<AddressTableChunk>(symtab, baseOrdinal, maxOrdinal);
  std::vector<Chunk *> names;
  for (Export &e : symtab.exports)
    if (!e.noname)
      names.push_back(e.nameChunk = make<StringChunk>(e.exportName));

  std::vector<Chunk *> forwards;
  for (Export &e : symtab.exports) {
    if (e.forwardTo.empty())
      continue;
    e.forwardChunk = make<StringChunk>(e.forwardTo);
    forwards.push_back(e.forwardChunk);
  }

  auto *nameTab = make<NamePointersChunk>(names);
  auto *ordinalTab =
      make<ExportOrdinalChunk>(symtab, baseOrdinal, names.size());
  auto *dir =
      make<ExportDirectoryChunk>(baseOrdinal, maxOrdinal, names.size(), dllName,
                                 addressTab, nameTab, ordinalTab);
  chunks.push_back(dir);
  chunks.push_back(dllName);
  chunks.push_back(addressTab);
  chunks.push_back(nameTab);
  chunks.push_back(ordinalTab);
  chunks.insert(chunks.end(), names.begin(), names.end());
  chunks.insert(chunks.end(), forwards.begin(), forwards.end());
}

} // namespace lld::coff
