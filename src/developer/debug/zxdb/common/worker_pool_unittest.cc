// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/common/worker_pool.h"

#include <chrono>
#include <future>
#include <latch>

#include <gtest/gtest.h>

#include "src/developer/debug/zxdb/common/host_util.h"

namespace zxdb {
namespace {

TEST(WorkerPool, DefaultLimit) { EXPECT_EQ(GetAvailableCpuCount(), WorkerPool().max_threads()); }

TEST(WorkerPool, LazyThreadsAndLimit) {
  WorkerPool pool(2);
  WorkerPool::TaskGroup group(pool);
  EXPECT_EQ(0u, pool.thread_count_for_testing());

  // Idle workers can take later tasks without growing the pool.
  for (int i = 0; i < 4; ++i) {
    group.PostTask([] {});
    group.Wait();
    EXPECT_EQ(1u, pool.thread_count_for_testing());
  }

  std::latch started(2), release(1);
  for (int i = 0; i < 2; ++i) {
    group.PostTask([&] {
      started.count_down();
      release.wait();
    });
  }
  started.wait();
  for (int i = 0; i < 4; ++i)
    group.PostTask([] {});
  EXPECT_EQ(2u, pool.thread_count_for_testing());
  release.count_down();
  group.Wait();
}

TEST(WorkerPool, WaitRunsOnlyItsGroup) {
  WorkerPool pool(1);
  WorkerPool::TaskGroup busy(pool);
  std::latch started(1), release(1);
  busy.PostTask([&] {
    started.count_down();
    release.wait();
  });
  started.wait();

  // An unrelated task is at the head of the queue while the only worker is busy.
  std::thread::id unrelated, waited;
  busy.PostTask([&] { unrelated = std::this_thread::get_id(); });
  {
    WorkerPool::TaskGroup group(pool);
    group.PostTask([&] { waited = std::this_thread::get_id(); });
  }
  EXPECT_EQ(std::this_thread::get_id(), waited);
  EXPECT_EQ(std::thread::id(), unrelated);
  release.count_down();
  busy.Wait();
}

TEST(WorkerPool, NestedWait) {
  WorkerPool pool(1);
  WorkerPool::TaskGroup outer(pool);
  std::latch done(1);
  std::thread::id parent, child;
  outer.PostTask([&] {
    parent = std::this_thread::get_id();
    WorkerPool::TaskGroup inner(pool);
    inner.PostTask([&] { child = std::this_thread::get_id(); });
    inner.Wait();
    done.count_down();
  });
  done.wait();  // Leave the nested wait to the worker.
  outer.Wait();
  EXPECT_NE(std::this_thread::get_id(), parent);
  EXPECT_EQ(parent, child);
}

TEST(WorkerPool, JoinsIdleThreads) {
  std::promise<void> exit;
  auto exited = exit.get_future();
  {
    WorkerPool pool(1);
    std::latch started(1);
    WorkerPool::TaskGroup group(pool);
    group.PostTask([&] {
      exit.set_value_at_thread_exit();
      started.count_down();
    });
    started.wait();
    group.Wait();
    EXPECT_EQ(std::future_status::timeout, exited.wait_for(std::chrono::seconds(0)));
  }
  EXPECT_EQ(std::future_status::ready, exited.wait_for(std::chrono::seconds(0)));
}

}  // namespace
}  // namespace zxdb
