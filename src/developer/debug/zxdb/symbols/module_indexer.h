// Copyright 2024 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_MODULE_INDEXER_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_MODULE_INDEXER_H_

#include <string>

#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/index.h"

namespace zxdb {

struct ModuleIndexerResult {
  std::unique_ptr<Index> index;
  // SymbolRef::dwo_index selects the file that contains the DIE.
  std::vector<std::unique_ptr<DwarfBinary>> dwos;
  // Main binary unit index to split compile unit, including units in a shared package.
  std::map<UnitIndex, DwarfUnit> details_units;
};

// Index the given DwarfBinary, loading split units from a package or the referenced .dwo files.
//
// Call on the binary's owning thread. Indexing populates its DWARF caches and clears them before
// returning. Keep its load diagnostics collector alive through the pass. Options apply to both
// indexing passes.
ModuleIndexerResult IndexModule(WorkerPool& pool, fxl::WeakPtr<ModuleSymbols> module_symbols,
                                DwarfBinary& binary, const std::string& build_dir,
                                FunctionNameParser function_name_parser, IndexOptions options = {});

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_MODULE_INDEXER_H_
