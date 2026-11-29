// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SYMBOL_LOAD_DIAGNOSTICS_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SYMBOL_LOAD_DIAGNOSTICS_H_

#include <mutex>
#include <utility>

#include "src/developer/debug/zxdb/symbols/module_symbol_status.h"

namespace zxdb {

// One collector for the main file and all its split DWARF workers. Only the bounded
// summary survives loading. Workers can also report files that fail to load entirely.
class SymbolLoadDiagnostics {
 public:
  static constexpr size_t kMaxMessages = 20;

  void Report(std::string message);

  // Call after the workers have joined.
  SymbolLoadProblems TakeProblems() { return std::move(problems_); }

 private:
  std::mutex mutex_;
  SymbolLoadProblems problems_;
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SYMBOL_LOAD_DIAGNOSTICS_H_
