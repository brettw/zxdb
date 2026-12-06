// Copyright 2020 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_DEBUG_AGENT_PROCESS_HANDLE_OBSERVER_H_
#define SRC_DEVELOPER_DEBUG_DEBUG_AGENT_PROCESS_HANDLE_OBSERVER_H_

#include <memory>
#include <optional>

#include "src/developer/debug/debug_agent/arch_types.h"
#include "src/developer/debug/shared/status.h"

namespace debug_agent {

class ExceptionHandle;

// Callback interface used by ProcessHandle to notify about events. This is like the native
// ZirconExceptionWatcher but adapted to use the abstract ExceptionHandle types.
class ProcessHandleObserver {
 public:
  virtual SoftwareBreakpointInstructions GetSoftwareBreakpointInstructions() const { return {}; }
  virtual debug::Status OnVfork(bool starting) = 0;
  // Linux retains the debugger process for a shared image when its representative
  // exits or execs. The process handle now reports the surviving group's PID.
  virtual void OnProcessLeaderChanged(uint64_t previous, std::optional<int64_t> exit_code) {}
  virtual void OnExec() = 0;
  virtual void OnProcessTerminated() = 0;
  virtual void OnThreadStarting(std::unique_ptr<ExceptionHandle> exception) = 0;
  virtual void OnThreadExiting(std::unique_ptr<ExceptionHandle> exception) = 0;
  virtual void OnException(std::unique_ptr<ExceptionHandle> exception) = 0;

  // Linux only (Fuchsia process launches are detected on jobs). This is called on the process
  // executing the fork and is passed the newly forked process.
  virtual void OnProcessStarting(std::unique_ptr<ProcessHandle> new_process_handle) = 0;
};

}  // namespace debug_agent

#endif  // SRC_DEVELOPER_DEBUG_DEBUG_AGENT_PROCESS_HANDLE_OBSERVER_H_
