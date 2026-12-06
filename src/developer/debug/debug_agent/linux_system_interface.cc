// Copyright 2023 The Fuchsia Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/debug_agent/linux_system_interface.h"

#include <sys/sysinfo.h>
#include <sys/utsname.h>
#include <unistd.h>

#include "src/developer/debug/debug_agent/linux_job_handle.h"

namespace debug_agent {

LinuxSystemInterface::LinuxSystemInterface(LinuxLaunchOptions options)
    : launch_options_(std::move(options)), component_manager_(this) {}

std::string LinuxSystemInterface::GetSystemVersion() {
  utsname info{};
  return uname(&info) == 0 ? std::string(info.sysname) + " " + info.release : "Unknown";
}

uint32_t LinuxSystemInterface::GetNumCpus() const {
  long count = sysconf(_SC_NPROCESSORS_ONLN);
  return count > 0 ? static_cast<uint32_t>(count) : 0;
}

uint64_t LinuxSystemInterface::GetPhysicalMemory() const {
  struct sysinfo info{};
  return sysinfo(&info) == 0 ? static_cast<uint64_t>(info.totalram) * info.mem_unit : 0;
}

std::unique_ptr<JobHandle> LinuxSystemInterface::GetRootJob() const {
  // Linux doesn't have a job hierarchy so the default LinuxJobHandle is always the root.
  return std::make_unique<LinuxJobHandle>();
}

std::unique_ptr<BinaryLauncher> LinuxSystemInterface::GetLauncher() const {
  return std::make_unique<LinuxBinaryLauncher>(launch_options_);
}

}  // namespace debug_agent
