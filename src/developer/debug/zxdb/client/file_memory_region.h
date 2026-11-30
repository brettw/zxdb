// Copyright 2024 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_FILE_MEMORY_REGION_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_FILE_MEMORY_REGION_H_

#include <elf.h>

#include <fbl/unique_fd.h>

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

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_FILE_MEMORY_REGION_H_
