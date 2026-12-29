# Differences from Fuchsia zxdb

This document identifies the main differences between this standalone implementation and the
upstream Fuchsia implementation.

The LLBM symbol parsing libraries have been replaced with a custom implemention (lots of bugs fixed,
&gt;4x faster. The Linux port has been significantly flushed out, especially in many not-so-uncommon
edge cases and in an aarch64 port. There have also been a number of core improvements.

Commit IDs refer to this repository. Some fixes predate the replacement of LLVM's DWARF reader.
Those earlier diffs are useful when porting a fix to the LLVM-based reader in Fuchsia. Several
Linux commits also change shared code, so they appear in both groups.

## Core bugs fixed

### Symbols and expressions

- **Inherited DWARF attributes.** The decoder follows `DW_AT_abstract_origin`
  and `DW_AT_specification`, giving the concrete definition precedence.
  Expressions and source paths use the unit that supplied the attribute.
  Each symbol keeps its own compilation unit even when link-time optimization
  puts its abstract origin in another unit. A range's low and high PCs must
  come from the same debug information entry (DIE) (`a89a8a4`, `fe13610`,
  `b7abe2c`).
- **Inlined parameters.** Parameters retain declaration order when an inline
  instance omits unused ones. Matching by DIE identity means equal offsets in
  different sections cannot hide a parameter (`2e60908`, `d226419`).
- **Constants and bounds.** The decoder honors false `DW_FORM_flag` values
  and the signedness of fixed-width constants. Negative variant tags match
  at the discriminant's width. Array lengths account for the inclusive upper
  bound and the explicit or language-default lower bound (`57fe3cf`,
  `2e60908`, `fe13610`, `3a696d2`).
- **Variable locations.** Using the address from `DW_OP_call_frame_cfa` as
  the frame base makes GCC's `DW_OP_fbreg` locals readable (`566350a`).
  Globals resolve when a single `DW_AT_location` expression gives their
  address (`b314661`).
- **Split DWARF.** Address and line lookups use the compilation unit that
  matches the skeleton's DWO ID, even when a type unit comes first
  (`d792e9b`, `b314661`). The decoder resolves `DW_FORM_ref_addr` in the
  split section and indexed addresses through the skeleton. It applies the
  offset in `DW_FORM_LLVM_addrx_offset` after looking up the base address
  (`3a696d2`, `fe13610`, `a3ba6fd`).
- **Malformed or missing data.** The decoder checks unit bounds even when
  skipping attributes, rejects out-of-range location list offsets, and
  leaves `DW_FORM_strp_sup` unresolved when the supplementary file is
  missing (`fe13610`, `67f0047`, `e682702`). The native reader also checks
  indexed string arithmetic and DIE boundaries (`c9e97c1`, `a71793c`).
- **Address and source lookup.** Line lookup handles empty and overlapping
  sequences, large file indices and files added by `DW_LNE_define_file`.
  The index excludes files referenced only by discarded code (`ccfe32c`,
  `cbbbf56`). Intersecting function ranges retain their nonoverlapping
  portions (`a71793c`).
- **Qualified breakpoints.** When DWARF omits enclosing scopes, breakpoints
  and completion recover function names from linkage names or defined ELF
  symbols. DWARF supplies source locations when both identify the same
  function (`d4930c9`).
- **Same-named types.** Lookup prefers the frame's compilation unit. For a
  forward declaration, zxdb looks for an explicit specification link, then
  a definition in the originating unit. It reports ambiguity if distinct
  definitions remain (`976cceb`).
- **Indexing races.** In `ModuleIndexer::IndexDwos`, notifying under the
  lock prevents the waiting thread from destroying the condition variable
  during notification (`ccfe32c`). Index merges give the same result in
  any worker completion order (`0be5439`, `976cceb`).

### Agent, client and dumps

- **Breakpoint step-over.** The agent finishes the queued step even if the
  instruction faults or the thread exits. It checks peer suspension,
  instruction restoration and register writes before resuming. See
  `DebuggedThread` and `SoftwareBreakpoint` in `04f7107` and `ebf43de`.
- **Watchpoints.** A shared watchpoint stays active until its last owner
  releases it (`31585ef`). On x86 it stays armed after a hit so consecutive
  accesses both trap (`60849b2`). On arm64 the byte selection mask distinguishes
  ranges at the same aligned address (`ebf43de`).
- **Registers and disassembly.** `regs` reads x87 control registers at their
  actual widths (`35de557`). An arm64 expression call waits for both general
  and vector registers and propagates read failures (`0d42617`). The RISC-V
  disassembler recognizes RV64GC instructions (`4edc487`).
- **Module enumeration.** The agent computes load bias separately for each
  module, falls back to memory mappings for incomplete loader lists and
  retains the last good list on failure to avoid false unloads (`918d4ed`,
  `31585ef`, `ce38cbe`).
- **Dump memory and unwinding.** The reader uses ELF segment file offsets,
  zero-fills segment tails and unwinds through compressed frame sections
  using their expanded sizes (`193da0e`). Minidumps use the faulting thread's
  exception context and refresh frames when symbols arrive. `savedump`
  reports agent errors and publishes only complete files (`b2ed395`).
- **Callback lifetimes.** Completed `JoinCallbacks` results stay at stable
  addresses as more callbacks register (`6e2fae0`). Reply callbacks can
  safely disconnect the session (`cf10170`).
- **Logging and shutdown.** Debug adapter and worker logs run on the owning
  loop (`04f7107`, `c89ef4f`). Agent destruction clears its log backend
  (`2d3e07d`). Analytics shutdown releases pending transfers before the
  worker loop exits (`b2ed395`).

## Code features

- **Native symbol readers.** Standalone zxdb uses `elflib` and its own
  [DWARF reader](../src/developer/debug/zxdb/symbols/dwarf/README.md).
  LLVM remains for demangling and disassembly. Start with the
  [line tables](../src/developer/debug/zxdb/symbols/line_tables.md)
  (`ccfe32c`, `cbbbf56`), the reader series from `fe1c112` through
  `ad9d2d2`, and the LLVM dependency changes in `32ded1a`, `2399142` and
  `4edc487`. The ELF loader handles zlib and zstd compressed sections and
  extended section numbering. It diagnoses repeated DWARF sections in
  unlinked objects (`3195a38`).
- **Split DWARF formats.** zxdb recognizes GNU DWARF 4 skeletons and indexed
  expressions (`b314661`). It discovers and indexes GNU and DWARF 5 `.dwp`
  packages, falling back to individual `.dwo` files for missing units
  (`75162c2`, `03e3814`). Foreign type units in `.debug_names` resolve
  through the corresponding split file or package (`6a15e1f`).
- **Faster symbol loading.** Readers share read-only ELF mappings, defer
  demangling, borrow names and scan line programs for referenced files
  without building every row (`193da0e`, `41983d0`, `22b814b`, `ccfe32c`).
  The decoder selects attributes with a static table and reuses cached
  type signatures and unit data (`57fe3cf`, `4f0b1e3`, `0209d12`).
- **Parallel loading and indexing.** A session pool loads modules and indexes
  compilation units, line tables and split files. Workers merge partial
  indexes deterministically. The client publishes modules in request order.
  See the [indexing design](../src/developer/debug/zxdb/symbols/README.md#parallel-indexing)
  and the series from `0be5439` through `c89ef4f`. For integration with
  Fuchsia's `.debug_names` fast path, see `ModuleSymbolsImpl` in `10b7fa6`.
- **Symbol diagnostics and source checks.** `sym-stat` reports symbol loading
  problems by module (`2e6ff91`). The console checks displayed source against
  the DWARF 5 line table MD5 checksum (`c86b62f`). The timestamp fallback
  converts file times to the system clock epoch (`6e2fae0`, `ce007b9`).
- **Expressions and registers.** The evaluator resolves C variable-length
  array bounds in the variable's frame (`134bf7f`). It supports display,
  casts and arithmetic for x87 `long double` values at `double` precision
  (`35de557`, `542df8a`). Register access accounts for x87 stack position
  in MMX aliases and per-thread arm64 SVE register widths (`0d42617`).
- **Connection replacement.** `connect` can replace a session or dump and
  asks before detaching active targets (`cf10170`).
- **Symbol tests and benchmarks.** The
  [fixtures](../src/developer/debug/zxdb/symbols/test_data/README.md)
  cover multiple compilers, DWARF formats and split layouts. The benchmark
  measures loading, indexing and symbol decoding separately (`d4005ca`,
  `659b32a`, `2c0c323`).

## Linux bugs fixed

- **Launch and exit.** The agent restores inherited signal state, reports
  launch failures and decoded exit status, drains output before exit
  notification and reaps killed processes (`918d4ed`, `04f7107`, `6269323`).
- **Attach by name.** Filters search existing processes without requiring a
  Zircon root job. They match the command name and executable path and
  exclude the integrated debugger and agent (`ca14f7f`).
- **Lost stops and hangs.** The message loop drains pending child events on
  `SIGCHLD`. The agent attaches existing threads and accounts for exiting
  threads and competing ptrace stops during process-wide suspension
  (`918d4ed`, `04f7107`, `a1ac161`).
- **Detach and shutdown.** Detach releases tasks with pending child or exec
  events, restores original instructions in forked children and preserves
  saved debug registers if a retry is needed (`04f7107`, `f281001`, `6269323`).
- **Memory reads.** Reads preserve readable regions across holes, report
  only bytes actually read and fall back to ptrace when needed (`918d4ed`,
  `04f7107`).
- **Launch and exec breakpoints.** The agent stops early enough to install
  pending breakpoints. The client discards old resolutions on exec even
  when the image reuses addresses. New threads that reuse an ID get fresh
  hardware breakpoints and watchpoints (`04f7107`, `60849b2`, `31585ef`).
- **Signal delivery.** The agent distinguishes program signals from debugger
  traps, including one-shot breakpoints. `continue --forward` delivers a
  signal without losing an active step or address range. Second-chance
  handling stays specific to Fuchsia (`31585ef`, `01c2f4c`, `ebf43de`).
- **Unwinding.** The unwinder distinguishes the mapped ELF header address
  from the load bias for non-PIE executables (`60849b2`, `b2ed395`). On
  arm64, both CFI and frame-pointer unwinding use the kernel's pointer
  authentication mask for signed return addresses (`2791714`).

## Linux features

- **Native debugging.** The Linux agent supports little-endian arm64 as well
  as x86-64. The arm64 work covers tagged addresses and watchpoints that
  interrupt a breakpoint step-over (`ebf43de`).
- **Registers.** The agent writes general registers (`04f7107`) and reads
  and writes x87, SSE, AVX, AVX-512, arm64 FPSIMD and SVE state where
  available (`35de557`, `542df8a`, `0d42617`).
- **Hardware breakpoints and watchpoints.** The agent programs per-thread
  debug registers on both architectures (`cc172da`, `ebf43de`). On arm64
  it probes breakpoint and watchpoint counts independently and retries
  failed probes (`2791714`).
- **Child processes.** The agent follows fork, vfork and clone. It keeps
  `CLONE_VM` groups in one target while they share memory. The surviving
  image keeps its stops and breakpoints when the representative PID changes
  or exec separates the images (`04f7107`, `a624e62`).
- **Dynamic loaders.** Finding the loader's `r_brk` hook through `DT_DEBUG`
  lets zxdb catch breakpoints in library constructors and track later
  loads even without an exported hook (`4369cda`).
- **Local symbols.** zxdb finds separate debug files by build ID or
  `.gnu_debuglink` in the module directory and its `.build-id` and `.debug`
  subdirectories. It verifies the build ID before use (`c1cb320`).
- **Process input and diagnostics.** Each launch opens the configured
  `--inferior-stdin` path. The agent reports Linux system information and
  exposes process identity and exit status through exception handles
  (`918d4ed`, `0413cc0`). Attach errors identify another tracer or explain
  possible Yama restrictions (`551bffd`).
- **Linux minidumps.** `savedump` captures a stopped process for inspection
  with `--core`, including registers, stacks, modules and pending signal
  information (`b2ed395`).

When porting Linux process control, check both ends of the IPC protocol.
The agent and client exchange signal metadata, forwarding requests during
steps, exec resets and process leader changes. See `ipc/protocol.h` and
`ipc/records.h` under `src/developer/debug` in `10b7fa6` for how these
changes were reconciled with upstream protocol revisions.
