//===- CommonLinkerContext.h ------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Entry point for all global state in lldCommon. The objective is for LLD to be
// used "as a library" in a thread-safe manner.
//
// Instead of program-wide globals or function-local statics, we prefer
// aggregating all "global" states into a heap-based structure
// (CommonLinkerContext). This also achieves deterministic initialization &
// shutdown for all "global" states.
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COMMON_COMMONLINKINGCONTEXT_H
#define LLD_COMMON_COMMONLINKINGCONTEXT_H

#include "lld/Common/ErrorHandler.h"
#include "lld/Common/Memory.h"
#include "llvm/Support/StringSaver.h"
#include <vector>

namespace llvm {
class raw_ostream;
} // namespace llvm

namespace lld {
struct SpecificAllocBase;
class CommonLinkerContext {
public:
  CommonLinkerContext();
  virtual ~CommonLinkerContext();

  static void destroy();

  llvm::BumpPtrAllocator bAlloc;
  llvm::StringSaver saver{bAlloc};
  llvm::UniqueStringSaver uniqueSaver{bAlloc};
  llvm::DenseMap<void *, SpecificAllocBase *> instances;

  ErrorHandler e;
};

// Retrieve the global state. Currently only one state can exist per process,
// but in the future we plan on supporting an arbitrary number of LLD instances
// in a single process.
CommonLinkerContext &commonContext();

template <typename T = CommonLinkerContext> T &context() {
  return static_cast<T &>(commonContext());
}

bool hasContext();

inline llvm::BumpPtrAllocator &bAlloc() { return context().bAlloc; }
inline llvm::StringSaver &saver() { return context().saver; }
inline llvm::UniqueStringSaver &uniqueSaver() { return context().uniqueSaver; }

// One entry per make<T>() arena, describing how much memory it holds.
struct ArenaAllocStat {
  llvm::StringRef typeName; // e.g. "lld::coff::SectionChunk"
  size_t totalMemory;       // reserved slab bytes (also the peak; see below)
  size_t objectSize;        // sizeof(T)
};

// Returns per-type arena memory usage for every make<T>() arena tracked by the
// current context, sorted by descending totalMemory. Because these arenas are
// never freed until link teardown, the reported sizes are also their peak
// sizes. NOTE: raw heap/STL allocations (DenseMaps, std::vector, the PDB
// builder, LTO) and thread-local arenas (makeThreadLocal) are NOT included.
std::vector<ArenaAllocStat> getArenaAllocStats();

// Returns the peak resident/working set of the whole process in bytes, as
// reported by the OS (PeakWorkingSetSize on Windows, ru_maxrss elsewhere), or 0
// if the platform does not provide it. Unlike getArenaAllocStats(), this is the
// ground-truth high-water mark for all memory (arenas + heap + mmap + STL).
size_t getPeakRSS();
} // namespace lld

#endif
