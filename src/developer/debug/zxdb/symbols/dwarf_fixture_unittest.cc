// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <algorithm>
#include <filesystem>
#include <initializer_list>
#include <string_view>

#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/symbols/collection.h"
#include "src/developer/debug/zxdb/symbols/data_member.h"
#include "src/developer/debug/zxdb/symbols/dwarf/data_reader.h"
#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/dwarf_debug_names.h"
#include "src/developer/debug/zxdb/symbols/dwarf_op.h"
#include "src/developer/debug/zxdb/symbols/dwarf_test_util.h"
#include "src/developer/debug/zxdb/symbols/function.h"
#include "src/developer/debug/zxdb/symbols/input_location.h"
#include "src/developer/debug/zxdb/symbols/line_details.h"
#include "src/developer/debug/zxdb/symbols/test_symbol_module.h"
#include "src/developer/debug/zxdb/symbols/variable.h"
#include "src/lib/files/scoped_temp_dir.h"

namespace zxdb {
namespace {

// The build rules and readelf -wi give the number of units in each .debug_info section.
// Compilers can change their sizes. DWARF 5 section 7.5.1 places the next unit after the
// initial length field and that many bytes. Read just those fields independently of UnitList.
void CheckInfoUnits(DwarfBinary& binary, uint32_t count, bool dwo = false, bool dwarf64 = false) {
  ASSERT_EQ(count, dwo ? binary.GetDWOUnitCount() : binary.GetNormalUnitCount());
  const auto& sections = binary.GetSections();
  DataReader bytes(dwo ? sections.info_dwo : sections.info, sections.endian);
  for (uint32_t i = 0; i < count; ++i) {
    auto unit = binary.GetUnitAtIndex(UnitIndex(dwo, i));
    ASSERT_TRUE(unit);
    EXPECT_EQ(bytes.offset(), unit->GetOffset());
    if (dwarf64)
      ASSERT_EQ(UINT32_MAX, bytes.Fixed(4));
    auto length = bytes.Fixed(dwarf64 ? 8 : 4);
    bytes.Skip(length);
    ASSERT_TRUE(bytes.ok());
  }
  EXPECT_EQ(0u, bytes.remaining());
}

// readelf -sW gives the independent linked start and size, including in the stripped library.
// The source name selects a DW_TAG_subprogram, so a fallback to the ELF symbol cannot pass.
void CheckFunction(const DwarfUnit& unit, const DwarfBinary& program, const char* name,
                   const char* linkage) {
  const auto& elf = program.GetELFSymbols();
  auto entry = elf.find(linkage);
  ASSERT_NE(elf.end(), entry) << linkage;
  auto die = GetFirstDieOfTagAndName(unit, DwarfTag::kSubprogram, name);
  ASSERT_TRUE(die) << name;
  auto symbol = unit.GetBinary()->GetSymbolFactory()->CreateSymbol(die.ref());
  auto fn = symbol->As<Function>();
  ASSERT_TRUE(fn);
  uint64_t address = entry->second.value;
  EXPECT_EQ(AddressRanges(AddressRange(address, address + entry->second.size)), fn->code_ranges());
}

void CheckLine(const DwarfUnit& unit, uint64_t address, std::string_view file, unsigned line) {
  const auto& table = unit.GetLineTable();
  auto match = table.GetRowForAddress(SymbolContext::ForRelativeAddresses(), address);
  ASSERT_FALSE(match.empty());
  auto row = match.get_symbolizable();
  const auto* path = table.GetFileNameForRow(row);
  ASSERT_TRUE(path);
  EXPECT_EQ(file, std::filesystem::path(*path).filename());
  EXPECT_EQ(line, row.line);
}

// DW_AT_byte_size and DW_AT_data_member_location describe the source layouts below (readelf -wi).
void CheckLayout(const DwarfUnit& unit, const char* name, unsigned size,
                 std::initializer_list<std::pair<const char*, unsigned>> members) {
  auto die = GetFirstDieOfTagAndName(unit, DwarfTag::kStructureType, name);
  ASSERT_TRUE(die) << name;
  auto symbol = unit.GetBinary()->GetSymbolFactory()->CreateSymbol(die.ref());
  auto type = symbol->As<Collection>();
  ASSERT_TRUE(type);
  EXPECT_EQ(size, type->byte_size());
  ASSERT_EQ(members.size(), type->data_members().size());
  size_t i = 0;
  for (const auto& [field, offset] : members) {
    auto member = type->data_members()[i++].Get()->As<DataMember>();
    ASSERT_TRUE(member);
    EXPECT_EQ(field, member->GetAssignedName());
    EXPECT_EQ(offset, member->member_location());
  }
}

// Evaluate the global's DW_AT_location and check the address against its ELF object symbol.
void CheckGlobal(ModuleSymbolsImpl& module, const char* name, const char* linkage) {
  const auto& elf = module.binary()->GetELFSymbols();
  auto entry = elf.find(linkage);
  ASSERT_NE(elf.end(), entry) << linkage;
  auto locations = module.ResolveInputLocation(SymbolContext::ForRelativeAddresses(),
                                               InputLocation(TestSymbolModule::SplitName(name)));
  ASSERT_EQ(1u, locations.size()) << name;
  auto var = locations.front().symbol().Get()->As<Variable>();
  ASSERT_TRUE(var);
  EXPECT_TRUE(var->location().default_expr());
  EXPECT_EQ(entry->second.value, locations.front().address());
}

class LineTableFixture : public testing::TestWithParam<std::string> {};

TEST_P(LineTableFixture, Symbols) {
  const auto& name = GetParam();
  auto path = TestSymbolModule::GetTestDataDir() + "line_table/" + name + ".so";
  if ((name.starts_with("gcc") || name.ends_with("lld_tombstone")) &&
      !std::filesystem::exists(path))
    GTEST_SKIP() << "Optional compiler or linker unavailable.";
  TestSymbolModule setup(path, "");
  ASSERT_TRUE(setup.Init().ok());
  auto& binary = *setup.symbols()->binary();
  CheckInfoUnits(binary, 2, false, name == "clang_dwarf64");
  auto unit = binary.GetUnitAtIndex(UnitIndex(false, 0));
  ASSERT_TRUE(unit);
  auto root = unit->GetUnitDie();
  ASSERT_TRUE(root);
  EXPECT_EQ(name.find("dwarf4") != std::string::npos ? 4 : 5, root.unit_header().version);
  CheckFunction(*unit, binary, "LineTableFixtureVirtual", "_Z23LineTableFixtureVirtuali");
  CheckGlobal(*setup.symbols(), "fixture_point", "fixture_point");
  CheckLayout(*unit, "FixturePoint", 8, {{"x", 0}, {"y", 4}});

  // The #line directive puts the return statement at virtual line 501. The compiler can
  // place the breakpoint after a prologue, but it must be inside this function's ELF extent.
  auto lines = setup.symbols()->ResolveInputLocation(
      SymbolContext::ForRelativeAddresses(),
      InputLocation(FileLine("line_table_fixture_virtual.inc", 501)));
  ASSERT_FALSE(lines.empty());
  auto fn = binary.GetELFSymbols().at("_Z23LineTableFixtureVirtuali");
  for (const auto& loc : lines) {
    // GCC emits both 500 and 501 at the first instruction. LineDetails selects the last row.
    auto details = setup.symbols()->LineDetailsForAddress(SymbolContext::ForRelativeAddresses(),
                                                          loc.address(), false);
    EXPECT_EQ(501, details.file_line().line());
    EXPECT_EQ("line_table_fixture_virtual.inc",
              std::filesystem::path(details.file_line().file()).filename());
    EXPECT_TRUE(AddressRange(fn.value, fn.value + fn.size).InRange(loc.address()));
  }
}

INSTANTIATE_TEST_SUITE_P(Compilers, LineTableFixture,
                         testing::Values("clang_dwarf4", "clang_dwarf5_gc", "clang_dwarf64",
                                         "clang_dwarf4_lld_tombstone", "gcc_dwarf4_gc",
                                         "gcc_dwarf5"),
                         [](const auto& info) { return info.param; });

TEST(DwarfFixture, Rust) {
  auto path = TestSymbolModule::GetTestDataDir() + "rust/rust_fixture.so";
  if (!std::filesystem::exists(path))
    GTEST_SKIP() << "rustc unavailable.";
  TestSymbolModule setup(path, "");
  ASSERT_TRUE(setup.Init().ok());
  auto& binary = *setup.symbols()->binary();
  CheckInfoUnits(binary, 1);
  auto unit = binary.GetUnitAtIndex(UnitIndex(false, 0));
  ASSERT_TRUE(unit);
  // rust_fixture.rs defines a #[repr(C)] pair of u32s and a one-line accessor at line 17.
  CheckFunction(*unit, binary, "rust_y", "rust_y");
  CheckLine(*unit, binary.GetELFSymbols().at("rust_y").value, "rust_fixture.rs", 17);
  CheckGlobal(*setup.symbols(), "rust_fixture::RUST_POINT", "RUST_POINT");
  CheckLayout(*unit, "Point", 8, {{"x", 0}, {"y", 4}});
  auto root = unit->GetUnitDie();
  EXPECT_EQ(DwarfLang::kRust, binary.GetSymbolFactory()->CreateSymbol(root.ref())->GetLanguage());
}

class SymbolLibrary : public testing::TestWithParam<std::string> {};

TEST_P(SymbolLibrary, Symbols) {
  const std::string dir = TestSymbolModule::GetTestDataDir();
  const bool separate = GetParam() == "elf_sections/symbols.debug";
  TestSymbolModule setup(dir + GetParam(), separate ? dir + "elf_sections/symbols.so" : "");
  ASSERT_TRUE(setup.Init().ok());
  auto& binary = *setup.symbols()->binary();
  CheckInfoUnits(binary, 4);
  auto unit = GetUnitWithNameEndingIn(binary, false, "type_test.cc");
  ASSERT_TRUE(unit);
  // type_test.cc defines Base1 as one int and GetIntPtr on line 15.
  CheckLayout(*unit, "Base1", 4, {{"base1", 0}});
  // Index.IndexDump and ModuleSymbols check the checked-in function extents and line mapping.
  if (GetParam() != "libsymbol_test_so.targetso")
    CheckFunction(*unit, binary, "GetIntPtr", "_Z9GetIntPtrv");
  if (separate) {
    CheckLine(*unit, binary.GetELFSymbols().at("_Z9GetIntPtrv").value, "type_test.cc", 15);
    CheckGlobal(*setup.symbols(), "my_ns::kGlobal", "_ZN5my_ns7kGlobalE");
    // The separate file retains the -gpubnames accelerator for the same function.
    ASSERT_TRUE(binary.GetDebugNames());
    auto entries = FindDebugNamesEntries(*binary.GetDebugNames(), "GetIntPtr");
    ASSERT_EQ(1u, entries.size());
    EXPECT_EQ(DwarfTag::kSubprogram, entries.front().tag);
    EXPECT_EQ(GetFirstDieOfTagAndName(*unit, DwarfTag::kSubprogram, "GetIntPtr").ref(),
              setup.symbols()->DebugNamesEntryToSymbol(entries.front()).die_ref());
  }
}

INSTANTIATE_TEST_SUITE_P(DwarfFixture, SymbolLibrary,
                         testing::Values("libsymbol_test_so.targetso",
                                         "libzxdb_symbol_test.targetso",
                                         "elf_sections/symbols.debug"));

// line_table_split.cc defines a pair of ints. The name index refers to both the struct and
// its member type in the same foreign TU, at different TU-relative DIE offsets.
void CheckForeignTypeNames(ModuleSymbols& module) {
  ASSERT_TRUE(module.HasDebugNames());
  auto entries = module.FindDebugNamesEntries("LineTableSplitPoint");
  ASSERT_EQ(1u, entries.size());
  auto symbol = module.DebugNamesEntryToSymbol(entries.front());
  auto type = symbol.Get()->As<Collection>();
  ASSERT_TRUE(type);
  EXPECT_EQ("LineTableSplitPoint", type->GetAssignedName());
  EXPECT_EQ(8u, type->byte_size());
  ASSERT_EQ(2u, type->data_members().size());
  EXPECT_EQ("x", type->data_members()[0].Get()->GetAssignedName());
  EXPECT_EQ("y", type->data_members()[1].Get()->GetAssignedName());

  // Clang's index has one implicit skeleton. A missing or invalid hint cannot select a TU.
  auto entry = entries.front();
  ASSERT_TRUE(entry.foreign_tu_signature);
  EXPECT_EQ(0u, entry.unit_offset);
  entry.unit_offset.reset();
  EXPECT_FALSE(module.DebugNamesEntryToSymbol(entry));
  entry.unit_offset = 1;
  EXPECT_FALSE(module.DebugNamesEntryToSymbol(entry));
  entry = entries.front();
  entry.die_unit_offset = UINT64_MAX;
  EXPECT_FALSE(module.DebugNamesEntryToSymbol(entry));
  entry = entries.front();
  entry.foreign_tu_signature = 0;  // Absent from this fixture.
  EXPECT_FALSE(module.DebugNamesEntryToSymbol(entry));

  bool found_int_in_tu = false;
  for (const auto& entry : module.FindDebugNamesPrefixEntries("int")) {
    auto match = module.DebugNamesEntryToSymbol(entry);
    auto unit = match.Get()->GetDwarfUnit();
    if (unit && unit->GetUnitDie().tag() == DwarfTag::kTypeUnit) {
      auto member_type = match.Get()->As<Type>();
      ASSERT_TRUE(member_type);
      EXPECT_EQ("int", member_type->GetAssignedName());
      EXPECT_EQ(4u, member_type->byte_size());
      found_int_in_tu = true;
    }
  }
  EXPECT_TRUE(found_int_in_tu);
}

TEST(DwarfFixture, SplitTypeUnit) {
  auto dir = TestSymbolModule::GetTestDataDir() + "line_table_split/";
  TestSymbolModule setup(dir + "clang_split.so", "");
  ASSERT_TRUE(setup.Init(dir).ok());
  auto& binary = *setup.symbols()->binary();
  CheckForeignTypeNames(*setup.symbols());
  CheckInfoUnits(binary, 1);
  const char* linkage = "_Z17LineTableSplitSum19LineTableSplitPoint";
  auto address = binary.GetELFSymbols().at(linkage).value;
  auto found =
      setup.symbols()->GetDwarfUnitForAddress(SymbolContext::ForRelativeAddresses(), address);
  ASSERT_TRUE(found);
  auto& split = *found.details_unit->GetBinary();
  CheckInfoUnits(split, 2, true);
  auto type = split.GetUnitAtIndex(UnitIndex(true, 0));
  ASSERT_TRUE(type);
  // line_table_split.cc defines the two-int struct and the entire function on line 14.
  CheckLayout(*type, "LineTableSplitPoint", 8, {{"x", 0}, {"y", 4}});
  auto entries = setup.symbols()->FindDebugNamesEntries("LineTableSplitSum");
  ASSERT_EQ(1u, entries.size());
  auto function_die =
      GetFirstDieOfTagAndName(*found.details_unit, DwarfTag::kSubprogram, "LineTableSplitSum");
  ASSERT_TRUE(function_die);
  EXPECT_EQ(function_die.ref().offset() - function_die.unit_header().offset,
            entries.front().die_unit_offset);
  EXPECT_EQ(split.GetSymbolFactory()->MakeLazy(function_die.ref()),
            setup.symbols()->DebugNamesEntryToSymbol(entries.front()));
  CheckFunction(*found.details_unit, binary, "LineTableSplitSum", linkage);
  CheckLine(*found.main_binary_unit, address, "line_table_split.cc", 14);
  CheckGlobal(*setup.symbols(), "split_point", "split_point");
}

class ForeignTypeUnitFixture : public testing::TestWithParam<bool> {};

TEST_P(ForeignTypeUnitFixture, SecondaryDieOwnership) {
  const auto dir = TestSymbolModule::GetTestDataDir() + "foreign_type_unit/";
  const bool packaged = GetParam();
  files::ScopedTempDir temp;
  std::string program = dir + "copies.so";
  if (packaged) {
    if (!std::filesystem::exists(dir + "retained.dwp"))
      GTEST_SKIP() << "Optional LLVM packager unavailable.";
    program = temp.path() + "/copies.so";
    ASSERT_TRUE(std::filesystem::copy_file(dir + "copies.so", program));
    ASSERT_TRUE(std::filesystem::copy_file(dir + "retained.dwp", program + ".dwp"));
  }
  TestSymbolModule setup(program, "");
  ASSERT_TRUE(setup.Init(packaged ? temp.path() : dir).ok());
  auto& module = *setup.symbols();
  auto entries = module.FindDebugNamesEntries("int");
  std::erase_if(entries, [](const auto& entry) { return !entry.foreign_tu_signature; });
  ASSERT_EQ(2u, entries.size());
  std::ranges::sort(entries, {}, &DebugNamesEntry::unit_offset);
  const auto& first = entries[0];
  const auto& second = entries[1];
  EXPECT_EQ(first.foreign_tu_signature, second.foreign_tu_signature);
  auto second_cu = module.GetDwarfUnitForAddress(
      SymbolContext::ForRelativeAddresses(), module.binary()->GetELFSymbols().at("ReadX300").value);
  ASSERT_TRUE(second_cu);
  EXPECT_EQ(0u, first.unit_offset);
  EXPECT_EQ(second_cu.main_binary_unit->GetOffset(), second.unit_offset);
  if (packaged)
    EXPECT_EQ(program + ".dwp", second_cu.details_unit->GetBinary()->GetName());
  EXPECT_NE(first.die_unit_offset, second.die_unit_offset);

  auto first_int = module.DebugNamesEntryToSymbol(first);
  EXPECT_EQ("int", first_int.Get()->GetAssignedName());
  // The same offset selects a valid base type in both encodings.
  auto collision = first;
  collision.die_unit_offset = second.die_unit_offset;
  EXPECT_EQ("double", module.DebugNamesEntryToSymbol(collision).Get()->GetAssignedName());

  auto second_int = module.DebugNamesEntryToSymbol(second);
  if (packaged) {
    // llvm-dwp retained the first TU.
    EXPECT_FALSE(second_int) << second_int.Get()->GetAssignedName();
  } else {
    EXPECT_EQ("int", second_int.Get()->GetAssignedName());
    for (const auto& [symbol, copy] : {std::pair{first_int, "line10"}, {second_int, "line300"}}) {
      auto unit = symbol.Get()->GetDwarfUnit();
      ASSERT_TRUE(unit);
      EXPECT_TRUE(
          std::filesystem::equivalent(dir + copy + "/same.dwo", unit->GetBinary()->GetName()));
    }
  }
  auto unhinted = second;
  unhinted.unit_offset.reset();
  auto unresolved = module.DebugNamesEntryToSymbol(unhinted);
  EXPECT_FALSE(unresolved) << unresolved.Get()->GetAssignedName();
}

INSTANTIATE_TEST_SUITE_P(DwarfFixture, ForeignTypeUnitFixture, testing::Bool(),
                         [](const auto& info) { return info.param ? "Package" : "Individual"; });

class GnuSplitFixture : public testing::TestWithParam<std::string> {};

TEST_P(GnuSplitFixture, CompilationUnits) {
  const auto dir = TestSymbolModule::GetTestDataDir() + "line_table_split/";
  const bool packaged = GetParam() == "package";
  const std::string name = packaged ? "clang_split4" : GetParam();
  const auto package = dir + name + ".dwp";
  if ((packaged && !std::filesystem::exists(package)) ||
      (name == "gcc_split4" && !std::filesystem::exists(dir + name + ".so")))
    GTEST_SKIP() << "Optional packager or compiler unavailable.";
  files::ScopedTempDir temp;
  auto program = temp.path() + "/program";
  ASSERT_TRUE(std::filesystem::copy_file(dir + name + ".so", program));
  if (packaged)
    ASSERT_TRUE(std::filesystem::copy_file(package, program + ".dwp"));
  TestSymbolModule setup(program, "");
  ASSERT_TRUE(setup.Init(dir).ok());
  auto& module = *setup.symbols();
  auto& binary = *module.binary();
  CheckInfoUnits(binary, 2);
  DwarfBinary* first_binary = nullptr;
  // The linker and packager both receive line_table_fixture.cc first and gnu_split.cc second.
  for (uint32_t i = 0; i < 2; ++i) {
    SCOPED_TRACE(i);
    auto linkage = i == 0 ? "_Z23LineTableFixtureVirtuali" : "split_function";
    auto found = module.GetDwarfUnitForAddress(SymbolContext::ForRelativeAddresses(),
                                               binary.GetELFSymbols().at(linkage).value);
    ASSERT_TRUE(found);
    auto unit = *found.details_unit;
    auto& split = *unit.GetBinary();
    if (i == 0)
      first_binary = &split;
    else if (packaged)
      EXPECT_EQ(first_binary, &split);
    EXPECT_EQ(UnitIndex(true, packaged ? i : 0), unit.GetUnitIndex());
    if (!packaged || i == 0)
      CheckInfoUnits(split, packaged ? 2 : 1, true);
    if (i == 0) {
      CheckLayout(unit, "FixturePoint", 8, {{"x", 0}, {"y", 4}});
      CheckFunction(unit, binary, "LineTableFixtureVirtual", "_Z23LineTableFixtureVirtuali");
    } else if (packaged) {
      ASSERT_FALSE(split.GetSections().cu_index.empty());
      // readelf -wi shows DW_OP_GNU_addr_index for the global. Resolve its operand with
      // this CU's skeleton, then check the result against split_value in readelf -sW.
      auto die = GetFirstDieOfTagAndName(unit, DwarfTag::kVariable, "split_value");
      ASSERT_TRUE(die);
      auto sym = split.GetSymbolFactory()->CreateSymbol(die.ref());
      auto var = sym->As<Variable>();
      ASSERT_TRUE(var);
      auto expr = var->location().default_expr();
      ASSERT_TRUE(expr);
      DataReader bytes(expr->data(), Endian::kLittle);
      EXPECT_EQ(DwarfOp::kGnuAddrIndex, bytes.Fixed(1));
      auto index = bytes.Uleb();
      ASSERT_TRUE(bytes.ok());
      EXPECT_EQ(0u, bytes.remaining());
      auto context = split.GetUnitContext(die);
      ASSERT_TRUE(context);
      EXPECT_EQ(binary.GetELFSymbols().at("split_value").value,
                context.value()->ReadAddress(index));
      // gnu_split.cc starts split_function on line 7 in the second skeleton.
      auto address = binary.GetELFSymbols().at("split_function").value;
      auto fn = unit.FunctionForRelativeAddress(address);
      ASSERT_TRUE(fn);
      EXPECT_EQ("split_function", fn.Get()->GetAssignedName());
      auto skeleton = binary.GetUnitAtIndex(UnitIndex(false, i));
      ASSERT_TRUE(skeleton);
      CheckLine(*skeleton, address, "gnu_split.cc", 7);
    }
  }
}

INSTANTIATE_TEST_SUITE_P(DwarfFixture, GnuSplitFixture,
                         testing::Values("clang_split4", "gcc_split4", "package"),
                         [](const auto& info) { return info.param; });

// The ELF symbols give the linked function addresses independently of split DWARF.
void CheckIndexedFunction(ModuleSymbolsImpl& module, const char* name, const char* linkage,
                          const std::string& companion) {
  SCOPED_TRACE(name);
  auto id = Identifier(name);
  auto refs = module.GetIndex().FindExact(id);
  ASSERT_EQ(1u, refs.size());
  auto indexed = module.IndexSymbolRefToSymbol(refs.front());
  auto function = indexed.Get()->As<Function>();
  ASSERT_TRUE(function);
  auto address = module.binary()->GetELFSymbols().at(linkage).value;
  const auto& ranges = function->code_ranges();
  ASSERT_FALSE(ranges.empty());
  EXPECT_EQ(address, ranges[0].begin());
  auto context = SymbolContext::ForRelativeAddresses();
  for (const auto& input : {InputLocation(id), InputLocation(address)}) {
    auto found = module.ResolveInputLocation(context, input);
    ASSERT_EQ(1u, found.size());
    EXPECT_EQ(address, found.front().address());
    auto fn = found.front().symbol().Get()->As<Function>();
    ASSERT_TRUE(fn);
    EXPECT_EQ(name, fn->GetAssignedName());
    auto unit = fn->GetDwarfUnit();
    ASSERT_TRUE(unit);
    EXPECT_TRUE(std::filesystem::equivalent(companion, unit->GetBinary()->GetName()));
  }
}

TEST(DwarfFixture, DiscoverPackage) {
  const auto dir = TestSymbolModule::GetTestDataDir() + "line_table_split/";
  if (!std::filesystem::exists(dir + "clang_split4.dwp"))
    GTEST_SKIP() << "Optional packager unavailable.";
  files::ScopedTempDir temp;
  auto program = temp.path() + "/program.so";
  files::ScopedTempDir debug_dir;
  auto debug = debug_dir.path() + "/symbols.debug";
  ASSERT_TRUE(std::filesystem::copy_file(dir + "clang_split4.so", program));
  ASSERT_TRUE(std::filesystem::copy_file(dir + "clang_split4.debug", debug));
  auto package = program + ".dwp";
  ASSERT_TRUE(std::filesystem::copy_file(dir + "clang_split4.dwp", package));
  ASSERT_TRUE(std::filesystem::copy_file(dir + "partial.dwp", debug + ".dwp"));

  // Both candidates exist, and neither individual DWO is in the lookup directory.
  {
    TestSymbolModule setup(debug, program);
    ASSERT_TRUE(setup.Init(temp.path()).ok());
    EXPECT_EQ(0u, setup.symbols()->GetStatus().load_problems.count());
    CheckIndexedFunction(*setup.symbols(), "LineTableFixtureVirtual",
                         "_Z23LineTableFixtureVirtuali", package);
    CheckIndexedFunction(*setup.symbols(), "split_function", "split_function", package);
    CheckGlobal(*setup.symbols(), "split_value", "split_value");
  }

  // The package beside the debug file contains only the second CU, at package offset zero.
  ASSERT_TRUE(std::filesystem::remove(package));
  auto individual = temp.path() + "/clang_split4_first.dwo";
  ASSERT_TRUE(std::filesystem::copy_file(dir + "clang_split4_first.dwo", individual));
  TestSymbolModule setup(debug, program);
  ASSERT_TRUE(setup.Init(temp.path()).ok());
  EXPECT_EQ((std::vector<std::string>{debug + ".dwp: No unique package CU for 1 skeleton. "
                                              "Trying individual DWO files."}),
            setup.symbols()->GetStatus().load_problems.messages);
  CheckIndexedFunction(*setup.symbols(), "LineTableFixtureVirtual", "_Z23LineTableFixtureVirtuali",
                       individual);
  CheckIndexedFunction(*setup.symbols(), "split_function", "split_function", debug + ".dwp");
}

TEST(DwarfFixture, DiscoverPackageWithTypeUnit) {
  const auto dir = TestSymbolModule::GetTestDataDir();
  if (!std::filesystem::exists(dir + "line_table/clang_split.dwp"))
    GTEST_SKIP() << "Optional LLVM packager unavailable.";
  files::ScopedTempDir temp;
  auto program = temp.path() + "/library.so";
  auto package = temp.path() + "/library.dwp";
  ASSERT_TRUE(std::filesystem::copy_file(dir + "line_table_split/clang_split.so", program));
  ASSERT_TRUE(std::filesystem::copy_file(dir + "line_table/clang_split.dwp", package));
  TestSymbolModule setup(program, "");
  ASSERT_TRUE(setup.Init(temp.path()).ok());
  CheckForeignTypeNames(*setup.symbols());
  CheckIndexedFunction(*setup.symbols(), "LineTableSplitSum",
                       "_Z17LineTableSplitSum19LineTableSplitPoint", package);
  CheckGlobal(*setup.symbols(), "split_point", "split_point");
  // The definition of the two-int struct in line_table_split.cc is in the split type unit.
  auto refs = setup.symbols()->GetIndex().FindExact(Identifier("LineTableSplitPoint"));
  ASSERT_EQ(1u, refs.size());
  auto symbol = setup.symbols()->IndexSymbolRefToSymbol(refs.front());
  auto type = symbol.Get()->As<Collection>();
  ASSERT_TRUE(type);
  EXPECT_EQ(8u, type->byte_size());
  auto unit = type->GetDwarfUnit();
  ASSERT_TRUE(unit);
  EXPECT_EQ(DwarfTag::kTypeUnit, unit->GetUnitDie().tag());
}

TEST(DwarfFixture, CheckedInFission) {
  const auto dir = TestSymbolModule::GetTestDataDir() + "fission/";
  TestSymbolModule setup(dir + "fission", "");
  ASSERT_TRUE(setup.Init(dir).ok());
  auto& binary = *setup.symbols()->binary();
  // fission/build.sh links other.o then main.o. readelf -wiN gives their skeleton
  // offsets as 0 and 0x33. Each standalone companion starts at 0.
  ASSERT_EQ(2u, binary.GetNormalUnitCount());
  for (const auto& [linkage, offset] : {std::pair{"_Z9CallOtherv", 0u}, std::pair{"main", 0x33u}}) {
    auto address = binary.GetELFSymbols().at(linkage).value;
    auto found =
        setup.symbols()->GetDwarfUnitForAddress(SymbolContext::ForRelativeAddresses(), address);
    ASSERT_TRUE(found);
    EXPECT_EQ(offset, found.main_binary_unit->GetOffset());
    auto& split = *found.details_unit->GetBinary();
    CheckInfoUnits(split, 1, true);
    if (offset == 0)
      CheckFunction(*found.details_unit, binary, "CallOther", linkage);
    else
      CheckLine(*found.main_binary_unit, address, "main.cc", 10);
    // main.cc and other.cc contain only functions. GCC also emits the base type int.
    auto die = GetFirstDieOfTagAndName(*found.details_unit, DwarfTag::kBaseType, "int");
    ASSERT_TRUE(die);
    auto symbol = split.GetSymbolFactory()->CreateSymbol(die.ref());
    ASSERT_TRUE(symbol->As<Type>());
    EXPECT_EQ(4u, symbol->As<Type>()->byte_size());
  }
}

TEST(DwarfFixture, TypeUnitFunctions) {
  for (const char* name : {"gcc_dwarf4", "gcc_dwarf5"}) {
    SCOPED_TRACE(name);
    auto path = TestSymbolModule::GetTestDataDir() + "type_unit/" + name + ".so";
    if (!std::filesystem::exists(path))
      GTEST_SKIP() << "GCC unavailable.";
    TestSymbolModule setup(path, "");
    ASSERT_TRUE(setup.Init().ok());
    auto& binary = *setup.symbols()->binary();
    auto unit = GetUnitWithNameEndingIn(binary, false, "type_unit_fixture.cc");
    ASSERT_TRUE(unit);
    // TypeUnitValue reads type_unit_outer on line 20.
    CheckFunction(*unit, binary, "TypeUnitValue", "_Z13TypeUnitValuev");
    CheckLine(*unit, binary.GetELFSymbols().at("_Z13TypeUnitValuev").value, "type_unit_fixture.cc",
              20);
  }
}

void CheckIntParameter(const DwarfUnit& unit, uint64_t address, const char* name,
                       const std::vector<uint8_t>& location) {
  auto fn = unit.FunctionForRelativeAddress(address);
  auto function = fn.Get()->As<Function>();
  ASSERT_TRUE(function);
  ASSERT_EQ(1u, function->parameters().size());
  auto param = function->parameters().front().Get()->As<Variable>();
  ASSERT_TRUE(param);
  EXPECT_EQ(name, param->GetAssignedName());
  auto expr = param->location().ExprForIP(SymbolContext::ForRelativeAddresses(), address);
  ASSERT_TRUE(expr);
  EXPECT_EQ(location, expr->data());
  ASSERT_TRUE(param->type().Get()->As<Type>());
  EXPECT_EQ(4u, param->type().Get()->As<Type>()->byte_size());
}

TEST(DwarfFixture, InlineParameters) {
  TestSymbolModule setup(
      TestSymbolModule::GetTestDataDir() + "inline_params/clang_inline_params.so", "");
  ASSERT_TRUE(setup.Init().ok());
  auto& binary = *setup.symbols()->binary();
  CheckInfoUnits(binary, 1);
  auto unit = binary.GetUnitAtIndex(UnitIndex(false, 0));
  ASSERT_TRUE(unit);
  // readelf -wo shows the caller's int argument in the x86-64 ABI register at entry.
  auto address = binary.GetELFSymbols().at("_Z18InlineParamsCalleri").value;
  CheckFunction(*unit, binary, "InlineParamsCaller", "_Z18InlineParamsCalleri");
  CheckLine(*unit, address, "inline_params_fixture.cc", 16);
  CheckIntParameter(*unit, address, "x", {DwarfOp::kReg5});
  CheckLayout(*unit, "InlineParamsClass", 4, {{"value", 0}});
}

TEST(DwarfFixture, AddrxOffset) {
  TestSymbolModule setup(TestSymbolModule::GetTestDataDir() + "addrx_offset/clang_addrx_offset.so",
                         "");
  ASSERT_TRUE(setup.Init().ok());
  auto& binary = *setup.symbols()->binary();
  CheckInfoUnits(binary, 1);
  auto unit = binary.GetUnitAtIndex(UnitIndex(false, 0));
  ASSERT_TRUE(unit);
  auto address = binary.GetELFSymbols().at("_Z16AddrxOffsetFirsti").value;
  CheckFunction(*unit, binary, "AddrxOffsetFirst", "_Z16AddrxOffsetFirsti");
  CheckLine(*unit, address, "addrx_offset_fixture.cc", 9);
  // This pins Clang's -O0 spill of the sole int argument. readelf -wi shows a frame-relative
  // displacement of -4, encoded as the signed LEB128 byte 0x7c.
  CheckIntParameter(*unit, address, "a", {DwarfOp::kFbreg, 0x7c});
}

TEST(DwarfFixture, FunctionNames) {
  for (const std::string accelerator : {"Disable", "Dwarf"}) {
    SCOPED_TRACE(accelerator);
    TestSymbolModule setup(
        TestSymbolModule::GetTestDataDir() + "function_names/" + accelerator + ".so", "");
    ASSERT_TRUE(setup.Init().ok());
    auto& binary = *setup.symbols()->binary();
    CheckInfoUnits(binary, 1);
    auto unit = binary.GetUnitAtIndex(UnitIndex(false, 0));
    ASSERT_TRUE(unit);
    // functions.ll gives "f" the linkage name _ZN1a1b1fEi and source line 1.
    CheckFunction(*unit, binary, "f", "_ZN1a1b1fEi");
    CheckLine(*unit, binary.GetELFSymbols().at("_ZN1a1b1fEi").value, "functions.cc", 1);
    if (accelerator == "Dwarf") {
      ASSERT_TRUE(binary.GetDebugNames());
      auto entries = FindDebugNamesEntries(*binary.GetDebugNames(), "_ZN1a1b1fEi");
      ASSERT_EQ(1u, entries.size());
      EXPECT_EQ(DwarfTag::kSubprogram, entries.front().tag);
      EXPECT_EQ(GetFirstDieOfTagAndName(*unit, DwarfTag::kSubprogram, "f").ref(),
                setup.symbols()->DebugNamesEntryToSymbol(entries.front()).die_ref());
    }
  }
}

TEST(DwarfFixture, AssemblyUnits) {
  for (const std::string name : {"data_forms", "specification", "function_address"}) {
    SCOPED_TRACE(name);
    TestSymbolModule setup(TestSymbolModule::GetTestDataDir() + name + "/" + name + ".so", "");
    ASSERT_TRUE(setup.Init().ok());
    auto& binary = *setup.symbols()->binary();
    // .debug_info in the assembly sources contains two units except for function_address.
    CheckInfoUnits(binary, name == "function_address" ? 1 : 2);
    if (name == "specification") {
      auto unit = binary.GetUnitAtIndex(UnitIndex(false, 0));
      ASSERT_TRUE(unit);
      // The .loc directive places the first instruction at member.h line 27.
      CheckLine(*unit, binary.GetFirstCodeAddress(), "member.h", 27);
    }
  }
}

}  // namespace
}  // namespace zxdb
