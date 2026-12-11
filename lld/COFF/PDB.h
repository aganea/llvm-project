//===- PDB.h ----------------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_PDB_H
#define LLD_COFF_PDB_H

#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include <optional>

namespace llvm::codeview {
union DebugInfo;
}

namespace lld {
class Timer;

namespace coff {
class SectionChunk;
class COFFLinkerContext;

// The part of the PDB that startPDB() builds ahead of createPDB().
class PDBStart {
public:
  virtual ~PDBStart();
};

// With ghashes, start merging the types of the inputs on another thread once
// the inputs are final, while ICF and the output's layout and sections run on
// this one. createPDB() waits for it and continues.
void startPDB(COFFLinkerContext &ctx);

void createPDB(COFFLinkerContext &ctx, llvm::ArrayRef<uint8_t> sectionTable,
               llvm::codeview::DebugInfo *buildId);

std::optional<std::pair<llvm::StringRef, uint32_t>>
getFileLineCodeView(const SectionChunk *c, uint32_t addr);

// For statistics
struct PDBStats {
  uint64_t globalSymbols = 0;
  uint64_t moduleSymbols = 0;
  uint64_t publicSymbols = 0;
  uint64_t nbTypeRecords = 0;
  uint64_t nbTypeRecordsBytes = 0;
  uint64_t nbTPIrecords = 0;
  uint64_t nbIPIrecords = 0;
  uint64_t strTabSize = 0;
  std::string largeInputTypeRecs;
};

} // namespace coff
} // namespace lld

#endif
