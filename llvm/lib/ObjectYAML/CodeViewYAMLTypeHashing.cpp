//===- CodeViewYAMLTypeHashing.cpp - CodeView YAMLIO type hashing ---------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file defines classes for handling the YAML representation of CodeView
// Debug Info.
//
//===----------------------------------------------------------------------===//

#include "llvm/ObjectYAML/CodeViewYAMLTypeHashing.h"

#include "llvm/BinaryFormat/COFF.h"
#include "llvm/Support/BinaryStreamReader.h"
#include "llvm/Support/BinaryStreamWriter.h"

using namespace llvm;
using namespace llvm::codeview;
using namespace llvm::CodeViewYAML;
using namespace llvm::yaml;

namespace llvm {
namespace yaml {

void MappingTraits<DebugHSection>::mapping(IO &io, DebugHSection &DebugH) {
  io.mapOptional("Magic", DebugH.Magic,
                 yaml::Hex32(COFF::DEBUG_HASHES_SECTION_MAGIC));
  io.mapRequired("Version", DebugH.Version);
  io.mapRequired("HashAlgorithm", DebugH.HashAlgorithm);
  io.mapOptional("HashValues", DebugH.Hashes);
  io.mapOptional("ItemBits", DebugH.ItemBits);
}

void ScalarTraits<GlobalHash>::output(const GlobalHash &GH, void *Ctx,
                                      raw_ostream &OS) {
  ScalarTraits<BinaryRef>::output(GH.Hash, Ctx, OS);
}

StringRef ScalarTraits<GlobalHash>::input(StringRef Scalar, void *Ctx,
                                          GlobalHash &GH) {
  return ScalarTraits<BinaryRef>::input(Scalar, Ctx, GH.Hash);
}

} // end namespace yaml
} // end namespace llvm

std::optional<DebugHSection>
llvm::CodeViewYAML::fromDebugH(ArrayRef<uint8_t> DebugH) {
  if (DebugH.size() < 8)
    return std::nullopt;

  BinaryStreamReader Reader(DebugH, llvm::endianness::little);
  DebugHSection DHS;
  uint32_t Magic;
  cantFail(Reader.readInteger(Magic));
  DHS.Magic = Magic;
  cantFail(Reader.readInteger(DHS.Version));
  cantFail(Reader.readInteger(DHS.HashAlgorithm));
  if (Magic != COFF::DEBUG_HASHES_SECTION_MAGIC || DHS.Version > 1)
    return std::nullopt;

  // Since version 1, the hashes are followed by a bit per hash, so N hashes
  // take 8 * N + ceil(N / 8) bytes.
  uint64_t Size = Reader.bytesRemaining();
  uint64_t NumHashes = DHS.Version == 0 ? Size / 8 : Size * 8 / 65;
  if (Size !=
      NumHashes * 8 + (DHS.Version == 0 ? 0 : divideCeil(NumHashes, 8)))
    return std::nullopt;
  for (uint64_t I = 0; I < NumHashes; ++I) {
    ArrayRef<uint8_t> S;
    cantFail(Reader.readBytes(S, 8));
    DHS.Hashes.emplace_back(S);
  }
  if (DHS.Version == 1) {
    ArrayRef<uint8_t> Bits;
    cantFail(Reader.readBytes(Bits, Reader.bytesRemaining()));
    DHS.ItemBits.emplace(Bits);
  }
  assert(Reader.bytesRemaining() == 0);
  return DHS;
}

ArrayRef<uint8_t> llvm::CodeViewYAML::toDebugH(const DebugHSection &DebugH,
                                               BumpPtrAllocator &Alloc) {
  uint32_t Size = 8 + 8 * DebugH.Hashes.size();
  if (DebugH.ItemBits)
    Size += DebugH.ItemBits->binary_size();
  uint8_t *Data = Alloc.Allocate<uint8_t>(Size);
  MutableArrayRef<uint8_t> Buffer(Data, Size);
  BinaryStreamWriter Writer(Buffer, llvm::endianness::little);

  cantFail(Writer.writeInteger(uint32_t(DebugH.Magic)));
  cantFail(Writer.writeInteger(DebugH.Version));
  cantFail(Writer.writeInteger(DebugH.HashAlgorithm));
  SmallString<8> Hash;
  for (const auto &H : DebugH.Hashes) {
    Hash.clear();
    raw_svector_ostream OS(Hash);
    H.Hash.writeAsBinary(OS);
    assert((Hash.size() == 8) && "Invalid hash size!");
    cantFail(Writer.writeFixedString(Hash));
  }
  if (DebugH.ItemBits) {
    SmallString<64> Bits;
    raw_svector_ostream OS(Bits);
    DebugH.ItemBits->writeAsBinary(OS);
    cantFail(Writer.writeFixedString(Bits));
  }
  assert(Writer.bytesRemaining() == 0);
  return Buffer;
}
