// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/line_table_cache.h"

#include "src/developer/debug/zxdb/symbols/line_program.h"

namespace zxdb {

std::shared_ptr<const LineFileTable> LineTableCache::GetFileTable(
    const LineProgramSource& source, std::optional<uint64_t> file_index) {
  auto [iter, inserted] = entries_.try_emplace(Key(source.section.data(), source.offset));
  Entry& entry = iter->second;
  bool needs_more =
      !entry.exhausted && entry.files && (!file_index || *file_index >= entry.files->size());
  if (!inserted && !needs_more)
    return entry.files;

  ErrOr<LineProgram> program = source.Parse();
  if (program.has_error()) {
    entry.exhausted = true;  // Don't try again.
    return entry.files;
  }

  if (inserted && file_index) {
    entry.files =
        std::make_shared<LineFileTable>(LineFileTable::FromEntries(program.value().header_files()));
  }
  if (!file_index || *file_index >= entry.files->size()) {
    auto scan = program.value().ScanFiles(0);
    Complete(program.value().files(scan.defined_files), entry);
  }
  return entry.files;
}

LineTable LineTableCache::DecodeLineTable(const LineProgramSource& source,
                                          uint64_t first_code_address) {
  Entry& entry = entries_[Key(source.section.data(), source.offset)];
  ErrOr<LineProgram> program = source.Parse();
  if (program.has_error()) {
    entry.exhausted = true;
    return LineTable();
  }

  auto decoded = program.value().DecodeRows();
  Complete(program.value().files(decoded.defined_files), entry);
  return LineTable(entry.files, std::move(decoded.rows), first_code_address);
}

void LineTableCache::Complete(LineFileEntries files, Entry& entry) {
  // The file table changes only if the program added files with DW_LNE_define_file. Otherwise keep
  // the table that is already resolved.
  if (!entry.files || entry.files->size() != files.size())
    entry.files = std::make_shared<LineFileTable>(LineFileTable::FromEntries(files));
  entry.exhausted = true;
}

}  // namespace zxdb
