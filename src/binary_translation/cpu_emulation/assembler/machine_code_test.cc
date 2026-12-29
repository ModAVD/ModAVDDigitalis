/*
 * Copyright (C) 2014 The Android Open Source Project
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

#include <bit>
#include <cstdint>
#include <cstring>

#include "berberis/assembler/machine_code.h"

namespace berberis {

namespace {

TEST(MachineCodeTest, Add) {
  MachineCode mc;

  mc.AddU8(0x00);
  mc.Add<uint16_t>(0x0201);
  mc.Add<uint32_t>(0x0605'0403);
  mc.AddU8(0x07);

  uint8_t out[128]{};

  ASSERT_GT(sizeof(out), mc.install_size());
  mc.InstallUnsafe(out, nullptr);

  EXPECT_EQ(0x00, out[0]);
  EXPECT_EQ(0x01, out[1]);
  EXPECT_EQ(0x02, out[2]);
  EXPECT_EQ(0x03, out[3]);
  EXPECT_EQ(0x04, out[4]);
  EXPECT_EQ(0x05, out[5]);
  EXPECT_EQ(0x06, out[6]);
  EXPECT_EQ(0x07, out[7]);
}

TEST(MachineCodeTest, AdjacentFieldsAtCapacityBoundary) {
  MachineCode paired;
  MachineCode singles;
  for (int i = 0; i < 1023; ++i) {
    paired.AddU8(0x75);
    singles.AddU8(0x75);
  }
  for (int i = 0; i < 1024; ++i) {
    const int16_t sib = static_cast<int16_t>(0xa480 + i);
    const int32_t disp = -5000 - i;
    paired.AddPair(sib, disp);
    paired.AddPair(uint8_t{0x45}, int8_t{-128});
    singles.Add(sib);
    singles.Add(disp);
    singles.AddU8(0x45);
    singles.Add<int8_t>(-128);
  }
  ASSERT_EQ(paired.install_size(), singles.install_size());
  EXPECT_EQ(memcmp(paired.AddrAs<uint8_t>(0), singles.AddrAs<uint8_t>(0), paired.install_size()), 0);
  paired.Reset();
  paired.AddPair(uint8_t{0x80}, int32_t{127});
  EXPECT_EQ(paired.install_size(), 5u);
  EXPECT_EQ(*paired.AddrAs<uint8_t>(0), 0x80);
}

TEST(MachineCodeTest, KeepsCodeWhenItGrows) {
  constexpr uint32_t kNumWords = 10000;
  const uint8_t sequence[5000] = {1, 2, 3};
  MachineCode mc;

  // The code generated after Reset() takes the place of the old one.
  for (int i = 0; i < 2; ++i) {
    mc.Reset();
    EXPECT_EQ(mc.code_offset(), 0u);
    for (uint32_t word = 0; word < kNumWords; ++word) {
      mc.Add(word + i);
    }
    mc.AddSequence(sequence, sizeof(sequence));
    mc.AddU8(0xff);
    ASSERT_EQ(mc.install_size(), kNumWords * sizeof(uint32_t) + sizeof(sequence) + 1);

    for (uint32_t word = 0; word < kNumWords; ++word) {
      ASSERT_EQ(*mc.AddrAs<uint32_t>(word * sizeof(uint32_t)), word + i);
    }
    const uint32_t offset = kNumWords * sizeof(uint32_t);
    EXPECT_EQ(memcmp(mc.AddrAs<uint8_t>(offset), sequence, sizeof(sequence)), 0);
    EXPECT_EQ(*mc.AddrAs<uint8_t>(offset + sizeof(sequence)), 0xff);
  }
}

TEST(MachineCodeTest, RelocRecoveryPoint) {
  MachineCode mc;

  mc.AddU8(0xde);
  mc.AddU8(0xad);
  mc.AddU8(0xbe);
  mc.AddU8(0xef);

  mc.AddRelocation(0, RelocationType::RelocRecoveryPoint, 1, 3);

  uint8_t out[128]{};
  RecoveryMap rec;

  ASSERT_GT(sizeof(out), mc.install_size());
  mc.InstallUnsafe(out, &rec);

  EXPECT_EQ(0xad, out[1]);
  EXPECT_EQ(0xef, out[3]);

  auto fault_addr = std::bit_cast<uintptr_t>(&out[1]);
  auto recovery_addr = std::bit_cast<uintptr_t>(&out[3]);

  EXPECT_EQ(recovery_addr, rec[fault_addr]);
}

TEST(MachineCodeTest, RelocAbsToDisp32) {
  MachineCode mc;

  mc.AddU8(0xf1);
  mc.Add<uint32_t>(0xcccc'cccc);
  mc.AddU8(0xf6);
  mc.Add<uint32_t>(0xcccc'cccc);
  mc.AddU8(0xfb);

  // Relocate absolute addresses from 'out' to ensure displacement limit.
  uint8_t out[128]{};

  mc.AddRelocation(
      1, RelocationType::RelocAbsToDisp32, 0, std::bit_cast<intptr_t>(&out) + 128);  // 128 (0x80)
  mc.AddRelocation(
      6, RelocationType::RelocAbsToDisp32, 6, std::bit_cast<intptr_t>(&out));  //  -6 (0xfa)

  ASSERT_GT(sizeof(out), mc.install_size());
  mc.InstallUnsafe(out, nullptr);

  EXPECT_EQ(0xf1, out[0]);
  EXPECT_EQ(0x80, out[1]);
  EXPECT_EQ(0x00, out[2]);
  EXPECT_EQ(0x00, out[3]);
  EXPECT_EQ(0x00, out[4]);
  EXPECT_EQ(0xf6, out[5]);
  EXPECT_EQ(0xfa, out[6]);
  EXPECT_EQ(0xff, out[7]);
  EXPECT_EQ(0xff, out[8]);
  EXPECT_EQ(0xff, out[9]);
  EXPECT_EQ(0xfb, out[10]);
}

}  // namespace

}  // namespace berberis
