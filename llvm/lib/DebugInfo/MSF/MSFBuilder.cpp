//===- MSFBuilder.cpp -----------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "llvm/DebugInfo/MSF/MSFBuilder.h"
#include "llvm/ADT/ArrayRef.h"
#include "llvm/DebugInfo/MSF/MSFError.h"
#include "llvm/DebugInfo/MSF/MappedBlockStream.h"
#include "llvm/Support/BinaryByteStream.h"
#include "llvm/Support/BinaryStreamWriter.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileOutputBuffer.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/FormatVariadic.h"
#include "llvm/Support/MathExtras.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/raw_ostream.h"
#include <algorithm>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <limits>
#include <mutex>
#include <utility>
#include <vector>

using namespace llvm;
using namespace llvm::msf;
using namespace llvm::support;

static const uint32_t kSuperBlockBlock = 0;
static const uint32_t kFreePageMap0Block = 1;
static const uint32_t kFreePageMap1Block = 2;
static const uint32_t kNumReservedPages = 3;

static const uint32_t kDefaultFreePageMap = kFreePageMap1Block;
static const uint32_t kDefaultBlockMapAddr = kNumReservedPages;

MSFBuilder::MSFBuilder(uint32_t BlockSize, BumpPtrAllocator &Allocator)
    : Allocator(Allocator), FreePageMap(kDefaultFreePageMap),
      BlockSize(BlockSize), BlockMapAddr(kDefaultBlockMapAddr) {}

Expected<MSFBuilder> MSFBuilder::create(BumpPtrAllocator &Allocator,
                                        uint32_t BlockSize,
                                        uint32_t MinBlockCount, bool CanGrow) {
  if (!isValidBlockSize(BlockSize))
    return make_error<MSFError>(msf_error_code::invalid_format,
                                "The requested block size is unsupported");

  MSFBuilder Builder(BlockSize, Allocator);
  if (auto EC = Builder.growFreeBlocks(
          std::max(MinBlockCount, msf::getMinimumBlockCount())))
    return std::move(EC);
  Builder.FreeBlocks.reset(kSuperBlockBlock);
  Builder.FreeBlocks.reset(Builder.BlockMapAddr);
  Builder.IsGrowable = CanGrow;
  return Builder;
}

namespace {
/// The file of a builder in streaming mode, mapped by commit(). Like
/// FileOutputBuffer's on-disk buffer, but over a file that already has data.
class StreamedFileBuffer : public FileOutputBuffer {
public:
  StreamedFileBuffer(StringRef Path, sys::fs::TempFile Temp,
                     sys::fs::mapped_file_region Buf)
      : FileOutputBuffer(Path), Buffer(std::move(Buf)), Temp(std::move(Temp)) {}

  uint8_t *getBufferStart() const override { return (uint8_t *)Buffer.data(); }

  uint8_t *getBufferEnd() const override {
    return (uint8_t *)Buffer.data() + Buffer.size();
  }

  size_t getBufferSize() const override { return Buffer.size(); }

  Error commit() override {
    llvm::TimeTraceScope timeScope("Commit buffer to disk");
    Buffer.unmap();
    return Temp.keep(FinalPath);
  }

  ~StreamedFileBuffer() override {
    // Close the mapping before deleting the temp file, so that the removal
    // succeeds.
    Buffer.unmap();
    consumeError(Temp.discard());
  }

  void discard() override {
    Buffer.unmap();
    consumeError(Temp.discard());
  }

private:
  sys::fs::mapped_file_region Buffer;
  sys::fs::TempFile Temp;
};
} // namespace

/// The file of a builder in streaming mode, until commit() maps it.
class MSFBuilder::StreamingFile {
public:
  StreamingFile(StringRef Path, sys::fs::TempFile Temp)
      : Path(Path), Temp(std::move(Temp)),
        OS(this->Temp.FD, /*shouldClose=*/false, /*unbuffered=*/true) {}

  ~StreamingFile() {
    if (!Taken)
      consumeError(Temp.discard());
  }

  /// Write \p Data at \p Offset. Can be called from several threads at once.
  Error write(uint64_t Offset, ArrayRef<uint8_t> Data) {
    std::lock_guard<std::mutex> Lock(Mutex);
    reserve(Offset + Data.size());
    OS.seek(Offset);
    OS.write(reinterpret_cast<const char *>(Data.data()), Data.size());
    if (std::error_code EC = OS.error()) {
      // raw_fd_ostream reports a fatal error on destruction otherwise.
      OS.clear_error();
      return errorCodeToError(EC);
    }
    return Error::success();
  }

  /// Map the whole file, of \p Size bytes, and hand it over to the buffer.
  Expected<std::unique_ptr<FileOutputBuffer>> takeBuffer(uint64_t Size) {
    if (auto EC = sys::fs::resize_file_before_mapping_readwrite(Temp.FD, Size))
      return errorCodeToError(EC);
    std::error_code EC;
    sys::fs::mapped_file_region Map(sys::fs::convertFDToNativeFile(Temp.FD),
                                    sys::fs::mapped_file_region::readwrite,
                                    Size, 0, EC);
    if (EC)
      return errorCodeToError(EC);
    Taken = true;
    return std::make_unique<StreamedFileBuffer>(Path, std::move(Temp),
                                                std::move(Map));
  }

  std::string Path;

private:
  /// Reserve the file's disk space up to at least \p End ahead of the writes,
  /// so that the file system doesn't allocate space on each write that extends
  /// the file. The steps start at 16 MiB and double up to 256 MiB, so that a
  /// small file doesn't reserve much more than it needs.
  void reserve(uint64_t End) {
    if (ReserveFailed || End <= Reserved)
      return;
    uint64_t Step = std::clamp<uint64_t>(Reserved, 16 << 20, 256 << 20);
    uint64_t Size = alignTo(End, Step);
    if (sys::fs::reserve_file_space(Temp.FD, Size))
      ReserveFailed = true; // Not supported, or no space: just write.
    else
      Reserved = Size;
  }

  sys::fs::TempFile Temp;
  std::mutex Mutex;
  raw_fd_ostream OS;          // Guarded by Mutex.
  uint64_t Reserved = 0;      // Guarded by Mutex.
  bool ReserveFailed = false; // Guarded by Mutex.
  bool Taken = false;
};

MSFBuilder::MSFBuilder(MSFBuilder &&) = default;
MSFBuilder::~MSFBuilder() = default;

Error MSFBuilder::beginStreaming(StringRef Path) {
  assert(!Streaming && "beginStreaming() called twice");
  // Like FileOutputBuffer, write to a temporary file that replaces the
  // destination when committed. That cannot work for special files.
  sys::fs::file_status Stat;
  sys::fs::status(Path, Stat);
  switch (Stat.type()) {
  case sys::fs::file_type::regular_file:
  case sys::fs::file_type::file_not_found:
  case sys::fs::file_type::status_error:
    break;
  default:
    return make_error<MSFError>(msf_error_code::not_writable,
                                "Cannot stream to a special file");
  }
  Expected<sys::fs::TempFile> Temp = sys::fs::TempFile::create(
      Path + ".tmp%%%%%%%", sys::fs::all_read | sys::fs::all_write);
  if (!Temp)
    return Temp.takeError();
  Streaming = std::make_unique<StreamingFile>(Path, std::move(*Temp));
  return Error::success();
}

Error MSFBuilder::appendToPendingStream(PendingStream &Stream,
                                        ArrayRef<uint8_t> Data) {
  if (Data.size() > std::numeric_limits<uint32_t>::max())
    return make_error<MSFError>(msf_error_code::insufficient_buffer,
                                "The stream is too large");
  uint32_t Offset = Stream.Size;
  if (auto EC = extendPendingStream(Stream, Data.size()))
    return EC;
  return writePendingStream(Stream, Offset, Data);
}

Error MSFBuilder::extendPendingStream(PendingStream &Stream, uint32_t Size) {
  assert(Streaming && "extendPendingStream() requires beginStreaming()");
  assert(bytesToBlocks(Stream.Size, BlockSize) == Stream.Blocks.size() &&
         "the stream's blocks do not match its size");
  uint64_t NewSize = uint64_t(Stream.Size) + Size;
  if (NewSize > std::numeric_limits<uint32_t>::max())
    return make_error<MSFError>(msf_error_code::insufficient_buffer,
                                "The stream is too large");
  size_t OldNum = Stream.Blocks.size();
  uint32_t NumNew = bytesToBlocks(NewSize, BlockSize) - OldNum;
  if (NumNew) {
    Stream.Blocks.resize(OldNum + NumNew);
    if (auto EC = allocateBlocks(
            NumNew,
            MutableArrayRef<uint32_t>(Stream.Blocks).drop_front(OldNum))) {
      Stream.Blocks.resize(OldNum);
      return EC;
    }
  }
  Stream.Size = NewSize;
  return Error::success();
}

Error MSFBuilder::writePendingStream(const PendingStream &Stream,
                                     uint32_t Offset,
                                     ArrayRef<uint8_t> Data) const {
  assert(Streaming && "writePendingStream() requires beginStreaming()");
  assert(uint64_t(Offset) + Data.size() <= Stream.Size &&
         "writing past the end of the stream");
  while (!Data.empty()) {
    // Write as many consecutive blocks as possible at once.
    uint32_t InBlock = Offset % BlockSize;
    uint32_t I = Offset / BlockSize;
    uint32_t First = Stream.Blocks[I];
    uint64_t Len = BlockSize - InBlock;
    for (++I; Len < Data.size() && I < Stream.Blocks.size() &&
              Stream.Blocks[I] == Stream.Blocks[I - 1] + 1;
         ++I)
      Len += BlockSize;
    Len = std::min<uint64_t>(Len, Data.size());
    if (auto EC = Streaming->write(blockToOffset(First, BlockSize) + InBlock,
                                   Data.take_front(Len)))
      return EC;
    Data = Data.drop_front(Len);
    Offset += Len;
  }
  return Error::success();
}

Expected<uint32_t> MSFBuilder::addPendingStream(PendingStream &&Stream) {
  assert(bytesToBlocks(Stream.Size, BlockSize) == Stream.Blocks.size() &&
         "the stream's blocks do not match its size");
  // The blocks were marked as used when they were allocated.
  StreamData.push_back(std::make_pair(Stream.Size, std::move(Stream.Blocks)));
  Stream = PendingStream();
  return StreamData.size() - 1;
}

Error MSFBuilder::setPendingStream(uint32_t Idx, PendingStream &&Stream) {
  assert(bytesToBlocks(Stream.Size, BlockSize) == Stream.Blocks.size() &&
         "the stream's blocks do not match its size");
  if (Idx >= StreamData.size())
    return make_error<MSFError>(msf_error_code::no_stream);
  if (!StreamData[Idx].second.empty())
    return make_error<MSFError>(msf_error_code::block_in_use,
                                "The stream already has blocks");
  StreamData[Idx] = std::make_pair(Stream.Size, std::move(Stream.Blocks));
  Stream = PendingStream();
  return Error::success();
}

Error MSFBuilder::setBlockMapAddr(uint32_t Addr) {
  if (Addr == BlockMapAddr)
    return Error::success();

  if (auto EC = growFreeBlocks(uint64_t(Addr) + 1))
    return EC;

  if (!isBlockFree(Addr))
    return make_error<MSFError>(
        msf_error_code::block_in_use,
        "Requested block map address is already in use");
  FreeBlocks[BlockMapAddr] = true;
  FreeBlocks[Addr] = false;
  BlockMapAddr = Addr;
  return Error::success();
}

void MSFBuilder::setFreePageMap(uint32_t Fpm) { FreePageMap = Fpm; }

void MSFBuilder::setUnknown1(uint32_t Unk1) { Unknown1 = Unk1; }

Error MSFBuilder::setDirectoryBlocksHint(ArrayRef<uint32_t> DirBlocks) {
  for (auto B : DirectoryBlocks)
    FreeBlocks[B] = true;
  for (auto B : DirBlocks) {
    if (!isBlockFree(B)) {
      return make_error<MSFError>(msf_error_code::unspecified,
                                  "Attempt to reuse an allocated block");
    }
    FreeBlocks[B] = false;
  }

  DirectoryBlocks = DirBlocks;
  return Error::success();
}

Error MSFBuilder::growFreeBlocks(uint64_t MinBlockCount,
                                 uint32_t MinNewFreeBlocks) {
  const uint64_t OldBlockCount = FreeBlocks.size();
  uint64_t EndForFreeBlocks = OldBlockCount + MinNewFreeBlocks;
  uint64_t NewBlockCount = std::max(MinBlockCount, EndForFreeBlocks);
  if (NewBlockCount == OldBlockCount)
    return Error::success();

  if (!IsGrowable)
    return make_error<MSFError>(msf_error_code::insufficient_buffer,
                                "Cannot grow the number of blocks");

  const uint64_t FirstFpm = OldBlockCount == 0
                                ? kFreePageMap0Block
                                : alignTo(OldBlockCount, BlockSize, 1);
  // BitVector's find_first and find_next return signed block indices.
  constexpr uint64_t MaxBlockCount = std::numeric_limits<int>::max();
  // Include both blocks of every FPM pair we reach, even unused FPM pages.
  // Neither block contributes to the requested number of new free blocks.
  for (uint64_t Fpm = FirstFpm;
       Fpm < NewBlockCount && NewBlockCount <= MaxBlockCount;
       Fpm += BlockSize) {
    EndForFreeBlocks += 2;
    NewBlockCount = std::max({NewBlockCount, Fpm + 2, EndForFreeBlocks});
  }
  if (NewBlockCount > MaxBlockCount)
    return make_error<MSFError>(msf_error_code::insufficient_buffer,
                                "The requested number of blocks is too large");

  FreeBlocks.resize(static_cast<uint32_t>(NewBlockCount), true);
  for (uint32_t Fpm = static_cast<uint32_t>(FirstFpm); Fpm < NewBlockCount;
       Fpm += BlockSize)
    FreeBlocks.reset(Fpm, Fpm + 2);
  return Error::success();
}

Error MSFBuilder::allocateBlocks(uint32_t NumBlocks,
                                 MutableArrayRef<uint32_t> Blocks) {
  if (NumBlocks == 0)
    return Error::success();

  uint32_t NumFreeBlocks = FreeBlocks.count();
  if (NumFreeBlocks < NumBlocks) {
    if (auto EC = growFreeBlocks(FreeBlocks.size(), NumBlocks - NumFreeBlocks))
      return EC;
  }

  int I = 0;
  int Block = FreeBlocks.find_first();
  do {
    assert(Block != -1 && "We ran out of Blocks!");

    uint32_t NextBlock = static_cast<uint32_t>(Block);
    Blocks[I++] = NextBlock;
    FreeBlocks.reset(NextBlock);
    Block = FreeBlocks.find_next(Block);
  } while (--NumBlocks > 0);
  return Error::success();
}

uint32_t MSFBuilder::getNumUsedBlocks() const {
  return getTotalBlockCount() - getNumFreeBlocks();
}

uint32_t MSFBuilder::getNumFreeBlocks() const { return FreeBlocks.count(); }

uint32_t MSFBuilder::getTotalBlockCount() const { return FreeBlocks.size(); }

bool MSFBuilder::isBlockFree(uint32_t Idx) const { return FreeBlocks[Idx]; }

Expected<uint32_t> MSFBuilder::addStream(uint32_t Size,
                                         ArrayRef<uint32_t> Blocks) {
  // Add a new stream mapped to the specified blocks.  Verify that the specified
  // blocks are both necessary and sufficient for holding the requested number
  // of bytes, and verify that all requested blocks are free.
  uint32_t ReqBlocks = bytesToBlocks(Size, BlockSize);
  if (ReqBlocks != Blocks.size())
    return make_error<MSFError>(
        msf_error_code::invalid_format,
        "Incorrect number of blocks for requested stream size");
  for (auto Block : Blocks) {
    if (Block >= FreeBlocks.size()) {
      if (auto EC = growFreeBlocks(uint64_t(Block) + 1))
        return std::move(EC);
    }

    if (!FreeBlocks.test(Block))
      return make_error<MSFError>(
          msf_error_code::unspecified,
          "Attempt to re-use an already allocated block");
  }
  // Mark all the blocks occupied by the new stream as not free.
  for (auto Block : Blocks) {
    FreeBlocks.reset(Block);
  }
  StreamData.push_back(std::make_pair(Size, Blocks));
  return StreamData.size() - 1;
}

Expected<uint32_t> MSFBuilder::addStream(uint32_t Size) {
  uint32_t ReqBlocks = bytesToBlocks(Size, BlockSize);
  std::vector<uint32_t> NewBlocks;
  NewBlocks.resize(ReqBlocks);
  if (auto EC = allocateBlocks(ReqBlocks, NewBlocks))
    return std::move(EC);
  StreamData.push_back(std::make_pair(Size, NewBlocks));
  return StreamData.size() - 1;
}

Error MSFBuilder::setStreamSize(uint32_t Idx, uint32_t Size) {
  uint32_t OldSize = getStreamSize(Idx);
  if (OldSize == Size)
    return Error::success();

  uint32_t NewBlocks = bytesToBlocks(Size, BlockSize);
  uint32_t OldBlocks = bytesToBlocks(OldSize, BlockSize);

  if (NewBlocks > OldBlocks) {
    uint32_t AddedBlocks = NewBlocks - OldBlocks;
    // If we're growing, we have to allocate new Blocks.
    std::vector<uint32_t> AddedBlockList;
    AddedBlockList.resize(AddedBlocks);
    if (auto EC = allocateBlocks(AddedBlocks, AddedBlockList))
      return EC;
    auto &CurrentBlocks = StreamData[Idx].second;
    llvm::append_range(CurrentBlocks, AddedBlockList);
  } else if (OldBlocks > NewBlocks) {
    // For shrinking, free all the Blocks in the Block map, update the stream
    // data, then shrink the directory.
    uint32_t RemovedBlocks = OldBlocks - NewBlocks;
    auto CurrentBlocks = ArrayRef<uint32_t>(StreamData[Idx].second);
    auto RemovedBlockList = CurrentBlocks.drop_front(NewBlocks);
    for (auto P : RemovedBlockList)
      FreeBlocks[P] = true;
    StreamData[Idx].second = CurrentBlocks.drop_back(RemovedBlocks);
  }

  StreamData[Idx].first = Size;
  return Error::success();
}

uint32_t MSFBuilder::getNumStreams() const { return StreamData.size(); }

uint32_t MSFBuilder::getStreamSize(uint32_t StreamIdx) const {
  return StreamData[StreamIdx].first;
}

ArrayRef<uint32_t> MSFBuilder::getStreamBlocks(uint32_t StreamIdx) const {
  return StreamData[StreamIdx].second;
}

uint32_t MSFBuilder::computeDirectoryByteSize() const {
  // The directory has the following layout, where each item is a ulittle32_t:
  //    NumStreams
  //    StreamSizes[NumStreams]
  //    StreamBlocks[NumStreams][]
  uint32_t Size = sizeof(ulittle32_t);             // NumStreams
  Size += StreamData.size() * sizeof(ulittle32_t); // StreamSizes
  for (const auto &D : StreamData) {
    uint32_t ExpectedNumBlocks = bytesToBlocks(D.first, BlockSize);
    assert(ExpectedNumBlocks == D.second.size() &&
           "Unexpected number of blocks");
    Size += ExpectedNumBlocks * sizeof(ulittle32_t);
  }
  return Size;
}

Expected<MSFLayout> MSFBuilder::generateLayout() {
  llvm::TimeTraceScope timeScope("MSF: Generate layout");

  SuperBlock *SB = Allocator.Allocate<SuperBlock>();
  MSFLayout L;
  L.SB = SB;

  std::memcpy(SB->MagicBytes, Magic, sizeof(Magic));
  SB->BlockMapAddr = BlockMapAddr;
  SB->BlockSize = BlockSize;
  SB->NumDirectoryBytes = computeDirectoryByteSize();
  SB->FreeBlockMapBlock = FreePageMap;
  SB->Unknown1 = Unknown1;

  uint32_t NumDirectoryBlocks = bytesToBlocks(SB->NumDirectoryBytes, BlockSize);
  if (NumDirectoryBlocks > DirectoryBlocks.size()) {
    // Our hint wasn't enough to satisfy the entire directory.  Allocate
    // remaining pages.
    std::vector<uint32_t> ExtraBlocks;
    uint32_t NumExtraBlocks = NumDirectoryBlocks - DirectoryBlocks.size();
    ExtraBlocks.resize(NumExtraBlocks);
    if (auto EC = allocateBlocks(NumExtraBlocks, ExtraBlocks))
      return std::move(EC);
    llvm::append_range(DirectoryBlocks, ExtraBlocks);
  } else if (NumDirectoryBlocks < DirectoryBlocks.size()) {
    uint32_t NumUnnecessaryBlocks = DirectoryBlocks.size() - NumDirectoryBlocks;
    for (auto B :
         ArrayRef<uint32_t>(DirectoryBlocks).drop_back(NumUnnecessaryBlocks))
      FreeBlocks[B] = true;
    DirectoryBlocks.resize(NumDirectoryBlocks);
  }

  // Don't set the number of blocks in the file until after allocating Blocks
  // for the directory, since the allocation might cause the file to need to
  // grow.
  SB->NumBlocks = FreeBlocks.size();

  ulittle32_t *DirBlocks = Allocator.Allocate<ulittle32_t>(NumDirectoryBlocks);
  llvm::uninitialized_copy(DirectoryBlocks, DirBlocks);
  L.DirectoryBlocks = ArrayRef<ulittle32_t>(DirBlocks, NumDirectoryBlocks);

  // The stream sizes should be re-allocated as a stable pointer and the stream
  // map should have each of its entries allocated as a separate stable pointer.
  if (!StreamData.empty()) {
    ulittle32_t *Sizes = Allocator.Allocate<ulittle32_t>(StreamData.size());
    L.StreamSizes = ArrayRef<ulittle32_t>(Sizes, StreamData.size());
    L.StreamMap.resize(StreamData.size());
    for (uint32_t I = 0; I < StreamData.size(); ++I) {
      Sizes[I] = StreamData[I].first;
      ulittle32_t *BlockList =
          Allocator.Allocate<ulittle32_t>(StreamData[I].second.size());
      llvm::uninitialized_copy(StreamData[I].second, BlockList);
      L.StreamMap[I] =
          ArrayRef<ulittle32_t>(BlockList, StreamData[I].second.size());
    }
  }

  L.FreePageMap = FreeBlocks;

  return L;
}

static void commitFpm(WritableBinaryStream &MsfBuffer, const MSFLayout &Layout,
                      BumpPtrAllocator &Allocator) {
  auto FpmStream =
      WritableMappedBlockStream::createFpmStream(Layout, MsfBuffer, Allocator);

  // We only need to create the alt fpm stream so that it gets initialized.
  WritableMappedBlockStream::createFpmStream(Layout, MsfBuffer, Allocator,
                                             true);

  uint32_t BI = 0;
  BinaryStreamWriter FpmWriter(*FpmStream);
  while (BI < Layout.SB->NumBlocks) {
    uint8_t ThisByte = 0;
    for (uint32_t I = 0; I < 8; ++I) {
      bool IsFree =
          (BI < Layout.SB->NumBlocks) ? Layout.FreePageMap.test(BI) : true;
      uint8_t Mask = uint8_t(IsFree) << I;
      ThisByte |= Mask;
      ++BI;
    }
    cantFail(FpmWriter.writeObject(ThisByte));
  }
  assert(FpmWriter.bytesRemaining() == 0);
}

Expected<FileBufferByteStream> MSFBuilder::commit(StringRef Path,
                                                  MSFLayout &Layout) {
  llvm::TimeTraceScope timeScope("Commit MSF");

  Expected<MSFLayout> L = generateLayout();
  if (!L)
    return L.takeError();

  Layout = std::move(*L);

  uint64_t FileSize = uint64_t(Layout.SB->BlockSize) * Layout.SB->NumBlocks;
  // Ensure that the file size is under the limit for the specified block size.
  if (FileSize > getMaxFileSizeFromBlockSize(Layout.SB->BlockSize)) {
    msf_error_code error_code = [](uint32_t BlockSize) {
      switch (BlockSize) {
      case 8192:
        return msf_error_code::size_overflow_8192;
      case 16384:
        return msf_error_code::size_overflow_16384;
      case 32768:
        return msf_error_code::size_overflow_32768;
      default:
        return msf_error_code::size_overflow_4096;
      }
    }(Layout.SB->BlockSize);

    return make_error<MSFError>(
        error_code,
        formatv("File size {0,1:N} too large for current PDB page size {1}",
                FileSize, Layout.SB->BlockSize));
  }

  uint64_t NumDirectoryBlocks =
      bytesToBlocks(Layout.SB->NumDirectoryBytes, Layout.SB->BlockSize);
  uint64_t DirectoryBlockMapSize =
      NumDirectoryBlocks * sizeof(support::ulittle32_t);
  if (DirectoryBlockMapSize > Layout.SB->BlockSize) {
    return make_error<MSFError>(msf_error_code::stream_directory_overflow,
                                formatv("The directory block map ({0} bytes) "
                                        "doesn't fit in a block ({1} bytes)",
                                        DirectoryBlockMapSize,
                                        Layout.SB->BlockSize));
  }

  auto CreateFile = [&]() -> Expected<std::unique_ptr<FileOutputBuffer>> {
    if (!Streaming)
      return FileOutputBuffer::create(Path, FileSize);
    if (Path != Streaming->Path)
      return make_error<MSFError>(msf_error_code::not_writable,
                                  "Streaming was started for another path");
    // The streams written so far are already in the file.
    Expected<std::unique_ptr<FileOutputBuffer>> File =
        Streaming->takeBuffer(FileSize);
    Streaming.reset();
    return File;
  };
  Expected<std::unique_ptr<FileOutputBuffer>> OutFileOrError = CreateFile();
  if (auto EC = OutFileOrError.takeError())
    return std::move(EC);

  FileBufferByteStream Buffer(std::move(*OutFileOrError),
                              llvm::endianness::little);
  BinaryStreamWriter Writer(Buffer);

  if (auto EC = Writer.writeObject(*Layout.SB))
    return std::move(EC);

  commitFpm(Buffer, Layout, Allocator);

  uint32_t BlockMapOffset =
      msf::blockToOffset(Layout.SB->BlockMapAddr, Layout.SB->BlockSize);
  Writer.setOffset(BlockMapOffset);
  if (auto EC = Writer.writeArray(Layout.DirectoryBlocks))
    return std::move(EC);

  auto DirStream = WritableMappedBlockStream::createDirectoryStream(
      Layout, Buffer, Allocator);
  BinaryStreamWriter DW(*DirStream);
  if (auto EC = DW.writeInteger<uint32_t>(Layout.StreamSizes.size()))
    return std::move(EC);

  if (auto EC = DW.writeArray(Layout.StreamSizes))
    return std::move(EC);

  for (const auto &Blocks : Layout.StreamMap) {
    if (auto EC = DW.writeArray(Blocks))
      return std::move(EC);
  }

  return std::move(Buffer);
}
