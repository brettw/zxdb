// Copyright 2026 Brett Wilson. All rights reserved.
// Use of this source code is governed by a BSD-style license that can be
// found in the LICENSE file.

#include <dlfcn.h>

#include <atomic>
#include <cstdio>
#include <thread>
#include <vector>

int main(int argc, char** argv) {
  if (argc != 2)
    return 1;
  std::atomic<bool> done{false};
  std::thread churn([&done] {
    while (!done) {
      std::vector<std::thread> threads;
      for (int i = 0; i < 8; i++)
        threads.emplace_back([] {});
      for (auto& thread : threads)
        thread.join();
    }
  });
  for (int i = 0; i < 300; i++) {
    void* library = dlopen(argv[1], RTLD_NOW);
    if (!library || dlclose(library) != 0) {
      std::fprintf(stderr, "%s\n", dlerror());
      done = true;
      churn.join();
      return 1;
    }
  }
  done = true;
  churn.join();
  std::puts("inferior done");
  return 0;
}
