// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/unit_context_cache.h"

#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"

namespace zxdb {

namespace {

UnitContextResult ShareContext(ErrOr<UnitContext> context) {
  if (!context)
    return context.err();
  return std::make_shared<const UnitContext>(context.take_value());
}

const UnitContext* GetSkeletonContext(UnitContextSource skeleton) {
  if (!skeleton.binary || skeleton.index.is_dwo)
    return nullptr;
  const auto& context = skeleton.binary->GetUnitContext(skeleton.index);
  return context ? context.value().get() : nullptr;
}

}  // namespace

void UnitContextCache::Clear() {
  for (auto& units : slots_)
    for (auto& slot : units)
      slot.Reset();
  skeletons_.reset();
  std::lock_guard lock(abbrev_mutex_);
  abbrevs_.clear();
}

std::shared_ptr<const AbbrevTable> UnitContextCache::GetDieAbbrevs(bool is_dwo,
                                                                   AbbrevSection section) {
  auto abbrevs = GetAbbrevs(is_dwo, section);
  if (!*abbrevs)
    return {};
  const auto* table = &abbrevs->value();
  return std::shared_ptr<const AbbrevTable>(std::move(abbrevs), table);
}

std::shared_ptr<const ErrOr<AbbrevTable>> UnitContextCache::GetAbbrevs(bool is_dwo,
                                                                       AbbrevSection section) {
  auto key = section.key(is_dwo);
  std::lock_guard lock(abbrev_mutex_);
  auto found = abbrevs_.find(key);
  if (found != abbrevs_.end())
    return found->second;
  return abbrevs_
      .emplace(key, std::make_shared<const ErrOr<AbbrevTable>>(
                        AbbrevTable::Parse(section.bytes, section.offset)))
      .first->second;
}

void UnitContextCache::ClearAbbrevs(bool is_dwo, AbbrevSection section) {
  std::lock_guard lock(abbrev_mutex_);
  abbrevs_.erase(section.key(is_dwo));
}

const UnitContextResult& UnitContextCache::Create(const DwarfBinary& binary, UnitIndex index) {
  std::lock_guard lock(creation_mutex_[index.is_dwo]);
  auto& slot = slots_[index.is_dwo][index.index];
  if (const auto* result = slot.result.load(std::memory_order_relaxed))
    return *result;

  const auto unit = binary.GetUnitHeader(index).value();
  const auto* result = new UnitContextResult(
      index.is_dwo ? ParseSplit(binary, index, unit.header, unit.section)
                   : ParseNormal(binary.GetSections(), unit.header, unit.section));
  slot.result.store(result, std::memory_order_release);
  return *result;
}

UnitContextResult UnitContextCache::ParseNormal(const DwarfSections& sections,
                                                const UnitHeader& header, UnitSection kind) {
  auto abbrevs = GetAbbrevs(false, {sections.abbrev, header.abbrev_offset});
  return ShareContext(UnitContext::Parse(sections, header, kind, {}, abbrevs.get()));
}

UnitContextResult UnitContextCache::ParseSplit(const DwarfBinary& binary, UnitIndex index,
                                               const UnitHeader& header, UnitSection kind) {
  const auto& sections = binary.GetSections();
  AbbrevSection abbrev{sections.abbrev_dwo, header.abbrev_offset};
  UnitContext::Options options{.is_dwo = true};
  if (!binary.package_units_.empty()) {
    const auto& package = binary.package_units_[index.index];
    if (!package)
      return package.err();
    if (package.value()) {
      abbrev = package.value()->abbrev;
      options.package = package.value()->contributions;
    }
  }
  auto abbrevs = GetAbbrevs(true, abbrev);
  auto parse = [&](const UnitContext* provider) {
    options.skeleton = provider;
    return UnitContext::Parse(sections, header, kind, options, abbrevs.get());
  };

  const auto skeleton = binary.GetSkeletonUnit(index);
  if (skeleton.binary || binary.info_units_.size() == 0 || header.is_type_unit()) {
    return ShareContext(parse(GetSkeletonContext(skeleton)));
  }

  auto id = header.dwo_id;
  std::optional<ErrOr<UnitContext>> unlinked;
  if (header.version < 5) {
    unlinked.emplace(parse(nullptr));
    id = *unlinked ? unlinked->value().dwo_id() : std::nullopt;
  }
  auto match = id ? FindSkeleton(binary, *id) : std::nullopt;
  auto address = match ? GetSkeletonContext({&binary, *match}) : nullptr;
  if (!address && unlinked)
    return ShareContext(std::move(*unlinked));
  return ShareContext(parse(address));
}

std::optional<UnitIndex> UnitContextCache::FindSkeleton(const DwarfBinary& binary,
                                                        uint64_t dwo_id) {
  if (!skeletons_) {
    auto& map = skeletons_.emplace();
    for (uint32_t i = 0; i < binary.info_units_.size(); ++i) {
      const auto& header = binary.info_units_[i];
      std::optional<uint64_t> id;
      if (header.unit_type == kUnitTypeSkeleton) {
        id = header.dwo_id;
      } else if (header.version < 5 && header.unit_type == kUnitTypeCompile) {
        const auto& context = binary.GetUnitContext(UnitIndex(false, i));
        if (context)
          id = context.value()->dwo_id();
      }
      if (!id)
        continue;
      auto [entry, inserted] = map.try_emplace(*id, UnitIndex(false, i));
      if (!inserted)
        entry->second.reset();
    }
  }

  // Like LLDB, link only a unique matching DWO ID. LLVM 19 can use the only main
  // info unit even when its ID differs.
  auto found = skeletons_->find(dwo_id);
  return found == skeletons_->end() ? std::nullopt : found->second;
}

}  // namespace zxdb
