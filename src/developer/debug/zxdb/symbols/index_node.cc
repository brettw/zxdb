// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/index_node.h"

#include <lib/syslog/cpp/macros.h>

#include <algorithm>
#include <iterator>
#include <sstream>

#include "src/developer/debug/zxdb/symbols/dwarf_die_ref.h"
#include "src/developer/debug/zxdb/symbols/function.h"
#include "src/developer/debug/zxdb/symbols/symbol_factory.h"

namespace zxdb {

namespace {

void DumpMap(const IndexNode::Map& map, int indent, const char* heading,
             const SymbolFactory* factory_for_loc, std::ostream& out) {
  if (map.empty())
    return;

  out << std::string(indent * 2, ' ') << heading << std::endl;
  for (const auto& cur : map)
    cur.second.Dump(cur.first, out, factory_for_loc, indent + 1);
}

}  // namespace

IndexNode* IndexNode::AddChild(Kind kind, std::string_view name) {
  FX_DCHECK(name.data());

  Map& map = MapForKind(kind);
  auto found = map.lower_bound(name);
  if (found == map.end() || found->first != name) {
    found = map.emplace_hint(found, std::piecewise_construct, std::forward_as_tuple(name),
                             std::forward_as_tuple(kind));
  }

  return &found->second;
}

IndexNode* IndexNode::AddChild(Kind kind, std::string_view name, const SymbolRef& ref) {
  auto added = AddChild(kind, name);
  added->AddDie(ref);
  return added;
}

void IndexNode::AddDie(const SymbolRef& ref) {
  switch (kind_) {
    case Kind::kNone:
    case Kind::kRoot:
    case Kind::kTemplateParameter:
      FX_NOTREACHED() << "Should not try to add a none, root, or template param DIE.";
      return;
    case Kind::kNamespace:
      // Don't bother saving namespaces.
      return;
    case Kind::kType:
      // Prefer a definition, then the smallest reference within the same category.
      if (!dies_.empty()) {
        auto& best = dies_.front();
        if (std::pair(ref.is_declaration(), ref) < std::pair(best.is_declaration(), best))
          best = ref;
        return;
      }
      break;
    case Kind::kFunction:
    case Kind::kVar:
      // Most units visit references in order, so they can append.
      if (!dies_.empty() && ref < dies_.back()) {
        dies_.insert(std::ranges::upper_bound(dies_, ref), ref);
        return;
      }
      break;
  }

  dies_.push_back(ref);
}

const IndexNode::Map& IndexNode::MapForKind(Kind kind) const {
  FX_DCHECK(static_cast<int>(kind) >= 0 &&
            static_cast<int>(kind) < static_cast<int>(Kind::kEndPhysical));
  static const Map& empty = *new Map;
  return children_ ? (*children_)[static_cast<int>(kind)] : empty;
}

IndexNode::Map& IndexNode::MapForKind(Kind kind) {
  FX_DCHECK(static_cast<int>(kind) >= 0 &&
            static_cast<int>(kind) < static_cast<int>(Kind::kEndPhysical));
  return child_maps()[static_cast<int>(kind)];
}

IndexNode::ChildMaps& IndexNode::child_maps() {
  if (!children_)
    children_ = std::make_unique<ChildMaps>();
  return *children_;
}

void IndexNode::MergeFrom(IndexNode& from) {
  if (kind_ == Kind::kType) {
    for (const auto& ref : from.dies_)
      AddDie(ref);
  } else if (!from.dies_.empty()) {
    size_t middle = dies_.size();
    dies_.insert(dies_.end(), from.dies_.begin(), from.dies_.end());
    if (middle && from.dies_.front() < dies_[middle - 1])
      std::ranges::inplace_merge(dies_, dies_.begin() + middle);
  }

  if (!from.children_)
    return;
  if (!children_) {
    children_.swap(from.children_);
    return;
  }

  for (size_t k = 0; k < children_->size(); ++k)
    from.MergeInto(static_cast<Kind>(k), (*children_)[k]);
}

std::string IndexNode::AsString(int indent_level) const {
  std::ostringstream out;
  Dump(out, nullptr, indent_level);
  return out.str();
}

void IndexNode::Dump(std::ostream& out, const SymbolFactory* factory_for_loc,
                     int indent_level) const {
  DumpMap(namespaces(), indent_level + 1, "Namespaces:", factory_for_loc, out);
  DumpMap(types(), indent_level + 1, "Types:", factory_for_loc, out);
  DumpMap(functions(), indent_level + 1, "Functions:", factory_for_loc, out);
  DumpMap(vars(), indent_level + 1, "Variables:", factory_for_loc, out);
}

void IndexNode::Dump(const std::string& name, std::ostream& out,
                     const SymbolFactory* factory_for_loc, int indent_level) const {
  out << std::string(indent_level * 2, ' ');
  if (name.empty())
    out << "<<empty index string>>";
  else
    out << name;

  if (factory_for_loc) {
    // Dump location information too.
    const char* separator = ": ";
    for (const SymbolRef& die_ref : dies_) {
      out << separator;
      separator = ", ";

      LazySymbol lazy = factory_for_loc->MakeLazy(die_ref.die_ref());
      const Symbol* symbol = lazy.Get();
      if (const Function* function = symbol->As<Function>()) {
        out << function->code_ranges().ToString();
      } else {
        // Everything else just gets the DIE offset so we can identify it. This can be customized
        // in the future if needed.
        out << std::hex << "0x" << die_ref.die_ref().offset();
        if (die_ref.die_ref().section() == DwarfDieRef::Section::kType) {
          out << " (.debug_types)";
        }
      }
    }
  }

  out << std::endl;
  Dump(out, factory_for_loc, indent_level);
}

void IndexNode::MergeInto(Kind kind, Map& dest_map) {
  FX_DCHECK(static_cast<size_t>(kind) < static_cast<size_t>(Kind::kEndPhysical));
  if (!children_)
    return;
  Map& from_map = (*children_)[static_cast<size_t>(kind)];
  if (from_map.empty())
    return;

  if (dest_map.empty()) {
    dest_map.swap(from_map);
    return;
  }

  // Source keys arrive in order. The successor of the previous insertion is a useful hint
  // when the two maps have consecutive keys. On a duplicate, insert leaves the node in child.
  auto hint = dest_map.lower_bound(from_map.begin()->first);
  while (!from_map.empty()) {
    auto child = from_map.extract(from_map.begin());
    auto dest = dest_map.insert(hint, std::move(child));
    if (child)
      dest->second.MergeFrom(child.mapped());
    hint = std::next(dest);
  }
}

}  // namespace zxdb
