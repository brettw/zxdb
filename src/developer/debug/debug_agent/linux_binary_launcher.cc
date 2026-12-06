// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_binary_launcher.h"

#include <fcntl.h>
#include <lib/fit/defer.h>
#include <sys/ptrace.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>
#include <zircon/errors.h>

#include "src/developer/debug/debug_agent/linux_process_handle.h"
#include "src/developer/debug/debug_agent/linux_task.h"
#include "src/developer/debug/debug_agent/linux_utils.h"
#include "src/developer/debug/debug_agent/posix/dir_reader_linux.h"
#include "src/developer/debug/debug_agent/posix/eintr_wrapper.h"
#include "src/developer/debug/debug_agent/posix/file_descriptor_shuffle.h"
#include "src/developer/debug/shared/message_loop_linux.h"
#include "src/lib/fxl/strings/string_printf.h"

namespace debug_agent {

namespace {

static const rlim_t kSystemDefaultMaxFds = 8192;
static const char kFDDir[] = "/proc/self/fd";

size_t GetMaxFds() {
  rlim_t max_fds;
  struct rlimit nofile;
  if (getrlimit(RLIMIT_NOFILE, &nofile)) {
    // getrlimit failed. Take a best guess.
    max_fds = kSystemDefaultMaxFds;
  } else {
    max_fds = nofile.rlim_cur;
  }

  if (max_fds > INT_MAX)
    max_fds = INT_MAX;

  return static_cast<size_t>(max_fds);
}

void CloseSuperfluousFds() {
  // DANGER: no calls to malloc or locks are allowed from now on:
  // http://crbug.com/36678

  // Get the maximum number of FDs possible.
  size_t max_fds = GetMaxFds();

  ::linux::DirReaderLinux fd_dir(kFDDir);
  if (!fd_dir.IsValid()) {
    // Fallback case: Try every possible fd.
    for (size_t i = 0; i < max_fds; ++i) {
      const int fd = static_cast<int>(i);
      if (fd == STDIN_FILENO || fd == STDOUT_FILENO || fd == STDERR_FILENO)
        continue;
      // Since we're just trying to close anything we can find, ignore any error return values of
      // close().
      close(fd);
    }
    return;
  }

  const int dir_fd = fd_dir.fd();

  for (; fd_dir.Next();) {
    // Skip . and .. entries.
    if (fd_dir.name()[0] == '.')
      continue;

    char* endptr;
    errno = 0;
    const long int fd = strtol(fd_dir.name(), &endptr, 10);
    if (fd_dir.name()[0] == 0 || *endptr || fd < 0 || errno ||
        fd > static_cast<decltype(fd)>(std::numeric_limits<int>::max())) {
      continue;
    }
    if (fd == STDIN_FILENO || fd == STDOUT_FILENO || fd == STDERR_FILENO)
      continue;
    if (fd == dir_fd)
      continue;

    int ret = IGNORE_EINTR(close(static_cast<int>(fd)));
    FX_DCHECK(ret == 0);
  }
}

}  // namespace

LinuxBinaryLauncher::~LinuxBinaryLauncher() {
  if (!holding_initial_suspend_)
    return;
  kill(pid_, SIGKILL);
  int status;
  while (HANDLE_EINTR(waitpid(pid_, &status, __WALL)) == pid_ && WIFSTOPPED(status))
    ptrace(PTRACE_CONT, pid_, nullptr, nullptr);
  task_->terminated_ = true;
  task_->stopped_ = false;
  task_->is_attached_ = false;
  task_->DecrementSuspendCount();
}

debug::Status LinuxBinaryLauncher::Setup(const std::vector<std::string>& argv) {
  if (argv.empty())
    return debug::Status("No program specified");

  // Opening a FIFO must not block the agent. The inferior gets normal blocking reads.
  fbl::unique_fd input(HANDLE_EINTR(
      open(options_.stdin_path.c_str(), O_RDONLY | O_NOCTTY | O_NONBLOCK | O_CLOEXEC)));
  if (!input.is_valid() || fcntl(input.get(), F_SETFL, 0) == -1) {
    int error = errno;
    return debug::ErrnoStatus(
        error, fxl::StringPrintf("Cannot open inferior stdin '%s': %s", options_.stdin_path.c_str(),
                                 strerror(error)));
  }

  // Create the pipes to redirect stdout and stderr. Note: [0] = read, [1] = write
  int stdout_pipe[2] = {0, 0};
  if (pipe2(stdout_pipe, 0) != 0) {
    return debug::Status("Could not create pipe for stdout.");
  }
  int stderr_pipe[2] = {0, 0};
  if (pipe2(stderr_pipe, 0) != 0) {
    close(stdout_pipe[0]);
    close(stdout_pipe[1]);
    return debug::Status("Could not create pipe for stderr.");
  }

  int gate[2];
  if (pipe2(gate, O_CLOEXEC) == -1) {
    int error = errno;
    for (int fd : {stdout_pipe[0], stdout_pipe[1], stderr_pipe[0], stderr_pipe[1]})
      close(fd);
    return debug::ErrnoStatus(error, "Could not create launch gate.");
  }
  fbl::unique_fd gate_read(gate[0]), gate_write(gate[1]);

  // Allocate the descriptor mapping before fork.
  posix::InjectiveMultimap shuffle{{input.get(), STDIN_FILENO, false},
                                   {stdout_pipe[1], STDOUT_FILENO, false},
                                   {stderr_pipe[1], STDERR_FILENO, false}};

  // Construct the parameter array.
  std::vector<char*> ptrs;
  for (const auto& arg : argv)
    ptrs.push_back(const_cast<char*>(arg.c_str()));
  ptrs.push_back(nullptr);

  sigset_t target_mask = debug::MessageLoopLinux::Current()->original_signal_mask();
  struct sigaction pipe_action{};
  // Exec preserves ignored dispositions and resets caught signals to default.
  pipe_action.sa_handler = options_.inherited_sigpipe_ignored ? SIG_IGN : SIG_DFL;
  sigemptyset(&pipe_action.sa_mask);

  pid_ = fork();
  if (pid_ < 0) {
    int error = errno;
    for (int fd : {stdout_pipe[0], stdout_pipe[1], stderr_pipe[0], stderr_pipe[1]})
      close(fd);
    return debug::ErrnoStatus(error, "Could not fork inferior.");
  }
  if (pid_ == 0) {
    close(gate[1]);
    char ready;
    if (HANDLE_EINTR(read(gate[0], &ready, 1)) != 1)
      _exit(127);
    close(gate[0]);
    // DANGER: fork() rule: in the child, if you don't end up doing exec*(), you call _exit()
    // instead of exit(). This is because _exit() does not call any previously-registered (in the
    // parent) exit handlers, which might do things like block waiting for threads that don't even
    // exist in the child.

    if (!posix::ShuffleFileDescriptors(&shuffle))
      _exit(127);
    // An identity mapping does not call dup2 to clear close-on-exec.
    if (input.get() == STDIN_FILENO && fcntl(STDIN_FILENO, F_SETFD, 0) == -1)
      _exit(127);
    CloseSuperfluousFds();

    if (sigprocmask(SIG_SETMASK, &target_mask, nullptr) == -1 ||
        sigaction(SIGPIPE, &pipe_action, nullptr) == -1)
      _exit(127);

    // Child process. Execve returns only on failure.
    execv(argv[0].c_str(), &ptrs[0]);
    _exit(1);
  } else {
    // Close our copy of the write end of the stdio handles.
    IGNORE_EINTR(close(stdout_pipe[1]));
    IGNORE_EINTR(close(stderr_pipe[1]));

    // Make our read end of the pipes non-blocking (expected by the handle watching system).
    int flags = fcntl(stdout_pipe[0], F_GETFL);
    if (flags != -1 && (flags & O_NONBLOCK) == 0) {
      fcntl(stdout_pipe[0], F_SETFL, flags | O_NONBLOCK);
    }
    flags = fcntl(stderr_pipe[0], F_GETFL);
    if (flags != -1 && (flags & O_NONBLOCK) == 0) {
      fcntl(stderr_pipe[0], F_SETFL, flags | O_NONBLOCK);
    }

    stdio_handles_.out = OwnedStdioHandle(stdout_pipe[0]);
    stdio_handles_.err = OwnedStdioHandle(stderr_pipe[0]);
  }

  task_ = fxl::MakeRefCounted<LinuxTask>(pid_);
  bool ready = false;
  auto cleanup = fit::defer([&] {
    if (ready)
      return;
    kill(pid_, SIGKILL);
    int status;
    while (HANDLE_EINTR(waitpid(pid_, &status, __WALL)) == pid_ && WIFSTOPPED(status))
      ptrace(PTRACE_CONT, pid_, nullptr, nullptr);
    task_->Forget();
  });
  // Seize before opening the child gate. Launch and attach now use interrupt
  // stops, so a debugger pause never injects a delayed SIGSTOP into the target.
  if (auto status = task_->Attach(); status.has_error())
    return status;
  gate_read.reset();
  char byte = 0;
  if (HANDLE_EINTR(write(gate_write.get(), &byte, 1)) != 1)
    return debug::ErrnoStatus(errno, "Could not release launch gate.");
  gate_write.reset();

  int status = 0;
  if (HANDLE_EINTR(waitpid(pid_, &status, __WALL)) < 0)
    return debug::ErrnoStatus(errno, "Can't create process.");
  if (!WIFSTOPPED(status) || (status >> 16) != PTRACE_EVENT_EXEC)
    return debug::Status(fxl::StringPrintf("Can't launch '%s': no exec stop.", argv[0].c_str()));
  if (!linux::ReadGeneralRegisters(pid_))
    return debug::Status("Inferior does not provide native general registers.");
  ready = true;

  // The process is now stopped. We need to track this suspension such that later parts of the
  // initialization can use SuspendHandles without resuming the process when those go out-of-scope.
  //
  // As a result, we manually take a suspend reference count to account for the current stop.
  task_->stopped_ = true;
  task_->suspend_count_++;
  holding_initial_suspend_ = true;

  return debug::Status();
}

StdioHandles LinuxBinaryLauncher::ReleaseStdioHandles() { return std::move(stdio_handles_); }

std::unique_ptr<ProcessHandle> LinuxBinaryLauncher::GetProcess() const {
  return std::make_unique<LinuxProcessHandle>(task_);
}

debug::Status LinuxBinaryLauncher::Start() {
  // Continue from the first trap caught in Setup(). Decrement the suspend count using the official
  // Task::DecrementSuspendCount() function because we want this to actually resume the task
  // (assuming that the suspend count is going to 0).
  FX_DCHECK(holding_initial_suspend_);
  holding_initial_suspend_ = false;
  task_->DecrementSuspendCount();
  return task_->last_error();
}

}  // namespace debug_agent
