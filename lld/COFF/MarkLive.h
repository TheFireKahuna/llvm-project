//===- MarkLive.h -----------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_MARKLIVE_H
#define LLD_COFF_MARKLIVE_H

#include "lld/Common/LLVM.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/SmallVector.h"

namespace lld::coff {

class COFFLinkerContext;

class SectionChunk;
class Symbol;

// Marks what the roots reach. With late, roots found once the image has been
// marked, it marks what those reach beside it, and returns the sections that
// this brought in.
void markLive(COFFLinkerContext &ctx, ArrayRef<Symbol *> late = {},
              SmallVector<SectionChunk *, 8> *added = nullptr);

} // namespace lld::coff

#endif // LLD_COFF_MARKLIVE_H
