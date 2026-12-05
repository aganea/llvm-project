//===- FunctionDigest.h - Content digests of functions ----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// PROTOTYPE. A digest of everything in a module that can change the code
// generated for a function, computed before the optimizer runs. Two functions
// with the same digest, compiled by the same compiler with the same options,
// are expected to get the same machine code, whatever else their modules
// hold. A build could then take the code of a function from a store instead
// of generating it again.
//
// The digest of a function covers:
//  - the function itself: its name, type, linkage, attributes, instructions
//    and their non-debug metadata;
//  - every global it references, transitively, with the body or initializer
//    of those that have one, since the optimizer may look through them;
//  - every user of the local-linkage symbols among those, transitively, since
//    the optimizer assumes that it sees all the uses of a local symbol;
//  - the target, the module flags and an environment string from the caller,
//    which stands for the compiler and its options.
//
// Debug info is not covered: this is the digest of the code only.
//
// A second kind of digest is computed after the optimizer, of what the code
// generator gets. It covers the function as the optimizer left it, and of
// each global that it references only what the code generator can see from
// the function: its declaration, and its initializer when it is a constant.
// It does not cover the body of a function that it calls. It can only save
// the time of the code generator, but it is the same for more functions.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_UTILS_FUNCTIONDIGEST_H
#define LLVM_TRANSFORMS_UTILS_FUNCTIONDIGEST_H

#include "llvm/ADT/StringRef.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Support/Compiler.h"
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace llvm {

class Function;
class Module;
class raw_ostream;

using FunctionDigest = std::array<uint8_t, 16>;

enum class FunctionDigestKind {
  /// Of what the optimizer gets.
  BeforeOptimization,
  /// Of what the code generator gets.
  BeforeCodeGen,
};

struct FunctionDigestEntry {
  const Function *F = nullptr;
  /// The digest described above.
  FunctionDigest Digest{};
  /// The digest of the function alone: what it is, without what it refers to.
  FunctionDigest Local{};
  unsigned NumInstructions = 0;
  /// The number of globals that depend on each other with the function.
  /// Always 1 before code generation.
  unsigned SccSize = 0;
  /// The digest covers a local-linkage symbol, and therefore its users.
  bool ReachesLocal = false;
  /// The function, or something its digest covers, has no stable identity
  /// across modules. Its digest is then specific to this module.
  bool ModuleSpecific = false;
};

struct ModuleFunctionDigests {
  /// One entry per function definition that the module emits, in module
  /// order.
  std::vector<FunctionDigestEntry> Functions;
  FunctionDigest Environment{};
  uint64_t NumGlobals = 0;
  uint64_t NumInstructions = 0;
  /// The time spent computing the digests.
  uint64_t Nanoseconds = 0;
};

/// Compute the digest of every function that \p M defines.
LLVM_ABI ModuleFunctionDigests computeFunctionDigests(
    const Module &M, StringRef Environment,
    FunctionDigestKind Kind = FunctionDigestKind::BeforeOptimization);

/// Write the digests of \p M as text: a few header lines, then one line per
/// function.
LLVM_ABI void writeFunctionDigests(raw_ostream &OS, const Module &M,
                                   const ModuleFunctionDigests &Digests);

/// The file named by -function-digest-out, or by
/// -function-digest-codegen-out, or an empty string.
LLVM_ABI StringRef getFunctionDigestOutputFile(
    FunctionDigestKind Kind = FunctionDigestKind::BeforeOptimization);

/// Writes the digests of the module to the file that
/// getFunctionDigestOutputFile names. Does not change the module.
class FunctionDigestWriterPass
    : public RequiredPassInfoMixin<FunctionDigestWriterPass> {
  std::string Environment;
  FunctionDigestKind Kind;

public:
  explicit FunctionDigestWriterPass(
      std::string Environment,
      FunctionDigestKind Kind = FunctionDigestKind::BeforeOptimization)
      : Environment(std::move(Environment)), Kind(Kind) {}
  LLVM_ABI PreservedAnalyses run(Module &M, ModuleAnalysisManager &MAM);
};

/// Prints the digests of the module, for tests.
class FunctionDigestPrinterPass
    : public RequiredPassInfoMixin<FunctionDigestPrinterPass> {
  raw_ostream &OS;
  FunctionDigestKind Kind;

public:
  explicit FunctionDigestPrinterPass(
      raw_ostream &OS,
      FunctionDigestKind Kind = FunctionDigestKind::BeforeOptimization)
      : OS(OS), Kind(Kind) {}
  LLVM_ABI PreservedAnalyses run(Module &M, ModuleAnalysisManager &MAM);
};

} // namespace llvm

#endif // LLVM_TRANSFORMS_UTILS_FUNCTIONDIGEST_H
