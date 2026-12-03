// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/source_file_indexer.h"

#include <algorithm>

#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/common/worker_pool.h"
#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/index.h"
#include "src/developer/debug/zxdb/symbols/line_file_table.h"
#include "src/developer/debug/zxdb/symbols/line_program_test_util.h"
#include "src/developer/debug/zxdb/symbols/test_symbol_module.h"
#include "src/lib/elflib/elflib_test_support.h"
#include "src/lib/files/scoped_temp_dir.h"

namespace zxdb {

namespace {

using Builder = LineTableBuilder;

// Makes a DWARF 5 table with one row for each given file name. All files are in "src".
Builder MakeTable(const std::vector<std::string>& files,
                  Builder::StringForm form = Builder::StringForm::kLineStrp) {
  Builder builder(5);
  builder.set_string_form(form);
  builder.AddDirectory("/build");
  uint64_t src = builder.AddDirectory("src");
  builder.SetAddress(0x1000);
  for (const std::string& file : files) {
    builder.SetFile(builder.AddFile(file, src));
    builder.Copy();
  }
  builder.AdvancePc(4);
  builder.EndSequence();
  return builder;
}

}  // namespace

TEST(LineFilePathResolver, CachesMergedStrings) {
  // Both tables use the same .debug_line_str strings, like a linked binary.
  LineTableTestSections sections;
  uint64_t first = sections.Add(MakeTable({"a.cc", "b.h"}));
  uint64_t second = sections.Add(MakeTable({"b.h", "a.cc"}));
  sections.Finish();

  LineFilePathResolver resolver;
  ErrOr<LineProgram> program1 = sections.Parse(first);
  ErrOr<LineProgram> program2 = sections.Parse(second);
  ASSERT_TRUE(program1.ok() && program2.ok());

  const std::string* a1 = resolver.Resolve(program1.value().header_files(), 0);
  const std::string* b1 = resolver.Resolve(program1.value().header_files(), 1);
  const std::string* b2 = resolver.Resolve(program2.value().header_files(), 0);
  const std::string* a2 = resolver.Resolve(program2.value().header_files(), 1);
  ASSERT_TRUE(a1 && b1);
  EXPECT_EQ("src/a.cc", *a1);
  EXPECT_EQ("src/b.h", *b1);
  EXPECT_EQ(a1, a2);  // From the cache.
  EXPECT_EQ(b1, b2);
  EXPECT_EQ(2u, resolver.cache_size());

  // Entries outside the table have no name.
  EXPECT_FALSE(resolver.Resolve(program1.value().header_files(), 2));
}

TEST(LineFilePathResolver, MatchesLineFileTable) {
  // The resolver must give the same name as LineFileTable for every entry, including entries that
  // LLVM resolves in unusual ways. Without a unit, DW_FORM_strx1 strings can't be decoded, which
  // makes directories and names that fail to decode.
  struct Case {
    const char* name;
    Builder::StringForm dir_form;
    Builder::StringForm file_form;
  };
  for (const Case& c : {
           Case{"inline", Builder::StringForm::kString, Builder::StringForm::kString},
           Case{"line_strp", Builder::StringForm::kLineStrp, Builder::StringForm::kLineStrp},
           // LLVM uses an empty directory when the directory doesn't decode.
           Case{"bad directory", Builder::StringForm::kStrx1, Builder::StringForm::kLineStrp},
           // A name that doesn't decode means the entry has no file.
           Case{"bad name", Builder::StringForm::kLineStrp, Builder::StringForm::kStrx1},
       }) {
    SCOPED_TRACE(c.name);
    Builder builder(5);
    builder.set_dir_string_form(c.dir_form);
    builder.set_string_form(c.file_form);
    builder.AddDirectory("/build");
    uint64_t src = builder.AddDirectory("src");
    uint64_t abs = builder.AddDirectory("/abs");
    builder.AddFile("a.cc", 0);
    builder.AddFile("b.cc", src);
    builder.AddFile("c.h", abs);
    builder.AddFile("/root/d.h", src);  // Absolute names ignore the directory.
    builder.AddFile("", src);           // An empty name gives the directory.
    builder.AddFile("", 0);             // An empty name in the compilation directory.
    builder.AddFile("e.h", 99);         // An invalid directory index.

    LineTableTestSections sections;
    uint64_t offset = sections.Add(builder);
    sections.Finish();
    ErrOr<LineProgram> program = sections.Parse(offset);
    ASSERT_TRUE(program.ok());
    const LineProgramHeader& header = program.value().header();
    LineFileTable table = LineFileTable::FromEntries(LineFileEntries(header));

    LineFilePathResolver resolver;
    for (uint64_t i = 0; i <= table.size(); i++) {  // One past the end is invalid.
      SCOPED_TRACE(i);
      const std::string* expected = table.GetFileName(i);
      const std::string* resolved = resolver.Resolve(LineFileEntries(header), i);
      ASSERT_EQ(!!expected, !!resolved);
      if (expected)
        EXPECT_EQ(*expected, *resolved);
    }
    if (c.file_form == Builder::StringForm::kStrx1)
      EXPECT_FALSE(table.GetFileName(1));
    if (c.dir_form == Builder::StringForm::kStrx1)
      EXPECT_EQ("b.cc", *table.GetFileName(1));
    else if (c.file_form != Builder::StringForm::kStrx1)
      EXPECT_EQ("src/b.cc", *table.GetFileName(1));
  }
}

TEST(LineFilePathResolver, SameNameDifferentDirectory) {
  // The cache key includes the directory string.
  Builder builder(5);
  builder.AddDirectory("/build");
  uint64_t one = builder.AddDirectory("one");
  uint64_t two = builder.AddDirectory("two");
  builder.AddFile("same.h", one);
  builder.AddFile("same.h", two);
  builder.AddFile("same.h", 0);

  LineTableTestSections sections;
  uint64_t offset = sections.Add(builder);
  sections.Finish();
  ErrOr<LineProgram> program = sections.Parse(offset);
  ASSERT_TRUE(program.ok());

  LineFilePathResolver resolver;
  EXPECT_EQ("one/same.h", *resolver.Resolve(program.value().header_files(), 0));
  EXPECT_EQ("two/same.h", *resolver.Resolve(program.value().header_files(), 1));
  EXPECT_EQ("same.h", *resolver.Resolve(program.value().header_files(), 2));
}

TEST(LineFilePathResolver, InlineStrings) {
  // Inline strings have a different address in each table, so the cache doesn't merge them. The
  // results are still correct.
  for (uint16_t version : {4, 5}) {
    SCOPED_TRACE(version);
    LineTableTestSections sections;
    Builder first(version);
    Builder second(version);
    for (Builder* builder : {&first, &second}) {
      builder->set_string_form(Builder::StringForm::kString);
      if (version >= 5)
        builder->AddDirectory("/build");
      uint64_t dir = builder->AddDirectory("inc");
      builder->AddFile("x.h", dir);
    }
    uint64_t first_offset = sections.Add(first);
    uint64_t second_offset = sections.Add(second);
    sections.Finish();

    uint64_t file = version >= 5 ? 0 : 1;
    LineFilePathResolver resolver;
    ErrOr<LineProgram> program1 = sections.Parse(first_offset);
    ErrOr<LineProgram> program2 = sections.Parse(second_offset);
    EXPECT_EQ("inc/x.h", *resolver.Resolve(program1.value().header_files(), file));
    EXPECT_EQ("inc/x.h", *resolver.Resolve(program2.value().header_files(), file));
    EXPECT_EQ(2u, resolver.cache_size());
  }
}

class SourceFileIndexerTest : public ::testing::TestWithParam<size_t> {};

TEST_P(SourceFileIndexerTest, MergesInUnitOrder) {
  LineTableTestSections tables;
  // Unit 0's table starts at offset 0. Unit 1's corrupt table must not hide later results.
  tables.AddCompileUnit(5, tables.Add(MakeTable({"common.h", "zero.cc"})), {});
  tables.AddCompileUnit(5, tables.AddRaw({0xf0, 0xff, 0xff, 0xff}), {});
  tables.AddCompileUnit(5, tables.Add(MakeTable({"two.cc", "common.h", "common.h"})), {});
  std::vector<UnitIndex> common = {{false, 0}, {false, 2}};
  for (uint32_t i = 3; i < 100; ++i) {
    // Vary unit sizes so workers claim them out of unit order.
    tables.AddCompileUnit(5,
                          tables.Add(MakeTable({"common.h", "unit" + std::to_string(i) + ".cc"})),
                          std::vector<uint64_t>(i % 8, 0));
    common.emplace_back(false, i);
  }
  tables.Finish();

  // An embedded split unit shares a path with the normal units and adds a second basename match.
  LineTableTestSections split;
  split.AddCompileUnit(
      4, split.Add(MakeTable({"other/common.h", "common.h"}, Builder::StringForm::kString)), {});
  split.Finish();
  auto sections = tables.sections();
  sections.info_dwo = split.sections().info;
  sections.abbrev_dwo = split.sections().abbrev;
  sections.line_dwo = split.sections().line;
  common.emplace_back(true, 0);

  DwarfBinary binary(sections);
  auto diagnostics = binary.CollectLoadDiagnostics();
  WorkerPool pool(8);
  Index index;
  index.CreateIndex(pool, binary, IndexNode::SymbolRef::kMainBinary,
                    {.max_workers = GetParam(), .min_parallel_bytes = 0});
  EXPECT_EQ(GetParam() > 1, pool.thread_count_for_testing() > 0);
  EXPECT_EQ(101u, index.files_indexed());
  EXPECT_EQ((std::vector<std::string>{"src/common.h", "src/other/common.h"}),
            index.FindFileMatches("common.h"));
  auto check_units = [&](const std::string& path, const std::vector<UnitIndex>& expected) {
    auto units = index.FindFileUnitIndices(path);
    ASSERT_TRUE(units) << path;
    EXPECT_EQ(expected, *units) << path;
  };
  check_units("src/common.h", common);
  check_units("src/other/common.h", {{true, 0}});
  check_units("src/zero.cc", {{false, 0}});
  check_units("src/two.cc", {{false, 2}});
  for (uint32_t i = 3; i < 100; ++i)
    check_units("src/unit" + std::to_string(i) + ".cc", {{false, i}});
}

INSTANTIATE_TEST_SUITE_P(SourceFileIndexer, SourceFileIndexerTest, ::testing::Values(1, 2, 8));

TEST(SourceFileIndexer, ReportsCorruptLineTablesDuringModuleLoad) {
  LineTableTestSections tables;
  tables.AddCompileUnit(5, tables.AddRaw({0, 0, 0, 0}), {});  // Missing header.
  Builder partial = MakeTable({"recovered.cc"});
  partial.Raw({0});  // Truncated extended opcode after a complete sequence.
  tables.AddCompileUnit(5, tables.Add(partial), {});
  tables.AddCompileUnit(5, tables.Add(MakeTable({"intact.cc"})), {});
  tables.AddRaw(std::vector<uint8_t>(64 * 1024));  // Exercise worker diagnostics.
  tables.Finish();

  auto sections = tables.sections();
  auto elf = elflib::test::MakeElf({{".debug_info", sections.info},
                                    {".debug_abbrev", sections.abbrev},
                                    {".debug_line", sections.line},
                                    {".debug_line_str", sections.line_str},
                                    {".debug_str_offsets", sections.str_offsets}});
  files::ScopedTempDir temp;
  std::string path;
  ASSERT_TRUE(temp.NewTempFileWithData(elf, &path));
  TestSymbolModule module(path, "");
  ASSERT_TRUE(module.Init("", true).ok());
  auto messages = module.symbols()->GetStatus().load_problems.messages;
  std::ranges::sort(messages);
  EXPECT_EQ((std::vector<std::string>{path + ": Line table at 0x4 has a corrupt line program.",
                                      path + ": Line table header at 0x0 is truncated."}),
            messages);
  EXPECT_EQ(std::vector<std::string>{"src/recovered.cc"},
            module.symbols()->FindFileMatches("recovered.cc"));
  EXPECT_EQ(std::vector<std::string>{"src/intact.cc"},
            module.symbols()->FindFileMatches("intact.cc"));
}

TEST(SourceFileIndexer, NoUnits) {
  DwarfBinary binary(DwarfSections{});
  SourceFileIndexer indexer(binary);
  SourceFileIndexer::FileIndex files;
  indexer.MergeInto(&files);
  EXPECT_TRUE(files.empty());
}

TEST(SourceFileIndexer, AddsToExistingIndex) {
  LineTableTestSections sections;
  sections.AddCompileUnit(5, std::nullopt, {});
  sections.AddCompileUnit(5, sections.Add(MakeTable({"a.cc"})), {});
  sections.Finish();

  DwarfBinary binary(sections.sections());
  SourceFileIndexer indexer(binary);
  LineFilePathResolver resolver;
  indexer.ScanUnit({false, 0}, resolver);
  indexer.ScanUnit({false, 1}, resolver);
  SourceFileIndexer::FileIndex files;
  files["src/a.cc"].emplace_back(true, 7);
  indexer.MergeInto(&files);

  EXPECT_EQ((std::vector<UnitIndex>{{true, 7}, {false, 1}}), files["src/a.cc"]);
}

TEST_P(SourceFileIndexerTest, ResolvesWithUnit) {
  Builder strx(5);
  strx.set_string_form(Builder::StringForm::kStrx1);
  strx.AddDirectory("/build");
  uint64_t src = strx.AddDirectory("src");
  strx.SetAddress(0x1000);
  strx.SetFile(strx.AddFile("indexed.cc", src));
  strx.Copy();
  strx.AdvancePc(4);
  strx.EndSequence();

  LineTableTestSections sections;
  uint64_t strx_offset = sections.Add(strx);
  uint64_t plain_offset = sections.Add(MakeTable({"plain.cc"}));
  sections.AddCompileUnit(5, strx_offset, {});
  sections.AddCompileUnit(5, plain_offset, {});
  sections.Finish();

  DwarfBinary binary(sections.sections());
  auto diagnostics = binary.CollectLoadDiagnostics();
  // Without the unit, the names don't resolve.
  ErrOr<LineProgram> program = sections.Parse(strx_offset);
  ASSERT_TRUE(program.ok());
  EXPECT_FALSE(LineFileTable::FromEntries(program.value().header_files()).GetFileName(0));

  // The worker evicts each unit's DIE table after indexing its symbols and before scanning its
  // files.
  WorkerPool pool(8);
  Index index;
  index.CreateIndex(pool, binary, IndexNode::SymbolRef::kMainBinary,
                    {.max_workers = GetParam(), .min_parallel_bytes = 0});
  binary.ClearDwarfCaches();
  auto indexed = index.FindFileUnitIndices("src/indexed.cc");
  auto plain = index.FindFileUnitIndices("src/plain.cc");
  ASSERT_TRUE(indexed && plain);
  EXPECT_EQ((std::vector<UnitIndex>{{false, 0}}), *indexed);
  EXPECT_EQ((std::vector<UnitIndex>{{false, 1}}), *plain);
  EXPECT_EQ(2u, index.files_indexed());
}

TEST(SourceFileIndexer, StrippedBelowFirstCode) {
  // A sequence that starts below the binary's first code address is stripped
  // code, so its file isn't indexed.
  Builder builder(5);
  builder.AddDirectory("/build");
  uint64_t dead = builder.AddFile("dead.cc", 0);
  uint64_t live = builder.AddFile("live.cc", 0);
  builder.SetAddress(0x20);
  builder.SetFile(dead);
  builder.Copy();
  builder.AdvancePc(4);
  builder.EndSequence();
  builder.SetAddress(0x1000);
  builder.SetFile(live);
  builder.Copy();
  builder.AdvancePc(4);
  builder.EndSequence();
  LineTableTestSections sections;
  sections.AddCompileUnit(5, sections.Add(builder), {});
  sections.Finish();
  auto views = sections.sections();
  for (uint64_t address : {0, 0x1000}) {
    SCOPED_TRACE(address);
    auto elf = elflib::test::MakeElf({{".text", {}, SHT_PROGBITS, SHF_EXECINSTR, address},
                                      {".debug_info", views.info},
                                      {".debug_abbrev", views.abbrev},
                                      {".debug_line", views.line},
                                      {".debug_line_str", views.line_str}});
    files::ScopedTempDir temp;
    std::string path;
    ASSERT_TRUE(temp.NewTempFileWithData(elf, &path));
    TestSymbolModule module(path, "");
    ASSERT_TRUE(module.Init("", true).ok());
    EXPECT_EQ(address == 0, !module.symbols()->FindFileMatches("dead.cc").empty());
    EXPECT_EQ(std::vector<std::string>{"live.cc"}, module.symbols()->FindFileMatches("live.cc"));
  }
}

}  // namespace zxdb
