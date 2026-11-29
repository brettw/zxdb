// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/local_agent.h"

#include <fcntl.h>
#include <lib/syslog/cpp/macros.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <chrono>
#include <thread>

#include "src/developer/debug/debug_agent/debug_agent.h"
#include "src/developer/debug/debug_agent/linux_system_interface.h"
#include "src/developer/debug/debug_agent/posix/eintr_wrapper.h"
#include "src/developer/debug/shared/buffered_bidi_pipe.h"
#include "src/developer/debug/shared/logging/logging.h"
#include "src/developer/debug/shared/platform_message_loop.h"

namespace zxdb {

namespace {

class LocalAgentConnection final : public debug::BufferedBidiPipe {
 public:
  LocalAgentConnection(pid_t pid, fbl::unique_fd read_fd, fbl::unique_fd write_fd)
      : BufferedBidiPipe(std::move(read_fd), std::move(write_fd)), pid_(pid) {}

  ~LocalAgentConnection() override {
    // Closing the pipe lets the agent restore breakpoints and detach before it exits.
    Reset();
    // Interactive connect and disconnect also wait here on the message loop thread.
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    for (;;) {
      pid_t result = waitpid(pid_, nullptr, WNOHANG);
      if (result == pid_ || (result < 0 && errno == ECHILD))
        return;
      if (std::chrono::steady_clock::now() >= deadline)
        break;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    kill(pid_, SIGKILL);
    HANDLE_EINTR(waitpid(pid_, nullptr, 0));
  }

 private:
  pid_t pid_;
};

int RunLocalAgent(fbl::unique_fd read_pipe, fbl::unique_fd write_pipe,
                  bool inherited_sigpipe_ignored, bool debug_mode) {
  debug::SetLogCategories({debug::LogCategory::kAll});
  debug::SetDebugLogging(debug_mode);

  debug::PlatformMessageLoop message_loop;
  std::string init_error_message;
  if (!message_loop.Init(&init_error_message)) {
    FX_LOGS(ERROR) << init_error_message;
    return 1;
  }

  // The scope ensures the objects are destroyed before calling Cleanup on the MessageLoop.
  {
    // The debug agent is independent of whether it's connected or not.
    // DebugAgent::Disconnect is called by ~SocketConnection is called by ~SocketServer, so the
    // debug agent must be destructed after the SocketServer.
    // Name filters must not match this agent or the zxdb frontend that forked it. Both run the zxdb
    // executable.
    debug_agent::DebugAgentOptions options{
        .filter_excluded_koids = {static_cast<zx_koid_t>(getpid()),
                                  static_cast<zx_koid_t>(getppid())}};
    debug_agent::DebugAgent debug_agent(
        std::make_unique<debug_agent::LinuxSystemInterface>(inherited_sigpipe_ignored), options);
    auto buffer =
        std::make_unique<debug::BufferedBidiPipe>(std::move(read_pipe), std::move(write_pipe));

    debug_agent.TakeAndConnectRemoteAPIStream(std::move(buffer));
    message_loop.Run();
  }

  message_loop.Cleanup();
  return 0;
}

}  // namespace

LocalAgentResult ForkLocalAgent(bool inherited_sigpipe_ignored, bool debug_mode) {
  // Two pipes, one for each direction to communicate with the agent.
  const char kPipeError[] = "Can't create pipe to agent process.\n";
  int client_to_agent[2] = {0, 0};
  if (pipe2(client_to_agent, O_NONBLOCK | O_CLOEXEC) == -1) {
    fprintf(stderr, kPipeError);
    return {.exit_code = 1};
  }

  fbl::unique_fd client_read(client_to_agent[0]), client_write(client_to_agent[1]);
  int agent_to_client[2] = {0, 0};
  if (pipe2(agent_to_client, O_NONBLOCK | O_CLOEXEC) == -1) {
    fprintf(stderr, kPipeError);
    return {.exit_code = 1};
  }

  fbl::unique_fd agent_read(agent_to_client[0]), agent_write(agent_to_client[1]);
  pid_t child_pid = fork();
  if (child_pid == -1) {
    fprintf(stderr, "Can't fork agent process\n");
    return {.exit_code = 1};
  } else if (child_pid == 0) {
    // Run the debug agent.

    // Close the handles the frontend uses.
    client_write.reset();
    agent_read.reset();
    int exit_code = RunLocalAgent(std::move(client_read), std::move(agent_write),
                                  inherited_sigpipe_ignored, debug_mode);
    return {.exit_code = exit_code};
  }

  return {.connection = std::make_unique<LocalAgentConnection>(child_pid, std::move(agent_read),
                                                               std::move(client_write))};
}

}  // namespace zxdb
