# Standalone zxdb

This repository builds the Fuchsia debugger as a standalone Linux executable for x86-64
and little-endian arm64. It includes the console, Debug Adapter Protocol (DAP) server, ELF/DWARF
symbols, expression evaluation, symbol downloads, and dump reading.

zxdb reads DWARF from ELF executables, shared libraries, and separate debug
files, including `.dwo` and `.dwp`. The loader accepts little-endian ELF32 and ELF64.
It supports zlib and zstd compression with `SHF_COMPRESSED`. Link relocatable
objects before loading their symbols.

See [Differences from Fuchsia zxdb](docs/fuchsia_differences.md) for a summary of changes in this fork.

## System packages

On Debian 13, install all required packages with:

```sh
sudo apt-get update
sudo apt-get install clang clang-format g++ cmake ninja-build llvm-19-dev \
  libre2-dev libcurl4-openssl-dev libssl-dev libzstd-dev rapidjson-dev \
  libdouble-conversion-dev zlib1g-dev libgtest-dev libgmock-dev
```

## Build and run

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build -j 4
ctest --test-dir build --output-on-failure
./build/zxdb
```

On arm64, install `lld` to link the x86-64 assembly test fixtures.

CMake selects Clang by default because upstream host syslog uses Clang
builtins. zxdb requires LLVM 19 or newer for the LLVM MC disassembler and the
C++ and Rust demangler. To choose an LLVM installation, pass
`-DLLVM_DIR=/usr/lib/llvm-19/lib/cmake/llvm`. Use a fresh build directory when
changing compilers.

On both supported architectures, zxdb starts the built-in local agent by default. To set the
program and arguments for `run`, use `./build/zxdb -- /path/to/program arg`.
Use `--no-local` to start disconnected, `--connect=host:port` or
`--unix-connect=path` for a remote agent, and `--core=file` to open a dump.
The dump reader accepts Crashpad minidumps, Zircon process dumps, and Zircon job archives,
including zstd-compressed Zircon dumps. A single-process dump attaches automatically.
For a job archive, use `ps` and then `attach <koid>`. Only local mode accepts positional program arguments.

In the console, `connect` replaces the current connection or dump. It asks
before detaching processes. Use `connect -f` to skip confirmation.
Disconnecting from the built-in agent ends local debugging until you restart zxdb.

To launch a local program from the console, use an absolute path:

```text
break main
run /absolute/path/to/program
frame
print some_variable
next
continue
quit
```

For interactive program input, run `tty; sleep infinity` in a second terminal.
Start zxdb with the terminal path it printed, for example
`./build/zxdb --inferior-stdin=/dev/pts/4`. Type program input in that terminal
and debugger commands in zxdb. Program output still appears in zxdb. Use
Ctrl-C in the second terminal to return to its shell when finished.

For repeatable input, use `--inferior-stdin=/path/to/input.txt`. Each local
launch opens the path afresh. Without the option, the program reads EOF from
`/dev/null`.

For a named pipe, start the writer before each launch. For example, create the
pipe with `mkfifo input.fifo`, run `printf 'answer\n' >input.fifo &` in the
shell, then launch the program with `--inferior-stdin=input.fifo`. If the
program reads an empty pipe before a writer connects, it receives EOF.

Compile the program with debug information (`-g`) for source-level debugging.
In local mode, zxdb checks each module's directory first. It looks for a matching
`.build-id/xx/yyyy.debug`, then the `.gnu_debuglink` file beside the module or
in its `.debug/` subdirectory, then DWARF in the module itself. Use
`--symbol-path=/path/to/binary` to add a symbol file stored elsewhere.
Linux ptrace permissions apply to local launches and attachments. When the Yama
`ptrace_scope` setting is 1, the default on Ubuntu, zxdb can usually attach
only to programs that it launched. An exception is a debugger with
`CAP_SYS_PTRACE`, or a program that allows the attach with `PR_SET_PTRACER`.
When the kernel denies an attach, the error message names this setting as a
possible cause and tells how to remove the restriction.

To save a Linux minidump, stop the process in zxdb, use `pause` if any threads
are still running, then run `savedump process.dmp`. Reopen it with
`zxdb --core=process.dmp --symbol-path=/path/to/binary`. The dump includes
threads, registers, stacks, modules with readable ELF headers, and a pending program signal when
present. To add symbols after opening a dump, use `set symbol-paths += /path/to/binary`
and `libs --reload`. The dump and its reply header must fit the 16 MiB IPC message limit.

On Linux, zxdb stops at a page fault before the program receives `SIGSEGV`.
Inspect the fault with `backtrace` or `regs`. Plain `continue` delivers the
signal when no stepping command is active. If a command such as `until`
was interrupted, use `continue --forward` to deliver the signal and resume
that command. The program's signal handler then runs, or the kernel takes
the default action. zxdb consumes traps from its own breakpoints and steps.
The `second-chance-exceptions` setting applies to Fuchsia targets.

On native x86-64 and arm64, the Linux agent follows threads, private forks,
vfork, and children created with `CLONE_VM`. A child that shares memory
outside vfork appears as a thread of the same debugger process. Both can run
and hit the same breakpoint. If either execs, zxdb separates the two images.
When the original group exits or execs, the surviving image keeps its zxdb
process number, stopped threads, and breakpoints. The console reports the PID
of the group that now represents it. If the kernel doesn't expose whether a
clone shares memory, zxdb holds the parent and child stopped until detach.

To debug a program that is already running, use `attach <pid>` or
`attach <name>`. A name matches part of the command name or the executable
path. With `attach --exact`, the name must equal one of these or its base name.

The DAP server can use the integrated agent too:

```sh
./build/zxdb --enable-debug-adapter --debug-adapter-port=15678
```

Fuchsia analytics are disabled by default. Use `zxdb --analytics=enable` to
opt in or `zxdb --analytics-show` to check the shared Fuchsia preference. To
disable analytics for one run, set `FUCHSIA_ANALYTICS_DISABLED=1`.
Tests use this environment setting.

Build just the executable with `cmake --build build --target zxdb -j 4`.
Configure with `-DBUILD_TESTING=OFF` to omit test executables and fixtures.
Install the executable with `cmake --install build --prefix /your/install/path`.
System shared libraries remain runtime dependencies.

## Tests

The `local_debugging` integration test uses the built-in script runner to
launch a local inferior, stop at a breakpoint, inspect variables, step, and
resume to process exit. It requires permission to trace child processes. Run
it separately with:

```sh
ctest --test-dir build -R '^local_debugging$' --output-on-failure
```

Two upstream tests require separately distributed CIPD fixtures that are not
in this repository. They are excluded from test discovery unless supplied:

- `ModuleSymbols.ResolveLineInputLocation_Await`: configure with
  `-DZXDB_RUST_TEST_BINARY=/path/to/rust_symbol_test`.
- `MinidumpTest.Backtrace`: configure with
  `-DZXDB_SAMPLE_CORE_DIR=/path/to/sample_core` (containing `core/core.dmp`
  and its companion symbol files).

To time symbol indexing with optimized code against the existing debug executable,
build a separate release configuration and enable the optional benchmark:

```sh
cmake -S . -B build-release -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DLLVM_DIR=/usr/lib/llvm-19/lib/cmake/llvm \
  -DZXDB_INDEX_BENCHMARK_BINARY="$PWD/build/zxdb"
cmake --build build-release -j 2
FUCHSIA_ANALYTICS_DISABLED=1 ./build-release/zxdb_tests \
  --gtest_filter=Index.BenchmarkIndexing
```

The benchmark reports file-loading and full-DIE indexing times separately in
microseconds. It indexes only the selected binary, without its shared libraries.
The index time includes the scan of each unit's line table by the worker
indexing its DIEs.
The benchmark also reports the source file work alone on one thread.
The benchmark is omitted when `ZXDB_INDEX_BENCHMARK_BINARY` is unset. When it is
set, `LineProgramBinary.BenchmarkBinary` also decodes every line table of that
binary and checks that the file scan and the source file index agree with the
rows.
For comparisons, use the same input binary, finish compilation first, and run
both versions on the same CPU with warm filesystem caches. Copy an input that a
rebuild can change, such as `build/zxdb`. For example:

```sh
FUCHSIA_ANALYTICS_DISABLED=1 taskset -c 0 ./build-release/zxdb_tests \
  --gtest_filter=Index.BenchmarkIndexing --gtest_repeat=10
```

Core selection matters on hybrid CPUs. Keep a baseline test executable and
alternate runs of the baseline and changed versions. Name demangling is deferred
until a symbol's display name is requested, so that cost is outside the loading
measurement. The benchmark also excludes module teardown and later symbol queries.

The same CMake option enables `zxdb_symbol_benchmark [--threads N] [binary]`.
Indexing uses one unit worker for each available CPU, up to 16.
The optional limit can reduce that number.
The benchmark times symbol loading, `IndexModule()`, and factory decoding
of every function and inline DIE, including those in separate DWOs. Indexing
uses the production function name parser. With no input path the benchmark uses
`ZXDB_INDEX_BENCHMARK_BINARY`. Generate the split fixture once and pass the
same input to both Release builds.

```sh
cmake --build build-release --target zxdb_symbol_benchmark -j 4
python3 scripts/make_symbol_benchmark_fixture.py build-release/split-fixture
python3 scripts/compare_symbol_benchmarks.py --cpus 7 --runs 6 \
  build-release/split-fixture/large-split.so build-release /path/to/other-release
```

Use `--cpus` with a taskset list such as `7` or `4-7`. The driver
warms each build once, alternates fresh processes, checks decoded counts and
checksums, and prints median wall and process CPU milliseconds per stage and
median peak RSS in MiB. The wall columns show `nan` for older builds that
report only CPU time.

## Formatting

C and C++ code uses the Fuchsia style in `.clang-format`. Format it with
clang-format 19, because other versions format some code differently. Debian 13
provides it in the `clang-format` package.

```sh
cmake --build build --target format        # Reformat the tracked files.
cmake --build build --target check-format  # Fail if any file needs formatting.
```

`scripts/clang-format` does the same without a build directory. Use it with
`--check` to check only. Code under `third_party/` keeps its upstream style, and
the line table fixtures in `src/developer/debug/zxdb/symbols/test_data/line_table/`
keep their source lines for the tests. A `.clang-format` file in each of these
directories turns formatting off.

## Imported dependencies and source changes

Fuchsia support libraries live in separate directories under `src/lib/`.
Each library has an `UPSTREAM.md` with its original path and revision, and a
copy of its license. Only needed subsets are imported. Third-party cppdap,
Crashpad, and mini_chromium subsets live under `third_party/`, with their own
licenses and provenance.

The debugger remains at `src/developer/debug/`, matching its original include
paths. CMake creates build-directory symlinks for SDK-style syslog and UTF
includes, and for source-root RapidJSON includes. Builds use only this
repository and installed packages; they do not read a neighboring Fuchsia
checkout or fetch dependencies from the network.

CMake is the only build. Its source lists started from the upstream Linux
GN and Bazel selections, and this repository doesn't have GN or Bazel files.
The
`debug::shared` target preserves `alwayslink` for shared and logging with
whole-archive linking. Fuchsia-only launchers, FIDL runtimes, packaging, and
`ffx` integration are outside this host build.

Source adaptations include missing standard-header includes, canonical
library include paths, LLVM MC API compatibility, and host library
compatibility for range formatting and RapidJSON keys. Tests also exposed two
runtime portability issues: filesystem timestamps now use the system clock
epoch, and callback result storage retains stable addresses during synchronous
completion. A regression test covers the callback case. The build uses C++23.
