// Copyright 2018 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/index.h"

#include <inttypes.h>
#include <time.h>

#include <ostream>
#include <sstream>

#include <gtest/gtest.h>

#include "src/developer/debug/shared/string_util.h"
#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die.h"
#include "src/developer/debug/zxdb/symbols/dwarf_unit.h"
#include "src/developer/debug/zxdb/symbols/index_test_support.h"
#include "src/developer/debug/zxdb/symbols/line_table.h"
#include "src/developer/debug/zxdb/symbols/module_symbols_impl.h"
#include "src/developer/debug/zxdb/symbols/source_file_indexer.h"
#include "src/developer/debug/zxdb/symbols/symbol_factory.h"
#include "src/developer/debug/zxdb/symbols/test_symbol_module.h"
#include "src/lib/fxl/strings/split_string.h"

namespace zxdb {

TEST(Index, MergeOrder) {
  using Ref = IndexNode::SymbolRef;
  using Kind = IndexNode::Kind;
  const std::string dir = TestSymbolModule::GetTestDataDir() + "fission/";
  TestSymbolModule setup(dir + "fission", "fission");
  ASSERT_TRUE(setup.Init(dir, false).ok());
  auto& binary = *setup.symbols()->binary();

  // Both partials contribute to the same names. The explicit references below put the main
  // binary before DWO 0 even though its section and offset sort later.
  auto add_unit = [&](Index& index, uint32_t unit) {
    auto skeleton = binary.GetUnitAtIndex({false, unit});
    ASSERT_TRUE(skeleton);
    index.IndexCompileUnit(*skeleton, Ref::kMainBinary);
    Ref def = unit == 0 ? Ref(Ref::kDwarf, Ref::kMainBinary, DwarfDieRef::Type(8))
                        : Ref(Ref::kDwarf, 0, DwarfDieRef::Main(0));
    Ref decl(Ref::kDwarfDeclaration, def.dwo_index(), def.die_ref());
    auto* ns = index.root().AddChild(Kind::kNamespace, "ns");
    ns->AddChild(Kind::kFunction, "f", decl);
    ns->AddChild(Kind::kFunction, "f", def);
    ns->AddChild(Kind::kVar, "v", def);
    ns->AddChild(Kind::kType, "Defined", def);
    ns->AddChild(Kind::kType, "Forward", decl);
    ns->AddChild(Kind::kType, "Promoted", unit == 0 ? decl : def);
    index.function_names().Add(Identifier("alias"), def);
    if (unit == 0)
      index.function_names().Add(
          Identifier(IdentifierQualification::kGlobal, IdentifierComponent("alias")), def);
    index.main_functions().push_back(def);
  };
  auto merged = [&](uint32_t first, uint32_t second) {
    Index dest, source;
    add_unit(dest, first);
    add_unit(source, second);
    dest.MergeFrom(source);
    dest.Finalize();
    return DumpIndex(dest);
  };

  // readelf -wiN fission gives the two skeleton IDs, names, and compilation directories.
  // All other rows come from the references inserted above.
  const auto forward = merged(0, 1);
  EXPECT_EQ(forward, merged(1, 0));
  Index one_partial;
  add_unit(one_partial, 1);
  add_unit(one_partial, 0);
  one_partial.Finalize();
  EXPECT_EQ(forward, DumpIndex(one_partial));
  EXPECT_EQ(R"(namespace "ns"
  type "Defined" def -1 offset 0x8 (.debug_types)
  type "Forward" decl -1 offset 0x8 (.debug_types)
  type "Promoted" def 0 offset 0x0
  function "f" def -1 offset 0x8 (.debug_types) decl -1 offset 0x8 (.debug_types) def 0 offset 0x0 decl 0 offset 0x0
  variable "v" def -1 offset 0x8 (.debug_types) def 0 offset 0x0
name ::"alias" def -1 offset 0x8 (.debug_types)
name "alias" def -1 offset 0x8 (.debug_types)
name "alias" def 0 offset 0x0
main def -1 offset 0x8 (.debug_types)
main def 0 offset 0x0
skeleton normal 0 0x7a1816062089c04b "." "other.dwo"
skeleton normal 1 0x5a682263ee902bd0 "." "main.dwo"
)",
            forward);
}

// Generates the symbol index of our simple test app. This may get updated if we change things
// but the important thing is that when this happens to check that the new index makes sense and
// then add it.
TEST(Index, IndexDump) {
  TestSymbolModule setup(TestSymbolModule::kCheckedIn);
  ASSERT_TRUE(setup.Init("", false).ok());

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

  // Symbol index.
  std::ostringstream out;
  index.root().Dump(out, setup.symbols()->GetSymbolFactory(), 0);
  const char kExpected[] = R"(  Namespaces:
    <<empty index string>>
      Functions:
        AnonNSFunction: {[0x14e0, 0x14ef)}
        LineLookupTest<0>: {[0x1040, 0x104f)}
        LineLookupTest<1>: {[0x1050, 0x105d)}
    my_ns
      Types:
        Base1: 0x1b3
        Base2: 0x1c3
        MyClass: 0x664
          Types:
            Inner: 0x683
              Functions:
                MyMemberTwo: {[0x1400, 0x140b)}
          Functions:
            MyMemberOne: {[0x14d0, 0x14df)}
          Variables:
            kClassStatic: 0x65b
        Struct: 0x154
          Functions:
            MyFunc: {[0x10f0, 0x1105)}
          Variables:
            kConstInt: 0x182
            kConstLongDouble: 0x18b
        StructMemberPtr: 0x287
        TypeForUsing: 0x1d3
      Functions:
        DoStructCall: {[0x1120, 0x116c)}
        GetStruct: {[0x10a0, 0x10c5)}
        GetStructMemberPtr: {[0x10d0, 0x10e1)}
        InlinedFunction: {}, {[0x12e0, 0x12e6)}
        NamespaceFunction: {[0x1410, 0x141b)}
        PassRValueRef: {[0x1110, 0x111a)}
      Variables:
        kGlobal: 0x64f
    std
      Types:
        nullptr_t: 0x363
  Types:
    ClassInTest2: 0x741
      Functions:
        FunctionInTest2: {[0x14f0, 0x14fb)}
    ForInline: 0x2b2
      Functions:
        ForInline: {[0x12b0, 0x12c4)}
        InlinedFunction: {[0x126d, 0x1276)}
    MyTemplate<my_ns::Struct, 42>: 0x124
      Functions:
        MyTemplate: {[0x11e0, 0x11f5)}
    StructWithEnums: 0xce
      Types:
        RegularEnum: 0xdd
        TypedEnum: 0x107
    VirtualBase: 0x319
      Functions:
        DoIt: {}
        VirtualBase: {[0x13e0, 0x13fc)}
    VirtualDerived: 0x2e3
      Functions:
        DoIt: {}
        VirtualDerived: {[0x13a0, 0x13df)}
    __ARRAY_SIZE_TYPE__: 0x5df
    char: 0x2ae
    int: 0x9a
    long double: 0x2a5
    signed char: 0x120
    unsigned int: 0x118
  Functions:
    CallInline: {[0x12d0, 0x12e8)}
    CallInlineMember: {[0x1200, 0x12a5)}
    DoLineLookupTest: {[0x1000, 0x1034)}
    GetIntPtr: {[0x1060, 0x1068)}
    GetNullPtrT: {[0x1320, 0x133f)}
    GetString: {[0x1070, 0x1099)}
    GetStructWithEnums: {[0x12f0, 0x131a)}
    GetTemplate: {[0x11a0, 0x11e0)}
    GetUsing: {[0x1340, 0x1359)}
    GetVirtualDerived: {[0x1360, 0x1399)}
    My2DArray: {[0x1170, 0x1193)}
    MyFunction: {[0x1420, 0x14cd)}
)";
  EXPECT_EQ(kExpected, out.str());

  // File index.
  std::ostringstream files;
  index.DumpFileIndex(files);
  const char kExpectedFiles[] =
      R"(line_lookup_symbol_test.cc -> ../../src/developer/debug/zxdb/symbols/test_data/line_lookup_symbol_test.cc -> 1 units
type_test.cc -> ../../src/developer/debug/zxdb/symbols/test_data/type_test.cc -> 1 units
zxdb_symbol_test.cc -> ../../src/developer/debug/zxdb/symbols/test_data/zxdb_symbol_test.cc -> 1 units
zxdb_symbol_test2.cc -> ../../src/developer/debug/zxdb/symbols/test_data/zxdb_symbol_test2.cc -> 1 units
)";
  EXPECT_EQ(kExpectedFiles, files.str());

  // Test that the slow indexing path produces the same result as the fast path.
  Index slow_index;
  slow_index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary, true);
  out = std::ostringstream();
  slow_index.root().Dump(out, setup.symbols()->GetSymbolFactory(), 0);
  EXPECT_EQ(kExpected, out.str());
}

TEST(Index, FindExactFunction) {
  TestSymbolModule setup(TestSymbolModule::kCheckedIn);
  ASSERT_TRUE(setup.Init("", false).ok());

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

  // Standalone function search.
  auto result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kMyFunctionName));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kMyFunctionName;

  // Standalone function inside a named namespace.
  result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kNamespaceFunctionName));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kNamespaceFunctionName;

  // Standalone function inside an anonymous namespace. Currently this is indexed as if the
  // anonymous namespace wasn't there, but this may need to change in the future.
  result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kAnonNSFunctionName));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kAnonNSFunctionName;

  // Namespace + class member function search.
  result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kMyMemberOneName));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kMyMemberOneName;

  // Same but in the 2nd compilation unit (tests unit-relative addressing).
  result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kFunctionInTest2Name));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kFunctionInTest2Name;

  // Namespace + class + struct with static member function search.
  result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kMyMemberTwoName));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kMyMemberTwoName;

  // Global variable.
  result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kGlobalName));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kGlobalName;

  // Class static variable.
  result = index.FindExact(TestSymbolModule::SplitName(TestSymbolModule::kClassStaticName));
  EXPECT_EQ(1u, result.size()) << "Symbol not found: " << TestSymbolModule::kClassStaticName;

  // Something not found.
  result = index.FindExact(TestSymbolModule::SplitName("my_ns::MyClass::NotFoundThing"));
  EXPECT_TRUE(result.empty());
}

TEST(Index, FindFileMatches) {
  TestSymbolModule setup(TestSymbolModule::kCheckedIn);
  ASSERT_TRUE(setup.Init("", false).ok());

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

  // Simple filename-only query that succeeds.
  std::vector<std::string> result = index.FindFileMatches("zxdb_symbol_test.cc");
  ASSERT_EQ(1u, result.size());
  EXPECT_TRUE(debug::StringEndsWith(result[0], "symbols/test_data/zxdb_symbol_test.cc"));

  // Save the full path for later.
  std::string full_path = result[0];

  // Simple filename-only query that fails.
  result = index.FindFileMatches("nonexistent.cc");
  EXPECT_EQ(0u, result.size());

  // Multiple path components.
  result = index.FindFileMatches("symbols/test_data/zxdb_symbol_test.cc");
  EXPECT_EQ(1u, result.size());

  // Ends-with match but doesn't start on a slash boundary.
  result = index.FindFileMatches("nt/test_data/zxdb_symbol_test.cc");
  EXPECT_EQ(0u, result.size());

  // Full path match.
  result = index.FindFileMatches(full_path);
  EXPECT_EQ(1u, result.size());

  // More-than-full path match.
  result = index.FindFileMatches("/a" + full_path);
  EXPECT_EQ(0u, result.size());
}

TEST(Index, FindFilePrefixes) {
  TestSymbolModule setup(TestSymbolModule::kCheckedIn);
  ASSERT_TRUE(setup.Init("", false).ok());

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

  // Should find both files. Order not guaranteed.
  std::vector<std::string> result = index.FindFilePrefixes("z");
  ASSERT_EQ(2u, result.size());
  EXPECT_NE(result.end(), std::find(result.begin(), result.end(), "zxdb_symbol_test.cc"));
  EXPECT_NE(result.end(), std::find(result.begin(), result.end(), "zxdb_symbol_test2.cc"));
}

// Test for a single .dwo file generated by "debug fission". This file contains the isolated symbols
// for just that compilation unit. The ELF sections have different names than in non-DWO files.
TEST(Index, IndexDwo) {
  std::string fission_data_dir = TestSymbolModule::GetTestDataDir() + "fission/";
  TestSymbolModule setup(fission_data_dir + "main.dwo", "main.dwo");
  ASSERT_TRUE(setup.Init(fission_data_dir, false).ok());

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);
  std::ostringstream out;
  index.root().Dump(out, setup.symbols()->GetSymbolFactory(), 0);

  const char kExpected[] = R"(  Types:
    char: 0x3d
    int: 0x32
    long int: 0x39
    long unsigned int: 0x1a
    short int: 0x2e
    short unsigned int: 0x26
    signed char: 0x2a
    unsigned char: 0x22
    unsigned int: 0x1e
  Functions:
    main: 0x47
)";
  EXPECT_EQ(kExpected, out.str());
}

// Tests that the main binary for "debug fission" symbols finds the references to the .dwo files.
// Compare to the ModuleSymbols.IndexFission test which constructs the index for the merged symbols
// for this binary.
TEST(Index, Fission) {
  std::string fission_data_dir = TestSymbolModule::GetTestDataDir() + "fission/";
  TestSymbolModule setup(fission_data_dir + "fission", "fission");
  ASSERT_TRUE(setup.Init(fission_data_dir, false).ok());

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);
  std::ostringstream out;
  index.root().Dump(out, setup.symbols()->GetSymbolFactory(), 0);

  // In this binary there are no symbols, everything is in the .dwo files.
  EXPECT_EQ("", out.str());

  // There should be two .dwo refs.
  ASSERT_EQ(2u, index.dwo_refs().size());
  EXPECT_EQ("other.dwo", index.dwo_refs()[0].dwo_name);
  EXPECT_EQ("main.dwo", index.dwo_refs()[1].dwo_name);
}

TEST(Index, UnitDieLookup) {
  TestSymbolModule setup(TestSymbolModule::kCheckedIn);
  ASSERT_TRUE(setup.Init("", false).ok());
  DwarfBinary* binary = setup.symbols()->binary();
  auto unit = binary->GetUnitAtIndex(UnitIndex(false, 0));
  auto other = binary->GetUnitAtIndex(UnitIndex(false, 1));
  ASSERT_TRUE(unit);
  ASSERT_TRUE(other);

  ASSERT_GT(unit->GetDieCount(), 1u);
  DwarfDie root = unit->GetDieAtIndex(0);
  ASSERT_TRUE(root);
  EXPECT_EQ(root, unit->GetUnitDie());
  EXPECT_EQ(0u, unit->GetIndexForDie(root));
  DwarfDie child = root.first_child();
  ASSERT_TRUE(child);
  EXPECT_EQ(child, unit->GetDieAtIndex(1));
  EXPECT_EQ(1u, unit->GetIndexForDie(child));
  DwarfDieRef ref = unit->GetDieRef(child.offset());
  EXPECT_EQ(child, unit->GetDieAtOffset(ref));
  EXPECT_EQ(child, binary->GetDieAtOffset(ref, false));
  EXPECT_FALSE(other->GetDieAtOffset(ref));
  EXPECT_EQ(std::nullopt, other->GetIndexForDie(child));

  EXPECT_EQ(std::nullopt, unit->GetIndexForDie({}));
  EXPECT_FALSE(unit->GetDieAtOffset({}));
  EXPECT_FALSE(binary->GetDieAtOffset({}, false));
  EXPECT_FALSE(unit->GetDieAtOffset(DwarfDieRef::Main(0)));  // Unit header.
  EXPECT_FALSE(binary->GetDieAtOffset(DwarfDieRef::Main(0), false));
}

// Verifies that Index::CreateIndex evicts each compilation unit's decoded DIE table immediately
// after indexing that unit rather than accumulating all units' DIE tables in memory.
TEST(Index, CreateIndexEvictsUnitCaches) {
  TestSymbolModule setup(TestSymbolModule::kCheckedIn);
  ASSERT_TRUE(setup.Init("", false).ok());

  DwarfBinary* binary = setup.symbols()->binary();
  ASSERT_GT(binary->GetNormalUnitCount(), 1u);

  auto unit0 = binary->GetUnitAtIndex(UnitIndex(false, 0));
  ASSERT_TRUE(unit0);

  // Once the tree is loaded, a root-only lookup can see its children.
  ASSERT_TRUE(unit0->GetUnitDie());
  EXPECT_TRUE(unit0->GetUnitDie(DwarfDie::Load::kRootOnly).first_child());

  Index index;
  index.CreateIndex(*binary, IndexNode::SymbolRef::kMainBinary);

  // After CreateIndex completes (without an explicit ClearDwarfCaches call), every unit's non-root
  // DIEs should have been evicted at the end of IndexCompileUnit.
  for (uint32_t i = 0; i < binary->GetNormalUnitCount(); ++i) {
    auto unit = binary->GetUnitAtIndex(UnitIndex(false, i));
    ASSERT_TRUE(unit);
    EXPECT_FALSE(unit->GetUnitDie(DwarfDie::Load::kRootOnly).first_child());
  }

  // Subsequent on-demand queries on the unit should lazily re-extract the DIEs and line table.
  EXPECT_TRUE(unit0->GetUnitDie().first_child());
  EXPECT_GT(unit0->GetLineTable().files().size(), 0u);
}

// Enable and substitute a path on your system to dump the index for a DWARF file.
#if 0
TEST(Index, DumpIndex) {
  TestSymbolModule setup("/path/to/symbol/file/goes.here", "test");
  ASSERT_TRUE(setup.Init("", false).ok());

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

  std::cout << index.main_functions().size() << " main function(s) found.\n\n";

  std::cout << "Symbol index dump:\n";
  index.root().Dump(std::cout, setup.symbols()->symbol_factory(), 1);

  std::cout << "File index dump:\n";
  index.DumpFileIndex(std::cout);
}
#endif

// Configure ZXDB_INDEX_BENCHMARK_BINARY to enable the indexing benchmark.
#if defined(ZXDB_INDEX_BENCHMARK_BINARY)
static int64_t GetTickMicroseconds() {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);

  constexpr int64_t kMicrosecondsPerSecond = 1000000;
  constexpr int64_t kNanosecondsPerMicrosecond = 1000;

  int64_t result = ts.tv_sec * kMicrosecondsPerSecond;
  result += (ts.tv_nsec / kNanosecondsPerMicrosecond);
  return result;
}

TEST(Index, BenchmarkIndexing) {
  const char kFilename[] = ZXDB_INDEX_BENCHMARK_BINARY;
  int64_t begin_us = GetTickMicroseconds();

  TestSymbolModule setup(kFilename, "");
  Err err = setup.Init("", false);
  ASSERT_TRUE(err.ok()) << err.msg();

  int64_t load_complete_us = GetTickMicroseconds();

  Index index;
  index.CreateIndex(*setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

  int64_t index_complete_us = GetTickMicroseconds();

  // The index runs the source file work on worker threads during DIE indexing. Measure that work
  // alone with different thread counts. "Default" is the count that the index uses.
  printf("\nIndexing results for %s:\n   Load: %" PRId64 " µs\n  Index: %" PRId64 " µs\n",
         kFilename, load_complete_us - begin_us, index_complete_us - load_complete_us);
  DwarfBinary& binary = *setup.symbols()->binary();
  for (std::optional<size_t> thread_count :
       std::vector<std::optional<size_t>>{std::nullopt, 0, 1, 2, 4, 6}) {
    int64_t source_files_begin_us = GetTickMicroseconds();
    SourceFileIndexer source_files(CollectLineTableJobs(binary), {.thread_count = thread_count});
    size_t workers = source_files.worker_count();
    SourceFileIndexer::FileIndex files;
    source_files.FinishInto(&files);
    int64_t source_files_us = GetTickMicroseconds() - source_files_begin_us;

    printf("  Source files alone, %s %zu workers: %" PRId64 " µs, %zu files\n",
           thread_count ? "with" : "default", workers, source_files_us, files.size());
  }
  printf("\n");
}

#endif  // End indexing benchmark.

}  // namespace zxdb
