//===- COFFLinkerContext.h --------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_COFF_COFFLINKERCONTEXT_H
#define LLD_COFF_COFFLINKERCONTEXT_H

#include "Chunks.h"
#include "Config.h"
#include "DebugTypes.h"
#include "Driver.h"
#include "InputFiles.h"
#include "PDB.h"
#include "SymbolTable.h"
#include "Writer.h"
#include "lld/Common/CommonLinkerContext.h"
#include "lld/Common/Filesystem.h"
#include "lld/Common/Timer.h"
#include <atomic>
#include <mutex>

namespace lld::coff {

class COFFLinkerContext : public CommonLinkerContext {
public:
  COFFLinkerContext();
  COFFLinkerContext(const COFFLinkerContext &) = delete;
  COFFLinkerContext &operator=(const COFFLinkerContext &) = delete;
  ~COFFLinkerContext() = default;

  LinkerDriver driver;
  SymbolTable symtab;
  COFFOptTable optTable;

  // A native ARM64 symbol table on ARM64X target.
  std::optional<SymbolTable> hybridSymtab;

  // Returns the appropriate symbol table for the specified machine type.
  SymbolTable &getSymtab(llvm::COFF::MachineTypes machine) {
    if (hybridSymtab && machine == ARM64)
      return *hybridSymtab;
    return symtab;
  }

  // Invoke the specified callback for each symbol table.
  void forEachSymtab(std::function<void(SymbolTable &symtab)> f) {
    // If present, process the native symbol table first.
    if (hybridSymtab)
      f(*hybridSymtab);
    f(symtab);
  }

  // Invoke the specified callback for each active symbol table,
  // skipping the native symbol table on pure ARM64EC targets.
  void forEachActiveSymtab(std::function<void(SymbolTable &symtab)> f) {
    if (symtab.ctx.config.machine == ARM64X)
      f(*hybridSymtab);
    f(symtab);
  }

  std::vector<ObjFile *> objFileInstances;
  std::map<std::string, PDBInputFile *> pdbInputFileInstances;
  std::vector<ImportFile *> importFileInstances;
  std::int64_t consumedInputsSize = 0;

  MergeChunk *mergeChunkInstances[Log2MaxSectionAlignment + 1] = {};

  /// All sources of type information in the program.
  std::vector<TpiSource *> tpiSourceList;

  void addTpiSource(TpiSource *tpi) { tpiSourceList.push_back(tpi); }

  std::map<llvm::codeview::GUID, TpiSource *> typeServerSourceMappings;
  std::map<uint32_t, TpiSource *> precompSourceMappings;

  /// List of all output sections. After output sections are finalized, this
  /// can be indexed by getOutputSection.
  std::vector<OutputSection *> outputSections;

  OutputSection *getOutputSection(const Chunk *c) const {
    return c->osidx == 0 ? nullptr : outputSections[c->osidx - 1];
  }

  // Keep one permutation per sorted .pdata range, independent of symbol table.
  struct PdataSortMap {
    uint32_t baseRVA;
    uint32_t entrySize;
    std::vector<uint32_t> oldToNew;
  };
  llvm::SmallVector<PdataSortMap, 2> pdataSortMaps;

  // Fake sections for parsing bitcode files.
  FakeSection ltoTextSection;
  FakeSection ltoDataSection;
  FakeSectionChunk ltoTextSectionChunk;
  FakeSectionChunk ltoDataSectionChunk;

  // All timers used in the COFF linker.
  Timer rootTimer;
  Timer inputQueueTimer;
  Timer inputFileTimer;
  Timer openBuffersTimer;
  Timer parseArchivesTimer;
  Timer parseObjSectionsTimer;
  Timer resolveSymbolsTimer;
  Timer parseDirectivesTimer;
  Timer ltoTimer;
  Timer gcTimer;
  Timer icfTimer;

  // Writer timers.
  Timer codeLayoutTimer;
  Timer outputCommitTimer;
  Timer totalMapTimer;
  Timer symbolGatherTimer;
  Timer symbolStringsTimer;
  Timer writeTimer;

  // PDB timers.
  Timer totalPdbLinkTimer;
  Timer addObjectsTimer;
  Timer typeMergingTimer;
  Timer loadGHashTimer;
  Timer mergeGHashTimer;
  Timer symbolMergingTimer;
  Timer publicsLayoutTimer;
  Timer tpiStreamLayoutTimer;
  Timer diskCommitTimer;

  std::optional<PDBStats> pdbStats;

  // The removal of the old image and PDB, started once their paths are known.
  BackgroundUnlink oldImageRemoval;
  BackgroundUnlink oldPDBRemoval;

  // Bump allocators kept apart from bAlloc() so that /summary can tell what
  // the bump-allocated memory is used for. Like bAlloc(), they are only freed
  // along with the context.
  llvm::BumpPtrAllocator pdbBuilderAlloc;   // PDBFileBuilder: MSF, DBI, GSI.
  llvm::BumpPtrAllocator globalSymbolAlloc; // Copies of global symbols.
  llvm::BumpPtrAllocator typeTableAlloc;    // TypeMerger, /debug:noghash.
  llvm::BumpPtrAllocator relocAlloc;        // Sorted or rewritten relocs.
  // Guards relocAlloc while debug info is merged in parallel.
  std::mutex relocAllocMutex;

  // The peak memory of the process before this link, in KiB. /summary
  // subtracts it from the final peak to estimate what this link allocated.
  uint64_t peakMemoryAtStart = 0;

  // For /summary: the memory of the process and the sizes of the larger data
  // structures at points of the link. See checkpointMemory().
  struct MemoryCheckpoint {
    llvm::StringRef name;
    uint64_t current = 0;                 // KiB, as reported by the OS.
    uint64_t peak = 0;                    // KiB, as reported by the OS.
    llvm::SmallVector<uint64_t, 0> items; // Bytes, see memoryItemNames.
  };
  std::vector<MemoryCheckpoint> memoryCheckpoints;
  std::mutex memoryCheckpointsMutex;

  // Bytes of the ghash table and of its sorted entries, while they exist.
  uint64_t ghashTableBytes = 0;

  Configuration config;

  DynamicRelocsChunk *dynamicRelocs = nullptr;

  // Set by startPDB(), consumed by createPDB(). Declared last so that if the
  // context is destroyed before createPDB() runs, the background thread is
  // joined before the allocators and inputs it uses are destroyed.
  std::unique_ptr<PDBStart> pdbStart;
  // Whether startPDB()'s thread may be running.
  std::atomic<bool> pdbStartRunning = false;
};

} // namespace lld::coff

#endif
