// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/common/host_util.h"

#include <gtest/gtest.h>

#if defined(__linux__)
#include <sched.h>
#endif

namespace zxdb {
namespace {

TEST(HostUtil, AvailableCpuCount) { EXPECT_GE(GetAvailableCpuCount(), 1u); }

#if defined(__linux__)
TEST(HostUtil, AvailableCpuCountFollowsAffinity) {
  cpu_set_t original;
  ASSERT_EQ(0, sched_getaffinity(0, sizeof(original), &original));
  size_t original_count = CPU_COUNT(&original);
  EXPECT_EQ(original_count, GetAvailableCpuCount());

  // Restrict this thread to the first CPU it may use.
  int cpu = 0;
  while (!CPU_ISSET(cpu, &original))
    ++cpu;
  cpu_set_t single;
  CPU_ZERO(&single);
  CPU_SET(cpu, &single);
  ASSERT_EQ(0, sched_setaffinity(0, sizeof(single), &single));
  EXPECT_EQ(1u, GetAvailableCpuCount());

  ASSERT_EQ(0, sched_setaffinity(0, sizeof(original), &original));
  EXPECT_EQ(original_count, GetAvailableCpuCount());
}
#endif

}  // namespace
}  // namespace zxdb
