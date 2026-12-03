# Test data for zxdb

This is used for the symbol parsing tests.

There are two flavors of tests. Some build the symbol test and run on that, expecting to find
certain symbol patterns.

Tests that rely heavily on the binary layout use the checked-in version to avoid compiler and
platform variations.

## Fixture inventory

Paths are relative to the test data directory beside `zxdb_tests`. The compiler
matrix uses the same source so tests can check the same symbols at different
optimization levels and DWARF widths. The shared checks are in
`dwarf_fixture_unittest.cc`. The last column also names existing tests that
cover a fixture's specific behavior.

| Variant | Fixture | Characterization tests |
| --- | --- | --- |
| Checked-in Clang DWARF 5 | `libsymbol_test_so.targetso`, its stripped companion `libsymbol_test_so_stripped.targetso`, and its copy at `build_id/.build-id/9e/b335ffa35de20c.debug` | `SymbolLibrary.Symbols`, `Index.IndexDump`, `ModuleSymbols` line and global lookups, `BuildIDIndex.IndexBuildIdDir` |
| Clang DWARF 5, zstd, `.debug_names` | `libzxdb_symbol_test.targetso` | `SymbolLibrary.Symbols`, `DwarfBinary.ZstdCompressedSections`, `DwarfDebugNamesTest.LookupBuiltBinary`, `ModuleSymbols.ResolveGlobalVariableExprloc` |
| Stripped program with separate zlib DWARF 5 and `.debug_names` | `elf_sections/symbols.so` and `symbols.debug` | `SymbolLibrary.Symbols`, `DwarfBinary.SeparateDebugFile` |
| Clang DWARF 4, DWARF 5, DWARF64 | `line_table/{clang_dwarf4,clang_dwarf4_lld_tombstone,clang_dwarf5_gc,clang_dwarf64}.so` | `LineTableFixture.Symbols`, `LineProgramBinary.FixtureSourceLines` and `StrippedCode` |
| GCC DWARF 4 and 5 | `line_table/{gcc_dwarf4_gc,gcc_dwarf5}.so` | Same line-table matrix |
| Checked-in GCC split DWARF 5 | `fission/fission`, `main.dwo`, `other.dwo` | `DwarfFixture.CheckedInFission`, `Index.IndexDwo`, `ModuleSymbols.FissionAddress`, `FunctionAddressMap.SeparateDwoUsesSkeletonAddresses` |
| Clang split DWARF 5 with a type unit and `.debug_names` | `line_table_split/clang_split.{so,dwo}`, also copied to `line_table/clang_split.dwo` | `DwarfFixture.SplitTypeUnit`, `ModuleSymbols.SplitCompileUnitForAddress`, `LineProgramBinary.DwoTypeUnitLineTable` |
| Clang split TUs with one signature and different secondary DIE offsets | `foreign_type_unit/copies.so`, `line{10,300}/same.dwo`, and `retained.dwp` | `ForeignTypeUnitFixture.SecondaryDieOwnership`, `Index.ParallelPackageUnits` (both CUs resolve a template argument through the shared TU) |
| Clang and GCC GNU split DWARF 4 | `line_table_split/{clang_split4,gcc_split4}`, each with `.so`, `.dwo`, and `_first.dwo` | `GnuSplitFixture.CompilationUnits`, `GnuSplitDwarf.ResolveFunctionAndVariable` |
| GNU DWARF 4 packages | `line_table_split/clang_split4.dwp` with both CUs, `partial.dwp` with only the second, and `clang_split4.debug` with the skeletons | `GnuSplitFixture.CompilationUnits/package`, `DwarfFixture.DiscoverPackage` |
| DWARF 5 package with a type unit indexed by the skeleton's `.debug_names` | `line_table/clang_split.dwp` with the linked Clang skeleton | `DwarfFixture.DiscoverPackageWithTypeUnit` |
| GCC DWARF 4 and 5 type units | `type_unit/gcc_dwarf{4,5}.so` | `DwarfBinary.Dwarf4TypeUnits` and `Dwarf5TypeUnits`, `DwarfSymbolFactory.TypeUnitReference`, `DwarfFixture.TypeUnitFunctions` |
| Rust | `rust/rust_fixture.so` | `DwarfFixture.Rust` |
| Clang optimized inline parameters and indexed low PCs | `inline_params/clang_inline_params.so`, `addrx_offset/clang_addrx_offset.so` | `DwarfFixture.InlineParameters` and `AddrxOffset`, `DwarfSymbolFactory.InlinedParameterOrder` and `AddrxOffsetLowPc` |
| Clang from IR, with and without `.debug_names` | `function_names/{Dwarf,Disable}.so` | `DwarfFixture.FunctionNames`, `PermissiveInputLocation.AlternateFunctionNames` |
| Hand-written DWARF 5 | `specification/specification.so`, `data_forms/data_forms.so`, `function_address/function_address.so` | `DwarfFixture.AssemblyUnits`, `DwarfSymbolFactory` specification and data-form tests, `FunctionAddressMap.InlinesAndCrossingRanges` |
| Optional upstream Rust async binary | `rust_symbol_test.targetexe` (CIPD) | `ModuleSymbols.ResolveLineInputLocation_Await` |

The GCC, LLD, Rust compiler, and packager cases run when those tools are
available. The checked-in fission sources contain functions and scalar types.
The IR and assembly fixtures exercise only the DIEs their sources define.
`small_test_file.elf` supplies a build ID for `BuildIDIndex` tests and has
no DWARF units.

## To generate the binaries

  * On x64 copy the generated `libzxdb_symbol_test.so` that includes symbols to
    `libsymbol_test_so.targetso`. As of this writing, the compiled file will be something
    like: `$FUCHSIA_OUT_DIR/arm64-shared/lib.unstripped/libzxdb_symbol_test.so`

  * Copy the stripped version from `$FUCHSIA_OUT_DIR/arm64-shared/libzxdb_symbol_test.so` to
    `libsymbol_test_so_stripped.targetso`

# Rust symbol data

The build compiles the small standalone Rust fixture when rustc is available.
The default Fuchsia jiri configuration downloads the larger upstream async fixture from CIPD.

# Large tests

There are some additional binaries that are too large to include with every checkout. These are
used by the `zxdb_large_tests` target and appear in `//prebuilt/test_data/debug/large_test_data`.

To make these work you need to download them and enable the target that requires them.

### Downloading the large test data

This package is Google-internal-only so we have the option to add different binaries regardless of
licences or whether they're unreleased. To opt-in to downloading these binaries:

```
jiri init -fetch-optional=zxdb-large-test-data
jiri update
```

If that doesn't work, it's possible you need the internal version of the integration repository
checked out. See the Google-internal checkout instructions for how to do this.

### Enabling the zxdb large tests

The CMake build doesn't build the large tests in
`module_symbols_impl_largetest.cc`. The upstream GN build had a
`include_zxdb_large_tests` flag for them.

## Adding to the large test data

The file `large_test_data.yaml` in this directory is the CIPD specification for the package. To add
files, add them to `//prebuilt/test_data/debug/large_test_data` alongside the existing ones. Add
the file names to the .yaml file. _Be sure to add licenses and READMEs for each file added,
including whether it needs to be internal-only or not._

Each package is identified by a version tag. This tag will be used later to specify which package
to fetch. We use the tag name `git_revision:...` where "..." is the git hash of the current
tip-of-tree. This way it's always unique (otherwise the tags are basically free-form).

Copy `large_test_data.yaml` from this directory to `//prebuilt/test_data/debug/large_test_data`
since CIPD wants everything to be in the same directory while it's working. Be sure to check in the
final version to this directory so it's always current.

The atomic way to make a package and upload with a version tag is (don't forget to replace the git
hash!)

```
cipd pkg-build -pkg-def large_test_data.yaml -out large_test_data.cipd
cipd pkg-register -tag git_revision:GIT_HASH_GOES_HERE large_test_data.cipd
```

The other way to do this is make and upload a package and set the version tag later. To build and
upload:

```
cipd create -pkg-def large_test_data.yaml
```

To list the instances of this package once uploaded:

```
cipd instances fuchsia_internal/test_data/debug/large_test_data
```

To see the version tag, specify the "instance ID" from the above list:

```
cipd describe fuchsia_internal/test_data/debug/large_test_data -version FZIh6hPkZOZa7vbUXjLjUnfzu3tYxnZ-NRHLyf2HnrMC
```

To explicitly set a version tag for an instance:

```
cipd set-tag fuchsia_internal/test_data/debug/large_test_data -version FZIh6hPkZOZa7vbUXjLjUnfzu3tYxnZ-NRHLyf2HnrMC -tag git_revision:fa316074ae0f53a2562c76cb4637b6f2892b02f7
```

## Adding to or updating rust test data

Adding files or updating the binaries contained in the rust directory is exactly the same as for the
large test data described above, except use the `rust_test_data.yaml` file instead.

`rust/rust_symbol_test.rs` is the source of the `rust_symbol_test` binary in the CIPD package. The
CMake build doesn't compile it. Pass the binary to CMake with
`-DZXDB_RUST_TEST_BINARY=/path/to/rust_symbol_test`. The tests use line numbers from this source,
so keep the source and the binary in sync.

## Fetch configuration

To cause the package to be downloaded, there is an entry in
`//manifests/prebuilts`. Substitute the tag you specified for the CIPD package
in the "version" field in that file.

Don't forget to run `//manifests/update-lockfiles.sh` after making changes to `prebuilts`!

Note that the "attributes" attribute specified that this package won't be downloaded unless the user
opts-in as described earlier.

To test that the updated manifest works:

```
jiri fetch-packages -local-manifest-project=fuchsia
```
