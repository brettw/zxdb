// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/index_test_support.h"

#include <iomanip>
#include <sstream>

#include "src/developer/debug/zxdb/symbols/base_type.h"
#include "src/developer/debug/zxdb/symbols/dwarf_die_ref.h"
#include "src/developer/debug/zxdb/symbols/type_test_support.h"
#include "src/developer/debug/zxdb/symbols/variable_test_support.h"

namespace zxdb {

namespace {

IndexNode::Kind KindForSymbol(const fxl::RefPtr<Symbol>& sym) {
  if (sym->As<Type>())
    return IndexNode::Kind::kType;
  if (sym->As<Namespace>())
    return IndexNode::Kind::kNamespace;
  if (sym->As<Function>())
    return IndexNode::Kind::kFunction;
  if (sym->As<Variable>())
    return IndexNode::Kind::kVar;

  FX_NOTREACHED();
  return IndexNode::Kind::kVar;
}

void DumpRef(std::ostream& out, const IndexNode::SymbolRef& ref) {
  const char* kinds[] = {"null", "def", "decl"};
  out << ' ' << kinds[ref.kind()] << ' ' << ref.dwo_index() << ' ' << ref.die_ref() << std::dec;
}

void DumpChildren(std::ostream& out, const IndexNode& node, int indent) {
  using Kind = IndexNode::Kind;
  for (auto [kind, label] : {std::pair{Kind::kNamespace, "namespace"},
                             {Kind::kType, "type"},
                             {Kind::kFunction, "function"},
                             {Kind::kVar, "variable"}}) {
    for (const auto& [name, child] : node.MapForKind(kind)) {
      out << std::string(indent, ' ') << label << ' ' << std::quoted(name);
      for (const auto& ref : child.dies())
        DumpRef(out, ref);
      out << '\n';
      DumpChildren(out, child, indent + 2);
    }
  }
}

}  // namespace

std::string DumpIndex(const Index& index) {
  std::ostringstream out;
  DumpChildren(out, index.root(), 0);
  for (const auto& [leaf, entry] : index.function_names().entries_) {
    out << "name " << entry.name.GetDebugName();
    DumpRef(out, std::get<IndexNode::SymbolRef>(entry.ref));
    out << '\n';
  }
  for (const auto& ref : index.main_functions()) {
    out << "main";
    DumpRef(out, ref);
    out << '\n';
  }
  for (const auto& skeleton : index.dwo_refs()) {
    out << "skeleton " << (skeleton.unit_index.is_dwo ? "split " : "normal ")
        << skeleton.unit_index.index << ' ';
    if (skeleton.dwo_id)
      out << "0x" << std::hex << *skeleton.dwo_id << std::dec;
    else
      out << "no-id";
    out << ' ' << std::quoted(skeleton.comp_dir) << ' ' << std::quoted(skeleton.dwo_name) << '\n';
  }
  return out.str();
}

int TestIndexedSymbol::next_die_ref = 1;

TestIndexedSymbol::TestIndexedSymbol(MockModuleSymbols* mod_sym, IndexNode* index_parent,
                                     const std::string& name, fxl::RefPtr<Symbol> sym)
    : die_ref(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
              DwarfDieRef::Main(next_die_ref++)),
      index_node(index_parent->AddChild(KindForSymbol(sym), name.c_str(), die_ref)),
      symbol(std::move(sym)) {
  mod_sym->AddSymbolRef(die_ref, symbol);
}

TestIndexedGlobalVariable::TestIndexedGlobalVariable(MockModuleSymbols* mod_sym,
                                                     IndexNode* index_parent,
                                                     const std::string& var_name)
    : TestIndexedSymbol(mod_sym, index_parent, var_name,
                        MakeVariableForTest(var_name, MakeInt32Type(), 0x100, 0x200, DwarfExpr())),
      var(symbol->As<Variable>()) {}

}  // namespace zxdb
