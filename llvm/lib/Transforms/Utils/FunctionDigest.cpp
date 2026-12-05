//===- FunctionDigest.cpp - Content digests of functions ------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// PROTOTYPE. See FunctionDigest.h.
//
// Each global of the module is a node, with a local digest of its own content.
// A reference to a named global is hashed as its name, and adds an edge to
// that global. A local-linkage global also has an edge to each of its users.
// The digest of a function combines its local digest with that of everything
// reachable from it, computed once per strongly connected component.
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Utils/FunctionDigest.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/IR/Attributes.h"
#include "llvm/IR/ConstantRange.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/GlobalAlias.h"
#include "llvm/IR/GlobalIFunc.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/InlineAsm.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/Operator.h"
#include "llvm/Support/BLAKE3.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/TimeProfiler.h"
#include "llvm/Support/raw_ostream.h"
#include <chrono>

using namespace llvm;

static cl::opt<std::string>
    DigestOutput("function-digest-out", cl::Hidden,
                 cl::desc("Write the digest of every function to this file"));

static cl::opt<std::string> CodeGenDigestOutput(
    "function-digest-codegen-out", cl::Hidden,
    cl::desc("Write the digest of every function before code generation to "
             "this file"));

static cl::opt<std::string> DigestEnvironment(
    "function-digest-env", cl::Hidden,
    cl::desc("The environment string of print<function-digest>"));

static cl::opt<std::string> DigestExplain(
    "function-digest-explain", cl::Hidden,
    cl::desc("Also write the globals that the digest of this function covers"));

// For measurements only.
static cl::opt<std::string> DigestRefsOutput(
    "function-digest-refs-out", cl::Hidden,
    cl::desc("Write which definitions each global of the module refers to, "
             "before optimization, to this file"));

static cl::list<std::string> DigestLineCallees(
    "function-digest-line-callee", cl::Hidden, cl::CommaSeparated,
    cl::desc("Also write a second digest of every function, which leaves out "
             "the integer constants passed to the functions whose name "
             "contains one of these: the line numbers of assertions"));

namespace {

class Builder {
  BLAKE3 Hasher;

public:
  void tag(char C) {
    Hasher.update(ArrayRef<uint8_t>(reinterpret_cast<const uint8_t *>(&C), 1));
  }
  void num(uint64_t V) {
    uint8_t Buffer[8];
    support::endian::write64le(Buffer, V);
    Hasher.update(ArrayRef<uint8_t>(Buffer));
  }
  void str(StringRef S) {
    num(S.size());
    Hasher.update(S);
  }
  void digest(const FunctionDigest &D) { Hasher.update(ArrayRef<uint8_t>(D)); }
  void apint(const APInt &V) {
    num(V.getBitWidth());
    for (unsigned I = 0, E = V.getNumWords(); I != E; ++I)
      num(V.getRawData()[I]);
  }
  FunctionDigest final() { return Hasher.final<16>(); }
};

unsigned encodeAlign(MaybeAlign A) { return A ? Log2(*A) + 1 : 0; }

/// What hashing a node, or a part of it, found besides bytes.
struct Sink {
  /// The named globals referenced.
  SmallVector<const GlobalValue *, 8> Refs;
  /// Distinct metadata nodes, numbered in the order met.
  DenseMap<const MDNode *, unsigned> Distinct;
  /// Something has no identity that another module could share.
  bool ModuleSpecific = false;
};

/// A digest that does not depend on where it is used.
struct Cached {
  FunctionDigest Digest{};
  SmallVector<const GlobalValue *, 2> Refs;
  bool ModuleSpecific = false;
};

struct Node {
  const GlobalValue *GV = nullptr;
  FunctionDigest Local{};
  /// Of what the code generator can see of this global from a function that
  /// refers to it.
  FunctionDigest Shallow{};
  SmallVector<const GlobalValue *, 8> Refs;
  unsigned NumInstructions = 0;
  bool ModuleSpecific = false;
};

class ModuleDigester {
public:
  explicit ModuleDigester(const Module &M, bool MaskLineArguments = false)
      : M(M), MaskLineArguments(MaskLineArguments) {
    M.getMDKindNames(MDKindNames);
  }

  ModuleFunctionDigests run(StringRef Environment, FunctionDigestKind Kind);
  void explain(raw_ostream &OS, const Function &F);
  void writeRefs(raw_ostream &OS);

private:
  const Module &M;
  /// Leave out the integer constants passed to -function-digest-line-callee.
  bool MaskLineArguments;
  DenseMap<const Function *, bool> LineCallees;
  SmallVector<StringRef, 48> MDKindNames;
  std::vector<Node> Nodes;
  DenseMap<const GlobalValue *, unsigned> NodeIndex;
  std::vector<SmallVector<unsigned, 4>> Edges;
  DenseMap<Type *, FunctionDigest> Types;
  DenseMap<void *, FunctionDigest> AttributeLists;
  DenseMap<const Constant *, Cached> Constants;
  DenseMap<const MDNode *, Cached> PureMetadata;
  DenseMap<const MDNode *, bool> MetadataPurity;
  SmallPtrSet<const GlobalVariable *, 4> ContentInProgress;

  // Numbers of the arguments, blocks and instructions of the function being
  // hashed.
  DenseMap<const Value *, unsigned> Locals;

  FunctionDigest typeDigest(Type *T);
  FunctionDigest attributeListDigest(AttributeList AL);
  void addAttributeSet(Builder &B, AttributeSet AS);

  static bool isContentAddressed(const GlobalVariable &GV);
  const Cached &contentDigest(const GlobalVariable &GV);
  const Cached &constantDigest(const Constant *C);
  void addConstantBody(Builder &B, const Constant *C, Sink &S);
  void addConstant(Builder &B, const Constant *C, Sink &S);
  void addGlobalRef(Builder &B, const GlobalValue *GV, Sink &S);
  void addCached(Builder &B, const Cached &C, Sink &S);

  bool isPureMetadata(const MDNode *N);
  void addMetadata(Builder &B, const Metadata *MD, Sink &S);
  void addAttachments(Builder &B,
                      ArrayRef<std::pair<unsigned, MDNode *>> Attachments,
                      Sink &S);

  void addGlobalCommon(Builder &B, const GlobalValue &GV, Sink &S);
  void addOperand(Builder &B, const Value *V, Sink &S);
  bool takesLineArguments(const Instruction &I);
  void addSpecialState(Builder &B, const Instruction &I, Sink &S);
  void addBody(Builder &B, const Function &F, Sink &S, Node &N);

  void hashFunction(const Function &F, Node &N);
  void hashVariable(const GlobalVariable &GV, Node &N);
  void hashIndirect(const GlobalValue &GV, const Constant *Target, Node &N);
  FunctionDigest environmentDigest(StringRef Environment);
  void buildEdges();
  void addCodeGenEntries(ModuleFunctionDigests &Result);
};

FunctionDigest ModuleDigester::typeDigest(Type *T) {
  auto It = Types.find(T);
  if (It != Types.end())
    return It->second;

  Builder B;
  B.tag('T');
  B.num(T->getTypeID());
  switch (T->getTypeID()) {
  case Type::IntegerTyID:
    B.num(cast<IntegerType>(T)->getBitWidth());
    break;
  case Type::PointerTyID:
    B.num(T->getPointerAddressSpace());
    break;
  case Type::StructTyID: {
    // The name of a struct type is not part of it: the same name can stand
    // for another layout in another module.
    auto *ST = cast<StructType>(T);
    B.num(ST->isOpaque());
    B.num(ST->isPacked());
    if (!ST->isOpaque()) {
      B.num(ST->getNumElements());
      for (Type *Element : ST->elements())
        B.digest(typeDigest(Element));
    }
    break;
  }
  case Type::ArrayTyID:
    B.num(T->getArrayNumElements());
    B.digest(typeDigest(T->getArrayElementType()));
    break;
  case Type::FixedVectorTyID:
  case Type::ScalableVectorTyID:
    B.num(cast<VectorType>(T)->getElementCount().getKnownMinValue());
    B.digest(typeDigest(cast<VectorType>(T)->getElementType()));
    break;
  case Type::FunctionTyID: {
    auto *FT = cast<FunctionType>(T);
    B.num(FT->isVarArg());
    B.digest(typeDigest(FT->getReturnType()));
    B.num(FT->getNumParams());
    for (Type *Param : FT->params())
      B.digest(typeDigest(Param));
    break;
  }
  case Type::TargetExtTyID: {
    auto *TT = cast<TargetExtType>(T);
    B.str(TT->getName());
    B.num(TT->getNumTypeParameters());
    for (Type *Param : TT->type_params())
      B.digest(typeDigest(Param));
    B.num(TT->getNumIntParameters());
    for (unsigned Param : TT->int_params())
      B.num(Param);
    break;
  }
  case Type::TypedPointerTyID:
    B.num(T->getPointerAddressSpace());
    break;
  default:
    break;
  }
  FunctionDigest D = B.final();
  Types[T] = D;
  return D;
}

void ModuleDigester::addAttributeSet(Builder &B, AttributeSet AS) {
  for (Attribute A : AS) {
    if (A.isTypeAttribute()) {
      B.tag('t');
      B.num(A.getKindAsEnum());
      if (Type *T = A.getValueAsType())
        B.digest(typeDigest(T));
    } else {
      B.tag('s');
      B.str(A.getAsString());
    }
  }
  B.tag(';');
}

FunctionDigest ModuleDigester::attributeListDigest(AttributeList AL) {
  void *Key = AL.getRawPointer();
  if (!Key)
    return {};
  auto It = AttributeLists.find(Key);
  if (It != AttributeLists.end())
    return It->second;

  Builder B;
  B.tag('L');
  for (unsigned Index : AL.indexes()) {
    AttributeSet AS = AL.getAttributes(Index);
    if (!AS.hasAttributes())
      continue;
    B.num(Index);
    addAttributeSet(B, AS);
  }
  FunctionDigest D = B.final();
  AttributeLists[Key] = D;
  return D;
}

void ModuleDigester::addCached(Builder &B, const Cached &C, Sink &S) {
  B.digest(C.Digest);
  S.Refs.append(C.Refs.begin(), C.Refs.end());
  S.ModuleSpecific |= C.ModuleSpecific;
}

/// A private constant whose address is not significant has no identity but
/// its content. Its name, which often carries a counter, is left out.
bool ModuleDigester::isContentAddressed(const GlobalVariable &GV) {
  return GV.hasPrivateLinkage() && GV.hasGlobalUnnamedAddr() &&
         GV.isConstant() && GV.hasInitializer() && !GV.isThreadLocal() &&
         !GV.hasSection() && !GV.hasComdat();
}

const Cached &ModuleDigester::contentDigest(const GlobalVariable &GV) {
  auto It = Constants.find(&GV);
  if (It != Constants.end())
    return It->second;

  Cached Result;
  Sink S;
  Builder B;
  B.tag('v');
  B.digest(typeDigest(GV.getValueType()));
  B.num(GV.getAddressSpace());
  B.num(encodeAlign(GV.getAlign()));
  if (GV.hasAttributes())
    addAttributeSet(B, GV.getAttributes());
  SmallVector<std::pair<unsigned, MDNode *>, 2> Attachments;
  GV.getAllMetadata(Attachments);
  addAttachments(B, Attachments, S);
  if (!ContentInProgress.insert(&GV).second) {
    // A constant that refers to itself: give up on sharing it.
    S.ModuleSpecific = true;
  } else {
    addConstant(B, GV.getInitializer(), S);
    ContentInProgress.erase(&GV);
  }
  Result.Digest = B.final();
  Result.Refs.append(S.Refs.begin(), S.Refs.end());
  Result.ModuleSpecific = S.ModuleSpecific;
  return Constants[&GV] = std::move(Result);
}

void ModuleDigester::addGlobalRef(Builder &B, const GlobalValue *GV, Sink &S) {
  if (const auto *Var = dyn_cast<GlobalVariable>(GV);
      Var && isContentAddressed(*Var)) {
    B.tag('A');
    // Copy: hashing the content can grow the map.
    Cached Content = contentDigest(*Var);
    addCached(B, Content, S);
    return;
  }
  B.tag('N');
  B.str(GV->getName());
  if (!GV->hasName())
    S.ModuleSpecific = true;
  S.Refs.push_back(GV);
}

void ModuleDigester::addConstantBody(Builder &B, const Constant *C, Sink &S) {
  B.tag('k');
  B.num(C->getValueID());
  B.digest(typeDigest(C->getType()));
  if (const auto *CI = dyn_cast<ConstantInt>(C)) {
    B.apint(CI->getValue());
    return;
  }
  if (const auto *CF = dyn_cast<ConstantFP>(C)) {
    B.apint(CF->getValueAPF().bitcastToAPInt());
    return;
  }
  if (const auto *CDS = dyn_cast<ConstantDataSequential>(C)) {
    B.str(CDS->getRawDataValues());
    return;
  }
  if (isa<ConstantAggregateZero>(C) || isa<ConstantPointerNull>(C) ||
      isa<UndefValue>(C) || isa<ConstantTokenNone>(C) ||
      isa<ConstantTargetNone>(C))
    return;
  if (const auto *BA = dyn_cast<BlockAddress>(C)) {
    addGlobalRef(B, BA->getFunction(), S);
    unsigned Index = 0;
    for (const BasicBlock &BB : *BA->getFunction()) {
      if (&BB == BA->getBasicBlock())
        break;
      ++Index;
    }
    B.num(Index);
    return;
  }
  if (const auto *CE = dyn_cast<ConstantExpr>(C)) {
    B.num(CE->getOpcode());
    B.num(CE->getRawSubclassOptionalData());
    if (const auto *GEP = dyn_cast<GEPOperator>(CE)) {
      B.digest(typeDigest(GEP->getSourceElementType()));
      if (std::optional<ConstantRange> InRange = GEP->getInRange()) {
        B.apint(InRange->getLower());
        B.apint(InRange->getUpper());
      }
    }
    if (CE->getOpcode() == Instruction::ShuffleVector)
      for (int Element : CE->getShuffleMask())
        B.num(Element);
  } else if (C->getNumOperands() == 0) {
    // A kind of constant that this code does not know.
    S.ModuleSpecific = true;
  }
  B.num(C->getNumOperands());
  for (const Use &Op : C->operands())
    addConstant(B, cast<Constant>(Op.get()), S);
}

const Cached &ModuleDigester::constantDigest(const Constant *C) {
  auto It = Constants.find(C);
  if (It != Constants.end())
    return It->second;

  Cached Result;
  Sink S;
  Builder B;
  addConstantBody(B, C, S);
  Result.Digest = B.final();
  Result.Refs.append(S.Refs.begin(), S.Refs.end());
  Result.ModuleSpecific = S.ModuleSpecific;
  return Constants[C] = std::move(Result);
}

void ModuleDigester::addConstant(Builder &B, const Constant *C, Sink &S) {
  if (const auto *GV = dyn_cast<GlobalValue>(C)) {
    addGlobalRef(B, GV, S);
    return;
  }
  // Small constants are hashed in place.
  if (const auto *CI = dyn_cast<ConstantInt>(C);
      CI && CI->getType()->isIntegerTy()) {
    B.tag('I');
    B.apint(CI->getValue());
    return;
  }
  if (isa<ConstantPointerNull>(C)) {
    B.tag('0');
    B.num(C->getType()->getPointerAddressSpace());
    return;
  }
  B.tag('K');
  // Copy: hashing an operand can grow the map.
  Cached Result = constantDigest(C);
  addCached(B, Result, S);
}

/// A uniqued tuple that holds no distinct node and no function-local value
/// hashes the same wherever it is used.
bool ModuleDigester::isPureMetadata(const MDNode *N) {
  if (!isa<MDTuple>(N))
    return true; // Debug info, which is ignored.
  if (!N->isUniqued())
    return false;
  auto It = MetadataPurity.find(N);
  if (It != MetadataPurity.end())
    return It->second;
  bool Pure = true;
  for (const MDOperand &Op : N->operands()) {
    const Metadata *MD = Op.get();
    if (!MD || isa<MDString>(MD) || isa<ConstantAsMetadata>(MD))
      continue;
    if (const auto *Child = dyn_cast<MDNode>(MD);
        Child && isPureMetadata(Child))
      continue;
    Pure = false;
    break;
  }
  return MetadataPurity[N] = Pure;
}

void ModuleDigester::addMetadata(Builder &B, const Metadata *MD, Sink &S) {
  if (!MD) {
    B.tag('0');
    return;
  }
  if (const auto *String = dyn_cast<MDString>(MD)) {
    B.tag('S');
    B.str(String->getString());
    return;
  }
  if (const auto *CAM = dyn_cast<ConstantAsMetadata>(MD)) {
    B.tag('C');
    addConstant(B, CAM->getValue(), S);
    return;
  }
  if (const auto *LAM = dyn_cast<LocalAsMetadata>(MD)) {
    B.tag('L');
    addOperand(B, LAM->getValue(), S);
    return;
  }
  const auto *N = dyn_cast<MDNode>(MD);
  if (!N || !isa<MDTuple>(N)) {
    // Debug info is not part of the code.
    B.tag('D');
    return;
  }
  if (!N->isUniqued()) {
    auto [It, New] = S.Distinct.try_emplace(N, S.Distinct.size());
    if (!New) {
      B.tag('r');
      B.num(It->second);
      return;
    }
    B.tag('d');
    B.num(It->second);
    B.num(N->getNumOperands());
    for (const MDOperand &Op : N->operands())
      addMetadata(B, Op.get(), S);
    return;
  }
  if (!isPureMetadata(N)) {
    B.tag('i');
    B.num(N->getNumOperands());
    for (const MDOperand &Op : N->operands())
      addMetadata(B, Op.get(), S);
    return;
  }
  B.tag('u');
  auto It = PureMetadata.find(N);
  if (It == PureMetadata.end()) {
    Cached Result;
    Sink Sub;
    Builder SubBuilder;
    SubBuilder.num(N->getNumOperands());
    for (const MDOperand &Op : N->operands())
      addMetadata(SubBuilder, Op.get(), Sub);
    Result.Digest = SubBuilder.final();
    Result.Refs.append(Sub.Refs.begin(), Sub.Refs.end());
    Result.ModuleSpecific = Sub.ModuleSpecific;
    It = PureMetadata.try_emplace(N, std::move(Result)).first;
  }
  addCached(B, It->second, S);
}

void ModuleDigester::addAttachments(
    Builder &B, ArrayRef<std::pair<unsigned, MDNode *>> Attachments, Sink &S) {
  for (const auto &[Kind, N] : Attachments) {
    // Debug info, and a source location that is only used in diagnostics.
    StringRef Name =
        Kind < MDKindNames.size() ? MDKindNames[Kind] : StringRef();
    if (Kind == LLVMContext::MD_dbg || Kind == LLVMContext::MD_DIAssignID ||
        Name == "heapallocsite" || Name == "srcloc")
      continue;
    B.tag('M');
    B.str(Name);
    addMetadata(B, N, S);
  }
  B.tag(';');
}

void ModuleDigester::addGlobalCommon(Builder &B, const GlobalValue &GV,
                                     Sink &S) {
  B.str(GV.getName());
  if (!GV.hasName())
    S.ModuleSpecific = true;
  B.num(GV.getLinkage());
  B.num(GV.getVisibility());
  B.num(GV.getDLLStorageClass());
  B.num(GV.isDSOLocal());
  B.num(static_cast<unsigned>(GV.getUnnamedAddr()));
  B.num(GV.getThreadLocalMode());
  B.num(GV.getAddressSpace());
  B.str(GV.getPartition());
  B.digest(typeDigest(GV.getValueType()));
  if (const Comdat *C = GV.getComdat()) {
    B.tag('c');
    B.str(C->getName());
    B.num(C->getSelectionKind());
  }
}

void ModuleDigester::addOperand(Builder &B, const Value *V, Sink &S) {
  if (const auto *C = dyn_cast<Constant>(V)) {
    addConstant(B, C, S);
    return;
  }
  if (isa<Argument>(V) || isa<Instruction>(V) || isa<BasicBlock>(V)) {
    auto It = Locals.find(V);
    if (It == Locals.end()) {
      S.ModuleSpecific = true;
      return;
    }
    B.tag('l');
    B.num(It->second);
    return;
  }
  if (const auto *MAV = dyn_cast<MetadataAsValue>(V)) {
    B.tag('m');
    addMetadata(B, MAV->getMetadata(), S);
    return;
  }
  if (const auto *IA = dyn_cast<InlineAsm>(V)) {
    B.tag('x');
    B.str(IA->getAsmString());
    B.str(IA->getConstraintString());
    B.num(IA->hasSideEffects());
    B.num(IA->isAlignStack());
    B.num(IA->getDialect());
    B.num(IA->canThrow());
    B.digest(typeDigest(IA->getFunctionType()));
    return;
  }
  S.ModuleSpecific = true;
}

/// The state of an instruction that is neither its opcode, its type, its
/// optional flags nor its operands. This follows
/// Instruction::hasSameSpecialState.
void ModuleDigester::addSpecialState(Builder &B, const Instruction &I,
                                     Sink &S) {
  if (const auto *AI = dyn_cast<AllocaInst>(&I)) {
    B.digest(typeDigest(AI->getAllocatedType()));
    B.num(encodeAlign(AI->getAlign()));
    B.num(AI->isUsedWithInAlloca());
    B.num(AI->isSwiftError());
  } else if (const auto *LI = dyn_cast<LoadInst>(&I)) {
    B.num(LI->isVolatile());
    B.num(LI->isElementwise());
    B.num(encodeAlign(LI->getAlign()));
    B.num(static_cast<unsigned>(LI->getOrdering()));
    B.num(LI->getSyncScopeID());
  } else if (const auto *SI = dyn_cast<StoreInst>(&I)) {
    B.num(SI->isVolatile());
    B.num(SI->isElementwise());
    B.num(encodeAlign(SI->getAlign()));
    B.num(static_cast<unsigned>(SI->getOrdering()));
    B.num(SI->getSyncScopeID());
  } else if (const auto *CI = dyn_cast<CmpInst>(&I)) {
    B.num(CI->getPredicate());
  } else if (const auto *SI = dyn_cast<SwitchInst>(&I)) {
    // The case values are not operands: only the condition and the
    // successors are.
    B.num(SI->getNumCases());
    for (const auto &Case : SI->cases())
      B.apint(Case.getCaseValue()->getValue());
  } else if (const auto *CB = dyn_cast<CallBase>(&I)) {
    B.num(CB->getCallingConv());
    B.digest(typeDigest(CB->getFunctionType()));
    B.digest(attributeListDigest(CB->getAttributes()));
    B.num(CB->getNumOperandBundles());
    for (unsigned J = 0, E = CB->getNumOperandBundles(); J != E; ++J) {
      OperandBundleUse Bundle = CB->getOperandBundleAt(J);
      B.str(Bundle.getTagName());
      B.num(Bundle.Inputs.size());
    }
    if (const auto *Call = dyn_cast<CallInst>(CB))
      B.num(Call->getTailCallKind());
  } else if (const auto *IVI = dyn_cast<InsertValueInst>(&I)) {
    for (unsigned Index : IVI->getIndices())
      B.num(Index);
  } else if (const auto *EVI = dyn_cast<ExtractValueInst>(&I)) {
    for (unsigned Index : EVI->getIndices())
      B.num(Index);
  } else if (const auto *FI = dyn_cast<FenceInst>(&I)) {
    B.num(static_cast<unsigned>(FI->getOrdering()));
    B.num(FI->getSyncScopeID());
  } else if (const auto *CXI = dyn_cast<AtomicCmpXchgInst>(&I)) {
    B.num(CXI->isVolatile());
    B.num(encodeAlign(CXI->getAlign()));
    B.num(CXI->isWeak());
    B.num(static_cast<unsigned>(CXI->getSuccessOrdering()));
    B.num(static_cast<unsigned>(CXI->getFailureOrdering()));
    B.num(CXI->getSyncScopeID());
  } else if (const auto *RMWI = dyn_cast<AtomicRMWInst>(&I)) {
    B.num(RMWI->getOperation());
    B.num(RMWI->isElementwise());
    B.num(RMWI->isVolatile());
    B.num(encodeAlign(RMWI->getAlign()));
    B.num(static_cast<unsigned>(RMWI->getOrdering()));
    B.num(RMWI->getSyncScopeID());
  } else if (const auto *SVI = dyn_cast<ShuffleVectorInst>(&I)) {
    for (int Element : SVI->getShuffleMask())
      B.num(Element);
  } else if (const auto *GEP = dyn_cast<GetElementPtrInst>(&I)) {
    B.digest(typeDigest(GEP->getSourceElementType()));
  } else if (const auto *PN = dyn_cast<PHINode>(&I)) {
    for (const BasicBlock *BB : PN->blocks())
      addOperand(B, BB, S);
  } else if (const auto *LP = dyn_cast<LandingPadInst>(&I)) {
    B.num(LP->isCleanup());
  }
  B.tag(';');
}

/// Whether \p I calls a function that -function-digest-line-callee names.
bool ModuleDigester::takesLineArguments(const Instruction &I) {
  const auto *CB = dyn_cast<CallBase>(&I);
  if (!CB)
    return false;
  const auto *Callee =
      dyn_cast<Function>(CB->getCalledOperand()->stripPointerCasts());
  if (!Callee)
    return false;
  auto [It, New] = LineCallees.try_emplace(Callee, false);
  if (New)
    It->second = llvm::any_of(DigestLineCallees, [&](const std::string &Part) {
      return Callee->getName().contains(Part);
    });
  return It->second;
}

void ModuleDigester::addBody(Builder &B, const Function &F, Sink &S, Node &N) {
  Locals.clear();
  unsigned Next = 0;
  for (const Argument &A : F.args())
    Locals[&A] = Next++;
  for (const BasicBlock &BB : F) {
    Locals[&BB] = Next++;
    for (const Instruction &I : BB)
      Locals[&I] = Next++;
  }

  SmallVector<std::pair<unsigned, MDNode *>, 4> Attachments;
  B.num(F.arg_size());
  B.num(F.size());
  for (const BasicBlock &BB : F) {
    B.tag('B');
    for (const Instruction &I : BB) {
      ++N.NumInstructions;
      B.tag('i');
      B.num(I.getOpcode());
      B.digest(typeDigest(I.getType()));
      B.num(I.getRawSubclassOptionalData());
      addSpecialState(B, I, S);
      B.num(I.getNumOperands());
      bool MaskIntegers = MaskLineArguments && takesLineArguments(I);
      for (const Use &Op : I.operands()) {
        if (MaskIntegers && isa<ConstantInt>(Op.get()))
          B.tag('#');
        else
          addOperand(B, Op.get(), S);
      }
      if (I.hasMetadataOtherThanDebugLoc()) {
        Attachments.clear();
        I.getAllMetadataOtherThanDebugLoc(Attachments);
        addAttachments(B, Attachments, S);
      }
    }
  }
}

void ModuleDigester::hashFunction(const Function &F, Node &N) {
  Builder B;
  Sink S;
  B.tag('F');
  addGlobalCommon(B, F, S);
  B.num(F.getCallingConv());
  B.digest(attributeListDigest(F.getAttributes()));
  B.str(F.hasGC() ? StringRef(F.getGC()) : StringRef());
  B.str(F.getSection());
  B.num(encodeAlign(F.getAlign()));
  B.num(F.hasPersonalityFn());
  if (F.hasPersonalityFn())
    addConstant(B, F.getPersonalityFn(), S);
  B.num(F.hasPrefixData());
  if (F.hasPrefixData())
    addConstant(B, F.getPrefixData(), S);
  B.num(F.hasPrologueData());
  if (F.hasPrologueData())
    addConstant(B, F.getPrologueData(), S);
  SmallVector<std::pair<unsigned, MDNode *>, 4> Attachments;
  F.getAllMetadata(Attachments);
  addAttachments(B, Attachments, S);
  B.num(F.isDeclaration());
  // The code generator does not look into another function.
  N.Shallow = B.final();
  if (!F.isDeclaration())
    addBody(B, F, S, N);
  N.Local = B.final();
  N.Refs = std::move(S.Refs);
  N.ModuleSpecific = S.ModuleSpecific;
}

void ModuleDigester::hashVariable(const GlobalVariable &GV, Node &N) {
  Builder B;
  Sink S;
  B.tag('V');
  addGlobalCommon(B, GV, S);
  B.num(GV.isConstant());
  B.num(GV.isExternallyInitialized());
  B.num(encodeAlign(GV.getAlign()));
  B.str(GV.getSection());
  if (GV.hasAttributes())
    addAttributeSet(B, GV.getAttributes());
  SmallVector<std::pair<unsigned, MDNode *>, 2> Attachments;
  GV.getAllMetadata(Attachments);
  addAttachments(B, Attachments, S);
  B.num(GV.hasInitializer());
  // The code generator can read the initializer of a constant, to copy from
  // it for example, and no other.
  bool Readable = GV.isConstant() && GV.hasInitializer();
  if (!Readable)
    N.Shallow = B.final();
  if (GV.hasInitializer())
    addConstant(B, GV.getInitializer(), S);
  N.Local = B.final();
  if (Readable)
    N.Shallow = N.Local;
  N.Refs = std::move(S.Refs);
  N.ModuleSpecific = S.ModuleSpecific;
}

/// An alias or an ifunc.
void ModuleDigester::hashIndirect(const GlobalValue &GV, const Constant *Target,
                                  Node &N) {
  Builder B;
  Sink S;
  B.tag(isa<GlobalAlias>(GV) ? 'a' : 'f');
  addGlobalCommon(B, GV, S);
  B.num(Target != nullptr);
  if (Target)
    addConstant(B, Target, S);
  N.Local = B.final();
  N.Shallow = N.Local;
  N.Refs = std::move(S.Refs);
  N.ModuleSpecific = S.ModuleSpecific;
}

FunctionDigest ModuleDigester::environmentDigest(StringRef Environment) {
  Builder B;
  B.tag('E');
  B.str(Environment);
  B.str(M.getTargetTriple().str());
  B.str(M.getDataLayoutStr());
  B.num(M.getModuleInlineAsm().size());
  for (const Module::GlobalAsmFragment &Fragment : M.getModuleInlineAsm())
    B.str(Fragment.Asm);
  // The module flags, whatever their order.
  SmallVector<FunctionDigest, 16> Flags;
  if (const NamedMDNode *NMD = M.getModuleFlagsMetadata()) {
    for (const MDNode *Flag : NMD->operands()) {
      Builder FlagBuilder;
      Sink S;
      addMetadata(FlagBuilder, Flag, S);
      Flags.push_back(FlagBuilder.final());
    }
  }
  llvm::sort(Flags);
  B.num(Flags.size());
  for (const FunctionDigest &Flag : Flags)
    B.digest(Flag);
  return B.final();
}

void ModuleDigester::buildEdges() {
  Edges.assign(Nodes.size(), {});
  for (unsigned I = 0, E = Nodes.size(); I != E; ++I) {
    for (const GlobalValue *Ref : Nodes[I].Refs) {
      auto It = NodeIndex.find(Ref);
      if (It == NodeIndex.end())
        continue;
      unsigned Target = It->second;
      Edges[I].push_back(Target);
      // The optimizer sees every use of a local symbol, so what it does with
      // one depends on all of its users.
      if (Ref->hasLocalLinkage())
        Edges[Target].push_back(I);
    }
  }
  for (SmallVector<unsigned, 4> &List : Edges) {
    llvm::sort(List);
    List.erase(llvm::unique(List), List.end());
  }
}

/// The digests of the functions that the optimizer is done with. Each covers
/// the function and what the code generator can see of the globals that it
/// refers to. Those are named in the function's own digest; a private
/// constant without an address of its own is there by content.
void ModuleDigester::addCodeGenEntries(ModuleFunctionDigests &Result) {
  SmallVector<FunctionDigest, 16> Parts;
  for (const Node &N : Nodes) {
    const auto *F = dyn_cast<Function>(N.GV);
    if (!F || F->isDeclaration() || F->hasAvailableExternallyLinkage())
      continue;
    FunctionDigestEntry Entry;
    Entry.F = F;
    Entry.Local = N.Local;
    Entry.NumInstructions = N.NumInstructions;
    Entry.SccSize = 1;
    Entry.ReachesLocal = F->hasLocalLinkage();
    Entry.ModuleSpecific = N.ModuleSpecific;
    Parts.clear();
    for (const GlobalValue *Ref : N.Refs) {
      auto It = NodeIndex.find(Ref);
      if (It == NodeIndex.end()) {
        Entry.ModuleSpecific = true;
        continue;
      }
      Parts.push_back(Nodes[It->second].Shallow);
      Entry.ReachesLocal |= Ref->hasLocalLinkage();
    }
    llvm::sort(Parts);
    Parts.erase(llvm::unique(Parts), Parts.end());
    Builder B;
    B.tag('G');
    B.digest(Result.Environment);
    B.str(Entry.ModuleSpecific ? StringRef(M.getModuleIdentifier())
                               : StringRef());
    B.digest(N.Local);
    B.num(Parts.size());
    for (const FunctionDigest &Part : Parts)
      B.digest(Part);
    Entry.Digest = B.final();
    Result.Functions.push_back(Entry);
  }
}

ModuleFunctionDigests ModuleDigester::run(StringRef Environment,
                                          FunctionDigestKind Kind) {
  auto Start = std::chrono::steady_clock::now();
  ModuleFunctionDigests Result;
  Result.Environment = environmentDigest(Environment);

  auto AddNode = [&](const GlobalValue &GV) {
    NodeIndex[&GV] = Nodes.size();
    Nodes.emplace_back();
    Nodes.back().GV = &GV;
  };
  for (const Function &F : M)
    AddNode(F);
  for (const GlobalVariable &GV : M.globals())
    AddNode(GV);
  for (const GlobalAlias &GA : M.aliases())
    AddNode(GA);
  for (const GlobalIFunc &GI : M.ifuncs())
    AddNode(GI);

  for (Node &N : Nodes) {
    if (const auto *F = dyn_cast<Function>(N.GV))
      hashFunction(*F, N);
    else if (const auto *GV = dyn_cast<GlobalVariable>(N.GV))
      hashVariable(*GV, N);
    else if (const auto *GA = dyn_cast<GlobalAlias>(N.GV))
      hashIndirect(*GA, GA->getAliasee(), N);
    else
      hashIndirect(*N.GV, cast<GlobalIFunc>(N.GV)->getResolver(), N);
    Result.NumInstructions += N.NumInstructions;
  }
  Result.NumGlobals = Nodes.size();
  if (Kind == FunctionDigestKind::BeforeCodeGen) {
    addCodeGenEntries(Result);
    Result.Nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
                             std::chrono::steady_clock::now() - Start)
                             .count();
    return Result;
  }
  buildEdges();

  // Tarjan's algorithm. A component is numbered after every component that
  // it reaches.
  const unsigned None = ~0u;
  unsigned NumNodes = Nodes.size();
  std::vector<unsigned> Index(NumNodes, None), Low(NumNodes), Scc(NumNodes);
  std::vector<bool> OnStack(NumNodes);
  std::vector<unsigned> Stack;
  std::vector<std::pair<unsigned, unsigned>> Work;
  std::vector<std::vector<unsigned>> Members;
  unsigned NextIndex = 0;
  auto Visit = [&](unsigned V) {
    Index[V] = Low[V] = NextIndex++;
    Stack.push_back(V);
    OnStack[V] = true;
    Work.emplace_back(V, 0);
  };
  for (unsigned Root = 0; Root != NumNodes; ++Root) {
    if (Index[Root] != None)
      continue;
    Visit(Root);
    while (!Work.empty()) {
      unsigned V = Work.back().first;
      unsigned Edge = Work.back().second;
      if (Edge < Edges[V].size()) {
        ++Work.back().second;
        unsigned W = Edges[V][Edge];
        if (Index[W] == None)
          Visit(W);
        else if (OnStack[W])
          Low[V] = std::min(Low[V], Index[W]);
        continue;
      }
      if (Low[V] == Index[V]) {
        Members.emplace_back();
        unsigned W;
        do {
          W = Stack.back();
          Stack.pop_back();
          OnStack[W] = false;
          Scc[W] = Members.size() - 1;
          Members.back().push_back(W);
        } while (W != V);
      }
      Work.pop_back();
      if (!Work.empty()) {
        unsigned Parent = Work.back().first;
        Low[Parent] = std::min(Low[Parent], Low[V]);
      }
    }
  }

  struct Component {
    FunctionDigest Digest{};
    bool ReachesLocal = false;
    bool ModuleSpecific = false;
  };
  std::vector<Component> Components(Members.size());
  SmallVector<FunctionDigest, 16> Parts;
  SmallVector<unsigned, 16> Successors;
  for (unsigned C = 0, E = Members.size(); C != E; ++C) {
    Component &Comp = Components[C];
    Builder B;
    B.tag('S');
    Parts.clear();
    Successors.clear();
    for (unsigned V : Members[C]) {
      Parts.push_back(Nodes[V].Local);
      Comp.ReachesLocal |= Nodes[V].GV->hasLocalLinkage();
      Comp.ModuleSpecific |= Nodes[V].ModuleSpecific;
      for (unsigned W : Edges[V])
        if (Scc[W] != C)
          Successors.push_back(Scc[W]);
    }
    llvm::sort(Parts);
    B.num(Parts.size());
    for (const FunctionDigest &Part : Parts)
      B.digest(Part);
    llvm::sort(Successors);
    Successors.erase(llvm::unique(Successors), Successors.end());
    Parts.clear();
    for (unsigned Successor : Successors) {
      Parts.push_back(Components[Successor].Digest);
      Comp.ReachesLocal |= Components[Successor].ReachesLocal;
      Comp.ModuleSpecific |= Components[Successor].ModuleSpecific;
    }
    llvm::sort(Parts);
    B.num(Parts.size());
    for (const FunctionDigest &Part : Parts)
      B.digest(Part);
    Comp.Digest = B.final();
  }

  for (unsigned V = 0; V != NumNodes; ++V) {
    const auto *F = dyn_cast<Function>(Nodes[V].GV);
    if (!F || F->isDeclaration() || F->hasAvailableExternallyLinkage())
      continue;
    const Component &Comp = Components[Scc[V]];
    FunctionDigestEntry Entry;
    Entry.F = F;
    Entry.Local = Nodes[V].Local;
    Entry.NumInstructions = Nodes[V].NumInstructions;
    Entry.SccSize = Members[Scc[V]].size();
    Entry.ReachesLocal = Comp.ReachesLocal;
    Entry.ModuleSpecific = Comp.ModuleSpecific;
    Builder B;
    B.tag('D');
    B.digest(Result.Environment);
    // Content without an identity that another module could share is bound to
    // this module.
    B.str(Comp.ModuleSpecific ? StringRef(M.getModuleIdentifier())
                              : StringRef());
    B.digest(Nodes[V].Local);
    B.digest(Comp.Digest);
    Entry.Digest = B.final();
    Result.Functions.push_back(Entry);
  }

  Result.Nanoseconds = std::chrono::duration_cast<std::chrono::nanoseconds>(
                           std::chrono::steady_clock::now() - Start)
                           .count();
  return Result;
}

/// Write every global that the digest of \p F covers, with its local digest.
void ModuleDigester::explain(raw_ostream &OS, const Function &F) {
  auto It = NodeIndex.find(&F);
  if (It == NodeIndex.end())
    return;
  std::vector<bool> Seen(Nodes.size());
  std::vector<unsigned> Work = {It->second};
  Seen[It->second] = true;
  std::vector<std::pair<std::string, unsigned>> Reached;
  while (!Work.empty()) {
    unsigned V = Work.back();
    Work.pop_back();
    Reached.emplace_back(Nodes[V].GV->getName().str(), V);
    for (unsigned W : Edges[V]) {
      if (Seen[W])
        continue;
      Seen[W] = true;
      Work.push_back(W);
    }
  }
  llvm::sort(Reached);
  for (const auto &[Name, V] : Reached)
    OS << "X\t" << toHex(Nodes[V].Local, /*LowerCase=*/true) << '\t'
       << (Nodes[V].GV->hasLocalLinkage() ? 'L' : '-')
       << (Nodes[V].GV->isDeclaration() ? 'd' : '-') << '\t' << Name << '\n';
}

/// Write the definitions that each global refers to: what the optimizer can
/// look into from it. A node is a global of the module, numbered in module
/// order. "F" lines name the functions that have a digest; "E" lines give
/// the definitions that a node refers to.
void ModuleDigester::writeRefs(raw_ostream &OS) {
  OS << "function-refs\t1\n";
  SmallVector<unsigned, 16> Targets;
  for (unsigned I = 0, E = Nodes.size(); I != E; ++I) {
    const Node &N = Nodes[I];
    if (const auto *F = dyn_cast<Function>(N.GV);
        F && !F->isDeclaration() && !F->hasAvailableExternallyLinkage())
      OS << "F\t" << I << '\t' << F->getName() << '\n';
    Targets.clear();
    for (const GlobalValue *Ref : N.Refs) {
      auto It = NodeIndex.find(Ref);
      if (It != NodeIndex.end() && It->second != I && !Ref->isDeclaration())
        Targets.push_back(It->second);
    }
    if (Targets.empty())
      continue;
    llvm::sort(Targets);
    Targets.erase(llvm::unique(Targets), Targets.end());
    OS << "E\t" << I << '\t';
    for (unsigned J = 0, End = Targets.size(); J != End; ++J)
      OS << (J ? " " : "") << Targets[J];
    OS << '\n';
  }
}

StringRef linkageName(GlobalValue::LinkageTypes Linkage) {
  switch (Linkage) {
  case GlobalValue::ExternalLinkage:
    return "external";
  case GlobalValue::AvailableExternallyLinkage:
    return "available_externally";
  case GlobalValue::LinkOnceAnyLinkage:
    return "linkonce";
  case GlobalValue::LinkOnceODRLinkage:
    return "linkonce_odr";
  case GlobalValue::WeakAnyLinkage:
    return "weak";
  case GlobalValue::WeakODRLinkage:
    return "weak_odr";
  case GlobalValue::AppendingLinkage:
    return "appending";
  case GlobalValue::InternalLinkage:
    return "internal";
  case GlobalValue::PrivateLinkage:
    return "private";
  case GlobalValue::ExternalWeakLinkage:
    return "extern_weak";
  case GlobalValue::CommonLinkage:
    return "common";
  }
  return "unknown";
}

void writeEntries(raw_ostream &OS, const Module &M,
                  const ModuleFunctionDigests &Digests, FunctionDigestKind Kind,
                  const ModuleFunctionDigests *Masked = nullptr) {
  OS << "function-digest\t1\n";
  OS << "kind\t"
     << (Kind == FunctionDigestKind::BeforeCodeGen ? "before-codegen"
                                                   : "before-optimization")
     << '\n';
  OS << "module\t" << M.getModuleIdentifier() << '\n';
  OS << "environment\t" << toHex(Digests.Environment, /*LowerCase=*/true)
     << '\n';
  OS << "globals\t" << Digests.NumGlobals << '\n';
  OS << "instructions\t" << Digests.NumInstructions << '\n';
  OS << "nanoseconds\t" << Digests.Nanoseconds << '\n';
  for (size_t I = 0, E = Digests.Functions.size(); I != E; ++I) {
    const FunctionDigestEntry &Entry = Digests.Functions[I];
    OS << "F\t" << toHex(Entry.Digest, /*LowerCase=*/true) << '\t'
       << toHex(Entry.Local, /*LowerCase=*/true) << '\t'
       << linkageName(Entry.F->getLinkage()) << '\t' << Entry.NumInstructions
       << '\t' << Entry.SccSize << '\t' << (Entry.ReachesLocal ? 'L' : '-')
       << (Entry.ModuleSpecific ? 'M' : '-') << '\t' << Entry.F->getName();
    // The digest without the line numbers of assertions, after the name.
    if (Masked)
      OS << '\t' << toHex(Masked->Functions[I].Digest, /*LowerCase=*/true);
    OS << '\n';
  }
}

} // namespace

ModuleFunctionDigests llvm::computeFunctionDigests(const Module &M,
                                                   StringRef Environment,
                                                   FunctionDigestKind Kind) {
  return ModuleDigester(M).run(Environment, Kind);
}

void llvm::writeFunctionDigests(raw_ostream &OS, const Module &M,
                                const ModuleFunctionDigests &Digests) {
  writeEntries(OS, M, Digests, FunctionDigestKind::BeforeOptimization);
}

StringRef llvm::getFunctionDigestOutputFile(FunctionDigestKind Kind) {
  return Kind == FunctionDigestKind::BeforeCodeGen
             ? StringRef(CodeGenDigestOutput)
             : StringRef(DigestOutput);
}

static void runAndWrite(raw_ostream &OS, const Module &M, StringRef Environment,
                        FunctionDigestKind Kind) {
  ModuleDigester Digester(M);
  ModuleFunctionDigests Digests = Digester.run(Environment, Kind);
  if (DigestLineCallees.empty()) {
    writeEntries(OS, M, Digests, Kind);
  } else {
    // The functions come in module order both times.
    ModuleFunctionDigests Masked =
        ModuleDigester(M, /*MaskLineArguments=*/true).run(Environment, Kind);
    writeEntries(OS, M, Digests, Kind, &Masked);
  }
  if (Kind == FunctionDigestKind::BeforeCodeGen)
    return;
  if (!DigestRefsOutput.empty()) {
    std::error_code EC;
    raw_fd_ostream RefsOS(DigestRefsOutput, EC);
    if (EC)
      errs() << "warning: cannot write " << DigestRefsOutput << ": "
             << EC.message() << '\n';
    else
      Digester.writeRefs(RefsOS);
  }
  if (!DigestExplain.empty())
    if (const Function *F = M.getFunction(DigestExplain))
      Digester.explain(OS, *F);
}

PreservedAnalyses FunctionDigestWriterPass::run(Module &M,
                                                ModuleAnalysisManager &) {
  StringRef Output = getFunctionDigestOutputFile(Kind);
  if (Output.empty())
    return PreservedAnalyses::all();
  TimeTraceScope TimeScope("FunctionDigest");
  std::error_code EC;
  raw_fd_ostream OS(Output, EC);
  if (EC) {
    errs() << "warning: cannot write " << Output << ": " << EC.message()
           << '\n';
    return PreservedAnalyses::all();
  }
  runAndWrite(OS, M, Environment, Kind);
  return PreservedAnalyses::all();
}

PreservedAnalyses FunctionDigestPrinterPass::run(Module &M,
                                                 ModuleAnalysisManager &) {
  runAndWrite(OS, M, DigestEnvironment, Kind);
  return PreservedAnalyses::all();
}
