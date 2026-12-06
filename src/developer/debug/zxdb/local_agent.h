// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_LOCAL_AGENT_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_LOCAL_AGENT_H_

#include <memory>

#include "src/developer/debug/shared/buffered_stream.h"

namespace zxdb {

struct CommandLineOptions;

struct LocalAgentResult {
  // The parent owns the connection. The child and failure paths return an exit code instead.
  std::unique_ptr<debug::BufferedStream> connection;
  int exit_code = 0;
};

// Creates a debug_agent by forking this process and running the agent code in the resulting
// process. The signal flag records the disposition before the frontend ignores SIGPIPE.
LocalAgentResult ForkLocalAgent(bool inherited_sigpipe_ignored, const CommandLineOptions& options);

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_LOCAL_AGENT_H_
