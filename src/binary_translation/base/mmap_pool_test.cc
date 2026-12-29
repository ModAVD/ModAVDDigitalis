/*
 * Copyright (C) 2022 The Android Open Source Project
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

#include <sys/mman.h>

#include <array>
#include <atomic>
#include <barrier>
#include <cerrno>
#include <cstddef>
#include <thread>

#include "berberis/base/mmap.h"
#include "berberis/base/mmap_pool.h"
#include "berberis/base/page_size.h"

namespace berberis {

class MmapPoolTest : public ::testing::Test {
 protected:
  static constexpr size_t kBlockSize = kMaxPageSize;
  static constexpr size_t kSizeLimit = 2 * kBlockSize;
  using Pool = MmapPool<kBlockSize, kSizeLimit>;

  MmapPoolTest() = default;

  size_t ListLength() {
    size_t length = 0;
    for (auto& slot : Pool::slots_) {
      length += slot.load(std::memory_order_relaxed) != nullptr;
    }
    return length;
  }

  virtual void SetUp() {
    // Empty the global pool, possibly populated by other tests.
    while (ListLength() > 0) {
      MunmapOrDie(Pool::Alloc(), kBlockSize);
    }
  }
};

namespace {

TEST_F(MmapPoolTest, Smoke) {
  char* p1 = static_cast<char*>(Pool::Alloc());
  ASSERT_TRUE(p1);
  p1[kBlockSize - 1] = 'a';
  EXPECT_EQ(ListLength(), 0u);

  char* p2 = static_cast<char*>(Pool::Alloc());
  ASSERT_TRUE(p2);
  p2[kBlockSize - 1] = 'b';
  EXPECT_EQ(ListLength(), 0u);

  EXPECT_NE(p1, p2);

  char* p3 = static_cast<char*>(Pool::Alloc());
  ASSERT_TRUE(p3);
  p3[kBlockSize - 1] = 'c';
  EXPECT_EQ(ListLength(), 0u);

  Pool::Free(p1);
  EXPECT_EQ(ListLength(), 1u);
  p1[kBlockSize - 1] = 'A';

  Pool::Free(p2);
  EXPECT_EQ(ListLength(), 2u);
  p2[kBlockSize - 1] = 'B';

  // Probe immediately. Creating a death-test subprocess can itself reuse
  // the released address. First verify that this mapping can be queried.
  unsigned char resident;
  ASSERT_EQ(mincore(p3, 1, &resident), 0);
  Pool::Free(p3);
  const int result = mincore(p3, 1, &resident);
  const int error = errno;
  EXPECT_EQ(result, -1);
  EXPECT_EQ(error, ENOMEM);
  EXPECT_EQ(ListLength(), 2u);
}

TEST_F(MmapPoolTest, ConcurrentOwnershipAndOverflow) {
  // More simultaneous owners than slots. Observe only at quiescent points.
  constexpr size_t kThreads = 4;
  constexpr size_t kRounds = 32;
  std::array<void*, kThreads> live{};
  std::array<std::thread, kThreads> threads;
  std::barrier<> phase(kThreads + 1);
  for (size_t i = 0; i < kThreads; ++i) {
    threads[i] = std::thread([&, i]() {
      for (size_t n = 0; n < kRounds; ++n) {
        live[i] = Pool::Alloc();
        phase.arrive_and_wait();
        phase.arrive_and_wait();
        Pool::Free(live[i]);
        phase.arrive_and_wait();
        phase.arrive_and_wait();
      }
    });
  }
  for (size_t n = 0; n < kRounds; ++n) {
    phase.arrive_and_wait();
    EXPECT_EQ(ListLength(), 0u);
    for (size_t i = 0; i < kThreads; ++i) {
      EXPECT_NE(live[i], nullptr);
      for (size_t j = 0; j < i; ++j) {
        EXPECT_NE(live[i], live[j]);
      }
    }
    phase.arrive_and_wait();
    phase.arrive_and_wait();
    EXPECT_EQ(ListLength(), kSizeLimit / kBlockSize);
    phase.arrive_and_wait();
  }
  for (auto& thread : threads) {
    thread.join();
  }
}

TEST_F(MmapPoolTest, Stress) {
  constexpr size_t kNumThreads = 4;
  std::thread threads[kNumThreads];

  for (size_t i = 0; i < kNumThreads; i++) {
    threads[i] = std::thread([]() {
      for (int c = 0; c < 1024 * 1024; c++) {
        char* block = static_cast<char*>(Pool::Alloc());
        block[kBlockSize - 1] = 'a';
        Pool::Free(block);
        // The number of occupied slots is only stable after all workers join.
      }
    });
  }

  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(ListLength(), 2u);
}

}  // namespace

}  // namespace berberis
