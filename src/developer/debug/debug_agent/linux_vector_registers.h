// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_DEBUG_AGENT_LINUX_VECTOR_REGISTERS_H_
#define SRC_DEVELOPER_DEBUG_DEBUG_AGENT_LINUX_VECTOR_REGISTERS_H_

#include <cstddef>
#include <cstdint>
#include <span>
#include <utility>
#include <vector>

#include "src/developer/debug/shared/arch.h"
#include "src/developer/debug/shared/register_info.h"
#include "src/developer/debug/shared/result.h"
#include "src/developer/debug/shared/status.h"

namespace debug_agent::linux {

// A stopped thread's complete ptrace regset. Keep opaque components in the image so a
// register edit can be written back without reconstructing unrelated processor state.
class VectorRegset {
 public:
  using Result = debug::Result<VectorRegset, debug::Status>;
  static Result Read(int tid, debug::Arch arch);
  struct WriteRequest {
    int note;
    std::span<const uint8_t> payload;  // Empty if the saved state already matches.
  };
  // Compare two images of the same stopped thread and regset. The payload borrows this image.
  WriteRequest ChangesFrom(const VectorRegset& previous) const;
  debug::Status Store(int tid, const VectorRegset& previous) const;

  // Offsets of the standard-format XSAVE components from CPUID leaf 0xd.
  struct XsaveOffsets {
    size_t ymm = 0, opmask = 0, zmm_hi256 = 0, hi16_zmm = 0;
  };
  static Result FromX86(int note, std::vector<uint8_t> bytes, XsaveOffsets offsets);
  static Result FromArm64(int note, std::vector<uint8_t> bytes, bool streaming_ffr = false);

  void Append(debug::RegisterCategory category, std::vector<debug::RegisterValue>& out) const;
  debug::Status Set(const debug::RegisterValue& value);
  const std::vector<uint8_t>& bytes() const { return bytes_; }

 private:
  VectorRegset(int note, std::vector<uint8_t> bytes) : note_(note), bytes_(std::move(bytes)) {}
  // A zero-filled piece represents the inactive scalable lanes in an FPSIMD-only SVE record.
  static constexpr size_t kZero = SIZE_MAX;
  struct Piece {
    size_t offset, size;
    uint64_t feature = 0;
  };
  struct Field {
    debug::RegisterID id;
    std::vector<Piece> pieces;
  };
  void Add(debug::RegisterID id, size_t offset, size_t size, uint64_t feature = 0);
  debug::Status PromoteSve();

  int note_;
  std::vector<uint8_t> bytes_;
  std::vector<Field> fields_;
  size_t vl_ = 0;
};

}  // namespace debug_agent::linux

#endif  // SRC_DEVELOPER_DEBUG_DEBUG_AGENT_LINUX_VECTOR_REGISTERS_H_
