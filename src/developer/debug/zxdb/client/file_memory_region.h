// Copyright 2024 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_FILE_MEMORY_REGION_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_FILE_MEMORY_REGION_H_

#include <elf.h>

#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <vector>

#include <fbl/unique_fd.h>

#include "src/developer/debug/ipc/records.h"
#include "src/lib/unwinder/memory.h"

namespace zxdb {

unwinder::Error ReadFileRange(int fd, uint64_t offset, uint64_t size, void* dst);

// The file-backed prefix and zero-filled tail of one load segment.
class FileMemoryRegion : public unwinder::Memory {
 public:
  FileMemoryRegion(std::shared_ptr<const fbl::unique_fd> fd, uint64_t start, const Elf64_Phdr& phdr)
      : fd_(std::move(fd)),
        start_(start),
        file_offset_(phdr.p_offset),
        file_size_(phdr.p_filesz),
        memory_size_(phdr.p_memsz) {}
  unwinder::Error ReadBytes(uint64_t addr, uint64_t size, void* dst) override;

 private:
  std::shared_ptr<const fbl::unique_fd> fd_;
  uint64_t start_;
  uint64_t file_offset_;
  uint64_t file_size_;
  uint64_t memory_size_;
};

using MemoryRegionList =
    std::vector<std::tuple<uint64_t, uint64_t, std::shared_ptr<unwinder::Memory>>>;
using ModuleFileCache = std::map<std::string, std::shared_ptr<const fbl::unique_fd>>;

// Appends the read-only (non-PF_W) PT_LOAD segments of |binary_path| loaded at |base| to
// |regions|. Writable segments are skipped because their bytes in the ELF file may not match the
// process memory at the time of the dump. When |file_cache| is non-null, reuses opened file
// handles by path to avoid exhausting host file descriptors across multi-process archives.
void AppendReadOnlyModuleRegions(uint64_t base, const std::string& binary_path,
                                 MemoryRegionList* regions, ModuleFileCache* file_cache = nullptr);

// Reads [address, address + size) from a sorted, non-overlapping |regions| list. Sub-ranges
// outside any region or where ReadBytes fails are returned as invalid MemoryBlocks.
std::vector<debug_ipc::MemoryBlock> ReadMemoryRegions(const MemoryRegionList& regions,
                                                      uint64_t address, uint64_t size);

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_FILE_MEMORY_REGION_H_
