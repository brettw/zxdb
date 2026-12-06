// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_DEBUG_AGENT_ARCH_LINUX_H_
#define SRC_DEVELOPER_DEBUG_DEBUG_AGENT_ARCH_LINUX_H_

#include <signal.h>
#include <zircon/syscalls/debug.h>

#include <mutex>
#include <optional>

#include "src/developer/debug/debug_agent/arch.h"
#include "src/developer/debug/shared/status.h"

// Older C libraries don't define this SIGTRAP code.
#ifndef TRAP_HWBKPT
#define TRAP_HWBKPT 4
#endif

namespace debug_agent {
namespace arch {

// Each arm64 hardware debug bank can be unavailable temporarily. A successful
// read of zero is a valid count and can be cached like any other success.
class HardwareSlotCount {
 public:
  uint32_t Get(auto probe) {
    std::lock_guard lock(mutex_);
    if (!count_)
      count_ = probe();
    return count_.value_or(0);
  }

 private:
  std::mutex mutex_;
  std::optional<uint32_t> count_;
};

// Native Linux register fields exposed through the debugger protocol.
bool SetGeneralRegister(PlatformGeneralRegisters& regs, debug::RegisterID id, uint64_t value);
void SaveDebugRegs(const zx_thread_state_debug_regs_t& regs,
                   std::vector<debug::RegisterValue>& out);
debug::Status SetDebugRegister(zx_thread_state_debug_regs_t& regs,
                               const debug::RegisterValue& value);

// Converts a siginfo_t.si_code value to an ExceptionType.
debug_ipc::ExceptionType DecodeExceptionType(int signal, int sig_code);

}  // namespace arch
}  // namespace debug_agent

#endif  // SRC_DEVELOPER_DEBUG_DEBUG_AGENT_ARCH_LINUX_H_
