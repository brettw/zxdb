// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/console/commands/verb_quit.h"

#include "src/developer/debug/zxdb/client/session.h"
#include "src/developer/debug/zxdb/client/setting_schema_definition.h"
#include "src/developer/debug/zxdb/console/command.h"
#include "src/developer/debug/zxdb/console/command_utils.h"
#include "src/developer/debug/zxdb/console/console.h"
#include "src/developer/debug/zxdb/console/console_context.h"

namespace zxdb {

namespace {

constexpr int kForceQuitSwitch = 1;

const char kQuitShortHelp[] = "quit / q / exit: Quits the debugger.";
const char kQuitUsage[] = "quit";
const char kQuitHelp[] =
    R"(quit

  Quits the debugger. It will prompt for confirmation if there are running
  processes.

Options

  -f
  --force
      Quit without prompting, even if a process is attached or in embedded mode.
)";

void RunVerbQuit(const Command& cmd, fxl::RefPtr<CommandContext> cmd_context) {
  if (cmd.HasSwitch(kForceQuitSwitch)) {
    cmd_context->console()->Quit();
    return;
  }

  // When we're in embedded mode, we don't want to actually quit until the streaming fd is closed.
  // Detach from everything and go back to embedded mode.
  if (cmd_context->GetConsoleContext()->GetConsoleMode() ==
      ClientSettings::System::kConsoleMode_EmbeddedInteractive) {
    cmd_context->GetConsoleContext()->session()->system().DetachFromAllTargets(
        [cmd_context](int) {});
    return;
  }

  if (cmd_context->GetConsoleContext()->session()->is_dump()) {
    cmd_context->console()->Quit();
    return;
  }
  ConfirmDetach(*cmd_context->console(), "Are you sure you want to quit", [cmd_context](bool yes) {
    if (yes && cmd_context->console())
      cmd_context->console()->Quit();
  });
}

}  // namespace

VerbRecord GetQuitVerbRecord() {
  VerbRecord quit(&RunVerbQuit, {"quit", "q", "exit"}, kQuitShortHelp, kQuitUsage, kQuitHelp,
                  CommandGroup::kGeneral);
  quit.switches = {SwitchRecord(kForceQuitSwitch, false, "force", 'f')};
  return quit;
}

}  // namespace zxdb
