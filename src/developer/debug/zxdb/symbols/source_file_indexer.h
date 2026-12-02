// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SOURCE_FILE_INDEXER_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SOURCE_FILE_INDEXER_H_

#include <stdint.h>

#include <atomic>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "src/developer/debug/zxdb/common/endian.h"
#include "src/developer/debug/zxdb/common/worker_pool.h"
#include "src/developer/debug/zxdb/symbols/line_program.h"
#include "src/developer/debug/zxdb/symbols/unit_index.h"

namespace zxdb {

class DwarfBinary;

// Finds the source files that each unit of a binary has code for. The symbol index uses the result
// to find the units for a file name.
//
// CollectLineTableJobs() prepares line table locations and string section views on the binary's
// owning thread. Workers read these immutable views while that thread continues indexing.

// The location of the line table of one unit.
struct LineTableJob {
  UnitIndex unit_index;
  LineProgramSource source;

  // Workers use the owning binary only to report diagnostics. Synthetic jobs can omit it.
  const DwarfBinary* binary = nullptr;

  // Bytes of the line table, used to decide how many tasks to post.
  uint64_t size = 0;

  // The lowest address of a code section of the binary. Sequences that start below it are for
  // removed code, and their files aren't indexed. See IsStrippedSequenceStart().
  uint64_t first_code_address = 0;
};

// Adds a job for the unit's line table, if it has one. Call on the binary's owning thread.
// first_code_address is DwarfBinary::GetFirstCodeAddress().
void AddLineTableJob(const DwarfBinary& binary, UnitIndex unit_index, uint64_t first_code_address,
                     std::vector<LineTableJob>* jobs);

// Finds the line table of every unit. Call on the binary's owning thread.
std::vector<LineTableJob> CollectLineTableJobs(DwarfBinary& binary);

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

// Use each object for one set of jobs: the constructor starts the work, and FinishInto() collects
// it once.
class SourceFileIndexer {
 public:
  // Maps each file name to the units that have code for it, in unit order.
  using FileIndex = std::map<std::string, std::vector<UnitIndex>>;

  struct Options {
    // The number of tasks. 0 runs the work in FinishInto(). By default, the number
    // depends on the amount of line table data. See the .cc file.
    std::optional<size_t> task_count;
  };

  // Starts the work for the jobs. The section data of the jobs must outlive this object.
  SourceFileIndexer(WorkerPool::TaskGroup& group, std::vector<LineTableJob> jobs,
                    Options options = Options());

  // Waits for any workers that are still running.
  ~SourceFileIndexer();

  // Waits for the work and adds the results to the index. Call once on the binary's owning thread.
  // Each unit is added at most once for each file, and units are added in job order.
  void FinishInto(FileIndex* files);

  // The number of tasks. For testing.
  size_t task_count() const { return resolvers_.size(); }

 private:
  // Resolved file names for one job. The pointers point into a worker resolver in resolvers_ or
  // into the local resolver of FinishInto(). Both live until FinishInto() merges the results.
  using JobResult = std::vector<const std::string*>;

  void RunJobs(LineFilePathResolver& resolver);
  Err RunJob(size_t index, LineFilePathResolver& resolver);

  WorkerPool::TaskGroup& group_;
  bool finished_ = false;

  std::vector<LineTableJob> jobs_;
  std::vector<JobResult> results_;  // Indexed like jobs_.

  std::atomic<size_t> next_job_ = 0;
  // One per task. Sized before posting so the tasks can borrow their resolvers.
  std::vector<LineFilePathResolver> resolvers_;
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_SOURCE_FILE_INDEXER_H_
