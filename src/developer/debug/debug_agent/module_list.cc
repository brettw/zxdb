// Copyright 2020 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/module_list.h"

#include <algorithm>

#include "src/developer/debug/debug_agent/process_handle.h"
#include "src/developer/debug/shared/logging/logging.h"

namespace debug_ipc {

// Comparison function for checking for changes in the list.
bool operator==(const Module& a, const Module& b) {
  return a.base == b.base && a.name == b.name && a.debug_address == b.debug_address &&
         a.build_id == b.build_id;
}

}  // namespace debug_ipc

namespace debug_agent {

bool ModuleList::Update(const ProcessHandle& process) {
  auto result = process.GetModules();
  if (result.has_error()) {
    LOGS(Warn) << "Could not refresh modules for process " << process.GetKoid() << ": "
               << result.err().message();
    return false;
  }
  auto next = result.take_value();
  std::sort(next.modules.begin(), next.modules.end(),
            [](auto& a, auto& b) { return a.base < b.base; });

  bool changed = snapshot_.modules != next.modules;
  snapshot_ = std::move(next);
  return changed;
}

uint64_t ModuleList::GetElfHeaderAddress(uint64_t load_bias) const {
  auto found = snapshot_.elf_headers.find(load_bias);
  return found == snapshot_.elf_headers.end() ? load_bias : found->second;
}

}  // namespace debug_agent
