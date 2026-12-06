// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_vector_registers.h"

#include <elf.h>
#include <sys/ptrace.h>
#include <sys/uio.h>

#include <algorithm>
#include <bit>
#include <cstring>

#if defined(__x86_64__)
#include <cpuid.h>
#elif defined(__aarch64__)
#include <sys/auxv.h>

#include <asm/hwcap.h>
#endif

#include "src/developer/debug/shared/arch_x86.h"
#include "src/lib/fxl/strings/string_printf.h"

namespace debug_agent::linux {
namespace {

static_assert(std::endian::native == std::endian::little,
              "Linux vector register decoding requires a little-endian target.");

using ID = debug::RegisterID;
using debug::Status;

ID Indexed(ID first, int i) { return static_cast<ID>(std::to_underlying(first) + i); }

template <typename T>
T Load(const std::vector<uint8_t>& bytes, size_t offset) {
  T v;
  memcpy(&v, bytes.data() + offset, sizeof(v));
  return v;
}
template <typename T>
void Put(std::vector<uint8_t>& bytes, size_t offset, T v) {
  memcpy(bytes.data() + offset, &v, sizeof(v));
}

constexpr size_t kFxsaveSize = 512;
// Linux's user_xstateregs stores the enabled features in FXSAVE's software-reserved area.
constexpr size_t kXfeatures = 464;
constexpr size_t kXstateBv = 512;
constexpr size_t kXcompBv = 520;
enum Xfeature : uint64_t {
  kX87 = 1 << 0,
  kSse = 1 << 1,
  kYmm = 1 << 2,
  kOpmask = 1 << 5,
  kZmmHi256 = 1 << 6,
  kHi16Zmm = 1 << 7,
};
constexpr uint64_t kLegacy = kX87 | kSse;
constexpr uint64_t kAvx512 = kOpmask | kZmmHi256 | kHi16Zmm;
constexpr size_t kXstateStart = 576;
constexpr size_t kSveHeader = 16;
constexpr size_t kFpsimdSize = 528;
constexpr size_t kMaxRegsetSize = 1 << 20;
// Older glibc elf.h headers lack NT_ARM_SSVE.
constexpr int kStreamingSve = 0x40b;

size_t SveFpsr(size_t vl) {
  // The 32 Z registers are followed by 16 predicates and FFR. FPSR is 16-byte aligned.
  return (kSveHeader + 32 * vl + 17 * (vl / 8) + 15) & ~size_t{15};
}

using BytesResult = debug::Result<std::vector<uint8_t>, Status>;
BytesResult ReadNote(int tid, int note, size_t size) {
  if (size == 0 || size > kMaxRegsetSize)
    return Status("Invalid ptrace regset size.");
  std::vector<uint8_t> bytes(size);
  iovec io{bytes.data(), bytes.size()};
  if (ptrace(PTRACE_GETREGSET, tid, note, &io) == -1)
    return debug::ErrnoStatus(errno);
  if (io.iov_len > size)
    return Status("Invalid ptrace regset length.");
  bytes.resize(io.iov_len);
  return bytes;
}

bool Unsupported(const Status& status) {
  return status.type() == Status::kNotSupported || status.platform_error() == EINVAL ||
         status.platform_error() == EIO || status.platform_error() == ENODEV;
}

}  // namespace

VectorRegset::Result VectorRegset::Read(int tid, debug::Arch arch) {
#if defined(__x86_64__)
  if (arch == debug::Arch::kX64) {
    unsigned a, b, c, d;
    if (__get_cpuid_count(0xd, 0, &a, &b, &c, &d) && c >= kXstateStart) {
      auto bytes = ReadNote(tid, NT_X86_XSTATE, c);
      if (bytes.ok()) {
        auto offset = [](unsigned component) -> size_t {
          unsigned size, offset, flags, unused;
          __cpuid_count(0xd, component, size, offset, flags, unused);
          return size ? offset : 0;
        };
        return FromX86(NT_X86_XSTATE, bytes.take_value(),
                       {offset(2), offset(5), offset(6), offset(7)});
      }
      if (!Unsupported(bytes.err()))
        return bytes.err();
    }
    auto bytes = ReadNote(tid, NT_PRFPREG, kFxsaveSize);
    if (!bytes)
      return bytes.err();
    return FromX86(NT_PRFPREG, bytes.take_value(), {});
  }
#endif
  if (arch == debug::Arch::kArm64) {
    for (int note : {kStreamingSve, NT_ARM_SVE}) {
      auto header = ReadNote(tid, note, kSveHeader);
      if (!header) {
        if (Unsupported(header.err()))
          continue;
        return header.err();
      }
      if (header.value().size() != kSveHeader)
        return Status("Short SVE header.");
      if (note == kStreamingSve && !(Load<uint16_t>(header.value(), 12) & 1))
        continue;  // Inactive streaming state. Read the non-streaming registers.
      auto bytes = ReadNote(tid, note, Load<uint32_t>(header.value(), 0));
      if (!bytes)
        return bytes.err();
      bool streaming_ffr = false;
#if defined(__aarch64__) && defined(HWCAP2_SME_FA64)
      streaming_ffr = getauxval(AT_HWCAP2) & HWCAP2_SME_FA64;
#endif
      return FromArm64(note, bytes.take_value(), streaming_ffr);
    }
    auto bytes = ReadNote(tid, NT_PRFPREG, kFpsimdSize);
    if (!bytes)
      return bytes.err();
    return FromArm64(NT_PRFPREG, bytes.take_value());
  }
  return Status("Unsupported Linux vector register architecture.");
}

VectorRegset::WriteRequest VectorRegset::ChangesFrom(const VectorRegset& previous) const {
  if (bytes_ == previous.bytes_)
    return {note_, {}};
  // Writing NT_ARM_SVE reapplies VL and can cancel a deferred VL change on exec.
  // FPSIMD writes avoid this when both snapshots are in non-streaming FPSIMD mode.
  // A rollback from full SVE needs the SVE header to restore the original mode.
  if (note_ == NT_ARM_SVE && !(Load<uint16_t>(bytes_, 12) & 1) &&
      !(Load<uint16_t>(previous.bytes_, 12) & 1))
    return {NT_PRFPREG, std::span(bytes_).subspan(kSveHeader, kFpsimdSize)};
  return {note_, bytes_};
}

Status VectorRegset::Store(int tid, const VectorRegset& previous) const {
  auto [note, payload] = ChangesFrom(previous);
  if (payload.empty())
    return {};
  iovec io{const_cast<uint8_t*>(payload.data()), payload.size()};
  if (ptrace(PTRACE_SETREGSET, tid, note, &io) == -1)
    return debug::ErrnoStatus(errno);
  if (io.iov_len != payload.size())
    return Status("Short ptrace regset write.");
  return {};
}

void VectorRegset::Add(ID id, size_t offset, size_t size, uint64_t feature) {
  fields_.push_back({id, {{offset, size, feature}}});
}

VectorRegset::Result VectorRegset::FromX86(int note, std::vector<uint8_t> bytes, XsaveOffsets off) {
  if (note != NT_PRFPREG && note != NT_X86_XSTATE)
    return Status("Unknown x86 vector regset.");
  bool xsave = note == NT_X86_XSTATE;
  if (bytes.size() < (xsave ? kXstateStart : kFxsaveSize))
    return Status("Short x86 vector regset.");

  // Linux exports the standard user XSAVE format, even on kernels using XSAVES internally.
  // The software word at 464 describes enabled state. XSTATE_BV describes non-initial state.
  uint64_t enabled = xsave ? Load<uint64_t>(bytes, kXfeatures) : kLegacy;
  uint64_t active = xsave ? Load<uint64_t>(bytes, kXstateBv) : kLegacy;
  if ((enabled & kLegacy) != kLegacy || (xsave && Load<uint64_t>(bytes, kXcompBv) != 0))
    return Status("Invalid Linux XSAVE header.");
  bool avx = enabled & kYmm;
  bool avx512 = (enabled & kAvx512) == kAvx512;
  if ((enabled & kAvx512) && (!avx || !avx512))
    return Status("Incomplete AVX-512 feature mask.");
  auto component = [&](size_t offset, size_t size, uint64_t bit) {
    if (offset < kXstateStart || offset > bytes.size() || size > bytes.size() - offset)
      return false;
    if (!(active & bit))
      std::fill_n(bytes.begin() + offset, size, 0);
    return true;
  };
  if ((avx && !component(off.ymm, 256, kYmm)) ||
      (avx512 &&
       (!component(off.opmask, 64, kOpmask) || !component(off.zmm_hi256, 512, kZmmHi256) ||
        !component(off.hi16_zmm, 1024, kHi16Zmm))))
    return Status("Truncated XSAVE vector component.");
  if (!(active & kSse))
    std::fill_n(bytes.begin() + 160, 256, 0);
  if (!(active & kX87)) {
    Put<uint16_t>(bytes, 0, 0x037f);
    Put<uint16_t>(bytes, 2, 0);
    bytes[4] = 0;
    std::fill(bytes.begin() + 6, bytes.begin() + 24, 0);
    for (int i = 0; i < 8; ++i)
      std::fill_n(bytes.begin() + 32 + i * 16, 10, 0);
  }
  if (!(active & (kSse | kYmm)))
    Put<uint32_t>(bytes, 24, 0x1f80);

  VectorRegset result(note, std::move(bytes));
  result.Add(ID::kX64_fcw, 0, 2, kX87);
  result.Add(ID::kX64_fsw, 2, 2, kX87);
  result.Add(ID::kX64_ftw, 4, 1, kX87);
  result.Add(ID::kX64_fop, 6, 2, kX87);
  result.Add(ID::kX64_fip, 8, 8, kX87);
  result.Add(ID::kX64_fdp, 16, 8, kX87);
  for (int i = 0; i < 8; ++i)
    result.Add(Indexed(ID::kX64_st0, i), 32 + i * 16, 16, kX87);
  result.Add(ID::kX64_mxcsr, 24, 4, kSse);
  for (int i = 0; i < 16; ++i) {
    result.Add(Indexed(ID::kX64_zmm0, i), 160 + i * 16, 16, kSse);
    auto& lanes = result.fields_.back().pieces;
    if (avx)
      lanes.push_back({off.ymm + i * 16, 16, kYmm});
    if (avx512)
      lanes.push_back({off.zmm_hi256 + i * 32, 32, kZmmHi256});
  }
  if (avx512) {
    for (int i = 0; i < 16; ++i)
      result.Add(Indexed(ID::kX64_zmm16, i), off.hi16_zmm + i * 64, 64, kHi16Zmm);
    for (int i = 0; i < 8; ++i)
      result.Add(Indexed(ID::kX64_k0, i), off.opmask + i * 8, 8, kOpmask);
  }
  return result;
}

VectorRegset::Result VectorRegset::FromArm64(int note, std::vector<uint8_t> bytes,
                                             bool streaming_ffr) {
  bool sve = note == NT_ARM_SVE || note == kStreamingSve;
  if (!sve && note != NT_PRFPREG)
    return Status("Unknown arm64 vector regset.");
  size_t vl = 0;
  bool full = false;
  if (sve) {
    if (bytes.size() < kSveHeader)
      return Status("Short SVE header.");
    vl = Load<uint16_t>(bytes, 8);
    size_t size = Load<uint32_t>(bytes, 0);
    if (!vl || vl % 16 || vl > Load<uint16_t>(bytes, 10) || size > bytes.size() ||
        size > Load<uint32_t>(bytes, 4) || size < kSveHeader)
      return Status("Invalid SVE header.");
    bytes.resize(size);
    full = Load<uint16_t>(bytes, 12) & 1;
    if (note == kStreamingSve && !full)
      return Status("Streaming SVE registers are inactive.");
  }
  size_t start = sve ? kSveHeader : 0;
  size_t fpsr = full ? SveFpsr(vl) : start + 512;
  if (bytes.size() < (full ? fpsr + 16 : start + kFpsimdSize))
    return Status("Short arm64 vector regset.");
  VectorRegset result(note, std::move(bytes));
  result.vl_ = vl;
  result.Add(ID::kARMv8_fpsr, fpsr, 4);
  result.Add(ID::kARMv8_fpcr, fpsr + 4, 4);
  for (int i = 0; i < 32; ++i) {
    size_t low = start + i * (full ? vl : 16);
    result.Add(Indexed(ID::kARMv8_v0, i), low, 16);
    if (sve) {
      result.Add(Indexed(ID::kARMv8_z0, i), low, full ? vl : 16);
      if (!full && vl > 16)
        result.fields_.back().pieces.push_back({kZero, vl - 16});
    }
  }
  if (sve) {
    size_t predicates = start + 32 * vl;
    for (int i = 0; i < 16; ++i)
      result.Add(Indexed(ID::kARMv8_p0, i), full ? predicates + i * (vl / 8) : kZero, vl / 8);
    if (note != kStreamingSve || streaming_ffr)
      result.Add(ID::kARMv8_ffr, full ? predicates + 16 * (vl / 8) : kZero, vl / 8);
  }
  return result;
}

Status VectorRegset::PromoteSve() {
  // Preserve the header flags, V registers and FP controls when the first scalable write
  // makes the thread's full SVE state live. Inactive lanes and predicates start at zero.
  size_t fpsr = SveFpsr(vl_);
  if (bytes_.size() != kSveHeader + kFpsimdSize)
    return Status("Unknown FPSIMD layout in SVE regset.");
  std::vector<uint8_t> full(fpsr + 16);
  std::copy_n(bytes_.begin(), kSveHeader, full.begin());
  Put<uint32_t>(full, 0, full.size());
  Put<uint16_t>(full, 12, Load<uint16_t>(full, 12) | 1);
  for (int i = 0; i < 32; ++i)
    memcpy(full.data() + kSveHeader + i * vl_, bytes_.data() + kSveHeader + i * 16, 16);
  memcpy(full.data() + fpsr, bytes_.data() + kSveHeader + 512, 8);
  auto promoted = FromArm64(note_, std::move(full));
  if (!promoted)
    return promoted.err();
  *this = promoted.take_value();
  return {};
}

void VectorRegset::Append(debug::RegisterCategory category,
                          std::vector<debug::RegisterValue>& out) const {
  if (vl_ && category == debug::RegisterCategory::kVector)
    out.emplace_back(ID::kARMv8_vg, static_cast<uint64_t>(vl_ / 8));
  for (const auto& field : fields_) {
    if (debug::RegisterIDToCategory(field.id) != category)
      continue;
    std::vector<uint8_t> value;
    for (const auto& piece : field.pieces) {
      if (piece.offset == kZero)
        value.resize(value.size() + piece.size);
      else
        value.insert(value.end(), bytes_.begin() + piece.offset,
                     bytes_.begin() + piece.offset + piece.size);
    }
    out.emplace_back(field.id, std::move(value));
  }
}

Status VectorRegset::Set(const debug::RegisterValue& value) {
  const auto* info = debug::InfoForRegister(value.id);
  if (!info)
    return Status("Unknown register.");
  auto field = std::ranges::find(fields_, value.id, &Field::id);
  bool alias = field == fields_.end();
  if (alias) {
    ID storage = info->canonical_id;
    if (debug::IsMmxRegister(value.id))
      storage = Indexed(ID::kX64_st0, debug::MmxStackIndex(value.id, Load<uint16_t>(bytes_, 2)));
    field = std::ranges::find(fields_, storage, &Field::id);
  }
  if (field == fields_.end())
    return Status("Register unavailable for this thread: " + info->name);
  size_t capacity = 0;
  for (const auto& p : field->pieces)
    capacity += p.size;
  size_t width = alias ? info->bits / 8 : capacity;
  if (width > capacity)
    return Status("Register unavailable for this thread: " + info->name);
  if (width != value.data.size())
    return Status(
        fxl::StringPrintf("The %s register needs a %zu-byte value.", info->name.c_str(), width));
  if (value.id == ID::kX64_mxcsr) {
    uint32_t mask = Load<uint32_t>(bytes_, 28);
    if (value.GetValue() & ~(mask ? mask : 0xffbfu))
      return Status("MXCSR contains reserved bits.");
  }
  // In an FPSIMD snapshot a Z field has an implicit zero suffix, and each predicate
  // consists entirely of implicit zeros. Check before changing the stored low lanes.
  const Piece& last = field->pieces.back();
  if (last.offset == kZero && std::ranges::any_of(std::span(value.data).last(last.size),
                                                  [](uint8_t b) { return b != 0; })) {
    if (Status status = PromoteSve(); status.has_error())
      return status;
    return Set(value);
  }
  size_t written = 0;
  uint64_t modified = 0;
  // x87 values have ten significant bytes in a sixteen-byte protocol slot.
  if (value.id >= ID::kX64_st0 && value.id <= ID::kX64_st7)
    width = 10;
  for (const auto& p : field->pieces) {
    size_t n = std::min(width - written, p.size);
    if (p.offset != kZero) {
      memcpy(bytes_.data() + p.offset, value.data.data() + written, n);
      modified |= p.feature;
    }
    written += n;
    if (written == width)
      break;
  }
  if (note_ == NT_X86_XSTATE)
    Put(bytes_, kXstateBv, Load<uint64_t>(bytes_, kXstateBv) | modified);
  return {};
}

}  // namespace debug_agent::linux
