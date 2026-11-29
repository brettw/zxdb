// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/symbol_load_diagnostics.h"

#include <algorithm>

#include "src/developer/debug/shared/logging/logging.h"

namespace zxdb {

void SymbolLoadDiagnostics::Report(std::string message) {
  std::lock_guard lock(mutex_);
  if (std::ranges::find(problems_.messages, message) != problems_.messages.end())
    return;
  if (problems_.messages.size() == kMaxMessages) {
    ++problems_.omitted;
  } else {
    problems_.messages.push_back(message);
  }
  DEBUG_LOG(ModuleSymbols) << message;
}

}  // namespace zxdb
