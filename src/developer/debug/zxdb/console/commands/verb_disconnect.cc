// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/console/commands/verb_disconnect.h"

#include "src/developer/debug/zxdb/client/session.h"
#include "src/developer/debug/zxdb/console/command.h"
#include "src/developer/debug/zxdb/console/console.h"
#include "src/developer/debug/zxdb/console/console_context.h"
#include "src/developer/debug/zxdb/console/verbs.h"
#include "src/developer/debug/zxdb/format/output_buffer.h"

namespace zxdb {

namespace {

const char kDisconnectShortHelp[] = "disconnect: Close the current connection or dump.";
const char kDisconnectUsage[] = "disconnect";
const char kDisconnectHelp[] = R"(
  Closes the current connection or dump, or cancels a pending connection.
  Disconnecting from the built-in local agent ends local debugging for this
  session. The command may wait briefly while the agent detaches its processes.
  Restart zxdb to use the local agent again.

  There are no arguments.
)";

void RunVerbDisconnect(const Command& cmd, fxl::RefPtr<CommandContext> cmd_context) {
  if (!cmd.args().empty())
    return cmd_context->ReportError(Err(ErrType::kInput, "\"disconnect\" takes no arguments."));

  if (Err err = cmd_context->GetConsoleContext()->session()->Disconnect(); err.has_error())
    return cmd_context->ReportError(err);

  cmd_context->Output("Disconnected successfully.");
}

}  // namespace

VerbRecord GetDisconnectVerbRecord() {
  return VerbRecord(&RunVerbDisconnect, {"disconnect"}, kDisconnectShortHelp, kDisconnectUsage,
                    kDisconnectHelp, CommandGroup::kGeneral);
}

}  // namespace zxdb
