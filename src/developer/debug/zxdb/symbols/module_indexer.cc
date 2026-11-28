// Copyright 2024 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/module_indexer.h"

#include <algorithm>
#include <filesystem>
#include <mutex>

#include "src/developer/debug/zxdb/common/worker_pool.h"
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

std::unique_ptr<DwarfBinary> LoadCompanion(const std::filesystem::path& path,
                                           fxl::WeakPtr<ModuleSymbols> module) {
  auto binary = std::make_unique<DwarfBinary>(path.string(), "", "");
  if (auto err = binary->Load(std::move(module), DwarfSymbolFactory::kDWO); err.has_error()) {
    fprintf(stderr, "Can't load DWO binary %s: %s\n", path.c_str(), err.msg().c_str());
    return {};
  }
  return binary;
}

void IndexPackage(ModuleIndexerResult& result, DwarfBinary& main,
                  fxl::WeakPtr<ModuleSymbols> module) {
  auto path = FindPackage(main);
  if (path.empty())
    return;
  auto package = LoadCompanion(path, std::move(module));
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
  int32_t file_index = result.dwos.size();
  for (const auto& ref : skeletons) {
    if (!ref.dwo_id || id_counts[*ref.dwo_id] != 1)
      continue;
    if (auto match = units.FindCompileUnit(ref.dwo_id)) {
      auto unit = *package->GetUnitAtIndex(match.value());
      result.index->IndexCompileUnit(unit, file_index);
      result.details_units.emplace(ref.unit_index, unit);
      package->SetSkeletonUnit(match.value(), {&main, ref.unit_index});
    }
  }

  if (size_t missing = skeletons.size() - result.details_units.size()) {
    fprintf(stderr, "%s: %zu skeleton(s) have no unique package CU. Trying individual DWO files.\n",
            path.c_str(), missing);
  }
  if (result.details_units.empty())
    return;

  for (UnitIndex index : units.type_units)
    result.index->IndexCompileUnit(*package->GetUnitAtIndex(index), file_index);
  result.dwos.push_back(std::move(package));
}

void IndexIndividualDwos(ModuleIndexerResult& result, DwarfBinary& main,
                         fxl::WeakPtr<ModuleSymbols> module, const std::string& build_dir,
                         FunctionNameParser parser) {
  const auto& refs = result.index->dwo_refs();
  std::vector<const SkeletonUnit*> missing;
  for (const auto& ref : refs) {
    if (!result.details_units.contains(ref.unit_index))
      missing.push_back(&ref);
  }
  if (missing.empty())
    return;

  size_t first = result.dwos.size();
  result.dwos.resize(first + missing.size());
  std::mutex merge_mutex;
  // Merges are serialized. Six workers saturated the merge when indexing Chromium symbols.
  // The pool drains the queue and joins its workers before their inputs go out of scope.
  WorkerPool pool(std::min<size_t>(6, missing.size()));
  for (size_t i = 0; i < missing.size(); ++i) {
    pool.PostTask([&, ref = missing[i], file_index = first + i] {
      // An absolute compilation directory or DWO name overrides the build directory.
      auto path = std::filesystem::path(build_dir) / ref->comp_dir / ref->dwo_name;
      auto dwo = LoadCompanion(path, module);
      if (!dwo)
        return;
      auto units = dwo->ReadSplitUnits();
      auto match = units.FindCompileUnit(ref->dwo_id);
      if (!match) {
        fprintf(stderr, "Can't load DWO binary %s: %s\n", path.c_str(), match.err().msg().c_str());
        return;
      }

      Index index(parser);
      auto unit = *dwo->GetUnitAtIndex(match.value());
      index.IndexCompileUnit(unit, file_index);
      for (UnitIndex type : units.type_units)
        index.IndexCompileUnit(*dwo->GetUnitAtIndex(type), file_index);
      // Install the link after indexing so workers never access the main binary's caches.
      dwo->SetSkeletonUnit(match.value(), {&main, ref->unit_index});
      for (UnitIndex type : units.type_units)
        dwo->SetSkeletonUnit(type, {&main, ref->unit_index});

      std::lock_guard lock(merge_mutex);
      result.index->root().MergeFrom(index.root());
      result.index->function_names().MergeFrom(index.function_names());
      auto& mains = result.index->main_functions();
      mains.insert(mains.end(), index.main_functions().begin(), index.main_functions().end());
      result.details_units.emplace(ref->unit_index, unit);
      result.dwos[file_index] = std::move(dwo);
    });
  }
}

}  // namespace

ModuleIndexerResult IndexModule(fxl::WeakPtr<ModuleSymbols> module, DwarfBinary& binary,
                                const std::string& build_dir, FunctionNameParser parser) {
  ModuleIndexerResult result{.index = std::make_unique<Index>(parser)};
  result.index->CreateIndex(binary, IndexNode::SymbolRef::kMainBinary);
  if (!result.index->dwo_refs().empty()) {
    IndexPackage(result, binary, module);
    IndexIndividualDwos(result, binary, module, build_dir, parser);
  }
  binary.ClearDwarfCaches();
  return result;
}

}  // namespace zxdb
