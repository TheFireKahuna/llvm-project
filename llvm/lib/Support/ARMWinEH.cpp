//===-- ARMWinEH.cpp - Windows on ARM EH Support Functions ------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/Support/ARMWinEH.h"
#include "llvm/Support/MathExtras.h"
#include <algorithm>

namespace llvm {
namespace ARM {
namespace WinEH {
std::pair<uint16_t, uint32_t> SavedRegisterMask(const RuntimeFunction &RF,
                                                bool Prologue) {
  uint8_t NumRegisters = RF.Reg();
  uint8_t RegistersVFP = RF.R();
  uint8_t LinkRegister = RF.L();
  uint8_t ChainedFrame = RF.C();

  uint16_t GPRMask = (ChainedFrame << 11);
  uint32_t VFPMask = 0;

  if (Prologue) {
    GPRMask |= (LinkRegister << 14);
  } else {
    // If Ret != 0, we pop into Lr and return later
    if (RF.Ret() != ReturnType::RT_POP)
      GPRMask |= (LinkRegister << 14);
    else if (!RF.H()) // If H == 0, we pop directly into Pc
      GPRMask |= (LinkRegister << 15);
    // else, Ret == 0 && H == 1, we pop into Pc separately afterwards
  }

  if (RegistersVFP)
    VFPMask |= (((1 << ((NumRegisters + 1) % 8)) - 1) << 8);
  else
    GPRMask |= (((1 << (NumRegisters + 1)) - 1) << 4);

  if ((PrologueFolding(RF) && Prologue) || (EpilogueFolding(RF) && !Prologue))
    GPRMask |= (((1 << ((RF.StackAdjust() & 0x3) + 1)) - 1)
                << (~RF.StackAdjust() & 0x3));

  return {GPRMask, VFPMask};
}
// Appends \p Code of \p Bytes bytes, low byte first. The codes are gathered in
// prologue order and reversed once, so that each one's first byte is its
// opcode.
static void putCode(SmallVectorImpl<uint8_t> &Codes, uint32_t Code,
                    unsigned Bytes) {
  for (unsigned I = 0; I != Bytes; ++I)
    Codes.push_back(Code >> 8 * I);
}

// One decrement of any size, as Windows expands a packed word's locals.
static void putAlloc(SmallVectorImpl<uint8_t> &Codes, uint32_t Bytes) {
  uint32_t Units = Bytes / 16;
  if (Bytes >= 0x4000)
    putCode(Codes, 0xe0000000 | Units, 4);
  else if (Bytes >= 0x200)
    putCode(Codes, 0xc000 | Units, 2);
  else
    putCode(Codes, Units, 1);
}

bool expandPackedARM64(const RuntimeFunctionARM64 &RF, uint32_t Length,
                       SmallVectorImpl<uint8_t> &Record) {
  bool Fragment = RF.Flag() == RuntimeFunctionFlag::RFF_PackedFragment;
  if ((!Fragment && RF.Flag() != RuntimeFunctionFlag::RFF_Packed) || RF.H() ||
      Length / 4 > 0x3ffff)
    return false;
  unsigned RegI = RF.RegI(), CR = RF.CR();
  unsigned FpCount = RF.RegF() ? RF.RegF() + 1 : 0;
  unsigned SaveSlots = (RegI + (CR == 1) + FpCount + 1) & ~1u;
  int LocalSlots = RF.FrameSize() * 2 - int(SaveSlots);
  // The first save allocates every save slot; a frame record is set up below
  // the locals.
  SmallVector<uint8_t, 32> Codes;
  bool Saved = false, Frame = false;
  unsigned Slot = 0, I = 0, F = 0;
  putCode(Codes, 0xe4, 1);
  if (CR == 2)
    putCode(Codes, 0xfc, 1);
  if (RegI == 1 && CR == 1) {
    putAlloc(Codes, SaveSlots * 8);
    Saved = true;
  }
  for (; I < (RegI & ~1u); I += 2, Slot += 2)
    putCode(Codes,
            (std::exchange(Saved, true) ? 0xc800 | Slot
                                        : 0xcc00 | (SaveSlots - 1)) |
                I << 6,
            2);
  if (RegI & 1 && CR == 1) {
    putCode(Codes, 0xd600 | I / 2 << 6 | Slot, 2);
    Slot += 2;
  } else if (RegI & 1) {
    putCode(Codes,
            std::exchange(Saved, true) ? 0xd000 | I << 6 | Slot
                                       : 0xd400 | I << 5 | (SaveSlots - 1),
            2);
    ++Slot;
  } else if (CR == 1) {
    putCode(Codes,
            std::exchange(Saved, true) ? 0xd2c0 | Slot
                                       : 0xd560 | (SaveSlots - 1),
            2);
    ++Slot;
  }
  for (; F < (FpCount & ~1u); F += 2, Slot += 2)
    putCode(Codes,
            (std::exchange(Saved, true) ? 0xd800 | Slot
                                        : 0xda00 | (SaveSlots - 1)) |
                F << 6,
            2);
  if (FpCount & 1)
    putCode(Codes,
            std::exchange(Saved, true) ? 0xdc00 | F << 6 | Slot
                                       : 0xde00 | F << 5 | (SaveSlots - 1),
            2);
  if (LocalSlots > 0 && CR >= 2) {
    if (LocalSlots > 0x40) {
      putAlloc(Codes, LocalSlots * 8);
      putCode(Codes, 0x40, 1);
    } else {
      putCode(Codes, 0x80 | (LocalSlots - 1), 1);
    }
    putCode(Codes, 0xe1, 1);
    Frame = true;
  } else if (LocalSlots > 0) {
    putAlloc(Codes, LocalSlots * 8);
  }
  if (Fragment)
    putCode(Codes, 0xe5, 1);
  std::reverse(Codes.begin(), Codes.end());
  // The length, and of a whole function the one epilogue that ends it, whose
  // codes begin past set_fp; a fragment has none.
  uint32_t Header = Length / 4 | uint32_t(Codes.size() + 3) / 4 << 27;
  if (!Fragment)
    Header |= 1u << 21 | uint32_t(Frame) << 22;
  putCode(Record, Header, 4);
  Record.append(Codes);
  Record.resize(alignTo(Record.size(), 4));
  return true;
}

} // namespace WinEH
} // namespace ARM
} // namespace llvm

