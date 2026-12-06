// Copyright 2018 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SYSTEM_SYMBOLS_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SYSTEM_SYMBOLS_H_

#include <map>
#include <memory>
#include <span>
#include <vector>

#include "lib/fit/function.h"
#include "src/developer/debug/zxdb/common/err_or.h"
#include "src/developer/debug/zxdb/common/worker_pool.h"
#include "src/developer/debug/zxdb/symbols/build_id_index.h"
#include "src/developer/debug/zxdb/symbols/debug_symbol_file_type.h"
#include "src/developer/debug/zxdb/symbols/identifier.h"
#include "src/lib/fxl/macros.h"
#include "src/lib/fxl/memory/ref_counted.h"
#include "src/lib/fxl/memory/weak_ptr.h"

namespace zxdb {

class ModuleSymbols;

// Finds the local binary and any companion debug file whose build ID matches the module.
BuildIDIndex::Entry FindLocalModuleSymbols(const std::string& name, const std::string& build_id);

// Tracks a global view of all ModuleSymbols objects. Since each object is independent of load
// address, we can share these between processes that load the same binary.
//
// This is an internal object but since there is no public API, there is no "Impl" split.
class SystemSymbols {
 public:
  // What kind of downloading should be attempted for missing symbols.
  enum DownloadType {
    kNone,
    kSymbols,
    kBinary,
  };

  using RequestDownloadFunction =
      std::function<void(const std::string& build_id, DebugSymbolFileType file_type)>;

  explicit SystemSymbols(RequestDownloadFunction f,
                         FunctionNameParser function_name_parser = nullptr);
  ~SystemSymbols();

  BuildIDIndex& build_id_index() { return build_id_index_; }

  // Whether to create index on ModuleSymbols. The index is used during symbol name to address
  // lookups. If you don't need this feature, disabling it will accelerate the loading time.
  void set_create_index(bool val) { create_index_ = val; }

  // Enables symbol lookup beside the module when connected to the local agent.
  void set_enable_local_fallback(bool enable) { enable_local_fallback_ = enable; }

  // Injects a ModuleSymbols object for the given build ID. Used for testing. Normally the test
  // would provide a dummy implementation for ModuleSymbols.
  void InjectModuleForTesting(const std::string& build_id, ModuleSymbols* module);

  // Retrieves the symbols for the module with the given name and build ID. If the module's symbols
  // have already been loaded, just puts an owning reference into the given out param. If not, the
  // symbols will be loaded.
  //
  // Local connections first check the module directory for matching debug info when name is
  // supplied. Otherwise the build ID index supplies the paths. If debug info is missing, the
  // caller can request a download and use the local module for ELF symbols in the meantime.
  //
  // Missing symbols leave *module empty. Errors indicate failures such as corrupted symbols.
  Err GetModule(const std::string& name, const std::string& build_id, bool force_reload_symbols,
                fxl::RefPtr<ModuleSymbols>* module, DownloadType download_type = kSymbols);

  struct ModuleRequest {
    std::string name;
    std::string build_id;
  };

  // Loads distinct modules on the session pool. Results correspond to requests in input order.
  using ModuleResult = ErrOr<fxl::RefPtr<ModuleSymbols>>;
  std::vector<ModuleResult> GetModules(std::span<const ModuleRequest> requests,
                                       bool force_reload_symbols,
                                       DownloadType download_type = kSymbols);

 private:
  struct PreparedModule;
  PreparedModule PrepareModule(const ModuleRequest& request, bool force_reload_symbols,
                               DownloadType download_type);

  struct CachedModule {
    ModuleSymbols* symbols;
    // For ELF-only fallbacks, check for DWARF before reusing this module's program tables.
    std::string elf_only_path;
  };

  // Saves the given module in the modules_ map and registers for its deletion.
  void SaveModule(const std::string& build_id, CachedModule module);

  WorkerPool indexing_pool_;  // Declared first so it outlives the module cache.
  RequestDownloadFunction request_download_;
  FunctionNameParser function_name_parser_;

  BuildIDIndex build_id_index_;

  // Index from module build ID to a non-owning ModuleSymbols pointer. The ModuleSymbols will notify
  // us when it's being deleted so the pointers stay up-to-date.
  std::map<std::string, CachedModule> modules_;

  bool create_index_ = true;
  bool enable_local_fallback_ = false;

  fxl::WeakPtrFactory<SystemSymbols> weak_factory_;

  FXL_DISALLOW_COPY_AND_ASSIGN(SystemSymbols);
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SYSTEM_SYMBOLS_H_
