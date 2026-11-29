// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_DWARF_DEBUG_NAMES_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_DWARF_DEBUG_NAMES_H_

#include <compare>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "src/developer/debug/zxdb/symbols/dwarf_tag.h"

namespace zxdb {

class DebugNamesReader;

// Identifies a DIE in the DWARF v5 .debug_names accelerator table.
struct DebugNamesEntry {
  DwarfTag tag;
  uint64_t die_unit_offset;
  // The CU or local TU header offset. For a foreign TU this identifies the optional skeleton.
  std::optional<uint64_t> unit_offset;
  std::optional<uint64_t> foreign_tu_signature;

  auto operator<=>(const DebugNamesEntry& other) const = default;
};

// Looks up all entries in the DWARF v5 accelerator table matching name.
std::vector<DebugNamesEntry> FindDebugNamesEntries(const DebugNamesReader& debug_names,
                                                   std::string_view name);

// Looks up all entries whose name starts with prefix in the DWARF v5 accelerator table.
//
// Iterates the name table entries across all name indexes in the section.
std::vector<DebugNamesEntry> FindDebugNamesPrefixEntries(const DebugNamesReader& debug_names,
                                                         std::string_view prefix);

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_DWARF_DEBUG_NAMES_H_
