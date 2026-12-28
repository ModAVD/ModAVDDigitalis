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

#include <cstdint>
#include <map>
#include <random>

#include "berberis/runtime_primitives/recovery_points.h"

namespace berberis {

namespace {

TEST(RecoveryPoints, Empty) {
  RecoveryPoints points;
  EXPECT_EQ(points.Find(0x1000), 0u);
}

TEST(RecoveryPoints, SecondRegionBelowFirst) {
  RecoveryPoints points;
  points.Add(0x2000, 0x2100);
  points.Add(0x2010, 0x2110);
  points.Add(0x3000, 0x3100);
  points.Add(0x1000, 0x1100);
  points.Add(0x1010, 0x1110);
  points.Add(0x1020, 0x1120);
  EXPECT_EQ(points.Find(0x2000), 0x2100u);
  EXPECT_EQ(points.Find(0x2010), 0x2110u);
  EXPECT_EQ(points.Find(0x3000), 0x3100u);
  EXPECT_EQ(points.Find(0x1000), 0x1100u);
  EXPECT_EQ(points.Find(0x1010), 0x1110u);
  EXPECT_EQ(points.Find(0x1020), 0x1120u);
  for (uintptr_t addr : {0xfff, 0x1001, 0x1021, 0x1fff, 0x2001, 0x2011, 0x3001}) {
    EXPECT_EQ(points.Find(addr), 0u);
  }
}

TEST(RecoveryPoints, SameAsMap) {
  std::mt19937 rng(1);
  RecoveryPoints points;
  std::map<uintptr_t, uintptr_t> expected;
  for (uintptr_t recovery = 1; recovery < 2000;) {
    const uintptr_t start = rng() % 4096;
    for (int i = rng() % 5; i > 0; i--) {
      const uintptr_t fault = start + rng() % 64;
      points.Add(fault, recovery);
      expected[fault] = recovery++;
    }
  }
  for (uintptr_t addr = 0; addr < 4096 + 64; addr++) {
    auto it = expected.find(addr);
    ASSERT_EQ(points.Find(addr), it == expected.end() ? 0 : it->second) << addr;
  }
}

TEST(RecoveryPoints, DenseUnalignedFaultsAcrossBoundaries) {
  RecoveryPoints points;
  constexpr unsigned kCount = 65537;
  for (unsigned i = 0; i < kCount; ++i) {
    // Consecutive faults can share a target, including one below the fault.
    points.Add(65535 + i, 1024 + i / 3);
  }
  for (unsigned i = 0; i < kCount; ++i) {
    ASSERT_EQ(points.Find(65535 + i), 1024 + i / 3);
  }
  EXPECT_EQ(points.Find(65534), 0u);
  EXPECT_EQ(points.Find(65535 + kCount), 0u);
}

TEST(RecoveryPoints, SparseThenDenseWithOverlappingRuns) {
  RecoveryPoints points;
  for (unsigned i = 1; i <= 1025; ++i) {
    points.Add(i * 65536, (i % 2 ? 1u << 30 : 0) + i);
    if (i == 40) {
      points.Add(i * 65536 + 1, 77);
    }
  }
  // Start a new increasing run below the previous one. Keep entries in its gaps.
  constexpr unsigned kStart = 40 * 65536;
  for (unsigned i = 0; i <= 4096; ++i) {
    points.Add(kStart + 2 * i, i + 1);
  }
  points.Add(kStart, 0);
  EXPECT_EQ(points.Find(kStart), 0u);
  for (unsigned i = 1; i <= 4096; ++i) {
    ASSERT_EQ(points.Find(kStart + 2 * i), i + 1);
    ASSERT_EQ(points.Find(kStart + 2 * i - 1), i == 1 ? 77u : 0u);
  }
  for (unsigned i = 1; i <= 1025; ++i) {
    if (i != 40) {
      ASSERT_EQ(points.Find(i * 65536), (i % 2 ? 1u << 30 : 0) + i);
    }
  }
}

TEST(RecoveryPoints, FullWidthKeysAndTargets) {
  RecoveryPoints points;
  constexpr HostCodeAddr kLast = ~HostCodeAddr{0};
  points.Add(1, kLast);
  points.Add(kLast - 1, 1);
  points.Add(kLast, kLast - 2);
  EXPECT_EQ(points.Find(1), kLast);
  EXPECT_EQ(points.Find(kLast - 1), 1u);
  EXPECT_EQ(points.Find(kLast), kLast - 2);
  EXPECT_EQ(points.Find(kLast - 2), 0u);
  if constexpr (sizeof(uintptr_t) > sizeof(HostCodeAddr)) {
    EXPECT_EQ(points.Find(uintptr_t{kLast} + 2), 0u);
  }
}

}  // namespace

}  // namespace berberis
