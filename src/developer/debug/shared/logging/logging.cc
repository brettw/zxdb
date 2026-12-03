// Copyright 2019 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/shared/logging/logging.h"

#include <lib/syslog/cpp/log_level.h>
#include <lib/syslog/cpp/macros.h>
#include <stdio.h>

#include <mutex>
#include <optional>

#include "src/developer/debug/shared/message_loop.h"
#include "src/lib/fxl/memory/weak_ptr.h"

namespace debug {

namespace {

std::mutex backend_mutex;
LogBackend* log_backend = nullptr;
MessageLoop* backend_loop = nullptr;
std::optional<fxl::WeakPtrFactory<LogBackend>> backend_weak_factory;
fxl::WeakPtr<LogBackend> backend_weak;
bool log_enable_syslog = true;

fuchsia_logging::LogSeverity ConvertSeverity(LogSeverity severity) {
  switch (severity) {
    case LogSeverity::kInfo:
      return fuchsia_logging::LogSeverity::Info;
    case LogSeverity::kWarn:
      return fuchsia_logging::LogSeverity::Warn;
    case LogSeverity::kError:
      return fuchsia_logging::LogSeverity::Error;
  }
}

}  // namespace

LogStatement::~LogStatement() {
  LogBackend* synchronous_backend = nullptr;
  bool enable_syslog;
  {
    std::lock_guard lock(backend_mutex);
    enable_syslog = log_enable_syslog;
    if (backend_loop && backend_loop != MessageLoop::Current()) {
      // FileLineFunction borrows both strings. The caller can release them after logging.
      backend_loop->PostTask(
          FROM_HERE,
          [backend = backend_weak, severity = severity_, line = location_.line(),
           file = location_.file() ? std::optional<std::string>(location_.file()) : std::nullopt,
           function = location_.function() ? std::optional<std::string>(location_.function())
                                           : std::nullopt,
           message = stream_.str()]() mutable {
            if (backend)
              backend->WriteLog(
                  severity,
                  {file ? file->c_str() : nullptr, line, function ? function->c_str() : nullptr},
                  std::move(message));
          });
    } else {
      synchronous_backend = log_backend;
    }
  }
  if (synchronous_backend)
    synchronous_backend->WriteLog(severity_, location_, stream_.str());
  if (enable_syslog) {
    auto severity = ConvertSeverity(severity_);
    if (fuchsia_logging::IsSeverityEnabled(severity)) {
      fuchsia_logging::LogMessage(severity, location_.file(), static_cast<int>(location_.line()),
                                  nullptr, nullptr)
              .stream()
          << stream_.str();
    }
  }
}

void LogBackend::Set(LogBackend* backend, bool enable_syslog) {
  std::lock_guard lock(backend_mutex);
  backend_loop = backend ? MessageLoop::Current() : nullptr;
  backend_weak_factory.reset();
  backend_weak.reset();
  if (backend_loop)
    backend_weak = backend_weak_factory.emplace(backend).GetWeakPtr();
  log_backend = backend;
  log_enable_syslog = enable_syslog;
}

void LogBackend::Unset() { Set(nullptr, true); }

LogBackend* LogBackend::Get() {
  std::lock_guard lock(backend_mutex);
  return log_backend;
}

LogBackend::~LogBackend() = default;

}  // namespace debug
