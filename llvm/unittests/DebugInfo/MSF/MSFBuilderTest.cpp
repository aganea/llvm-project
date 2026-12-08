//===- MSFBuilderTest.cpp  Tests manipulation of MSF stream metadata ------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/DebugInfo/MSF/MSFBuilder.h"
#include "llvm/Config/llvm-config.h"
#include "llvm/DebugInfo/MSF/MSFCommon.h"
#include "llvm/DebugInfo/MSF/MappedBlockStream.h"
#include "llvm/Support/BinaryByteStream.h"
#include "llvm/Support/BinaryStreamWriter.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/Path.h"
#include "llvm/Testing/Support/Error.h"
#include "llvm/Testing/Support/SupportHelpers.h"

#include "gmock/gmock-matchers.h"
#include "gmock/gmock.h"
#include "gtest/gtest.h"
#include <thread>

using namespace llvm;
using namespace llvm::msf;
using namespace testing;

namespace {
class MSFBuilderTest : public testing::Test {
protected:
  void initializeSimpleSuperBlock(msf::SuperBlock &SB) {
    initializeSuperBlock(SB);
    SB.NumBlocks = 1000;
    SB.NumDirectoryBytes = 8192;
  }

  void initializeSuperBlock(msf::SuperBlock &SB) {
    ::memset(&SB, 0, sizeof(SB));

    ::memcpy(SB.MagicBytes, msf::Magic, sizeof(msf::Magic));
    SB.FreeBlockMapBlock = 1;
    SB.BlockMapAddr = 1;
    SB.BlockSize = 4096;
    SB.NumDirectoryBytes = 0;
    SB.NumBlocks = 2; // one for the Super Block, one for the directory
  }

  BumpPtrAllocator Allocator;
};
} // namespace

TEST_F(MSFBuilderTest, ValidateSuperBlockAccept) {
  // Test that a known good super block passes validation.
  SuperBlock SB;
  initializeSuperBlock(SB);

  EXPECT_THAT_ERROR(msf::validateSuperBlock(SB), Succeeded());
}

TEST_F(MSFBuilderTest, ValidateSuperBlockReject) {
  // Test that various known problems cause a super block to be rejected.
  SuperBlock SB;
  initializeSimpleSuperBlock(SB);

  // Mismatched magic
  SB.MagicBytes[0] = 8;
  EXPECT_THAT_ERROR(msf::validateSuperBlock(SB), Failed());
  initializeSimpleSuperBlock(SB);

  // Block 0 is reserved for super block, can't be occupied by the block map
  SB.BlockMapAddr = 0;
  EXPECT_THAT_ERROR(msf::validateSuperBlock(SB), Failed());
  initializeSimpleSuperBlock(SB);

  // Block sizes have to be powers of 2.
  SB.BlockSize = 3120;
  EXPECT_THAT_ERROR(msf::validateSuperBlock(SB), Failed());
  initializeSimpleSuperBlock(SB);

  // The directory itself has a maximum size.
  SB.NumDirectoryBytes = SB.BlockSize * SB.BlockSize / 4;
  EXPECT_THAT_ERROR(msf::validateSuperBlock(SB), Succeeded());
  SB.NumDirectoryBytes = SB.NumDirectoryBytes + 4;
  EXPECT_THAT_ERROR(msf::validateSuperBlock(SB), Failed());
}

TEST_F(MSFBuilderTest, TestUsedBlocksMarkedAsUsed) {
  // Test that when assigning a stream to a known list of blocks, the blocks
  // are correctly marked as used after adding, but no other incorrect blocks
  // are accidentally marked as used.

  std::vector<uint32_t> Blocks = {4, 5, 6, 7, 8, 9, 10, 11, 12};
  // Allocate some extra blocks at the end so we can verify that they're free
  // after the initialization.
  uint32_t NumBlocks = msf::getMinimumBlockCount() + Blocks.size() + 10;
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096, NumBlocks);
  ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  EXPECT_THAT_EXPECTED(Msf.addStream(Blocks.size() * 4096, Blocks),
                       Succeeded());

  for (auto B : Blocks) {
    EXPECT_FALSE(Msf.isBlockFree(B));
  }

  uint32_t FreeBlockStart = Blocks.back() + 1;
  for (uint32_t I = FreeBlockStart; I < NumBlocks; ++I) {
    EXPECT_TRUE(Msf.isBlockFree(I));
  }
}

TEST_F(MSFBuilderTest, TestAddStreamNoDirectoryBlockIncrease) {
  // Test that adding a new stream correctly updates the directory.  This only
  // tests the case where the directory *DOES NOT* grow large enough that it
  // crosses a Block boundary.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  auto ExpectedL1 = Msf.generateLayout();
  EXPECT_THAT_EXPECTED(ExpectedL1, Succeeded());
  MSFLayout &L1 = *ExpectedL1;

  auto OldDirBlocks = L1.DirectoryBlocks;
  EXPECT_EQ(1U, OldDirBlocks.size());

  auto ExpectedMsf2 = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf2, Succeeded());
  auto &Msf2 = *ExpectedMsf2;

  EXPECT_THAT_EXPECTED(Msf2.addStream(4000), Succeeded());
  EXPECT_EQ(1U, Msf2.getNumStreams());
  EXPECT_EQ(4000U, Msf2.getStreamSize(0));
  auto Blocks = Msf2.getStreamBlocks(0);
  EXPECT_EQ(1U, Blocks.size());

  auto ExpectedL2 = Msf2.generateLayout();
  EXPECT_THAT_EXPECTED(ExpectedL2, Succeeded());
  MSFLayout &L2 = *ExpectedL2;
  auto NewDirBlocks = L2.DirectoryBlocks;
  EXPECT_EQ(1U, NewDirBlocks.size());
}

TEST_F(MSFBuilderTest, TestAddStreamWithDirectoryBlockIncrease) {
  // Test that adding a new stream correctly updates the directory.  This only
  // tests the case where the directory *DOES* grow large enough that it
  // crosses a Block boundary.  This is because the newly added stream occupies
  // so many Blocks that need to be indexed in the directory that the directory
  // crosses a Block boundary.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  EXPECT_THAT_EXPECTED(Msf.addStream(4096 * 4096 / sizeof(uint32_t)),
                       Succeeded());

  auto ExpectedL1 = Msf.generateLayout();
  EXPECT_THAT_EXPECTED(ExpectedL1, Succeeded());
  MSFLayout &L1 = *ExpectedL1;
  auto DirBlocks = L1.DirectoryBlocks;
  EXPECT_EQ(2U, DirBlocks.size());
}

TEST_F(MSFBuilderTest, TestGrowStreamNoBlockIncrease) {
  // Test growing an existing stream by a value that does not affect the number
  // of blocks it occupies.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  EXPECT_THAT_EXPECTED(Msf.addStream(1024), Succeeded());
  EXPECT_EQ(1024U, Msf.getStreamSize(0));
  auto OldStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(1U, OldStreamBlocks.size());

  EXPECT_THAT_ERROR(Msf.setStreamSize(0, 2048), Succeeded());
  EXPECT_EQ(2048U, Msf.getStreamSize(0));
  auto NewStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(1U, NewStreamBlocks.size());

  EXPECT_EQ(OldStreamBlocks, NewStreamBlocks);
}

TEST_F(MSFBuilderTest, TestGrowStreamWithBlockIncrease) {
  // Test that growing an existing stream to a value large enough that it causes
  // the need to allocate new Blocks to the stream correctly updates the
  // stream's
  // block list.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  EXPECT_THAT_EXPECTED(Msf.addStream(2048), Succeeded());
  EXPECT_EQ(2048U, Msf.getStreamSize(0));
  std::vector<uint32_t> OldStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(1U, OldStreamBlocks.size());

  EXPECT_THAT_ERROR(Msf.setStreamSize(0, 6144), Succeeded());
  EXPECT_EQ(6144U, Msf.getStreamSize(0));
  std::vector<uint32_t> NewStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(2U, NewStreamBlocks.size());

  EXPECT_EQ(OldStreamBlocks[0], NewStreamBlocks[0]);
  EXPECT_NE(NewStreamBlocks[0], NewStreamBlocks[1]);
}

TEST_F(MSFBuilderTest, TestShrinkStreamNoBlockDecrease) {
  // Test that shrinking an existing stream by a value that does not affect the
  // number of Blocks it occupies makes no changes to stream's block list.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  EXPECT_THAT_EXPECTED(Msf.addStream(2048), Succeeded());
  EXPECT_EQ(2048U, Msf.getStreamSize(0));
  std::vector<uint32_t> OldStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(1U, OldStreamBlocks.size());

  EXPECT_THAT_ERROR(Msf.setStreamSize(0, 1024), Succeeded());
  EXPECT_EQ(1024U, Msf.getStreamSize(0));
  std::vector<uint32_t> NewStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(1U, NewStreamBlocks.size());

  EXPECT_EQ(OldStreamBlocks, NewStreamBlocks);
}

TEST_F(MSFBuilderTest, TestShrinkStreamWithBlockDecrease) {
  // Test that shrinking an existing stream to a value large enough that it
  // causes the need to deallocate new Blocks to the stream correctly updates
  // the stream's block list.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  EXPECT_THAT_EXPECTED(Msf.addStream(6144), Succeeded());
  EXPECT_EQ(6144U, Msf.getStreamSize(0));
  std::vector<uint32_t> OldStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(2U, OldStreamBlocks.size());

  EXPECT_THAT_ERROR(Msf.setStreamSize(0, 2048), Succeeded());
  EXPECT_EQ(2048U, Msf.getStreamSize(0));
  std::vector<uint32_t> NewStreamBlocks = Msf.getStreamBlocks(0);
  EXPECT_EQ(1U, NewStreamBlocks.size());

  EXPECT_EQ(OldStreamBlocks[0], NewStreamBlocks[0]);
}

TEST_F(MSFBuilderTest, TestRejectReusedStreamBlock) {
  // Test that attempting to add a stream and assigning a block that is already
  // in use by another stream fails.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  EXPECT_THAT_EXPECTED(Msf.addStream(6144), Succeeded());

  std::vector<uint32_t> Blocks = {2, 3};
  EXPECT_THAT_EXPECTED(Msf.addStream(6144, Blocks), Failed());
}

TEST_F(MSFBuilderTest, ExplicitStreamCannotGrowFixedSizeBuilder) {
  constexpr uint32_t BlockSize = 4096;
  const uint32_t NumBlocks = msf::getMinimumBlockCount() + 1;
  auto ExpectedMsf =
      MSFBuilder::create(Allocator, BlockSize, NumBlocks, /*CanGrow=*/false);
  ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  // Having a free block does not permit placement outside the fixed range.
  EXPECT_THAT_EXPECTED(
      Msf.addStream(BlockSize, {NumBlocks}),
      FailedWithMessage(HasSubstr("Cannot grow the number of blocks")));
  EXPECT_EQ(NumBlocks, Msf.getTotalBlockCount());
  EXPECT_EQ(0U, Msf.getNumStreams());

  auto SN = Msf.addStream(BlockSize, {NumBlocks - 1});
  ASSERT_THAT_EXPECTED(SN, Succeeded());
  EXPECT_THAT(Msf.getStreamBlocks(*SN), ElementsAre(NumBlocks - 1));
}

TEST_F(MSFBuilderTest, TestBlockCountsWhenAddingStreams) {
  // Test that when adding multiple streams, the number of used and free Blocks
  // allocated to the MSF file are as expected.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  // one for the super block, one for the directory block map
  uint32_t NumUsedBlocks = Msf.getNumUsedBlocks();
  EXPECT_EQ(msf::getMinimumBlockCount(), NumUsedBlocks);
  EXPECT_EQ(0U, Msf.getNumFreeBlocks());

  const uint32_t StreamSizes[] = {4000, 6193, 189723};
  for (int I = 0; I < 3; ++I) {
    EXPECT_THAT_EXPECTED(Msf.addStream(StreamSizes[I]), Succeeded());
    NumUsedBlocks += bytesToBlocks(StreamSizes[I], 4096);
    EXPECT_EQ(NumUsedBlocks, Msf.getNumUsedBlocks());
    EXPECT_EQ(0U, Msf.getNumFreeBlocks());
  }
}

TEST_F(MSFBuilderTest, BuildMsfLayout) {
  // Test that we can generate an MSFLayout structure from a valid layout
  // specification.
  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  const uint32_t StreamSizes[] = {4000, 6193, 189723};
  uint32_t ExpectedNumBlocks = msf::getMinimumBlockCount();
  for (int I = 0; I < 3; ++I) {
    EXPECT_THAT_EXPECTED(Msf.addStream(StreamSizes[I]), Succeeded());
    ExpectedNumBlocks += bytesToBlocks(StreamSizes[I], 4096);
  }
  ++ExpectedNumBlocks; // The directory itself should use 1 block

  auto ExpectedLayout = Msf.generateLayout();
  EXPECT_THAT_EXPECTED(ExpectedLayout, Succeeded());
  MSFLayout &L = *ExpectedLayout;
  EXPECT_EQ(4096U, L.SB->BlockSize);
  EXPECT_EQ(ExpectedNumBlocks, L.SB->NumBlocks);

  EXPECT_EQ(1U, L.DirectoryBlocks.size());

  EXPECT_EQ(3U, L.StreamMap.size());
  EXPECT_EQ(3U, L.StreamSizes.size());
  for (int I = 0; I < 3; ++I) {
    EXPECT_EQ(StreamSizes[I], L.StreamSizes[I]);
    uint32_t ExpectedNumBlocks = bytesToBlocks(StreamSizes[I], 4096);
    EXPECT_EQ(ExpectedNumBlocks, L.StreamMap[I].size());
  }
}

TEST_F(MSFBuilderTest, UseDirectoryBlockHint) {
  Expected<MSFBuilder> ExpectedMsf = MSFBuilder::create(
      Allocator, 4096, msf::getMinimumBlockCount() + 2, /*CanGrow=*/false);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  uint32_t B = msf::getFirstUnreservedBlock();
  EXPECT_THAT_ERROR(Msf.setDirectoryBlocksHint({B + 1}), Succeeded());
  EXPECT_THAT_EXPECTED(Msf.addStream(2048, {B + 2}), Succeeded());

  auto ExpectedLayout = Msf.generateLayout();
  EXPECT_THAT_EXPECTED(ExpectedLayout, Succeeded());
  MSFLayout &L = *ExpectedLayout;
  EXPECT_EQ(msf::getMinimumBlockCount() + 2, L.SB->NumBlocks);
  EXPECT_EQ(1U, L.DirectoryBlocks.size());
  EXPECT_EQ(1U, L.StreamMap[0].size());

  EXPECT_EQ(B + 1, L.DirectoryBlocks[0]);
  EXPECT_EQ(B + 2, L.StreamMap[0].front());
}

TEST_F(MSFBuilderTest, DirectoryBlockHintInsufficient) {
  Expected<MSFBuilder> ExpectedMsf =
      MSFBuilder::create(Allocator, 4096, msf::getMinimumBlockCount() + 2);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;
  uint32_t B = msf::getFirstUnreservedBlock();
  EXPECT_THAT_ERROR(Msf.setDirectoryBlocksHint({B + 1}), Succeeded());

  uint32_t Size = 4096 * 4096 / 4;
  EXPECT_THAT_EXPECTED(Msf.addStream(Size), Succeeded());

  auto ExpectedLayout = Msf.generateLayout();
  EXPECT_THAT_EXPECTED(ExpectedLayout, Succeeded());
  MSFLayout &L = *ExpectedLayout;
  EXPECT_EQ(2U, L.DirectoryBlocks.size());
  EXPECT_EQ(B + 1, L.DirectoryBlocks[0]);
}

TEST_F(MSFBuilderTest, DirectoryBlockHintOverestimated) {
  Expected<MSFBuilder> ExpectedMsf =
      MSFBuilder::create(Allocator, 4096, msf::getMinimumBlockCount() + 2);
  EXPECT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  uint32_t B = msf::getFirstUnreservedBlock();
  EXPECT_THAT_ERROR(Msf.setDirectoryBlocksHint({B + 1, B + 2}), Succeeded());

  ASSERT_THAT_EXPECTED(Msf.addStream(2048), Succeeded());

  auto ExpectedLayout = Msf.generateLayout();
  ASSERT_THAT_EXPECTED(ExpectedLayout, Succeeded());
  MSFLayout &L = *ExpectedLayout;
  EXPECT_EQ(1U, L.DirectoryBlocks.size());
  EXPECT_EQ(B + 1, L.DirectoryBlocks[0]);
}

TEST_F(MSFBuilderTest, StreamDoesntUseFpmBlocks) {
  Expected<MSFBuilder> ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  // A block is 4096 bytes, and every 4096 blocks we have 2 reserved FPM blocks.
  // By creating add a stream that spans 4096*4096*3 bytes, we ensure that we
  // cross over a couple of reserved FPM blocks, and that none of them are
  // allocated to the stream.
  constexpr uint32_t StreamSize = 4096 * 4096 * 3;
  Expected<uint32_t> SN = Msf.addStream(StreamSize);
  ASSERT_THAT_EXPECTED(SN, Succeeded());

  auto ExpectedLayout = Msf.generateLayout();
  ASSERT_THAT_EXPECTED(ExpectedLayout, Succeeded());
  MSFLayout &L = *ExpectedLayout;
  auto BlocksRef = L.StreamMap[*SN];
  std::vector<uint32_t> Blocks(BlocksRef.begin(), BlocksRef.end());
  EXPECT_EQ(StreamSize, L.StreamSizes[*SN]);

  for (uint32_t I = 0; I <= 3; ++I) {
    // Pages from both FPMs are always allocated.
    EXPECT_FALSE(L.FreePageMap.test(2 + I * 4096));
    EXPECT_FALSE(L.FreePageMap.test(1 + I * 4096));
  }

  for (uint32_t I = 1; I <= 3; ++I) {
    EXPECT_THAT(Blocks, Not(Contains(1 + I * 4096)));
    EXPECT_THAT(Blocks, Not(Contains(2 + I * 4096)));
  }
}

TEST_F(MSFBuilderTest, PreallocationReservesFpmPairs) {
  constexpr uint32_t BlockSize = 512;
  // The requested minimum ends halfway through the third FPM pair. Even with
  // later growth disabled, preallocation must include the complete pair.
  auto ExpectedMsf = MSFBuilder::create(Allocator, BlockSize, 2 * BlockSize + 2,
                                        /*CanGrow=*/false);
  ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  ASSERT_EQ(2 * BlockSize + 3, Msf.getTotalBlockCount());
  // Preallocation must reserve both FPM blocks without reserving the ordinary
  // block immediately before each pair.
  for (uint32_t Offset : {BlockSize, 2 * BlockSize}) {
    EXPECT_TRUE(Msf.isBlockFree(Offset));
    EXPECT_FALSE(Msf.isBlockFree(Offset + 1));
    EXPECT_FALSE(Msf.isBlockFree(Offset + 2));
  }
}

TEST_F(MSFBuilderTest, BlockMapGrowthReservesFpmPairs) {
  constexpr uint32_t BlockSize = 512;
  auto ExpectedMsf = MSFBuilder::create(Allocator, BlockSize);
  ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  // Placing the block map immediately after an FPM pair must reserve both
  // intervening FPM blocks.
  ASSERT_THAT_ERROR(Msf.setBlockMapAddr(BlockSize + 3), Succeeded());
  EXPECT_FALSE(Msf.isBlockFree(BlockSize + 1));
  EXPECT_FALSE(Msf.isBlockFree(BlockSize + 2));

  // Neither member of a pair may hold the block map, even if the requested
  // address is beyond the current end of the file.
  EXPECT_THAT_ERROR(Msf.setBlockMapAddr(2 * BlockSize + 1), Failed());
  EXPECT_THAT_ERROR(Msf.setBlockMapAddr(3 * BlockSize + 2), Failed());
}

TEST_F(MSFBuilderTest, ExplicitStreamGrowthReservesFpmPairs) {
  constexpr uint32_t BlockSize = 512;
  auto ExpectedMsf = MSFBuilder::create(Allocator, BlockSize);
  ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;

  // An explicitly mapped stream must keep its requested data block while
  // reserving the FPM pair crossed to reach it.
  auto SN = Msf.addStream(BlockSize, {BlockSize + 3});
  ASSERT_THAT_EXPECTED(SN, Succeeded());
  EXPECT_THAT(Msf.getStreamBlocks(*SN), ElementsAre(BlockSize + 3));
  EXPECT_FALSE(Msf.isBlockFree(BlockSize + 1));
  EXPECT_FALSE(Msf.isBlockFree(BlockSize + 2));

  // Explicit placement must reject either member of a pair in newly covered
  // space rather than treating it as a free data block.
  EXPECT_THAT_EXPECTED(Msf.addStream(BlockSize, {2 * BlockSize + 1}), Failed());
  EXPECT_THAT_EXPECTED(Msf.addStream(BlockSize, {3 * BlockSize + 2}), Failed());
}

TEST_F(MSFBuilderTest, StreamDoesntUseFpmBlocksAfterGrowth) {
  // FPM blocks must remain marked as used and excluded from streams and the
  // directory, even when adding or growing a stream extends the file starting
  // exactly at the first block of an FPM pair.
  for (uint32_t BlockSize : {512U, 4096U}) {
    SCOPED_TRACE(BlockSize);
    for (bool GrowExistingStream : {false, true}) {
      SCOPED_TRACE(GrowExistingStream);
      auto ExpectedMsf = MSFBuilder::create(Allocator, BlockSize);
      ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
      auto &Msf = *ExpectedMsf;

      // Stop immediately before the next pair of reserved FPM blocks.
      uint32_t InitialStreamSize =
          (BlockSize + 1 - msf::getMinimumBlockCount()) * BlockSize;
      auto SN = Msf.addStream(InitialStreamSize);
      ASSERT_THAT_EXPECTED(SN, Succeeded());
      ASSERT_EQ(BlockSize + 1, Msf.getTotalBlockCount());

      if (GrowExistingStream) {
        ASSERT_THAT_ERROR(
            Msf.setStreamSize(*SN, InitialStreamSize + 2 * BlockSize),
            Succeeded());
      } else {
        SN = Msf.addStream(2 * BlockSize);
        ASSERT_THAT_EXPECTED(SN, Succeeded());
      }

      // The FPM pair does not count toward the two requested data blocks, so
      // growth must add four blocks in total.
      EXPECT_THAT(Msf.getStreamBlocks(*SN).take_back(2),
                  ElementsAre(BlockSize + 3, BlockSize + 4));
      EXPECT_EQ(BlockSize + 5, Msf.getTotalBlockCount());

      auto ExpectedLayout = Msf.generateLayout();
      ASSERT_THAT_EXPECTED(ExpectedLayout, Succeeded());
      auto &L = *ExpectedLayout;
      // The bitmap alone cannot distinguish reserved blocks from blocks used
      // by the directory or a stream, so check both the bitmap and the maps.
      EXPECT_FALSE(L.FreePageMap.test(BlockSize + 1));
      EXPECT_FALSE(L.FreePageMap.test(BlockSize + 2));
      for (auto Blocks : L.StreamMap) {
        EXPECT_THAT(Blocks, Not(Contains(BlockSize + 1)));
        EXPECT_THAT(Blocks, Not(Contains(BlockSize + 2)));
      }
      EXPECT_THAT(L.DirectoryBlocks, Not(Contains(BlockSize + 1)));
      EXPECT_THAT(L.DirectoryBlocks, Not(Contains(BlockSize + 2)));
    }
  }
}

// Streams written before the layout is final keep their data, land in the
// same file as the streams written at commit, and get the stream indices they
// are given at layout time.
static std::vector<uint8_t> makePattern(size_t Size, uint8_t Seed) {
  std::vector<uint8_t> V(Size);
  for (size_t I = 0; I < Size; ++I)
    V[I] = uint8_t(I * 7 + Seed);
  return V;
}

// Read every stream of the MSF file at Path.
static std::vector<std::vector<uint8_t>> readStreams(StringRef Path) {
  std::vector<std::vector<uint8_t>> Result;
  auto File = MemoryBuffer::getFile(Path);
  EXPECT_TRUE(bool(File));
  if (!File)
    return Result;
  const uint8_t *Base =
      reinterpret_cast<const uint8_t *>((*File)->getBufferStart());
  const SuperBlock *SB = reinterpret_cast<const SuperBlock *>(Base);
  EXPECT_THAT_ERROR(validateSuperBlock(*SB), Succeeded());
  uint32_t BlockSize = SB->BlockSize;
  EXPECT_EQ(uint64_t(SB->NumBlocks) * BlockSize, (*File)->getBufferSize());
  // The directory: NumStreams, the sizes, then the block lists. It fits in
  // one block in these tests.
  const support::ulittle32_t *DirBlocks =
      reinterpret_cast<const support::ulittle32_t *>(
          Base + blockToOffset(SB->BlockMapAddr, BlockSize));
  EXPECT_LE(SB->NumDirectoryBytes, BlockSize);
  const support::ulittle32_t *Directory =
      reinterpret_cast<const support::ulittle32_t *>(
          Base + blockToOffset(DirBlocks[0], BlockSize));
  uint32_t NumStreams = Directory[0];
  const support::ulittle32_t *Sizes = Directory + 1;
  const support::ulittle32_t *Blocks = Sizes + NumStreams;
  for (uint32_t S = 0; S < NumStreams; ++S) {
    std::vector<uint8_t> Data;
    uint32_t Size = Sizes[S];
    for (uint32_t B = 0, E = bytesToBlocks(Size, BlockSize); B < E; ++B) {
      const uint8_t *P = Base + blockToOffset(*Blocks++, BlockSize);
      Data.insert(Data.end(), P,
                  P + std::min<uint32_t>(BlockSize, Size - B * BlockSize));
    }
    Result.push_back(std::move(Data));
  }
  return Result;
}

TEST_F(MSFBuilderTest, StreamingWritesPendingStreamsEarly) {
  unittest::TempDir Dir("msf-streaming", /*Unique=*/true);
  SmallString<128> Path(Dir.path());
  sys::path::append(Path, "test.msf");

  auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
  ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
  auto &Msf = *ExpectedMsf;
  ASSERT_THAT_ERROR(Msf.beginStreaming(Path), Succeeded());
  EXPECT_TRUE(Msf.isStreaming());

  // A gets 10000 bytes in three pieces and B 5000 bytes in between, so their
  // blocks interleave and A's last block is filled across appends.
  std::vector<uint8_t> A = makePattern(10000, 1), B = makePattern(5000, 2);
  MSFBuilder::PendingStream PA, PB;
  ArrayRef<uint8_t> ARef(A);
  ASSERT_THAT_ERROR(Msf.appendToPendingStream(PA, ARef.take_front(1000)),
                    Succeeded());
  ASSERT_THAT_ERROR(Msf.appendToPendingStream(PB, B), Succeeded());
  ASSERT_THAT_ERROR(
      Msf.appendToPendingStream(PA, ARef.drop_front(1000).take_front(7000)),
      Succeeded());
  ASSERT_THAT_ERROR(Msf.appendToPendingStream(PA, ARef.drop_front(8000)),
                    Succeeded());
  EXPECT_EQ(10000u, PA.Size);
  EXPECT_EQ(3u, PA.Blocks.size());
  EXPECT_EQ(2u, PB.Blocks.size());
  // B's blocks were allocated between A's first and second ones.
  EXPECT_LT(PA.Blocks[0], PB.Blocks[0]);
  EXPECT_LT(PB.Blocks[1], PA.Blocks[1]);

  // A regular stream, an empty one that B is given to, then A.
  std::vector<uint8_t> C = makePattern(100, 3);
  auto SC = Msf.addStream(C.size());
  ASSERT_THAT_EXPECTED(SC, Succeeded());
  auto SB = Msf.addStream(0);
  ASSERT_THAT_EXPECTED(SB, Succeeded());
  ASSERT_THAT_ERROR(Msf.setPendingStream(*SB, std::move(PB)), Succeeded());
  MSFBuilder::PendingStream PNonEmpty;
  ASSERT_THAT_ERROR(Msf.appendToPendingStream(PNonEmpty, C), Succeeded());
  EXPECT_THAT_ERROR(Msf.setPendingStream(*SC, std::move(PNonEmpty)), Failed());
  auto SA = Msf.addPendingStream(std::move(PA));
  ASSERT_THAT_EXPECTED(SA, Succeeded());
  EXPECT_EQ(10000u, Msf.getStreamSize(*SA));
  EXPECT_EQ(5000u, Msf.getStreamSize(*SB));

  SmallString<128> OtherPath(Dir.path());
  sys::path::append(OtherPath, "other.msf");
  MSFLayout Layout;
  EXPECT_THAT_EXPECTED(Msf.commit(OtherPath, Layout), Failed());
}

TEST_F(MSFBuilderTest, StreamingCommit) {
  unittest::TempDir Dir("msf-streaming", /*Unique=*/true);
  SmallString<128> Path(Dir.path());
  sys::path::append(Path, "test.msf");

  std::vector<uint8_t> A = makePattern(10000, 1), B = makePattern(5000, 2),
                       C = makePattern(100, 3);
  uint32_t SA, SB, SC;
  {
    auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
    ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
    auto &Msf = *ExpectedMsf;
    ASSERT_THAT_ERROR(Msf.beginStreaming(Path), Succeeded());
    MSFBuilder::PendingStream PA, PB;
    ArrayRef<uint8_t> ARef(A);
    ASSERT_THAT_ERROR(Msf.appendToPendingStream(PA, ARef.take_front(1000)),
                      Succeeded());
    ASSERT_THAT_ERROR(Msf.appendToPendingStream(PB, B), Succeeded());
    ASSERT_THAT_ERROR(Msf.appendToPendingStream(PA, ARef.drop_front(1000)),
                      Succeeded());
    // Nothing replaces the destination before commit.
    EXPECT_FALSE(sys::fs::exists(Path));

    auto ExpectedSC = Msf.addStream(C.size());
    ASSERT_THAT_EXPECTED(ExpectedSC, Succeeded());
    SC = *ExpectedSC;
    auto ExpectedSB = Msf.addPendingStream(std::move(PB));
    ASSERT_THAT_EXPECTED(ExpectedSB, Succeeded());
    SB = *ExpectedSB;
    auto ExpectedSA = Msf.addPendingStream(std::move(PA));
    ASSERT_THAT_EXPECTED(ExpectedSA, Succeeded());
    SA = *ExpectedSA;

    MSFLayout Layout;
    auto ExpectedBuffer = Msf.commit(Path, Layout);
    ASSERT_THAT_EXPECTED(ExpectedBuffer, Succeeded());
    auto &Buffer = *ExpectedBuffer;
    auto CS = WritableMappedBlockStream::createIndexedStream(Layout, Buffer, SC,
                                                             Allocator);
    BinaryStreamWriter Writer(*CS);
    ASSERT_THAT_ERROR(Writer.writeBytes(C), Succeeded());
    ASSERT_THAT_ERROR(Buffer.commit(), Succeeded());
  }

  std::vector<std::vector<uint8_t>> Streams = readStreams(Path);
  ASSERT_EQ(3u, Streams.size());
  EXPECT_EQ(A, Streams[SA]);
  EXPECT_EQ(B, Streams[SB]);
  EXPECT_EQ(C, Streams[SC]);
}

// An append that needs several new blocks when the free blocks are not
// contiguous (here a hole left by a shrunk stream; in large files, the free
// page map blocks).
TEST_F(MSFBuilderTest, StreamingAcrossNonContiguousBlocks) {
  unittest::TempDir Dir("msf-streaming", /*Unique=*/true);
  SmallString<128> Path(Dir.path());
  sys::path::append(Path, "test.msf");

  constexpr uint32_t BlockSize = 4096;
  std::vector<uint8_t> A = makePattern(3 * BlockSize + 100, 4);
  uint32_t SA;
  {
    auto ExpectedMsf = MSFBuilder::create(Allocator, BlockSize);
    ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
    auto &Msf = *ExpectedMsf;
    ASSERT_THAT_ERROR(Msf.beginStreaming(Path), Succeeded());
    auto S1 = Msf.addStream(BlockSize);
    auto S2 = Msf.addStream(BlockSize);
    auto S3 = Msf.addStream(BlockSize);
    ASSERT_THAT_EXPECTED(S1, Succeeded());
    ASSERT_THAT_EXPECTED(S2, Succeeded());
    ASSERT_THAT_EXPECTED(S3, Succeeded());
    uint32_t Hole = Msf.getStreamBlocks(*S2)[0];
    ASSERT_THAT_ERROR(Msf.setStreamSize(*S2, 0), Succeeded());

    MSFBuilder::PendingStream PA;
    ASSERT_THAT_ERROR(Msf.appendToPendingStream(PA, A), Succeeded());
    ASSERT_EQ(4u, PA.Blocks.size());
    EXPECT_EQ(Hole, PA.Blocks[0]);
    EXPECT_NE(PA.Blocks[0] + 1, PA.Blocks[1]);
    auto ExpectedSA = Msf.addPendingStream(std::move(PA));
    ASSERT_THAT_EXPECTED(ExpectedSA, Succeeded());
    SA = *ExpectedSA;

    MSFLayout Layout;
    auto ExpectedBuffer = Msf.commit(Path, Layout);
    ASSERT_THAT_EXPECTED(ExpectedBuffer, Succeeded());
    ASSERT_THAT_ERROR(ExpectedBuffer->commit(), Succeeded());
  }
  std::vector<std::vector<uint8_t>> Streams = readStreams(Path);
  ASSERT_LT(SA, Streams.size());
  EXPECT_EQ(A, Streams[SA]);
}

#if LLVM_ENABLE_THREADS
// Streams get their blocks in the order they are extended, and can then be
// written in any order, from several threads, while other streams are
// extended.
TEST_F(MSFBuilderTest, StreamingExtendThenWriteInParallel) {
  unittest::TempDir Dir("msf-streaming", /*Unique=*/true);
  SmallString<128> Path(Dir.path());
  sys::path::append(Path, "test.msf");

  constexpr uint32_t BlockSize = 4096;
  constexpr unsigned NumStreams = 16;
  std::vector<std::vector<uint8_t>> Data;
  for (unsigned I = 0; I < NumStreams; ++I)
    Data.push_back(makePattern(I * 1000 + 3 * BlockSize, I));
  std::vector<uint32_t> Indices;
  {
    auto ExpectedMsf = MSFBuilder::create(Allocator, BlockSize);
    ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
    auto &Msf = *ExpectedMsf;
    ASSERT_THAT_ERROR(Msf.beginStreaming(Path), Succeeded());

    std::vector<MSFBuilder::PendingStream> Pending(NumStreams);
    std::vector<std::thread> Writers;
    std::vector<std::string> Errors(NumStreams);
    for (unsigned I = 0; I < NumStreams; ++I) {
      ASSERT_THAT_ERROR(Msf.extendPendingStream(Pending[I], Data[I].size()),
                        Succeeded());
      EXPECT_EQ(Data[I].size(), Pending[I].Size);
      // Write the second half first, to write the stream out of order too.
      Writers.emplace_back([&, I] {
        ArrayRef<uint8_t> D = Data[I];
        uint32_t Half = D.size() / 2;
        if (Error E = joinErrors(
                Msf.writePendingStream(Pending[I], Half, D.drop_front(Half)),
                Msf.writePendingStream(Pending[I], 0, D.take_front(Half))))
          Errors[I] = toString(std::move(E));
      });
    }
    for (std::thread &T : Writers)
      T.join();
    for (const std::string &E : Errors)
      EXPECT_EQ("", E);
    // The blocks follow the order of the extensions.
    for (unsigned I = 1; I < NumStreams; ++I)
      EXPECT_LT(Pending[I - 1].Blocks.back(), Pending[I].Blocks.front());

    for (unsigned I = 0; I < NumStreams; ++I) {
      auto ExpectedIdx = Msf.addPendingStream(std::move(Pending[I]));
      ASSERT_THAT_EXPECTED(ExpectedIdx, Succeeded());
      Indices.push_back(*ExpectedIdx);
    }
    MSFLayout Layout;
    auto ExpectedBuffer = Msf.commit(Path, Layout);
    ASSERT_THAT_EXPECTED(ExpectedBuffer, Succeeded());
    ASSERT_THAT_ERROR(ExpectedBuffer->commit(), Succeeded());
  }
  std::vector<std::vector<uint8_t>> Streams = readStreams(Path);
  for (unsigned I = 0; I < NumStreams; ++I) {
    ASSERT_LT(Indices[I], Streams.size());
    EXPECT_EQ(Data[I], Streams[Indices[I]]);
  }
}
#endif

// A builder destroyed before commit leaves no file behind.
TEST_F(MSFBuilderTest, StreamingWithoutCommitLeavesNoFile) {
  unittest::TempDir Dir("msf-streaming", /*Unique=*/true);
  SmallString<128> Path(Dir.path());
  sys::path::append(Path, "test.msf");
  {
    auto ExpectedMsf = MSFBuilder::create(Allocator, 4096);
    ASSERT_THAT_EXPECTED(ExpectedMsf, Succeeded());
    ASSERT_THAT_ERROR(ExpectedMsf->beginStreaming(Path), Succeeded());
    MSFBuilder::PendingStream P;
    std::vector<uint8_t> Data(5000, 0xAB);
    ASSERT_THAT_ERROR(ExpectedMsf->appendToPendingStream(P, Data), Succeeded());
  }
  std::error_code EC;
  sys::fs::directory_iterator It(Dir.path(), EC), End;
  ASSERT_FALSE(EC);
  EXPECT_TRUE(It == End) << "left " << It->path();
}
