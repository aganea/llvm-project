//===- Filesystem.h ---------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLD_FILESYSTEM_H
#define LLD_FILESYSTEM_H

#include "lld/Common/LLVM.h"
#include "llvm/Support/raw_ostream.h"
#include <memory>
#include <system_error>
#include <thread>

namespace lld {
void unlinkAsync(StringRef path);

/// Removes a file with unlinkAsync() on another thread. On Windows, endpoint
/// security programs may hash a recently written executable before they let it
/// be renamed or deleted, which can take seconds: removing the old output
/// early lets that overlap the link.
class BackgroundUnlink {
public:
  ~BackgroundUnlink() { wait(); }
  /// Starts removing \p path, or removes it if the link is single-threaded.
  void start(StringRef path);
  /// Waits for the removal. Returns whether start() started one.
  bool wait();

private:
  std::thread thread;
  bool started = false;
};

std::error_code tryCreateFile(StringRef path);
std::unique_ptr<llvm::raw_fd_ostream> openFile(StringRef file);
std::unique_ptr<llvm::raw_fd_ostream> openLTOOutputFile(StringRef file);
} // namespace lld

#endif
