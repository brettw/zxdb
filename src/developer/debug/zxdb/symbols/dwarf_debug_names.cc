// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/dwarf_debug_names.h"

#include <set>

#include "src/developer/debug/zxdb/symbols/dwarf/debug_names_reader.h"

namespace zxdb {

namespace {

// Skipping function-local variables avoids extracting compilation units during module-wide
// variable lookups. If the parent can't be read, keep the entry for normal DIE resolution.
bool IsLocalVariableEntry(const DebugNamesReader& names, const DebugNamesReader::Entry& entry) {
  if (entry.tag != DwarfTag::kVariable || !entry.parent_offset)
    return false;

  auto parent = names.ReadParent(entry);
  if (parent.has_error() || !parent.value())
    return false;

  DwarfTag tag = parent.value()->tag;
  return tag == DwarfTag::kSubprogram || tag == DwarfTag::kInlinedSubroutine ||
         tag == DwarfTag::kLexicalBlock;
}

}  // namespace

std::vector<DebugNamesEntry> FindDebugNamesEntries(const DebugNamesReader& debug_names,
                                                   std::string_view name) {
  std::vector<DebugNamesEntry> results;
  std::set<DebugNamesEntry> seen;
  debug_names.LookupName(name, [&](std::string_view, const DebugNamesReader::Entry& entry) {
    if (!entry.die_unit_offset || IsLocalVariableEntry(debug_names, entry))
      return;
    auto unit = entry.cu_offset ? entry.cu_offset : entry.local_tu_offset;
    if (!unit && !entry.foreign_tu_signature)
      return;
    DebugNamesEntry match{
        .tag = entry.tag,
        .die_unit_offset = *entry.die_unit_offset,
        .unit_offset = entry.foreign_tu_signature ? entry.related_cu_offset : unit,
        .foreign_tu_signature = entry.foreign_tu_signature};
    if (seen.insert(match).second)
      results.push_back(match);
  });
  return results;
}

std::vector<DebugNamesEntry> FindDebugNamesPrefixEntries(const DebugNamesReader& debug_names,
                                                         std::string_view prefix) {
  std::vector<DebugNamesEntry> results;
  std::set<DebugNamesEntry> seen;
  std::set<std::string_view> seen_names;
  debug_names.VisitNamesWithPrefix(prefix, [&](std::string_view name) {
    // A spelling can occur in more than one index. Look it up once across all indexes.
    if (!seen_names.insert(name).second)
      return;
    for (const auto& entry : FindDebugNamesEntries(debug_names, name)) {
      if (seen.insert(entry).second)
        results.push_back(entry);
    }
  });
  return results;
}

}  // namespace zxdb
