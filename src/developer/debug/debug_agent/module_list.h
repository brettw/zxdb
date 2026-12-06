// Copyright 2020 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_DEBUG_AGENT_MODULE_LIST_H_
#define SRC_DEVELOPER_DEBUG_DEBUG_AGENT_MODULE_LIST_H_

#include <vector>

#include "src/developer/debug/ipc/records.h"

namespace debug_agent {

class ProcessHandle;

// Maintains a sorted list of modules loaded in a process.
class ModuleList {
 public:
  using ModuleVector = std::vector<debug_ipc::Module>;

  // Returns true when a successful refresh changes the list. On error, keeps the last snapshot.
  bool Update(const ProcessHandle& process);

  // This vector will always be sorted by load address.
  const ModuleVector& modules() const { return modules_; }

 private:
  ModuleVector modules_;
};

}  // namespace debug_agent

#endif  // SRC_DEVELOPER_DEBUG_DEBUG_AGENT_MODULE_LIST_H_
