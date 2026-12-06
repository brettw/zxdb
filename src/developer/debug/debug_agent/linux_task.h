// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_DEBUG_AGENT_LINUX_TASK_H_
#define SRC_DEVELOPER_DEBUG_DEBUG_AGENT_LINUX_TASK_H_

#include <sys/wait.h>
#include <zircon/syscalls/debug.h>

#include <memory>
#include <optional>

#include "src/developer/debug/debug_agent/arch_types.h"
#include "src/developer/debug/shared/message_loop.h"
#include "src/developer/debug/shared/status.h"
#include "src/lib/fxl/memory/ref_counted.h"
#include "src/lib/fxl/memory/weak_ptr.h"

namespace debug_agent {

class LinuxBinaryLauncher;
class LinuxExceptionHandle;
class LinuxSuspendHandle;
class LinuxTaskObserver;
class ProcessHandleObserver;

// Represents a thread/process on Linux for which ptrace is involed.
//
// Threads and processes aren't really different on Linux. Threads are special-cases of processes
// that share address space, and the main thread is indistinguishable from the process.
//
// To implement our process/thread split, the process and thread handles must share the underlying
// handle. In addition, exceptions and suspend tokens need to refer to the pthread information in
// a way that's independent of the ThreadHandle or ProcessHandle.
//
// This reference-counted object can be referenced by all the necessary places and collects the
// state.
class LinuxTask final : public fxl::RefCountedThreadSafe<LinuxTask> {
 public:
  int pid() const { return pid_; }
  int tgid() const { return process_->tgid; }
  int debugger_pid() const { return debugger_process()->tgid; }
  fxl::RefPtr<LinuxTask> OpenDebuggerProcess() const;
  int process_exit_code() const { return process_->exit_code; }

  // Open an unattached task in this thread group. Process identity and exit status
  // outlive individual tasks, while each attachment owns its own ptrace events.
  fxl::RefPtr<LinuxTask> OpenTaskInGroup(int tid) const;

  // Registers/unregisters this task with ptrace for getting exceptions. Attach() and Detach() can
  // be called multiple times without side effects.
  bool is_attached() const { return is_attached_; }
  debug::Status Attach(bool adopt_traced_worker = false);
  debug::Status Detach();
  debug::Status ResumeIfReady() { return suspend_count_ == 0 ? Resume() : debug::Status(); }
  bool single_step() const { return single_step_; }
  // After the exit stop a task can't run user code, but its final wait status can arrive later.
  bool is_exiting() const { return exiting_ || terminated_; }
  const debug::Status& last_error() const { return last_error_; }
  void set_resume_signal(int signal) { resume_signal_ = signal; }

  // Sets the observer. Callers will also want to call Attach first to get events.
  // Null means no observer.
  //
  // There can be multiple LinuxTask objects for a process since the debug agent expects that
  // Thread/ProcessHandles are like Zircon "handles." There should only be one task with an observer
  // set on it, or there will be failures. Normally this will correspond to a DebuggedProcess
  // so maintaining a unique observer across all LinuxTasks with a given PID is trivial.
  void SetObserver(LinuxTaskObserver* observer);

  void set_single_step(bool ss) { single_step_ = ss; }

  // Reads and writes the debug registers of the stopped task. The kernel keeps the debug registers
  // of a task after a detach, so the first write saves the previous values and Detach() restores
  // them. An exec clears the registers and the saved values.
  std::optional<zx_thread_state_debug_regs_t> ReadDebugRegisters() const;
  debug::Status WriteDebugRegisters(const zx_thread_state_debug_regs_t& regs);

  // Restore a private fork copy before publishing or detaching the stopped child.
  debug::Status RestoreInheritedInstructions();

  bool is_suspended() const { return stopped_ && !terminated_; }
  // Invalidate an identity that disappeared during exec without ptrace side effects.
  void Forget() {
    is_attached_ = false;
    stopped_ = false;
    terminated_ = true;
    ++generation_;
    process_watch_handle_.StopWatching();
  }

 private:
  FRIEND_REF_COUNTED_THREAD_SAFE(LinuxTask);
  FRIEND_MAKE_REF_COUNTED(LinuxTask);

  // Encapsulates everything from an event delivery. We sometimes need to re-post these so anything
  // that must be handled as part of the event (like the PTRACE_GETEVENTMSG) must be encapsulated
  // here.
  //
  // Some code might be simpler if we broke out some of the fields of the event status into
  // separate fields.
  struct SignalRecord {
    int pid = 0;
    int status = 0;

    // PTRACE_GETEVENTMSG if it applies to this event.
    std::optional<unsigned long> event_msg;

    // Populate for stop events. But this can still be missing when the process is killed.
    std::optional<siginfo_t> siginfo;
  };

  friend LinuxBinaryLauncher;
  friend class LinuxProcessHandle;
  friend LinuxExceptionHandle;
  friend LinuxSuspendHandle;

  struct ProcessState {
    const int tgid;
    // Set only for another kernel thread group using the debugger target's image.
    std::shared_ptr<ProcessState> debugger_process;
    int exit_code = -1;
  };

  const std::shared_ptr<ProcessState>& debugger_process() const {
    return process_->debugger_process ? process_->debugger_process : process_;
  }

  // Depending on how a task is created, it might already be attached via ptrace. If so, set
  // is_attached to prevent re-attempting to attach.
  explicit LinuxTask(int pid, bool is_attached = false);
  LinuxTask(int tid, bool is_attached, std::shared_ptr<ProcessState> process);
  ~LinuxTask();

  void OnPidReady(int pid, int status);

  void DispatchEvent(const SignalRecord& record);

  void OnExec(const SignalRecord& record);
  void OnExit(const SignalRecord& record);
  void OnSignaled(const SignalRecord& record);
  void OnStopped(const SignalRecord& record);
  void OnContinued();
  void CompleteVfork(bool exec);
  debug::Status PreparePendingChild();
  void OnChild(const SignalRecord& record);
  void CollectChild(int pid, int status);

  // Clears the DR7 value that a new task reports from its parent. The kernel doesn't copy the
  // breakpoints of the parent, so the value doesn't match the real state. The task must be stopped.
  void ClearInheritedDebugRegisters();
  debug::Status Resume();

  // Constucts a SignalRecord with the given information and any relevant side-channel information
  // from ptrace. This should only be called when handling a ptrace event.
  SignalRecord MakeSignalRecord(int pid, int status);

  // For LinuxSuspendHandle. See suspend_count_.
  void IncrementSuspendCount();
  void DecrementSuspendCount();
  void RecordSuspendError(debug::Status error);

  int pid_ = 0;
  std::shared_ptr<ProcessState> process_;

  bool is_attached_ = false;

  // Handle for watching the process exceptions.
  debug::MessageLoop::WatchHandle process_watch_handle_;

  LinuxTaskObserver* observer_ = nullptr;

  // This task maintains the reference count of the number of live LinuxSuspendHandles. When this
  // count is positive, the task is suspended, when 0 it is allowed to run. Modify only via
  // Increment/DecrementSuspendCount().
  int suspend_count_ = 0;

  // Tokens express intent; stopped_ records a collected kernel stop.
  bool unsupported_abi_ = false;
  std::optional<bool> shares_parent_vm_;
  // Parent of a clone whose address-space relationship could not be established.
  fxl::WeakPtr<LinuxTask> unknown_clone_parent_;
  bool unsupported_shared_clone_ = false;
  bool initial_stop_pending_ = false;
  bool stopped_ = false;
  bool seized_ = false;
  bool terminated_ = false;
  bool stop_pending_ = false;
  bool group_stopped_ = false;
  uint64_t generation_ = 0;
  int resume_signal_ = 0;
  debug::Status last_error_;
  std::optional<pid_t> pending_child_pid_;
  std::optional<bool> pending_child_shares_vm_;
  SoftwareBreakpointInstructions pending_child_instructions_;
  // A fork child owns this snapshot until it has restored the copied instructions.
  SoftwareBreakpointInstructions inherited_instructions_;
  fxl::RefPtr<LinuxTask> pending_child_;
  fxl::WeakPtr<LinuxTask> vfork_parent_;
  bool single_step_ = false;

  // The debug registers from before the first write. See WriteDebugRegisters().
  std::optional<zx_thread_state_debug_regs_t> original_debug_regs_;

  // A synchronous suspension can collect exec before the observer receives the event.
  bool exec_pending_ = false;
  bool exiting_ = false;

  fxl::WeakPtrFactory<LinuxTask> weak_factory_;
};

}  // namespace debug_agent

#endif  // SRC_DEVELOPER_DEBUG_DEBUG_AGENT_LINUX_TASK_H_
