// Copyright 2018 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/index.h"

#include <inttypes.h>
#include <time.h>

#include <algorithm>
#include <array>
#include <barrier>
#include <filesystem>
#include <ostream>
#include <sstream>
#include <thread>

#include <gtest/gtest.h>

#include "src/developer/debug/shared/logging/logging.h"
#include "src/developer/debug/shared/string_util.h"
#include "src/developer/debug/zxdb/common/worker_pool.h"
#include "src/developer/debug/zxdb/expr/template_type_extractor.h"
#include "src/developer/debug/zxdb/symbols/dwarf/dwarf_section_builder.h"
#include "src/developer/debug/zxdb/symbols/dwarf_attr.h"
#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die.h"
#include "src/developer/debug/zxdb/symbols/dwarf_form.h"
#include "src/developer/debug/zxdb/symbols/dwarf_unit.h"
#include "src/developer/debug/zxdb/symbols/index_test_support.h"
#include "src/developer/debug/zxdb/symbols/line_program_test_util.h"
#include "src/developer/debug/zxdb/symbols/line_table.h"
#include "src/developer/debug/zxdb/symbols/module_indexer.h"
#include "src/developer/debug/zxdb/symbols/module_symbols_impl.h"
#include "src/developer/debug/zxdb/symbols/source_file_indexer.h"
#include "src/developer/debug/zxdb/symbols/symbol_factory.h"
#include "src/developer/debug/zxdb/symbols/symbol_load_diagnostics.h"
#include "src/developer/debug/zxdb/symbols/test_symbol_module.h"
#include "src/lib/files/scoped_temp_dir.h"
#include "src/lib/fxl/strings/split_string.h"

namespace zxdb {

namespace {

// Unit zero declares Io::f. Each other unit defines it through DW_FORM_ref_addr and marks it
// as a main subprogram.
struct CrossUnitFunctions {
  explicit CrossUnitFunctions(bool corrupt_declarations = false, unsigned definitions = 2) {
    constexpr AbbrevTable::AttributeSpec declaration_attrs[] = {
        {static_cast<uint64_t>(DwarfAttr::kName), static_cast<uint64_t>(DwarfForm::kString)},
        {static_cast<uint64_t>(DwarfAttr::kDeclaration),
         static_cast<uint64_t>(DwarfForm::kFlagPresent)}};
    constexpr AbbrevTable::AttributeSpec definition[] = {
        {static_cast<uint64_t>(DwarfAttr::kSpecification),
         static_cast<uint64_t>(DwarfForm::kRefAddr)},
        {static_cast<uint64_t>(DwarfAttr::kLowPc), static_cast<uint64_t>(DwarfForm::kAddr)},
        {static_cast<uint64_t>(DwarfAttr::kMainSubprogram),
         static_cast<uint64_t>(DwarfForm::kFlagPresent)}};
    DwarfSectionBuilder table(abbrev, Endian::kLittle);
    table.AbbrevDeclaration(1, static_cast<uint64_t>(DwarfTag::kCompileUnit), true);
    table.AbbrevDeclaration(2, static_cast<uint64_t>(DwarfTag::kClassType), true,
                            std::span(declaration_attrs).first<1>());
    table.AbbrevDeclaration(3, static_cast<uint64_t>(DwarfTag::kSubprogram), false,
                            declaration_attrs);
    table.AbbrevDeclaration(4, static_cast<uint64_t>(DwarfTag::kSubprogram), false, definition);
    table.EndAbbrevTable();

    DwarfSectionBuilder writer(info, Endian::kLittle);
    auto unit = writer.BeginUnit({});
    writer.Uleb(1);
    writer.Uleb(2);
    writer.CString("Io");
    size_t declaration = info.size();
    writer.Uleb(3);
    writer.CString("f");
    writer.Uleb(corrupt_declarations ? 5 : 0);
    writer.Uleb(0);
    writer.EndUnit(unit);
    for (unsigned i = 0; i < definitions; ++i) {
      auto cu = writer.BeginUnit({});
      writer.Uleb(1);
      writer.Uleb(4);
      writer.Offset(declaration, 4);
      writer.Address(0x1000 + i * 16, 8);
      writer.Uleb(0);
      writer.EndUnit(cu);
    }
  }

  DwarfSections sections() const { return {.info = info, .abbrev = abbrev}; }
  std::vector<uint8_t> abbrev, info;
};

// Use a fresh pool for each limit so a small fixture can't pass by taking the inline path.
std::string CheckParallelIndexes(DwarfBinary& binary, const std::string& build_dir = {},
                                 fit::function<void(const ModuleIndexerResult&)> check = {}) {
  std::string expected;
  auto diagnostics = binary.CollectLoadDiagnostics();
  // The small fixtures normally merge by root map. Also exercise the large-pass shard layout
  // and an odd shard count on the same inputs.
  struct Layout {
    size_t workers;
    uint32_t shards;
  };
  for (bool slow : {false, true}) {
    SCOPED_TRACE(slow);
    for (Layout layout : {Layout{1, 0}, Layout{2, 0}, Layout{8, 0}, Layout{8, 32}, Layout{8, 7}}) {
      SCOPED_TRACE(testing::Message()
                   << layout.workers << " workers, " << layout.shards << " shards");
      WorkerPool pool(8);
      auto indexed = IndexModule(pool, {}, binary, build_dir, ParseQualifiedFunctionName,
                                 {.max_workers = layout.workers,
                                  .min_parallel_bytes = 0,
                                  .force_slow_path = slow,
                                  .shard_count_for_testing = layout.shards});
      if (check)
        check(indexed);
      auto dump = DumpIndex(*indexed.index);
      if (expected.empty())
        expected = dump;
      else
        EXPECT_EQ(expected, dump);
      if (layout.workers == 1)
        EXPECT_EQ(pool.thread_count_for_testing(), 0u);
      else
        EXPECT_GT(pool.thread_count_for_testing(), 0u);
    }
  }
  return expected;
}

// The two skeletons in each fixture name the compile units in the supplied (file, unit) order.
std::string CheckSplitIndexes(DwarfBinary& binary, const std::string& build_dir,
                              const std::vector<std::filesystem::path>& files,
                              const std::vector<std::pair<size_t, uint32_t>>& details) {
  return CheckParallelIndexes(binary, build_dir, [&](const ModuleIndexerResult& result) {
    ASSERT_EQ(files.size(), result.dwos.size());
    for (size_t i = 0; i < files.size(); ++i) {
      ASSERT_TRUE(result.dwos[i]);
      auto& dwo = *result.dwos[i];
      EXPECT_EQ(files[i], std::filesystem::path(dwo.GetName()).lexically_normal());
      // A root-only parse reads one DIE. A larger table survived indexing, for example when
      // both CUs in retained.dwp followed the signature of the already indexed Shared TU.
      for (uint32_t u = 0; u < dwo.GetDWOUnitCount(); ++u) {
        auto unit = dwo.GetUnitAtIndex({true, u});
        EXPECT_EQ(1u, unit->GetUnitDie(DwarfDie::Load::kRootOnly).unit_die_count())
            << files[i] << " unit " << u;
      }
    }
    ASSERT_EQ(details.size(), result.details_units.size());
    for (uint32_t i = 0; i < details.size(); ++i) {
      UnitIndex skeleton(false, i);
      auto [file, unit] = details[i];
      auto it = result.details_units.find(skeleton);
      ASSERT_NE(it, result.details_units.end());
      auto& dwo = *result.dwos[file];
      EXPECT_EQ(&dwo, it->second.GetBinary());
      EXPECT_EQ(UnitIndex(true, unit), it->second.GetUnitIndex());
      auto link = dwo.GetSkeletonUnit({true, unit});
      EXPECT_EQ(&binary, link.binary);
      EXPECT_EQ(skeleton, link.index);
      for (UnitIndex type : dwo.ReadSplitUnits().type_units) {
        auto type_link = dwo.GetSkeletonUnit(type);
        if (files[file].extension() == ".dwp") {
          EXPECT_EQ(nullptr, type_link.binary);
        } else {
          EXPECT_EQ(&binary, type_link.binary);
          EXPECT_EQ(skeleton, type_link.index);
        }
      }
    }
  });
}

}  // namespace

TEST(Index, ConcurrentCrossUnitReferences) {
  CrossUnitFunctions fixture;
  DwarfBinary binary(fixture.sections());
  auto diagnostics = binary.CollectLoadDiagnostics();
  [[maybe_unused]] auto phase = binary.BeginIndexing();
  std::array<Index, 3> partials;
  std::barrier start(partials.size());
  std::vector<std::thread> workers;
  for (uint32_t i = 0; i < partials.size(); ++i) {
    workers.emplace_back([&, i] {
      start.arrive_and_wait();
      auto unit = binary.GetUnitAtIndex({false, i});
      ASSERT_TRUE(unit);
      partials[i].IndexCompileUnit(*unit, IndexNode::SymbolRef::kMainBinary);
    });
  }
  for (auto& worker : workers)
    worker.join();

  Index merged;
  for (auto& partial : partials)
    merged.MergeFrom(partial);
  merged.Finalize();
  // The class follows the first 12-byte header and root code. Each definition follows its CU root.
  EXPECT_EQ(R"(type "Io" def -1 offset 0xd
  function "f" def -1 offset 0x23 def -1 offset 0x3e
main def -1 offset 0x23
main def -1 offset 0x3e
)",
            DumpIndex(merged));
}

TEST(Index, SmallPassMergesIntoExistingScope) {
  CrossUnitFunctions fixture;
  DwarfBinary main(fixture.sections()), companion(fixture.sections());
  auto diagnostics = companion.CollectLoadDiagnostics();
  WorkerPool pool(2);
  Index index;
  // Both files encode Io and its two definitions of f at the same offsets. Both type references
  // and all four function references survive the second pass in file and offset order.
  index.CreateIndex(pool, main, IndexNode::SymbolRef::kMainBinary);
  index.CreateIndex(pool, companion, 0, {.min_parallel_bytes = 0});
  index.Finalize();
  EXPECT_EQ(R"(type "Io" def -1 offset 0xd def 0 offset 0xd
  function "f" def -1 offset 0x23 def -1 offset 0x3e def 0 offset 0x23 def 0 offset 0x3e
main def -1 offset 0x23
main def -1 offset 0x3e
main def 0 offset 0x23
main def 0 offset 0x3e
)",
            DumpIndex(index));
}

TEST(Index, ParallelCrossUnitMainFunctions) {
  CrossUnitFunctions fixture(false, 8);
  DwarfBinary binary(fixture.sections());
  auto dump = CheckParallelIndexes(binary);
  // Each definition references the declaration of Io::f and sets DW_AT_main_subprogram.
  // The first definition follows its CU header and root at offset 0x23.
  EXPECT_NE(dump.find("  function \"f\" def -1 offset 0x23"), std::string::npos);
  EXPECT_NE(dump.find("main def -1 offset 0x23\nmain def -1 offset 0x3e\n"), std::string::npos);
}

TEST(Index, ParallelRecoveredFunctionNames) {
  constexpr AbbrevTable::AttributeSpec attrs[] = {
      {static_cast<uint64_t>(DwarfAttr::kLinkageName), static_cast<uint64_t>(DwarfForm::kString)},
      {static_cast<uint64_t>(DwarfAttr::kLowPc), static_cast<uint64_t>(DwarfForm::kAddr)}};
  std::vector<uint8_t> abbrev, info;
  DwarfSectionBuilder table(abbrev, Endian::kLittle);
  table.AbbrevDeclaration(1, static_cast<uint64_t>(DwarfTag::kCompileUnit), true);
  table.AbbrevDeclaration(2, static_cast<uint64_t>(DwarfTag::kSubprogram), false, attrs);
  table.EndAbbrevTable();

  std::ostringstream expected;
  DwarfSectionBuilder writer(info, Endian::kLittle);
  for (unsigned i = 0; i < 8; ++i) {
    auto cu = writer.BeginUnit({});
    writer.Uleb(1);
    // The linkage name encodes Io::f(). Record each definition's offset before writing its DIE.
    expected << R"(name ::"Io"; ::"f" def -1 offset 0x)" << std::hex << info.size() << '\n';
    writer.Uleb(2);
    writer.CString("_ZN2Io1fEv");
    writer.Address(0x1000 + 16 * i, 8);
    writer.Uleb(0);
    writer.EndUnit(cu);
  }
  DwarfBinary binary(DwarfSections{.info = info, .abbrev = abbrev});
  EXPECT_EQ(expected.str(), CheckParallelIndexes(binary));
}

TEST(Index, ParallelNestedScopes) {
  constexpr AbbrevTable::AttributeSpec named[] = {
      {static_cast<uint64_t>(DwarfAttr::kName), static_cast<uint64_t>(DwarfForm::kString)}};
  constexpr AbbrevTable::AttributeSpec decl[] = {named[0],
                                                 {static_cast<uint64_t>(DwarfAttr::kDeclaration),
                                                  static_cast<uint64_t>(DwarfForm::kFlagPresent)}};
  constexpr AbbrevTable::AttributeSpec function[] = {
      named[0],
      {static_cast<uint64_t>(DwarfAttr::kLowPc), static_cast<uint64_t>(DwarfForm::kAddr)}};
  constexpr AbbrevTable::AttributeSpec definition[] = {
      {static_cast<uint64_t>(DwarfAttr::kSpecification),
       static_cast<uint64_t>(DwarfForm::kRefAddr)},
      function[1]};
  std::vector<uint8_t> abbrev, info;
  DwarfSectionBuilder table(abbrev, Endian::kLittle);
  table.AbbrevDeclaration(1, static_cast<uint64_t>(DwarfTag::kCompileUnit), true);
  table.AbbrevDeclaration(2, static_cast<uint64_t>(DwarfTag::kClassType), true, named);
  table.AbbrevDeclaration(3, static_cast<uint64_t>(DwarfTag::kClassType), false, decl);
  table.AbbrevDeclaration(4, static_cast<uint64_t>(DwarfTag::kSubprogram), false, function);
  table.AbbrevDeclaration(5, static_cast<uint64_t>(DwarfTag::kNamespace), true);
  table.AbbrevDeclaration(6, static_cast<uint64_t>(DwarfTag::kSubprogram), false, decl);
  table.AbbrevDeclaration(7, static_cast<uint64_t>(DwarfTag::kSubprogram), false, definition);
  table.EndAbbrevTable();

  // Capture the encoded offsets. The first CU declares Outer. Each subsequent CU defines it
  // with two nested classes and a method.
  std::ostringstream outer, inner, leaf, methods, top, hidden;
  auto ref = [&] {
    std::ostringstream out;
    out << " def -1 offset 0x" << std::hex << info.size();
    return out.str();
  };
  DwarfSectionBuilder writer(info, Endian::kLittle);
  auto write_function = [&](const char* name) {
    writer.Uleb(4);
    writer.CString(name);
    writer.Address(0x1000, 8);
  };
  size_t method_decl;
  for (int i = 0; i < 8; ++i) {
    auto cu = writer.BeginUnit({});
    writer.Uleb(1);
    outer << (i == 0 ? " decl -1 offset 0x" : " def -1 offset 0x") << std::hex << info.size();
    writer.Uleb(i == 0 ? 3 : 2);
    writer.CString("Outer");
    if (i > 0) {
      inner << ref();
      writer.Uleb(2);
      writer.CString("Inner");
      leaf << " decl -1 offset 0x" << std::hex << info.size();
      writer.Uleb(3);
      writer.CString("Leaf");
      writer.Uleb(0);
      if (i == 1) {
        method_decl = info.size();
        writer.Uleb(6);
        writer.CString("method");
      }
      methods << ref();
      write_function("method");
      writer.Uleb(0);
    }
    if (i == 7) {
      // The slow insertion through this cross-unit declaration must meet the fast insertions.
      methods << ref();
      writer.Uleb(7);
      writer.Offset(method_decl, 4);
      writer.Address(0x2000, 8);
    }
    top << ref();
    write_function("Outer");
    writer.Uleb(5);
    hidden << ref();
    write_function("hidden");
    writer.Uleb(0);
    writer.Uleb(0);
    writer.EndUnit(cu);
  }
  DwarfBinary binary(DwarfSections{.info = info, .abbrev = abbrev});
  EXPECT_EQ("namespace \"\"\n  function \"hidden\"" + hidden.str() + "\ntype \"Outer\"" +
                outer.str() + "\n  type \"Inner\"" + inner.str() + "\n    type \"Leaf\"" +
                leaf.str() + "\n" + "  function \"method\"" + methods.str() +
                "\nfunction \"Outer\"" + top.str() + "\n",
            CheckParallelIndexes(binary));
}

TEST(Index, ParallelTypeUnits) {
  for (int version : {4, 5}) {
    std::string file = TestSymbolModule::GetTestDataDir() + "type_unit/gcc_dwarf" +
                       std::to_string(version) + ".so";
    if (!std::filesystem::exists(file))
      GTEST_SKIP() << "The GCC type unit fixture is unavailable.";
    TestSymbolModule setup(file, "");
    ASSERT_TRUE(setup.Init("", false).ok());
    auto dump = CheckParallelIndexes(*setup.symbols()->binary());
    // readelf -wi puts TypeUnitOuter's structure DIE at 0x25 in .debug_types (DWARF 4)
    // and 0x26 in .debug_info (DWARF 5).
    std::string ref = version == 4 ? "0x25 (.debug_types)" : "0x26";
    EXPECT_NE(dump.find("type \"TypeUnitOuter\" def -1 offset " + ref + "\n"), std::string::npos);
  }
}

TEST(Index, ParallelSkeletonUnits) {
  std::string dir = TestSymbolModule::GetTestDataDir() + "fission/";
  TestSymbolModule setup(dir + "fission", "");
  ASSERT_TRUE(setup.Init(dir, false).ok());
  // fission/build.sh links other.o before main.o. Each DWO contains one CU at offset zero.
  auto dump = CheckSplitIndexes(*setup.symbols()->binary(), dir,
                                {dir + "other.dwo", dir + "main.dwo"}, {{0, 0}, {1, 0}});
  // The skeletons encode other.dwo before main.dwo in .debug_info.
  auto other = dump.find("\"other.dwo\"\n");
  auto main = dump.find("\"main.dwo\"\n");
  ASSERT_NE(main, std::string::npos);
  EXPECT_LT(other, main);

  // readelf -SW gives 0x66 bytes of skeletons and 0xaf bytes of lines. Only the two DWO
  // files exceed 1 KiB, so any session pool threads must have started in the split pass.
  auto& binary = *setup.symbols()->binary();
  auto diagnostics = binary.CollectLoadDiagnostics();
  WorkerPool pool(2);
  IndexModule(pool, {}, binary, dir, nullptr, {.min_parallel_bytes = 1024});
  EXPECT_GT(pool.thread_count_for_testing(), 0u);
}

TEST(Index, UnavailableIndividualDwoFiles) {
  const std::string dir = TestSymbolModule::GetTestDataDir() + "fission/";
  TestSymbolModule setup(dir + "fission", "");
  ASSERT_TRUE(setup.Init(dir, false).ok());
  auto& binary = *setup.symbols()->binary();
  files::ScopedTempDir temp;
  for (bool directories : {false, true}) {
    SCOPED_TRACE(directories);
    auto diagnostics = binary.CollectLoadDiagnostics();
    // fission's skeletons specify "." as the compilation directory. Get the exact load errors
    // for those paths, first with missing files, then with directories of unknown file size.
    for (const char* name : {"other.dwo", "main.dwo"}) {
      std::string path = temp.path() + "/./" + name;
      if (directories)
        ASSERT_TRUE(std::filesystem::create_directory(path));
      ASSERT_FALSE(binary.LoadCompanion(path, {}));
    }
    auto expected = diagnostics->TakeProblems().messages;
    ASSERT_EQ(2u, expected.size());

    WorkerPool pool(2);
    auto result = IndexModule(pool, {}, binary, temp.path(), nullptr, {.min_parallel_bytes = 1024});
    ASSERT_EQ(2u, result.dwos.size());
    EXPECT_FALSE(result.dwos[0]);
    EXPECT_FALSE(result.dwos[1]);
    EXPECT_TRUE(result.details_units.empty());
    EXPECT_EQ(directories, pool.thread_count_for_testing() > 0);
    auto actual = diagnostics->TakeProblems().messages;
    std::ranges::sort(expected);
    std::ranges::sort(actual);
    EXPECT_EQ(expected, actual);
  }
}

TEST(Index, ParallelPackageUnits) {
  const std::string dir = TestSymbolModule::GetTestDataDir() + "foreign_type_unit/";
  if (!std::filesystem::exists(dir + "retained.dwp"))
    GTEST_SKIP() << "Optional packager unavailable.";
  files::ScopedTempDir temp;
  auto program = temp.path() + "/copies.so";
  ASSERT_TRUE(std::filesystem::copy_file(dir + "copies.so", program));
  ASSERT_TRUE(std::filesystem::copy_file(dir + "retained.dwp", program + ".dwp"));
  TestSymbolModule setup(program, "");
  ASSERT_TRUE(setup.Init(dir, false).ok());
  // readelf -wiN shows the retained Shared TU first, then the line10 and line300 CUs.
  auto dump =
      CheckSplitIndexes(*setup.symbols()->binary(), dir, {program + ".dwp"}, {{0, 1}, {0, 2}});
  EXPECT_NE(dump.find(R"(type "Shared" def 0 )"), std::string::npos);
  // Both CUs instantiate ReadMember<Shared>. The template argument name comes from the TU.
  EXPECT_NE(dump.find(R"(function "ReadMember<Shared>" def 0 )"), std::string::npos);
  EXPECT_NE(dump.find(R"(function "ReadX10" def 0 )"), std::string::npos);
  EXPECT_NE(dump.find(R"(function "ReadX300" def 0 )"), std::string::npos);

  // Each original DWO puts its copy of Shared before its CU.
  ASSERT_TRUE(std::filesystem::remove(program + ".dwp"));
  CheckSplitIndexes(*setup.symbols()->binary(), dir,
                    {dir + "line10/same.dwo", dir + "line300/same.dwo"}, {{0, 1}, {1, 1}});
}

TEST(Index, ParallelPartialPackage) {
  const std::string dir = TestSymbolModule::GetTestDataDir() + "line_table_split/";
  if (!std::filesystem::exists(dir + "partial.dwp"))
    GTEST_SKIP() << "Optional packager unavailable.";
  files::ScopedTempDir temp;
  auto program = temp.path() + "/program.so";
  ASSERT_TRUE(std::filesystem::copy_file(dir + "clang_split4.so", program));
  ASSERT_TRUE(std::filesystem::copy_file(dir + "partial.dwp", program + ".dwp"));
  TestSymbolModule setup(program, "");
  ASSERT_TRUE(setup.Init(dir, false).ok());
  // partial.dwp packages only gnu_split.cc (the second skeleton). Both files start with their CU.
  auto dump =
      CheckSplitIndexes(*setup.symbols()->binary(), dir,
                        {program + ".dwp", dir + "clang_split4_first.dwo"}, {{1, 0}, {0, 0}});
  EXPECT_NE(dump.find(R"(function "LineTableFixtureVirtual" def 1 )"), std::string::npos);
  EXPECT_NE(dump.find(R"(function "split_function" def 0 )"), std::string::npos);
}

TEST(Index, SmallModuleRunsInline) {
  CrossUnitFunctions fixture;
  DwarfBinary binary(fixture.sections());
  auto diagnostics = binary.CollectLoadDiagnostics();
  WorkerPool pool(8);
  auto indexed = IndexModule(pool, {}, binary, "", nullptr);
  EXPECT_EQ(0u, pool.thread_count_for_testing());
  EXPECT_EQ(2u, indexed.index->main_functions().size());
}

TEST(Index, SmallUnitsWithLargeLineTablesUseWorkers) {
  LineTableBuilder table(5);
  auto dir = table.AddDirectory("/src");
  table.SetAddress(0x1000);
  table.SetFile(table.AddFile("large.cc", dir));
  table.Copy();
  // The line section alone exceeds the 64 KiB threshold.
  std::vector<uint8_t> vendor_opcode(64 * 1024, 0x80);
  table.Extended(vendor_opcode.size(), vendor_opcode);
  table.AdvancePc(4);
  table.EndSequence();
  LineTableTestSections sections;
  auto offset = sections.Add(table);
  sections.AddCompileUnit(5, offset, {});
  sections.AddCompileUnit(5, offset, {});
  sections.Finish();

  DwarfBinary binary(sections.sections());
  auto diagnostics = binary.CollectLoadDiagnostics();
  WorkerPool pool(8);
  auto indexed = IndexModule(pool, {}, binary, "", nullptr);
  EXPECT_GT(pool.thread_count_for_testing(), 0u);
  EXPECT_EQ((std::vector<std::string>{"large.cc"}), indexed.index->FindFileMatches("large.cc"));
}

TEST(Index, ConcurrentModulesOnSharedPool) {
  CrossUnitFunctions first(false, 8), second(false, 5);
  WorkerPool pool(3);
  auto index = [&](const CrossUnitFunctions& fixture) {
    DwarfBinary binary(fixture.sections());
    auto diagnostics = binary.CollectLoadDiagnostics();
    return DumpIndex(*IndexModule(pool, {}, binary, "", nullptr, {.min_parallel_bytes = 0}).index);
  };
  std::array serial = {index(first), index(second)};
  std::array<std::string, 2> concurrent;
  std::barrier start(2);
  std::thread other([&] {
    start.arrive_and_wait();
    concurrent[1] = index(second);
  });
  start.arrive_and_wait();
  concurrent[0] = index(first);
  other.join();
  EXPECT_EQ(serial, concurrent);
  // Pool threads persist until destruction, so this also bounds the peak.
  EXPECT_GT(pool.thread_count_for_testing(), 0u);
  EXPECT_LE(pool.thread_count_for_testing(), pool.max_threads());
}

TEST(Index, WorkerNameDiagnostic) {
  CrossUnitFunctions fixture(/*corrupt_declarations=*/true);
  DwarfBinary binary(fixture.sections());
  auto diagnostics = binary.CollectLoadDiagnostics();
  const auto definition = binary.GetDieAtOffset(DwarfDieRef::Main(0x23), false);
  ASSERT_TRUE(definition);
  [[maybe_unused]] auto phase = binary.BeginIndexing();
  struct UnexpectedLog : debug::LogBackend {
    void WriteLog(debug::LogSeverity, const debug::FileLineFunction&,
                  std::string message) override {
      ADD_FAILURE() << message;
    }
  } backend;
  ASSERT_EQ(nullptr, debug::LogBackend::Get());
  debug::LogBackend::Set(&backend, false);
  std::thread([&] { EXPECT_STREQ("f", definition.short_name()); }).join();
  debug::LogBackend::Unset();
  // Abbreviation 5 at 0x14 follows the intact declaration in unit zero.
  EXPECT_EQ((std::vector<std::string>{
                "DWARF DIE at offset 0x14 in unit at 0x0: unknown abbreviation code"}),
            diagnostics->TakeProblems().messages);
}

#ifndef NDEBUG
TEST(IndexDeathTest, WorkerDiagnosticNeedsCollector) {
  DwarfBinary binary(DwarfSections{});
  auto diagnostics = binary.CollectLoadDiagnostics();
  auto report = [&] {
    auto dwo = binary.LoadCompanion(TestSymbolModule::GetTestDataDir() + "fission/main.dwo", {});
    ASSERT_TRUE(dwo);
    // Even the worker that loaded the companion needs the module's collector.
    diagnostics.reset();
    dwo->ReportProblem("worker diagnostic");
  };
  EXPECT_DEATH(std::thread(report).join(), "live load diagnostics collector");
}

TEST(IndexDeathTest, ClearCachesDuringIndexing) {
  DwarfBinary binary(DwarfSections{});
  {
    auto phase = binary.BeginIndexing();
    EXPECT_DEATH(binary.ClearDwarfCaches(), "Conflicting DWARF cache access");
  }
  binary.ClearDwarfCaches();
}
#endif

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
  type "Defined" def -1 offset 0x8 (.debug_types) def 0 offset 0x0
  type "Forward" decl -1 offset 0x8 (.debug_types) decl 0 offset 0x0
  type "Promoted" decl -1 offset 0x8 (.debug_types) def 0 offset 0x0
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

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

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
    int: 0x9a, 0x11c, 0x6a5, 0x751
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
  slow_index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary,
                         {.force_slow_path = true});
  out = std::ostringstream();
  slow_index.root().Dump(out, setup.symbols()->GetSymbolFactory(), 0);
  EXPECT_EQ(kExpected, out.str());
}

TEST(Index, FindExactFunction) {
  TestSymbolModule setup(TestSymbolModule::kCheckedIn);
  ASSERT_TRUE(setup.Init("", false).ok());

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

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

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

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

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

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

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);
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

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);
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

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *binary, IndexNode::SymbolRef::kMainBinary);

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

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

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

  auto diagnostics = setup.symbols()->binary()->CollectLoadDiagnostics();
  int64_t load_complete_us = GetTickMicroseconds();

  WorkerPool pool;
  Index index;
  index.CreateIndex(pool, *setup.symbols()->binary(), IndexNode::SymbolRef::kMainBinary);

  int64_t index_complete_us = GetTickMicroseconds();

  printf("\nIndexing results for %s:\n   Load: %" PRId64 " µs\n  Index: %" PRId64 " µs\n",
         kFilename, load_complete_us - begin_us, index_complete_us - load_complete_us);

  // Measure the source file scan and ordered merge alone on the calling thread.
  DwarfBinary& binary = *setup.symbols()->binary();
  int64_t source_files_begin_us = GetTickMicroseconds();
  LineFilePathResolver resolver;
  SourceFileIndexer source_files(binary);
  for (bool split : {false, true}) {
    uint32_t count = split ? binary.GetDWOUnitCount() : binary.GetNormalUnitCount();
    for (uint32_t i = 0; i < count; ++i)
      source_files.ScanUnit({split, i}, resolver);
  }
  SourceFileIndexer::FileIndex files;
  source_files.MergeInto(&files);
  printf("  Source files alone: %" PRId64 " µs, %zu files\n",
         GetTickMicroseconds() - source_files_begin_us, files.size());
}

#endif  // End indexing benchmark.

}  // namespace zxdb
