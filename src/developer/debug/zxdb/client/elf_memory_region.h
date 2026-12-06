// Copyright 2025 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_ELF_MEMORY_REGION_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_ELF_MEMORY_REGION_H_

#include <elf.h>

#include <fbl/unique_fd.h>

#include "src/developer/debug/zxdb/common/address_ranges.h"
#include "src/lib/unwinder/memory.h"

namespace zxdb {

// Memory region backed by an ELF file on disk, which may contain compressed debug sections.
class ElfMemoryRegion : public unwinder::Memory {
 public:
  ElfMemoryRegion(uint64_t load_address, const std::string& path, bool linux_image_base = false);

  uint64_t load_address() const { return load_address_; }

  const std::vector<Elf64_Phdr>& segment_headers() const { return segment_headers_; }
  const std::shared_ptr<const fbl::unique_fd>& fd() const { return fd_; }

  unwinder::Error ReadBytes(uint64_t addr, uint64_t size, void* dst) override;
  std::optional<Section> GetDecompressedSection(std::string_view name) override;

 private:
  struct CompressedSection : unwinder::Memory {
    std::string name;
    AddressRange file_range;
    uint64_t begin;
    std::vector<uint8_t> bytes;
    unwinder::Error ReadBytes(uint64_t addr, uint64_t size, void* dst) override;
    unwinder::Error ReadFromOffset(uint64_t offset, uint64_t size, void* dst) const;
  };

  uint64_t load_address_;
  std::shared_ptr<const fbl::unique_fd> fd_;
  uint64_t file_size_ = 0;
  std::vector<Elf64_Phdr> segment_headers_;
  AddressRanges raw_ranges_;
  std::vector<CompressedSection> compressed_;
  std::optional<size_t> last_section_;
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_CLIENT_ELF_MEMORY_REGION_H_
