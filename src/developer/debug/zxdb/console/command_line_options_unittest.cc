// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/console/command_line_options.h"

#include <gmock/gmock.h>
#include <gtest/gtest.h>

namespace zxdb {
namespace {

class CommandLineMode : public testing::Test {
 protected:
  cmdline::Status Parse(std::vector<const char*> args, bool supports_local = true) {
    args.insert(args.begin(), "zxdb");
    options = {};
    params.clear();
    return ParseCommandLine(args.size(), args.data(), supports_local, &options, &params);
  }

  CommandLineOptions options;
  std::vector<std::string> params;
};

TEST_F(CommandLineMode, Local) {
  EXPECT_FALSE(Parse({}).has_error());
  EXPECT_TRUE(options.local);
  ASSERT_FALSE(Parse({"--inferior-stdin=/dev/pts/123"}).has_error());
  EXPECT_EQ("/dev/pts/123", options.inferior_stdin);
  for (const auto& args : std::vector<std::vector<const char*>>{
           {"--", "program", "-x"}, {"--local", "--", "program", "-x"}}) {
    ASSERT_FALSE(Parse(args).has_error());
    EXPECT_TRUE(options.local);
    EXPECT_THAT(params, testing::ElementsAre("program", "-x"));
  }
}

TEST_F(CommandLineMode, OtherModes) {
  for (const char* mode :
       {"--connect=host:1234", "--unix-connect=/socket", "--core=dump", "--no-local"}) {
    SCOPED_TRACE(mode);
    ASSERT_FALSE(Parse({mode}).has_error());
    EXPECT_FALSE(options.local);
    EXPECT_TRUE(Parse({mode, "--inferior-stdin=input"}).has_error());
    EXPECT_THAT(Parse({"--local", mode}).error_message(), testing::HasSubstr("--local cannot"));
    EXPECT_THAT(Parse({mode, "program"}).error_message(), testing::HasSubstr("program arguments"));
  }
}

TEST_F(CommandLineMode, DumpAndRemoteConflict) {
  for (const char* remote : {"--connect=host:1234", "--unix-connect=/socket"})
    EXPECT_THAT(Parse({"--core=dump", remote}).error_message(),
                testing::HasSubstr("--core cannot"));
}

TEST_F(CommandLineMode, ConflictingConnectOptions) {
  EXPECT_THAT(Parse({"--connect=host:1234", "--unix-connect=/socket"}).error_message(),
              testing::HasSubstr("--connect cannot be used with --unix-connect"));
}

TEST_F(CommandLineMode, UnsupportedPlatform) {
  EXPECT_FALSE(Parse({}, false).has_error());
  EXPECT_FALSE(options.local);
  EXPECT_THAT(Parse({"--local"}, false).error_message(), testing::HasSubstr("not supported"));
  EXPECT_THAT(Parse({"program"}, false).error_message(), testing::HasSubstr("program arguments"));
}

}  // namespace
}  // namespace zxdb
