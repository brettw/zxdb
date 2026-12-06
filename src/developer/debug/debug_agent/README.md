<!--* freshness: { reviewed: '2026-10-12' } *-->

# Debug Agent (`debug_agent`)

`debug_agent` is the target-side backend stub for the Fuchsia debugger. It runs
on the target Fuchsia system (and experimentally on Linux hosts). It
communicates over `debug_ipc` ([../ipc](../ipc/README.md)) with the `zxdb`
frontend ([../zxdb](../zxdb/README.md)) on the developer's workstation.

## User Documentation

Read the debugger [setup](../../../../docs/development/debugger/running.md) and
[usage](../../../../docs/development/debugger/README.md) guides for user-facing
workflows.

## Manual Testing

Test these four workflows whenever you edit process attachment or component
starting:

- `run-component fuchsia-pkg://fuchsia.com/debug_agent#meta/debug_agent.cm` (or
  another component URL).
- `attach some_filter` when a matching process already exists.
- `attach some_filter` before a matching process starts.
- `attach 56421` to attach by numeric PID/KOID (`debug_agent` uses separate code
  paths for PID and filter attachment).

## Interface

Public headers expose these core classes and helpers:

- `debug_agent::DebugAgent` / `debug_agent::DebugAgentOptions`: Core backend
  state machine managing attached jobs, processes, breakpoints, filters, and
  `RemoteAPI` dispatch (`debug_agent.h`).
- `debug_agent::DebugAgentServer`: `fuchsia.debugger.DebugAgent` FIDL server
  that bridges FIDL requests and `FilterIterator` attachment into `DebugAgent`
  (`debug_agent_server.h`).
- `debug_agent::DebuggedJob` / `debug_agent::DebuggedJobCreateInfo`: Job
  exception channel observer that intercepts newly starting processes
  (`debugged_job.h`).
- `debug_agent::DebuggedProcess` / `debug_agent::DebuggedProcessCreateInfo`:
  Per-process state controller managing threads, memory access, module
  notifications, `stdout`/`stderr` capture, and serialized breakpoint step-over
  queues (`debugged_process.h`).
- `debug_agent::DebuggedThread`: Per-thread execution state, suspension
  ref-counting (`ClientSuspend`, `InternalSuspend`), single-stepping, and
  register/exception handling (`debugged_thread.h`).
- `debug_agent::Breakpoint` / `debug_agent::ProcessBreakpoint`: Logical
  (`Breakpoint`) and per-process address/range (`ProcessBreakpoint`) breakpoint
  abstractions (`breakpoint.h`, `process_breakpoint.h`).
- `debug_agent::SoftwareBreakpoint`, `debug_agent::HardwareBreakpoint`,
  `debug_agent::Watchpoint`: Concrete `ProcessBreakpoint` subclasses for
  instruction-patching traps, CPU debug register breakpoints, and memory
  read/write watchpoints (`software_breakpoint.h`, `hardware_breakpoint.h`,
  `watchpoint.h`).
- `debug_agent::RemoteAPI` / `debug_agent::RemoteAPIAdapter`: Abstract RPC
  handler interface for `debug_ipc` requests and stream dispatch adapter
  (`remote_api.h`, `remote_api_adapter.h`).
- `debug_agent::SystemInterface` / `debug_agent::ZirconSystemInterface`:
  Abstract and Zircon-backed representations of the target job tree, component
  manager, and limbo provider (`system_interface.h`,
  `zircon_system_interface.h`).
- `debug_agent::ComponentManager`: Component lifecycle event listener, test
  runner (`fuchsia.test.manager`), and component matcher
  (`component_manager.h`).
- `debug_agent::LimboProvider`: Interface to `ProcessLimbo` for inspecting,
  claiming, and releasing crashed processes waiting in limbo
  (`limbo_provider.h`).
- `debug_agent::ExceptionHandle`: Wrapper around a kernel exception token and
  its resolution state (`exception_handle.h`).
- `debug_agent::Filter`: Job, process name, and component moniker/URL filter
  matcher (`filter.h`).
- `debug_agent::UnwindStack`: Stack unwinding wrapper around
  `//src/lib/unwinder` (`unwind.h`).
- `debug_agent::AutomationHandler`: Executor for automated memory and register
  readout instructions attached to breakpoint hits (`automation_handler.h`).
- [posix](./posix/README.md): Allocation-free POSIX/Linux system call helpers
  (`HANDLE_EINTR`, `IGNORE_EINTR`, `linux::DirReaderLinux`,
  `posix::ShuffleFileDescriptors`).

## Invariants

Callers and implementations must preserve these invariants:

- Initialize a `debug::PlatformMessageLoop` (`debug::MessageLoopFuchsia` on
  Fuchsia) on the current thread before constructing `DebugAgent`. The
  `debug::StreamBuffer` passed to `DebugAgent::Connect` or `RemoteAPIAdapter`
  must outlive the adapter.
- `DebugAgent::SendNotification` requires `ipc_version_ > 0` (negotiated via the
  IPC `Hello` handshake) before serializing notifications to a stream.
- Call `Init()` and check for an OK `debug::Status` before using any
  `DebuggedJob` or `DebuggedProcess` instance.
- Linux memory reads report only the bytes returned by the kernel as valid.
  Failed reads are retried at mapping boundaries to preserve readable regions
  after holes. Partial reads contain only the bytes returned by the kernel.
  Invalid blocks retain no data allocation, and the initial read buffer is
  released before fallback reads allocate their buffers.
  Linux launches restore the pre-loop signal mask and preserve SIGPIPE ignored
  by the user before the frontend starts. Auxv ABI validation uses AT_PHENT and
  does not require read permission on the executable.
  Linux x86-64 reports four hardware slots. Execution breakpoints and
  watchpoints share them. Linux arm64 reports independent instruction and
  data slot counts from `NT_ARM_HW_BREAK` and `NT_ARM_HW_WATCH`. Each bank
  caches a successful count, including zero, and retries failed probes.
  When the kernel provides `NT_ARM_PAC_MASK`, the agent exposes the instruction
  pointer mask as the read-only general register `code_mask` in the top frame.
  Client and agent unwinders use it for CFI and frame-pointer backtraces.
- When the kernel denies a Linux attach with EPERM, the error names the
  process that already traces the target, and a worker thread is named with its
  process. If no process traces it, a Yama `ptrace_scope` of 1 to 3 adds a note,
  as LLDB does. The note gives the setting as a possible cause, because
  credentials or a non-dumpable target can also deny the attach.
- Linux x87 registers use the Fuchsia widths: FCW, FSW, and FOP have 2 bytes,
  FTW has 1 byte (the abridged tag word), FIP and FDP have 8 bytes, and ST0 to
  ST7 have 16 bytes. The agent edits x87 and vector registers in one copy of
  the thread's complete regset, preserving unrelated and reserved fields.
- On x86-64 the Linux agent reads MXCSR and the native SSE, AVX, or AVX-512
  register width from `NT_X86_XSTATE`. It uses CPUID component offsets and
  the kernel's enabled-feature mask, including for threads with initial-state
  registers. AVX-512 adds ZMM16–31 and K0–7. The agent falls back to FXSAVE
  on systems without the extended regset.
- The little-endian arm64 vector regset implementation handles FPSIMD, inactive and live SVE,
  and streaming SVE. Vector and predicate widths follow the stopped thread's
  vector length. A V-register write preserves live upper Z lanes. VG reports
  the vector length in 64-bit granules and is read-only. Unchanged snapshots
  skip the kernel write. Edits that fit an inactive SVE thread's FPSIMD state
  use `NT_PRFPREG`. Writing a full SVE or streaming SVE regset reapplies the
  current vector length and can cancel a length change the thread requested
  for its next exec. Linux does not expose that pending length through ptrace.
- Linux x86-64 debug register writes validate the DR7 slot settings first. They clear
  DR7 before they change an address, and set it last. A failed write restores
  the previous values. The kernel keeps debug registers after a detach, so
  `LinuxTask` saves the values from before its first write and restores them
  in `Detach()`. If the read or write fails, the task stays attached and keeps
  the saved registers for a retry. An exec clears the registers and saved values.
- A new x86-64 Linux task reports the DR7 value of its parent, but the kernel doesn't
  copy the breakpoints. `LinuxTask` clears that DR7 when it collects the new
  task. Then `DebuggedProcess` installs the hardware breakpoints and
  watchpoints that target the new thread. Thread exit clears their per-thread
  installation records because Linux can reuse a thread ID. Logical watchpoints
  of the same type and range share a hardware installation until the last one
  targeting that thread is removed.
- An x86-64 Linux `TRAP_HWBKPT` is a watchpoint when the DR7 access type of the slot
  that DR6 reports is a read or write, and an execution breakpoint otherwise.
  On x86-64, a data watchpoint reports the access after the instruction executes.
  Resuming keeps the watchpoint armed for the following instruction. A data
  watchpoint hit during a counted instruction step interrupts the step.
- An arm64 data watchpoint stops before the access. The agent disables the
  slot on that thread, steps the instruction, then rearms the slot.
- Linux minidump capture holds suspend tokens for all live tasks sharing the image
  until Crashpad finishes reading their stacks. A pending program signal is saved
  with its thread context and the sender PID when available. Capture uses the live
  module list, skips entries with unreadable ELF headers, and preserves x86 debug
  registers and the arm64 instruction PAC mask.
  Debugger breakpoints and manual pauses produce ordinary
  process snapshots.
- On Linux, signals sent by a user process report a general exception.
  A kernel `SIGBUS` reports unaligned access only for `BUS_ADRALN`.
- The Linux agent reports page faults at the signal-delivery stop. It rejects
  a second-chance strategy before applying any part of a settings update.
  Forwarding delivers the pending program signal once when the thread resumes.
  The agent consumes its own step and breakpoint traps, including traps from
  breakpoints removed while the thread was stopped.
- On Linux, the agent finds the main executable's dynamic segment using
  `AT_PHDR` and reads the relocated `DT_DEBUG` pointer from target memory.
  The loader's `r_debug` supplies the link map and the `r_brk` notification hook.
  At startup, the agent uses an exported interpreter hook when available.
  Otherwise it uses a temporary write watchpoint to detect publication before
  dependency constructors run. The executable entry provides a fallback when a
  hardware slot is unavailable. Attach keeps the initial threads stopped through
  hook installation and the initial module handoff.
- The agent retains the last module snapshot while the loader reports an add or
  delete in progress. A user breakpoint at the loader hook can stop on either
  notification. A simultaneous module update preserves that user stop.
- A failed thread stop or mapping query during Linux module enumeration preserves
  the last successful module list. If the loader list is missing or incomplete,
  the agent can discover modules from mappings. A failed ELF header or program
  header read during that fallback preserves the cached list. A loader
  notification is sent only when a successful refresh changes the list.
- When a resume leaves no thread suspended by the client, new threads aren't
  suspended. The client continues a process one thread at a time.
- Linux task suspend tokens express intent. Only a collected ptrace stop
  authorizes registers, memory writes, or detach. The agent keeps per-TID wait
  ownership through final reaping, and invalidates deferred events on observer
  replacement or detach. Launch and attach both use SEIZE/INTERRUPT.
  A task resumed past its exit stop can't run user code while it awaits final
  reaping. It satisfies an all-thread stop. On detach, the message loop collects
  the final status or detaches a worker that takes over the leader PID at exec.
  A kill request keeps the wait owner until the final status is reaped and
  reported to the client. Detach also collects and releases any new child
  whose clone, fork, or vfork event is still pending delivery. A private fork
  child restores the original instructions saved when the agent collected its
  parent's fork event, including when detach cancels delivery of that event.
- Linux system information reports the kernel name and release from `uname`.
  Exceptions identify the debugger process that owns the address space. An
  inspection handle shares that process's exit status and leaves ptrace events
  with the attached handle.
- A traced non-thread `CLONE_VM` child outside vfork joins its parent's
  debugger process. Its kernel thread group remains distinct for exec, exit
  and signal delivery. Exec splits off the group that replaced its image. If
  the original group leaves first, a surviving group supplies the PID of the
  existing debugger process. Its thread stops, signal dispositions, installed
  breakpoints, step-over queue, and vfork holds stay with the image. Followed
  descendants that inherit captured output share its pipe reader. Detach releases all groups in the target.
  When the kernel denies `KCMP_VM`, the agent can identify legacy `clone` from
  register arguments. It holds an indeterminate non-thread clone through detach
  because another thread could have changed the `clone3` argument block.
- The Linux launcher opens the configured stdin path for each launch.
  The default is `/dev/null`. Stdout and stderr use the usual capture pipes.
  Opening a named pipe returns immediately. Start the writer before launch
  so the program can read its input before EOF.
- Linux launch holds the initial exec stop through the launch reply and the first
  module notification. The client can install pending breakpoints before the
  first instruction, including for executables without an interpreter. Linux
  uses `AT_PHDR` to recognize a writable mapping containing the executable's
  ELF and program headers.
- Module discovery records the mapped ELF header address alongside the load bias
  for stack unwinding. A fixed-address executable can have a zero load bias
  and a nonzero header address.
- Linux exec invalidates sibling identities, saved trap bytes, step-over queues,
  and module state. A versioned module-reset notification forces the frontend
  to resolve breakpoints again even when the load addresses do not change.
- Linux detach holds all threads stopped through trap restoration. Failed
  restoration retains ownership and blocks resume. Shutdown waits for graceful
  cleanup; unexpected tracer death uses EXITKILL. See the root README for
  shared-address-space and signal policies.
- A `DebuggedThread` runs only when neither `client_suspend_handle_` nor any
  internal `SuspendHandle` token exists.
- `DebuggedProcess` serializes breakpoint step-overs through `step_over_queue_`
  so only one `ProcessBreakpoint` steps over at a time. `DebuggedProcess`
  ignores duplicate step-over requests for the same thread and breakpoint.
- `SoftwareBreakpoint::StepOverCleanup` must run only after the next queued
  breakpoint's `ExecuteStepOver` acquires its suspend tokens. It uses a
  per-thread multimap (`suspend_tokens_`) to prevent premature thread resumption
  between consecutive step-overs.
- Processes claimed from `LimboProvider` lack `ZX_RIGHT_DESTROY`. When killing a
  `from_limbo` process fails with `ZX_ERR_ACCESS_DENIED`, `DebugAgent` detaches,
  records its KOID in `killed_limbo_procs_`, and calls
  `LimboProvider::ReleaseProcess` once it re-enters limbo.
- `ProcessBreakpoint::OnHit` does not delete one-shot breakpoints internally.
  Callers must inspect `BreakpointStats::should_delete` and delete the
  breakpoint afterward to avoid self-deletion during hit handling.
- `SystemInterface` is non-movable because `ComponentManager` holds a raw
  back-pointer to it.
- Only Fuchsia agents watch a root job. Filter updates search the job from
  `SystemInterface::GetRootJob` when no root job is watched. On Linux, that job
  lists every process in `/proc`. Linux process name filters match the command
  name, the executable path, and the base name of each. Filters never match the
  processes in `DebugAgentOptions::filter_excluded_koids`. The integrated agent
  excludes itself and its zxdb frontend.
- Filter updates look up component information only for recursive filters.
- Recursive filter matching creates new `kComponentMonikerPrefix` filters only
  for moniker patterns not already present in `DebugAgent::filters_`.
- `DebuggedJob` and `AttachConfig` distinguish the exclusive `"job"` exception
  channel (crash exceptions) from the non-exclusive `"job debugger"` channel
  (`ZX_EXCP_PROCESS_STARTING`). Process attachment uses the process debugger
  exception channel instead.
- Job and process attachments with `kMinimal` or `kNone` priority do not claim
  the debugger exception channel and do not receive upfront
  `ZX_EXCP_PROCESS_STARTING` or `ZX_EXCP_THREAD_STARTING` notifications.
  Exception handlers in `DebuggedJob` and `DebuggedProcess` must lazily create
  `DebuggedProcess` and call `PopulateCurrentThreads` upon receiving an
  exception.

## Side Effects

`debug_agent` produces these target and IPC side effects:

- Reads and writes debuggee process virtual memory (including instruction
  patching in `SoftwareBreakpoint`) and thread general/debug registers
  (`HardwareBreakpoint`, `Watchpoint`, single-stepping, and unwinding).
- Binds to Zircon job and process exception channels, suspends and resumes
  threads via `SuspendHandle` tokens, and resolves or forwards kernel exceptions
  via `ExceptionHandle`.
- Exchanges messages with `zxdb` clients over `debug_ipc` streams
  (`BufferedStream` / `RemoteAPIAdapter`) and serves the
  `fuchsia.debugger.DebugAgent` FIDL protocol via `DebugAgentServer`.
- Calls Fuchsia services to start binaries, components, and tests
  (`BinaryLauncher`, `ComponentManager`), watch component lifecycle events, and
  claim or release crashed processes in `ProcessLimbo`.
- Deleting the last `DebugAgentObserver` without an active `debug_ipc` client
  quits the message loop and exits `debug_agent`.
- Captures debuggee `stdout`/`stderr` streams to emit `NotifyIO` messages to the
  client, and generates process minidumps on request.

## Verification

In the standalone repository, configure with `cmake -S . -B build -G Ninja`,
build with `cmake --build build -j 4`, and run
`ctest --test-dir build --output-on-failure`. The integrated Linux
executable `build/zxdb` starts the local agent by default. See the root `README.md`
for packages, options, and optional test fixtures.

The `LinuxTaskTest` suite exercises real ptrace lifecycle events. `local_*`
integration tests drive the frontend, including same-image exec, exact
instruction stepping, fault recovery, and vfork breakpoint restoration.
Shutdown tests use a separate subreaper to check trap bytes, TracerPid, and
inferior exit after detach, quit, and frontend termination. Ptrace tests must
run in an environment that allows tracing child processes.


Run these commands to build and test `debug_agent`:

- Build: `cmake --build build --target debug_agent`
- Test: `cmake --build build --target debug_agent_tests && ./build/src/developer/debug/zxdb/debug_agent_tests`
