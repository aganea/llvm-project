//===- FunctionDebugKeys.cpp - Keys of the debug info of functions --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// PROTOTYPE, for measurements. Tells whether two functions of two objects
// have the same debug info, and if not, how much must be ignored for it to be
// the same.
//
// For each code section that has COMDAT .debug$S sections of its own, this
// writes nine keys of what those hold. None depends on the numbering of an
// object. A key compares the types that the debug info refers to in one of
// three ways:
//   content:     a type is the hash of its record and of the records that it
//                refers to
//   name:        a class, struct, union or enum is its name; any other type
//                is hashed as above
//   none:        types are left out
// and the places in the source in one of three ways:
//   exact:       a file is its name and checksum; lines as they are
//   no-checksum: a file is its name
//   relative:    a file is its name; a line counts from the first line of the
//                function, and the first line of an inlined function is left
//                out
// The keys are written types first: content/exact, content/no-checksum,
// content/relative, name/exact, and so on.
//
// The compiler writes the functions inlined into a function (S_INLINEES)
// sorted by type index, an order that depends on the object. The nine keys
// take that list as a set. A tenth key, content/exact again, takes it in the
// order of the object: that is what comparing the bytes would see.
//
//===----------------------------------------------------------------------===//

#include "FunctionDebugKeys.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/BinaryFormat/COFF.h"
#include "llvm/DebugInfo/CVPack/FunctionDebug.h"
#include "llvm/DebugInfo/CodeView/CVPacks.h"
#include "llvm/DebugInfo/CodeView/CVRecord.h"
#include "llvm/DebugInfo/CodeView/CodeView.h"
#include "llvm/DebugInfo/CodeView/RecordSerialization.h"
#include "llvm/DebugInfo/CodeView/TypeDeserializer.h"
#include "llvm/DebugInfo/CodeView/TypeHashing.h"
#include "llvm/DebugInfo/CodeView/TypeIndex.h"
#include "llvm/Object/COFF.h"
#include "llvm/Support/BLAKE3.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include <map>

using namespace llvm;
using namespace llvm::codeview;
using namespace llvm::codeview::cvpack;
using namespace llvm::support::endian;

namespace {

enum TypeMode { TypeContent, TypeName, TypeNone, NumTypeModes };
enum PlaceMode { PlaceExact, PlaceNoChecksum, PlaceRelative, NumPlaceModes };
/// The last key: content/exact, with S_INLINEES in the order of the object.
constexpr unsigned ObjectOrder = NumTypeModes * NumPlaceModes;
constexpr unsigned NumLevels = ObjectOrder + 1;

unsigned typeMode(unsigned L) {
  return L == ObjectOrder ? unsigned(TypeContent) : L / NumPlaceModes;
}
bool usesChecksum(unsigned L) {
  return L == ObjectOrder || L % NumPlaceModes == PlaceExact;
}
bool isRelative(unsigned L) {
  return L != ObjectOrder && L % NumPlaceModes == PlaceRelative;
}

enum : unsigned {
  UnkeyedType = 1,
  UnknownFile = 2,
  UnknownContent = 4,
  SeveralSections = 8,
};

/// Line numbers that stand for "step over" and "step into".
bool isSpecialLine(uint32_t Line) {
  return Line == 0xfeefee || Line == 0xf00f00;
}

struct Keys {
  BLAKE3 Hashers[NumLevels];
  uint64_t Bytes = 0;
  unsigned Flags = 0;
  unsigned Sections = 0;
  std::optional<uint32_t> FirstLine;

  void bytes(ArrayRef<uint8_t> Data) {
    for (BLAKE3 &H : Hashers)
      H.update(Data);
  }
  void num(uint64_t V, unsigned L) {
    uint8_t Buffer[8];
    write64le(Buffer, V);
    Hashers[L].update(ArrayRef<uint8_t>(Buffer));
  }
  void num(uint64_t V) {
    for (unsigned L = 0; L != NumLevels; ++L)
      num(V, L);
  }
  void str(StringRef S) {
    num(S.size());
    for (BLAKE3 &H : Hashers)
      H.update(S);
  }
  void line(uint32_t Line) {
    if (!FirstLine && !isSpecialLine(Line))
      FirstLine = Line;
    for (unsigned L = 0; L != NumLevels; ++L)
      num(isRelative(L) && !isSpecialLine(Line)
              ? uint64_t(int64_t(Line) - int64_t(FirstLine.value_or(0)))
              : Line,
          L);
  }
};

std::optional<uint32_t> readAnnotation(ArrayRef<uint8_t> Data, size_t &Pos) {
  if (Pos >= Data.size())
    return std::nullopt;
  uint8_t B0 = Data[Pos];
  if ((B0 & 0x80) == 0) {
    Pos += 1;
    return B0;
  }
  if ((B0 & 0xc0) == 0x80) {
    if (Data.size() - Pos < 2)
      return std::nullopt;
    uint32_t V = (uint32_t(B0 & 0x3f) << 8) | Data[Pos + 1];
    Pos += 2;
    return V;
  }
  if ((B0 & 0xe0) == 0xc0) {
    if (Data.size() - Pos < 4)
      return std::nullopt;
    uint32_t V = (uint32_t(B0 & 0x1f) << 24) | (uint32_t(Data[Pos + 1]) << 16) |
                 (uint32_t(Data[Pos + 2]) << 8) | Data[Pos + 3];
    Pos += 4;
    return V;
  }
  return std::nullopt;
}

class Object {
public:
  explicit Object(const object::COFFObjectFile &Obj) : Obj(Obj) {}
  Error run(raw_ostream &OS);

private:
  const object::COFFObjectFile &Obj;
  /// Of each type record: of its content, and with tag types by name.
  std::vector<GloballyHashedType> TypeHashes, NameHashes;
  ObjectFileTable Files;
  /// The file and first line of each inlined function.
  DenseMap<uint32_t, std::pair<uint32_t, uint32_t>> Inlinees;
  /// By section number.
  std::vector<uint32_t> Associated;
  std::vector<StringRef> SectionNames, Leaders;
  /// By symbol table index.
  struct SymbolInfo {
    StringRef Name;
    int32_t Section = 0;
    uint32_t Value = 0;
    bool IsSection = false;
  };
  DenseMap<uint32_t, SymbolInfo> Symbols;

  ArrayRef<uint8_t> contents(uint32_t Section) const {
    ArrayRef<uint8_t> Data;
    if (auto Sec = Obj.getSection(Section)) {
      if (Error E = Obj.getSectionContents(*Sec, Data))
        consumeError(std::move(E));
    } else {
      consumeError(Sec.takeError());
    }
    return Data;
  }

  Error readSymbols();
  void readInlinees(ArrayRef<uint8_t> Section);
  void addType(Keys &K, uint32_t Index);
  void addTypeSet(Keys &K, ArrayRef<uint32_t> Indices);
  void addFile(Keys &K, uint32_t Offset);
  void addSymbols(Keys &K, ArrayRef<uint8_t> Data, uint32_t Base,
                  std::vector<uint32_t> &Starts);
  void addLines(Keys &K, ArrayRef<uint8_t> Data);
  void addSection(Keys &K, uint32_t Section, uint32_t Code);
};

Error Object::readSymbols() {
  uint32_t NumSections = Obj.getNumberOfSections();
  Associated.assign(NumSections + 1, 0);
  SectionNames.assign(NumSections + 1, StringRef());
  Leaders.assign(NumSections + 1, StringRef());
  for (uint32_t I = 1; I <= NumSections; ++I) {
    auto Sec = Obj.getSection(I);
    if (!Sec)
      return Sec.takeError();
    auto Name = Obj.getSectionName(*Sec);
    if (!Name)
      return Name.takeError();
    SectionNames[I] = *Name;
  }
  for (uint32_t I = 0, E = Obj.getNumberOfSymbols(); I < E; ++I) {
    auto Symbol = Obj.getSymbol(I);
    if (!Symbol)
      return Symbol.takeError();
    auto Name = Obj.getSymbolName(*Symbol);
    if (!Name)
      return Name.takeError();
    SymbolInfo Info;
    Info.Name = *Name;
    Info.Section = Symbol->getSectionNumber();
    Info.Value = Symbol->getValue();
    if (Info.Section > 0 && uint32_t(Info.Section) <= NumSections) {
      const object::coff_aux_section_definition *Definition =
          Symbol->getStorageClass() == COFF::IMAGE_SYM_CLASS_STATIC &&
                  Info.Value == 0 && Info.Name == SectionNames[Info.Section]
              ? Symbol->getSectionDefinition()
              : nullptr;
      if (Definition) {
        Info.IsSection = true;
        if (Definition->Selection == COFF::IMAGE_COMDAT_SELECT_ASSOCIATIVE)
          Associated[Info.Section] = Definition->getNumber(Symbol->isBigObj());
      } else if (Leaders[Info.Section].empty()) {
        Leaders[Info.Section] = Info.Name;
      }
    }
    Symbols[I] = Info;
    I += Symbol->getNumberOfAuxSymbols();
  }
  return Error::success();
}

void Object::readInlinees(ArrayRef<uint8_t> Section) {
  if (Section.size() < 4 ||
      read32le(Section.data()) != COFF::DEBUG_SECTION_MAGIC)
    return;
  for (size_t Offset = 4; Offset + 8 <= Section.size();) {
    uint32_t Kind = read32le(Section.data() + Offset);
    uint32_t Size = read32le(Section.data() + Offset + 4);
    if (Size > Section.size() - Offset - 8)
      break;
    if (Kind == uint32_t(DebugSubsectionKind::InlineeLines) && Size >= 4) {
      const uint8_t *Data = Section.data() + Offset + 8;
      bool ExtraFiles = read32le(Data) == 1;
      for (size_t Pos = 4; Pos + 12 <= Size;) {
        Inlinees.try_emplace(
            read32le(Data + Pos),
            std::make_pair(read32le(Data + Pos + 4), read32le(Data + Pos + 8)));
        Pos += 12;
        if (ExtraFiles) {
          if (Pos + 4 > Size)
            break;
          Pos += 4 + 4 * size_t(read32le(Data + Pos));
        }
      }
    }
    Offset += 8 + ((size_t(Size) + 3) & ~size_t(3));
  }
}

void Object::addType(Keys &K, uint32_t Index) {
  uint32_t ArrayIndex = Index - TypeIndex::FirstNonSimpleIndex;
  if (ArrayIndex >= TypeHashes.size() || TypeHashes[ArrayIndex].empty() ||
      NameHashes[ArrayIndex].empty()) {
    K.Flags |= UnkeyedType;
    return;
  }
  for (unsigned L = 0; L != NumLevels; ++L) {
    if (typeMode(L) == TypeContent)
      K.Hashers[L].update(ArrayRef<uint8_t>(TypeHashes[ArrayIndex].Hash));
    else if (typeMode(L) == TypeName)
      K.Hashers[L].update(ArrayRef<uint8_t>(NameHashes[ArrayIndex].Hash));
  }
}

/// Add types whose order means nothing.
void Object::addTypeSet(Keys &K, ArrayRef<uint32_t> Indices) {
  SmallVector<std::array<uint8_t, 8>, 8> Content, Names;
  for (uint32_t Index : Indices) {
    uint32_t ArrayIndex = Index - TypeIndex::FirstNonSimpleIndex;
    if (ArrayIndex >= TypeHashes.size() || TypeHashes[ArrayIndex].empty() ||
        NameHashes[ArrayIndex].empty()) {
      K.Flags |= UnkeyedType;
      continue;
    }
    Content.push_back(TypeHashes[ArrayIndex].Hash);
    Names.push_back(NameHashes[ArrayIndex].Hash);
  }
  for (const auto &Hash : Content)
    K.Hashers[ObjectOrder].update(ArrayRef<uint8_t>(Hash));
  llvm::sort(Content);
  llvm::sort(Names);
  for (unsigned L = 0; L != ObjectOrder; ++L) {
    if (typeMode(L) == TypeNone)
      continue;
    for (const auto &Hash : typeMode(L) == TypeContent ? Content : Names)
      K.Hashers[L].update(ArrayRef<uint8_t>(Hash));
  }
}

/// The hash of a type record in which a class, struct, union or enum, defined
/// or only declared, stands for its name.
static GloballyHashedType
hashTypeByName(const CVType &Type, ArrayRef<GloballyHashedType> Previous) {
  StringRef Name;
  switch (Type.kind()) {
  case LF_CLASS:
  case LF_STRUCTURE:
  case LF_INTERFACE: {
    ClassRecord Record;
    CVType Copy = Type;
    if (Error E = TypeDeserializer::deserializeAs<ClassRecord>(Copy, Record)) {
      consumeError(std::move(E));
      return {};
    }
    Name = Record.hasUniqueName() ? Record.getUniqueName() : Record.getName();
    break;
  }
  case LF_UNION: {
    UnionRecord Record;
    CVType Copy = Type;
    if (Error E = TypeDeserializer::deserializeAs<UnionRecord>(Copy, Record)) {
      consumeError(std::move(E));
      return {};
    }
    Name = Record.hasUniqueName() ? Record.getUniqueName() : Record.getName();
    break;
  }
  case LF_ENUM: {
    EnumRecord Record;
    CVType Copy = Type;
    if (Error E = TypeDeserializer::deserializeAs<EnumRecord>(Copy, Record)) {
      consumeError(std::move(E));
      return {};
    }
    Name = Record.hasUniqueName() ? Record.getUniqueName() : Record.getName();
    break;
  }
  default:
    return GloballyHashedType::hashType(Type, Previous, Previous);
  }
  BLAKE3 Hasher;
  Hasher.update(StringRef("tag"));
  Hasher.update(Name);
  auto Hash = Hasher.final<8>();
  // An empty hash stands for a record that could not be hashed.
  Hash[0] |= 1;
  return GloballyHashedType(ArrayRef<uint8_t>(Hash));
}

void Object::addFile(Keys &K, uint32_t Offset) {
  std::optional<PackFileEntry> Entry = Files.entryAt(Offset);
  if (!Entry) {
    K.Flags |= UnknownFile;
    K.num(Offset);
    return;
  }
  K.str(Entry->Name);
  for (unsigned L = 0; L != NumLevels; ++L) {
    if (!usesChecksum(L))
      continue;
    K.num(Entry->ChecksumKind, L);
    K.num(Entry->Checksum.size(), L);
    K.Hashers[L].update(Entry->Checksum);
  }
}

/// \p Starts receives the offset in the section of each record, \p Base
/// being that of \p Data.
void Object::addSymbols(Keys &K, ArrayRef<uint8_t> Data, uint32_t Base,
                        std::vector<uint32_t> &Starts) {
  std::vector<uint8_t> Scratch;
  SmallVector<uint32_t, 8> Indices;
  for (size_t Pos = 0; Pos != Data.size();) {
    if (Data.size() - Pos < 4) {
      K.Flags |= UnknownContent;
      return;
    }
    size_t Size = size_t(read16le(Data.data() + Pos)) + 2;
    if (Size < 4 || Size > Data.size() - Pos) {
      K.Flags |= UnknownContent;
      return;
    }
    ArrayRef<uint8_t> Record = Data.slice(Pos, Size);
    Starts.push_back(Base + Pos);
    Pos += Size;
    auto Kind = static_cast<SymbolKind>(read16le(Record.data() + 2));
    Scratch.assign(Record.begin(), Record.end());
    Indices.clear();
    if (Error E = forEachTypeIndex(Record, true,
                                   [&](uint32_t Field, TiRefKind) -> Error {
                                     uint32_t Index =
                                         read32le(Record.data() + Field);
                                     if (Index >=
                                         TypeIndex::FirstNonSimpleIndex) {
                                       Indices.push_back(Index);
                                       write32le(Scratch.data() + Field,
                                                 0x80000000u);
                                     }
                                     return Error::success();
                                   })) {
      consumeError(std::move(E));
      K.Flags |= UnknownContent;
    }

    size_t Annotations = 16 + (Kind == SymbolKind::S_INLINESITE2 ? 4 : 0);
    bool IsInlineSite = (Kind == SymbolKind::S_INLINESITE ||
                         Kind == SymbolKind::S_INLINESITE2) &&
                        Size >= Annotations;
    if (Kind == SymbolKind::S_INLINEES) {
      // The length, the kind and the count.
      K.bytes(ArrayRef<uint8_t>(Scratch).take_front(std::min<size_t>(8, Size)));
      addTypeSet(K, Indices);
      continue;
    }
    if (!IsInlineSite) {
      K.bytes(Scratch);
      for (uint32_t Index : Indices)
        addType(K, Index);
      continue;
    }

    // The size of the record depends on how file references are encoded.
    K.bytes(ArrayRef<uint8_t>(Scratch).slice(2, Annotations - 2));
    for (uint32_t Index : Indices)
      addType(K, Index);
    auto Inlinee = Inlinees.find(read32le(Record.data() + 12));
    if (Inlinee == Inlinees.end()) {
      K.Flags |= UnknownContent;
    } else {
      addFile(K, Inlinee->second.first);
      for (unsigned L = 0; L != NumLevels; ++L)
        if (!isRelative(L))
          K.num(Inlinee->second.second, L);
    }
    ArrayRef<uint8_t> Ops = Record.drop_front(Annotations);
    for (size_t At = 0; At < Ops.size();) {
      std::optional<uint32_t> Op = readAnnotation(Ops, At);
      if (!Op) {
        K.Flags |= UnknownContent;
        break;
      }
      if (*Op == uint32_t(BinaryAnnotationsOpCode::Invalid))
        break;
      K.num(*Op);
      unsigned Operands =
          *Op ==
                  uint32_t(BinaryAnnotationsOpCode::ChangeCodeLengthAndCodeOffset)
              ? 2
              : 1;
      for (unsigned I = 0; I != Operands; ++I) {
        std::optional<uint32_t> Operand = readAnnotation(Ops, At);
        if (!Operand) {
          K.Flags |= UnknownContent;
          return;
        }
        if (*Op == uint32_t(BinaryAnnotationsOpCode::ChangeFile))
          addFile(K, *Operand);
        else
          K.num(*Operand);
      }
    }
    K.num(~0ull);
  }
}

void Object::addLines(Keys &K, ArrayRef<uint8_t> Data) {
  if (Data.size() < 12) {
    K.Flags |= UnknownContent;
    return;
  }
  // The offset and the segment are relocated.
  uint16_t Flags = read16le(Data.data() + 6);
  K.bytes(Data.slice(0, 12));
  bool Columns = Flags & LF_HaveColumns;
  for (size_t Pos = 12; Pos != Data.size();) {
    if (Data.size() - Pos < 12) {
      K.Flags |= UnknownContent;
      return;
    }
    uint32_t NumLines = read32le(Data.data() + Pos + 4);
    uint64_t BlockSize = 12 + uint64_t(NumLines) * (Columns ? 12 : 8);
    if (read32le(Data.data() + Pos + 8) != BlockSize ||
        BlockSize > Data.size() - Pos) {
      K.Flags |= UnknownContent;
      return;
    }
    addFile(K, read32le(Data.data() + Pos));
    K.num(NumLines);
    const uint8_t *Lines = Data.data() + Pos + 12;
    for (uint32_t I = 0; I != NumLines; ++I) {
      uint32_t Bits = read32le(Lines + 8 * I + 4);
      K.num(read32le(Lines + 8 * I));
      K.line(Bits & 0x00ffffff);
      K.num(Bits >> 24);
    }
    if (Columns)
      K.bytes(ArrayRef<uint8_t>(Lines + 8 * size_t(NumLines),
                                4 * size_t(NumLines)));
    Pos += BlockSize;
  }
}

void Object::addSection(Keys &K, uint32_t Section, uint32_t Code) {
  ArrayRef<uint8_t> Data = contents(Section);
  K.Bytes += Data.size();
  if (++K.Sections > 1)
    K.Flags |= SeveralSections;
  if (Data.size() < 4 || read32le(Data.data()) != COFF::DEBUG_SECTION_MAGIC) {
    K.Flags |= UnknownContent;
    return;
  }
  // Where each symbol record and each other subsection starts.
  std::vector<uint32_t> Starts;
  for (size_t Offset = 4; Offset + 8 <= Data.size();) {
    uint32_t Kind = read32le(Data.data() + Offset);
    uint32_t Size = read32le(Data.data() + Offset + 4);
    if (Size > Data.size() - Offset - 8) {
      K.Flags |= UnknownContent;
      break;
    }
    ArrayRef<uint8_t> Content = Data.slice(Offset + 8, Size);
    K.num(Kind);
    if (Kind == uint32_t(DebugSubsectionKind::Symbols)) {
      addSymbols(K, Content, Offset + 8, Starts);
    } else if (Kind == uint32_t(DebugSubsectionKind::Lines)) {
      Starts.push_back(Offset + 8);
      addLines(K, Content);
    } else {
      Starts.push_back(Offset + 8);
      K.Flags |= UnknownContent;
      K.bytes(Content);
    }
    Offset += 8 + ((size_t(Size) + 3) & ~size_t(3));
  }

  // What the debug info points at. A place in the function is its offset; a
  // symbol is its name.
  auto Sec = Obj.getSection(Section);
  if (!Sec) {
    consumeError(Sec.takeError());
    return;
  }
  ArrayRef<object::coff_relocation> Relocations = Obj.getRelocations(*Sec);
  K.num(Relocations.size());
  for (const object::coff_relocation &R : Relocations) {
    // The record, and the place in it: the size of an inline site depends on
    // how its file references are encoded.
    auto Start = llvm::upper_bound(Starts, uint32_t(R.VirtualAddress));
    if (Start == Starts.begin()) {
      K.Flags |= UnknownContent;
      continue;
    }
    --Start;
    K.num(Start - Starts.begin());
    K.num(R.VirtualAddress - *Start);
    K.num(R.Type);
    auto It = Symbols.find(R.SymbolTableIndex);
    if (It == Symbols.end()) {
      K.Flags |= UnknownContent;
      continue;
    }
    const SymbolInfo &Target = It->second;
    uint32_t Number = Target.Section > 0 ? Target.Section : 0;
    if (Number != 0 && Number < Associated.size() &&
        (Number == Code || Associated[Number] == Code)) {
      K.str(Number == Code ? StringRef() : SectionNames[Number]);
      K.num(Target.Value);
    } else if (Target.IsSection) {
      K.str(Target.Name);
      K.str(Leaders[Number]);
    } else {
      K.str(Target.Name);
    }
  }
}

Error Object::run(raw_ostream &OS) {
  if (Error E = readSymbols())
    return E;

  std::vector<ArrayRef<uint8_t>> Main;
  std::vector<uint32_t> Functions;
  for (uint32_t I = 1, E = Obj.getNumberOfSections(); I <= E; ++I) {
    if (SectionNames[I] == ".debug$T" && TypeHashes.empty()) {
      ArrayRef<uint8_t> Data = contents(I);
      if (Data.size() < 4 || read32le(Data.data()) != COFF::DEBUG_SECTION_MAGIC)
        continue;
      std::vector<CVType> Types;
      if (Error Err = forEachCodeViewRecord<CVType>(
              Data.drop_front(4), [&](const CVType &Type) -> Error {
                Types.push_back(Type);
                return Error::success();
              }))
        return Err;
      TypeHashes.reserve(Types.size());
      NameHashes.reserve(Types.size());
      for (const CVType &Type : Types) {
        TypeHashes.push_back(
            GloballyHashedType::hashType(Type, TypeHashes, TypeHashes));
        NameHashes.push_back(hashTypeByName(Type, NameHashes));
      }
    } else if (SectionNames[I] == ".debug$S") {
      if (Associated[I] != 0)
        Functions.push_back(I);
      else
        Main.push_back(contents(I));
    }
  }
  if (auto Table = ObjectFileTable::create(Main))
    Files = std::move(*Table);
  else
    return Table.takeError();
  for (ArrayRef<uint8_t> Section : Main)
    readInlinees(Section);

  std::map<uint32_t, Keys> ByCode;
  for (uint32_t Section : Functions)
    addSection(ByCode[Associated[Section]], Section, Associated[Section]);
  for (auto &[Code, K] : ByCode) {
    OS << Code << '\t' << K.Bytes << '\t' << K.Flags;
    for (BLAKE3 &H : K.Hashers)
      OS << '\t' << toHex(H.final<6>(), /*LowerCase=*/true);
    OS << '\n';
  }
  return Error::success();
}

} // namespace

Error llvm::writeFunctionDebugKeys(StringRef Path, raw_ostream &OS) {
  auto Buffer = MemoryBuffer::getFile(Path, /*IsText=*/false,
                                      /*RequiresNullTerminator=*/false);
  if (!Buffer)
    return createFileError(Path, Buffer.getError());
  auto Obj = object::COFFObjectFile::create((*Buffer)->getMemBufferRef());
  if (!Obj)
    return createFileError(Path, Obj.takeError());
  if (Error E = Object(**Obj).run(OS))
    return createFileError(Path, std::move(E));
  return Error::success();
}
