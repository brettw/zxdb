// Copyright 2018 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#ifndef SRC_DEVELOPER_DEBUG_ZXDB_COMMON_WORKER_POOL_H_
#define SRC_DEVELOPER_DEBUG_ZXDB_COMMON_WORKER_POOL_H_

#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>
#include <vector>

#include "lib/fit/function.h"

namespace zxdb {

// Starts workers as tasks arrive and keeps them until destruction. The pool must outlive its
// groups. As elsewhere in zxdb, exceptions are fatal: tasks must not throw, and a failure to start
// a thread terminates the process.
class WorkerPool {
 public:
  WorkerPool();
  explicit WorkerPool(size_t max_threads) : max_threads_(max_threads) {}
  ~WorkerPool();

  class TaskGroup {
   public:
    explicit TaskGroup(WorkerPool& pool) : pool_(pool) {}
    ~TaskGroup() { Wait(); }

    TaskGroup(const TaskGroup&) = delete;
    TaskGroup& operator=(const TaskGroup&) = delete;

    void PostTask(fit::callback<void()> work);

    // Runs queued tasks of this group until all its tasks finish. A task may wait for another
    // group as long as the waits don't form a cycle.
    void Wait();

   private:
    friend class WorkerPool;
    WorkerPool& pool_;
    size_t pending_ = 0;  // Queued and running tasks, protected by the pool mutex.
  };

  size_t max_threads() const { return max_threads_; }
  size_t thread_count_for_testing() const;

 private:
  struct Task {
    TaskGroup* group;
    fit::callback<void()> work;
  };

  void Worker();
  void RunTask(std::unique_lock<std::mutex>& lock, std::deque<Task>::iterator it);

  const size_t max_threads_;
  mutable std::mutex mutex_;
  std::condition_variable changed_;
  std::deque<Task> tasks_;
  std::vector<std::thread> threads_;
  size_t busy_workers_ = 0;
  bool stopping_ = false;
};

}  // namespace zxdb

#endif  // SRC_DEVELOPER_DEBUG_ZXDB_COMMON_WORKER_POOL_H_
