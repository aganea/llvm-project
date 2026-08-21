//===- CommonLinkerContext.cpp --------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "lld/Common/CommonLinkerContext.h"
#include "lld/Common/ErrorHandler.h"
#include "lld/Common/Memory.h"

#include "llvm/ADT/STLExtras.h"

// Included after the LLVM headers so that <windows.h>'s macros cannot leak
// into them.
#if defined(_WIN32)
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
// <psapi.h> must follow <windows.h>.
#include <psapi.h>
#elif defined(__unix__) || defined(__APPLE__)
#include <sys/resource.h>
#endif

using namespace llvm;
using namespace lld;

// Reference to the current LLD instance. This is a temporary situation, until
// we pass this context everywhere by reference, or we make it a thread_local,
// as in https://reviews.llvm.org/D108850?id=370678 where each thread can be
// associated with a LLD instance. Only then will LLD be free of global
// state.
static CommonLinkerContext *lctx;

CommonLinkerContext::CommonLinkerContext() {
  // A nested context, e.g. the dynamic debugging link, does not install itself.
  if (lctx)
    return;

  lctx = this;
}

CommonLinkerContext::~CommonLinkerContext() {
  assert(lctx);
  // Explicitly call the destructors since we created the objects with placement
  // new in SpecificAlloc::create().
  for (auto &it : instances)
    it.second->~SpecificAllocBase();

  if (lctx == this)
    lctx = nullptr;
}

CommonLinkerContext &lld::commonContext() {
  assert(lctx);
  return *lctx;
}

bool lld::hasContext() { return lctx != nullptr; }

void CommonLinkerContext::destroy() {
  if (lctx == nullptr)
    return;
  delete lctx;
}

std::vector<ArenaAllocStat> lld::getArenaAllocStats() {
  CommonLinkerContext &ctx = commonContext();
  std::vector<ArenaAllocStat> stats;
  stats.reserve(ctx.instances.size());
  for (auto &it : ctx.instances)
    stats.push_back({it.second->getTypeName(), it.second->getTotalMemory(),
                     it.second->getObjectSize()});
  // Sort by descending memory, with the type name as a deterministic tie-break
  // (the instances map iteration order is not deterministic).
  llvm::sort(stats, [](const ArenaAllocStat &a, const ArenaAllocStat &b) {
    if (a.totalMemory != b.totalMemory)
      return a.totalMemory > b.totalMemory;
    return a.typeName < b.typeName;
  });
  return stats;
}

size_t lld::getPeakRSS() {
#if defined(_WIN32)
  PROCESS_MEMORY_COUNTERS pmc;
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc)))
    return pmc.PeakWorkingSetSize;
  return 0;
#elif defined(__unix__) || defined(__APPLE__)
  struct rusage ru;
  if (getrusage(RUSAGE_SELF, &ru) != 0)
    return 0;
#if defined(__APPLE__)
  return static_cast<size_t>(ru.ru_maxrss); // Darwin reports bytes.
#else
  return static_cast<size_t>(ru.ru_maxrss) * 1024; // Linux/BSD report kilobytes.
#endif
#else
  return 0;
#endif
}
