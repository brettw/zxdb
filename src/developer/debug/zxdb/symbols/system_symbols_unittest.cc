// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/system_symbols.h"

#include <array>
#include <filesystem>

#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/symbols/function.h"
#include "src/developer/debug/zxdb/symbols/input_location.h"
#include "src/developer/debug/zxdb/symbols/symbol_context.h"
#include "src/developer/debug/zxdb/symbols/test_symbol_module.h"
#include "src/lib/files/scoped_temp_dir.h"

namespace zxdb {
namespace {

namespace fs = std::filesystem;

// readelf -n module.so shows the build ID set by Tests.cmake.
constexpr char kBuildId[] = "ab123456";

fs::path FixtureDir() { return fs::path(TestSymbolModule::GetTestDataDir()) / "module_lookup"; }

void ExpectDwarfFunction(const ModuleSymbols& module) {
  // line_lookup_symbol_test.cc defines DoLineLookupTest. A DWARF lookup returns a Function.
  auto locations = module.ResolveInputLocation(SymbolContext::ForRelativeAddresses(),
                                               InputLocation(Identifier("DoLineLookupTest")));
  ASSERT_EQ(1u, locations.size());
  EXPECT_TRUE(locations.front().symbol().Get()->As<Function>());
}

size_t BinarySymbolCount(const ModuleSymbols& module) {
  // readelf -Ws shows binary_only in the stripped module only. objcopy adds it after the split.
  auto name = Identifier(IdentifierComponent(SpecialIdentifier::kElf, "binary_only"));
  auto locations =
      module.ResolveInputLocation(SymbolContext::ForRelativeAddresses(), InputLocation(name));
  return locations.size();
}

void ExpectBinarySymbol(const ModuleSymbols& module) {
  EXPECT_EQ(1u, BinarySymbolCount(module));
  EXPECT_TRUE(module.HasBinary());
  EXPECT_GT(module.GetMappedLength(), 0u);
}

TEST(SystemSymbols, LocalModuleDirectory) {
  struct Layout {
    const char* module;
    const char* debug;
  };
  const Layout layouts[] = {
      {"beside/module.so", "beside/companion.debug"},
      {"subdir/module.so", "subdir/.debug/companion.debug"},
      {"build_id/module.so", "build_id/.build-id/ab/123456.debug"},
  };

  for (const auto& layout : layouts) {
    SCOPED_TRACE(layout.module);
    SystemSymbols system([](const auto&, auto) { ADD_FAILURE() << "Unexpected download"; });
    system.set_enable_local_fallback(true);
    system.build_id_index().AddBuildIDMappingForTest(kBuildId,
                                                     FixtureDir() / "libzxdb_module_fixture.so");

    files::ScopedTempDir links;
    fs::path link = fs::path(links.path()) / "module";
    fs::create_symlink(FixtureDir() / layout.module, link);
    fxl::RefPtr<ModuleSymbols> module;
    ASSERT_TRUE(system.GetModule(link, kBuildId, false, &module).ok());
    ASSERT_TRUE(module);
    EXPECT_EQ(FixtureDir() / layout.debug, module->GetStatus().symbol_file);
    ExpectDwarfFunction(*module);
    ExpectBinarySymbol(*module);
  }
}

TEST(SystemSymbols, ModuleWithDwarf) {
  files::ScopedTempDir dir;
  fs::path module_path = fs::path(dir.path()) / "module.so";
  fs::copy_file(FixtureDir() / "libzxdb_module_fixture.so", module_path);
  fs::path build_id_dir = module_path.parent_path() / ".build-id/ab";
  fs::create_directories(build_id_dir);
  fs::create_hard_link(module_path, build_id_dir / "123456.debug");

  SystemSymbols system(nullptr);
  system.set_enable_local_fallback(true);
  system.build_id_index().AddBuildIDMappingForTest(kBuildId,
                                                   FixtureDir() / "beside/companion.debug");
  fxl::RefPtr<ModuleSymbols> module;
  ASSERT_TRUE(system.GetModule(module_path, kBuildId, false, &module).ok());
  ASSERT_TRUE(module);
  EXPECT_EQ(module_path, module->GetStatus().symbol_file);
  ExpectDwarfFunction(*module);
}

TEST(SystemSymbols, IndexedPairKeepsLocalElfSymbols) {
  SystemSymbols system(nullptr);
  system.set_enable_local_fallback(true);
  ASSERT_TRUE(
      system.build_id_index().AddOneFile(TestSymbolModule::GetStrippedCheckedInTestFileName()));
  ASSERT_TRUE(system.build_id_index().AddOneFile(TestSymbolModule::GetCheckedInTestFileName()));

  fxl::RefPtr<ModuleSymbols> module;
  ASSERT_TRUE(system.GetModule("", TestSymbolModule::kCheckedInBuildId, false, &module).ok());
  ASSERT_TRUE(module);
  // Only the unstripped symbol file's .symtab contains this vtable.
  auto name = Identifier(IdentifierComponent(SpecialIdentifier::kElf, "_ZTV14VirtualDerived"));
  auto locations =
      module->ResolveInputLocation(SymbolContext::ForRelativeAddresses(), InputLocation(name));
  ASSERT_EQ(1u, locations.size());
  EXPECT_EQ(0x814u, locations.front().address());
}

TEST(SystemSymbols, MismatchedDebuglink) {
  files::ScopedTempDir dir;
  fs::path module_path = fs::path(dir.path()) / "module.so";
  fs::copy_file(FixtureDir() / "beside/module.so", module_path);
  fs::create_symlink(TestSymbolModule::GetCheckedInTestFileName(),
                     module_path.parent_path() / "companion.debug");

  int downloads = 0;
  SystemSymbols system([&](const std::string& id, DebugSymbolFileType type) {
    EXPECT_EQ(kBuildId, id);
    EXPECT_EQ(DebugSymbolFileType::kDebugInfo, type);
    downloads++;
  });
  system.set_enable_local_fallback(true);
  fxl::RefPtr<ModuleSymbols> fallback;
  ASSERT_TRUE(system.GetModule(module_path, kBuildId, false, &fallback).ok());
  ASSERT_TRUE(fallback);
  EXPECT_EQ(1, downloads);
  EXPECT_EQ(module_path, fallback->GetStatus().symbol_file);
  EXPECT_EQ(0u, fallback->GetStatus().files_indexed);
  ExpectBinarySymbol(*fallback);

  // Another process loading this library shares its ELF symbols.
  fxl::RefPtr<ModuleSymbols> other_process;
  ASSERT_TRUE(system.GetModule(module_path, kBuildId, false, &other_process).ok());
  EXPECT_EQ(fallback.get(), other_process.get());

  // A download retries by build ID while both processes still hold the stripped module.
  fs::path downloaded = FixtureDir() / "libzxdb_module_fixture.so";
  ASSERT_TRUE(system.build_id_index().AddOneFile(downloaded));
  fxl::RefPtr<ModuleSymbols> module;
  ASSERT_TRUE(system.GetModule("", kBuildId, false, &module, SystemSymbols::kBinary).ok());
  ASSERT_TRUE(module);
  EXPECT_EQ(downloaded, module->GetStatus().symbol_file);
  ExpectDwarfFunction(*module);

  fallback = nullptr;
  other_process = nullptr;
  ASSERT_TRUE(system.GetModule("", kBuildId, false, &other_process).ok());
  EXPECT_EQ(module.get(), other_process.get());
}

TEST(SystemSymbols, BatchFindsDebugInfoBesideSecondMapping) {
  files::ScopedTempDir dir;
  fs::path stripped = fs::path(dir.path()) / "module.so";
  fs::copy_file(FixtureDir() / "beside/module.so", stripped);
  int downloads = 0;
  SystemSymbols system([&](const auto&, auto) { ++downloads; });
  system.set_enable_local_fallback(true);
  std::array<SystemSymbols::ModuleRequest, 2> requests = {{
      {stripped, kBuildId},
      {FixtureDir() / "beside/module.so", kBuildId},
  }};
  auto results = system.GetModules(requests, false);
  ASSERT_EQ(2u, results.size());
  ASSERT_TRUE(results[0].ok());
  ASSERT_TRUE(results[1].ok());
  ASSERT_TRUE(results[0].value());
  ASSERT_TRUE(results[1].value());
  EXPECT_EQ(stripped, results[0].value()->GetStatus().symbol_file);
  EXPECT_EQ(0u, results[0].value()->GetStatus().files_indexed);
  EXPECT_EQ(1, downloads);
  ExpectDwarfFunction(*results[1].value());
  ExpectBinarySymbol(*results[0].value());
}

TEST(SystemSymbols, BatchRecoversFromStaleIndex) {
  SystemSymbols batch(nullptr), serial(nullptr);
  const auto missing = FixtureDir() / "missing";
  for (auto* system : {&batch, &serial}) {
    system->set_enable_local_fallback(true);
    system->build_id_index().AddBuildIDMappingForTest(kBuildId, missing);
  }
  std::array<SystemSymbols::ModuleRequest, 3> requests = {{
      {"", kBuildId},
      {FixtureDir() / "beside/module.so", kBuildId},
      {"", kBuildId},
  }};
  for (bool force_reload : {false, true}) {
    auto results = batch.GetModules(requests, force_reload);
    ASSERT_EQ(requests.size(), results.size());
    std::array<fxl::RefPtr<ModuleSymbols>, 3> expected;
    for (size_t i = 0; i < requests.size(); ++i) {
      SCOPED_TRACE(i);
      Err err = serial.GetModule(requests[i].name, kBuildId, force_reload, &expected[i]);
      // Only the middle mapping has a local companion. The last can reuse it from the cache.
      ASSERT_EQ(i == 0 || (force_reload && i == 2), err.has_error());
      ASSERT_EQ(err.has_error(), results[i].has_error());
      if (err.has_error()) {
        EXPECT_EQ(err.msg(), results[i].err().msg());
      } else {
        ASSERT_TRUE(expected[i]);
        ASSERT_TRUE(results[i].value());
        EXPECT_EQ(expected[i]->GetStatus().symbol_file,
                  results[i].value()->GetStatus().symbol_file);
        ExpectDwarfFunction(*results[i].value());
      }
    }
    if (!force_reload) {
      EXPECT_EQ(expected[1], expected[2]);
      EXPECT_EQ(results[1].value(), results[2].value());
    }
  }
}

TEST(SystemSymbols, BatchUsesStrippedFileAtEachPath) {
  files::ScopedTempDir dir;
  const fs::path marked = fs::path(dir.path()) / "marked.so";
  fs::copy_file(FixtureDir() / "beside/module.so", marked);
  const fs::path unmarked = FixtureDir() / "without-marker.so";
  std::array<SystemSymbols::ModuleRequest, 4> requests = {{
      {marked, kBuildId},
      {marked, kBuildId},
      {unmarked, kBuildId},
      {marked, kBuildId},
  }};
  SystemSymbols batch(nullptr), serial(nullptr);
  batch.set_enable_local_fallback(true);
  serial.set_enable_local_fallback(true);
  auto results = batch.GetModules(requests, false);
  ASSERT_EQ(requests.size(), results.size());
  std::vector<fxl::RefPtr<ModuleSymbols>> expected;
  for (size_t i = 0; i < requests.size(); ++i) {
    SCOPED_TRACE(i);
    auto& module = expected.emplace_back();
    ASSERT_TRUE(serial.GetModule(requests[i].name, kBuildId, false, &module).ok());
    ASSERT_TRUE(module);
    ASSERT_TRUE(results[i].ok());
    const auto& actual = results[i].value();
    ASSERT_TRUE(actual);
    EXPECT_EQ(requests[i].name, module->GetStatus().symbol_file);
    EXPECT_EQ(module->GetStatus().symbol_file, actual->GetStatus().symbol_file);
    EXPECT_EQ(i == 2 ? 0u : 1u, BinarySymbolCount(*module));
    EXPECT_EQ(BinarySymbolCount(*module), BinarySymbolCount(*actual));
    for (size_t j = 0; j < i; ++j)
      EXPECT_EQ(module == expected[j], actual == results[j].value());
  }
}

TEST(SystemSymbols, RemoteSkipsModuleDirectory) {
  int downloads = 0;
  SystemSymbols system([&](const auto&, auto) { downloads++; });
  fxl::RefPtr<ModuleSymbols> module;
  ASSERT_TRUE(system.GetModule(FixtureDir() / "beside/module.so", kBuildId, false, &module).ok());
  EXPECT_FALSE(module);
  EXPECT_EQ(1, downloads);
}

}  // namespace
}  // namespace zxdb
