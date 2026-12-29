/*
 * Copyright (C) 2026 utzcoz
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

#include "berberis/backend/x86_64/guest_flags_optimizer.h"

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_builder.h"
#include "berberis/backend/x86_64/machine_ir_check.h"
#include "berberis/backend/x86_64/machine_ir_opt.h"
#include "berberis/base/algorithm.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state_arch.h"

namespace berberis::x86_64 {

namespace {

using Cond = CodeEmitter::Condition;

constexpr int32_t kFlagsDisp = offsetof(ThreadState, cpu.flags);

constexpr int32_t RegDisp(int reg) {
  return offsetof(ThreadState, cpu.x) + reg * 8;
}

class GuestFlagsOptimizerTest : public ::testing::Test {
 protected:
  GuestFlagsOptimizerTest() : ir_(&arena_), builder_(&ir_), flags_(ir_.AllocVReg()) {
    auto* entry = ir_.NewBasicBlock();
    first_ = ir_.NewBasicBlock();
    ir_.AddEdge(entry, first_);
    builder_.StartBasicBlock(entry);
    builder_.Gen<Branch>(first_);
    builder_.StartBasicBlock(first_);
  }

  MachineReg Get(int reg) {
    MachineReg value = ir_.AllocVReg();
    builder_.GenGet(value, RegDisp(reg));
    return value;
  }

  // The frontend's EmitMaterializeNZCV.
  void StoreNZCV(bool is_sub) {
    MachineReg raw = ir_.AllocVReg();
    builder_.Gen<ReadFlagsWithOverflow>(raw, flags_);
    builder_.Gen<AndlRegImm, kNoSSA>(raw, kFlagsNZCVMask, flags_);
    if (is_sub) {
      builder_.Gen<XorlRegImm, kNoSSA>(raw, CPUState::kFlagCarry, flags_);
    }
    builder_.Gen<MovwOpReg>({.base = kCPUStatePointer, .disp = kFlagsDisp}, raw);
  }

  // CMP Xreg, #imm.
  void Compare(int reg, int32_t imm) {
    builder_.Gen<CmpqRegImm>(Get(reg), imm, flags_);
    StoreNZCV(/*is_sub=*/true);
  }

  // SUBS Xreg, Xreg, #imm.
  void Subtract(int reg, int32_t imm) {
    MachineReg result = ir_.AllocVReg();
    builder_.Gen<Copy>(result, Get(reg), kMeta<&kGeneralReg64>);
    builder_.Gen<SubqRegImm, kNoSSA>(result, imm, flags_);
    StoreNZCV(/*is_sub=*/true);
    builder_.GenPut(RegDisp(reg), result);
  }

  // ADDS Xreg, Xreg, Xother.
  void Add(int reg, int other) {
    MachineReg result = ir_.AllocVReg();
    builder_.Gen<Copy>(result, Get(reg), kMeta<&kGeneralReg64>);
    builder_.Gen<AddqRegReg, kNoSSA>(result, Get(other), flags_);
    StoreNZCV(/*is_sub=*/false);
    builder_.GenPut(RegDisp(reg), result);
  }

  // The frontend's AddSubWithCarry without the store of the flags.
  template <template <typename> typename Op>
  const berberis::MachineInsn* AddWithCarry(int reg, int other, bool is_sub) {
    MachineReg result = ir_.AllocVReg();
    MachineReg operand = Get(other);
    builder_.Gen<Copy>(result, Get(reg), kMeta<&kGeneralReg64>);
    MachineReg value = ir_.AllocVReg();
    builder_.Gen<MovwRegOp>(value, {.base = kCPUStatePointer, .disp = kFlagsDisp});
    builder_.Gen<BtqRegImm>(value, kFlagCarryBit, flags_);
    if (is_sub) {
      builder_.Gen<Cmc, kNoSSA>(flags_);
    }
    const auto* insn = builder_.Gen<Op, kNoSSA>(result, operand, flags_);
    builder_.GenPut(RegDisp(reg), result);
    return insn;
  }

  // LDR X20, [Xreg], which ends the block. Returns the recovery block.
  MachineBasicBlock* Load(int reg) {
    MachineReg base = Get(reg);
    MachineReg value = ir_.AllocVReg();
    builder_.Gen<MovqRegOp>(value, {.base = base});
    auto* bb = builder_.bb();
    auto* next = ir_.NewBasicBlock();
    auto* recovery = ir_.NewBasicBlock();
    ir_.AddEdge(bb, next);
    ir_.AddEdge(bb, recovery);
    builder_.SetRecoveryPointAtLastInsn(recovery);
    builder_.Gen<Branch>(next);
    builder_.StartBasicBlock(recovery);
    builder_.Gen<Jump>(kNullGuestAddr, Jump::Kind::kExitGeneratedCode);
    builder_.StartBasicBlock(next);
    builder_.GenPut(RegDisp(20), value);
    return recovery;
  }

  // B.EQ or, with is_carry, B.CS, the way EmitCondBranch reads cpu.flags.
  // Continues in the block of the path not taken; returns the taken one.
  MachineBasicBlock* BranchOnNZCV(bool is_carry) {
    MachineReg value = ir_.AllocVReg();
    builder_.Gen<MovwRegOp>(value, {.base = kCPUStatePointer, .disp = kFlagsDisp});
    builder_.Gen<TestwRegImm>(value, is_carry ? CPUState::kFlagCarry : CPUState::kFlagZero, flags_);
    auto* bb = builder_.bb();
    auto* taken = ir_.NewBasicBlock();
    auto* next = ir_.NewBasicBlock();
    ir_.AddEdge(bb, taken);
    ir_.AddEdge(bb, next);
    builder_.Gen<CondBranch>(Cond::kNotZero, taken, next, flags_);
    builder_.StartBasicBlock(next);
    return taken;
  }

  void Exit(MachineBasicBlock* bb) {
    builder_.StartBasicBlock(bb);
    builder_.Gen<Jump>(kNullGuestAddr);
  }

  void Optimize() {
    ASSERT_EQ(CheckMachineIR(ir_), kMachineIRCheckSuccess);
    RemoveCriticalEdges(&ir_);
    OptimizeGuestFlags(&ir_);
    ASSERT_EQ(CheckMachineIR(ir_), kMachineIRCheckSuccess);
  }

  static int Count(const MachineBasicBlock* bb, MachineOpcode opcode) {
    int count = 0;
    for (const auto* insn : bb->insn_list()) {
      count += insn->opcode() == opcode;
    }
    return count;
  }

  static int CountFlagStores(const MachineBasicBlock* bb) {
    int count = 0;
    for (const auto* insn : bb->insn_list()) {
      count += insn->opcode() == kMachineOpMovwMemBaseDispReg && insn->RegAt(0) == kCPUStatePointer;
    }
    return count;
  }

  Arena arena_;
  MachineIR ir_;
  MachineIRBuilder builder_;
  MachineReg flags_;
  MachineBasicBlock* first_;
};

TEST_F(GuestFlagsOptimizerTest, OverwrittenFlagsMoveToRecoveryBlock) {
  Compare(0, 5);
  auto* recovery = Load(1);
  Compare(2, 6);
  auto* last = builder_.bb();
  builder_.Gen<Jump>(kNullGuestAddr);
  Optimize();

  EXPECT_EQ(CountFlagStores(first_), 0);
  EXPECT_EQ(Count(first_, kMachineOpReadFlagsWithOverflow), 0);
  // The exit compares the guest register again: no host register stays occupied.
  ASSERT_EQ(recovery->insn_list().size(), 7u);
  const auto* get = recovery->insn_list().front();
  EXPECT_EQ(get->opcode(), kMachineOpMovqRegMemBaseDisp);
  EXPECT_EQ(AsMachineInsnX86_64(get)->disp(), static_cast<uint32_t>(RegDisp(0)));
  EXPECT_EQ(Count(recovery, kMachineOpCmpqRegImm), 1);
  EXPECT_EQ(CountFlagStores(recovery), 1);
  // The region exit still stores the second compare's flags.
  EXPECT_EQ(CountFlagStores(last), 1);
}

TEST_F(GuestFlagsOptimizerTest, FlagsTheContinuationReadsStay) {
  Compare(0, 5);
  auto* recovery = Load(1);
  MachineReg value = ir_.AllocVReg();
  builder_.Gen<MovwRegOp>(value, {.base = kCPUStatePointer, .disp = kFlagsDisp});
  builder_.GenPut(RegDisp(3), value);
  Compare(2, 6);
  builder_.Gen<Jump>(kNullGuestAddr);
  Optimize();

  EXPECT_EQ(CountFlagStores(first_), 1);
  EXPECT_EQ(CountFlagStores(recovery), 0);
}

TEST_F(GuestFlagsOptimizerTest, FlagsLiveAtRegionExitStay) {
  Compare(0, 5);
  auto* recovery = Load(1);
  builder_.Gen<Jump>(kNullGuestAddr);
  Optimize();

  EXPECT_EQ(CountFlagStores(first_), 1);
  EXPECT_EQ(CountFlagStores(recovery), 0);
}

TEST_F(GuestFlagsOptimizerTest, BranchBehindLoadRepeatsCompare) {
  Compare(0, 5);
  Load(1);
  auto* branch_bb = builder_.bb();
  auto* taken = BranchOnNZCV(/*is_carry=*/true);
  auto* not_taken = builder_.bb();
  Compare(2, 6);
  builder_.Gen<Jump>(kNullGuestAddr);
  Exit(taken);
  Optimize();

  EXPECT_EQ(Count(branch_bb, kMachineOpMovwRegMemBaseDisp), 0);
  auto it = branch_bb->insn_list().rbegin();
  ASSERT_EQ((*it)->opcode(), kMachineOpCondBranch);
  EXPECT_EQ(static_cast<const CondBranch*>(*it)->cond(), Cond::kNotCarry);
  EXPECT_EQ((*++it)->opcode(), kMachineOpCmpqRegImm);
  // Only the exit taken by the branch reads the flags.
  EXPECT_EQ(CountFlagStores(first_), 0);
  EXPECT_EQ(CountFlagStores(taken), 1);
  EXPECT_EQ(CountFlagStores(not_taken), 1);
}

TEST_F(GuestFlagsOptimizerTest, OverwrittenOperandIsRebuiltFromTheResult) {
  Subtract(0, 7);
  auto* recovery = Load(1);
  auto* branch_bb = builder_.bb();
  auto* taken = BranchOnNZCV(/*is_carry=*/false);
  Compare(2, 6);
  builder_.Gen<Jump>(kNullGuestAddr);
  Exit(taken);
  Optimize();

  EXPECT_EQ(CountFlagStores(first_), 0);
  // X0 holds the result: add the immediate back before comparing.
  EXPECT_EQ(Count(recovery, kMachineOpAddqRegImm), 1);
  EXPECT_EQ(Count(recovery, kMachineOpCmpqRegImm), 1);
  EXPECT_EQ(CountFlagStores(recovery), 1);
  // Equality needs the result alone.
  EXPECT_EQ(Count(branch_bb, kMachineOpTestqRegReg), 1);
}

TEST_F(GuestFlagsOptimizerTest, LoopLatchKeepsFlagsOnlyInItsExits) {
  auto* loop = ir_.NewBasicBlock();
  ir_.AddEdge(first_, loop);
  builder_.Gen<Branch>(loop);
  builder_.StartBasicBlock(loop);
  auto* recovery = Load(1);
  Subtract(0, 1);
  auto* latch = builder_.bb();
  auto* after = BranchOnNZCV(/*is_carry=*/false);
  auto* check = builder_.bb();
  auto* signal_exit = ir_.NewBasicBlock();
  builder_.Gen<CmpbOpImm>(
      {.base = kCPUStatePointer, .disp = offsetof(ThreadState, pending_signals_status)},
      kPendingSignalsPresent,
      flags_);
  builder_.Gen<CondBranch>(Cond::kEqual, signal_exit, loop, flags_);
  ir_.AddEdge(check, signal_exit);
  ir_.AddEdge(check, loop);
  builder_.StartBasicBlock(signal_exit);
  builder_.Gen<Jump>(kNullGuestAddr, Jump::Kind::kExitGeneratedCode);
  Exit(after);
  Optimize();

  EXPECT_EQ(CountFlagStores(latch), 0);
  EXPECT_EQ(Count(latch, kMachineOpReadFlagsWithOverflow), 0);
  EXPECT_EQ(CountFlagStores(check), 0);
  EXPECT_EQ(CountFlagStores(signal_exit), 1);
  EXPECT_EQ(CountFlagStores(after), 1);
  // Two definitions reach the load at the loop head, and both are overwritten.
  EXPECT_EQ(CountFlagStores(recovery), 0);
}

// The flags at the loop head are those of either compare.
TEST_F(GuestFlagsOptimizerTest, LoopHeadLoadsFlags) {
  Compare(0, 5);
  auto* head = ir_.NewBasicBlock();
  ir_.AddEdge(first_, head);
  builder_.Gen<Branch>(head);
  builder_.StartBasicBlock(head);
  auto* taken = BranchOnNZCV(/*is_carry=*/false);
  auto* latch = builder_.bb();
  Compare(2, 6);
  ir_.AddEdge(latch, head);
  builder_.Gen<Branch>(head);
  Exit(taken);
  Optimize();

  EXPECT_EQ(Count(head, kMachineOpMovwRegMemBaseDisp), 1);
  EXPECT_EQ(CountFlagStores(first_), 1);
  EXPECT_EQ(CountFlagStores(latch), 1);
}

// The compare can't be repeated behind a change of its operand.
TEST_F(GuestFlagsOptimizerTest, OperandChangedBehindCompareIsNotReused) {
  MachineReg value = Get(0);
  builder_.Gen<CmpqRegImm>(value, 5, flags_);
  StoreNZCV(/*is_sub=*/true);
  builder_.Gen<AddqRegImm, kNoSSA>(value, 1, ir_.AllocVReg());
  builder_.GenPut(RegDisp(0), value);
  auto* recovery = Load(1);
  Compare(2, 6);
  builder_.Gen<Jump>(kNullGuestAddr);
  Optimize();

  EXPECT_EQ(CountFlagStores(first_), 1);
  EXPECT_EQ(CountFlagStores(recovery), 0);
}

TEST_F(GuestFlagsOptimizerTest, CarryChainUsesHostCarry) {
  // ADDS X0, X0, X1; ADCS X2, X2, X3; SBC X4, X4, X5
  Add(0, 1);
  auto* adcs = AddWithCarry<AdcqRegReg>(2, 3, /*is_sub=*/false);
  StoreNZCV(/*is_sub=*/false);
  auto* sbc = AddWithCarry<SbbqRegReg>(4, 5, /*is_sub=*/true);
  builder_.Gen<Jump>(kNullGuestAddr);
  Optimize();

  EXPECT_EQ(Count(first_, kMachineOpBtqRegImm), 0);
  EXPECT_EQ(Count(first_, kMachineOpCmpqRegReg), 0);
  // Only the flags of ADCS are still needed, behind the SBC. The carry of an
  // addition has to be inverted for a subtraction.
  EXPECT_EQ(Count(first_, kMachineOpReadFlagsWithOverflow), 1);
  EXPECT_EQ(CountFlagStores(first_), 1);
  EXPECT_EQ(Count(first_, kMachineOpCmc), 1);
  bool seen_adcs = false, seen_sbc = false;
  for (const auto* insn : first_->insn_list()) {
    seen_adcs |= insn == adcs;
    seen_sbc |= insn == sbc;
    if (insn->opcode() == kMachineOpReadFlagsWithOverflow) {
      EXPECT_TRUE(seen_adcs && !seen_sbc);
    } else if (insn->opcode() == kMachineOpAndlRegImm) {
      EXPECT_TRUE(seen_sbc);
    }
  }
}

TEST_F(GuestFlagsOptimizerTest, OverwrittenCarryIsRebuiltByOneCompare) {
  Add(0, 1);
  // MUL: overwrites the host flags, but not the guest's.
  MachineReg product = ir_.AllocVReg();
  builder_.Gen<Copy>(product, Get(6), kMeta<&kGeneralReg64>);
  builder_.Gen<ImulqRegReg, kNoSSA>(product, Get(7), flags_);
  builder_.GenPut(RegDisp(6), product);
  auto* adc = AddWithCarry<AdcqRegReg>(2, 3, /*is_sub=*/false);
  Compare(0, 1);
  builder_.Gen<Jump>(kNullGuestAddr);
  Optimize();

  EXPECT_EQ(Count(first_, kMachineOpBtqRegImm), 0);
  EXPECT_EQ(Count(first_, kMachineOpCmc), 0);
  // The compare at the end also stores its flags; the one of ADDS are dead.
  EXPECT_EQ(Count(first_, kMachineOpReadFlagsWithOverflow), 1);
  auto it = std::find(first_->insn_list().begin(), first_->insn_list().end(), adc);
  ASSERT_NE(it, first_->insn_list().end());
  EXPECT_EQ((*std::prev(it))->opcode(), kMachineOpCmpqRegReg);
}

// CCMP X2, #6, #nzcv, EQ in front of B.EQ: the path that doesn't compare knows
// where the branch goes, the other one branches on its compare.
TEST_F(GuestFlagsOptimizerTest, ThreadsBranchBehindConditionalCompare) {
  for (uint16_t nzcv : {uint16_t{CPUState::kFlagZero}, uint16_t{CPUState::kFlagCarry}}) {
    Arena arena;
    MachineIR ir(&arena);
    MachineIRBuilder builder(&ir);
    const MachineReg flags = ir.AllocVReg(), value = ir.AllocVReg(), constant = ir.AllocVReg();
    const MachineReg operand = ir.AllocVReg(), raw = ir.AllocVReg();
    auto* entry = ir.NewBasicBlock();
    auto* compare = ir.NewBasicBlock();
    auto* immediate = ir.NewBasicBlock();
    auto* join = ir.NewBasicBlock();
    auto* taken = ir.NewBasicBlock();
    auto* not_taken = ir.NewBasicBlock();
    builder.StartBasicBlock(entry);
    builder.GenGet(operand, RegDisp(2));
    builder.Gen<TestqRegReg>(operand, operand, flags);
    builder.Gen<CondBranch>(Cond::kZero, compare, immediate, flags);
    ir.AddEdge(entry, compare);
    ir.AddEdge(entry, immediate);
    builder.StartBasicBlock(compare);
    builder.Gen<CmpqRegImm>(operand, 6, flags);
    builder.Gen<ReadFlagsWithOverflow>(raw, flags);
    builder.Gen<AndlRegImm, kNoSSA>(raw, kFlagsNZCVMask, flags);
    builder.Gen<XorlRegImm, kNoSSA>(raw, CPUState::kFlagCarry, flags);
    builder.Gen<MovwOpReg>({.base = kCPUStatePointer, .disp = kFlagsDisp}, raw);
    builder.Gen<Branch>(join);
    ir.AddEdge(compare, join);
    builder.StartBasicBlock(immediate);
    builder.Gen<MovqRegImm>(constant, nzcv);
    builder.Gen<MovwOpReg>({.base = kCPUStatePointer, .disp = kFlagsDisp}, constant);
    builder.Gen<Branch>(join);
    ir.AddEdge(immediate, join);
    builder.StartBasicBlock(join);
    builder.Gen<MovwRegOp>(value, {.base = kCPUStatePointer, .disp = kFlagsDisp});
    builder.Gen<TestwRegImm>(value, CPUState::kFlagZero, flags);
    builder.Gen<CondBranch>(Cond::kNotZero, taken, not_taken, flags);
    ir.AddEdge(join, taken);
    ir.AddEdge(join, not_taken);
    for (auto* bb : {taken, not_taken}) {
      builder.StartBasicBlock(bb);
      builder.Gen<Jump>(kNullGuestAddr);
    }
    ASSERT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);

    ThreadGuestFlagBranches(&ir);
    ASSERT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);
    EXPECT_FALSE(Contains(ir.bb_list(), join));
    ASSERT_EQ(immediate->insn_list().back()->opcode(), kMachineOpBranch);
    EXPECT_EQ(static_cast<const Branch*>(immediate->insn_list().back())->then_bb(),
              nzcv == CPUState::kFlagZero ? taken : not_taken);

    RemoveCriticalEdges(&ir);
    OptimizeGuestFlags(&ir);
    ASSERT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);
    EXPECT_EQ(Count(compare, kMachineOpMovwRegMemBaseDisp), 0);
    const auto* branch = compare->insn_list().back();
    ASSERT_EQ(branch->opcode(), kMachineOpCondBranch);
    EXPECT_EQ(static_cast<const CondBranch*>(branch)->cond(), Cond::kZero);
  }
}

// Undefined() leaves the region for good, unlike a pending signal.
TEST_F(GuestFlagsOptimizerTest, BailExitReadsFlags) {
  Compare(0, 5);
  MachineReg value = Get(1);
  builder_.Gen<TestqRegReg>(value, value, flags_);
  auto* bail = ir_.NewBasicBlock();
  auto* next = ir_.NewBasicBlock();
  ir_.AddEdge(first_, bail);
  ir_.AddEdge(first_, next);
  builder_.Gen<CondBranch>(Cond::kZero, bail, next, flags_);
  builder_.StartBasicBlock(bail);
  builder_.Gen<Jump>(kNullGuestAddr, Jump::Kind::kExitGeneratedCode);
  builder_.StartBasicBlock(next);
  Compare(2, 6);
  builder_.Gen<Jump>(kNullGuestAddr);
  Optimize();

  EXPECT_EQ(CountFlagStores(first_), 0);
  EXPECT_EQ(CountFlagStores(bail), 1);
}

}  // namespace

}  // namespace berberis::x86_64

#endif  // defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
