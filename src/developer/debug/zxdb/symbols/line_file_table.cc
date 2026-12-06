// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/line_file_table.h"

#include <algorithm>

#include "src/developer/debug/zxdb/common/file_util.h"

namespace zxdb {

std::optional<std::string> ResolveLineFileName(LineFileEntries files, uint64_t file_index) {
  const LineFileEntry* entry = files.GetFileEntry(file_index);
  if (!entry || !entry->name)
    return std::nullopt;
  std::string_view name = *entry->name;

  // Debug info can come from any OS, so a name that is absolute in either path style doesn't use
  // its directory.
  if (IsPathAbsoluteInAnyStyle(name))
    return NormalizePath(name);

  // Relative names don't include the compilation directory, so the directory can be empty.
  std::string_view dir = files.GetFileDirectory(*entry).value_or(std::string_view());
  return NormalizePath(AppendPathName(dir, name));
}

// static
LineFileTable LineFileTable::FromEntries(LineFileEntries files) {
  size_t count = files.size();
  LineFileTable result;
  result.names_.resize(count);
  for (size_t i = 0; i < count; i++) {
    if (std::optional<std::string> name = ResolveLineFileName(files, i))
      result.names_[i] = std::move(*name);
    if (const auto* entry = files.GetFileEntry(i); entry && entry->md5) {
      if (result.checksums_.empty())
        result.checksums_.resize(count);
      std::copy_n(entry->md5, result.checksums_[i].size(), result.checksums_[i].begin());
    }
  }
  return result;
}

std::optional<SourceChecksum> LineFileTable::GetChecksum(uint64_t file_index) const {
  // Producers use an all-zero digest for files whose checksum is unknown.
  if (file_index < checksums_.size() && checksums_[file_index] != SourceChecksum{})
    return checksums_[file_index];
  return std::nullopt;
}

}  // namespace zxdb
