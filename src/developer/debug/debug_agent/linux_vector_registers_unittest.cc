// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_vector_registers.h"

#include <elf.h>

#include <gtest/gtest.h>

namespace debug_agent::linux {
namespace {

using ID = debug::RegisterID;

template <typename T>
void Put(std::vector<uint8_t>& bytes, size_t offset, T v) {
  memcpy(bytes.data() + offset, &v, sizeof(v));
}

std::vector<uint8_t> Value(const VectorRegset& regs, ID id) {
  std::vector<debug::RegisterValue> values;
  regs.Append(debug::RegisterIDToCategory(id), values);
  auto match = debug::GetRegisterData(values, id);
  return {match.begin(), match.end()};
}

TEST(LinuxVectorRegset, FxsaveAndAvx) {
  auto legacy = VectorRegset::FromX86(NT_PRFPREG, std::vector<uint8_t>(512), {});
  ASSERT_TRUE(legacy);
  EXPECT_EQ(16u, Value(legacy.value(), ID::kX64_xmm15).size());
  EXPECT_TRUE(Value(legacy.value(), ID::kX64_ymm15).empty());
  EXPECT_FALSE(legacy.value().Set({ID::kX64_ymm0, std::vector<uint8_t>(32)}).ok());

  std::vector<uint8_t> sse(576);
  Put<uint64_t>(sse, 464, 3);
  auto initial = VectorRegset::FromX86(NT_X86_XSTATE, sse, {});
  ASSERT_TRUE(initial);
  EXPECT_EQ(16u, Value(initial.value(), ID::kX64_xmm15).size());
  EXPECT_EQ((std::vector<uint8_t>{0x80, 0x1f, 0, 0}), Value(initial.value(), ID::kX64_mxcsr));
  Put<uint64_t>(sse, 520, uint64_t{1} << 63);
  EXPECT_FALSE(VectorRegset::FromX86(NT_X86_XSTATE, sse, {}));

  std::vector<uint8_t> image(832, 0);
  Put<uint64_t>(image, 464, 7);
  Put<uint64_t>(image, 512, 2);
  image[160] = 17;
  image[576] = 99;  // Inactive YMM high half.
  auto regs = VectorRegset::FromX86(NT_X86_XSTATE, image, {.ymm = 576});
  ASSERT_TRUE(regs);
  auto ymm = Value(regs.value(), ID::kX64_ymm0);
  ASSERT_EQ(32u, ymm.size());
  EXPECT_EQ(17, ymm[0]);
  EXPECT_EQ(0, ymm[16]);
  EXPECT_TRUE(regs.value().Set({ID::kX64_ymm0, std::vector<uint8_t>(32, 11)}).ok());
  EXPECT_EQ(6, regs.value().bytes()[512]);
  EXPECT_EQ(11, regs.value().bytes()[576]);
  EXPECT_TRUE(regs.value().Set({ID::kX64_xmm0, std::vector<uint8_t>(16, 9)}).ok());
  EXPECT_EQ(11, regs.value().bytes()[576]);
  EXPECT_FALSE(regs.value().Set({ID::kX64_mxcsr, uint32_t{0xffffffff}}).ok());

  image.pop_back();
  EXPECT_FALSE(VectorRegset::FromX86(NT_X86_XSTATE, image, {.ymm = 576}));
}

TEST(LinuxVectorRegset, MmxUsesPhysicalRegisterNumbers) {
  std::vector<uint8_t> image(512);
  for (unsigned slot = 0; slot < 8; ++slot)
    std::fill_n(image.begin() + 32 + slot * 16, 16, slot + 1);
  for (unsigned top = 0; top < 8; ++top) {
    auto regs = VectorRegset::FromX86(NT_PRFPREG, image, {});
    ASSERT_TRUE(regs);
    // Set TOP after decoding so reads and subsequent writes must use the current FSW.
    ASSERT_TRUE(regs.value().Set({ID::kX64_fsw, static_cast<uint16_t>(top << 11)}).ok());
    auto expected = regs.value().bytes();
    for (unsigned slot = 0; slot < 8; ++slot) {
      auto mm = static_cast<ID>(std::to_underlying(ID::kX64_mm0) + (top + slot) % 8);
      EXPECT_EQ(std::vector<uint8_t>(8, slot + 1), Value(regs.value(), mm));
      ASSERT_TRUE(regs.value().Set({mm, std::vector<uint8_t>(8, slot + 10)}).ok());
      std::fill_n(expected.begin() + 32 + slot * 16, 8, slot + 10);
      EXPECT_EQ(expected, regs.value().bytes());
    }
  }
}

TEST(LinuxVectorRegset, Avx512) {
  // Supply non-adjacent component offsets. The opmask and ZMM components need not
  // immediately follow YMM on a CPU that supports additional XSAVE features.
  VectorRegset::XsaveOffsets offsets{576, 1088, 1152, 1664};
  std::vector<uint8_t> bytes(3008, 0);
  Put<uint64_t>(bytes, 464, 0x2e7);
  Put<uint64_t>(bytes, 512, 0x2e7);
  bytes[160 + 15 * 16] = 1;
  bytes[576 + 15 * 16] = 2;
  bytes[1152 + 15 * 32] = 3;
  bytes[1664 + 15 * 64 + 63] = 4;
  bytes[1088 + 7 * 8] = 5;
  bytes.back() = 6;
  auto regs = VectorRegset::FromX86(NT_X86_XSTATE, bytes, offsets);
  ASSERT_TRUE(regs);
  auto z15 = Value(regs.value(), ID::kX64_zmm15);
  ASSERT_EQ(64u, z15.size());
  EXPECT_EQ(1, z15[0]);
  EXPECT_EQ(2, z15[16]);
  EXPECT_EQ(3, z15[32]);
  EXPECT_EQ(4, Value(regs.value(), ID::kX64_zmm31).back());
  EXPECT_EQ(5, Value(regs.value(), ID::kX64_k7).front());
  EXPECT_TRUE(regs.value().Set({ID::kX64_ymm31, std::vector<uint8_t>(32, 9)}).ok());
  EXPECT_EQ(9, regs.value().bytes()[1664 + 15 * 64 + 31]);
  EXPECT_EQ(4, regs.value().bytes()[1664 + 15 * 64 + 63]);
  EXPECT_EQ(6, regs.value().bytes().back());
  EXPECT_TRUE(regs.value().Set({ID::kX64_k7, uint64_t{0xff00}}).ok());
  EXPECT_EQ(0xff, regs.value().bytes()[1088 + 7 * 8 + 1]);
}

std::vector<uint8_t> SveImage(uint16_t vl, bool full) {
  size_t fpsr = (16 + 32 * vl + 17 * (vl / 8) + 15) & ~size_t{15};
  std::vector<uint8_t> bytes(full ? fpsr + 16 : 544);
  Put<uint32_t>(bytes, 0, bytes.size());
  Put<uint32_t>(bytes, 4, fpsr + 16);
  Put<uint16_t>(bytes, 8, vl);
  Put<uint16_t>(bytes, 10, vl);
  Put<uint16_t>(bytes, 12, full ? 3 : 2);  // Preserve the VL inheritance flag.
  return bytes;
}

TEST(LinuxVectorRegset, Arm64Fpsimd) {
  std::vector<uint8_t> bytes(528);
  bytes[31 * 16 + 15] = 7;
  bytes[512] = 8;
  bytes[516] = 9;
  auto regs = VectorRegset::FromArm64(NT_PRFPREG, bytes);
  ASSERT_TRUE(regs);
  EXPECT_EQ(7, Value(regs.value(), ID::kARMv8_v31).back());
  EXPECT_EQ(8, Value(regs.value(), ID::kARMv8_fpsr).front());
  EXPECT_EQ(9, Value(regs.value(), ID::kARMv8_fpcr).front());
  EXPECT_TRUE(Value(regs.value(), ID::kARMv8_z0).empty());
  EXPECT_FALSE(regs.value().Set({ID::kARMv8_z0, std::vector<uint8_t>(16)}).ok());
  EXPECT_TRUE(regs.value().Set({ID::kARMv8_d31, uint64_t{12}}).ok());
  EXPECT_EQ(12, regs.value().bytes()[31 * 16]);
  EXPECT_EQ(7, regs.value().bytes()[31 * 16 + 15]);
}

TEST(LinuxVectorRegset, Arm64Sve) {
  for (uint16_t vl : {16, 48, 256}) {
    auto bytes = SveImage(vl, true);
    size_t p0 = 16 + 32 * vl;
    bytes[16 + 31 * vl + vl - 1] = 0xfa;
    bytes[p0 + 16 * (vl / 8)] = 0xef;
    bytes[bytes.size() - 16] = 0x23;
    auto regs = VectorRegset::FromArm64(NT_ARM_SVE, bytes);
    ASSERT_TRUE(regs);
    EXPECT_EQ(vl / 8, Value(regs.value(), ID::kARMv8_vg)[0]);
    auto z31 = Value(regs.value(), ID::kARMv8_z31);
    ASSERT_EQ(vl, z31.size());
    EXPECT_EQ(0xfa, z31.back());
    EXPECT_EQ(16u, Value(regs.value(), ID::kARMv8_v31).size());
    EXPECT_EQ(0xef, Value(regs.value(), ID::kARMv8_ffr).front());
    EXPECT_EQ(0x23, Value(regs.value(), ID::kARMv8_fpsr).front());
    EXPECT_TRUE(regs.value().Set({ID::kARMv8_p15, std::vector<uint8_t>(vl / 8, 4)}).ok());
    EXPECT_EQ(4, regs.value().bytes()[p0 + 16 * (vl / 8) - 1]);
    EXPECT_EQ(0xef, regs.value().bytes()[p0 + 16 * (vl / 8)]);
    EXPECT_FALSE(regs.value().Set({ID::kARMv8_vg, uint64_t{4}}).ok());
    bytes.pop_back();
    EXPECT_FALSE(VectorRegset::FromArm64(NT_ARM_SVE, bytes));
  }
  // Linux UAPI offsets for VQ=3. Check the layout independently of the fixture builder.
  auto image = SveImage(48, true);
  ASSERT_EQ(1680u, image.size());
  image[1504] = 1;
  image[1642] = 2;
  image[1648] = 3;
  image[1664] = 4;
  auto regs = VectorRegset::FromArm64(NT_ARM_SVE, image);
  ASSERT_TRUE(regs);
  EXPECT_EQ(1, Value(regs.value(), ID::kARMv8_z31).front());
  EXPECT_EQ(2, Value(regs.value(), ID::kARMv8_p15).front());
  EXPECT_EQ(3, Value(regs.value(), ID::kARMv8_ffr).front());
  EXPECT_EQ(4, Value(regs.value(), ID::kARMv8_fpsr).front());
}

TEST(LinuxVectorRegset, Arm64InactiveSve) {
  auto bytes = SveImage(32, false);
  bytes[16 + 31 * 16] = 0xab;
  bytes[16 + 516] = 0x40;
  auto regs = VectorRegset::FromArm64(NT_ARM_SVE, bytes);
  ASSERT_TRUE(regs);
  auto z = Value(regs.value(), ID::kARMv8_z31);
  ASSERT_EQ(32u, z.size());
  EXPECT_EQ(0xab, z.front());
  EXPECT_EQ(0, z[16]);
  EXPECT_EQ(std::vector<uint8_t>(4), Value(regs.value(), ID::kARMv8_ffr));
  const auto original = regs.value();
  ASSERT_TRUE(regs.value().Set({ID::kARMv8_z31, z}).ok());
  ASSERT_TRUE(regs.value().Set({ID::kARMv8_p0, std::vector<uint8_t>(4)}).ok());
  ASSERT_TRUE(regs.value().Set({ID::kARMv8_ffr, std::vector<uint8_t>(4)}).ok());
  EXPECT_TRUE(regs.value().ChangesFrom(original).payload.empty());
  auto low_only = z;
  low_only[1] = 9;
  ASSERT_TRUE(regs.value().Set({ID::kARMv8_z31, low_only}).ok());
  auto fpsimd = regs.value().ChangesFrom(original);
  EXPECT_EQ(NT_PRFPREG, fpsimd.note);
  ASSERT_EQ(528u, fpsimd.payload.size());
  EXPECT_EQ(9, fpsimd.payload[31 * 16 + 1]);
  EXPECT_EQ(0x40, fpsimd.payload[516]);
  EXPECT_TRUE(regs.value().Set({ID::kARMv8_v1, std::vector<uint8_t>(16, 7)}).ok());
  EXPECT_EQ(2, regs.value().bytes()[12]);
  EXPECT_TRUE(regs.value().Set({ID::kARMv8_z2, std::vector<uint8_t>(32, 6)}).ok());
  EXPECT_EQ(3, regs.value().bytes()[12]);
  EXPECT_EQ(low_only, Value(regs.value(), ID::kARMv8_z31));
  EXPECT_EQ(NT_ARM_SVE, regs.value().ChangesFrom(original).note);
  // Rollback of the promotion restores the header as well as the data.
  auto rollback = original.ChangesFrom(regs.value());
  EXPECT_EQ(NT_ARM_SVE, rollback.note);
  EXPECT_TRUE(std::ranges::equal(bytes, rollback.payload));
  EXPECT_EQ(7, Value(regs.value(), ID::kARMv8_z1)[15]);
  EXPECT_EQ(0, Value(regs.value(), ID::kARMv8_z1)[16]);
  EXPECT_EQ(6, Value(regs.value(), ID::kARMv8_z2).back());
  EXPECT_EQ(0x40, Value(regs.value(), ID::kARMv8_fpcr).front());
}

TEST(LinuxVectorRegset, Arm64StreamingSve) {
  constexpr int kStreamingSve = 0x40b;
  auto bytes = SveImage(64, true);
  auto regs = VectorRegset::FromArm64(kStreamingSve, bytes);
  ASSERT_TRUE(regs);
  EXPECT_EQ(64u, Value(regs.value(), ID::kARMv8_z31).size());
  EXPECT_EQ(8u, Value(regs.value(), ID::kARMv8_p15).size());
  EXPECT_TRUE(Value(regs.value(), ID::kARMv8_ffr).empty());
  EXPECT_FALSE(regs.value().Set({ID::kARMv8_ffr, uint64_t{1}}).ok());
  auto fa64 = VectorRegset::FromArm64(kStreamingSve, bytes, true);
  ASSERT_TRUE(fa64);
  EXPECT_TRUE(fa64.value().Set({ID::kARMv8_ffr, uint64_t{1}}).ok());
  EXPECT_EQ(1, Value(fa64.value(), ID::kARMv8_ffr).front());
  EXPECT_FALSE(VectorRegset::FromArm64(kStreamingSve, SveImage(64, false)));
}

}  // namespace
}  // namespace debug_agent::linux
