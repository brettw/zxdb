// Copyright 2026 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/client/call_function_thread_controller_arm64.h"

#include "src/developer/debug/zxdb/client/mock_frame.h"
#include "src/developer/debug/zxdb/client/process.h"
#include "src/developer/debug/zxdb/client/thread.h"
#include "src/developer/debug/zxdb/client/thread_controller_test.h"

namespace zxdb {
namespace {

class Arm64FunctionCall : public ThreadControllerTest {
  debug::Arch GetArch() const override { return debug::Arch::kArm64; }
};

TEST_F(Arm64FunctionCall, RestoreSveRegisters) {
  using ID = debug::RegisterID;
  constexpr uint64_t pc = 0x1000;
  constexpr uint64_t sp = 0x4000;
  std::vector<debug::RegisterValue> general = {
      {ID::kARMv8_sp, sp}, {ID::kARMv8_pc, pc}, {ID::kARMv8_lr, pc + 4}};
  std::vector<debug::RegisterValue> vectors = {{ID::kARMv8_z0, std::vector<uint8_t>(48, 0x55)},
                                               {ID::kARMv8_p0, std::vector<uint8_t>(6, 0xaa)}};
  auto expected = general;
  expected.insert(expected.end(), vectors.begin(), vectors.end());
  general.emplace_back(ID::kARMv8_tpidr, uint64_t{42});
  vectors.emplace_back(ID::kARMv8_vg, uint64_t{6});
  mock_remote_api()->SetRegisterCategory(debug::RegisterCategory::kGeneral, general);
  mock_remote_api()->SetRegisterCategory(debug::RegisterCategory::kVector, vectors);

  debug_ipc::NotifyException stop;
  stop.type = debug_ipc::ExceptionType::kSingleStep;
  stop.thread.id = {process()->GetKoid(), thread()->GetKoid()};
  stop.thread.state = debug_ipc::ThreadRecord::State::kBlocked;
  stop.thread.stack_amount = debug_ipc::ThreadRecord::StackAmount::kFull;
  stop.thread.frames.emplace_back(pc, sp, sp + 16);
  InjectException(stop);

  bool completed = false;
  auto controller = std::make_unique<CallFunctionThreadControllerArm64>(
      AddressRanges(AddressRange(0x2000, 0x2010)), std::vector<ExprValue>{},
      [&](ErrOrValue) { completed = true; });
  thread()->ContinueWith(std::move(controller),
                         [](const Err& err) { EXPECT_FALSE(err.has_error()); });
  loop().RunUntilNoTasks();
  ASSERT_EQ(pc, mock_remote_api()->last_breakpoint_address());
  EXPECT_FALSE(completed);

  stop.type = debug_ipc::ExceptionType::kSoftwareBreakpoint;
  stop.hit_breakpoints.push_back(
      {.id = static_cast<uint32_t>(mock_remote_api()->last_breakpoint_id()), .hit_count = 1});
  InjectException(stop);
  loop().RunUntilNoTasks();
  EXPECT_TRUE(completed);
  EXPECT_EQ(expected, mock_remote_api()->last_write_registers().registers);
}

TEST_F(Arm64FunctionCall, VectorReadFailureAbortsCall) {
  std::vector<std::unique_ptr<Frame>> frames;
  // MockFrame supplies general registers and reports an error for the vector category.
  frames.push_back(std::make_unique<MockFrame>(
      &session(), thread(), Location(Location::State::kAddress, 0x1000), 0x4000));
  InjectExceptionWithStack(process()->GetKoid(), thread()->GetKoid(),
                           debug_ipc::ExceptionType::kSingleStep, std::move(frames), true);
  CallFunctionThreadControllerArm64 controller(AddressRanges(AddressRange(0x2000, 0x2010)), {}, {});
  std::optional<Err> result;
  controller.InitWithThread(thread(), [&](const Err& err) { result = err; });
  loop().RunUntilNoTasks();
  ASSERT_TRUE(result);
  EXPECT_EQ("Register category unavailable from mock.", result->msg());
  EXPECT_TRUE(mock_remote_api()->last_write_registers().registers.empty());
  EXPECT_EQ(0x1000u, thread()->GetStack()[0]->GetAddress());
}

}  // namespace
}  // namespace zxdb
