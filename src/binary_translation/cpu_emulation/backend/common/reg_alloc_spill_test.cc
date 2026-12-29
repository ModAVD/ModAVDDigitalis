/*
 * Copyright (C) 2026 Digitalis Team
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

#include <iterator>
#include <tuple>

#include "berberis/backend/common/lifetime.h"
#include "berberis/backend/common/reg_alloc.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_builder.h"
#include "berberis/base/arena_alloc.h"

#include "reg_alloc_internal.h"

namespace berberis::x86_64 {
namespace {

// Use preassigned registers to make the allocator's final spill cleanup
// independent of its choices of spill victims and physical registers.
class RegAllocSpillTest : public ::testing::Test {
 protected:
  Arena arena;
  MachineIR ir{&arena};
  MachineIRBuilder builder{&ir};
  MachineBasicBlock* bb = ir.NewBasicBlock();

  void SetUp() override {
    ir.ReserveArgs(32);
    builder.StartBasicBlock(bb);
  }

  MachineReg SpillSlot() {
    return MachineReg::CreateSpilledRegFromIndex(ir.SpillSlotOffset(ir.AllocSpill()));
  }

  Copy* Move(MachineReg dst, MachineReg src) {
    return builder.Gen<Copy>(dst, src, kMeta<&kGeneralReg64>);
  }
};

TEST_F(RegAllocSpillTest, ForwardsTwoIndependentSpillsWithoutChangingConsumers) {
  const auto a = SpillSlot(), b = SpillSlot();
  Move(a, MachineRegs::kR8);
  Move(b, MachineRegs::kR9);
  builder.Gen<MovqRegImm>(MachineRegs::kRCX, 56);
  auto* reload_a = Move(MachineRegs::kRAX, a);
  auto* mask = builder.Gen<BzhiqRegRegReg>(
      MachineRegs::kRCX, MachineRegs::kRAX, MachineRegs::kRCX, kMachineRegFLAGS);
  auto* reload_b = Move(MachineRegs::kRAX, b);
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  EXPECT_EQ(bb->insn_list().size(), 5u);
  EXPECT_EQ(reload_a->RegAt(1), MachineRegs::kR8);
  EXPECT_EQ(reload_b->RegAt(1), MachineRegs::kR9);
  EXPECT_EQ(reload_a->RegAt(0), MachineRegs::kRAX);
  EXPECT_EQ(reload_b->RegAt(0), MachineRegs::kRAX);
  EXPECT_EQ(mask->RegAt(1), MachineRegs::kRAX);
}

TEST_F(RegAllocSpillTest, ForwardsMixedWidthGeneralRegisterCopies) {
  const auto a = SpillSlot(), b = SpillSlot();
  Move(a, MachineRegs::kR8);
  builder.Gen<Copy>(b, MachineRegs::kR9, kMeta<&kGeneralReg32>);
  builder.Gen<MovqRegImm>(MachineRegs::kRCX, 7);
  auto* low = builder.Gen<Copy>(MachineRegs::kRAX, a, kMeta<&kGeneralReg32>);
  auto* full = Move(MachineRegs::kRDX, b);
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  EXPECT_EQ(bb->insn_list().size(), 4u);
  EXPECT_EQ(low->RegAt(1), MachineRegs::kR8);
  EXPECT_EQ(full->RegAt(1), MachineRegs::kR9);
  EXPECT_EQ(low->RegKindAt(0).RegClass(), &kGeneralReg32);
  EXPECT_EQ(full->RegKindAt(0).RegClass(), &kGeneralReg64);
}

TEST_F(RegAllocSpillTest, DropsOverwrittenSpillsAndUnchangedWriteback) {
  const auto slot = SpillSlot();
  Move(slot, MachineRegs::kR8);
  builder.Gen<MovlRegImm>(MachineRegs::kR8, 1);
  auto* last = Move(slot, MachineRegs::kR8);
  auto* read = Move(MachineRegs::kR9, slot);
  Move(slot, MachineRegs::kR9);
  auto* again = Move(MachineRegs::kRDX, slot);
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  EXPECT_EQ(bb->insn_list().size(), 5u);
  EXPECT_EQ(*std::next(bb->insn_list().begin()), last);
  EXPECT_EQ(read->RegAt(1), slot);
  EXPECT_EQ(again->RegAt(1), slot);
}

TEST_F(RegAllocSpillTest, KeepsWritesVisibleToInterveningReadsAndFaults) {
  const auto slot = SpillSlot();
  auto* first = Move(slot, MachineRegs::kR8);
  auto* read = Move(MachineRegs::kR9, slot);
  Move(slot, MachineRegs::kR10);
  auto* guarded = builder.Gen<MovqRegImm>(MachineRegs::kRCX, 7);
  guarded->set_recovery_pc(0x2000);
  Move(slot, MachineRegs::kR11);
  Move(MachineRegs::kRDX, slot);
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  EXPECT_EQ(bb->insn_list().size(), 7u);
  EXPECT_EQ(bb->insn_list().front(), first);
  EXPECT_EQ(read->RegAt(1), slot);
  EXPECT_EQ(guarded->recovery_pc(), 0x2000u);
}

TEST_F(RegAllocSpillTest, PreservesImplicitAndPartialClobbers) {
  const auto a = SpillSlot(), b = SpillSlot();
  Move(a, MachineRegs::kRDX);
  builder.Gen<CqoRegReg>(MachineRegs::kRAX, MachineRegs::kRDX);
  auto* reload_a = Move(MachineRegs::kRAX, a);
  Move(b, MachineRegs::kRCX);
  builder.Gen<MovlRegImm>(MachineRegs::kRCX, 1);
  auto* reload_b = builder.Gen<Copy>(MachineRegs::kRAX, b, kMeta<&kGeneralReg32>);
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  EXPECT_EQ(reload_a->RegAt(1), a);
  EXPECT_EQ(reload_b->RegAt(1), b);
  EXPECT_EQ(bb->insn_list().size(), 7u);
}

TEST_F(RegAllocSpillTest, PreservesRecoveryPointsAndSharedSlots) {
  const auto a = SpillSlot(), b = SpillSlot(), c = SpillSlot();
  Move(a, MachineRegs::kR8);
  auto* guarded = builder.Gen<MovqRegImm>(MachineRegs::kRCX, 7);
  guarded->set_recovery_pc(0x1000);
  auto* reload_a = Move(MachineRegs::kRAX, a);
  Move(b, MachineRegs::kR9);
  auto* reload_b = Move(MachineRegs::kRAX, b);
  Move(c, MachineRegs::kR8);
  auto* other = ir.NewBasicBlock();
  builder.Gen<Branch>(other);
  ir.AddEdge(bb, other);
  builder.StartBasicBlock(other);
  auto* reload_c = Move(MachineRegs::kRAX, c);
  auto* second_b = Move(MachineRegs::kRCX, b);
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  EXPECT_EQ(guarded->recovery_pc(), 0x1000u);
  EXPECT_EQ(reload_a->RegAt(1), a);
  EXPECT_EQ(reload_b->RegAt(1), b);
  EXPECT_EQ(reload_c->RegAt(1), c);
  EXPECT_EQ(second_b->RegAt(1), b);
}

TEST_F(RegAllocSpillTest, ForwardsReloadAfterDeadStoreElimination) {
  const auto slot = SpillSlot();
  Move(slot, MachineRegs::kR8);
  builder.Gen<MovlRegImm>(MachineRegs::kR8, 1);
  Move(slot, MachineRegs::kR9);
  auto* reload = Move(MachineRegs::kRAX, slot);
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  // Dead store erased (refs 3 -> 2), letting the remaining store->reload fold.
  EXPECT_EQ(bb->insn_list().size(), 3u);
  EXPECT_EQ(reload->RegAt(1), MachineRegs::kR9);
}

// One lifetime evicts two from a register: the first of these continues at 100
// and the second at 60, in the hole of the first. Allocation walks the list in
// order, so the pieces must come out sorted.
TEST_F(RegAllocSpillTest, KeepsOrderOfLifetimesSplitFromSeveralSpills) {
  // Written at 'begin', read last at 'end' - 1.
  auto add_range = [this](VRegLifetime* lifetime, MachineReg reg, int begin, int end) {
    bb->insn_list().push_back(ir.NewInsn<Copy>(reg, reg, &kGeneralReg64));
    MachineInsnListPosition pos(&bb->insn_list(), std::prev(bb->insn_list().end()));
    lifetime->AppendAccess(VRegAccess(pos, 0, begin, begin + 1));
    lifetime->AppendAccess(VRegAccess(pos, 1, end - 1, end));
  };
  VRegLifetime first(&arena), second(&arena), evicting(&arena);
  auto reg = ir.AllocVReg();
  add_range(&first, reg, 10, 20);
  add_range(&first, reg, 100, 110);
  add_range(&second, ir.AllocVReg(), 30, 61);
  add_range(&evicting, ir.AllocVReg(), 35, 105);

  HardRegAllocation allocation(&arena);
  ASSERT_TRUE(allocation.TryAssign(&first));
  ASSERT_TRUE(allocation.TryAssign(&second));
  ASSERT_FALSE(allocation.TryAssign(&evicting));
  ASSERT_LT(std::get<0>(allocation.ConsiderSpill(&evicting)), kInfiniteSpillWeight);
  VRegLifetimeList lifetimes(&arena);
  allocation.SpillAndAssign(&evicting, 0, &lifetimes, lifetimes.end());

  ASSERT_EQ(lifetimes.size(), 2u);
  EXPECT_EQ(lifetimes.front().begin(), 60);
  EXPECT_EQ(lifetimes.back().begin(), 100);
}

// Two lifetimes share a register because one has a hole. Spilling both must
// leave the remaining accesses in order: the allocator CHECKs that.
TEST_F(RegAllocSpillTest, SpillsTwoLifetimesOfOneRegisterInOrder) {
  auto append = [&](VRegLifetime* lifetime, int begin) {
    builder.Gen<CmpqRegImm>(ir.AllocVReg(), 0, kMachineRegFLAGS);
    MachineInsnListPosition pos(&bb->insn_list(), std::prev(bb->insn_list().end()));
    lifetime->AppendAccess(VRegAccess(pos, 0, begin, begin + 1));
  };
  VRegLifetime with_hole(&arena, 0), in_hole(&arena, 2), next(&arena, 5);
  append(&with_hole, 0);
  with_hole.StartLiveRange(20);
  append(&with_hole, 20);
  append(&in_hole, 2);
  append(&in_hole, 9);
  append(&next, 5);
  append(&next, 24);

  HardRegAllocation allocation(&arena);
  ASSERT_TRUE(allocation.TryAssign(&with_hole));
  ASSERT_TRUE(allocation.TryAssign(&in_hole));
  ASSERT_FALSE(allocation.TryAssign(&next));
  ASSERT_LT(std::get<0>(allocation.ConsiderSpill(&next)), kInfiniteSpillWeight);
  VRegLifetimeList lifetimes(&arena);
  allocation.SpillAndAssign(&next, 0, &lifetimes, lifetimes.end());
  ASSERT_EQ(lifetimes.size(), 2u);
  EXPECT_EQ(lifetimes.front().begin(), 9);
  EXPECT_EQ(lifetimes.back().begin(), 20);
}

// The evicted lifetime conflicts with the new one in its last access. Only that
// access is allocated again: the one before it has its register already.
TEST_F(RegAllocSpillTest, SeparatesConflictingLastAccess) {
  auto append = [&](VRegLifetime* lifetime, auto reg_class, int begin) {
    bb->insn_list().push_back(ir.NewInsn<Copy>(ir.AllocVReg(), ir.AllocVReg(), reg_class));
    MachineInsnListPosition pos(&bb->insn_list(), std::prev(bb->insn_list().end()));
    lifetime->AppendAccess(VRegAccess(pos, 1, begin, begin + 1));
  };
  VRegLifetime evicted(&arena, 0), next(&arena, 10);
  append(&evicted, kMeta<&kRAX>, 0);
  append(&evicted, kMeta<&kGeneralReg64>, 10);
  append(&next, kMeta<&kRAX>, 10);
  append(&next, kMeta<&kRAX>, 20);

  HardRegAllocation allocation(&arena);
  ASSERT_TRUE(allocation.TryAssign(&evicted));
  ASSERT_FALSE(allocation.TryAssign(&next));
  const auto [weight, split_kind] = allocation.ConsiderSpill(&next);
  ASSERT_LT(weight, kInfiniteSpillWeight);
  ASSERT_EQ(split_kind, SPLIT_CONFLICT_WITH_ACCESS_SEPARATION);
  VRegLifetimeList lifetimes(&arena);
  allocation.SpillAndAssign(&next, 0, &lifetimes, lifetimes.end());
  ASSERT_EQ(lifetimes.size(), 1u);
  EXPECT_EQ(lifetimes.front().begin(), 10);
  EXPECT_EQ(evicted.begin(), 0);
  EXPECT_EQ(evicted.end(), 1);
}

// More scalars than XMM registers. The last access of each before the spill
// writes 4 bytes, but the store at the end reads all 16.
TEST_F(RegAllocSpillTest, SpillsWholeSimdRegisters) {
  constexpr int kScalars = 20;
  MachineReg regs[kScalars];
  for (auto& reg : regs) {
    reg = ir.AllocVReg();
    builder.Gen<MovdqaXRegOp>(reg, {.base = kMachineRegRBP, .disp = 0x100});
    builder.Gen<AddssXRegXReg, kNoSSA>(reg, reg);
  }
  for (auto& reg : regs) {
    builder.Gen<MovdqaOpXReg>({.base = kMachineRegRBP, .disp = 0x100}, reg);
  }
  builder.Gen<Jump>(kNullGuestAddr);
  AllocRegs(&ir);
  int spill_copies = 0;
  for (auto* insn : bb->insn_list()) {
    if (insn->is_copy() && (insn->RegAt(0).IsSpilledReg() || insn->RegAt(1).IsSpilledReg())) {
      EXPECT_EQ(insn->RegKindAt(0).RegClass(), &kXmmReg);
      spill_copies++;
    }
  }
  EXPECT_GT(spill_copies, 0);
}
}  // namespace
}  // namespace berberis::x86_64
