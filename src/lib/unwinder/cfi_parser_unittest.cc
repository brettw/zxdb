// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/lib/unwinder/cfi_parser.h"

#include <gtest/gtest.h>

namespace unwinder {
namespace {

TEST(CfiParser, Arm64ReturnAddressSigningRows) {
  // The target has 52-bit user addresses. Keep the address bits above bit 47.
  constexpr uint64_t kPC = 0x000a123456789abc;
  constexpr uint64_t kMask = 0x0070000000000000;
  constexpr uint64_t kSignedPC = kPC | 0xab50000000000000;
  const uint8_t instructions[] = {
      0x0c, 31,   0,              // CFA = SP.
      0x41, 0x2d,                 // At PC 1, LR is signed.
      0x0a,                       // Remember the signed state.
      0x41, 0x2d,                 // At PC 2, LR has been authenticated.
      0x41, 0x0b,                 // At PC 3, restore the signed state.
      0x41, 0x2d,                 // At PC 4, return to unsigned.
      0x41, 0x2c,                 // At PC 5, LR is signed with a PC diversifier.
      0x41, 0x2c,                 // At PC 6, LR has been authenticated.
      0x41, 0x2b, 1, 0,           // At PC 7, explicitly signed with SP.
      0x2b, 1,    0,              // Setting the same state again keeps LR signed.
      0x41, 0x2b, 0, 0,           // At PC 8, explicitly unsigned.
      0x41, 0x2b, 2, 0xbf, 0x7f,  // At PC 9, signed with SP and PC, offset -65.
      0x41, 0x2c,                 // At PC 10, toggle SP+PC signing off.
  };
  const auto begin = reinterpret_cast<uintptr_t>(instructions);
  LocalMemory memory;
  Registers current(Registers::Arch::kArm64);
  current.SetSP(0x1000);
  current.SetReturnAddress(kSignedPC);
  for (uint64_t mask : {uint64_t{0}, kMask}) {
    current.set_arm64_code_mask(mask);
    for (unsigned row = 0; row < 11; ++row) {
      SCOPED_TRACE(row);
      CfiParser parser(current.arch(), Module::AddressSize::k64Bit, 1, -8);
      auto err = parser.ParseInstructions(&memory, begin, begin + sizeof(instructions), row);
      ASSERT_TRUE(err.ok()) << err.msg();
      Registers caller(current.arch());
      err = parser.Step(&memory, RegisterID::kArm64_lr, current, caller);
      ASSERT_TRUE(err.ok()) << err.msg();
      uint64_t pc;
      ASSERT_TRUE(caller.GetPC(pc).ok());
      EXPECT_EQ(mask && row % 2 ? kPC : kSignedPC, pc);
    }
  }
}

TEST(CfiParser, InvalidArm64SigningOperands) {
  const uint8_t instructions[] = {0x2b, 2, 0xbf, 0x7f};
  const auto begin = reinterpret_cast<uintptr_t>(instructions);
  LocalMemory memory;
  CfiParser parser(Registers::Arch::kArm64, Module::AddressSize::k64Bit, 1, -8);
  for (size_t length = 1; length < sizeof(instructions); ++length)
    EXPECT_TRUE(parser.ParseInstructions(&memory, begin, begin + length, 0).has_err());

  const uint8_t reserved[] = {0x2b, 3, 0};
  const auto reserved_begin = reinterpret_cast<uintptr_t>(reserved);
  EXPECT_TRUE(
      parser.ParseInstructions(&memory, reserved_begin, reserved_begin + sizeof(reserved), 0)
          .has_err());
}

}  // namespace
}  // namespace unwinder
