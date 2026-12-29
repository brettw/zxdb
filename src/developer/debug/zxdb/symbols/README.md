<!--* freshness: { reviewed: '2026-10-12' } *-->

# Symbol Library (`zxdb/symbols`)

## Overview

`//src/developer/debug/zxdb/symbols` is the DWARF and ELF symbol indexing and
lookup subsystem (Layer 2) for `zxdb`. It decodes DWARF Debug Information
Entries (DIEs), line tables, and ELF symbols into a reference-counted object
graph, and evaluates DWARF location expressions (`DwarfExprEval`).

`elflib` reads ELF files and supplies section bytes to the
[DWARF reader](dwarf/README.md). The symbol library demangles C++ and Rust
names with the demangler from `libLLVM`.

For lookup behavior with incomplete DWARF or ELF symbols alone, see
[Finding a breakpoint by function name](name_lookup.md).

### Parallel indexing

`SystemSymbols` owns the session's worker pool. Its threads start on first use
and stay until the session ends. For each batch of new process modules, the
main thread checks the cache, finds symbol files, requests downloads, and
constructs the modules. One task group loads and indexes the new modules.
The main thread caches successful loads in request order. Before looking up a
build ID with a pending load, it waits for the group and publishes the results
so far. Later mappings can reuse cached DWARF, try a different file after a
failure, or reuse ELF-only symbols when the binary path matches. A forced
lookup clears the cache entry for each mapping. The main thread updates the
target before it reports the loaded modules, errors, and batch completion.

`IndexModule()` runs its own task groups on the same pool. Each waiting thread,
including the main thread, can run tasks from its own group. A pass runs on
the calling thread when its data is small. Otherwise, up to one
worker for each available CPU, at most 16, take work items, largest first. The
indexer runs two passes:

1. The main pass indexes the units of the main binary. A worker also scans the
   line table of each unit that it indexes.
2. The split pass indexes the matched package units, the package type units,
   and the individual DWO files. Before the pass, the caller matches skeletons
   to package units and assigns file slots. After the pass, it clears the split
   binaries' caches and links the skeletons.

Each worker writes to its own partial index. The merge rules don't depend on
order, so all thread counts give the same index. Small passes merge the
workers' trees by kind. Large passes give each worker shards keyed by the first
two names of a path, so the shards can merge in parallel.

In local mode, `main.cc` forks the agent before the session or any pool thread
exists. The child runs the agent without calling exec, so it must not inherit
threads. Any later frontend fork, for example to restart the local agent, must
also happen before the pool starts a thread, or the child must call exec.

Workers read the same `DwarfBinary` concurrently. Unit contexts, DIE tables, and
abbreviations are safe to share. See [Invariants](#invariants). In debug
builds, an indexing scope makes sure that nothing uses the owner-only caches,
`SetSkeletonUnit()`, or `ClearDwarfCaches()` while workers run.

The 16-worker cap is where the extra merge work and memory of one more worker
are expected to cancel its gain. The estimate comes from measurements with up to
four fast cores. Rejected designs: one shared tree with locks (most names are
under `std`, so workers contend for it), flat records sorted at the end as LLDB
does (the sort costs more than the merge), and merging in unit order (the merge
becomes serial).

## Interface

Public headers expose these symbol classes, factories, and evaluators:

- `zxdb::Symbol` (`symbol.h`): Reference-counted base class
  (`fxl::RefCountedThreadSafe<Symbol>`) for DWARF DIE symbols with manual RTTI
  (`As<T>()`). Exposes `GetLazySymbol`, `GetDieRef`, `parent`,
  `GetAssignedName`, `GetFullName`, `GetIdentifier`, `GetCompileUnit`,
  `GetDwarfUnit`, `GetModuleSymbols`, `GetSymbolContext`, and `GetLanguage`.
- `zxdb::Type` (`type.h`, `collection.h`): Base type symbol (`StripCV`,
  `StripCVT`, `is_declaration`, `byte_size`). Subclasses include `BaseType`,
  `ModifiedType`, `Collection` (struct, class, union, and Rust enum or tuple),
  `ArrayType`, `FunctionType`, `Enumeration`, `MemberPtr`, `VariantPart`, and
  `Variant`.
- `zxdb::Value`, `zxdb::Variable`, `zxdb::DataMember`: Named data symbols with
  `type`, `is_external`, `artificial`, `const_value`, and `VariableLocation`
  metadata (`value.h`, `variable.h`, `data_member.h`).
- `zxdb::CodeBlock`, `zxdb::Function`, `zxdb::CompileUnit`: Lexical scopes,
  functions, inlined routines, and compilation units (`code_block.h`,
  `function.h`, `compile_unit.h`). Exposes address range queries (`code_ranges`,
  `GetAbsoluteCodeRanges`, `ContainsAddress`) and scope traversal
  (`GetMostSpecificChild`, `GetContainingFunction`, `GetInlineChain`,
  `GetAmbiguousInlineChain`).
- `zxdb::LazySymbolBase`, `zxdb::LazySymbol`, `zxdb::UncachedLazySymbol`,
  `zxdb::SymbolFactory`, `zxdb::DwarfSymbolFactory`: Lazy DIE reference wrappers
  and factories that decode `DwarfDieRef` entries into `Symbol` objects on
  demand (`lazy_symbol.h`, `symbol_factory.h`, `dwarf_symbol_factory.h`).
  `DwarfSymbolFactory` uses `DwarfDie` to decode an entry. It stores a
  `DwarfDieRef` in each lazy symbol so it can find the entry again.
- `zxdb::SystemSymbols`, `zxdb::TargetSymbols`, `zxdb::ProcessSymbols`,
  `zxdb::ModuleSymbols`, `zxdb::ModuleSymbolsImpl`, `zxdb::LoadedModuleSymbols`:
  Symbol containers from global `BuildIDIndex` caches down to loaded modules
  with `SymbolContext` address translation (`system_symbols.h`,
  `target_symbols.h`, `process_symbols.h`, `module_symbols.h`,
  `loaded_module_symbols.h`).
- `zxdb::DwarfExpr`, `zxdb::DwarfExprEval`, `zxdb::SymbolDataProvider`:
  Asynchronous stack-based DWARF expression evaluator and target memory/register
  provider interface (`dwarf_expr.h`, `dwarf_expr_eval.h`,
  `symbol_data_provider.h`).
- Binary readers, symbol indices, line tables, and scope visitors:
  `zxdb::DwarfBinary`, `zxdb::DwarfUnit`, `zxdb::DwarfDieDecoder`,
  `zxdb::DwarfDieScanner`, `zxdb::ElfSymbol`, `zxdb::Index`, and
  `zxdb::IndexNode`. Also exposes `zxdb::Identifier`, `zxdb::Location`,
  `zxdb::InputLocation`, `zxdb::LineTable`, `zxdb::LineDetails`,
  `zxdb::VariableLocation`, `zxdb::VisitScopes`, and symbol name helpers in
  `symbol_utils.h` (`zxdb::GetSymbolScopePrefix`, `zxdb::NameHasTemplate`,
  `zxdb::StripTemplate`, `zxdb::AddTemplateParameterToName`).

- `DwarfDie` holds an entry in an immutable `DieTable`. Use it to read
  the tag, walk the tree, or iterate over the attribute specifications.
  A DIE handle keeps its table alive through cache eviction and after
  a root-only load is replaced by a full load. Keep the binary alive while
  reading encoded attributes. Use `DwarfDie::ref()` to store the section and
  offset for later lookup. Index workers may resolve DIE names during module
  loading with a live diagnostics collector. Otherwise resolve names on the
  binary's owning thread.
  Name lookup follows the specification, abstract origin, and type signature
  in that order. A Clang inline instance can reach its name through an
  abstract origin that points to a separate specification.
- `DwarfUnit::GetUnitDie()` returns the root and loads its children. Use
  `kRootOnly` when you need only the root. A root-only handle keeps its
  original view after a full load. Later root lookups reuse a full table
  when it is cached. `GetDieAtIndex()` and `GetDieAtOffset()` return handles
  in that unit. To find a DIE across units, pass its `DwarfDieRef` and section
  set to `DwarfBinary::GetDieAtOffset()`.
- `DwarfUnit::GetDies()` walks one full DIE table snapshot in section
  order, including null entries. `DwarfDie::unit_dies()` walks the snapshot
  that a handle already owns. Each iterator reuses its entry handle as it
  advances. Copy the handle to keep an entry past the current iteration
  or through cache eviction.
- `DwarfUnit::FunctionForRelativeAddress()` uses the unit's
  `FunctionAddressMap` to find a function or inline instance.
- For split DWARF, the module indexes the skeleton's line table and the split
  unit's symbol DIEs. It first looks for `<program>.dwp`. With a separate
  debug file it next tries `<debug-file>.dwp`. With a single file it replaces
  the last extension, so `app.so` can use `app.so.dwp` or `app.dwp`.
  This follows LLDB's local filename order.
- The module opens the first package once. It matches compile units to
  skeletons by DWO ID and indexes each match and each package type unit
  once. A symbol reference's `dwo_index` selects the owning file in
  `ModuleSymbolsImpl::dwos_`. All package entries share one index and
  symbol factory. Address and source line lookup use a separate map from
  each skeleton's unit index to its split compile unit.
- The index scans each unit in table order. It uses parent indices to track
  scope and stores `DwarfDieRef` values so it can release the table after
  indexing.
- `DwarfDieDecoder::Decode()` takes a `DwarfDie` and reads attributes within
  that entry's bounds. `GetValue()` returns an `AttributeValue` with a zxdb
  `FormValue` and the form parameters and byte order of its unit. The value
  borrows its source DIE from the decoder until the next decode or until
  the decoder is destroyed.

- Line tables: `zxdb::LineTable` (`line_table.h`) is concrete, immutable data
  made of `zxdb::LineRow` rows (`line_row.h`) and a `zxdb::LineFileTable`
  (`line_file_table.h`). Tests construct it directly with
  `line_table_test_support.h`. `zxdb::LineProgram` (`line_program.h`) parses
  a line table header and decodes its program from section bytes. Its header
  remains immutable. Decode and scan results carry status, output, and
  program-defined files. `LineFileEntries` views the effective file entries
  without copying the header. `DwarfBinary::GetLineProgramSource()`
  gets the section views and offset from the unit context.
  `LineTable::SequenceView` separates ordinary rows from the end marker.
  `StatementSelection` and `LineExtentMode` name the lookup policies.
  `zxdb::SourceFileIndexer` (`source_file_indexer.h`) finds the source files
  of each unit for the `Index`. See `line_tables.md` for the design and the
  required test coverage.

## Invariants

Callers and implementations must preserve these invariants:

- zxdb loads ELF executables, shared libraries, and their separate debug
  files, including `.dwo` and `.dwp`. Link bare relocatable objects before
  loading their symbols. The loader rejects an `ET_REL` file with debug
  relocations and any ELF file with repeated sections of the same DWARF kind.
  The error identifies the section.
- `Symbol` objects use `fxl::RefCountedThreadSafe<Symbol>` and do not globally
  cache or deduplicate instances by DIE offset. Never compare `Symbol*` pointers
  to test semantic symbol equality.
- Downward edges in the symbol graph (parent to child) must use cached
  `LazySymbol` instances. Upward edges (such as `Symbol::parent()` and
  `Function::containing_block()`) must use `UncachedLazySymbol` to prevent
  reference-counting cycles and memory leaks.
- `SymbolFactory::CreateSymbol()`, `LazySymbol::Get()`, and
  `UncachedLazySymbol::Get()` never return `nullptr`. On failure or unloaded
  modules, they return an empty `Symbol` with `DwarfTag::kNone`.
  `UncachedLazySymbol::Get()` constructs a new `fxl::RefPtr<Symbol>` on each
  call. Store the `fxl::RefPtr<Symbol>` in a local variable before you call
  `Symbol::As<Derived>()`. When you walk `Symbol::parent()` chains, verify
  `is_valid()` or `tag() != DwarfTag::kNone`.
- `Symbol`, `CodeBlock`, and `ModuleSymbols` store module-relative addresses.
  Pass a `SymbolContext` bound to a loaded module's base address to convert to
  or from absolute process addresses.
- `TargetSymbols::ResolveInputLocation` rejects address-based locations
  (`InputLocation::Type::kAddress`) because address resolution requires a
  running process via `ProcessSymbols`.
- Use `Symbol::As<Derived>()` instead of C++ `dynamic_cast` because the build
  disables compiler RTTI.
- DWARF unit offsets and type signatures of `0` are valid DWARF values
  (`DwarfDieRef`, `UnitSymbolFactory`, `DwarfSymbolFactory`). Never use `0` as
  an invalid sentinel. Use `std::optional<uint64_t>` and guard accessors with
  `DCHECK(is_valid())`.
- `DwarfSymbolFactory` handles `DwarfTag::kTypeUnit` alongside
  `DwarfTag::kCompileUnit` so child DIEs can reach their `DwarfUnit` via
  `CompileUnit`.
- `DwarfBinary` reads unit headers from `DwarfSections`. Its unit lists
  put info units before types units for both normal and DWO sections. DIE
  lookups use the ELF section and unit offset. Raw DIE lookups return handles
  directly.
- A `DwarfUnit` is a copyable unit index. Unit handles share a pointer
  that the binary clears on destruction, after all readers join. A
  `CompileUnit` symbol can keep its handle and get empty results after unload.
- When a type signature has no target DIE, `DwarfSymbolFactory` returns an
  empty `Symbol`.
- A unit-relative DIE reference must point into the unit's DIE data. A
  section-relative reference uses the source's info section. Type signature
  lookups prefer the source's normal or split section set. If that section set
  has no matching signature, the lookup searches the other set in the binary.
- `DwarfBinary` parses `.debug_names` at load time. The reader uses
  immutable section bytes and parsed abbreviations.
- Exact and prefix `.debug_names` lookups keep the unit-relative DIE offset.
  `ModuleSymbols::DebugNamesEntryToSymbol()` uses the owning file's symbol
  factory. For a foreign TU, the related skeleton selects the split file and
  the type signature selects the unit. Without a related CU, the entry stays
  unresolved. In a package, the retained TU and skeleton must identify the same
  DWO path because copies can have different DIE offsets. A relative DWO name
  requires a compilation directory on its own unit. The binary's signature map
  uses the contributions selected by signature in the package TU index.
- Exact and prefix name lookups omit a variable when its indexed parent
  identifies it as function-local. If the parent record cannot be read,
  normal DIE resolution can still check the entry.
- All file names from line tables come from `ResolveLineFileName()`, so names
  from line rows, `DW_AT_decl_file`, and the file index compare equal.
  When the module supplies no build directory, declaration and call locations
  use the compilation directory of the DIE that supplies the file attribute.
- The DIE attribute, line table, location list, range list, aranges, and
  name and package index parsers read section bytes from `DwarfSections`.
  `DwarfBinary` populates the views from little-endian ELF32 and ELF64.
  The binary keeps the read-only file mapping and decompressed buffers alive
  through `elflib`. Other readers of the same file share the mapping. The loader
  logs and skips unreadable sections. It supports zlib and zstd with `SHF_COMPRESSED`, as
  LLDB's `ObjectFileELF` does. Legacy GNU `.zdebug_*` names participate in
  duplicate detection only.
  `UnitContext` reads root DIE metadata for string offsets, indexed addresses,
  location lists, range lists, compilation directories, and line table
  offsets. The binary resolves package contributions from the native CU and
  TU indexes at load time. The binary checks `DW_AT_stmt_list` against the
  line contribution and passes the absolute offset in `.debug_line.dwo`
  to the line parser. DWARF 4 split location lists in `.debug_loc.dwo` are
  unsupported.
- Any thread can call `DwarfBinary::GetUnitContext()`. Each normal or split
  unit has one slot for its immutable context or parse error. The first
  reader publishes the result. Later readers borrow it without locking.
  A split unit uses its installed skeleton link. Without a link it looks up
  the DWO ID in a DWARF 5 header or the GNU DWO ID in a DWARF 4 root DIE.
  Automatic linking requires one matching skeleton. LLVM 19 can use the sole
  normal info unit as an address provider for an unmatched split unit.
  A separate skeleton binary keeps its section bytes alive for the split binary.
- The binary shares parsed abbreviation tables by section kind, offset, and
  contribution end. The unit context and DIE table use the same abbreviations.
  Evicting a unit's DIE table also evicts abbreviations used only by that
  unit. Tables used by several unit headers stay cached. Existing DIE
  handles keep their abbreviations alive through eviction.
- During loading, index workers may get units by index, read unit metadata,
  walk DIEs, decode attributes, follow references and evict a unit's table.
  Each worker owns its scanner, decoders and partial index. Only the owner
  uses address maps and line and file table caches, outside the shared
  indexing phase. Workers share the package binary for the split pass.
  Each individual DWO stays private to the worker that opens it.
- If a package match is missing or ambiguous, zxdb logs one summary and
  tries the affected skeletons' individual files. LLDB returns the package
  as soon as it finds one. The fallback lets zxdb load a partially packaged
  build. The individual path uses the skeleton's compilation directory and
  DWO name, relative to the module's build directory when needed.
  An individual file must match the skeleton's ID, or contain a sole split
  compile unit if the skeleton has no ID. On failure, address lookup uses
  the skeleton alone.
- Each type node in the full-DIE index retains each distinct definition and
  declaration so lookups can select the originating unit. This applies across
  split files as well as within a unit. Function and variable nodes retain
  every reference. After all merges, references sort by file index (main
  binary first), DWARF section, byte offset, and reference kind. The
  package takes the first split file slot when used. Individual DWOs get
  their slots in the unit order recorded by the main binary scan.
- After the split workers join, the caller clears the DWARF caches on the
  package and each loaded DWO. It then links each matched split compile
  unit to its skeleton. An individual DWO's type units use the same skeleton.
  Package type units can be shared by several compile units and stay unlinked.
  The main binary outlives all split binaries that borrow its sections.
- The main binary and its split files share a mutex-protected diagnostic
  collector during loading and indexing. After workers join, the module keeps
  the first 20 distinct messages and the count of omitted problems in its
  symbol status. Later lookups do not change that status.
- Any thread can look up a raw DIE by section offset or type signature on
  `DwarfBinary`. Unit lists and package bounds are fixed at load time.
  Different units can parse concurrently. Each unit has at most one DIE
  table build in flight. Readers can use a sufficient cached table during
  a build. Other readers wait for publication and recheck the load level
  under the cache lock. A full table satisfies both load levels. Eviction
  releases the cached pointer. Readers keep their snapshots, and an
  in-flight load can install a new table.
  Keep the binary alive while reading section bytes. A worker that encounters
  a parse error must have a live load diagnostics collector. Only the module's
  owning thread can report directly to the log backend, including for a DWO
  created on a worker.
- The address-to-unit map uses `.debug_aranges` first. It uses root DIE ranges
  for units without a parsed set and clips overlaps at the start of the later
  range. The map and the symbol factory omit ranges that start at address
  zero because the linker can use zero for removed code.
- The function address map reads code ranges from concrete function and
  inline DIEs in their own units. Separate split units resolve indexed
  addresses through the skeleton unit. Later entries in DIE order win
  where ranges overlap, so a nested inline instance covers its caller.
  This also chooses the later DIE for identical ranges, as LLVM 19 does.
  LLVM 19's range split assumes nested ranges. The map also preserves the
  portions of unrelated crossing ranges outside their overlap.
- `IsStrippedSequenceStart()` is the only rule for removed code: a sequence
  that starts below `DwarfBinary::GetFirstCodeAddress()`. This matches LLDB.
  The loader takes the lowest section address with `SHF_EXECINSTR`. The
  flags and addresses are available in separate debug files.
  `LineTable` drops those sequences, and the file index ignores their files.
  Both use `LineSequenceValidator` to also reject decreasing addresses and
  commit only complete sequences. Equal addresses and zero-length sequences
  are permitted.
- The line table parser and decoder follow the DWARF standard and the rules in
  `line_tables.md`. Use only expected values from those rules in tests.
- Each unit worker scans immutable line and string section views. The unit
  context supplies the string offsets base, entry size, and contribution bounds
  for `DW_FORM_strx`. The worker's path resolver owns the names in its units'
  result slots until the caller merges them.
- `DW_LNE_define_file` can add files that the line table header doesn't have.
  File lookups go through `LineTableCache`, which decodes the program when an
  index is past the header's entries.
- Line tables with more than one operation per instruction (VLIW) fail to
  parse.
- The line table parser and decoder read untrusted data. They must check each
  length by subtraction before they add it, and their memory use must stay
  in proportion to the input. Don't reserve memory from a count in the data.
  See "Malformed input" in `line_tables.md`.
- For a standalone binary with a usable `.debug_names` index, the debugger
  initially indexes source files and builds the full DIE index on demand.
  Split DWARF uses the full index to associate skeletons with companion units.
- When `.debug_names` has no readable contribution or `force_slow_index`
  is set, `ModuleSymbolsImpl` uses the full-DIE `Index`.

## Side Effects

Using `zxdb/symbols` produces these disk, cache, and IPC side effects:

- Calling `Get()` on a `LazySymbol` or `UncachedLazySymbol` decodes DWARF DIE
  records from the binary or `.dwo` file via `SymbolFactory` and caches
  `LazySymbol::symbol_`.
- Calling `Symbol::GetFullName()`, `Symbol::GetIdentifier()`, or
  `Collection::GetSpecialType()` lazily computes and caches the formatted name,
  `Identifier`, or `SpecialType` on the `Symbol`.
- The first function address lookup scans the unit's DIE table and decodes
  concrete function ranges. The binary caches one map per unit, including
  empty maps. The map stores DIE offsets and survives DIE table eviction.
- `DwarfUnit::GetLineTable()` uses the binary's cache of decoded line tables
  keyed by unit index. The returned reference is valid until
  `DwarfBinary::ClearDwarfCaches()` or destruction of the binary.
  `DwarfBinary::GetLineFileTable()` takes a DIE from the unit and usually
  parses only the line table header.
  Both share the file tables in the binary's `LineTableCache`.
- `DwarfBinary::ClearDwarfCaches()` clears decoded line tables, file tables,
  function address maps, unit contexts, DIE tables, abbreviations, and type
  signature maps. Existing unit values can rebuild cache entries on demand.
  The owner clears caches or calls `SetSkeletonUnit()` while no other thread
  reads the binary. Clearing invalidates all borrowed context results.
  Setting a skeleton invalidates the result for that split unit. A copied
  shared pointer or DIE handle keeps its snapshot while the sections stay alive.
- Indexing a module starts the session's indexing threads on first use. See
  [Parallel indexing](#parallel-indexing). The split pass checks each individual
  DWO's file size before it starts. A missing file gets its load diagnostic and
  an empty file slot at that time.
- `ElfSymbolRecord::GetUnmangledName()` demangles and caches the name on demand.
  Loading a module builds the raw ELF name and address indices. The first
  function-name lookup or completion indexes the source spellings of defined
  ELF functions.
- On a local connection, `SystemSymbols::GetModule()` resolves symlinks in the
  module path and checks its directory before consulting `BuildIDIndex`. For a
  build ID of `xxyyyy`, it tries `.build-id/xx/yyyy.debug`, the file named by
  `.gnu_debuglink`, and that name under `.debug/`, in order. It opens these paths
  directly and requires a matching GNU build ID. The module supplies ELF and
  PLT symbols, and the companion supplies DWARF. If no companion matches,
  zxdb checks the module's own `.debug_info`, including compressed sections.
- If the module directory supplies no debug file, zxdb tries the build ID index and requests
  a symbol download when enabled. A matching stripped local module can supply
  ELF symbols while the download is pending. Processes that load the same
  local file share these tables. A later lookup checks for DWARF before
  reusing them, so a successful download can replace the fallback.
  Remote connections start with the build ID index.
- `ProcessSymbols::SetModules()` and `RetryLoadBuildID()` load and unload module
  symbols, update `TargetSymbols`, and invoke `ProcessSymbols::Notifications`
  callbacks. A later module snapshot can update a loaded module's name and
  link-map address in place when its base and build ID match.
- `DwarfExprEval::Eval()` and `SymbolDataProvider` methods issue asynchronous
  register and memory reads and writes against the target process.

## Verification

Byte fixtures pass `DwarfSections` to `DwarfBinary`. Keep the buffers
alive until the binary and its readers are finished. These tests use the
same DIE tables, abbreviation cache, unit contexts, and line parser as the
debugger. Expected values come from the encoded bytes or the DWARF standard.

File fixtures use `DwarfBinary::Load()`. They cover zlib and zstd
compression, a separate debug file and stripped library, and a `.dwo` file.
Small synthetic ELF files cover the first code address and recovery from
malformed compression headers. Package and skeleton-link tests use both in-memory sections
and compiler-generated split units. The [fixture inventory](test_data/README.md#fixture-inventory)
lists the compiler variants and their tests.

Run these commands to build and test `zxdb/symbols`:

- Build: `cmake --build build --target zxdb_symbols`
- Test: `cmake --build build --target zxdb_tests && ./build/zxdb_tests`
