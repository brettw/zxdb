<!--* freshness: { reviewed: '2026-10-12' } *-->

# Zxdb (`zxdb`)

`zxdb` is the host-side frontend of the Fuchsia debugger. It runs on the
developer's workstation (Linux) and talks over `debug_ipc`
([../ipc](../ipc/README.md)) to `debug_agent`
([../debug_agent](../debug_agent/README.md)) on the Fuchsia target.

## User Documentation

Read the user guide in
[//docs/development/debugger](../../../../docs/development/debugger/README.md).

## Subdirectories & Layering

Subdirectories follow a strict bottom-up dependency order (`common` <- `symbols`
<- `expr` <- `{format, client}` <- `console` <- `debug_adapter`):

- [common](./common/README.md): Layer 1 (lowest) foundational utilities (`Err`,
  `ErrOr`, `AddressRanges`, `DataExtractor`, `Curl`, `CacheDir`). Cannot depend
  on any other `zxdb` layer.
- [symbols](./symbols/README.md): Layer 2 DWARF and ELF symbol reader, indexer
  (`Index`), lazy object model (`Symbol`, `LazySymbol`, `Type`, `Function`), and
  `BuildIDIndex`.
- [expr](./expr/README.md): Layer 3 C++/Rust expression tokenizer, parser, AST
  (`ExprNode`), bytecode VM (`VmExec`), and `EvalContext` evaluation engine.
- [format](./format/README.md): Layer 4 styled output buffers (`OutputBuffer`,
  `AsyncOutputBuffer`), `FormatNode` tree rendering, and identifier/function
  formatting helpers.
- [client](./client/README.md): Layer 4 UI-independent debugger session and
  object model (`Session`, `System`, `Target`, `Process`, `Thread`, `Stack`,
  `Frame`, `Breakpoint`, `ThreadController`).
- [console](./console/README.md): Layer 5 CLI frontend, noun/verb parser,
  `ConsoleContext`, and CLI verb handlers
  ([console/commands](./console/commands/README.md)).
- [debug_adapter](./debug_adapter/README.md): Layer 6 Debug Adapter Protocol
  (DAP) server (`DebugAdapterServer`, `DebugAdapterContext`) and request
  handlers ([debug_adapter/handlers](./debug_adapter/handlers/README.md)).

## Interface

Top-level host entry points in `//src/developer/debug/zxdb` include:

- `zxdb::ConsoleMain(int argc, const char* argv[])` (`main.cc`): Host entry
  point that parses CLI flags, initializes `MessageLoopPoll` and `Session`, and
  runs the console or DAP server.
- `zxdb::ForkLocalAgent(bool inherited_sigpipe_ignored, const CommandLineOptions& options)` and `zxdb::LocalAgentResult` (`local_agent.h`,
  `local_agent.cc`): Forks a local Linux `debug_agent` over a
  `debug::BufferedBidiPipe` by default on Linux x86-64 and little-endian arm64 hosts.
- `zxdb::RunLocalAgent(read_pipe, write_pipe, inherited_sigpipe_ignored, options)`
  (`local_agent.cc`): Runs the child `debug_agent::DebugAgent` backed by
  `debug_agent::LinuxSystemInterface` on a `debug::MessageLoopPoll`.

## Invariants

Callers and entry points must preserve these invariants:

- `zxdb` targets build only on the host toolchain (`is_host`), and built-in
  local `debug_agent` support (`SUPPORTS_LOCAL_AGENT`) builds on Linux x86-64 and little-endian arm64.
- Subdirectory dependencies flow strictly upward without cycles: `common` <-
  `symbols` <- `expr` <- `{format, client}` <- `console` <- `debug_adapter`.
- In `ConsoleMain`, `debug::MessageLoopPoll` and its deferred `Cleanup()` must
  outlive `Session`, `Console`, `DebugAdapterServer`, and `BufferedBidiPipe`
  (scoped in an inner block).
- In `RunLocalAgent`, an inner scope destroys `DebugAgent` and
  `BufferedBidiPipe` before calling `message_loop.Cleanup()`.
- The `--core`, `--connect`, and `--unix-connect` flags are mutually exclusive.
- When running interactively (without `enable_debug_adapter`) on a TTY
  `STDIN_FILENO`, the process must own the foreground process group
  (`tcgetpgrp(STDIN_FILENO) == getpgrp()`) or exit with `EXIT_FAILURE`.
- In Linux local builds, `--connect`, `--unix-connect`, `--core`, and `--no-local` skip
  the local agent. Positional program arguments configure the first local target.
  Local startup commands run after the agent's hello reply sets the target platform.
- After the early fork, `Session` owns the connection to the local agent.
  Disconnecting, replacing the connection, or destroying the session closes
  the pipes and waits for the child. It kills and reaps a stuck agent after five seconds.
  Restart zxdb to start another built-in agent.
  Both communication pipes use CLOEXEC, and all failure paths release owned FDs.
- `--inferior-stdin=PATH` selects a separate input file or terminal for local launches.
- `--debug-mode` enables frontend and local-agent logs.

## Side Effects

Running `zxdb` produces these process, I/O, and network side effects:

- Ignores `SIGPIPE` process-wide via `signal(SIGPIPE, SIG_IGN)`. Captures the
  inherited disposition first and passes it to the local agent for inferior
  launches, so intentionally ignored SIGPIPE remains ignored.
- Initializes and cleans up global `libcurl` state (`Curl::GlobalInit` /
  `Curl::GlobalCleanup`) and telemetry (`Analytics::Init` /
  `Analytics::CleanUp`).
- Creates non-blocking OS pipes (`pipe2` with `O_NONBLOCK`) and calls `fork()`
  in local mode on Linux.
- Reads command sequences from `config_files` and `script_file`, and opens
  `stream_files` (`O_RDONLY | O_NONBLOCK`) to stream output to the console.
- Sends `SIGUSR1` via `kill(options.signal_when_ready, SIGUSR1)` after console
  initialization and startup commands complete.

## Verification

In the standalone repository, configure with `cmake -S . -B build -G Ninja`,
build with `cmake --build build -j 4`, and run
`ctest --test-dir build --output-on-failure`. The integrated Linux
executable `build/zxdb` starts the local agent by default. See the root `README.md`
for packages, options, and optional test fixtures.


Run these commands to build and test `zxdb`:

- Build: `cmake --build build --target zxdb`
- Test: `cmake --build build --target zxdb_tests && ./build/zxdb_tests`
