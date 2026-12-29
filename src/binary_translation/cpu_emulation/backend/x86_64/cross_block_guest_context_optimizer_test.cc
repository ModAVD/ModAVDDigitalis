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

#include <cstddef>
#include <cstdint>
#include <iterator>
#include <tuple>

#include "berberis/backend/x86_64/cross_block_guest_context_optimizer.h"

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_builder.h"
#include "berberis/backend/x86_64/machine_ir_check.h"
#include "berberis/backend/x86_64/machine_ir_opt.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"

namespace berberis::x86_64 {

namespace {

// An 8-byte FP or SIMD slot, which every guest has.
size_t GetNarrowSimdSlotOffset() {
  return DoesCpuStateHaveDedicatedFpRegs() ? GetThreadStateFRegOffset(0)
                                           : GetThreadStateSimdRegOffset(0);
}

class CrossBlockGuestContextTest : public ::testing::Test {
 protected:
  CrossBlockGuestContextTest()
      : machine_ir_(&arena_), builder_(&machine_ir_), first_(machine_ir_.NewBasicBlock()) {
    builder_.StartBasicBlock(first_);
  }

  // A block ended by a faulting guest load: bb -> {next, recovery}, the shape
  // the heavy frontends' GenRecoveryBlockForLastInsn builds. Continues in next.
  // Returns the recovery block.
  MachineBasicBlock* GuestLoad() {
    auto* bb = builder_.bb();
    auto* next = machine_ir_.NewBasicBlock();
    auto* recovery = machine_ir_.NewBasicBlock();
    machine_ir_.AddEdge(bb, next);
    machine_ir_.AddEdge(bb, recovery);
    builder_.Gen<MovqRegOp>(machine_ir_.AllocVReg(), {.base = Value()});
    builder_.SetRecoveryPointAtLastInsn(recovery);
    builder_.Gen<Branch>(next);
    builder_.StartBasicBlock(recovery);
    builder_.Gen<Jump>(kNullGuestAddr);
    builder_.StartBasicBlock(next);
    return recovery;
  }

  // A branch to a new block, which is returned. Continues in the other one.
  MachineBasicBlock* CondBranchTo() {
    auto* bb = builder_.bb();
    auto* taken = machine_ir_.NewBasicBlock();
    auto* next = machine_ir_.NewBasicBlock();
    machine_ir_.AddEdge(bb, taken);
    machine_ir_.AddEdge(bb, next);
    builder_.Gen<CondBranch>(CodeEmitter::Condition::kZero, taken, next, kMachineRegFLAGS);
    builder_.StartBasicBlock(next);
    return taken;
  }

  MachineReg Value() {
    MachineReg value = machine_ir_.AllocVReg();
    builder_.Gen<MovqRegImm>(value, 1);
    return value;
  }

  MachineReg Get(int reg) {
    MachineReg value = machine_ir_.AllocVReg();
    builder_.GenGet(value, GetThreadStateRegOffset(reg));
    return value;
  }

  MachineReg Put(int reg) {
    MachineReg value = Value();
    builder_.GenPut(GetThreadStateRegOffset(reg), value);
    return value;
  }

  void Exit() { builder_.Gen<Jump>(kNullGuestAddr); }

  void Optimize(const OptimizeCrossBlockParams& params = OptimizeCrossBlockParams()) {
    ASSERT_EQ(CheckMachineIR(machine_ir_), kMachineIRCheckSuccess);
    RemoveCriticalEdges(&machine_ir_);
    OptimizeGuestContextAcrossBlocks(&machine_ir_, params);
    ASSERT_EQ(CheckMachineIR(machine_ir_), kMachineIRCheckSuccess);
  }

  // The instruction that defines the register, which only one may do.
  const berberis::MachineInsn* DefOf(MachineReg reg) {
    const berberis::MachineInsn* def = nullptr;
    for (auto* bb : machine_ir_.bb_list()) {
      for (auto* insn : bb->insn_list()) {
        if (insn->NumRegOperands() != 0 && insn->RegAt(0) == reg && insn->RegKindAt(0).IsDef()) {
          EXPECT_EQ(def, nullptr);
          def = insn;
        }
      }
    }
    return def;
  }

  static int CountPuts(const MachineBasicBlock* bb, int reg) {
    int count = 0;
    for (auto* insn : bb->insn_list()) {
      count += insn->opcode() == kMachineOpMovqMemBaseDispReg &&
               insn->RegAt(0) == kCPUStatePointer &&
               AsMachineInsnX86_64(insn)->disp() == GetThreadStateRegOffset(reg);
    }
    return count;
  }

  Arena arena_;
  MachineIR machine_ir_;
  MachineIRBuilder builder_;
  MachineBasicBlock* first_;
};

// Repeated writes of many slots in the same block: only the last one of
// each slot reaches the exit. Other slots' writes must not hide an overwrite.
TEST_F(CrossBlockGuestContextTest, InterleavedWritesKeepLatestPerSlot) {
  MachineReg latest[8];
  for (int round = 0; round < 8; ++round) {
    for (int reg = 0; reg < 8; ++reg) {
      latest[reg] = Put(reg);
    }
  }
  Exit();
  Optimize();

  for (int reg = 0; reg < 8; ++reg) {
    EXPECT_EQ(CountPuts(first_, reg), 1);
  }
  for (auto* insn : first_->insn_list()) {
    if (insn->opcode() != kMachineOpMovqMemBaseDispReg ||
        insn->RegAt(0) != kCPUStatePointer) {
      continue;
    }
    for (int reg = 0; reg < 8; ++reg) {
      if (AsMachineInsnX86_64(insn)->disp() == GetThreadStateRegOffset(reg)) {
        EXPECT_EQ(insn->RegAt(1), latest[reg]);
      }
    }
  }
}

// A read by an unmodeled call prevents an earlier same-slot write from
// being erased, even if other writes precede the call in the same block.
TEST_F(CrossBlockGuestContextTest, InterleavedWritesObservedByCall) {
  Put(0);
  Put(1);
  builder_.GenCallImm(
      static_cast<void (*)(uint64_t)>(nullptr), machine_ir_.AllocVReg(), std::tuple{Value()});
  Put(0);
  Put(1);
  Exit();
  Optimize();

  EXPECT_EQ(CountPuts(first_, 0), 2);
  EXPECT_EQ(CountPuts(first_, 1), 2);
}

TEST_F(CrossBlockGuestContextTest, ForwardsPutAcrossRecoverySplit) {
  MachineReg value = Put(0);
  auto* recovery = GuestLoad();
  MachineReg read = Get(0);
  Exit();
  Optimize();

  ASSERT_EQ(DefOf(read)->opcode(), kMachineOpCopy);
  EXPECT_EQ(DefOf(read)->RegAt(1), value);
  // The region exit still needs the store on every path.
  EXPECT_EQ(CountPuts(first_, 0), 1);
  EXPECT_EQ(CountPuts(recovery, 0), 0);
}

TEST_F(CrossBlockGuestContextTest, ForwardsGetAlongChainAndBranch) {
  MachineReg first = Get(1);
  GuestLoad();
  auto* taken = CondBranchTo();
  GuestLoad();
  MachineReg second = Get(1);
  Exit();
  builder_.StartBasicBlock(taken);
  MachineReg third = Get(1);
  Exit();
  Optimize();

  for (MachineReg read : {second, third}) {
    ASSERT_EQ(DefOf(read)->opcode(), kMachineOpCopy);
    EXPECT_EQ(DefOf(read)->RegAt(1), first);
  }
}

// A load in one branch says nothing about its register in the other one.
TEST_F(CrossBlockGuestContextTest, LoadInOneBranchDoesNotFeedTheOther) {
  auto* taken = CondBranchTo();
  MachineReg here = Get(1);
  Exit();
  builder_.StartBasicBlock(taken);
  MachineReg there = Get(1);
  Exit();
  Optimize();

  EXPECT_EQ(DefOf(here)->opcode(), kMachineOpMovqRegMemBaseDisp);
  EXPECT_EQ(DefOf(there)->opcode(), kMachineOpMovqRegMemBaseDisp);
}

// Behind the branches the value is in one of two registers.
TEST_F(CrossBlockGuestContextTest, LoadsInBothBranchesDoNotFeedTheJoin) {
  auto* taken = CondBranchTo();
  auto* fallthrough = builder_.bb();
  auto* join = machine_ir_.NewBasicBlock();
  Get(1);
  builder_.Gen<Branch>(join);
  machine_ir_.AddEdge(fallthrough, join);
  builder_.StartBasicBlock(taken);
  Get(1);
  builder_.Gen<Branch>(join);
  machine_ir_.AddEdge(taken, join);
  builder_.StartBasicBlock(join);
  MachineReg read = Get(1);
  Exit();
  Optimize();

  EXPECT_EQ(DefOf(read)->opcode(), kMachineOpMovqRegMemBaseDisp);
}

// Two paths that leave a register alone still hold the same value where they
// meet; a register one of them writes has to be reloaded.
TEST_F(CrossBlockGuestContextTest, JoinKeepsRegistersNoPathWrites) {
  MachineReg kept = Put(0);
  Put(1);
  auto* taken = CondBranchTo();
  auto* fallthrough = builder_.bb();
  auto* join = machine_ir_.NewBasicBlock();
  builder_.Gen<Branch>(join);
  machine_ir_.AddEdge(fallthrough, join);
  builder_.StartBasicBlock(taken);
  Put(1);
  builder_.Gen<Branch>(join);
  machine_ir_.AddEdge(taken, join);
  builder_.StartBasicBlock(join);
  MachineReg read0 = Get(0);
  MachineReg read1 = Get(1);
  Exit();
  Optimize();

  ASSERT_EQ(DefOf(read0)->opcode(), kMachineOpCopy);
  EXPECT_EQ(DefOf(read0)->RegAt(1), kept);
  EXPECT_EQ(DefOf(read1)->opcode(), kMachineOpMovqRegMemBaseDisp);
}

// A predecessor that isn't visited before the block, such as a loop's back
// edge, may have written anything.
TEST_F(CrossBlockGuestContextTest, LoopHeadIsNotForwarded) {
  Put(0);
  auto* loop = machine_ir_.NewBasicBlock();
  builder_.Gen<Branch>(loop);
  machine_ir_.AddEdge(first_, loop);
  builder_.StartBasicBlock(loop);
  MachineReg read = Get(0);
  Put(0);
  auto* after = machine_ir_.NewBasicBlock();
  builder_.Gen<CondBranch>(CodeEmitter::Condition::kZero, after, loop, kMachineRegFLAGS);
  machine_ir_.AddEdge(loop, after);
  machine_ir_.AddEdge(loop, loop);
  builder_.StartBasicBlock(after);
  Exit();
  Optimize();

  EXPECT_EQ(DefOf(read)->opcode(), kMachineOpMovqRegMemBaseDisp);
  EXPECT_EQ(CountPuts(first_, 0), 1);
  EXPECT_EQ(CountPuts(loop, 0), 1);
}

// A narrower vector read gets MOVQ, which zeroes the upper half like the
// MOVSD load it replaces.
TEST_F(CrossBlockGuestContextTest, NarrowSimdGetZeroExtends) {
  if (!DoesCpuStateHaveDedicatedSimdRegs()) {
    GTEST_SKIP() << "guest has no dedicated SIMD registers";
  }
  auto value = machine_ir_.AllocVReg();
  auto low = machine_ir_.AllocVReg();
  auto full = machine_ir_.AllocVReg();
  builder_.GenGetSimd<16>(value, GetThreadStateSimdRegOffset(1));
  builder_.GenSetSimd<16>(GetThreadStateSimdRegOffset(0), value);
  GuestLoad();
  builder_.GenGetSimd<8>(low, GetThreadStateSimdRegOffset(0));
  builder_.GenGetSimd<16>(full, GetThreadStateSimdRegOffset(0));
  Exit();
  Optimize();

  ASSERT_EQ(DefOf(low)->opcode(), kMachineOpMovqXRegXReg);
  EXPECT_EQ(DefOf(low)->RegAt(1), value);
  ASSERT_EQ(DefOf(full)->opcode(), kMachineOpCopy);
  EXPECT_EQ(DefOf(full)->RegAt(1), value);
}

// An 8-byte value a get loaded already has its upper half zeroed and is copied
// as is; one a put stored is zero-extended.
TEST_F(CrossBlockGuestContextTest, NarrowSimdZeroExtendsOnlyStoredValues) {
  auto loaded = machine_ir_.AllocVReg();
  auto first = machine_ir_.AllocVReg();
  auto stored = machine_ir_.AllocVReg();
  auto second = machine_ir_.AllocVReg();
  builder_.GenGetSimd<8>(loaded, GetNarrowSimdSlotOffset());
  GuestLoad();
  builder_.GenGetSimd<8>(first, GetNarrowSimdSlotOffset());
  builder_.Gen<Copy>(stored, first, kMeta<&kXmmReg>);
  builder_.GenSetSimd<8>(GetNarrowSimdSlotOffset(), stored);
  GuestLoad();
  builder_.GenGetSimd<8>(second, GetNarrowSimdSlotOffset());
  Exit();
  Optimize();

  ASSERT_EQ(DefOf(first)->opcode(), kMachineOpCopy);
  EXPECT_EQ(DefOf(first)->RegAt(1), loaded);
  ASSERT_EQ(DefOf(second)->opcode(), kMachineOpMovqXRegXReg);
  EXPECT_EQ(DefOf(second)->RegAt(1), stored);
}

// A narrow put holds only its own bytes: a later full-width read loads. Nor
// does the put overwrite the full register, so an earlier full put stays.
TEST_F(CrossBlockGuestContextTest, NarrowSimdPutIsNotAFullPut) {
  if (!DoesCpuStateHaveDedicatedSimdRegs()) {
    GTEST_SKIP() << "guest has no dedicated SIMD registers";
  }
  auto value = machine_ir_.AllocVReg();
  auto read = machine_ir_.AllocVReg();
  builder_.GenGetSimd<16>(value, GetThreadStateSimdRegOffset(1));
  auto* full = builder_.Gen<MovdqaOpXReg>(
      {.base = kCPUStatePointer, .disp = static_cast<int32_t>(GetThreadStateSimdRegOffset(0))},
      value);
  GuestLoad();
  builder_.GenSetSimd<8>(GetThreadStateSimdRegOffset(0), value);
  GuestLoad();
  builder_.GenGetSimd<16>(read, GetThreadStateSimdRegOffset(0));
  Exit();
  Optimize();

  EXPECT_EQ(DefOf(read)->opcode(), kMachineOpMovdqaXRegMemBaseDisp);
  EXPECT_EQ(*std::next(first_->insn_list().begin()), full);
}

// The upper half of a vector register accessed at its own offset.
TEST_F(CrossBlockGuestContextTest, OverlappingAccesses) {
  if (!DoesCpuStateHaveDedicatedSimdRegs()) {
    GTEST_SKIP() << "guest has no dedicated SIMD registers";
  }
  const size_t slot = GetThreadStateSimdRegOffset(0);
  auto value = machine_ir_.AllocVReg();
  auto high = machine_ir_.AllocVReg();
  auto full = machine_ir_.AllocVReg();
  builder_.GenGetSimd<16>(value, GetThreadStateSimdRegOffset(1));
  auto* put = builder_.Gen<MovdqaOpXReg>(
      {.base = kCPUStatePointer, .disp = static_cast<int32_t>(slot)}, value);
  GuestLoad();
  builder_.GenGetSimd<8>(high, slot + 8);
  builder_.GenSetSimd<8>(slot + 8, high);
  GuestLoad();
  builder_.GenGetSimd<16>(full, slot);
  builder_.GenSetSimd<16>(slot, value);
  Exit();
  Optimize();

  EXPECT_EQ(DefOf(high)->opcode(), kMachineOpMovsdXRegMemBaseDisp);
  EXPECT_EQ(DefOf(full)->opcode(), kMachineOpMovdqaXRegMemBaseDisp);
  EXPECT_EQ(*std::next(first_->insn_list().begin()), put);
}

// A store through the state pointer that is not a modeled put, a redefined
// register and a call each end the recorded value.
TEST_F(CrossBlockGuestContextTest, UnmodeledStoreEndsValue) {
  Put(0);
  GuestLoad();
  builder_.Gen<MovlOpReg>(
      {.base = kCPUStatePointer, .disp = static_cast<int32_t>(GetThreadStateRegOffset(0) + 4)},
      Value());
  MachineReg read = Get(0);
  Exit();
  Optimize();
  EXPECT_EQ(DefOf(read)->opcode(), kMachineOpMovqRegMemBaseDisp);
}

TEST_F(CrossBlockGuestContextTest, RedefinitionEndsValue) {
  MachineReg value = Put(0);
  GuestLoad();
  builder_.Gen<AddqRegImm, kNoSSA>(value, 1, kMachineRegFLAGS);
  MachineReg read = Get(0);
  Put(0);
  Exit();
  Optimize();
  EXPECT_EQ(DefOf(read)->opcode(), kMachineOpMovqRegMemBaseDisp);
  EXPECT_EQ(CountPuts(first_, 0), 1);
}

TEST_F(CrossBlockGuestContextTest, CallEndsValue) {
  Put(0);
  GuestLoad();
  builder_.GenCallImm(
      static_cast<void (*)(uint64_t)>(nullptr), machine_ir_.AllocVReg(), std::tuple{Value()});
  MachineReg read = Get(0);
  Put(0);
  Exit();
  Optimize();
  EXPECT_EQ(DefOf(read)->opcode(), kMachineOpMovqRegMemBaseDisp);
  // The callee may read the guest state.
  EXPECT_EQ(CountPuts(first_, 0), 1);
}

// A fault there leaves the region without a block that could store the value.
TEST_F(CrossBlockGuestContextTest, FaultWithoutRecoveryBlockReadsPut) {
  Put(0);
  builder_.Gen<MovqRegOp>(machine_ir_.AllocVReg(), {.base = Value()});
  builder_.SetRecoveryWithGuestPCAtLastInsn(4);
  Put(0);
  Exit();
  Optimize();
  EXPECT_EQ(CountPuts(first_, 0), 2);
}

TEST_F(CrossBlockGuestContextTest, UnmodeledStoreUsesOnlyItsAddress) {
  const auto slot = GetThreadStateRegOffset(1);
  MachineReg value = Get(1);
  GuestLoad();
  auto* store = builder_.Gen<MovlOpReg>(
      {.base = kCPUStatePointer, .disp = static_cast<int32_t>(GetThreadStateRegOffset(8))},
      Value());
  // Poison the unused displacement: it isn't part of the address.
  store->set_disp2(static_cast<uint32_t>(slot));
  MachineReg read = Get(1);
  // An unknown index can bring a store back to the slot.
  builder_.Gen<MovlOpReg>({.base = kCPUStatePointer,
                           .index = Value(),
                           .disp = static_cast<int32_t>(GetThreadStateRegOffset(8))},
                          Value());
  MachineReg read_again = Get(1);
  Exit();
  Optimize();
  ASSERT_EQ(DefOf(read)->opcode(), kMachineOpCopy);
  EXPECT_EQ(DefOf(read)->RegAt(1), value);
  EXPECT_EQ(DefOf(read_again)->opcode(), kMachineOpMovqRegMemBaseDisp);
}

// Every value below lives from the first block to the last one.
TEST_F(CrossBlockGuestContextTest, ReloadsUnderRegisterPressure) {
  MachineReg read[4];
  for (int i = 0; i < 4; i++) {
    Get(i);
  }
  GuestLoad();
  for (int i = 0; i < 4; i++) {
    read[i] = Get(i);
  }
  Exit();
  Optimize({.general_reg_limit = 3});

  int num_loads = 0;
  for (MachineReg reg : read) {
    num_loads += DefOf(reg)->opcode() == kMachineOpMovqRegMemBaseDisp;
  }
  EXPECT_GT(num_loads, 0);
  EXPECT_LT(num_loads, 4);
}

TEST_F(CrossBlockGuestContextTest, OverwrittenPutMovesToRecoveryBlock) {
  MachineReg value = Put(0);
  auto* recovery = GuestLoad();
  Put(0);
  Exit();
  Optimize();

  EXPECT_EQ(CountPuts(first_, 0), 0);
  ASSERT_EQ(CountPuts(recovery, 0), 1);
  EXPECT_EQ(recovery->insn_list().front()->RegAt(1), value);
}

// The store moves to the one path that reads the register, and only there.
TEST_F(CrossBlockGuestContextTest, PartlyDeadPutMovesToTheLivePath) {
  Put(0);
  auto* taken = CondBranchTo();
  auto* fallthrough = builder_.bb();
  Put(0);
  Exit();
  builder_.StartBasicBlock(taken);
  Exit();
  Optimize();

  EXPECT_EQ(CountPuts(first_, 0), 0);
  EXPECT_EQ(CountPuts(taken, 0), 1);
  EXPECT_EQ(CountPuts(fallthrough, 0), 1);
}

// The path that stores the register enters the next iteration, which reads it,
// through a block that says nothing about the register itself.
TEST_F(CrossBlockGuestContextTest, PutReadInNextIterationStays) {
  auto* loop = machine_ir_.NewBasicBlock();
  auto* latch = machine_ir_.NewBasicBlock();
  builder_.Gen<Branch>(loop);
  machine_ir_.AddEdge(first_, loop);
  builder_.StartBasicBlock(loop);
  Get(0);
  auto* exit = CondBranchTo();
  auto* taken = CondBranchTo();
  auto* storing = builder_.bb();
  Put(0);
  builder_.Gen<Branch>(latch);
  machine_ir_.AddEdge(storing, latch);
  builder_.StartBasicBlock(taken);
  builder_.Gen<Branch>(latch);
  machine_ir_.AddEdge(taken, latch);
  builder_.StartBasicBlock(latch);
  builder_.Gen<Branch>(loop);
  machine_ir_.AddEdge(latch, loop);
  builder_.StartBasicBlock(exit);
  Exit();
  Optimize();

  EXPECT_EQ(CountPuts(storing, 0), 1);
}

// Another store reaches the load behind the join too, and its recovery block
// can't tell which one was executed.
TEST_F(CrossBlockGuestContextTest, PutStaysBeforeJoinWithRecoveryExit) {
  auto* taken = CondBranchTo();
  auto* fallthrough = builder_.bb();
  auto* join = machine_ir_.NewBasicBlock();
  Put(0);
  builder_.Gen<Branch>(join);
  machine_ir_.AddEdge(fallthrough, join);
  builder_.StartBasicBlock(taken);
  builder_.Gen<Branch>(join);
  machine_ir_.AddEdge(taken, join);
  builder_.StartBasicBlock(join);
  auto* recovery = GuestLoad();
  Put(0);
  Exit();
  Optimize();

  EXPECT_EQ(CountPuts(fallthrough, 0), 1);
  EXPECT_EQ(CountPuts(recovery, 0), 0);
}

// A register that changes behind the store can't be stored later.
TEST_F(CrossBlockGuestContextTest, PutOfChangingRegisterStays) {
  MachineReg value = Put(0);
  builder_.Gen<AddqRegImm, kNoSSA>(value, 1, kMachineRegFLAGS);
  auto* recovery = GuestLoad();
  Put(0);
  Exit();
  Optimize();

  EXPECT_EQ(CountPuts(first_, 0), 1);
  EXPECT_EQ(CountPuts(recovery, 0), 0);
}

}  // namespace

}  // namespace berberis::x86_64
