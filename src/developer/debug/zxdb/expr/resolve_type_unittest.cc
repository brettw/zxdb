// Copyright 2020 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/expr/resolve_type.h"

#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/expr/find_name.h"
#include "src/developer/debug/zxdb/symbols/code_block.h"
#include "src/developer/debug/zxdb/symbols/collection.h"
#include "src/developer/debug/zxdb/symbols/dwarf/dwarf_section_builder.h"
#include "src/developer/debug/zxdb/symbols/dwarf_attr.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die_ref.h"
#include "src/developer/debug/zxdb/symbols/dwarf_tag.h"
#include "src/developer/debug/zxdb/symbols/index_test_support.h"
#include "src/developer/debug/zxdb/symbols/modified_type.h"
#include "src/developer/debug/zxdb/symbols/module_symbols_impl.h"
#include "src/developer/debug/zxdb/symbols/process_symbols_test_setup.h"
#include "src/developer/debug/zxdb/symbols/test_symbol_module.h"
#include "src/developer/debug/zxdb/symbols/type_test_support.h"
#include "src/lib/elflib/elflib_test_support.h"
#include "src/lib/files/scoped_temp_dir.h"

namespace zxdb {

// Also tests ResolveForwardDefinition().
TEST(ResolveType, GetConcreteType) {
  ProcessSymbolsTestSetup setup;
  MockModuleSymbols* module_symbols = setup.InjectMockModule();
  SymbolContext symbol_context(ProcessSymbolsTestSetup::kDefaultLoadAddress);

  const char kMyStructName[] = "MyStruct";

  // Make a forward declaration. It has the declaration flag set and no members or size.
  auto forward_decl = fxl::MakeRefCounted<Collection>(DwarfTag::kStructureType);
  forward_decl->set_assigned_name(kMyStructName);
  forward_decl->set_is_declaration(true);

  // A const modification of the forward declaration.
  auto const_forward_decl = fxl::MakeRefCounted<ModifiedType>(DwarfTag::kConstType, forward_decl);

  FindNameContext find_name_context(&setup.process(), symbol_context);

  // Resolving the const forward-defined value gives the non-const version.
  auto result_type = GetConcreteType(find_name_context, const_forward_decl.get());
  EXPECT_EQ(forward_decl.get(), result_type.get());

  // Make a definition for the type. It has one 32-bit data member.
  auto def = MakeCollectionType(DwarfTag::kStructureType, kMyStructName, {{"a", MakeInt32Type()}});

  // Index the declaration of the type.
  TestIndexedSymbol indexed_def(module_symbols, &module_symbols->index().root(), kMyStructName,
                                def);

  // Now that the index exists for the type, both the const and non-const declarations should
  // resolve to the full definition.
  result_type = GetConcreteType(find_name_context, forward_decl.get());
  EXPECT_EQ(def.get(), result_type.get());
  result_type = GetConcreteType(find_name_context, const_forward_decl.get());
  EXPECT_EQ(def.get(), result_type.get());

  // String-based lookup should also resolve to the concrete definition and return null for unknown
  // or unparsable names.
  EXPECT_EQ(def.get(), FindTypeDefinition(find_name_context, kMyStructName).get());
  EXPECT_EQ(nullptr, FindTypeDefinition(find_name_context, "NonExistentStruct").get());
  EXPECT_EQ(nullptr, FindTypeDefinition(find_name_context, "").get());
}

TEST(ResolveType, DefinitionByUnitOrSpecification) {
  using Attr = AbbrevTable::AttributeSpec;
  constexpr Attr name{uint64_t(DwarfAttr::kName), uint64_t(DwarfForm::kString)};
  constexpr Attr size{uint64_t(DwarfAttr::kByteSize), uint64_t(DwarfForm::kData1)};
  constexpr Attr declaration[] = {
      name, {uint64_t(DwarfAttr::kDeclaration), uint64_t(DwarfForm::kFlagPresent)}};
  constexpr Attr definition[] = {name, size};
  constexpr Attr specification[] = {
      {uint64_t(DwarfAttr::kSpecification), uint64_t(DwarfForm::kRefAddr)}, size};

  std::vector<uint8_t> abbrev, info;
  DwarfSectionBuilder table(abbrev, Endian::kLittle);
  table.AbbrevDeclaration(1, uint64_t(DwarfTag::kCompileUnit), true);
  table.AbbrevDeclaration(2, uint64_t(DwarfTag::kEnumerationType), false, declaration);
  table.AbbrevDeclaration(3, uint64_t(DwarfTag::kEnumerationType), false, definition);
  table.AbbrevDeclaration(4, uint64_t(DwarfTag::kEnumerationType), false, specification);
  table.AbbrevDeclaration(5, uint64_t(DwarfTag::kSubprogram), false);
  table.EndAbbrevTable();

  DwarfSectionBuilder writer(info, Endian::kLittle);
  auto write_decl = [&] {
    size_t offset = info.size();
    writer.Uleb(2);
    writer.CString("State");
    return DwarfDieRef::Main(offset);
  };
  auto cu = writer.BeginUnit({});
  writer.Uleb(1);
  auto first = write_decl();
  writer.Uleb(0);
  writer.EndUnit(cu);
  cu = writer.BeginUnit({});
  writer.Uleb(1);
  auto second = write_decl();
  writer.Uleb(3);
  writer.CString("State");
  writer.Fixed(4, 1);
  writer.Uleb(0);
  writer.EndUnit(cu);
  cu = writer.BeginUnit({});
  writer.Uleb(1);
  writer.Uleb(4);
  writer.Offset(first.offset(), 4);
  writer.Fixed(8, 1);
  auto function = DwarfDieRef::Main(info.size());
  writer.Uleb(5);
  writer.Uleb(0);
  writer.EndUnit(cu);

  files::ScopedTempDir temp;
  std::string path;
  ASSERT_TRUE(temp.NewTempFileWithData(
      elflib::test::MakeElf({{".debug_info", info}, {".debug_abbrev", abbrev}}), &path));
  TestSymbolModule module(path, "");
  ASSERT_TRUE(module.Init().ok());
  FindNameContext context;
  context.module_symbols = module.symbols();
  auto frame_function = module.symbols()->GetSymbolFactory()->MakeLazy(function);
  context.block = frame_function.Get()->As<CodeBlock>();
  ASSERT_TRUE(context.block);
  auto resolve = [&](DwarfDieRef ref) {
    return GetConcreteType(context, module.symbols()->GetSymbolFactory()->MakeLazy(ref));
  };
  EXPECT_EQ(8u, resolve(first)->byte_size());
  EXPECT_EQ(4u, resolve(second)->byte_size());
  // A name typed in the frame uses its own unit; the declaration above lives in another.
  auto named = FindTypeDefinition(context, "State");
  ASSERT_TRUE(named);
  EXPECT_EQ(8u, named->byte_size());
}

TEST(ResolveType, SpecificationsShareDefinition) {
  using Attr = AbbrevTable::AttributeSpec;
  constexpr Attr name{uint64_t(DwarfAttr::kName), uint64_t(DwarfForm::kString)};
  constexpr Attr declaration[] = {
      name, {uint64_t(DwarfAttr::kDeclaration), uint64_t(DwarfForm::kFlagPresent)}};
  constexpr Attr links[] = {{uint64_t(DwarfAttr::kSpecification), uint64_t(DwarfForm::kRef4)},
                            {uint64_t(DwarfAttr::kSignature), uint64_t(DwarfForm::kRefSig8)}};
  constexpr uint64_t kStruct = uint64_t(DwarfTag::kStructureType);
  constexpr uint64_t kSignature = 0;
  std::vector<uint8_t> abbrev, info;
  DwarfSectionBuilder table(abbrev, Endian::kLittle);
  table.AbbrevDeclaration(1, uint64_t(DwarfTag::kCompileUnit), true);
  table.AbbrevDeclaration(2, kStruct, false, declaration);
  table.AbbrevDeclaration(3, kStruct, false, links);
  table.AbbrevDeclaration(4, uint64_t(DwarfTag::kTypeUnit), true);
  table.AbbrevDeclaration(5, kStruct, false, {&name, 1});
  table.EndAbbrevTable();

  DwarfSectionBuilder writer(info, Endian::kLittle);
  auto cu = writer.BeginUnit({});
  writer.Uleb(1);
  auto decl = DwarfDieRef::Main(info.size());
  writer.Uleb(2);
  writer.CString("State");
  // Both specification entries refer to the same definition in the type unit.
  for (int i = 0; i < 2; ++i) {
    writer.Uleb(3);
    writer.Offset(decl.offset(), 4);
    writer.Fixed(kSignature, 8);
  }
  writer.Uleb(0);
  writer.EndUnit(cu);

  constexpr uint64_t kTypeOffset = 25;  // DWARF 5 type unit header and root abbreviation.
  auto tu = writer.BeginUnit(
      {.unit_type = kUnitTypeType, .type_signature = kSignature, .type_offset = kTypeOffset});
  writer.Uleb(4);
  auto definition = DwarfDieRef::Main(info.size());
  writer.Uleb(5);
  writer.CString("State");
  writer.Uleb(0);
  writer.EndUnit(tu);

  files::ScopedTempDir temp;
  std::string path;
  ASSERT_TRUE(temp.NewTempFileWithData(
      elflib::test::MakeElf({{".debug_info", info}, {".debug_abbrev", abbrev}}), &path));
  TestSymbolModule module(path, "");
  ASSERT_TRUE(module.Init().ok());
  FindNameContext context;
  context.module_symbols = module.symbols();
  auto result = GetConcreteType(context, module.symbols()->GetSymbolFactory()->MakeLazy(decl));
  ASSERT_TRUE(result);
  EXPECT_EQ(definition, result->GetDieRef());
}

TEST(ResolveType, DefinitionsAcrossModules) {
  ProcessSymbolsTestSetup setup;
  auto engine = fxl::MakeRefCounted<MockModuleSymbols>("libengine.so");
  auto plugin = fxl::MakeRefCounted<MockModuleSymbols>("libplugin.so");
  setup.InjectModule("engine", "aa", 0x10000, engine);
  setup.InjectModule("plugin", "bb", 0x20000, plugin);
  FindNameContext context(&setup.process(), SymbolContext(0x20000));

  auto decl = fxl::MakeRefCounted<Collection>(DwarfTag::kStructureType, "State");
  decl->set_is_declaration(true);
  auto type = MakeCollectionType(DwarfTag::kStructureType, "State", {{"count", MakeInt32Type()}});
  TestIndexedSymbol first(engine.get(), &engine->index().root(), "State", type);
  TestIndexedSymbol unrelated(plugin.get(), &plugin->index().root(), "State",
                              MakeCollectionType(DwarfTag::kUnionType, "State", {}));
  EXPECT_EQ(type, GetConcreteType(context, decl.get()));

  TestIndexedSymbol second(
      plugin.get(), &plugin->index().root(), "State",
      MakeCollectionType(DwarfTag::kStructureType, "State", {{"flags", MakeInt32Type()}}));
  Err err;
  EXPECT_EQ(decl.get(), GetConcreteType(context, decl.get(), &err).get());
  EXPECT_NE(std::string::npos, err.msg().find("libengine.so"));
  EXPECT_NE(std::string::npos, err.msg().find("libplugin.so"));
}

// struct Foo; typedef Foo Foo;
TEST(ResolveType, TypedefCycle) {
  ProcessSymbolsTestSetup setup;
  MockModuleSymbols* module_symbols = setup.InjectMockModule();
  SymbolContext symbol_context(ProcessSymbolsTestSetup::kDefaultLoadAddress);
  FindNameContext context(&setup.process(), symbol_context);

  auto forward_decl = fxl::MakeRefCounted<Collection>(DwarfTag::kStructureType, "Foo");
  forward_decl->set_is_declaration(true);
  auto typedef_decl = fxl::MakeRefCounted<ModifiedType>(DwarfTag::kTypedef, forward_decl);
  typedef_decl->set_assigned_name("Foo");
  TestIndexedSymbol indexed_typedef(module_symbols, &module_symbols->index().root(), "Foo",
                                    typedef_decl);

  EXPECT_EQ(forward_decl, GetConcreteType(context, forward_decl.get()));
  EXPECT_EQ(forward_decl, GetConcreteType(context, typedef_decl.get()));
}

}  // namespace zxdb
