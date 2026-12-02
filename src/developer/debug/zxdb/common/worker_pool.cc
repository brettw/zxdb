// Copyright 2018 The Chromium Authors. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include "src/developer/debug/zxdb/common/worker_pool.h"

#include <algorithm>

#include "src/developer/debug/zxdb/common/host_util.h"

namespace zxdb {

WorkerPool::WorkerPool() : WorkerPool(GetAvailableCpuCount()) {}

WorkerPool::~WorkerPool() {
  {
    std::lock_guard lock(mutex_);
    stopping_ = true;
  }
  changed_.notify_all();
  for (auto& thread : threads_)
    thread.join();
}

void WorkerPool::TaskGroup::PostTask(fit::callback<void()> work) {
  std::lock_guard lock(pool_.mutex_);
  pool_.tasks_.push_back({this, std::move(work)});
  ++pending_;
  if (pool_.threads_.size() < pool_.max_threads_ &&
      pool_.threads_.size() < pool_.busy_workers_ + pool_.tasks_.size())
    pool_.threads_.emplace_back([&pool = pool_] { pool.Worker(); });
  pool_.changed_.notify_all();
}

void WorkerPool::TaskGroup::Wait() {
  std::unique_lock lock(pool_.mutex_);
  while (pending_) {
    auto it = std::ranges::find(pool_.tasks_, this, &Task::group);
    if (it != pool_.tasks_.end())
      pool_.RunTask(lock, it);
    else
      pool_.changed_.wait(lock);
  }
}

void WorkerPool::Worker() {
  std::unique_lock lock(mutex_);
  while (!stopping_) {
    if (tasks_.empty()) {
      changed_.wait(lock);
    } else {
      ++busy_workers_;
      RunTask(lock, tasks_.begin());
      --busy_workers_;
    }
  }
}

void WorkerPool::RunTask(std::unique_lock<std::mutex>& lock, std::deque<Task>::iterator it) {
  Task task = std::move(*it);
  tasks_.erase(it);
  lock.unlock();
  task.work();
  lock.lock();
  if (--task.group->pending_ == 0)
    changed_.notify_all();
}

size_t WorkerPool::thread_count_for_testing() const {
  std::lock_guard lock(mutex_);
  return threads_.size();
}

}  // namespace zxdb
