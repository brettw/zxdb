// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <asm/ptrace.h>

#include "src/developer/debug/debug_agent/linux_arch.h"
#include "src/developer/debug/debug_agent/linux_utils.h"
#include "src/developer/debug/shared/logging/logging.h"
#include "src/lib/files/eintr_wrapper.h"

namespace debug_agent {
namespace {

std::optional<user_hwdebug_state> ReadBank(pid_t pid, int note) {
  user_hwdebug_state bank{};
  iovec io{&bank, sizeof(bank)};
  if (ptrace(PTRACE_GETREGSET, pid, note, &io) == -1)
    return std::nullopt;
  unsigned count = bank.dbg_info & 0xff;
  if (count > std::size(bank.dbg_regs) ||
      io.iov_len < offsetof(user_hwdebug_state, dbg_regs) + count * sizeof(bank.dbg_regs[0])) {
    errno = EIO;
    return std::nullopt;
  }
  return bank;
}

// SysInfo can arrive before there is an inferior. Linux exposes the slot counts
// through a stopped tracee and reports separate instruction and data banks.
std::optional<uint32_t> ProbeSlotCount(int note) {
  pid_t child = fork();
  if (child < 0)
    return std::nullopt;
  if (child == 0) {
    if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) == 0)
      raise(SIGSTOP);
    _exit(0);
  }

  int status;
  if (HANDLE_EINTR(waitpid(child, &status, 0)) != child || !WIFSTOPPED(status))
    return std::nullopt;

  auto bank = ReadBank(child, note);
  kill(child, SIGKILL);
  HANDLE_EINTR(waitpid(child, &status, 0));
  if (!bank)
    return std::nullopt;
  return bank->dbg_info & 0xff;
}

// SETREGSET takes a prefix of the bank. Stop at the last changed slot so
// writing a breakpoint doesn't allocate perf events for unused trailing slots.
debug::Status WriteBank(int pid, int note, const zx_thread_state_debug_regs_t& from,
                        const zx_thread_state_debug_regs_t& to) {
  user_hwdebug_state bank{};
  bool instruction = note == NT_ARM_HW_BREAK;
  unsigned count = instruction ? from.hw_bps_count : from.hw_wps_count;
  unsigned entries = 0;
  for (unsigned i = 0; i < count; ++i) {
    auto& slot = bank.dbg_regs[i];
    slot.addr = instruction ? to.hw_bps[i].dbgbvr : to.hw_wps[i].dbgwvr;
    slot.ctrl = instruction ? to.hw_bps[i].dbgbcr : to.hw_wps[i].dbgwcr;
    if (slot.addr != (instruction ? from.hw_bps[i].dbgbvr : from.hw_wps[i].dbgwvr) ||
        slot.ctrl != (instruction ? from.hw_bps[i].dbgbcr : from.hw_wps[i].dbgwcr))
      entries = i + 1;
  }
  if (entries) {
    iovec io{&bank, offsetof(user_hwdebug_state, dbg_regs) + entries * sizeof(bank.dbg_regs[0])};
    if (ptrace(PTRACE_SETREGSET, pid, note, &io) == -1)
      return debug::ErrnoStatus(errno);
  }
  return {};
}

}  // namespace

namespace linux {

std::optional<uint64_t> ReadInstructionPacMask(int tid) {
  user_pac_mask masks{};
  iovec io{&masks, sizeof(masks)};
  if (ptrace(PTRACE_GETREGSET, tid, NT_ARM_PAC_MASK, &io) == -1 || io.iov_len != sizeof(masks))
    return std::nullopt;
  return masks.insn_mask;
}

std::optional<zx_thread_state_debug_regs_t> ReadDebugRegisters(int pid) {
  auto bp = ReadBank(pid, NT_ARM_HW_BREAK);
  auto wp = ReadBank(pid, NT_ARM_HW_WATCH);
  if (!bp || !wp)
    return std::nullopt;
  zx_thread_state_debug_regs_t result{};
  result.hw_bps_count = bp->dbg_info & 0xff;
  result.hw_wps_count = wp->dbg_info & 0xff;
  for (unsigned i = 0; i < result.hw_bps_count; ++i) {
    result.hw_bps[i].dbgbvr = bp->dbg_regs[i].addr;
    result.hw_bps[i].dbgbcr = bp->dbg_regs[i].ctrl;
  }
  for (unsigned i = 0; i < result.hw_wps_count; ++i) {
    result.hw_wps[i].dbgwvr = wp->dbg_regs[i].addr;
    result.hw_wps[i].dbgwcr = wp->dbg_regs[i].ctrl;
  }
  return result;
}

debug::Status WriteDebugRegisters(int pid, const zx_thread_state_debug_regs_t& current,
                                  const zx_thread_state_debug_regs_t& updated) {
  for (int note : {NT_ARM_HW_BREAK, NT_ARM_HW_WATCH}) {
    if (auto status = WriteBank(pid, note, current, updated); status.has_error()) {
      // The kernel can apply part of a regset before rejecting the next slot.
      if (auto partial = ReadDebugRegisters(pid)) {
        for (int restore : {NT_ARM_HW_BREAK, NT_ARM_HW_WATCH}) {
          if (WriteBank(pid, restore, *partial, current).has_error())
            LOGS(Warn) << "Could not restore hardware debug registers for " << pid;
        }
      }
      return status;
    }
  }
  return {};
}

}  // namespace linux

namespace arch {

uint32_t GetHardwareBreakpointCount() {
  static HardwareSlotCount count;
  return count.Get([] { return ProbeSlotCount(NT_ARM_HW_BREAK); });
}

uint32_t GetHardwareWatchpointCount() {
  static HardwareSlotCount count;
  return count.Get([] { return ProbeSlotCount(NT_ARM_HW_WATCH); });
}

}  // namespace arch
}  // namespace debug_agent
