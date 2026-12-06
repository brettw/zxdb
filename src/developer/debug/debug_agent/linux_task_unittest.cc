// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_task.h"

#include <elf.h>
#include <inttypes.h>
#include <lib/fit/defer.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include <fbl/unique_fd.h>
#include <gtest/gtest.h>

#include "src/developer/debug/debug_agent/linux_binary_launcher.h"
#include "src/developer/debug/debug_agent/linux_exception_handle.h"
#include "src/developer/debug/debug_agent/linux_process_handle.h"
#include "src/developer/debug/debug_agent/linux_system_interface.h"
#include "src/developer/debug/debug_agent/linux_thread_handle.h"
#include "src/developer/debug/debug_agent/linux_utils.h"
#include "src/developer/debug/debug_agent/mock_debug_agent_harness.h"
#include "src/developer/debug/debug_agent/mock_exception_handle.h"
#include "src/developer/debug/debug_agent/mock_process.h"
#include "src/developer/debug/debug_agent/mock_thread.h"
#include "src/developer/debug/debug_agent/process_handle_observer.h"
#include "src/developer/debug/debug_agent/software_breakpoint.h"
#include "src/developer/debug/shared/message_loop_linux.h"
#include "src/lib/fxl/strings/string_printf.h"

namespace debug_agent {
namespace {

#if defined(__aarch64__)
// Compare SysInfo with the kernel's bank header independently of the agent's full-bank decoder.
void CheckHardwareSlotCount(pid_t tid, int note, uint32_t reported) {
  uint32_t header[2] = {};
  iovec io{header, sizeof(header)};
  if (ptrace(PTRACE_GETREGSET, tid, note, &io) == -1) {
    EXPECT_TRUE(errno == EINVAL || errno == EIO || errno == ENODEV) << strerror(errno);
    return;
  }
  ASSERT_EQ(sizeof(header), io.iov_len);
  EXPECT_EQ(header[0] & 0xffu, reported);
}
#endif

// Own only this test's child. Fatal assertions and timeouts must not leave it alive.
class ChildGuard {
 public:
  explicit ChildGuard(pid_t pid) : pid_(pid) {}
  ~ChildGuard() {
    int status = 0;
    pid_t result = waitpid(pid_, &status, __WALL | WNOHANG);
    if ((result < 0 && errno == ECHILD) ||
        (result == pid_ && (WIFEXITED(status) || WIFSIGNALED(status))))
      return;
    kill(pid_, SIGKILL);
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    do {
      result = waitpid(pid_, &status, __WALL | WNOHANG);
      if (result == pid_ && WIFSTOPPED(status))
        ptrace(PTRACE_CONT, pid_, nullptr, nullptr);
      else if (result == pid_ || (result < 0 && errno == ECHILD))
        return;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    } while (std::chrono::steady_clock::now() < deadline);
  }

 private:
  pid_t pid_;
};

class ProcessObserver : public ProcessHandleObserver {
 public:
  explicit ProcessObserver(debug::MessageLoopLinux& loop) : loop(loop) {}
  debug::Status OnVfork(bool starting) override {
    if (starting)
      ++vfork_starts;
    else
      ++vfork_finishes;
    return {};
  }
  void OnExec() override { ++execs; }
  void OnProcessTerminated() override {
    ++exits;
    return_code = process->GetReturnCode();
    if (quit_on_exit)
      loop.QuitNow();
  }
  void OnThreadStarting(std::unique_ptr<ExceptionHandle> exception) override {
    ++starts;
    EXPECT_EQ(process->GetKoid(), exception->GetProcessHandle()->GetKoid());
    auto thread = exception->GetThreadHandle();
    EXPECT_TRUE(thread->WaitForSuspension(DebuggedDeadline()));
    EXPECT_TRUE(thread->GetGeneralRegisters());
  }
  void OnThreadExiting(std::unique_ptr<ExceptionHandle>) override { ++thread_exits; }
  void OnException(std::unique_ptr<ExceptionHandle> exception) override {
    ++signals;
    auto owner = exception->GetProcessHandle();
    ASSERT_TRUE(owner);
    EXPECT_EQ(process->GetKoid(), owner->GetKoid());
    auto record = exception->GetRecord();
    EXPECT_NE(0, record.linux_signal);
    if (record.linux_signal == SIGSTOP) {
      loop.PostTimer(FROM_HERE, 20, [this] {
        auto state = linux::GetStatus(process->GetKoid())["State"];
        EXPECT_FALSE(state.empty());
        EXPECT_TRUE(state[0] == 't' || state[0] == 'T');
        kill(process->GetKoid(), SIGCONT);
      });
    }
    EXPECT_TRUE(exception->SetResolution(ExceptionHandle::Resolution::kTryNext).ok());
  }
  void OnProcessStarting(std::unique_ptr<ProcessHandle> handle) override {
    auto child = std::make_unique<ProcessObserver>(loop);
    child->quit_on_exit = false;
    child->process = std::move(handle);
    EXPECT_TRUE(child->process->Attach(child.get(), {}).ok());
    children.push_back(std::move(child));
  }
  static TickTimePoint DebuggedDeadline() { return TickTimePoint::max(); }
  debug::MessageLoopLinux& loop;
  std::unique_ptr<ProcessHandle> process;
  std::vector<std::unique_ptr<ProcessObserver>> children;
  int vfork_starts = 0;
  int vfork_finishes = 0;
  int execs = 0;
  int exits = 0;
  int thread_exits = 0;
  int starts = 0;
  int signals = 0;
  int return_code = -1;
  bool quit_on_exit = true;
};

class LinuxTaskTest : public testing::Test {
 protected:
  void SetUp() override {
    std::string error;
    ASSERT_TRUE(loop.Init(&error)) << error;
  }
  void TearDown() override { loop.Cleanup(); }
  void RunInferior(const char* mode, int expected_threads = 0, int expected_children = 0) {
    ProcessObserver observer(loop);
    RunInferior(observer, mode, expected_threads, expected_children);
  }
  void RunInferior(ProcessObserver& observer, const char* mode, int expected_threads,
                   int expected_children = 0, int expected_code = 7) {
    LinuxBinaryLauncher launcher;
    ASSERT_TRUE(launcher.Setup({LINUX_LIFECYCLE_INFERIOR, mode}).ok());
    observer.process = launcher.GetProcess();
    ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
    int pid = observer.process->GetKoid();
    ChildGuard cleanup(pid);
    ASSERT_TRUE(launcher.Start().ok());
    bool timed_out = false;
    loop.PostTimer(FROM_HERE, 3000, [&] {
      timed_out = true;
      observer.process->Kill();
      loop.QuitNow();
    });
    loop.Run();
    EXPECT_FALSE(timed_out);
    EXPECT_EQ(1, observer.exits);
    EXPECT_EQ(expected_code, observer.return_code);
    EXPECT_EQ(expected_threads, observer.starts);
    EXPECT_EQ(expected_threads - observer.execs * (std::string(mode) == "worker-exec"),
              observer.thread_exits);
    EXPECT_EQ(expected_children, observer.children.size());
    for (const auto& child : observer.children) {
      EXPECT_EQ(1, child->exits);
      EXPECT_EQ(7, child->return_code);
    }
    int status;
    EXPECT_EQ(-1, waitpid(pid, &status, WNOHANG));
    EXPECT_EQ(ECHILD, errno);
  }
  void RunSharedImageHandoff(const char* mode, int expected_code = 7) {
    struct Observer : ProcessObserver {
      using ProcessObserver::ProcessObserver;
      void OnProcessLeaderChanged(uint64_t previous, std::optional<int64_t> code) override {
        old_pid = previous;
        exit_code = code;
        EXPECT_EQ(0, kill(process->GetKoid(), SIGUSR1));
      }
      uint64_t old_pid = 0;
      std::optional<int64_t> exit_code;
    };
    Observer observer(loop);
    LinuxBinaryLauncher launcher;
    ASSERT_TRUE(launcher.Setup({LINUX_LIFECYCLE_INFERIOR, mode}).ok());
    observer.process = launcher.GetProcess();
    ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
    auto original = observer.process->GetKoid();
    ChildGuard cleanup(original);
    ASSERT_TRUE(launcher.Start().ok());
    bool timed_out = false;
    loop.PostTimer(FROM_HERE, 3000, [&] {
      timed_out = true;
      loop.QuitNow();
    });
    loop.Run();
    ASSERT_FALSE(timed_out);
    EXPECT_EQ(original, observer.old_pid);
    EXPECT_NE(original, observer.process->GetKoid());
    EXPECT_EQ(7, observer.return_code);
    EXPECT_EQ(1, observer.starts);
    if (std::string_view(mode) == "clone-vm-parent-exec") {
      EXPECT_FALSE(observer.exit_code);
      ASSERT_EQ(1u, observer.children.size());
      auto& exec = *observer.children.front();
      EXPECT_EQ(original, exec.process->GetKoid());
      if (!exec.exits) {
        exec.quit_on_exit = true;
        loop.Run();
      }
      ASSERT_FALSE(timed_out);
      EXPECT_EQ(7, exec.return_code);
    } else {
      EXPECT_EQ(expected_code, observer.exit_code);
      EXPECT_TRUE(observer.children.empty());
    }
    if (std::string_view(mode) == "clone-vm-parent-vfork") {
      EXPECT_EQ(1, observer.vfork_starts);
      EXPECT_EQ(1, observer.vfork_finishes);
    }
  }
  debug::MessageLoopLinux loop;
};

TEST_F(LinuxTaskTest, VforkExec) { RunInferior("vfork", 0, 1); }
TEST_F(LinuxTaskTest, VforkExit) { RunInferior("vfork-exit"); }
TEST_F(LinuxTaskTest, LeaderExec) { RunInferior("exec", 2); }
TEST_F(LinuxTaskTest, WorkerExec) { RunInferior("worker-exec", 3); }

TEST_F(LinuxTaskTest, CloneAndFinalReap) {
  struct Observer : ProcessObserver {
    using ProcessObserver::ProcessObserver;
    std::unique_ptr<ProcessHandle> retained;

    void OnThreadStarting(std::unique_ptr<ExceptionHandle> exception) override {
      if (!retained) {
        retained = exception->GetProcessHandle();
        ASSERT_TRUE(retained);
        EXPECT_EQ(process->GetKoid(), retained->GetKoid());
        EXPECT_FALSE(retained->IsAttached());
        EXPECT_TRUE(retained->Attach(this, {}).has_error());
      }
      ProcessObserver::OnThreadStarting(std::move(exception));
    }
    void OnThreadExiting(std::unique_ptr<ExceptionHandle> exception) override {
      EXPECT_EQ(process->GetKoid(), exception->GetPid());
      EXPECT_NE(exception->GetTid(), exception->GetPid());
      auto handle = exception->GetProcessHandle();
      ASSERT_TRUE(handle);
      EXPECT_EQ(process->GetKoid(), handle->GetKoid());
      EXPECT_EQ(-1, handle->GetReturnCode());
      ProcessObserver::OnThreadExiting(std::move(exception));
    }
  } observer(loop);

  RunInferior(observer, "threads", 2);
  observer.process.reset();
  ASSERT_TRUE(observer.retained);
  EXPECT_EQ(7, observer.retained->GetReturnCode());
}
TEST_F(LinuxTaskTest, LeaderExitWaitsForWorker) { RunInferior("leader-exit", 1); }
TEST_F(LinuxTaskTest, CloneProcessUsesItsOwnTgid) { RunInferior("clone-process", 0, 1); }
TEST_F(LinuxTaskTest, SharedVmCloneRunsInParentTarget) { RunInferior("clone-vm", 1); }
TEST_F(LinuxTaskTest, KillReapsSharedVmClone) {
  struct Observer : ProcessObserver {
    using ProcessObserver::ProcessObserver;
    void OnThreadStarting(std::unique_ptr<ExceptionHandle> exception) override {
      ProcessObserver::OnThreadStarting(std::move(exception));
      ASSERT_TRUE(process->Kill().ok());
    }
  } observer(loop);
  RunInferior(observer, "clone-vm-parent-exit", 1, 0, 128 + SIGKILL);
}
TEST_F(LinuxTaskTest, SharedVmCloneExecStartsProcess) { RunInferior("clone-vm-exec", 1, 1); }
TEST_F(LinuxTaskTest, SharedImageSurvivesParentExec) {
  RunSharedImageHandoff("clone-vm-parent-exec");
}
TEST_F(LinuxTaskTest, SharedImageSurvivesParentExit) {
  RunSharedImageHandoff("clone-vm-parent-exit");
}
TEST_F(LinuxTaskTest, SharedImageSurvivesParentExitDuringVfork) {
  RunSharedImageHandoff("clone-vm-parent-vfork", 128 + SIGKILL);
}
TEST_F(LinuxTaskTest, ForkCollectsInitialStop) { RunInferior("fork", 0, 1); }
TEST_F(LinuxTaskTest, GroupStopAndContinue) { RunInferior("group-stop"); }
TEST_F(LinuxTaskTest, ForwardSignal) { RunInferior("signal"); }
TEST_F(LinuxTaskTest, ForwardProgramTraps) { RunInferior("trap"); }

TEST_F(LinuxTaskTest, MissingLaunchInput) {
  LinuxBinaryLauncher launcher({.stdin_path = "/dev/null/missing"});
  auto status = launcher.Setup({LINUX_LIFECYCLE_INFERIOR, "output"});
  ASSERT_TRUE(status.has_error());
  EXPECT_NE(std::string::npos, status.message().find("/dev/null/missing"));
}

TEST_F(LinuxTaskTest, ExceptionStrategySettings) {
  using Strategy = debug_ipc::ExceptionStrategy;
  using Type = debug_ipc::ExceptionType;
  DebugAgent agent(std::make_unique<LinuxSystemInterface>());
  RemoteAPI& api = agent;
  debug_ipc::UpdateGlobalSettingsRequest request;
  debug_ipc::UpdateGlobalSettingsReply reply;
  api.OnUpdateGlobalSettings(request, &reply);
  EXPECT_TRUE(reply.status.ok());
  request.exception_strategies.push_back({Type::kGeneral, Strategy::kFirstChance});
  api.OnUpdateGlobalSettings(request, &reply);
  EXPECT_TRUE(reply.status.ok());
  request.exception_strategies.push_back({Type::kPageFault, Strategy::kSecondChance});
  api.OnUpdateGlobalSettings(request, &reply);
  EXPECT_EQ(debug::Status::kNotSupported, reply.status.type());
  EXPECT_EQ(Strategy::kFirstChance, agent.GetExceptionStrategy(Type::kPageFault));
  EXPECT_EQ(Strategy::kFirstChance, agent.GetExceptionStrategy(Type::kGeneral));
}

TEST_F(LinuxTaskTest, UnattachedSuspensionIsNotKernelStop) {
  auto task = fxl::MakeRefCounted<LinuxTask>(getpid());
  LinuxThreadHandle thread(task);
  auto token = thread.Suspend();
  EXPECT_FALSE(thread.WaitForSuspension(TickTimePoint::max()));
  EXPECT_TRUE(task->last_error().has_error());
}

TEST_F(LinuxTaskTest, ModuleInspectionReportsFailedStop) {
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    for (;;)
      pause();
  }
  ChildGuard cleanup(pid);
  // Simulate lost ptrace ownership while the child is still alive.
  auto task = fxl::MakeRefCounted<LinuxTask>(pid, true);
  LinuxProcessHandle process(task);
  auto forget = fit::defer([&] { task->Forget(); });
  auto modules = process.GetModules();
  ASSERT_TRUE(modules.has_error());
  EXPECT_NE(std::string::npos, modules.err().message().find("Cannot stop thread"));
}

TEST_F(LinuxTaskTest, StepOverWithExitingPeer) {
  // Leave the exit status available to the agent. A zombie can't service a ptrace interrupt.
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0)
    _exit(0);
  ChildGuard cleanup(pid);
  siginfo_t info{};
  ASSERT_EQ(0, waitid(P_PID, pid, &info, WEXITED | WNOWAIT));

  MockDebugAgentHarness harness;
  MockProcess* process = harness.AddProcess(1234);
  MockThread* stepping = process->AddThread(1);
  auto peer = fxl::MakeRefCounted<LinuxTask>(pid, true);
  process->InjectThreadForTest(std::make_unique<DebuggedThread>(
      harness.debug_agent(), process, std::make_unique<LinuxThreadHandle>(peer)));
  constexpr uint64_t kAddress = 0x1234;
  process->mock_process_handle().mock_memory().AddMemory(
      kAddress, std::vector<uint8_t>(arch::kBreakInstructionSize, 0x90));
  ASSERT_TRUE(harness.AddOrChangeBreakpoint(1, process->koid(), kAddress).ok());
  auto& breakpoint = *process->software_breakpoints().at(kAddress);
  breakpoint.BeginStepOver(stepping);
  ASSERT_TRUE(stepping->stepping_over_breakpoint());
  EXPECT_FALSE(stepping->is_client_suspended());
  EXPECT_FALSE(breakpoint.Installed(0));
  EXPECT_TRUE(peer->is_exiting());
  EXPECT_FALSE(peer->is_suspended());

  ASSERT_TRUE(peer->Detach().ok());
  EXPECT_FALSE(peer->is_attached());
  loop.RunUntilNoTasks();
  int status;
  EXPECT_EQ(-1, waitpid(pid, &status, WNOHANG));
  EXPECT_EQ(ECHILD, errno);
  ProcessHandleObserver& observer = *process;
  observer.OnThreadExiting(std::make_unique<MockExceptionHandle>(pid));
  EXPECT_FALSE(process->GetThread(pid));
  breakpoint.EndStepOver(stepping);
  EXPECT_TRUE(breakpoint.Installed(0));
  EXPECT_TRUE(breakpoint.CurrentlySuspendedThreads().empty());
  EXPECT_TRUE(process->step_over_queue().empty());
}

TEST_F(LinuxTaskTest, AttachExistingWorkersAndRegisters) {
  int ready[2], release[2];
  ASSERT_EQ(0, pipe(ready));
  ASSERT_EQ(0, pipe(release));
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    close(ready[0]);
    close(release[1]);
    auto worker = [&] {
      char byte = 0;
      write(ready[1], &byte, 1);
      read(release[0], &byte, 1);
    };
    std::thread first(worker), second(worker);
    first.join();
    second.join();
    _exit(7);
  }
  ChildGuard cleanup(pid);
  close(ready[1]);
  close(release[0]);
  char bytes[2];
  ASSERT_EQ(1, read(ready[0], bytes, 1));
  ASSERT_EQ(1, read(ready[0], bytes, 1));
  close(ready[0]);
  {
    ProcessObserver observer(loop);
    observer.process = std::make_unique<LinuxProcessHandle>(fxl::MakeRefCounted<LinuxTask>(pid));
    std::vector<std::unique_ptr<SuspendHandle>> stops;
    ProcessHandle::AttachConfig config;
    config.initial_stops = &stops;
    ASSERT_TRUE(observer.process->Attach(&observer, config).ok());
    ASSERT_EQ(3u, stops.size());
    auto threads = observer.process->GetChildThreads();
    ASSERT_EQ(3u, threads.size());
    for (const auto& thread : threads) {
      EXPECT_EQ(std::to_string(getpid()), linux::GetStatus(thread->GetKoid())["TracerPid"]);
      ASSERT_TRUE(thread->WaitForSuspension(TickTimePoint::max()));
      auto regs = thread->GetGeneralRegisters();
      ASSERT_TRUE(regs);
#if defined(__aarch64__)
      constexpr auto scratch = debug::RegisterID::kARMv8_x19;
#else
      constexpr auto scratch = debug::RegisterID::kX64_r15;
#endif
      auto original = regs->GetRegister(scratch).value();
      auto written = thread->WriteRegisters({debug::RegisterValue(scratch, uint64_t{12345})});
      ASSERT_TRUE(written.ok()) << written.err().message();
      EXPECT_FALSE(written.value().empty());
      EXPECT_EQ(12345u, thread->GetGeneralRegisters()->GetRegister(scratch).value());
      EXPECT_TRUE(thread->WriteRegisters({debug::RegisterValue(scratch, uint64_t{original})}).ok());
#if defined(__aarch64__)
      using ID = debug::RegisterID;
      EXPECT_NE(0u, regs->GetRegister(ID::kARMv8_tpidr).value());
      CheckHardwareSlotCount(thread->GetKoid(), NT_ARM_HW_BREAK, arch::GetHardwareBreakpointCount());
      CheckHardwareSlotCount(thread->GetKoid(), NT_ARM_HW_WATCH, arch::GetHardwareWatchpointCount());
      auto bank = thread->GetDebugRegisters();
      // Two disjoint byte ranges can share the same hardware-aligned address.
      if (bank && bank->GetNativeRegisters().hw_wps_count >= 2) {
        auto base = regs->sp() & ~uint64_t{7};
        debug::AddressRange low(base + 1, base + 2), high(base + 6, base + 7);
        ASSERT_TRUE(thread->InstallWatchpoint(debug_ipc::BreakpointType::kWrite, low));
        ASSERT_TRUE(thread->InstallWatchpoint(debug_ipc::BreakpointType::kWrite, high));
        auto both = thread->GetDebugRegisters();
        ASSERT_TRUE(both);
        both->GetNativeRegisters().far = low.begin() | (uint64_t{0xab} << 56);
        auto tagged_hit = both->DecodeHitWatchpoint();
        ASSERT_TRUE(tagged_hit);
        EXPECT_EQ(low, tagged_hit->range);
        ASSERT_TRUE(thread->UninstallWatchpoint(low));
        auto active = thread->GetDebugRegisters();
        ASSERT_TRUE(active);
        active->GetNativeRegisters().far = high.begin();
        auto hit = active->DecodeHitWatchpoint();
        ASSERT_TRUE(hit);
        EXPECT_EQ(high, hit->range);
        ASSERT_TRUE(thread->UninstallWatchpoint(high));
      }
      auto vectors = thread->ReadRegisters({debug::RegisterCategory::kVector});
      auto saved = debug::GetRegisterData(vectors, ID::kARMv8_v1);
      ASSERT_EQ(16u, saved.size());
      std::vector<uint8_t> pattern(16, 0xa5);
      auto edited = thread->WriteRegisters({{ID::kARMv8_v1, pattern}});
      ASSERT_TRUE(edited.ok()) << edited.err().message();
      EXPECT_TRUE(
          std::ranges::equal(pattern, debug::GetRegisterData(edited.value(), ID::kARMv8_v1)));
      ASSERT_TRUE(thread->WriteRegisters({{ID::kARMv8_v1, {saved.begin(), saved.end()}}}).ok());
#else
      auto unsupported = thread->WriteRegisters(
          {debug::RegisterValue(debug::RegisterID::kX64_mxcsr, uint64_t{0})});
      ASSERT_TRUE(unsupported.has_error());
      EXPECT_EQ("The mxcsr register needs a 4-byte value.", unsupported.err().message());
#endif
    }
    stops.clear();
    observer.process->Detach();
    for (const auto& thread : threads)
      EXPECT_EQ("0", linux::GetStatus(thread->GetKoid())["TracerPid"]);
  }
  close(release[1]);
  int status;
  ASSERT_EQ(pid, waitpid(pid, &status, 0));
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(7, WEXITSTATUS(status));
}

#if defined(__x86_64__)
// A forked child has this variable at the same address as the test.
volatile uint64_t g_watched_variable = 0;

// Returns the debug registers of the thread by ID.
std::map<debug::RegisterID, uint64_t> ReadDebugRegisterValues(const ThreadHandle& thread) {
  std::map<debug::RegisterID, uint64_t> result;
  for (const auto& value : thread.ReadRegisters({debug::RegisterCategory::kDebug}))
    result[value.id] = value.GetValue();
  return result;
}

TEST_F(LinuxTaskTest, DebugRegisters) {
  // The child writes the watched variable after the test detaches and releases it.
  int ready[2], release[2];
  ASSERT_EQ(0, pipe(ready));
  ASSERT_EQ(0, pipe(release));
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    close(ready[0]);
    close(release[1]);
    // The test releases the child by closing the pipe.
    char byte = 0;
    if (write(ready[1], &byte, 1) != 1 || read(release[0], &byte, 1) != 0)
      _exit(1);
    g_watched_variable = 1;
    _exit(7);
  }
  ChildGuard cleanup(pid);
  close(ready[1]);
  close(release[0]);
  char byte;
  ASSERT_EQ(1, read(ready[0], &byte, 1));
  close(ready[0]);

  const uint64_t address = reinterpret_cast<uint64_t>(&g_watched_variable);
  // Slot 0 is enabled for writes of 8 bytes.
  constexpr uint64_t kWriteWatch8 = 0x1 | (0b01 << 16) | (0b10 << 18);
  {
    ProcessObserver observer(loop);
    observer.process = std::make_unique<LinuxProcessHandle>(fxl::MakeRefCounted<LinuxTask>(pid));
    ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
    auto threads = observer.process->GetChildThreads();
    ASSERT_EQ(1u, threads.size());
    ThreadHandle& thread = *threads[0];
    {
      auto token = thread.Suspend();
      ASSERT_TRUE(thread.WaitForSuspension(TickTimePoint::max()));

      std::map<debug::RegisterID, uint64_t> regs = ReadDebugRegisterValues(thread);
      EXPECT_EQ(6u, regs.size());
      EXPECT_EQ(0u, regs[debug::RegisterID::kX64_dr0]);
      EXPECT_EQ(0u, regs[debug::RegisterID::kX64_dr7]);

      auto written =
          thread.WriteRegisters({debug::RegisterValue(debug::RegisterID::kX64_dr0, address),
                                 debug::RegisterValue(debug::RegisterID::kX64_dr7, kWriteWatch8)});
      ASSERT_TRUE(written.ok()) << written.err().message();
      EXPECT_EQ(6u, written.value().size());
      regs = ReadDebugRegisterValues(thread);
      EXPECT_EQ(address, regs[debug::RegisterID::kX64_dr0]);
      EXPECT_EQ(kWriteWatch8, regs[debug::RegisterID::kX64_dr7]);

      // An enabled slot can move to another aligned address.
      written =
          thread.WriteRegisters({debug::RegisterValue(debug::RegisterID::kX64_dr0, address + 8)});
      ASSERT_TRUE(written.ok()) << written.err().message();
      EXPECT_EQ(address + 8, ReadDebugRegisterValues(thread)[debug::RegisterID::kX64_dr0]);
      ASSERT_TRUE(
          thread.WriteRegisters({debug::RegisterValue(debug::RegisterID::kX64_dr0, address)}).ok());

      // Invalid writes fail and don't change the registers.
      auto failed =
          thread.WriteRegisters({debug::RegisterValue(debug::RegisterID::kX64_dr0, address + 1)});
      ASSERT_TRUE(failed.has_error());
      EXPECT_EQ(fxl::StringPrintf("DR0 = 0x%" PRIx64
                                  " isn't aligned to the 8-byte length that DR7 sets for slot 0.",
                                  address + 1),
                failed.err().message());

      constexpr uint64_t kKernelAddress = 0xffff800000000000;
      failed = thread.WriteRegisters(
          {debug::RegisterValue(debug::RegisterID::kX64_dr1, kKernelAddress)});
      ASSERT_TRUE(failed.has_error());
      EXPECT_EQ("DR1 = 0xffff800000000000 isn't a user-space address.", failed.err().message());

      failed =
          thread.WriteRegisters({debug::RegisterValue(debug::RegisterID::kX64_dr2, uint32_t{0})});
      ASSERT_TRUE(failed.has_error());
      EXPECT_EQ("The dr2 register needs an 8-byte value.", failed.err().message());

      regs = ReadDebugRegisterValues(thread);
      EXPECT_EQ(address, regs[debug::RegisterID::kX64_dr0]);
      EXPECT_EQ(0u, regs[debug::RegisterID::kX64_dr1]);
      EXPECT_EQ(kWriteWatch8, regs[debug::RegisterID::kX64_dr7]);

      // Lose the kernel stop while keeping the agent token. The register read
      // must fail and a retry at the next stop must still restore DR7.
      ASSERT_EQ(0, ptrace(PTRACE_CONT, pid, nullptr, nullptr));
      auto error = observer.process->Detach();
      EXPECT_EQ("Could not read debug registers for detach.", error.message());
      EXPECT_TRUE(observer.process->IsAttached());
      ASSERT_EQ(0, ptrace(PTRACE_INTERRUPT, pid, nullptr, nullptr));
      int stopped;
      ASSERT_EQ(pid, waitpid(pid, &stopped, __WALL));
      ASSERT_TRUE(WIFSTOPPED(stopped));
    }

    // The detach restores the debug registers. Otherwise, the write of the child stops it with
    // SIGTRAP and no tracer.
    ASSERT_TRUE(observer.process->Detach().ok());
  }
  close(release[1]);
  int status;
  ASSERT_EQ(pid, waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status)) << "The child stopped with signal " << WTERMSIG(status);
  EXPECT_EQ(7, WEXITSTATUS(status));
}

TEST_F(LinuxTaskTest, FloatingPointRegisters) {
  // The child has three threads that wait for the test.
  int ready[2], release[2];
  ASSERT_EQ(0, pipe(ready));
  ASSERT_EQ(0, pipe(release));
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    close(ready[0]);
    close(release[1]);
    auto worker = [&] {
      char byte = 0;
      write(ready[1], &byte, 1);
      read(release[0], &byte, 1);
    };
    std::thread first(worker), second(worker);
    first.join();
    second.join();
    _exit(7);
  }
  ChildGuard cleanup(pid);
  close(ready[1]);
  close(release[0]);
  char bytes[2];
  ASSERT_EQ(1, read(ready[0], bytes, 1));
  ASSERT_EQ(1, read(ready[0], bytes, 1));
  close(ready[0]);

  // 7.5 in the x87 format, in a 16-byte slot.
  const uint8_t kSevenPointFive[16] = {0, 0, 0, 0, 0, 0, 0, 0xf0, 0x01, 0x40};
  {
    ProcessObserver observer(loop);
    observer.process = std::make_unique<LinuxProcessHandle>(fxl::MakeRefCounted<LinuxTask>(pid));
    ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
    auto threads = observer.process->GetChildThreads();
    ASSERT_EQ(3u, threads.size());
    std::vector<std::unique_ptr<SuspendHandle>> tokens;
    std::vector<user_fpregs_struct> originals;
    for (const auto& thread : threads) {
      tokens.push_back(thread->Suspend());
      ASSERT_TRUE(thread->WaitForSuspension(TickTimePoint::max()));
      std::optional<user_fpregs_struct> original =
          linux::ReadFloatingPointRegisters(thread->GetKoid());
      ASSERT_TRUE(original);
      originals.push_back(*original);
    }

    for (size_t i = 0; i < threads.size(); i++) {
      ThreadHandle& thread = *threads[i];
      const user_fpregs_struct* original = &originals[i];

      // The registers have the widths that Fuchsia reports.
      std::map<debug::RegisterID, size_t> sizes;
      for (const auto& value : thread.ReadRegisters({debug::RegisterCategory::kFloatingPoint}))
        sizes[value.id] = value.data.size();
      EXPECT_EQ(14u, sizes.size());
      EXPECT_EQ(2u, sizes[debug::RegisterID::kX64_fcw]);
      EXPECT_EQ(1u, sizes[debug::RegisterID::kX64_ftw]);
      EXPECT_EQ(8u, sizes[debug::RegisterID::kX64_fip]);
      EXPECT_EQ(16u, sizes[debug::RegisterID::kX64_st7]);

      // Exercise the native vector width and the low XMM alias on each stopped thread.
      using ID = debug::RegisterID;
      auto vectors = thread.ReadRegisters({debug::RegisterCategory::kVector});
      auto saved = debug::GetRegisterData(vectors, ID::kX64_zmm1);
      ASSERT_TRUE(saved.size() == 16 || saved.size() == 32 || saved.size() == 64);
      std::vector<uint8_t> pattern(saved.size(), 0x30 + i);
      ASSERT_TRUE(thread.WriteRegisters({{ID::kX64_zmm1, pattern}}).ok());
      std::vector<uint8_t> low(16, 0x80 + i);
      uint32_t mxcsr = original->mxcsr ^ (1u << 13);  // Change the rounding mode.
      auto edited = thread.WriteRegisters({{ID::kX64_xmm1, low},
                                           {ID::kX64_mxcsr, mxcsr},
                                           {ID::kX64_fcw, static_cast<uint16_t>(original->cwd)}});
      ASSERT_TRUE(edited.ok()) << edited.err().message();
      std::copy(low.begin(), low.end(), pattern.begin());
      EXPECT_TRUE(
          std::ranges::equal(pattern, debug::GetRegisterData(edited.value(), ID::kX64_zmm1)));
      auto native = linux::ReadFloatingPointRegisters(thread.GetKoid());
      ASSERT_TRUE(native);
      EXPECT_EQ(mxcsr, native->mxcsr);
      EXPECT_EQ(0, memcmp(low.data(), &native->xmm_space[4], low.size()));
      ASSERT_TRUE(thread
                      .WriteRegisters({{ID::kX64_zmm1, {saved.begin(), saved.end()}},
                                       {ID::kX64_mxcsr, original->mxcsr}})
                      .ok());

      // Each thread gets different values.
      uint16_t fcw = static_cast<uint16_t>(0x27f + i);
      uint8_t ftw = static_cast<uint8_t>(0x80 >> i);
      std::vector<uint8_t> st_slot(std::begin(kSevenPointFive), std::end(kSevenPointFive));
      st_slot[10] = 0xff;  // Bytes after the first 10 are reserved and aren't written.
      auto written =
          thread.WriteRegisters({debug::RegisterValue(debug::RegisterID::kX64_fcw, fcw),
                                 debug::RegisterValue(debug::RegisterID::kX64_ftw, ftw),
                                 debug::RegisterValue(debug::RegisterID::kX64_st1, st_slot)});
      ASSERT_TRUE(written.ok()) << written.err().message();
      EXPECT_EQ(14u, written.value().size());

      std::optional<user_fpregs_struct> changed =
          linux::ReadFloatingPointRegisters(thread.GetKoid());
      ASSERT_TRUE(changed);
      EXPECT_EQ(fcw, changed->cwd);
      EXPECT_EQ(ftw, changed->ftw & 0xff);
      EXPECT_EQ(original->ftw & 0xff00, changed->ftw & 0xff00);
      EXPECT_EQ(0, memcmp(kSevenPointFive, &changed->st_space[4], 10));
      EXPECT_EQ(0, memcmp(reinterpret_cast<const uint8_t*>(&original->st_space[4]) + 10,
                          reinterpret_cast<const uint8_t*>(&changed->st_space[4]) + 10, 6));

      // Other state doesn't change.
      EXPECT_EQ(original->swd, changed->swd);
      EXPECT_EQ(original->mxcsr, changed->mxcsr);
      EXPECT_EQ(0, memcmp(original->st_space, changed->st_space, 16));
      EXPECT_EQ(0, memcmp(original->xmm_space, changed->xmm_space, sizeof(original->xmm_space)));

      // Invalid writes fail and change nothing.
      auto failed =
          thread.WriteRegisters({debug::RegisterValue(debug::RegisterID::kX64_fcw, uint8_t{0}),
                                 debug::RegisterValue(debug::RegisterID::kX64_fsw, uint16_t{0})});
      ASSERT_TRUE(failed.has_error());
      EXPECT_EQ("The fcw register needs a 2-byte value.", failed.err().message());
      failed = thread.WriteRegisters(
          {debug::RegisterValue(debug::RegisterID::kX64_st0, std::vector<uint8_t>(10))});
      ASSERT_TRUE(failed.has_error());
      EXPECT_EQ("The st0 register needs a 16-byte value.", failed.err().message());
      EXPECT_EQ(fcw, linux::ReadFloatingPointRegisters(thread.GetKoid())->cwd);

      // An invalid debug register in the same request leaves the valid FCW change unwritten.
      constexpr uint64_t kIoAccessDr7 = 0x1 | (0b10 << 16);
      failed = thread.WriteRegisters(
          {debug::RegisterValue(debug::RegisterID::kX64_fcw, uint16_t{0x037f}),
           debug::RegisterValue(debug::RegisterID::kX64_dr7, kIoAccessDr7)});
      ASSERT_TRUE(failed.has_error());
      EXPECT_EQ("DR7 enables slot 0 for I/O access, which isn't supported.",
                failed.err().message());
      EXPECT_EQ(fcw, linux::ReadFloatingPointRegisters(thread.GetKoid())->cwd);
      EXPECT_EQ(0u, ReadDebugRegisterValues(thread)[debug::RegisterID::kX64_dr7]);
    }

    // Each thread kept its own values. Then restore the original state.
    for (size_t i = 0; i < threads.size(); i++) {
      std::optional<user_fpregs_struct> regs =
          linux::ReadFloatingPointRegisters(threads[i]->GetKoid());
      ASSERT_TRUE(regs);
      EXPECT_EQ(0x27f + i, regs->cwd);
      ASSERT_TRUE(linux::WriteFloatingPointRegisters(threads[i]->GetKoid(), originals[i]).ok());
    }
    tokens.clear();
    observer.process->Detach();
  }
  close(release[1]);
  int status;
  ASSERT_EQ(pid, waitpid(pid, &status, 0));
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(7, WEXITSTATUS(status));
}

#endif

TEST_F(LinuxTaskTest, PtraceReadsProtectedMemory) {
  size_t page_size = getpagesize();
  void* mapping =
      mmap(nullptr, page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(MAP_FAILED, mapping);
  memset(mapping, 0x5a, page_size);
  int ready[2];
  ASSERT_EQ(0, pipe(ready));
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (!pid) {
    close(ready[0]);
    mprotect(mapping, page_size, PROT_NONE);
    char byte = 0;
    write(ready[1], &byte, 1);
    for (;;)
      pause();
  }
  ChildGuard cleanup(pid);
  close(ready[1]);
  char ready_byte;
  ASSERT_EQ(1, read(ready[0], &ready_byte, 1));
  close(ready[0]);
  {
    ProcessObserver observer(loop);
    observer.process = std::make_unique<LinuxProcessHandle>(fxl::MakeRefCounted<LinuxTask>(pid));
    ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
    uint8_t data[13]{};
    size_t actual = 0;
    EXPECT_TRUE(
        observer.process
            ->ReadMemory(reinterpret_cast<uintptr_t>(mapping) + 3, data, sizeof(data), &actual)
            .ok());
    EXPECT_EQ(sizeof(data), actual);
    for (auto value : data)
      EXPECT_EQ(0x5a, value);
    observer.process->Kill();
    loop.Run();
    EXPECT_EQ(137, observer.return_code);
  }
  munmap(mapping, page_size);
}

TEST_F(LinuxTaskTest, DetachInvalidatesDeferredStopAndPreservesSignal) {
  int ready[2];
  ASSERT_EQ(0, pipe(ready));
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (!pid) {
    close(ready[0]);
    signal(SIGUSR1, [](int) { _exit(7); });
    char byte = 0;
    write(ready[1], &byte, 1);
    for (;;)
      pause();
  }
  ChildGuard cleanup(pid);
  close(ready[1]);
  char byte;
  ASSERT_EQ(1, read(ready[0], &byte, 1));
  close(ready[0]);
  ProcessObserver observer(loop);
  observer.process = std::make_unique<LinuxProcessHandle>(fxl::MakeRefCounted<LinuxTask>(pid));
  ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
  ASSERT_EQ(0, kill(pid, SIGUSR1));
  siginfo_t pending{};
  ASSERT_EQ(0, waitid(P_PID, pid, &pending, WSTOPPED | WNOWAIT | __WALL));
  auto threads = observer.process->GetChildThreads();
  auto stop = threads.front()->Suspend();
  ASSERT_TRUE(threads.front()->WaitForSuspension(TickTimePoint::max()));
  ASSERT_TRUE(observer.process->Detach().ok());
  observer.process.reset();
  loop.PostTask(FROM_HERE, [&] { loop.QuitNow(); });
  loop.Run();
  EXPECT_EQ(0, observer.signals);
  int status;
  ASSERT_EQ(pid, waitpid(pid, &status, 0));
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(7, WEXITSTATUS(status));
}

// Leave the stop in the kernel for Detach or the message loop to collect.
testing::AssertionResult HasPendingEvent(pid_t pid, int event) {
  siginfo_t info{};
  if (waitid(P_PID, pid, &info, WSTOPPED | WEXITED | WNOWAIT | __WALL) == -1)
    return testing::AssertionFailure() << strerror(errno);
  if (info.si_code != CLD_TRAPPED || info.si_status != (SIGTRAP | (event << 8)))
    return testing::AssertionFailure()
           << "si_code=" << info.si_code << " si_status=" << info.si_status;
  return testing::AssertionSuccess();
}

class KillObserver : public DebugAgentObserver {
 public:
  void OnNotification(const debug_ipc::NotifyProcessExiting& notify) override {
    exits.push_back(notify);
    debug::MessageLoop::Current()->QuitNow();
  }
  std::vector<debug_ipc::NotifyProcessExiting> exits;
};

TEST_F(LinuxTaskTest, KillCollectsLaunchedAndAttachedProcesses) {
  for (bool launch : {true, false}) {
    SCOPED_TRACE(launch);
    KillObserver observer;
    DebugAgent agent(std::make_unique<LinuxSystemInterface>());
    agent.AddObserver(&observer);
    fbl::unique_fd ready(eventfd(0, EFD_CLOEXEC));
    ASSERT_TRUE(ready.is_valid());
    pid_t pid;
    if (launch) {
      debug_ipc::RunBinaryReply reply;
      agent.OnRunBinary({.argv = {"/bin/sleep", "60"}}, &reply);
      ASSERT_TRUE(reply.status.ok()) << reply.status.message();
      pid = reply.process_id;
    } else {
      pid = fork();
      ASSERT_GE(pid, 0);
      if (pid == 0) {
        std::thread worker([&] {
          if (eventfd_write(ready.get(), 1))
            _exit(1);
          for (;;)
            pause();
        });
        worker.join();
        _exit(1);
      }
    }
    ChildGuard cleanup(pid);
    auto koid = static_cast<uint64_t>(pid);
    if (!launch) {
      eventfd_t value;
      ASSERT_EQ(0, eventfd_read(ready.get(), &value));
      debug_ipc::AttachReply reply;
      agent.OnAttach({.koid = koid}, &reply);
      ASSERT_TRUE(reply.status.ok()) << reply.status.message();
    }
    loop.RunUntilNoTasks();
    debug_ipc::KillReply reply;
    agent.OnKill({.process_koid = koid}, &reply);
    ASSERT_TRUE(reply.status.ok()) << reply.status.message();
    loop.PostTimer(FROM_HERE, 3000, [&] { loop.QuitNow(); });
    loop.Run();
    ASSERT_EQ(1u, observer.exits.size());
    EXPECT_EQ(koid, observer.exits[0].process_koid);
    EXPECT_EQ(128 + SIGKILL, observer.exits[0].return_code);
    EXPECT_FALSE(agent.GetDebuggedProcess(koid));
    int status;
    EXPECT_EQ(-1, waitpid(pid, &status, WNOHANG));
    EXPECT_EQ(ECHILD, errno);
  }
}

TEST_F(LinuxTaskTest, DetachRestoresPendingForkBreakpoint) {
  // Both generations inherit the same address. The parent waits until the agent
  // has patched it, then the child inspects its private copy after detach.
  static volatile arch::BreakInstructionType probe = 0x90;
  fbl::unique_fd gate(eventfd(0, EFD_CLOEXEC));
  ASSERT_TRUE(gate.is_valid());
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    eventfd_t value;
    if (eventfd_read(gate.get(), &value) != 0 || probe != arch::kBreakInstruction)
      _exit(1);
    pid_t child = fork();
    if (child == 0)
      _exit(probe == 0x90 ? 7 : 1);
    int status;
    _exit(child > 0 && waitpid(child, &status, 0) == child && WIFEXITED(status) &&
                  WEXITSTATUS(status) == 7 && probe == 0x90
              ? 7
              : 1);
  }
  ChildGuard cleanup(pid);
  DebugAgent agent(std::make_unique<LinuxSystemInterface>());
  auto koid = static_cast<uint64_t>(pid);
  debug_ipc::AttachReply attach;
  agent.OnAttach({.koid = koid}, &attach);
  ASSERT_TRUE(attach.status.ok()) << attach.status.message();
  loop.RunUntilNoTasks();
  debug_ipc::AddOrChangeBreakpointRequest request;
  request.breakpoint.id = 1;
  request.breakpoint.locations.push_back(
      {.id = {.process = koid}, .address = reinterpret_cast<uint64_t>(&probe)});
  debug_ipc::AddOrChangeBreakpointReply bp;
  agent.OnAddOrChangeBreakpoint(request, &bp);
  ASSERT_TRUE(bp.status.ok()) << bp.status.message();
  debug_ipc::ResumeReply resume;
  agent.OnResume({}, &resume);
  ASSERT_EQ(0, eventfd_write(gate.get(), 1));
  ASSERT_TRUE(HasPendingEvent(pid, PTRACE_EVENT_FORK));
#ifdef SYS_clone3
  // The child already has a private copy. Model a clone3 argument block that is
  // unreadable by the time the debugger inspects the parent's creation event.
  auto regs = linux::ReadGeneralRegisters(pid);
  ASSERT_TRUE(regs);
#if defined(__aarch64__)
  regs->regs[8] = SYS_clone3;
  regs->regs[0] = 0;
#else
  regs->orig_rax = SYS_clone3;
  regs->rdi = 0;
#endif
  ASSERT_EQ(ZX_OK, linux::WriteGeneralRegisters(pid, *regs));
#endif
  debug_ipc::DetachReply detach;
  agent.OnDetach({.koid = koid}, &detach);
  ASSERT_TRUE(detach.status.ok()) << detach.status.message();
  loop.RunUntilNoTasks();
  int status;
  ASSERT_EQ(pid, waitpid(pid, &status, 0));
  ASSERT_TRUE(WIFEXITED(status));
  EXPECT_EQ(7, WEXITSTATUS(status));
}

TEST_F(LinuxTaskTest, DetachWithPendingWorkerExec) {
  fbl::unique_fd ready(eventfd(0, EFD_CLOEXEC)), exit_leader(eventfd(0, EFD_CLOEXEC)),
      exec_worker(eventfd(0, EFD_CLOEXEC));
  ASSERT_TRUE(ready.is_valid() && exit_leader.is_valid() && exec_worker.is_valid());
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    std::thread([&] {
      eventfd_t value;
      if (eventfd_write(ready.get(), 1) == 0 && eventfd_read(exec_worker.get(), &value) == 0)
        execl(LINUX_LIFECYCLE_INFERIOR, LINUX_LIFECYCLE_INFERIOR, "stepi", nullptr);
      _exit(1);
    }).detach();
    eventfd_t value;
    if (eventfd_read(exit_leader.get(), &value) == 0)
      syscall(SYS_exit, 0);
    _exit(1);
  }
  ChildGuard cleanup(pid);
  eventfd_t value;
  ASSERT_EQ(0, eventfd_read(ready.get(), &value));
  auto leader = fxl::MakeRefCounted<LinuxTask>(pid);
  ProcessObserver observer(loop);
  observer.process = std::make_unique<LinuxProcessHandle>(leader);
  ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
  ASSERT_EQ(2u, observer.process->GetChildThreads().size());

  ASSERT_EQ(0, eventfd_write(exit_leader.get(), 1));
  ASSERT_TRUE(HasPendingEvent(pid, PTRACE_EVENT_EXIT));
  loop.RunUntilNoTasks();
  ASSERT_TRUE(leader->is_exiting());
  ASSERT_EQ(0, eventfd_write(exec_worker.get(), 1));
  ASSERT_TRUE(HasPendingEvent(pid, PTRACE_EVENT_EXEC));

  auto status = observer.process->Detach();
  ASSERT_TRUE(status.ok()) << status.message();
  EXPECT_FALSE(observer.process->IsAttached());
  loop.RunUntilNoTasks();
  ASSERT_EQ("0", linux::GetStatus(pid)["TracerPid"]);
  int result;
  ASSERT_EQ(pid, waitpid(pid, &result, 0));
  ASSERT_TRUE(WIFEXITED(result));
  EXPECT_EQ(7, WEXITSTATUS(result));
}

TEST_F(LinuxTaskTest, DetachWithPendingClone) {
  fbl::unique_fd start(eventfd(0, EFD_CLOEXEC)), finish(eventfd(0, EFD_CLOEXEC));
  ASSERT_TRUE(start.is_valid() && finish.is_valid());
  pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    eventfd_t value;
    if (eventfd_read(start.get(), &value) != 0)
      _exit(1);
    std::thread([&] {
      if (eventfd_read(finish.get(), &value) != 0)
        _exit(1);
    }).join();
    _exit(7);
  }
  ChildGuard cleanup(pid);
  ProcessObserver observer(loop);
  observer.process = std::make_unique<LinuxProcessHandle>(fxl::MakeRefCounted<LinuxTask>(pid));
  ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
  ASSERT_EQ(0, eventfd_write(start.get(), 1));
  ASSERT_TRUE(HasPendingEvent(pid, PTRACE_EVENT_CLONE));
  unsigned long tid = 0;
  ASSERT_EQ(0, ptrace(PTRACE_GETEVENTMSG, pid, nullptr, &tid));
  ASSERT_GT(tid, 0u);
  ChildGuard worker_cleanup(tid);

  auto status = observer.process->Detach();
  ASSERT_TRUE(status.ok()) << status.message();
  ASSERT_EQ("0", linux::GetStatus(pid)["TracerPid"]);
  ASSERT_EQ("0", linux::GetStatus(tid)["TracerPid"]);
  loop.RunUntilNoTasks();
  EXPECT_EQ(0, observer.starts);
  ASSERT_EQ(0, eventfd_write(finish.get(), 1));
  int result;
  ASSERT_EQ(pid, waitpid(pid, &result, 0));
  ASSERT_TRUE(WIFEXITED(result));
  EXPECT_EQ(7, WEXITSTATUS(result));
}

TEST_F(LinuxTaskTest, DetachWithPendingForkAndVfork) {
  for (auto [mode, event] :
       {std::pair{"fork", PTRACE_EVENT_FORK}, std::pair{"vfork-exit", PTRACE_EVENT_VFORK}}) {
    SCOPED_TRACE(mode);
    LinuxBinaryLauncher launcher;
    ASSERT_TRUE(launcher.Setup({LINUX_LIFECYCLE_INFERIOR, mode}).ok());
    ProcessObserver observer(loop);
    observer.process = launcher.GetProcess();
    ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
    pid_t pid = observer.process->GetKoid();
    ChildGuard cleanup(pid);
    ASSERT_TRUE(launcher.Start().ok());
    ASSERT_TRUE(HasPendingEvent(pid, event));
    unsigned long child = 0;
    ASSERT_EQ(0, ptrace(PTRACE_GETEVENTMSG, pid, nullptr, &child));
    ASSERT_GT(child, 0u);
    ChildGuard child_cleanup(child);

    auto status = observer.process->Detach();
    ASSERT_TRUE(status.ok()) << status.message();
    ASSERT_NE(std::to_string(getpid()), linux::GetStatus(child)["TracerPid"]);
    loop.RunUntilNoTasks();
    EXPECT_TRUE(observer.children.empty());
    int result;
    ASSERT_EQ(pid, waitpid(pid, &result, 0));
    ASSERT_TRUE(WIFEXITED(result));
    EXPECT_EQ(7, WEXITSTATUS(result));
  }
}

TEST_F(LinuxTaskTest, DetachReleasesSharedVmClone) {
  struct CloneObserver : ProcessObserver {
    using ProcessObserver::ProcessObserver;
    void OnThreadStarting(std::unique_ptr<ExceptionHandle> exception) override {
      held = std::move(exception);
      loop.QuitNow();
    }
    std::unique_ptr<ExceptionHandle> held;
  };
  LinuxBinaryLauncher launcher;
  ASSERT_TRUE(launcher.Setup({LINUX_LIFECYCLE_INFERIOR, "clone-vm"}).ok());
  CloneObserver observer(loop);
  observer.process = launcher.GetProcess();
  ASSERT_TRUE(observer.process->Attach(&observer, {}).ok());
  int pid = observer.process->GetKoid();
  ChildGuard cleanup(pid);
  ASSERT_TRUE(launcher.Start().ok());
  loop.PostTimer(FROM_HERE, 3000, [&] { loop.QuitNow(); });
  loop.Run();
  ASSERT_TRUE(observer.held);
  ASSERT_TRUE(observer.process->Detach().ok());
  observer.held.reset();
  int status;
  ASSERT_EQ(pid, waitpid(pid, &status, 0));
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(7, WEXITSTATUS(status));
}

TEST_F(LinuxTaskTest, AbandonedLaunchIsReaped) {
  int pid;
  {
    LinuxBinaryLauncher launcher;
    ASSERT_TRUE(launcher.Setup({LINUX_LIFECYCLE_INFERIOR, "threads"}).ok());
    pid = launcher.GetProcess()->GetKoid();
  }
  int status;
  EXPECT_EQ(-1, waitpid(pid, &status, WNOHANG));
  EXPECT_EQ(ECHILD, errno);
}

// The task that a tracer from RunOtherTracer traces.
struct TracedTask {
  pid_t process = 0;
  pid_t tid = 0;
};

// Runs in a forked tracer process. The tracer forks a child that waits, seizes one task of the
// child, and writes the child's PID and the task's TID to the file descriptor. The task is a worker
// thread when trace_worker is set and the main thread otherwise. The tracer exits when a step
// fails, so that the reader gets an end of file and doesn't wait.
[[noreturn]] void RunOtherTracer(int fd, bool trace_worker) {
  int tid_fds[2];
  if (pipe(tid_fds) != 0)
    _exit(1);
  pid_t process = fork();
  if (process == -1)
    _exit(1);
  if (process == 0) {
    // The child reports the task to trace and then waits to be killed.
    auto report_tid = [fd = tid_fds[1]] {
      pid_t tid = static_cast<pid_t>(syscall(SYS_gettid));
      if (write(fd, &tid, sizeof(tid)) != sizeof(tid))
        _exit(1);
      while (true)
        pause();
    };
    if (trace_worker) {
      std::thread(report_tid).detach();
    } else {
      report_tid();
    }
    while (true)
      pause();
  }
  close(tid_fds[1]);

  pid_t ids[2] = {process, 0};
  if (read(tid_fds[0], &ids[1], sizeof(ids[1])) != sizeof(ids[1]) ||
      ptrace(PTRACE_SEIZE, ids[1], nullptr, nullptr) != 0 ||
      write(fd, ids, sizeof(ids)) != sizeof(ids)) {
    kill(process, SIGKILL);
    _exit(1);
  }
  while (true)
    pause();
}

// Reads the IDs that RunOtherTracer writes. Returns nullopt when the tracer failed.
std::optional<TracedTask> ReadTracedTask(int fd) {
  pid_t ids[2] = {0, 0};
  if (read(fd, ids, sizeof(ids)) != sizeof(ids) || ids[0] <= 0 || ids[1] <= 0)
    return std::nullopt;
  return TracedTask{.process = ids[0], .tid = ids[1]};
}

// Attaches to a task that another process traces and checks the error message.
void ExpectOtherTracerError(bool trace_worker) {
  int fds[2];
  ASSERT_EQ(0, pipe(fds));
  pid_t tracer = fork();
  ASSERT_NE(-1, tracer);
  if (tracer == 0) {
    close(fds[0]);
    RunOtherTracer(fds[1], trace_worker);
  }
  ChildGuard tracer_guard(tracer);
  close(fds[1]);
  std::optional<TracedTask> traced = ReadTracedTask(fds[0]);
  close(fds[0]);
  ASSERT_TRUE(traced) << "The tracer process couldn't trace its child.";
  auto kill_traced = fit::defer([process = traced->process] { kill(process, SIGKILL); });

  auto task = fxl::MakeRefCounted<LinuxTask>(traced->tid);
  debug::Status status = task->Attach();
  ASSERT_TRUE(status.has_error());

  std::string expected_task =
      trace_worker ? fxl::StringPrintf("thread %d of process %d", traced->tid, traced->process)
                   : fxl::StringPrintf("process %d", traced->process);
  EXPECT_EQ(fxl::StringPrintf("Can't attach to %s: %s. Process %d already traces it.",
                              expected_task.c_str(), strerror(EPERM), tracer),
            status.message());
}

TEST_F(LinuxTaskTest, AttachReportsOtherTracer) { ExpectOtherTracerError(false); }

TEST_F(LinuxTaskTest, AttachReportsOtherTracerOfThread) { ExpectOtherTracerError(true); }

}  // namespace
}  // namespace debug_agent
