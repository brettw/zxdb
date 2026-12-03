// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_INDEX_NODE_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_INDEX_NODE_H_

#include <array>
#include <iosfwd>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include "src/developer/debug/zxdb/symbols/dwarf_die_ref.h"

namespace zxdb {

class SymbolFactory;

class IndexNode {
 public:
  using Map = std::map<std::string, IndexNode, std::less<>>;

  // The type of an index node. There are several "physical" kinds which are associated with
  // children of each node. These physical ones count up from 0 so one can iterate over them
  // from to up until < kEndPhysical to iterate the child categories.
  enum class Kind : int {
    kNamespace = 0,
    kType,
    kFunction,
    kVar,
    kEndPhysical,  // Marker for the end of the kinds that have children for every node.

    kNone = kEndPhysical,
    kRoot,               // Root index node (meaning nothing semantically).
    kTemplateParameter,  // Either a template_type or template_value parameter. These are never
                         // actually indexed, and will never have children nodes.
  };

  using ChildMaps = std::array<Map, static_cast<size_t>(Kind::kEndPhysical)>;

  // Identifies a DIE by its binary and DwarfDieRef (section and byte offset). The index can
  // release parsed DIE tables and use ModuleSymbols::IndexSymbolRefToSymbol() to look up a symbol
  // later.
  //
  // TODO(bug 53091) in the future we may want to add ELF symbol support to this class.
  class SymbolRef {
   public:
    enum Kind {
      kNull,              // Empty.
      kDwarf,             // Normal DWARF symbol.
      kDwarfDeclaration,  // A DWARF declaration.
    };

    // Special valid of dwo_index_ to indicate it's not in a separate DWO.
    static constexpr int32_t kMainBinary = -1;

    SymbolRef() = default;
    SymbolRef(Kind kind, int32_t dwo_index, DwarfDieRef die_ref)
        : kind_(kind), dwo_index_(dwo_index), die_ref_(die_ref) {}

    auto operator<=>(const SymbolRef& other) const {
      return std::tie(dwo_index_, die_ref_, kind_) <=>
             std::tie(other.dwo_index_, other.die_ref_, other.kind_);
    }
    bool operator==(const SymbolRef&) const = default;

    Kind kind() const { return kind_; }
    bool is_declaration() const { return kind_ == kDwarfDeclaration; }

    // The DWO index is the index into the child DWO files (when using debug fission) of this
    // binary. Set to -1 to indicate the symbol is in the main binary instead. When nonnegative,
    // this is an index into the ModuleSymbolsImpl::dwos_ array.
    int32_t dwo_index() const { return dwo_index_; }
    bool is_main_binary() const { return dwo_index_ == kMainBinary; }

    DwarfDieRef die_ref() const { return die_ref_; }

   private:
    Kind kind_ = kNull;
    int32_t dwo_index_ = kMainBinary;
    DwarfDieRef die_ref_;
  };

  explicit IndexNode(Kind kind = Kind::kRoot) : kind_(kind) {}
  ~IndexNode() = default;

  Kind kind() const { return kind_; }

  // The SymbolRef can be omitted when indexing namespaces as the DIEs are not stored for that case.
  IndexNode* AddChild(Kind kind, std::string_view name);
  IndexNode* AddChild(Kind kind, std::string_view name, const SymbolRef& ref);
  void AddDie(const SymbolRef& ref);

  const Map& namespaces() const { return MapForKind(Kind::kNamespace); }
  Map& namespaces() { return MapForKind(Kind::kNamespace); }

  const Map& types() const { return MapForKind(Kind::kType); }
  Map& types() { return MapForKind(Kind::kType); }

  const Map& functions() const { return MapForKind(Kind::kFunction); }
  Map& functions() { return MapForKind(Kind::kFunction); }

  const Map& vars() const { return MapForKind(Kind::kVar); }
  Map& vars() { return MapForKind(Kind::kVar); }

  // Returns the map for the given child kind. This will assert for >= kEndPhysical ("kNone" and
  // "kRoot") which aren't child kinds.
  const Map& MapForKind(Kind kind) const;
  Map& MapForKind(Kind kind);

  // Allocates the maps together. After this call each map can have an independent writer.
  ChildMaps& child_maps();

  // Moves the children of one kind into dest. Distinct kinds can merge concurrently.
  void MergeInto(Kind kind, Map& dest);
  void MergeFrom(IndexNode& from);

  // AsString is useful only in small unit tests since even a small module can have many megabytes
  // of dump.
  std::string AsString(int indent_level = 0) const;

  // Dump DIEs for debugging. A node does not contain its own name (this is stored in the parent's
  // map). If printing some node other than the root, specify the name.
  //
  // If non-null, |factory_for_loc| will be used to add extra location information to certain types
  // of entries. Currently this prints out the relative code ranges for functions, and the DIE
  // offset of the indexed item for everything else.
  void Dump(std::ostream& out, const SymbolFactory* factory_for_loc = nullptr,
            int indent_level = 0) const;
  void Dump(const std::string& name, std::ostream& out,
            const SymbolFactory* factory_for_loc = nullptr, int indent_level = 0) const;

  const std::vector<SymbolRef>& dies() const { return dies_; }

 private:
  Kind kind_;

  // Most nodes are leaves. Allocate the four maps together on the first insertion so a
  // reference to one map stays valid when another kind gets children.
  std::unique_ptr<ChildMaps> children_;

  // Contains the references to the definitions (if possible) or the declarations (if not) of the
  // type, function, or variable, in SymbolRef order. This will not have any entries for namespaces.
  //
  // TODO(brettw) consider an optimization because in most cases there will be exactly one DIE.
  std::vector<SymbolRef> dies_;
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_INDEX_NODE_H_
