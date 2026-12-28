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

#include <optional>

#include "berberis/assembler/x86_64.h"

#include "allocator.h"
#include "register_maintainer.h"

namespace berberis {

namespace {

using Assembler = x86_64::Assembler;

TEST(Arm64LiteAllocator, MappingsFromTheFrontTempsFromTheBack) {
  GpRegAllocator allocator;
  EXPECT_EQ(allocator.Alloc(), Assembler::rbx);
  EXPECT_EQ(allocator.Alloc(), Assembler::rcx);
  EXPECT_EQ(allocator.AllocTemp(), Assembler::rdx);
  EXPECT_EQ(allocator.AllocTemp(), Assembler::r15);
  EXPECT_EQ(allocator.AllocTempIf([](auto reg) { return reg != Assembler::r14; }), Assembler::r13);
  EXPECT_EQ(allocator.AllocTempIf([](auto) { return false; }), std::nullopt);
  EXPECT_EQ(allocator.AllocTemp(), Assembler::r14);
  EXPECT_TRUE(allocator.IsTemp(Assembler::r14));
  EXPECT_FALSE(allocator.IsTemp(Assembler::rbx));
  EXPECT_FALSE(allocator.IsTemp(Assembler::rax));
  EXPECT_FALSE(allocator.IsTemp(Assembler::no_register));
  allocator.FreeTemps();
  EXPECT_FALSE(allocator.IsTemp(Assembler::r14));
  EXPECT_EQ(allocator.AllocTemp(), Assembler::rdx);
}

TEST(Arm64LiteAllocator, TempsLeaveTheMappingsAlone) {
  GpRegAllocator allocator;
  for (uint32_t i = 0; i < GpRegAllocator::kMaxPermanent; i++) {
    EXPECT_TRUE(allocator.CanAddPermanent());
    EXPECT_EQ(allocator.Alloc(), kAllocatableRegisters<Assembler::Register>[i]);
  }
  EXPECT_FALSE(allocator.CanAddPermanent());
  EXPECT_EQ(allocator.Alloc(), std::nullopt);
  for (uint32_t i = 0; i < GpRegAllocator::kReservedTempRegs; i++) {
    EXPECT_NE(allocator.AllocTemp(), std::nullopt);
  }
  EXPECT_EQ(allocator.AllocTemp(), std::nullopt);
}

TEST(Arm64LiteAllocator, PromotedTempReplacesMapping) {
  GpRegAllocator allocator;
  EXPECT_EQ(allocator.Alloc(), Assembler::rbx);
  EXPECT_EQ(allocator.AllocTemp(), Assembler::rdx);
  allocator.Release(Assembler::rbx);
  allocator.PromoteTemp(Assembler::rdx);
  EXPECT_FALSE(allocator.IsTemp(Assembler::rdx));
  // Reserved up to the end of the instruction.
  EXPECT_EQ(allocator.Alloc(), Assembler::rcx);
  allocator.FreeTemps();
  EXPECT_EQ(allocator.Alloc(), Assembler::rbx);
  EXPECT_EQ(allocator.AllocTemp(), Assembler::r15);
}

TEST(Arm64LiteAllocator, RenameRepeatedlyAtCapacity) {
  GpRegAllocator allocator;
  auto home = allocator.Alloc();
  ASSERT_TRUE(home);
  for (uint32_t i = 1; i < GpRegAllocator::kMaxPermanent; ++i) {
    ASSERT_TRUE(allocator.Alloc());
  }
  for (int round = 0; round < 64; ++round) {
    ASSERT_FALSE(allocator.CanAddPermanent());
    auto next = allocator.AllocTemp();
    ASSERT_TRUE(next);
    ASSERT_NE(next, home);
    allocator.Replace(*home, *next);
    EXPECT_FALSE(allocator.IsTemp(*next));
    EXPECT_FALSE(allocator.CanAddPermanent());
    // Neither home can be reused until the end of the instruction.
    EXPECT_FALSE(allocator.AllocTempIf([&](auto reg) { return reg == *home || reg == *next; }));
    for (uint32_t i = 1; i < GpRegAllocator::kReservedTempRegs; ++i) {
      ASSERT_TRUE(allocator.AllocTemp());
    }
    EXPECT_FALSE(allocator.AllocTemp());
    allocator.FreeTemps();
    // Only the old mapping can now be reused.
    EXPECT_EQ(allocator.AllocTempIf([&](auto reg) { return reg == *home; }), home);
    EXPECT_FALSE(allocator.AllocTempIf([&](auto reg) { return reg == *next; }));
    allocator.FreeTemps();
    home = next;
  }
  allocator.Release(*home);
  EXPECT_TRUE(allocator.CanAddPermanent());
  allocator.FreeTemps();
  EXPECT_TRUE(allocator.Alloc());
  EXPECT_FALSE(allocator.CanAddPermanent());
}

TEST(Arm64LiteRegisterFileMaintainer, Masks) {
  RegisterFileMaintainer<Assembler::Register, 31> maintainer;
  EXPECT_EQ(maintainer.mapped(), 0u);
  EXPECT_EQ(maintainer.modified(), 0u);
  maintainer.Map(0, Assembler::rbx);
  maintainer.Map(30, Assembler::r8);
  maintainer.NoticeModified(30);
  EXPECT_TRUE(maintainer.IsMapped(0));
  EXPECT_FALSE(maintainer.IsMapped(1));
  EXPECT_EQ(maintainer.GetMapped(0), Assembler::rbx);
  EXPECT_EQ(maintainer.GetMapped(30), Assembler::r8);
  EXPECT_EQ(maintainer.mapped(), (1u << 30) | 1u);
  EXPECT_EQ(maintainer.modified(), 1u << 30);
  maintainer.Map(30, Assembler::r9);
  EXPECT_EQ(maintainer.GetMapped(30), Assembler::r9);
}

}  // namespace

}  // namespace berberis
