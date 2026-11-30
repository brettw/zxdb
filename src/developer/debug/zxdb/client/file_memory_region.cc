// Copyright 2024 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/client/file_memory_region.h"

#include <algorithm>
#include <utility>

#include "src/developer/debug/zxdb/common/checked_math.h"
#include "src/lib/files/eintr_wrapper.h"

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

}  // namespace zxdb
