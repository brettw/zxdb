// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/console/commands/verb_connect.h"

#include <string>

#include "src/developer/debug/zxdb/client/session.h"
#include "src/developer/debug/zxdb/common/inet_util.h"
#include "src/developer/debug/zxdb/console/command.h"
#include "src/developer/debug/zxdb/console/command_utils.h"
#include "src/developer/debug/zxdb/console/console.h"
#include "src/developer/debug/zxdb/console/verbs.h"
#include "src/developer/debug/zxdb/format/output_buffer.h"

namespace zxdb {

namespace {

constexpr int kUnixSwitch = 1;
constexpr int kQuietSwitch = 2;
constexpr int kForceSwitch = 3;

const char kConnectShortHelp[] = "connect: Connect to a remote system for debugging.";
const char kConnectUsage[] = "connect [ -f ] [ <remote_address> ]";
const char kConnectHelp[] = R"(
  Connects to a debug_agent at the given address/port. With no arguments,
  attempts to reconnect to the previously used remote address.

  This closes the current connection or dump before connecting. If processes are
  attached, zxdb asks before detaching them. Replacing the built-in local agent
  ends local debugging for this session. Restart zxdb to use it again.

Addresses

  Addresses can be of the form "<host> <port>" or "<host>:<port>". When using
  the latter form, IPv6 addresses must be [bracketed]. Otherwise the brackets
  are optional.

Options

  --unix-socket
  -u
      Attempt to connect to a unix socket. In this case <host> is a filesystem
      path.

  --force
  -f
      Replace the connection without asking for confirmation. Use this in a
      non-interactive console when processes are attached.

  --quiet
  -q
      Suppress connection progress messages.

Examples

  connect mystem.localnetwork 1234
  connect mystem.localnetwork:1234
  connect 192.168.0.4:1234
  connect 192.168.0.4 1234
  connect [1234:5678::9abc] 1234
  connect 1234:5678::9abc 1234
  connect [1234:5678::9abc]:1234
  connect -u /path/to/socket
)";

// Displays the failed connection error message. Connections are normally initiated on startup
// and it can be difficult to see the message with all the other normal startup messages. This
// can confuse users who wonder why nothing is working. As a result, make the message really big.
void DisplayConnectionFailed(CommandContext* cmd_context, const Err& err) {
  if (cmd_context->GetConsoleContext()->session()->IsConnected()) {
    // There could be a race connection (like the user hit enter twice rapidly when issuing the
    // connection command) that will cause a connection to fail because there's already one pending.
    // This might not have been knowable before issuing the command. If there's already a
    // connection, skip the big scary message.
    cmd_context->ReportError(err);
  } else {
    // Print a banner to highlight the error.
    OutputBuffer out;
    out.Append(Syntax::kError, "╒═══════════════════════════════════════════╕\n│ ");
    out.Append(Syntax::kHeading, "Connection to the debugged system failed. ");
    out.Append(Syntax::kError, "│\n╘═══════════════════════════════════════════╛\n");
    cmd_context->Output(out);
    cmd_context->ReportError(err);
  }
}

void RunVerbConnect(const Command& cmd, fxl::RefPtr<CommandContext> cmd_context) {
  SessionConnectionInfo connection_info;

  if (cmd.HasSwitch(kUnixSwitch)) {
    connection_info.type = SessionConnectionType::kUnix;
    if (cmd.args().size() == 1) {
      connection_info.host = cmd.args()[0];
    } else {
      return cmd_context->ReportError(Err(ErrType::kInput, "Too many arguments."));
    }
  } else {
    // 0 args means pass empty string and 0 port to try to reconnect.
    if (cmd.args().size() == 1) {
      const std::string& host_port = cmd.args()[0];
      // Provide an additional assist to users if they forget to wrap an IPv6 address in [].
      if (Ipv6HostPortIsMissingBrackets(host_port)) {
        return cmd_context->ReportError(Err(ErrType::kInput,
                                            "For IPv6 addresses use either: \"[::1]:1234\"\n"
                                            "or the two-parameter form: \"::1 1234."));
      }
      Err err = ParseHostPort(host_port, &connection_info.host, &connection_info.port);
      if (err.has_error())
        return cmd_context->ReportError(err);
      connection_info.type = SessionConnectionType::kNetwork;
    } else if (cmd.args().size() == 2) {
      Err err =
          ParseHostPort(cmd.args()[0], cmd.args()[1], &connection_info.host, &connection_info.port);
      if (err.has_error())
        return cmd_context->ReportError(err);
      connection_info.type = SessionConnectionType::kNetwork;
    } else if (cmd.args().size() > 2) {
      return cmd_context->ReportError(Err(ErrType::kInput, "Too many arguments."));
    }
  }

  auto connect = [cmd_context, connection_info, quiet = cmd.HasSwitch(kQuietSwitch)](bool yes) {
    if (!cmd_context->console())
      return;
    if (!yes)
      return cmd_context->ReportError(
          Err(ErrType::kCanceled, "Connect cancelled. The current connection was kept."));
    if (!quiet)
      cmd_context->Output("Connecting (use \"disconnect\" to cancel)...\n");
    cmd_context->GetConsoleContext()->session()->Connect(
        connection_info, [cmd_context, quiet](const Err& err) {
          if (!cmd_context->console())
            return;
          if (err.has_error()) {
            if (err.type() != ErrType::kCanceled)
              DisplayConnectionFailed(cmd_context.get(), err);
          } else if (!quiet) {
            cmd_context->Output("Connected successfully.\n");
          }
        });
  };

  Session* session = cmd_context->GetConsoleContext()->session();
  if (cmd.HasSwitch(kForceSwitch) || (!session->IsConnected() && !session->is_minidump()))
    return connect(true);

  std::string action;
  if (session->is_minidump()) {
    action = "Close dump " + session->minidump_path();
  } else {
    action = "Disconnect from " + session->connected_host();
    if (session->connected_port())
      action += " on port " + std::to_string(session->connected_port());
  }
  ConfirmDetach(*cmd_context->console(), action, std::move(connect));
}

}  // namespace

VerbRecord GetConnectVerbRecord() {
  VerbRecord connect_record(&RunVerbConnect, {"connect"}, kConnectShortHelp, kConnectUsage,
                            kConnectHelp, CommandGroup::kGeneral);
  connect_record.switches = {SwitchRecord(kUnixSwitch, false, "unix-socket", 'u'),
                             SwitchRecord(kQuietSwitch, false, "quiet", 'q'),
                             SwitchRecord(kForceSwitch, false, "force", 'f')};
  connect_record.needs_elision = true;
  return connect_record;
}

}  // namespace zxdb
