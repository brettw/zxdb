// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_arch.h"

#include "src/lib/fxl/strings/string_printf.h"

namespace debug_agent::arch {

namespace {
// Use the same register IDs and native field widths for reads and writes.
void VisitGeneralRegisters(auto& regs, auto visit) {
  using ID = debug::RegisterID;
#if defined(__aarch64__)
  for (unsigned i = 0; i < std::size(regs.regs); ++i)
    visit(static_cast<ID>(std::to_underlying(ID::kARMv8_x0) + i), regs.regs[i]);
  visit(ID::kARMv8_sp, regs.sp);
  visit(ID::kARMv8_pc, regs.pc);
  visit(ID::kARMv8_cpsr, regs.pstate);
  visit(ID::kARMv8_tpidr, regs.tpidr);
#else
  visit(ID::kX64_rax, regs.rax);
  visit(ID::kX64_rbx, regs.rbx);
  visit(ID::kX64_rcx, regs.rcx);
  visit(ID::kX64_rdx, regs.rdx);
  visit(ID::kX64_rsi, regs.rsi);
  visit(ID::kX64_rdi, regs.rdi);
  visit(ID::kX64_rbp, regs.rbp);
  visit(ID::kX64_rsp, regs.rsp);
  visit(ID::kX64_r8, regs.r8);
  visit(ID::kX64_r9, regs.r9);
  visit(ID::kX64_r10, regs.r10);
  visit(ID::kX64_r11, regs.r11);
  visit(ID::kX64_r12, regs.r12);
  visit(ID::kX64_r13, regs.r13);
  visit(ID::kX64_r14, regs.r14);
  visit(ID::kX64_r15, regs.r15);
  visit(ID::kX64_rip, regs.rip);
  visit(ID::kX64_rflags, regs.eflags);
  visit(ID::kX64_fsbase, regs.fs_base);
  visit(ID::kX64_gsbase, regs.gs_base);
#endif
}

void VisitDebugRegisters(auto& regs, auto visit) {
  using ID = debug::RegisterID;
#if defined(__aarch64__)
  auto id_at = [](ID base, unsigned i) { return static_cast<ID>(std::to_underlying(base) + i); };
  for (unsigned i = 0; i < regs.hw_bps_count; ++i) {
    visit(id_at(ID::kARMv8_dbgbvr0_el1, i), regs.hw_bps[i].dbgbvr);
    visit(id_at(ID::kARMv8_dbgbcr0_el1, i), regs.hw_bps[i].dbgbcr);
  }
  for (unsigned i = 0; i < regs.hw_wps_count; ++i) {
    visit(id_at(ID::kARMv8_dbgwvr0_el1, i), regs.hw_wps[i].dbgwvr);
    visit(id_at(ID::kARMv8_dbgwcr0_el1, i), regs.hw_wps[i].dbgwcr);
  }
#else
  for (unsigned i = 0; i < 4; ++i)
    visit(static_cast<ID>(std::to_underlying(ID::kX64_dr0) + i), regs.dr[i]);
  visit(ID::kX64_dr6, regs.dr6);
  visit(ID::kX64_dr7, regs.dr7);
#endif
}

}  // namespace

void SaveGeneralRegs(const PlatformGeneralRegisters& regs, std::vector<debug::RegisterValue>& out) {
  VisitGeneralRegisters(
      regs, [&](auto id, auto field) { out.emplace_back(id, static_cast<uint64_t>(field)); });
}

bool SetGeneralRegister(PlatformGeneralRegisters& regs, debug::RegisterID id, uint64_t value) {
  bool found = false;
  VisitGeneralRegisters(regs, [&](auto candidate, auto& field) {
    if (candidate == id) {
      field = value;
      found = true;
    }
  });
  return found;
}

void SaveDebugRegs(const zx_thread_state_debug_regs_t& regs,
                   std::vector<debug::RegisterValue>& out) {
  VisitDebugRegisters(regs, [&](auto id, auto field) { out.emplace_back(id, field); });
}

debug::Status SetDebugRegister(zx_thread_state_debug_regs_t& regs,
                               const debug::RegisterValue& value) {
  const char* name = debug::RegisterIDToString(value.id);
  debug::Status result(fxl::StringPrintf("Linux can't write the %s register.", name));
  VisitDebugRegisters(regs, [&](auto id, auto& field) {
    if (id != value.id)
      return;
    if (WriteRegisterValue(value, &field) == ZX_OK)
      result = {};
    else
      result = debug::Status(fxl::StringPrintf("The %s register needs %s value.", name,
                                               sizeof(field) == 8 ? "an 8-byte" : "a 4-byte"));
  });
  return result;
}

debug_ipc::ExceptionType DecodeExceptionType(int signal, int sig_code) {
  // kill(), raise(), and queued signals carry sender information instead of a fault code.
  if (sig_code <= 0)
    return debug_ipc::ExceptionType::kGeneral;
  switch (signal) {
    case SIGTRAP:
      switch (sig_code) {
#if defined(__aarch64__)
        case TRAP_BRKPT:
          return debug_ipc::ExceptionType::kSoftwareBreakpoint;
        case TRAP_TRACE:
          return debug_ipc::ExceptionType::kSingleStep;
#else
        case SI_KERNEL:
          return debug_ipc::ExceptionType::kSoftwareBreakpoint;
        case TRAP_TRACE:
          return debug_ipc::ExceptionType::kSingleStep;
        case TRAP_BRKPT:
          // Single-stepping a syscall.
          // TODO(brettw) do we need something different here?
          return debug_ipc::ExceptionType::kSingleStep;
#endif
        case TRAP_HWBKPT:
          return debug_ipc::ExceptionType::kHardwareBreakpoint;
      }
      return debug_ipc::ExceptionType::kGeneral;
    case SIGSEGV:
      switch (sig_code) {
        case SEGV_MAPERR:
        case SEGV_ACCERR:
#ifdef SEGV_PKUERR
        case SEGV_PKUERR:
#endif
          return debug_ipc::ExceptionType::kPageFault;
        default:
          return debug_ipc::ExceptionType::kGeneral;
      }
    case SIGILL:
      return debug_ipc::ExceptionType::kUndefinedInstruction;
    case SIGBUS:
      return sig_code == BUS_ADRALN ? debug_ipc::ExceptionType::kUnalignedAccess
                                    : debug_ipc::ExceptionType::kGeneral;
    default:
      return debug_ipc::ExceptionType::kGeneral;
  }
}

}  // namespace debug_agent::arch
