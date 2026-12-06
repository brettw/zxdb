// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>

#include "minidump/minidump_context_writer.h"
#include "minidump/minidump_exception_writer.h"
#include "minidump/minidump_file_writer.h"
#include "snapshot/linux/process_snapshot_linux.h"
#include "src/developer/debug/debug_agent/debugged_thread.h"
#include "src/developer/debug/debug_agent/linux_process_handle.h"
#include "src/developer/debug/debug_agent/linux_suspend_handle.h"
#include "src/developer/debug/debug_agent/linux_utils.h"
#include "src/developer/debug/ipc/message_reader.h"
#include "util/file/string_file.h"
#include "util/linux/ptracer.h"

namespace debug_agent {

namespace {

// Crashpad normally attaches to each thread and detaches when capture ends. The agent
// already owns those attachments, including shared-image tasks in other thread groups.
class StoppedProcessConnection final : public crashpad::PtraceConnection {
 public:
  StoppedProcessConnection(pid_t pid, const std::vector<pid_t>& tids) : pid_(pid), tids_(tids) {}

  bool Initialize() {
    if (!ptracer_.Initialize(pid_) || !ptracer_.Is64Bit())
      return false;
    memory_ = std::make_unique<crashpad::ProcessMemoryLinux>(this);
    return true;
  }

  pid_t GetProcessID() override { return pid_; }
  bool Is64Bit() override { return ptracer_.Is64Bit(); }
  bool Attach(pid_t tid) override { return std::ranges::binary_search(tids_, tid); }
  bool Threads(std::vector<pid_t>* out) override {
    *out = tids_;
    return true;
  }
  bool GetThreadInfo(pid_t tid, crashpad::ThreadInfo* info) override {
    if (!ptracer_.GetThreadInfo(tid, info))
      return false;
#if defined(__x86_64__)
    auto regs = linux::ReadDebugRegisters(tid);
    if (!regs)
      return false;
    std::copy_n(regs->dr, 4, info->debug_registers);
    info->debug_registers[6] = regs->dr6;
    info->debug_registers[7] = regs->dr7;
#endif
    return true;
  }
  bool ReadFileContents(const base::FilePath& path, std::string* out) override {
    return crashpad::LoggingReadEntireFile(path, out);
  }
  crashpad::ProcessMemoryLinux* Memory() override { return memory_.get(); }
  ssize_t ReadUpTo(crashpad::VMAddress address, size_t size, void* buffer) override {
    return ptracer_.ReadUpTo(pid_, address, size, static_cast<char*>(buffer));
  }

 private:
  pid_t pid_;
  const std::vector<pid_t>& tids_;
  crashpad::Ptracer ptracer_{true};
  std::unique_ptr<crashpad::ProcessMemoryLinux> memory_;
};

}  // namespace

debug::Status LinuxProcessHandle::SaveMinidump(const std::vector<DebuggedThread*>& threads,
                                               std::vector<uint8_t>* core_data) {
  if (!vfork_children_.empty() || !unsupported_children_.empty())
    return debug::Status("Cannot capture a process while another child shares its memory.");

  // Stack memory is read lazily by the writer. Hold every stop through serialization.
  std::vector<std::unique_ptr<LinuxSuspendHandle>> stops;
  std::vector<pid_t> tids;
  for (const auto& [tid, task] : tasks_) {
    if (task->is_exiting())
      continue;
    stops.push_back(std::make_unique<LinuxSuspendHandle>(task));
    if (!task->is_attached() || !task->is_suspended() || task->is_exiting() ||
        task->unsupported_abi_ || task->exec_pending_ || task->pending_child_pid_ ||
        task->pending_child_) {
      return debug::Status("Cannot capture thread " + std::to_string(tid) +
                           " in its current state.");
    }
    tids.push_back(tid);
  }

  if (tids.empty())
    return debug::Status("No live threads to capture.");
  // A pthread group leader can be a zombie while its workers still own the image.
  pid_t memory_tid = std::ranges::binary_search(tids, task_->pid()) ? task_->pid() : tids.front();
  auto modules = GetModules();
  if (modules.has_error())
    return modules.err();
  std::vector<crashpad::ProcessReaderLinux::ModuleLocation> locations;
  for (const auto& module : modules.value().modules)
    locations.push_back({module.name, modules.value().GetElfHeaderAddress(module.base)});

  uint64_t address_mask = 0;
#if defined(__aarch64__)
  address_mask = linux::ReadInstructionPacMask(memory_tid).value_or(0);
#endif
  StoppedProcessConnection connection(memory_tid, tids);
  crashpad::ProcessSnapshotLinux snapshot;
  if (!connection.Initialize() ||
      !snapshot.Initialize(&connection, task_->pid(), &locations, address_mask))
    return debug::Status("Failed to read the Linux process snapshot.");
  auto captured = snapshot.Threads();
  if (captured.size() != tids.size())
    return debug::Status("Failed to capture every thread's registers.");

  crashpad::MinidumpFileWriter writer;
  writer.InitializeFromSnapshot(&snapshot);
  // A minidump has room for one exception. Use the first pending program signal.
  for (const auto* thread : threads) {
    if (!thread->in_program_exception())
      continue;
    auto record = thread->exception_handle()->GetRecord();
    if (!record.linux_signal)
      continue;
    auto found = std::ranges::find(captured, thread->koid(), &crashpad::ThreadSnapshot::ThreadID);
    if (found == captured.end())
      continue;
    auto exception = std::make_unique<crashpad::MinidumpExceptionWriter>();
    exception->SetThreadID(thread->koid());
    exception->SetExceptionCode(record.linux_signal);
    exception->SetExceptionFlags(record.linux_code);
    exception->SetExceptionAddress(record.linux_address);
    if (record.linux_sender_pid > 0)
      exception->SetExceptionInformation({static_cast<uint64_t>(record.linux_sender_pid)});
    exception->SetContext(crashpad::MinidumpContextWriter::CreateFromSnapshot((*found)->Context()));
    writer.AddStream(std::move(exception));
    break;
  }

  // Reserve room for the message header, status and vector length.
  crashpad::StringFile file;
  if (!writer.WriteEverything(&file, debug_ipc::kMaxMessageSize - 64))
    return debug::Status("Could not write the minidump within the 16 MiB message limit.");
  core_data->assign(file.string().begin(), file.string().end());
  return {};
}

}  // namespace debug_agent
