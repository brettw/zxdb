// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/lib/elflib/mapped_file.h"

#include <fcntl.h>
#include <lib/fit/defer.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <map>
#include <mutex>
#include <tuple>
#include <utility>

namespace elflib {

fit::result<std::string, std::shared_ptr<const MappedFile>> MappedFile::Open(
    const std::string& path) {
  int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0)
    return fit::error(std::string(std::strerror(errno)));
  auto close_fd = fit::defer([fd] { close(fd); });

  return Open(fd);
}

fit::result<std::string, std::shared_ptr<const MappedFile>> MappedFile::Open(int fd) {
  struct stat st;
  if (fstat(fd, &st) < 0)
    return fit::error(std::string(std::strerror(errno)));
  if (!S_ISREG(st.st_mode) || st.st_size <= 0 || !std::in_range<size_t>(st.st_size))
    return fit::error(std::string("expected a nonempty ELF file"));

  auto key = std::tuple(st.st_dev, st.st_ino, st.st_size, st.st_mtim.tv_sec, st.st_mtim.tv_nsec);
  static auto& mutex = *new std::mutex;
  static auto& cache = *new std::map<decltype(key), std::weak_ptr<const MappedFile>>;
  static size_t next_cleanup = 64;
  std::lock_guard lock(mutex);
  if (auto it = cache.find(key); it != cache.end()) {
    if (auto file = it->second.lock())
      return fit::ok(std::move(file));
  }

  const size_t size = static_cast<size_t>(st.st_size);
  void* data = mmap(nullptr, size, PROT_READ, MAP_PRIVATE, fd, 0);
  if (data == MAP_FAILED)
    return fit::error(std::string(std::strerror(errno)));
  auto file =
      std::shared_ptr<const MappedFile>(new MappedFile({static_cast<const uint8_t*>(data), size}));

  // Reclaim expired keys as the cache grows. Space out scans when many DWOs are live.
  if (cache.size() >= next_cleanup) {
    std::erase_if(cache, [](const auto& entry) { return entry.second.expired(); });
    next_cleanup = 2 * cache.size() + 64;
  }
  cache[key] = file;
  return fit::ok(std::move(file));
}

MappedFile::~MappedFile() { munmap(const_cast<uint8_t*>(bytes_.data()), bytes_.size()); }

}  // namespace elflib
