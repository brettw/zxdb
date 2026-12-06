// Copyright 2020 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_DEBUG_AGENT_MODULE_LIST_H_
#define SRC_DEVELOPER_DEBUG_DEBUG_AGENT_MODULE_LIST_H_

#include <map>
#include <vector>

#include "src/developer/debug/ipc/records.h"

namespace debug_agent {

class ProcessHandle;

struct ProcessModules {
  std::vector<debug_ipc::Module> modules;
  // Indexed by load bias. Only needed when the ELF header is mapped at a different address.
  std::map<uint64_t, uint64_t> elf_headers;

  uint64_t GetElfHeaderAddress(uint64_t load_bias) const;
};

// Maintains a sorted list of modules loaded in a process.
class ModuleList {
 public:
  using ModuleVector = std::vector<debug_ipc::Module>;

  // Returns true when a successful refresh changes the list. On error, keeps the last snapshot.
  bool Update(const ProcessHandle& process);

  // This vector will always be sorted by load address.
  const ModuleVector& modules() const { return snapshot_.modules; }

  uint64_t GetElfHeaderAddress(uint64_t load_bias) const {
    return snapshot_.GetElfHeaderAddress(load_bias);
  }

 private:
  ProcessModules snapshot_;
};

}  // namespace debug_agent

#endif  // SRC_DEVELOPER_DEBUG_DEBUG_AGENT_MODULE_LIST_H_
