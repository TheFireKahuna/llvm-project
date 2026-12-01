//===-- cpu_model/aarch64/hwcap_windows.c - AArch64 HWCAP on Windows ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// A processor's features on Windows Itanium and NT-POSIX, in the words of
// ELF's auxiliary vector, AT_HWCAP and AT_HWCAP2, so that an indirect
// function's resolver and the multiversioned functions read them as they do
// on Linux: those Windows states, and those that every processor the triple
// supports has and Windows does not state. Any other feature is absent.
//
//===----------------------------------------------------------------------===//

#include "hwcap.inc"
#include <stdint.h>

// Below 64, a feature is the byte of KUSER_SHARED_DATA.ProcessorFeatures,
// mapped at 0x7ffe0274 in every process, that ntdll's predicate reads; above,
// only ntdll's predicate knows it.
__declspec(dllimport) unsigned char RtlIsProcessorFeaturePresent(unsigned F);

uint64_t __llvm_getauxval(uint64_t Type) {
  // A feature of Windows, a second that it needs as well or 0, the word it
  // sets, and the bits it sets there.
  static const struct {
    uint8_t Feature, Also, Word;
    uint64_t Bits;
  } Features[] = {
      // clang-format off
      {30, 0, 0, HWCAP_AES | HWCAP_PMULL | HWCAP_SHA1 | HWCAP_SHA2}, // V8_CRYPTO
      {31, 0, 0, HWCAP_CRC32},                     // V8_CRC32
      {34, 0, 0, HWCAP_ATOMICS},                   // V81_ATOMIC
      {43, 0, 0, HWCAP_ASIMDDP},                   // V82_DP
      {44, 0, 0, HWCAP_JSCVT},                     // V83_JSCVT
      {45, 0, 0, HWCAP_LRCPC},                     // V83_LRCPC
      {46, 0, 0, HWCAP_SVE},                       // SVE
      {47, 0, 1, HWCAP2_SVE2},                     // SVE2
      {50, 0, 1, HWCAP2_SVEPMULL},                 // SVE_PMULL128
      {51, 0, 1, HWCAP2_SVEBITPERM},               // SVE_BITPERM
      {55, 0, 1, HWCAP2_SVESHA3},                  // SVE_SHA3
      {56, 0, 1, HWCAP2_SVESM4},                   // SVE_SM4
      {56, 0, 0, HWCAP_SM4},                       // SVE_SM4, which needs SM4
      {58, 0, 1, HWCAP2_SVEF32MM},                 // SVE_F32MM
      {59, 0, 1, HWCAP2_SVEF64MM},                 // SVE_F64MM
      {64, 65, 0, HWCAP_SHA3 | HWCAP_SHA512},      // SHA3, SHA512
      {66, 0, 1, HWCAP2_I8MM},                     // V82_I8MM
      {67, 0, 0, HWCAP_FPHP | HWCAP_ASIMDHP},      // V82_FP16
      {68, 0, 1, HWCAP2_BF16},                     // V86_BF16
      {70, 0, 1, HWCAP2_SME},                      // SME
      {71, 0, 1, HWCAP2_SME2},                     // SME2
      {85, 0, 1, HWCAP2_SME_F64F64},               // SME_F64F64
      {86, 0, 1, HWCAP2_SME_I16I64},               // SME_I16I64
      // clang-format on
  };
  // The ARM64 ABI presupposes the floating-point and SIMD registers.
  uint64_t Words[2] = {HWCAP_FP | HWCAP_ASIMD, 0};
#if defined(__ARM_FEATURE_QRDMX)
  Words[0] |= HWCAP_ASIMDRDM;
#endif
  for (unsigned I = 0; I != sizeof(Features) / sizeof(Features[0]); ++I)
    if (RtlIsProcessorFeaturePresent(Features[I].Feature) &&
        (!Features[I].Also || RtlIsProcessorFeaturePresent(Features[I].Also)))
      Words[Features[I].Word] |= Features[I].Bits;
  return Type == AT_HWCAP ? Words[0] : Type == AT_HWCAP2 ? Words[1] : 0;
}
