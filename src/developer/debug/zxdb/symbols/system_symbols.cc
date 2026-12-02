// Copyright 2018 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/system_symbols.h"

#include <filesystem>
#include <memory>
#include <vector>

#include "src/developer/debug/shared/logging/logging.h"
#include "src/developer/debug/zxdb/common/ref_ptr_to.h"
#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/module_symbols_impl.h"
#include "src/lib/elflib/elflib.h"

namespace zxdb {

namespace {

// A stripped local module can still supply ELF symbols if the index and downloads have no DWARF.
BuildIDIndex::Entry FindLocalModuleSymbols(const std::string& name, const std::string& build_id) {
  if (name.empty() || build_id.empty())
    return {};

  namespace fs = std::filesystem;
  std::error_code ec;
  fs::path module = fs::canonical(name, ec);
  if (ec)
    module = name;
  if (!fs::is_regular_file(module, ec))
    return {};
  auto elf = elflib::ElfLib::CreateMapped(module);
  if (elf.is_error() || elf.value()->GetGNUBuildID() != build_id)
    return {};

  const fs::path dir = module.parent_path();
  std::vector<fs::path> candidates = {dir / ".build-id" / build_id.substr(0, 2) /
                                      (build_id.substr(2) + ".debug")};
  if (auto link = elf.value()->GetGNUDebuglink()) {
    candidates.push_back(dir / *link);
    candidates.push_back(dir / ".debug" / *link);
  }
  for (const auto& candidate : candidates) {
    if (!fs::is_regular_file(candidate, ec) || fs::equivalent(candidate, module, ec))
      continue;
    auto debug = elflib::ElfLib::CreateMapped(candidate);
    if (debug.is_ok() && debug.value()->GetGNUBuildID() == build_id)
      return {.debug_info = candidate, .binary = module};
  }

  return {.debug_info = elf.value()->ProbeHasDebugInfo() ? module.string() : "", .binary = module};
}

}  // namespace

SystemSymbols::SystemSymbols(RequestDownloadFunction f, FunctionNameParser function_name_parser)
    : request_download_(std::move(f)),
      function_name_parser_(function_name_parser),
      weak_factory_(this) {}

SystemSymbols::~SystemSymbols() = default;

void SystemSymbols::InjectModuleForTesting(const std::string& build_id, ModuleSymbols* module) {
  SaveModule(build_id, {.symbols = module});
}

Err SystemSymbols::GetModule(const std::string& name, const std::string& build_id,
                             bool force_reload_symbols, fxl::RefPtr<ModuleSymbols>* module,
                             SystemSymbols::DownloadType download_type) {
  *module = fxl::RefPtr<ModuleSymbols>();

  auto found_existing = modules_.find(build_id);
  if (found_existing != modules_.end()) {
    if (force_reload_symbols) {
      // Clear any cached symbols. Processes with existing references to the old symbols will keep
      // their existing reference to the old symbol file. This will only affect new symbol loads.
      modules_.erase(found_existing);
    } else if (found_existing->second.elf_only_path.empty()) {
      // Use cached.
      DEBUG_LOG(SystemSymbols) << "Found cached symbols for " << build_id;
      *module = RefPtrTo(found_existing->second.symbols);
      return Err();
    }
  }

  BuildIDIndex::Entry local;
  if (enable_local_fallback_)
    local = FindLocalModuleSymbols(name, build_id);
  const bool use_local_symbols = !local.debug_info.empty();
  auto entry = use_local_symbols ? std::move(local) : build_id_index_.EntryForBuildID(build_id);

  const bool found_debug_info = !entry.debug_info.empty();
  if (!found_debug_info) {
    if (download_type == kSymbols && request_download_) {
      DEBUG_LOG(SystemSymbols) << "Requesting debuginfo download for " << build_id;
      request_download_(build_id, DebugSymbolFileType::kDebugInfo);
    }

    if (local.binary.empty()) {
      DEBUG_LOG(SystemSymbols) << "Symbols not synchronously available for " << build_id;
      return Err();
    }
    auto cached = modules_.find(build_id);
    if (cached != modules_.end() && cached->second.elf_only_path == local.binary) {
      *module = RefPtrTo(cached->second.symbols);
      return Err();
    }
    entry = std::move(local);
    entry.debug_info = entry.binary;
  } else if (entry.binary.empty() && download_type == kBinary && request_download_) {
    auto debug = elflib::ElfLib::Create(entry.debug_info);
    if (debug && !debug->ProbeHasProgramBits()) {
      DEBUG_LOG(SystemSymbols) << "Requesting binary download for " << build_id;
      request_download_(build_id, DebugSymbolFileType::kBinary);
    }
  }

  using ProgramTableSource = DwarfBinary::ProgramTableSource;
  auto binary = std::make_unique<DwarfBinary>(
      entry.debug_info, entry.binary, build_id,
      use_local_symbols ? ProgramTableSource::kModuleBinary
                        : ProgramTableSource::kSymbolFileIfHasProgramBits);
  auto module_impl = fxl::MakeRefCounted<ModuleSymbolsImpl>(std::move(binary), entry.build_dir,
                                                            function_name_parser_);
  if (Err err = module_impl->Load(indexing_pool_, create_index_); err.has_error()) {
    return err;
  }

  *module = module_impl;
  SaveModule(build_id,
             {.symbols = module->get(), .elf_only_path = found_debug_info ? "" : entry.binary});
  return Err();
}

void SystemSymbols::SaveModule(const std::string& build_id, CachedModule module) {
  module.symbols->set_deletion_cb(
      [weak_system = weak_factory_.GetWeakPtr(), build_id](ModuleSymbols* module) {
        if (!weak_system)
          return;
        SystemSymbols* system = weak_system.get();

        // Only clear our reference if it's the module reporting the delete. This can get
        // out-of-sync when symbols are force-updated: new module loads will get the new symbols but
        // old processes can still have references to the old one.
        auto found = system->modules_.find(build_id);
        if (found != system->modules_.end() && module == found->second.symbols)
          system->modules_.erase(found);
      });
  modules_[build_id] = std::move(module);
}

}  // namespace zxdb
