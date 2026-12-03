// Copyright 2024 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/module_indexer.h"

#include <filesystem>

#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/index.h"

namespace zxdb {

namespace {

// Follow LLDB's local GetDwpSymbolFile search order. The program and separate symbol
// file can be in different directories.
std::filesystem::path FindPackage(const DwarfBinary& binary) {
  std::filesystem::path symbols = binary.GetName();
  std::filesystem::path program = binary.GetProgramName();
  std::filesystem::path candidate = program.string() + ".dwp";
  std::error_code ec;
  if (std::filesystem::is_regular_file(candidate, ec))
    return candidate;
  if (program.lexically_normal() != symbols.lexically_normal())
    candidate = symbols.string() + ".dwp";
  else if (program.has_extension())
    candidate = program.replace_extension(".dwp");
  else
    return {};
  return std::filesystem::is_regular_file(candidate, ec) ? candidate : std::filesystem::path();
}

void CollectPackageUnits(ModuleIndexerResult& result, DwarfBinary& main,
                         fxl::WeakPtr<ModuleSymbols> module, std::vector<Index::WorkItem>& items) {
  auto path = FindPackage(main);
  if (path.empty())
    return;
  auto package = main.LoadCompanion(path.string(), std::move(module));
  if (!package)
    return;

  // A package CU needs a unique skeleton to supply its address table. Let ambiguous or
  // missing matches use the individual DWO, which can be linked to each skeleton separately.
  const auto& skeletons = result.index->dwo_refs();
  std::map<uint64_t, size_t> id_counts;
  for (const auto& ref : skeletons) {
    if (ref.dwo_id)
      ++id_counts[*ref.dwo_id];
  }
  auto units = package->ReadSplitUnits();
  auto add_unit = [&](const DwarfUnit& unit) {
    items.push_back({package->GetUnitSize(unit.GetUnitIndex()).value(),
                     [unit](const Index::IndexUnit& index, size_t) { index(unit, 0); }});
  };
  for (const auto& ref : skeletons) {
    if (!ref.dwo_id || id_counts[*ref.dwo_id] != 1)
      continue;
    if (auto match = units.FindCompileUnit(ref.dwo_id)) {
      auto unit = *package->GetUnitAtIndex(match.value());
      add_unit(unit);
      result.details_units.emplace(ref.unit_index, unit);
    }
  }

  if (size_t missing = skeletons.size() - result.details_units.size()) {
    package->ReportProblem("No unique package CU for " + std::to_string(missing) +
                           (missing == 1 ? " skeleton." : " skeletons.") +
                           " Trying individual DWO files.");
  }
  if (result.details_units.empty())
    return;

  for (UnitIndex index : units.type_units)
    add_unit(*package->GetUnitAtIndex(index));
  result.dwos.push_back(std::move(package));
}

// One worker owns this file until the caller installs its links and takes the binary.
struct IndividualDwo {
  const SkeletonUnit& skeleton;
  std::unique_ptr<DwarfBinary> binary;
  std::optional<DwarfUnit> compile_unit;
  std::vector<UnitIndex> type_units;

  void LoadAndIndex(DwarfBinary& main, fxl::WeakPtr<ModuleSymbols> module, const std::string& path,
                    int32_t file_index, const Index::IndexUnit& index) {
    auto dwo = main.LoadCompanion(path, module);
    if (!dwo)
      return;
    auto units = dwo->ReadSplitUnits();
    auto match = units.FindCompileUnit(skeleton.dwo_id);
    if (!match) {
      dwo->ReportProblem(match.err().msg());
      return;
    }

    compile_unit = dwo->GetUnitAtIndex(match.value());
    index(*compile_unit, file_index);
    type_units = std::move(units.type_units);
    for (UnitIndex type : type_units)
      index(*dwo->GetUnitAtIndex(type), file_index);
    binary = std::move(dwo);
  }
};

void IndexSplitUnits(WorkerPool& pool, ModuleIndexerResult& result, DwarfBinary& main,
                     fxl::WeakPtr<ModuleSymbols> module, const std::string& build_dir,
                     IndexOptions options) {
  std::vector<Index::WorkItem> items;
  CollectPackageUnits(result, main, module, items);
  auto* package = result.dwos.empty() ? nullptr : result.dwos.front().get();

  // The package owns slot zero when used. Reserve the other slots in skeleton order,
  // including slots for files that fail to load.
  std::vector<IndividualDwo> individual;
  const auto& refs = result.index->dwo_refs();
  individual.reserve(refs.size() - result.details_units.size());
  for (const auto& ref : refs) {
    if (result.details_units.contains(ref.unit_index))
      continue;
    int32_t file_index = result.dwos.size() + individual.size();
    auto& dwo = individual.emplace_back(ref);
    auto path = std::filesystem::path(build_dir) / ref.comp_dir / ref.dwo_name;
    std::error_code ec;
    auto bytes = std::filesystem::file_size(path, ec);
    if (ec) {
      if (ec == std::errc::no_such_file_or_directory || ec == std::errc::not_a_directory) {
        main.ReportProblem(DwarfBinary::FormatLoadError(path.string(), ec.message()));
        continue;
      }
      // Let the loader diagnose other errors. An unknown size can't justify running inline.
      options.min_parallel_bytes = 0;
      bytes = 0;
    }
    items.push_back(
        {bytes, [&, file_index, path = path.string()](const Index::IndexUnit& index, size_t) {
           dwo.LoadAndIndex(main, module, path, file_index, index);
         }});
  }

  {
    [[maybe_unused]] auto phase =
        package ? package->BeginIndexing() : decltype(main.BeginIndexing()){};
    result.index->RunPass(pool, items, options);
  }

  // A signature lookup can reload the full table of a TU that another unit already evicted.
  if (package)
    package->ClearDwarfCaches();
  for (const auto& dwo : individual) {
    if (dwo.binary)
      dwo.binary->ClearDwarfCaches();
  }

  for (auto& dwo : individual) {
    if (dwo.binary) {
      result.details_units.emplace(dwo.skeleton.unit_index, *dwo.compile_unit);
      for (UnitIndex type : dwo.type_units)
        dwo.binary->SetSkeletonUnit(type, {&main, dwo.skeleton.unit_index});
    }
    result.dwos.push_back(std::move(dwo.binary));
  }
  // Each details unit has exactly one skeleton. Package type units can be shared.
  for (const auto& [skeleton, unit] : result.details_units)
    unit.GetBinary()->SetSkeletonUnit(unit.GetUnitIndex(), {&main, skeleton});
}

}  // namespace

ModuleIndexerResult IndexModule(WorkerPool& pool, fxl::WeakPtr<ModuleSymbols> module,
                                DwarfBinary& binary, const std::string& build_dir,
                                FunctionNameParser parser, IndexOptions options) {
  ModuleIndexerResult result{.index = std::make_unique<Index>(parser)};
  {
    [[maybe_unused]] auto phase = binary.BeginIndexing();
    result.index->CreateIndex(pool, binary, IndexNode::SymbolRef::kMainBinary, options);
    if (!result.index->dwo_refs().empty())
      IndexSplitUnits(pool, result, binary, module, build_dir, options);
  }
  result.index->Finalize();
  binary.ClearDwarfCaches();
  return result;
}

}  // namespace zxdb
