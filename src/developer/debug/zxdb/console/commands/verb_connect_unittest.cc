// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <gmock/gmock.h>
#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/client/remote_api_test.h"
#include "src/developer/debug/zxdb/console/console_noninteractive.h"
#include "src/developer/debug/zxdb/console/mock_console.h"

namespace zxdb {
namespace {

class VerbConnect : public RemoteAPITest {
 protected:
  void SetUp() override {
    RemoteAPITest::SetUp();
    SetUpMockConnection();
    console = std::make_unique<MockConsole>(&session());
    console->Init();
  }

  void TearDown() override {
    console.reset();
    RemoteAPITest::TearDown();
  }

  // Complete the connection attempt without needing a listening agent.
  void ExpectReplacement(const char* command, bool expect_prompt) {
    console->ProcessInputLine(command, [&](OutputBuffer, std::vector<Err> errors) {
      EXPECT_EQ(errors.size(), 1u);
      loop().QuitNow();
    });
    if (expect_prompt) {
      EXPECT_TRUE(session().IsConnected());
      EXPECT_TRUE(console->SendModalReply("y"));
    } else {
      EXPECT_FALSE(console->SendModalReply("n"));
    }
    EXPECT_FALSE(session().IsConnected());
    ASSERT_TRUE(session().HasPendingConnection());
    loop().Run();
    EXPECT_FALSE(session().HasPendingConnection());
  }

  std::unique_ptr<MockConsole> console;
};

TEST_F(VerbConnect, DeclineThenConfirm) {
  InjectProcess(123);
  InjectProcess(456);
  console->ProcessInputLine("connect -u /dev/null/socket");
  EXPECT_THAT(console->output_buffer().AsString(),
              testing::HasSubstr(
                  "Disconnect from test-host on port 1234 and detach from 2 running processes?"));
  ASSERT_TRUE(console->SendModalReply("n"));
  EXPECT_THAT(console->output_buffer().AsString(),
              testing::HasSubstr("The current connection was kept."));
  EXPECT_TRUE(session().IsConnected());
  EXPECT_NE(nullptr, session().system().ProcessFromKoid(123));

  ExpectReplacement("connect -u /dev/null/socket", true);
  EXPECT_EQ(nullptr, session().system().ProcessFromKoid(123));
  EXPECT_EQ(nullptr, session().system().ProcessFromKoid(456));
}

TEST_F(VerbConnect, ForceSkipsPrompt) {
  InjectProcess(123);
  ExpectReplacement("connect -f -u /dev/null/socket", false);
}

TEST_F(VerbConnect, NoProcessesSkipsPrompt) {
  ExpectReplacement("connect -u /dev/null/socket", false);
}

TEST_F(RemoteAPITest, NoninteractiveConnectKeepsConnection) {
  SetUpMockConnection();
  ConsoleNoninteractive console(&session());
  console.Init();
  InjectProcess(123);

  Err result;
  console.ProcessInputLine(
      "connect -u /dev/null/socket",
      fxl::MakeRefCounted<ConsoleCommandContext>(&console, [&](const Err& err) { result = err; }));
  EXPECT_EQ(ErrType::kCanceled, result.type());
  EXPECT_THAT(result.msg(), testing::HasSubstr("The current connection was kept."));
  EXPECT_TRUE(session().IsConnected());
  EXPECT_TRUE(session().system().ProcessFromKoid(123));
}

}  // namespace
}  // namespace zxdb
