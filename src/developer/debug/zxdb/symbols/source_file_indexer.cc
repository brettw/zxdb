// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/symbols/source_file_indexer.h"

#include <cinttypes>

#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/line_file_table.h"
#include "src/developer/debug/zxdb/symbols/line_program.h"

namespace zxdb {

namespace {

// Returns the string addresses that determine the name of a file table entry, or nullopt if the
// entry has no name. A directory that is absent or can't be decoded is an empty directory for
// ResolveLineFileName(), so both have a null directory in the key. The strings are null-terminated
// in the section data, so the address determines the string.
std::optional<std::pair<const char*, const char*>> GetFileNameKey(LineFileEntries files,
                                                                  uint64_t file_index) {
  const LineFileEntry* entry = files.GetFileEntry(file_index);
  if (!entry || !entry->name)
    return std::nullopt;
  std::optional<std::string_view> dir = files.GetFileDirectory(*entry);
  return std::make_pair(dir ? dir->data() : nullptr, entry->name->data());
}

}  // namespace

const std::string* LineFilePathResolver::Resolve(LineFileEntries files, uint64_t file_index) {
  std::optional<std::pair<const char*, const char*>> key = GetFileNameKey(files, file_index);
  if (!key)
    return nullptr;

  auto [iter, inserted] = by_key_.try_emplace(*key);
  if (inserted)
    iter->second = ResolveLineFileName(files, file_index).value_or(std::string());
  // An empty name means no file, like in LineFileTable.
  return iter->second.empty() ? nullptr : &iter->second;
}

SourceFileIndexer::SourceFileIndexer(const DwarfBinary& binary) : binary_(binary) {
  results_[false].resize(binary.GetNormalUnitCount());
  results_[true].resize(binary.GetDWOUnitCount());
}

void SourceFileIndexer::ScanUnit(UnitIndex unit, LineFilePathResolver& resolver) {
  auto source = binary_.GetLineProgramSource(unit);
  if (!source)
    return;
  ErrOr<LineProgram> program = source->Parse();
  if (program.has_error()) {
    binary_.ReportProblem(program.err().msg());
    return;
  }

  // Keep the complete live sequences found before any decode error.
  LineProgram::FileScanResult scan = program.value().ScanFiles(binary_.GetFirstCodeAddress());
  LineFileEntries files = program.value().files(scan.defined_files);
  UnitFiles& result = results_[unit.is_dwo][unit.index];
  for (uint32_t file_index : scan.file_indices) {
    if (const std::string* name = resolver.Resolve(files, file_index))
      result.push_back(name);
  }
  if (scan.status == LineProgramStatus::kCorrupt)
    binary_.ReportProblem(
        Err("Line table at 0x%" PRIx64 " has a corrupt line program.", source->offset).msg());
}

void SourceFileIndexer::MergeInto(FileIndex* files) const {
  for (bool split : {false, true}) {
    const auto& results = results_[split];
    for (uint32_t i = 0; i < results.size(); ++i) {
      UnitIndex unit(split, i);
      for (const std::string* name : results[i]) {
        std::vector<UnitIndex>& units = (*files)[*name];
        // Two file entries in one unit can have the same name.
        if (units.empty() || units.back() != unit)
          units.push_back(unit);
      }
    }
  }
}

}  // namespace zxdb
