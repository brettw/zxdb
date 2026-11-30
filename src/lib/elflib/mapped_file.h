// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_LIB_ELFLIB_MAPPED_FILE_H_
#define SRC_LIB_ELFLIB_MAPPED_FILE_H_

#include <lib/fit/result.h>

#include <cstdint>
#include <memory>
#include <span>
#include <string>

namespace elflib {

// Concurrent opens of an unchanged file share read-only bytes. The last owner unmaps them.
class MappedFile {
 public:
  static fit::result<std::string, std::shared_ptr<const MappedFile>> Open(const std::string& path);
  // The caller retains ownership of fd.
  static fit::result<std::string, std::shared_ptr<const MappedFile>> Open(int fd);
  ~MappedFile();

  MappedFile(const MappedFile&) = delete;
  MappedFile& operator=(const MappedFile&) = delete;

  std::span<const uint8_t> bytes() const { return bytes_; }

 private:
  explicit MappedFile(std::span<const uint8_t> bytes) : bytes_(bytes) {}

  std::span<const uint8_t> bytes_;
};

}  // namespace elflib

#endif  // SRC_LIB_ELFLIB_MAPPED_FILE_H_
