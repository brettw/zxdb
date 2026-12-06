// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_task.h"

#include <fcntl.h>
#include <lib/syslog/cpp/macros.h>
#include <sched.h>
#include <signal.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <zircon/errors.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <thread>

#include <linux/kcmp.h>
#include <linux/unistd.h>

#include "src/developer/debug/debug_agent/arch.h"
#include "src/developer/debug/debug_agent/linux_exception_handle.h"
#include "src/developer/debug/debug_agent/linux_suspend_handle.h"
#include "src/developer/debug/debug_agent/linux_task_observer.h"
#include "src/developer/debug/debug_agent/linux_utils.h"
#include "src/developer/debug/shared/logging/logging.h"
#include "src/developer/debug/shared/message_loop_linux.h"
#include "src/lib/fxl/strings/string_printf.h"

namespace debug_agent {

namespace {

const long kPtraceOpts = PTRACE_O_TRACEEXIT | PTRACE_O_TRACECLONE | PTRACE_O_TRACEEXEC |
                         PTRACE_O_TRACEFORK | PTRACE_O_TRACEVFORK | PTRACE_O_TRACEVFORKDONE |
                         PTRACE_O_EXITKILL;

// Checks if the given status code from waitpid() is the given ptrace event.
bool IsPtraceEvent(int status, int ptrace_event_type) {
  return status >> 8 == (SIGTRAP | (ptrace_event_type << 8));
}

bool IsChildEvent(int status) {
  return IsPtraceEvent(status, PTRACE_EVENT_CLONE) || IsPtraceEvent(status, PTRACE_EVENT_FORK) ||
         IsPtraceEvent(status, PTRACE_EVENT_VFORK);
}

std::optional<bool> ChildSharesMemory(int pid, int status, unsigned long child) {
  if (IsPtraceEvent(status, PTRACE_EVENT_VFORK))
    return true;
  // clone3 takes its flags from mutable userspace memory. Compare the resulting
  // address spaces when the kernel permits it.
  if (child) {
    long order = syscall(SYS_kcmp, pid, child, KCMP_VM, 0, 0);
    if (order >= 0)
      return order == 0;
  }
  auto regs = linux::ReadGeneralRegisters(pid);
  if (!regs)
    return std::nullopt;
#if defined(__aarch64__)
  const auto syscall_number = regs->regs[8];
  const auto first_arg = regs->regs[0];
#else
  const auto syscall_number = regs->orig_rax;
  const auto first_arg = regs->rdi;
#endif
  if (syscall_number == SYS_clone)
    return (first_arg & CLONE_VM) != 0;
#ifdef SYS_fork
  if (syscall_number == SYS_fork)
    return false;
#endif

  return std::nullopt;
}

// Returns true for all messages that can be used with PTRACE_GETEVENTMSG.
bool HasEventMessage(int status) {
  return IsPtraceEvent(status, PTRACE_EVENT_EXEC) || IsChildEvent(status) ||
         IsPtraceEvent(status, PTRACE_EVENT_EXIT) || IsPtraceEvent(status, PTRACE_EVENT_SECCOMP) ||
         IsPtraceEvent(status, PTRACE_EVENT_VFORK_DONE);
}

// Debugging aid for waitpid status values.
std::string WaitpidStatusToString(int status) {
  std::stringstream out;
  out << "status=0x" << std::hex << status << std::dec << ", ";
  if (WIFEXITED(status)) {
    out << "EXITED, exit status=" << WEXITSTATUS(status);
  } else if (WIFSIGNALED(status)) {
    out << "SIGNALED";
    if (WCOREDUMP(status))
      out << " CORE DUMP";
    out << ", signal=" << linux::SignalToString(WTERMSIG(status), true);
  } else if (WIFSTOPPED(status)) {
    out << "STOPPED, signal=" << linux::SignalToString(WSTOPSIG(status), true);
  } else if (WIFCONTINUED(status)) {
    out << "CONTINUED";
  } else {
    out << "NOT DECODABLE";
  }

  return out.str();
}

// Returns the error for an attach to the task that the kernel denied with EPERM. The status is the
// task's /proc status. The message names another tracer or a possible cause from the Yama ptrace
// scope. The agent attaches to each thread separately, so a worker thread is named with its
// process.
debug::Status AttachPermissionError(int tid, std::map<std::string, std::string> status) {
  const std::string& tgid = status["Tgid"];
  std::string task = tgid.empty() || tgid == std::to_string(tid)
                         ? fxl::StringPrintf("process %d", tid)
                         : fxl::StringPrintf("thread %d of process %s", tid, tgid.c_str());
  std::string message = fxl::StringPrintf("Can't attach to %s: %s.", task.c_str(), strerror(EPERM));

  const std::string& tracer_pid = status["TracerPid"];
  if (!tracer_pid.empty() && tracer_pid != "0") {
    message += " Process " + tracer_pid + " already traces it.";
  } else if (std::optional<int> ptrace_scope = linux::GetPtraceScope()) {
    if (std::string note = linux::GetPtraceScopeNote(*ptrace_scope); !note.empty())
      message += "\n" + note;
  }
  return debug::ErrnoStatus(EPERM, std::move(message));
}

}  // namespace

LinuxTask::LinuxTask(int pid, bool is_attached)
    : LinuxTask(pid, is_attached, std::make_shared<ProcessState>(pid)) {}

LinuxTask::LinuxTask(int tid, bool is_attached, std::shared_ptr<ProcessState> process)
    : pid_(tid), process_(std::move(process)), is_attached_(is_attached), weak_factory_(this) {}

fxl::RefPtr<LinuxTask> LinuxTask::OpenTaskInGroup(int tid) const {
  return fxl::MakeRefCounted<LinuxTask>(tid, false, process_);
}

fxl::RefPtr<LinuxTask> LinuxTask::OpenDebuggerProcess() const {
  return fxl::MakeRefCounted<LinuxTask>(debugger_pid(), false, debugger_process());
}

LinuxTask::~LinuxTask() {
  if (is_attached_)
    Detach();
}

debug::Status LinuxTask::Attach(bool adopt_traced_worker) {
  if (is_attached_)
    return debug::Status();

  DEBUG_LOG(Process) << "Attaching to " << pid_;
  if (ptrace(PTRACE_SEIZE, pid_, nullptr, (void*)kPtraceOpts) == -1) {
    DEBUG_LOG(Process) << "PTRACE_SEIZE failed for PID " << pid_ << " errno = " << errno;
    int error = errno;
    if (error != EPERM)
      return debug::ErrnoStatus(error);

    // A worker created during attachment may already have been traced by a
    // parent's CLONE option. Adopt it only when this tracer owns it.
    std::map<std::string, std::string> status = linux::GetStatus(pid_);
    if (!adopt_traced_worker || status["TracerPid"] != std::to_string(getpid()))
      return AttachPermissionError(pid_, std::move(status));
    initial_stop_pending_ = true;
  }

  is_attached_ = true;
  seized_ = true;
  ++generation_;
  return debug::Status();
}

std::optional<zx_thread_state_debug_regs_t> LinuxTask::ReadDebugRegisters() const {
  return linux::ReadDebugRegisters(pid_);
}

debug::Status LinuxTask::WriteDebugRegisters(const zx_thread_state_debug_regs_t& regs) {
  std::optional<zx_thread_state_debug_regs_t> current = linux::ReadDebugRegisters(pid_);
  if (!current) {
    return debug::ErrnoStatus(
        errno, fxl::StringPrintf("Can't read the debug registers of thread %d: %s.", pid_,
                                 strerror(errno)));
  }
  if (!original_debug_regs_)
    original_debug_regs_ = *current;
  return linux::WriteDebugRegisters(pid_, *current, regs);
}

debug::Status LinuxTask::Detach() {
  if (!is_attached_)
    return debug::Status();

  IncrementSuspendCount();
  if (!is_suspended()) {
    DecrementSuspendCount();
    if (is_exiting()) {
      if (!terminated_)
        debug::MessageLoopLinux::Current()->ReapExitingChild(pid_);
      Forget();
      return debug::Status();
    }
    return last_error_;
  }

  if (auto status = RestoreInheritedInstructions(); status.has_error()) {
    --suspend_count_;
    return status;
  }

  // An enabled debug register would stop the task with SIGTRAP after the detach, so the task stays
  // attached when the restoration fails.
  if (original_debug_regs_) {
    auto current = linux::ReadDebugRegisters(pid_);
    if (!current) {
      last_error_ = debug::ErrnoStatus(errno, "Could not read debug registers for detach.");
      --suspend_count_;
      return last_error_;
    }
    auto status = linux::WriteDebugRegisters(pid_, *current, *original_debug_regs_);
    if (status.has_error()) {
      last_error_ =
          debug::Status(fxl::StringPrintf("Could not restore the debug registers of thread %d: %s",
                                          pid_, status.message().c_str()));
      --suspend_count_;
      return last_error_;
    }
    original_debug_regs_.reset();
  }
  // The kernel already traces a new child when suspension collects the parent's creation event.
  // Collect its initial stop and release it before detaching the parent cancels event delivery.
  if (auto status = PreparePendingChild(); status.has_error()) {
    --suspend_count_;
    return status;
  }
  if (pending_child_) {
    bool watching = pending_child_->process_watch_handle_.watching();
    if (auto status = pending_child_->Detach(); status.has_error()) {
      --suspend_count_;
      return status;
    }
    if (watching)
      --suspend_count_;  // Release the parent's hold from OnChild.
    pending_child_.reset();
  }

  if (ptrace(PTRACE_DETACH, pid_, nullptr,
             reinterpret_cast<void*>(static_cast<intptr_t>(resume_signal_))) == -1) {
    last_error_ = debug::ErrnoStatus(errno, "Could not detach task.");
    --suspend_count_;
    return last_error_;
  }
  is_attached_ = false;
  stopped_ = false;
  unsupported_shared_clone_ = false;
  unsupported_abi_ = false;
  ++generation_;
  process_watch_handle_.StopWatching();
  DecrementSuspendCount();
  return debug::Status();
}

void LinuxTask::SetObserver(LinuxTaskObserver* observer) {
  if (observer && !observer_) {
    // Installing observer.
    debug::MessageLoopLinux* loop = debug::MessageLoopLinux::Current();
    process_watch_handle_ =
        loop->WatchChildSignals(pid_, [this](int pid, int status) { OnPidReady(pid, status); });
  } else if (!observer && observer_) {
    // Uninstalling observer.
    process_watch_handle_.StopWatching();
  }
  if (observer_ != observer)
    ++generation_;
  observer_ = observer;
}

void LinuxTask::OnPidReady(int pid, int status) {
  // Notifications can delete the process and its last task reference.
  auto keep_alive = fxl::RefPtr<LinuxTask>(this);
  if (is_attached_ && observer_)
    DispatchEvent(MakeSignalRecord(pid, status));
}

void LinuxTask::DispatchEvent(const SignalRecord& record) {
  if (!is_attached_ || !observer_)
    return;
  if (WIFSTOPPED(record.status))
    stopped_ = true;
  if (IsPtraceEvent(record.status, PTRACE_EVENT_EXEC)) {
    OnExec(record);
  } else if (IsChildEvent(record.status)) {
    OnChild(record);
  } else if (IsPtraceEvent(record.status, PTRACE_EVENT_EXIT)) {
    OnExit(record);
  } else if (IsPtraceEvent(record.status, PTRACE_EVENT_VFORK_DONE)) {
    Resume();
  } else if (WIFEXITED(record.status) || WIFSIGNALED(record.status)) {
    terminated_ = true;
    stopped_ = false;
    is_attached_ = false;
    ++generation_;
    process_watch_handle_.StopWatching();
    if (pid_ == tgid()) {
      process_->exit_code =
          WIFEXITED(record.status) ? WEXITSTATUS(record.status) : 128 + WTERMSIG(record.status);
    }
    ++suspend_count_;
    if (vfork_parent_) {
      --suspend_count_;
      CompleteVfork(false);
      return;
    }
    observer_->OnExited(
        this, std::make_unique<LinuxExceptionHandle>(debug_ipc::ExceptionType::kThreadExiting,
                                                     fxl::RefPtr<LinuxTask>(this)));
  } else if (WIFSTOPPED(record.status)) {
    OnStopped(record);
  } else if (WIFCONTINUED(record.status)) {
    OnContinued();
  } else {
    // Unexpected wait type.
    DEBUG_LOG(Thread) << "LinuxTask::OnFDReady UNEXPECTED STATUS";
    FX_NOTREACHED();
  }
}

void LinuxTask::OnExec(const SignalRecord& record) {
  exec_pending_ = false;
  unsupported_abi_ = !linux::ReadGeneralRegisters(pid_).has_value();
  if (unsupported_abi_)
    LOGS(Error)
        << "Exec did not provide native general registers; detach to release the unsupported image.";
  exiting_ = false;
  single_step_ = false;
  original_debug_regs_.reset();  // The exec cleared the debug registers.
  stop_pending_ = false;
  group_stopped_ = false;
  resume_signal_ = 0;
  ++generation_;
  ++suspend_count_;
  LinuxSuspendHandle stop(fxl::RefPtr<LinuxTask>(this), LinuxSuspendHandle::AlreadySuspended());
  if (vfork_parent_) {
    CompleteVfork(true);
    return;
  }
  observer_->OnExec(this, record.event_msg ? static_cast<int>(*record.event_msg) : pid_);
}

debug::Status LinuxTask::PreparePendingChild() {
  if (!pending_child_pid_)
    return debug::Status();
  unsigned long pid = *pending_child_pid_;
  if (!pid && (ptrace(PTRACE_GETEVENTMSG, pid_, nullptr, &pid) == -1 || !pid))
    return debug::Status("Could not collect ptrace child identity.");
  // Attach enumeration can adopt the child between collecting and replaying the parent's stop.
  if (!observer_ || !observer_->HasTask(pid)) {
    pending_child_ = fxl::MakeRefCounted<LinuxTask>(pid, true);
    pending_child_->seized_ = seized_;
    pending_child_->initial_stop_pending_ = true;
    pending_child_->shares_parent_vm_ = pending_child_shares_vm_;
    if (!pending_child_shares_vm_.has_value())
      pending_child_->unknown_clone_parent_ = weak_factory_.GetWeakPtr();
    pending_child_->inherited_instructions_ = std::move(pending_child_instructions_);
  }
  pending_child_pid_.reset();
  return debug::Status();
}

void LinuxTask::OnChild(const SignalRecord& record) {
  if (auto status = PreparePendingChild(); status.has_error()) {
    last_error_ = status;
    LOGS(Error) << last_error_.message();
    return;
  }
  auto child = pending_child_;
  if (!child) {
    if (suspend_count_ == 0)
      Resume();
    return;
  }
  if (IsPtraceEvent(record.status, PTRACE_EVENT_VFORK))
    child->vfork_parent_ = weak_factory_.GetWeakPtr();
  ++suspend_count_;
  // Waiting by child PID preserves an early initial stop in the kernel. Registration
  // also schedules a scan, so no second SIGCHLD is needed when the child stopped first.
  child->process_watch_handle_ = debug::MessageLoopLinux::Current()->WatchChildSignals(
      child->pid(),
      [weak = weak_factory_.GetWeakPtr(), generation = generation_](int pid, int status) {
        if (weak && weak->generation_ == generation && weak->observer_)
          weak->CollectChild(pid, status);
      });
}

void LinuxTask::CollectChild(int pid, int status) {
  auto keep_alive = fxl::RefPtr<LinuxTask>(this);
  auto child = std::move(pending_child_);
  FX_DCHECK(child && child->pid() == pid);
  child->process_watch_handle_.StopWatching();
  child->initial_stop_pending_ = false;
  if (WIFSTOPPED(status)) {
    child->stopped_ = true;
    ++child->suspend_count_;
    child->ClearInheritedDebugRegisters();
    auto exception =
        std::make_unique<LinuxExceptionHandle>(debug_ipc::ExceptionType::kThreadStarting, child);
    auto child_status = linux::GetStatus(pid);
    if (child->vfork_parent_) {
      observer_->OnVforkStarting(std::move(exception));
      return;  // Hold the parent's event token until the shared image is released.
    }
    if (child_status["Tgid"] == std::to_string(tgid())) {
      child->process_ = process_;
      child->inherited_instructions_.clear();  // A thread shares the parent's instructions.
      child->unknown_clone_parent_.reset();
      observer_->OnThreadStarting(std::move(exception));
    } else if (child->shares_parent_vm_ == true && child_status["Tgid"] == std::to_string(pid)) {
      child->process_->debugger_process = debugger_process();
      observer_->OnThreadStarting(std::move(exception));
    } else if (child->shares_parent_vm_.value_or(true)) {
      unsupported_shared_clone_ = true;
      observer_->OnUnsupportedClone(std::move(exception));
      LOGS(Error) << "The clone may share its parent's memory. Both tasks remain stopped; "
                     "detach to release them safely.";
      observer_->OnStopSignal(
          this, std::make_unique<LinuxExceptionHandle>(fxl::RefPtr<LinuxTask>(this), siginfo_t{}));
      return;
    } else {
      observer_->OnProcessStarting(std::move(exception));
    }
  } else {
    child->is_attached_ = false;
    child->terminated_ = true;
  }
  DecrementSuspendCount();
}

debug::Status LinuxTask::RestoreInheritedInstructions() {
  // For an unknown clone, first let detach remove the parent's breakpoints.
  // A remaining trap can then be restored even if the child has a private copy.
  if (unknown_clone_parent_ && unknown_clone_parent_->observer_) {
    for (const auto& entry :
         unknown_clone_parent_->observer_->GetSoftwareBreakpointInstructions()) {
      if (inherited_instructions_.contains(entry.first))
        return debug::Status("Remove parent breakpoints before detaching the clone.");
    }
  }
  for (const auto& [address, original] : inherited_instructions_) {
    // PEEK and POKE transfer whole words. Align the read so a breakpoint at
    // the end of a mapping doesn't require access to the next page.
    uintptr_t aligned = address & ~(sizeof(long) - 1);
    errno = 0;
    long word = ptrace(PTRACE_PEEKTEXT, pid_, aligned, nullptr);
    if (errno) {
      auto error = debug::ErrnoStatus(errno);
      // A MADV_DONTFORK mapping can exist only in the parent.
      auto maps = linux::GetMapsChecked(pid_);
      if (maps.ok() && std::ranges::none_of(maps.value(), [address](const auto& map) {
            return map.range.InRange(address);
          }))
        continue;
      return error;
    }
    auto* instruction = reinterpret_cast<unsigned char*>(&word) + (address - aligned);
    if (memcmp(instruction, &arch::kBreakInstruction, sizeof(original)) != 0)
      continue;
    memcpy(instruction, &original, sizeof(original));
    if (ptrace(PTRACE_POKETEXT, pid_, aligned, word) == -1)
      return debug::ErrnoStatus(errno);
  }
  inherited_instructions_.clear();
  return debug::Status();
}

void LinuxTask::ClearInheritedDebugRegisters() {
#if defined(__x86_64__)
  std::optional<zx_thread_state_debug_regs_t> current = linux::ReadDebugRegisters(pid_);
  if (!current || current->dr7 == 0)
    return;
  zx_thread_state_debug_regs_t cleared = *current;
  cleared.dr7 = 0;
  if (debug::Status status = linux::WriteDebugRegisters(pid_, *current, cleared);
      status.has_error()) {
    LOGS(Warn) << "Could not clear the inherited debug registers of task " << pid_ << ": "
               << status.message();
  }
#endif
}

void LinuxTask::CompleteVfork(bool exec) {
  auto parent = vfork_parent_;
  vfork_parent_.reset();
  if (parent && parent->observer_) {
    parent->observer_->OnVforkFinished(fxl::RefPtr<LinuxTask>(this), exec);
    if (parent)
      parent->DecrementSuspendCount();
  }
}

void LinuxTask::OnExit(const SignalRecord& record) {
  // An exit event is a ptrace stop, not a final wait result. Resume it even when
  // client tokens remain, and retain the watch until the kernel reports death.
  exiting_ = true;
  single_step_ = false;
  group_stopped_ = false;
  resume_signal_ = 0;
  Resume();
}

void LinuxTask::OnSignaled(const SignalRecord& record) {
  DEBUG_LOG(Thread) << "  LinuxTask::OnFDReady SIGNALED "
                    << linux::SignalToString(WTERMSIG(record.status), true);
  observer_->OnTermSignal(pid_, WTERMSIG(record.status));
}

void LinuxTask::OnStopped(const SignalRecord& record) {
  DEBUG_LOG(Thread) << "  LinuxTask::OnFDReady " << pid_ << " STOPPED";
  if ((record.status >> 16) == PTRACE_EVENT_STOP) {
    if (WSTOPSIG(record.status) == SIGTRAP) {
      if (!stop_pending_)
        group_stopped_ = false;  // A late interrupt or SIGCONT waking a listening group stop.
      stop_pending_ = false;
      if (suspend_count_ == 0)
        Resume();
    } else {
      group_stopped_ = true;
      if (suspend_count_ == 0)
        Resume();
    }
    return;
  }
  if (!record.siginfo) {
    // GETSIGINFO reports EINVAL for a traditional group stop.
    group_stopped_ = true;
    return;
  }
  group_stopped_ = false;
  if (record.siginfo->si_signo == SIGCHLD || record.siginfo->si_signo == SIGCONT ||
      record.siginfo->si_signo == SIGWINCH) {
    // Routine process and terminal notifications retain their native delivery.
    resume_signal_ = record.siginfo->si_signo;
    if (suspend_count_ == 0)
      Resume();
    return;
  }
  if (vfork_parent_) {
    // The shared image runs without debugger traps until exec or exit.
    resume_signal_ = record.siginfo->si_signo;
    Resume();
    return;
  }

  DEBUG_LOG(Thread) << "Got stop signal " << record.siginfo->si_signo << " code "
                    << record.siginfo->si_code;

  // The thread was stopped and the exception handle is taking ownership of that stop and will
  // resume it in its destructor.
  suspend_count_++;
  DEBUG_LOG(Thread) << "Making exception handle, new suspend count = " << suspend_count_;
  observer_->OnStopSignal(
      this, std::make_unique<LinuxExceptionHandle>(fxl::RefPtr<LinuxTask>(this), *record.siginfo));
}

void LinuxTask::OnContinued() {
  DEBUG_LOG(Thread) << "  LinuxTask::OnFDReady " << pid_ << " CONTINUED";
  observer_->OnContinued(pid_);
}

LinuxTask::SignalRecord LinuxTask::MakeSignalRecord(int pid, int status) {
  SignalRecord rec{.pid = pid_, .status = status};
  if (HasEventMessage(status)) {
    unsigned long msg = 0;
    if (ptrace(PTRACE_GETEVENTMSG, pid, 0, &msg) != -1) {
      rec.event_msg = msg;
    } else {
      DEBUG_LOG(Thread) << "PTRACE_GETEVENTMSG failed with errno=" << errno;
    }
  }

  if (IsPtraceEvent(status, PTRACE_EVENT_EXEC)) {
    exec_pending_ = true;
    original_debug_regs_.reset();  // The kernel has already cleared the old registers.
  }
  if (IsChildEvent(status)) {
    pending_child_pid_ = rec.event_msg.value_or(0);
    pending_child_shares_vm_ = ChildSharesMemory(pid, status, rec.event_msg.value_or(0));
    // Suspension can collect a fork while the parent is removing its breakpoints.
    // Save the copied instructions before the caller changes the parent's image.
    pending_child_instructions_.clear();
    if (!pending_child_shares_vm_.value_or(false) && observer_)
      pending_child_instructions_ = observer_->GetSoftwareBreakpointInstructions();
  }

  if (WIFSTOPPED(status)) {
    // The kernel's ptrace_stop() clears JOBCTL_TRAP_STOP on entry to any ptrace stop.
    // After a competing stop, the next suspension must request a fresh interrupt.
    if (!IsPtraceEvent(status, PTRACE_EVENT_STOP))
      stop_pending_ = false;

    siginfo_t sig = {};
    if (ptrace(PTRACE_GETSIGINFO, pid, nullptr, &sig) != -1) {
      rec.siginfo = sig;
      if ((status >> 16) == 0 && (sig.si_signo != SIGTRAP || sig.si_code <= 0))
        resume_signal_ = sig.si_signo;
    }
  }

  return rec;
}

void LinuxTask::IncrementSuspendCount() {
  ++suspend_count_;
  if (stopped_ || is_exiting())
    return;
  if (!is_attached_) {
    last_error_ = debug::Status("Cannot suspend an unattached task.");
    return;
  }
  if (!stop_pending_ && !initial_stop_pending_) {
    int result = ptrace(PTRACE_INTERRUPT, pid_, nullptr, nullptr);
    if (result == -1) {
      RecordSuspendError(debug::ErrnoStatus(errno, "Could not request task stop."));
      return;
    }
    stop_pending_ = true;
  }

  // Bound synchronous ptrace waits so an uninterruptible task cannot freeze the agent.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(1);
  int status = 0;
  for (;;) {
    int result = waitpid(pid_, &status, __WALL | __WNOTHREAD | WNOHANG);
    if (result == pid_)
      break;
    if (result < 0 && errno != EINTR) {
      RecordSuspendError(debug::ErrnoStatus(errno, "Could not collect task stop."));
      return;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      RecordSuspendError(debug::Status("Timed out waiting for task stop."));
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  auto record = MakeSignalRecord(pid_, status);
  stopped_ = WIFSTOPPED(status);
  bool our_stop = stopped_ && (initial_stop_pending_ || ((status >> 16) == PTRACE_EVENT_STOP &&
                                                         WSTOPSIG(status) == SIGTRAP));
  initial_stop_pending_ = false;
  if (our_stop) {
    stop_pending_ = false;
    last_error_ = debug::Status();
    return;
  }
  if (WIFEXITED(status) || WIFSIGNALED(status)) {
    terminated_ = true;
    process_watch_handle_.StopWatching();
    last_error_ = debug::Status("Task exited while waiting for suspension.");
  }

  // A competing stop must be delivered with the metadata captured at collection.
  // Keep its token until replay, and invalidate replay on detach or observer replacement.
  ++suspend_count_;
  debug::MessageLoop::Current()->PostTask(
      FROM_HERE, [weak = weak_factory_.GetWeakPtr(), generation = generation_, record]() {
        if (!weak)
          return;
        auto keep_alive = fxl::RefPtr<LinuxTask>(weak.get());
        if (weak->generation_ == generation && weak->observer_)
          weak->DispatchEvent(record);
        weak->DecrementSuspendCount();
      });
}

void LinuxTask::RecordSuspendError(debug::Status error) {
  last_error_ = std::move(error);
  // An exec by a worker removes its former TID without a terminal wait status.
  siginfo_t info{};
  if (waitid(P_PID, pid_, &info, WEXITED | WSTOPPED | WNOHANG | WNOWAIT | __WALL) == -1 &&
      errno == ECHILD) {
    terminated_ = true;
    return;
  }
  // A zombie leader's final wait status can be delayed until its last worker exits.
  auto state = linux::ThreadStateFromLinuxState(linux::GetStatus(pid_)["State"]);
  if (state && state->state == debug_ipc::ThreadRecord::State::kDead)
    exiting_ = true;
}

debug::Status LinuxTask::Resume() {
  if (!is_attached_ || !stopped_ || terminated_)
    return debug::Status();
  if (!exiting_ && unsupported_abi_) {
    last_error_ = debug::Status("Cannot resume an unsupported inferior ABI; detach first.");
    return last_error_;
  }
  if (!exiting_ && unsupported_shared_clone_) {
    last_error_ =
        debug::Status("Cannot resume an unsupported shared-address-space clone; detach first.");
    LOGS(Error) << last_error_.message();
    return last_error_;
  }
  auto request =
      group_stopped_ && seized_ ? PTRACE_LISTEN : (single_step_ ? PTRACE_SINGLESTEP : PTRACE_CONT);
  if (ptrace(request, pid_, nullptr,
             reinterpret_cast<void*>(static_cast<intptr_t>(resume_signal_))) == -1) {
    last_error_ = debug::ErrnoStatus(errno, "Could not resume task.");
    LOGS(Error) << last_error_.message();
    return last_error_;
  }
  stopped_ = false;
  resume_signal_ = 0;
  last_error_ = debug::Status();
  return last_error_;
}

void LinuxTask::DecrementSuspendCount() {
  FX_DCHECK(suspend_count_ > 0);
  --suspend_count_;
  if (suspend_count_ == 0)
    Resume();
}

}  // namespace debug_agent
