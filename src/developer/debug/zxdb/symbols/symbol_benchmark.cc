// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <sys/resource.h>

#include <charconv>
#include <chrono>
#include <cinttypes>
#include <ctime>
#include <filesystem>
#include <iostream>

#include "src/developer/debug/zxdb/common/worker_pool.h"
#include "src/developer/debug/zxdb/expr/template_type_extractor.h"
#include "src/developer/debug/zxdb/symbols/dwarf_binary.h"
#include "src/developer/debug/zxdb/symbols/function.h"
#include "src/developer/debug/zxdb/symbols/module_indexer.h"
#include "src/developer/debug/zxdb/symbols/test_symbol_module.h"

namespace {

using namespace zxdb;

struct Counts {
  uint64_t functions = 0;
  uint64_t ranges = 0;
  uint64_t checksum = 14695981039346656037ULL;

  void Mix(uint64_t value) { checksum = (checksum ^ value) * 1099511628211ULL; }

  void Add(uint64_t offset, const Function& function) {
    ++functions;
    Mix(offset);
    Mix(static_cast<uint64_t>(function.tag()));
    const auto& name = function.GetAssignedName();
    Mix(name.size());
    for (unsigned char c : name)
      Mix(c);
    ranges += function.code_ranges().size();
    Mix(function.code_ranges().size());
    for (const auto& range : function.code_ranges()) {
      Mix(range.begin());
      Mix(range.end());
    }
  }
};

Err Decode(DwarfBinary& binary, bool is_dwo, Counts& counts) {
  uint32_t units = is_dwo ? binary.GetDWOUnitCount() : binary.GetNormalUnitCount();
  for (uint32_t i = 0; i < units; ++i) {
    auto unit = binary.GetUnitAtIndex(UnitIndex(is_dwo, i));
    // Packaging moves contributions within .debug_info.dwo. Compare offsets within each split unit.
    uint64_t base = is_dwo ? unit->GetOffset().value() : 0;
    for (const auto& die : unit->GetDies()) {
      if (die.tag() != DwarfTag::kSubprogram && die.tag() != DwarfTag::kInlinedSubroutine)
        continue;
      auto symbol = binary.GetSymbolFactory()->CreateSymbol(die.ref());
      auto* function = symbol->As<Function>();
      if (!function)
        return Err("Could not decode function at offset %" PRIu64 " in %s.", die.offset(),
                   binary.GetName().c_str());
      counts.Add(die.offset() - base, *function);
    }
    unit->ClearDieCache();
  }
  return Err();
}

struct Timestamp {
  double cpu_ms = 1000.0 * std::clock() / CLOCKS_PER_SEC;
  std::chrono::steady_clock::time_point wall = std::chrono::steady_clock::now();

  double WallMillisecondsSince(const Timestamp& start) const {
    return std::chrono::duration<double, std::milli>(wall - start.wall).count();
  }
};

Err Measure(const std::filesystem::path& input, IndexOptions options) {
  auto build_dir = input.parent_path().string();
  const Timestamp start;
  TestSymbolModule setup(input.string(), "");
  if (Err err = setup.Init(build_dir, false); err.has_error())
    return err;
  const Timestamp loaded;
  auto* module = setup.symbols();
  auto& binary = *module->binary();
  auto diagnostics = binary.CollectLoadDiagnostics();
  WorkerPool pool;
  auto indexed = IndexModule(pool, module->GetWeakPtr(), binary, build_dir,
                             ParseQualifiedFunctionName, options);
  const Timestamp indexed_at;
  diagnostics.reset();

  Counts counts;
  if (Err err = Decode(binary, false, counts); err.has_error())
    return err;
  for (const auto& dwo : indexed.dwos) {
    if (!dwo)
      return Err("Missing DWO for %s.", input.c_str());
    if (Err err = Decode(*dwo, true, counts); err.has_error())
      return err;
  }
  const Timestamp decoded;
  counts.Mix(counts.functions);
  counts.Mix(counts.ranges);
  rusage usage;
  if (getrusage(RUSAGE_SELF, &usage) != 0)
    return Err("Could not read peak RSS.");
  std::cout << "load_ms=" << loaded.cpu_ms - start.cpu_ms
            << " load_wall_ms=" << loaded.WallMillisecondsSince(start)
            << " index_ms=" << indexed_at.cpu_ms - loaded.cpu_ms
            << " index_wall_ms=" << indexed_at.WallMillisecondsSince(loaded)
            << " decode_ms=" << decoded.cpu_ms - indexed_at.cpu_ms
            << " decode_wall_ms=" << decoded.WallMillisecondsSince(indexed_at)
            << " peak_mib=" << usage.ru_maxrss / 1024.0 << " dwos=" << indexed.details_units.size()
            << " functions=" << counts.functions << " ranges=" << counts.ranges
            << " checksum=" << counts.checksum << '\n';
  return Err();
}

}  // namespace

int main(int argc, char** argv) {
  zxdb::IndexOptions options;
  int arg = 1;
  if (argc >= 3 && std::string_view(argv[arg]) == "--threads") {
    std::string_view value(argv[++arg]);
    size_t workers;
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), workers);
    if (error != std::errc() || end != value.data() + value.size() || workers == 0) {
      std::cerr << "--threads requires a positive integer\n";
      return 1;
    }
    options.max_workers = workers;
    ++arg;
  }
  if (argc - arg > 1 || (arg < argc && std::string_view(argv[arg]).starts_with("--"))) {
    std::cerr << "Usage: " << argv[0] << " [--threads N] [binary]\n";
    return 1;
  }
  if (auto err = Measure(arg < argc ? argv[arg] : ZXDB_INDEX_BENCHMARK_BINARY, options);
      err.has_error()) {
    std::cerr << err.msg() << '\n';
    return 1;
  }
  return 0;
}
