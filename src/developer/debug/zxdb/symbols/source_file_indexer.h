// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SOURCE_FILE_INDEXER_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SOURCE_FILE_INDEXER_H_

#include <stdint.h>

#include <array>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "src/developer/debug/zxdb/symbols/line_program.h"
#include "src/developer/debug/zxdb/symbols/unit_index.h"

namespace zxdb {

class DwarfBinary;

// Resolves file table entries to normalized file names and caches the result.
//
// In DWARF 5, the linker merges the strings of all line tables, so the same directory and file
// name strings have the same address in every unit. The cache key is the pair of string addresses,
// so each unique path is computed once. For other string forms the cache misses but the result is
// still correct.
class LineFilePathResolver {
 public:
  // Returns null if the entry has no name or an empty name. The pointer is valid for the lifetime
  // of this object.
  const std::string* Resolve(LineFileEntries files, uint64_t file_index);

  // For testing.
  size_t cache_size() const { return by_key_.size(); }

 private:
  struct KeyHash {
    size_t operator()(const std::pair<const char*, const char*>& key) const {
      return std::hash<const void*>()(key.first) * 31 + std::hash<const void*>()(key.second);
    }
  };

  // The nodes of an unordered_map don't move, so the returned pointers stay valid.
  std::unordered_map<std::pair<const char*, const char*>, std::string, KeyHash> by_key_;
};

// Each unit worker scans into its unit's slot. After the workers join, merge the slots in unit
// order while their resolvers still own the file names.
class SourceFileIndexer {
 public:
  using FileIndex = std::map<std::string, std::vector<UnitIndex>>;

  explicit SourceFileIndexer(const DwarfBinary& binary);
  void ScanUnit(UnitIndex unit, LineFilePathResolver& resolver);
  void MergeInto(FileIndex* files) const;

 private:
  const DwarfBinary& binary_;
  using UnitFiles = std::vector<const std::string*>;
  std::array<std::vector<UnitFiles>, 2> results_;  // Normal units, then split units.
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SOURCE_FILE_INDEXER_H_
