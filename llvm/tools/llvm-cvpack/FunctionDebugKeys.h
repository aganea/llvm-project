//===- FunctionDebugKeys.h --------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// PROTOTYPE, for measurements. See FunctionDebugKeys.cpp.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_CVPACK_FUNCTIONDEBUGKEYS_H
#define LLVM_TOOLS_LLVM_CVPACK_FUNCTIONDEBUGKEYS_H

#include "llvm/ADT/StringRef.h"
#include "llvm/Support/Error.h"

namespace llvm {
class raw_ostream;

/// Write one line per code section of the object \p Path that has debug info
/// of its own: its section number, the size of that debug info, flags, and
/// ten keys of it.
Error writeFunctionDebugKeys(StringRef Path, raw_ostream &OS);

} // namespace llvm

#endif // LLVM_TOOLS_LLVM_CVPACK_FUNCTIONDEBUGKEYS_H
