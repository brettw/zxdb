// Copyright 2018 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/index_node.h"

#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/symbols/mock_symbol_factory.h"

namespace zxdb {

using SymbolRef = IndexNode::SymbolRef;
using Kind = IndexNode::Kind;

// Tests that insertion and lookup respect a string view's length, including an empty view into
// nonempty storage. Equivalent views and null-terminated names must reuse the same index node.
TEST(IndexNode, BoundedNames) {
  IndexNode root(Kind::kRoot);
  const std::string storage = "namespace_suffix";
  const std::string_view name(storage.data(), 9);
  auto* first = root.AddChild(Kind::kNamespace, name);
  EXPECT_EQ(first, root.AddChild(Kind::kNamespace, "namespace"));
  EXPECT_EQ(1u, root.namespaces().size());
  EXPECT_NE(first, root.AddChild(Kind::kNamespace, storage));

  const std::string_view empty(storage.data(), 0);
  auto* anonymous = root.AddChild(Kind::kNamespace, empty);
  EXPECT_EQ(anonymous, root.AddChild(Kind::kNamespace, ""));
  EXPECT_EQ(3u, root.namespaces().size());
}

TEST(IndexNode, TypeReferences) {
  auto decl = SymbolRef(SymbolRef::kDwarfDeclaration, 0, DwarfDieRef::Main(2));
  auto def = SymbolRef(SymbolRef::kDwarf, 0, DwarfDieRef::Main(9));
  auto split_def = SymbolRef(SymbolRef::kDwarf, 1, DwarfDieRef::Type(0));
  IndexNode node(Kind::kType), other(Kind::kType);
  for (auto ref : {split_def, decl, def, def})
    node.AddDie(ref);
  other.AddDie(split_def);
  node.MergeFrom(other);
  EXPECT_EQ((std::vector{decl, def, split_def}), node.dies());
}

TEST(IndexNode, DeDupeNamespace) {
  IndexNode root(Kind::kRoot);

  const char kName[] = "ns";

  // Add a namespace, it should be appended but no DIE stored (we don't bother storing DIEs for
  // namespaces).
  const uint32_t kNSOffset = 60;
  root.AddChild(Kind::kNamespace, kName,
                SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                          DwarfDieRef::Main(kNSOffset)));
  ASSERT_EQ(1u, root.namespaces().size());
  EXPECT_TRUE(root.namespaces().begin()->second.dies().empty());

  // A duplicate namespace.
  root.AddChild(Kind::kNamespace, kName,
                SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                          DwarfDieRef::Main(kNSOffset)));
  ASSERT_EQ(1u, root.namespaces().size());
  EXPECT_TRUE(root.namespaces().begin()->second.dies().empty());
}

TEST(IndexNode, MergeFrom) {
  IndexNode dest(Kind::kRoot);

  // Dest setup
  // ----------

  // Add a namespace.
  IndexNode* dest_ns =
      dest.AddChild(Kind::kNamespace, "ns",
                    SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                              DwarfDieRef::Main(0x100)));

  // Type inside the namespace
  IndexNode* dest_ns_type =
      dest_ns->AddChild(Kind::kType, "MyClass",
                        SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                                  DwarfDieRef::Main(0x200)));

  // Function inside the type.
  dest_ns_type->AddChild(Kind::kFunction, "Func",
                         SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                                   DwarfDieRef::Main(0x300)));

  // Source setup
  // ------------

  // This will get merged into the dest.
  IndexNode src(Kind::kRoot);

  // Duplicate namespace as in dest.
  IndexNode* src_ns =
      src.AddChild(Kind::kNamespace, "ns",
                   SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                             DwarfDieRef::Main(0x1100)));

  // Duplicate type as in dest.
  IndexNode* src_ns_type =
      src_ns->AddChild(Kind::kType, "MyClass",
                       SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                                 DwarfDieRef::Main(0x1200)));

  // A new and a duplicate function in the type.
  src_ns_type->AddChild(Kind::kFunction, "Func",
                        SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                                  DwarfDieRef::Main(0x1300)));
  src_ns_type->AddChild(Kind::kFunction, "Func2",
                        SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                                  DwarfDieRef::Main(0x1400)));

  // New type and variable the toplevel.
  src.AddChild(Kind::kType, "NewType",
               SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                         DwarfDieRef::Main(0x1500)));
  src.AddChild(Kind::kVar, "Var",
               SymbolRef(IndexNode::SymbolRef::kDwarf, IndexNode::SymbolRef::kMainBinary,
                         DwarfDieRef::Main(0x1600)));

  // Merging
  // -------

  dest.MergeFrom(src);

  MockSymbolFactory mock_factory;
  std::ostringstream out;
  dest.Dump(out, mock_factory.factory(), 0);

  const char kExpected[] = R"(  Namespaces:
    ns
      Types:
        MyClass: 0x200, 0x1200
          Functions:
            Func: 0x300, 0x1300
            Func2: 0x1400
  Types:
    NewType: 0x1500
  Variables:
    Var: 0x1600
)";
  EXPECT_EQ(kExpected, out.str());
}

}  // namespace zxdb
