// Copyright 2024 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/client/file_memory_region.h"

#include <fcntl.h>

#include <algorithm>
#include <limits>
#include <utility>

#include "src/developer/debug/zxdb/common/checked_math.h"
#include "src/lib/files/eintr_wrapper.h"
#include "src/lib/elflib/elflib.h"
#include "src/lib/elflib/mapped_file.h"

namespace zxdb {

// LLDB treats nonlocal file slices as volatile. LLVM's MemoryBuffer avoids mmap for
// volatile buffers that need a null terminator. A local module can also shrink while a
// dump is open, so use pread to turn a truncated range into a short read.
unwinder::Error ReadFileRange(int fd, uint64_t offset, uint64_t size, void* dst) {
  if (!std::in_range<off_t>(offset) || !std::in_range<ssize_t>(size))
    return unwinder::Error("File range too large.");
  auto count = HANDLE_EINTR(pread(fd, dst, size, static_cast<off_t>(offset)));
  if (count < 0)
    return unwinder::Error("pread: %s", strerror(errno));
  if (static_cast<uint64_t>(count) != size)
    return unwinder::Error("Short read.");
  return unwinder::Success();
}

unwinder::Error FileMemoryRegion::ReadBytes(uint64_t addr, uint64_t size, void* dst) {
  uint64_t offset = addr - start_;
  if (addr < start_ || offset > memory_size_ || size > memory_size_ - offset)
    return unwinder::Error("Read outside load segment.");
  uint64_t count = offset < file_size_ ? std::min(size, file_size_ - offset) : 0;
  if (count) {
    auto pos = CheckedAdd(file_offset_, offset);
    if (!pos)
      return unwinder::Error("File offset overflow.");
    if (auto err = ReadFileRange(fd_->get(), *pos, count, dst); err.has_err())
      return err;
  }
  if (count < size)
    memset(static_cast<uint8_t*>(dst) + count, 0, size - count);
  return unwinder::Success();
}

namespace {
constexpr uint64_t kMaxBlockSize = std::numeric_limits<uint32_t>::max();

void AppendInvalidBlocks(std::vector<debug_ipc::MemoryBlock>* out, uint64_t address,
                         uint64_t length) {
  while (length > 0) {
    const uint32_t chunk = static_cast<uint32_t>(std::min(length, kMaxBlockSize));
    auto& block = out->emplace_back();
    block.address = address;
    block.size = chunk;
    block.valid = false;
    address += chunk;
    length -= chunk;
  }
}

}  // namespace

void AppendReadOnlyModuleRegions(uint64_t base, const std::string& binary_path,
                                 MemoryRegionList* regions, ModuleFileCache* file_cache) {
  if (binary_path.empty()) {
    return;
  }
  std::shared_ptr<const fbl::unique_fd> file;
  bool from_cache = false;
  if (file_cache) {
    if (auto it = file_cache->find(binary_path); it != file_cache->end()) {
      file = it->second;
      from_cache = true;
    }
  }
  if (!file) {
    file = std::make_shared<fbl::unique_fd>(open(binary_path.c_str(), O_RDONLY | O_CLOEXEC));
    if (!file->is_valid()) {
      return;
    }
  }
  auto mapping = elflib::MappedFile::Open(file->get());
  if (mapping.is_error())
    return;
  auto elf = elflib::ElfLib::Create(mapping.value());
  if (!elf) {
    return;
  }
  bool added = false;
  for (const auto& segment : elf->GetSegmentHeaders()) {
    // Only PT_LOAD segments are mapped. The rest are informational.
    if (segment.p_type != PT_LOAD) {
      continue;
    }
    if (segment.p_flags & PF_W) {
      // Writable segment. Data in the ELF file might not match what was present at the time of
      // the dump.
      continue;
    }
    const uint64_t mapped_size = std::min(segment.p_filesz, segment.p_memsz);
    if (mapped_size == 0) {
      continue;
    }
    uint64_t region_start = 0;
    uint64_t region_end = 0;
    if (!safemath::CheckAdd(base, segment.p_vaddr).AssignIfValid(&region_start) ||
        !safemath::CheckAdd(region_start, mapped_size).AssignIfValid(&region_end)) {
      continue;
    }
    Elf64_Phdr mapped = segment;
    mapped.p_memsz = mapped_size;
    auto region = std::make_shared<FileMemoryRegion>(file, region_start, mapped);
    regions->emplace_back(region_start, region_end, std::move(region));
    added = true;
  }
  if (added && file_cache && !from_cache) {
    file_cache->emplace(binary_path, std::move(file));
  }
}

std::vector<debug_ipc::MemoryBlock> ReadMemoryRegions(const MemoryRegionList& regions,
                                                      uint64_t address, uint64_t size) {
  std::vector<debug_ipc::MemoryBlock> res;
  if (size == 0) {
    return res;
  }
  uint64_t remaining = size;
  for (const auto& [region_start, region_end, region_memory] : regions) {
    if (remaining == 0) {
      break;
    }
    // Space before the first region and between any two regions.
    if (address < region_start) {
      const uint64_t gap = std::min(remaining, region_start - address);
      AppendInvalidBlocks(&res, address, gap);
      address += gap;
      remaining -= gap;
      if (remaining == 0) {
        break;
      }
    }
    // Now we have address >= region_start.
    if (address < region_end) {
      uint64_t span = std::min(remaining, region_end - address);
      if (!region_memory) {
        AppendInvalidBlocks(&res, address, span);
        address += span;
        remaining -= span;
        continue;
      }
      while (span > 0) {
        const uint32_t chunk = static_cast<uint32_t>(std::min(span, kMaxBlockSize));
        auto& block = res.emplace_back();
        block.address = address;
        block.size = chunk;
        block.data.resize(chunk);
        block.valid = region_memory->ReadBytes(address, chunk, block.data.data()).ok();
        if (!block.valid) {
          block.data.clear();
        }
        address += chunk;
        span -= chunk;
        remaining -= chunk;
      }
    }
  }
  // Space after the last region.
  if (remaining > 0) {
    AppendInvalidBlocks(&res, address, remaining);
  }
  return res;
}

}  // namespace zxdb
