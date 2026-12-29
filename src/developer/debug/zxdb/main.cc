// Copyright 2018 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <fcntl.h>
#include <lib/fit/defer.h>
#include <signal.h>
#include <unistd.h>

#include <cstdlib>
#include <memory>
#include <optional>

#include "src/developer/debug/debug_agent/posix/eintr_wrapper.h"
#include "src/developer/debug/ipc/protocol.h"
#include "src/developer/debug/shared/buffered_fd.h"
#include "src/developer/debug/shared/logging/logging.h"
#include "src/developer/debug/shared/message_loop_poll.h"
#include "src/developer/debug/zxdb/client/analytics.h"
#include "src/developer/debug/zxdb/client/session.h"
#include "src/developer/debug/zxdb/client/setting_schema_definition.h"
#include "src/developer/debug/zxdb/common/curl.h"
#include "src/developer/debug/zxdb/console/command_line_options.h"
#include "src/developer/debug/zxdb/console/command_sequence.h"
#include "src/developer/debug/zxdb/console/console_context.h"
#include "src/developer/debug/zxdb/console/console_impl.h"
#include "src/developer/debug/zxdb/console/console_noninteractive.h"
#include "src/developer/debug/zxdb/console/fd_streamer.h"
#include "src/developer/debug/zxdb/console/script_runner.h"
#include "src/developer/debug/zxdb/console/verbs.h"
#include "src/developer/debug/zxdb/debug_adapter/server.h"
#include "src/developer/debug/zxdb/format/output_buffer.h"
#include "src/developer/debug/zxdb/local_agent.h"

#if defined(__linux__) && (defined(__x86_64__) || defined(__aarch64__))
// Indicates that we can support the local built-in debug agent on this platform.
#define SUPPORTS_LOCAL_AGENT 1
#else
#define SUPPORTS_LOCAL_AGENT 0
#endif

namespace zxdb {

namespace {

// Loads any actions specified on the command line into the vector.
Err SetupActions(const CommandLineOptions& options, std::vector<std::string>* actions) {
  if (options.core)
    actions->push_back(VerbToString(Verb::kOpenDump) + " " + *options.core);

  if (options.connect)
    actions->push_back(VerbToString(Verb::kConnect) + " " + *options.connect);

  if (options.unix_connect)
    actions->push_back(VerbToString(Verb::kConnect) + " -q -u " + *options.unix_connect);

  for (const auto& script_file : options.config_files) {
    ErrOr<std::vector<std::string>> cmds_or = ReadCommandsFromFile(script_file);
    if (cmds_or.has_error())
      return cmds_or.err();
    actions->insert(actions->end(), cmds_or.value().begin(), cmds_or.value().end());
  }

  for (const auto& attach : options.attach) {
    actions->push_back(VerbToString(Verb::kAttach) + " " + attach);
  }

  actions->insert(actions->end(), options.execute_commands.begin(), options.execute_commands.end());

  return Err();
}

void InitConsole(zxdb::Console& console) {
  // We disabled input during startup. Balance that by enabling input now.
  console.EnableInput();

  // Help text.
  OutputBuffer help;
  help.Append(Syntax::kWarning, "👉 ");
  help.Append(Syntax::kComment, "To get started, try \"status\" or \"help\".");
  console.Output(help);
}

void SetupCommandLineOptions(const CommandLineOptions& options, Session* session) {
  auto& system_settings = session->system().settings();

  if (options.debug_mode)
    system_settings.SetBool(ClientSettings::System::kDebugMode, true);
  if (options.console_mode)
    system_settings.SetString(ClientSettings::System::kConsoleMode, *options.console_mode);
  if (options.embedded_mode_context)
    system_settings.SetString(ClientSettings::System::kEmbeddedModeContext,
                              *options.embedded_mode_context);
  if (options.auto_attach_limbo)
    system_settings.SetBool(ClientSettings::System::kAutoAttachLimbo, true);
  if (options.symbol_cache)
    system_settings.SetString(ClientSettings::System::kSymbolCache, *options.symbol_cache);
  if (!options.symbol_index_files.empty())
    system_settings.SetList(ClientSettings::System::kSymbolIndexFiles, options.symbol_index_files);
  if (!options.private_symbol_servers.empty())
    system_settings.SetList(ClientSettings::System::kPrivateSymbolServers,
                            options.private_symbol_servers);
  if (!options.public_symbol_servers.empty())
    system_settings.SetList(ClientSettings::System::kPublicSymbolServers,
                            options.public_symbol_servers);
  if (!options.symbol_paths.empty())
    system_settings.SetList(ClientSettings::System::kSymbolPaths, options.symbol_paths);
  if (!options.build_id_dirs.empty())
    system_settings.SetList(ClientSettings::System::kBuildIdDirs, options.build_id_dirs);
  if (!options.ids_txts.empty())
    system_settings.SetList(ClientSettings::System::kIdsTxts, options.ids_txts);
}

}  // namespace

int ConsoleMain(int argc, const char* argv[]) {
  [[maybe_unused]] bool inherited_sigpipe_ignored = signal(SIGPIPE, SIG_IGN) == SIG_IGN;

  using ::analytics::core_dev_tools::EarlyProcessAnalyticsOptions;

  CommandLineOptions options;
  std::vector<std::string> params;
  cmdline::Status status = ParseCommandLine(argc, argv, SUPPORTS_LOCAL_AGENT, &options, &params);
  if (status.has_error()) {
    fprintf(stderr, "%s", status.error_message().c_str());
    return 1;
  }

  if (options.requested_version) {
    printf("Version: %d\n", debug_ipc::kCurrentProtocolVersion);
    return 0;
  }

  // Curl can own FD watches until GlobalCleanup. Construct the loop after the fork,
  // and keep it active until both curl and analytics have finished cleaning up.
  std::optional<debug::MessageLoopPoll> message_loop;
  fit::deferred_callback cleanup_loop;
  Curl::GlobalInit();
  auto deferred_cleanup_curl = fit::defer(Curl::GlobalCleanup);
  auto deferred_cleanup_analytics = fit::defer(Analytics::CleanUp);

  if (EarlyProcessAnalyticsOptions<Analytics>(options.analytics, options.analytics_show)) {
    return 0;
  }

  std::unique_ptr<debug::BufferedStream> local_connection;
#if SUPPORTS_LOCAL_AGENT
  // Fork before initializing the message loop or starting any threads.
  if (options.local) {
    auto result = ForkLocalAgent(inherited_sigpipe_ignored, options);
    if (!result.connection)
      return result.exit_code;
    local_connection = std::move(result.connection);
  }
#endif

  std::vector<std::string> actions;
  Err err = SetupActions(options, &actions);
  if (err.has_error()) {
    fprintf(stderr, "%s\n", err.msg().c_str());
    return 1;
  }

  auto& loop = message_loop.emplace();
  std::string error_message;
  if (!loop.Init(&error_message)) {
    fprintf(stderr, "%s", error_message.c_str());
    return 1;
  }
  cleanup_loop = fit::defer_callback([&loop] { loop.Cleanup(); });

  // This scope forces all the objects to be destroyed before the Cleanup() call which will mark the
  // message loop as not-current.
  int ret_code = 0;
  {
    if (local_connection && !local_connection->Start()) {
      fprintf(stderr, "Failed to connect to the local agent pipe.\n");
      return 1;
    }
    Session session;
    if (!params.empty())
      session.system().GetTargets().front()->SetArgs(std::move(params));

    Analytics::Init(session, options.analytics);
    session.analytics().Init(&session);
    session.analytics().ReportInvoked();

    debug::SetLogCategories({debug::LogCategory::kAll});
    SetupCommandLineOptions(options, &session);

    std::unique_ptr<Console> console;
    std::unique_ptr<DebugAdapterServer> debug_adapter;

    if (options.enable_debug_adapter) {
      int port = options.debug_adapter_port;
      console = std::make_unique<ConsoleNoninteractive>(&session);
      debug_adapter = std::make_unique<DebugAdapterServer>(console->get(), port);
      err = debug_adapter->Init();
      if (err.has_error()) {
        fprintf(stderr, "Failed to initialize debug adapter: %s\n", err.msg().c_str());

        return EXIT_FAILURE;
      }
    } else {
      if (isatty(STDIN_FILENO) && tcgetpgrp(STDIN_FILENO) != getpgrp()) {
        fprintf(stderr, "Error: This program cannot be run in the background.\n");
        return EXIT_FAILURE;
      }
      console = std::make_unique<ConsoleImpl>(&session);
    }

    // Suppress input during startup.
    // Balanced in InitConsole.
    console->DisableInput();

    // Enable streaming as soon as possible. If we're not in embedded mode, it will be disabled
    // during |InitConsoleMode| below. We do this before registering the streamers with the console
    // so that there's no flickering between here and initializing the console mode below. If the
    // program attempting to stream output through zxdb is sensitive to timing issues on the target,
    // they should be waiting for |signal_when_ready| below to start sending data through the FD.
    console->EnableStreaming();

    // This will enable output from the console if we're not in embedded mode, so we can reliably
    // use the logging macros now.
    console->Init();

    std::vector<std::unique_ptr<debug::BufferedFD>> file_streamers;
    for (auto& path : options.stream_files) {
      fbl::unique_fd fd(HANDLE_EINTR(open(path.c_str(), O_RDONLY | O_NONBLOCK)));
      if (!fd.is_valid()) {
        LOGS(Error) << "Failed to open file for streaming: " << path;
        return EXIT_FAILURE;
      }
      file_streamers.emplace_back(StreamFDToConsole(std::move(fd), console.get()));
    }

    auto on_ready = [&]() {
      // Display the first prompt to the screen
      InitConsole(*console);

      // The console is now ready for interactive input.
      if (options.signal_when_ready) {
        int rv = kill(options.signal_when_ready, SIGUSR1);
        if (rv != 0) {
          LOGS(Error) << "Failed to send SIGUSR1: " << strerror(errno);
        }
      }
    };

    // Run the actions and then initialize the console to enter interactive mode. Errors in
    // running actions should be fatal and quit the debugger.
    std::unique_ptr<ScriptRunner> script_runner;
    // The completion callback captures locals of this scope by reference. A pending command (for
    // example a "quit" y/n prompt when stdin closes) can run it from ~Console, after the loop has
    // exited and some of these locals are gone. |actions_alive| is false from then on.
    auto actions_alive = std::make_shared<bool>(true);
    auto on_actions_done = [&, actions_alive](const Err& err) {
      if (!*actions_alive) {
        return;
      }
      if (err.has_error()) {
        ret_code = 1;
        loop.QuitNow();
      } else {
        if (options.script_file) {
          script_runner = std::make_unique<ScriptRunner>(&session, console.get());
          script_runner->Run(*options.script_file, [&](bool success) {
            if (!success) {
              ret_code = 1;
              loop.QuitNow();
            } else {
              // Successful script completion.
              on_ready();
            }
          });
        } else {
          on_ready();
        }
      }
    };

    auto run_actions = [&] {
      RunCommandSequence(
          console.get(), std::move(actions),
          fxl::MakeRefCounted<ConsoleCommandContext>(console.get(), on_actions_done));
    };
    if (local_connection) {
      session.ConnectToLocalAgent(std::move(local_connection), [&](const Err& err) {
        if (err.has_error()) {
          fprintf(stderr, "Local agent handshake failed: %s\n", err.msg().c_str());
          ret_code = 1;
          loop.QuitNow();
          return;
        }
        run_actions();
      });
    } else {
      // Startup commands such as "quit" can stop the loop synchronously.
      loop.PostTask(FROM_HERE, run_actions);
    }
    loop.Run();
    *actions_alive = false;
  }

  return ret_code;
}

}  // namespace zxdb

int main(int argc, char* argv[]) { return zxdb::ConsoleMain(argc, const_cast<const char**>(argv)); }
