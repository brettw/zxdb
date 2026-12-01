// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_UNIT_CONTEXT_CACHE_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_UNIT_CONTEXT_CACHE_H_

#include <array>
#include <atomic>
#include <map>
#include <memory>
#include <mutex>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "src/developer/debug/zxdb/symbols/dwarf/dwarf_sections.h"
#include "src/developer/debug/zxdb/symbols/dwarf/unit_context.h"
#include "src/developer/debug/zxdb/symbols/unit_context_source.h"

namespace zxdb {

class DwarfBinary;

// Any thread can look up a context. Only the owner resets slots, while there are no readers.
class UnitContextCache {
 private:
  friend class DwarfBinary;
  friend class UnitContextCacheTest;
  const UnitContextResult& Create(const DwarfBinary& binary, UnitIndex index);
  UnitContextResult ParseNormal(const DwarfSections& sections, const UnitHeader& header,
                                UnitSection kind);
  UnitContextResult ParseSplit(const DwarfBinary& binary, UnitIndex index, const UnitHeader& header,
                               UnitSection kind);
  std::optional<UnitIndex> FindSkeleton(const DwarfBinary& binary, uint64_t dwo_id);
  void Clear();

  struct AbbrevSection {
    std::span<const uint8_t> bytes;
    uint64_t offset;
  };

  std::shared_ptr<const AbbrevTable> GetDieAbbrevs(bool is_dwo, AbbrevSection section);
  std::shared_ptr<const ErrOr<AbbrevTable>> GetAbbrevs(bool is_dwo,
                                                       std::span<const uint8_t> section,
                                                       uint64_t offset);

  // Each slot owns its published result, including parse errors.
  struct Slot {
    std::atomic<const UnitContextResult*> result{nullptr};
    void Reset() { delete result.exchange(nullptr, std::memory_order_relaxed); }
    ~Slot() { Reset(); }
  };
  std::array<std::vector<Slot>, 2> slots_;

  // A split context can request a normal context in this or another binary. A normal context
  // never requests another context, so creation locks nest only from split to normal.
  std::array<std::mutex, 2> creation_mutex_;

  // Built under the split creation mutex. An empty value marks an ID shared by multiple skeletons.
  std::optional<std::unordered_map<uint64_t, std::optional<UnitIndex>>> skeletons_;

  // Section kind, table offset, and section or package contribution end. Raw DIE table builds
  // share these abbreviations with unit context parsing.
  using AbbrevKey = std::tuple<bool, uint64_t, size_t>;
  std::mutex abbrev_mutex_;
  std::map<AbbrevKey, std::shared_ptr<const ErrOr<AbbrevTable>>> abbrevs_;
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_UNIT_CONTEXT_CACHE_H_
