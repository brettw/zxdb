// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_INDEX_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_INDEX_H_

#include <iosfwd>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>

#include "lib/fit/function.h"
#include "src/developer/debug/zxdb/symbols/function_name_index.h"
#include "src/developer/debug/zxdb/symbols/index_node.h"
#include "src/developer/debug/zxdb/symbols/skeleton_unit.h"
#include "src/developer/debug/zxdb/symbols/unit_index.h"
#include "src/lib/fxl/macros.h"

namespace zxdb {

class DwarfBinary;
class DwarfUnit;
class WorkerPool;

struct IndexOptions {
  // Optional lower cap on the number of unit workers in a pass.
  std::optional<size_t> max_workers;
  // On four fast cores, eight units totaling 21 KiB took 0.41 ms with one worker and
  // 0.55 ms with four. At 42 KiB those times were 0.84/0.74 ms and at 90 KiB, 1.66/1.18 ms.
  // Index units on the calling thread below 64 KiB of combined unit and line table data.
  uint64_t min_parallel_bytes = 64 * 1024;
  bool force_slow_path = false;
  // Tests can exercise different shard layouts on small fixtures.
  uint32_t shard_count_for_testing = 0;
};

class Index {
 public:
  explicit Index(FunctionNameParser function_name_parser = nullptr)
      : function_names_(root_, function_name_parser) {}
  ~Index() = default;

  // Definitions that explicitly name their declaration with DW_AT_specification.
  using TypeSpecifications =
      std::multimap<std::tuple<const DwarfBinary*, UnitIndex, uint64_t>, IndexNode::SymbolRef>;
  const TypeSpecifications& type_specifications() const { return type_specifications_; }

  // Returns the skeletons that reference .dwo files, in unit order.
  const std::vector<SkeletonUnit>& dwo_refs() const { return dwo_refs_; }

  // Creates an index for one binary file. If there are skeleton units (references to separate .dwo
  // files with the symbols for individual source files), those are collected in dwo_refs() and NOT
  // indexed (the ModuleSymbols needs to have the ownership of the binaries so needs to create
  // these). They should be separately indexed and merged into this index.
  //
  // Normal callers will want to use the fast path (which internally falls back to the slow path
  // for cross unit references). Tests can set the force_slow_path flag to cause everything to be
  // indexed with the slow path for validation purposes.
  void IndexSourceFiles(DwarfBinary& binary);
  void CreateIndex(WorkerPool& pool, DwarfBinary& binary, int32_t dwo_index,
                   IndexOptions options = {});

  // Each item sends one or more units to its worker's partial index. The main pass also uses
  // the worker number to select its line file path resolver.
  using IndexUnit = fit::function<void(const DwarfUnit&, int32_t file_index)>;
  struct WorkItem {
    uint64_t bytes;
    fit::callback<void(const IndexUnit&, size_t worker)> run;
  };
  void RunPass(WorkerPool& pool, std::vector<WorkItem>& items, IndexOptions options,
               uint64_t line_bytes = 0);

  // Consumes a partial unit index. The main binary supplies the file index separately.
  void MergeFrom(Index& from);

  // Orders the completed DWARF index before the module adds ELF function names.
  void Finalize();

  // Dumps the file index to the stream for debugging.
  void DumpFileIndex(std::ostream& out) const;

  // Takes a fully-qualified name with namespaces and classes and template parameters and returns
  // the list of symbols which match exactly.
  //
  // TODO(bug 36754) it would be nice if this could be deleted and all code go through
  // expr/find_name.h to query the index. As-is this duplicates some of FindName's logic in a less
  // flexible way.
  std::vector<IndexNode::SymbolRef> FindExact(const Identifier& input) const;

  // Looks up the name in the file index and returns the set of matches. The name is matched from
  // the right side with a left boundary of either a slash or the beginning of the full path. This
  // may match more than one file name, and the caller is left to decide which one(s) it wants.
  std::vector<std::string> FindFileMatches(std::string_view name) const;

  // Same as FindFileMatches but does a prefix search. This only matches the file name component
  // (not directory paths).
  //
  // In the future it would be nice to match directories if there was a "/".
  std::vector<std::string> FindFilePrefixes(const std::string& prefix) const;

  // Looks up the given exact file path and returns all compile units it appears in. The file must
  // be an exact match (normally it's one of the results from FindFileMatches).
  const std::vector<UnitIndex>* FindFileUnitIndices(const std::string& name) const;

  // See main_functions_ below.
  const std::vector<IndexNode::SymbolRef>& main_functions() const { return main_functions_; }
  std::vector<IndexNode::SymbolRef>& main_functions() { return main_functions_; }

  FunctionNameIndex& function_names() { return function_names_; }
  const FunctionNameIndex& function_names() const { return function_names_; }

  const IndexNode& root() const { return root_; }
  IndexNode& root() { return root_; }

  size_t files_indexed() const { return file_name_index_.size(); }

  // Returns how many symbols are indexed. This iterates through everything so can be slow.
  size_t CountSymbolsIndexed() const;

  // Adds symbols for one compile or type unit. The main binary supplies the source file index.
  void IndexCompileUnit(const DwarfUnit& unit, int32_t dwo_index, bool force_slow_path = false);

 private:
  void IndexCompileUnit(const DwarfUnit& unit, int32_t dwo_index, bool force_slow_path,
                        std::span<IndexNode> roots);

  // Populates the file_name_index_ given a now-unchanging files_ map.
  void IndexFileNames();

  // Skeletons that name a split DWARF companion.
  std::vector<SkeletonUnit> dwo_refs_;

  // Symbol index.
  TypeSpecifications type_specifications_;
  IndexNode root_ = IndexNode(IndexNode::Kind::kRoot);
  FunctionNameIndex function_names_;

  // Maps full paths to the UnitIndex values of the units that reference them. Look up a unit with
  // DwarfBinary::GetUnitAtIndex(). The map must stay unchanged after file_name_index_ is built.
  //
  // This is a map, not a multimap because some files will appear in many compilation units. I
  // suspect it's better to avoid duplicating the names (like a multimap would) and eating the cost
  // of indirect heap allocations for vectors in the single-item case.
  using FileIndex = std::map<std::string, std::vector<UnitIndex>>;
  FileIndex files_;

  // Maps the last file name component (the part following the last slash) to the set of entries in
  // the files_ index that have that name.
  //
  // This is a multimap because the name parts will generally be unique so we should get few
  // duplicates. The cost of using a vector for most items containing one element becomes higher in
  // that case.
  using FileNameIndex = std::multimap<std::string_view, FileIndex::const_iterator>;
  FileNameIndex file_name_index_;

  // All references to functions in this module found annotated with the DW_AT_main_subprogram
  // attribute. Normally there will be 0 (not all compiler annotate this) or 1.
  std::vector<IndexNode::SymbolRef> main_functions_;

  // The file name index stores iterators into the files_ map which will be invalidated if this
  // class is moved.
  FXL_DISALLOW_COPY_ASSIGN_AND_MOVE(Index);
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_SYMBOLS_INDEX_H_
