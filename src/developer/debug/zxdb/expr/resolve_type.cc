// Copyright 2020 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/expr/resolve_type.h"

#include <algorithm>
#include <string>
#include <vector>

#include "src/developer/debug/zxdb/expr/expr_parser.h"
#include "src/developer/debug/zxdb/expr/find_name.h"
#include "src/developer/debug/zxdb/expr/found_name.h"
#include "src/developer/debug/zxdb/expr/index_walker.h"
#include "src/developer/debug/zxdb/symbols/code_block.h"
#include "src/developer/debug/zxdb/symbols/compile_unit.h"
#include "src/developer/debug/zxdb/symbols/index.h"
#include "src/developer/debug/zxdb/symbols/lazy_symbol.h"
#include "src/developer/debug/zxdb/symbols/module_symbols.h"
#include "src/developer/debug/zxdb/symbols/target_symbols.h"
#include "src/developer/debug/zxdb/symbols/type.h"

namespace zxdb {

namespace {

bool SameTypeKind(DwarfTag a, DwarfTag b) {
  auto class_or_struct = [](DwarfTag tag) {
    return tag == DwarfTag::kClassType || tag == DwarfTag::kStructureType;
  };
  return a == b || (class_or_struct(a) && class_or_struct(b));
}

// Function names alone cannot distinguish overloaded functions or nested lexical blocks.
UncachedLazySymbol EnclosingBlock(const Type& type) {
  for (auto parent = type.parent(); parent;) {
    auto symbol = parent.Get();
    if (symbol->As<CodeBlock>())
      return parent;
    parent = symbol->parent();
  }
  return {};
}

struct Definition {
  fxl::RefPtr<Type> type;
  const ModuleSymbols* module;

  std::string Describe() const {
    auto unit = type->GetCompileUnit();
    const auto& path = module->GetProgramName();
    return unit ? path + " (" + unit->name() + ")" : path;
  }
};

// Callers stop searching once they have two distinct definitions.
void AddDefinition(const Type* type, const ModuleSymbols* module,
                   std::vector<Definition>& matches) {
  if (!matches.empty() && type->GetDieRef() &&
      type->GetLazySymbol() == matches.front().type->GetLazySymbol())
    return;
  matches.push_back({RefPtrTo(type), module});
}

// A unit filter lets a common header type resolve without decoding copies from other units.
void FindDefinitions(const Type& decl, DwarfLang lang, const ModuleSymbols* module,
                     const DwarfUnit* only_unit, const UncachedLazySymbol& block,
                     std::vector<Definition>& matches) {
  IndexWalker scope(&module->GetIndex());
  if (decl.GetIdentifier().components().empty() ||
      !scope.WalkInto(ToParsedIdentifier(decl.GetIdentifier())))
    return;
  for (auto* node : scope.current()) {
    if (node->kind() != IndexNode::Kind::kType)
      continue;
    for (const auto& ref : node->dies()) {
      auto lazy = module->IndexSymbolRefToSymbol(ref);
      if (!lazy || (only_unit && !only_unit->Contains(lazy)))
        continue;
      auto* type = lazy.Get()->As<Type>();
      if (!type || type->is_declaration() || !SameTypeKind(type->tag(), decl.tag()) ||
          !type->GetIdentifier().EqualsIgnoringQualification(decl.GetIdentifier()) ||
          (block && EnclosingBlock(*type) != block))
        continue;
      auto other_lang = type->GetLanguage();
      if (lang != DwarfLang::kNone && other_lang != DwarfLang::kNone && lang != other_lang &&
          !(DwarfLangIsCFamily(lang) && DwarfLangIsCFamily(other_lang)))
        continue;
      AddDefinition(type, module, matches);
      if (matches.size() == 2)
        return;
    }
  }
}

fxl::RefPtr<Type> ResolveDeclaration(const FindNameContext& context, const Type* decl, Err* err) {
  const auto& name = decl->GetIdentifier();
  auto origin = decl->GetCompileUnit();
  auto lang = origin ? origin->language() : DwarfLang::kNone;
  auto block = EnclosingBlock(*decl);
  bool local_name = block || std::ranges::any_of(name.components(), IsAnonymousComponent);

  std::vector<Definition> matches;

  if (origin && origin->module() && origin->dwarf_unit() && decl->GetDieRef()) {
    auto* module = origin->module().get();
    auto* unit = origin->dwarf_unit();
    const auto& specs = module->GetIndex().type_specifications();
    auto [begin, end] =
        specs.equal_range({unit->GetBinary(), unit->GetUnitIndex(), decl->GetDieRef().offset()});
    for (auto it = begin; it != end && matches.size() < 2; ++it) {
      auto lazy = module->IndexSymbolRefToSymbol(it->second);
      if (auto* type = lazy.Get()->As<Type>();
          type && !type->is_declaration() && SameTypeKind(type->tag(), decl->tag()))
        AddDefinition(type, module, matches);
    }
    if (matches.empty())
      FindDefinitions(*decl, lang, module, unit, block, matches);
  }
  if (matches.empty() && !local_name) {
    if (context.module_symbols)
      FindDefinitions(*decl, lang, context.module_symbols, nullptr, block, matches);
    if (context.target_symbols) {
      for (auto* module : context.target_symbols->GetModuleSymbols()) {
        if (matches.size() == 2)
          break;
        if (module != context.module_symbols)
          FindDefinitions(*decl, lang, module, nullptr, block, matches);
      }
    }
  }
  if (matches.size() == 1)
    return matches.front().type;
  if (err && matches.size() == 2)
    *err = Err("Ambiguous definition of '%s': candidates include %s and %s.",
               decl->GetFullName().c_str(), matches[0].Describe().c_str(),
               matches[1].Describe().c_str());
  return RefPtrTo(decl);
}

}  // namespace

fxl::RefPtr<Type> GetConcreteType(const FindNameContext& find_name_context, const Type* type,
                                  Err* err) {
  if (!type)
    return fxl::RefPtr<Type>();

  const Type* concrete = type->StripCVT();
  if (concrete->is_declaration())
    return ResolveDeclaration(find_name_context, concrete, err);
  return RefPtrTo(concrete);
}

fxl::RefPtr<Type> GetConcreteType(const FindNameContext& context, const LazySymbol& symbol) {
  if (!symbol)
    return fxl::RefPtr<Type>();

  const Type* type = symbol.Get()->As<Type>();
  if (!type)
    return fxl::RefPtr<Type>();

  return GetConcreteType(context, type);
}

fxl::RefPtr<Type> FindTypeDefinition(const FindNameContext& context, const Type* type) {
  return type && type->is_declaration() ? ResolveDeclaration(context, type, nullptr)
                                        : RefPtrTo(type);
}

fxl::RefPtr<Type> FindTypeDefinition(const FindNameContext& context, ParsedIdentifier looking_for) {
  FindNameOptions opts(FindNameOptions::kNoKinds);
  opts.find_type_defs = true;

  looking_for.set_qualification(IdentifierQualification::kGlobal);
  if (FoundName result = FindName(context, opts, looking_for)) {
    FX_DCHECK(result.type());
    return result.type();
  }
  return nullptr;
}

fxl::RefPtr<Type> FindTypeDefinition(const FindNameContext& context, std::string_view looking_for) {
  ParsedIdentifier ident;
  if (ExprParser::ParseIdentifier(std::string(looking_for), &ident).has_error())
    return nullptr;
  return FindTypeDefinition(context, std::move(ident));
}

}  // namespace zxdb
