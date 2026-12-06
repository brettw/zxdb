// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/console/commands/verb_savedump.h"

#include <fcntl.h>
#include <sys/resource.h>
#include <unistd.h>

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#include "lib/fit/defer.h"
#include "src/developer/debug/ipc/protocol.h"
#include "src/developer/debug/zxdb/client/process.h"
#include "src/developer/debug/zxdb/client/remote_api.h"
#include "src/developer/debug/zxdb/client/session.h"
#include "src/developer/debug/zxdb/common/file_util.h"
#include "src/developer/debug/zxdb/console/command.h"
#include "src/developer/debug/zxdb/console/command_utils.h"
#include "src/developer/debug/zxdb/console/console.h"
#include "src/developer/debug/zxdb/console/verbs.h"
#include "src/lib/files/file_descriptor.h"

namespace zxdb {

namespace {

const char kSaveDumpShortHelp[] = "savedump: Save a minidump file of the current process.";
const char kSaveDumpUsage[] = "savedump <file>";
const char kSaveDumpHelp[] = R"(
  Save a minidump file of the current process.

  <file> is the path to the saved file. Missing parent directories are created.
  Choose a new filename. The dump must fit within the debugger's file size limit.
)";

Err WriteCoreDataToFile(const std::filesystem::path& path, const std::vector<uint8_t>& core_data) {
  // A write past the soft limit delivers SIGXFSZ to the debugger.
  struct rlimit limit;
  if (getrlimit(RLIMIT_FSIZE, &limit) < 0)
    return Err("Failed to read the file size limit: %s", strerror(errno));
  if (core_data.size() > limit.rlim_cur)
    return Err("Minidump exceeds the file size limit.");

  std::error_code ec;
  if (path.has_parent_path())
    std::filesystem::create_directories(path.parent_path(), ec);
  if (ec)
    return Err("Failed to create directory %s: %s", path.parent_path().c_str(),
               ec.message().c_str());

  std::string temporary = (path.parent_path() / ".zxdb-dump-XXXXXX").string();
  int fd = mkostemp(temporary.data(), O_CLOEXEC);
  if (fd < 0)
    return Err("Failed to create %s: %s", path.c_str(), strerror(errno));

  auto cleanup = fit::defer([&] { unlink(temporary.c_str()); });
  int error = 0;
  if (!fxl::WriteFileDescriptor(fd, reinterpret_cast<const char*>(core_data.data()),
                                core_data.size()))
    error = errno;
  if (close(fd) < 0 && !error)
    error = errno;
  if (error)
    return Err("Failed to write %s: %s", path.c_str(), strerror(error));

  if (renameat2(AT_FDCWD, temporary.c_str(), AT_FDCWD, path.c_str(), RENAME_NOREPLACE) < 0)
    return Err("Failed to create %s: %s", path.c_str(), strerror(errno));
  cleanup.cancel();
  return Err();
}

void RunVerbSaveDump(const Command& cmd, fxl::RefPtr<CommandContext> cmd_context) {
  if (cmd.args().empty()) {
    return cmd_context->ReportError(Err(ErrType::kInput, "Please specify a file."));
  } else if (cmd.args().size() > 1) {
    return cmd_context->ReportError(Err(ErrType::kInput, "Too many arguments."));
  }

  std::filesystem::path path = cmd.args()[0];
  const auto& normalized_path = std::filesystem::path(ExpandAndNormalizePath(path).value_or(path));

  std::error_code ec;
  if (std::filesystem::exists(normalized_path, ec)) {
    return cmd_context->ReportError(
        Err(ErrType::kAlreadyExists, "Path: " + path.string() +
                                         " already exists. Please choose a different file name "
                                         "or delete the existing file."));
  }

  if (Err e = AssertAllStoppedThreadsCommand(cmd_context->GetConsoleContext(), cmd, "savedump");
      e.has_error()) {
    return cmd_context->ReportError(e);
  }

  debug_ipc::SaveMinidumpRequest request = {};
  request.process_koid = cmd.target()->GetProcess()->GetKoid();

  cmd_context->GetConsoleContext()->session()->remote_api()->SaveMinidump(
      request, [path = normalized_path, cmd_context](const Err& err,
                                                     debug_ipc::SaveMinidumpReply reply) mutable {
        if (err.has_error())
          return cmd_context->ReportError(Err("Failed to collect minidump: " + err.msg()));

        if (reply.status.has_error())
          return cmd_context->ReportError(
              Err("Failed to collect minidump: " + reply.status.message()));
        if (reply.core_data.empty())
          return cmd_context->ReportError(Err("The agent returned an empty minidump."));

        if (Err write_err = WriteCoreDataToFile(path, reply.core_data); write_err.has_error())
          return cmd_context->ReportError(write_err);
        cmd_context->Output("Minidump written to " + path.string());
      });

  cmd_context->Output("Saving minidump...\n");
}

}  // namespace

VerbRecord GetSaveDumpVerbRecord() {
  auto record = VerbRecord(&RunVerbSaveDump, {"savedump"}, kSaveDumpShortHelp, kSaveDumpUsage,
                           kSaveDumpHelp, CommandGroup::kGeneral, SourceAffinity::kNone);
  record.needs_elision = true;
  return record;
}

}  // namespace zxdb
