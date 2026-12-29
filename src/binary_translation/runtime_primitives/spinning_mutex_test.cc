/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "gtest/gtest.h"

#include <chrono>
#include <mutex>
#include <thread>

#include "berberis/runtime_primitives/spinning_mutex.h"

namespace berberis {

namespace {

TEST(SpinningMutex, Exclusive) {
  SpinningMutex mutex;
  int count = 0;
  std::thread threads[8];
  for (auto& thread : threads) {
    thread = std::thread([&] {
      for (int i = 0; i < 100'000; i++) {
        std::lock_guard lock(mutex);
        count++;
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(count, 800'000);
}

// Longer than anybody spins.
TEST(SpinningMutex, HeldForLong) {
  SpinningMutex mutex;
  bool is_done = false;
  std::unique_lock lock(mutex);
  std::thread thread([&] {
    std::lock_guard lock(mutex);
    EXPECT_TRUE(is_done);
  });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  is_done = true;
  lock.unlock();
  thread.join();
}

}  // namespace

}  // namespace berberis
