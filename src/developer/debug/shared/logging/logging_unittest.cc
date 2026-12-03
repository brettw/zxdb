// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/shared/logging/logging.h"

#include <thread>

#include "src/developer/debug/shared/test_with_loop.h"

namespace debug {
namespace {

using Logging = TestWithLoop;

TEST_F(Logging, WorkerDispatch) {
  struct Backend : LogBackend {
    void WriteLog(LogSeverity severity, const FileLineFunction& location,
                  std::string message) override {
      EXPECT_EQ(owner, std::this_thread::get_id());
      if (severity == LogSeverity::kWarn) {
        EXPECT_STREQ("worker.cc", location.file());
        EXPECT_STREQ("Load", location.function());
        EXPECT_EQ(42u, location.line());
      }
      messages.push_back(std::move(message));
    }
    const std::thread::id owner = std::this_thread::get_id();
    std::vector<std::string> messages;
  } backend;
  LogBackend::Set(&backend, false);
  auto log_from_worker = [] {
    std::string file = "worker.cc", function = "Load";
    FileLineFunction location(file.c_str(), 42, function.c_str());
    LogStatement(LogSeverity::kWarn, location).stream() << "worker one";
    LOGS(Info) << "worker two";
  };
  std::thread(log_from_worker).join();
  LOGS(Info) << "main one";
  LOGS(Info) << "main two";
  EXPECT_EQ((std::vector<std::string>{"main one", "main two"}), backend.messages);
  loop().RunUntilNoTasks();
  EXPECT_EQ((std::vector<std::string>{"main one", "main two", "worker one", "worker two"}),
            backend.messages);

  // Re-register the same address while a delivery for its old registration is queued.
  std::thread(log_from_worker).join();
  LogBackend::Unset();
  LogBackend::Set(&backend, false);
  loop().RunUntilNoTasks();
  EXPECT_EQ(4u, backend.messages.size());
  LogBackend::Unset();
}

}  // namespace
}  // namespace debug
