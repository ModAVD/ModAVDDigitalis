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

#include <algorithm>
#include <iterator>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_builder.h"
#include "berberis/backend/x86_64/machine_ir_check.h"
#include "berberis/backend/x86_64/simplify_scalar_simd_moves.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/guest_state/guest_addr.h"

namespace berberis::x86_64 {

namespace {

constexpr int32_t kSlot = 0x100;

class SimplifyScalarSimdMovesTest : public ::testing::Test {
 protected:
  void Start(MachineBasicBlock* bb) { builder_.StartBasicBlock(bb); }

  MachineReg NewReg() { return ir_.AllocVReg(); }

  // MOVSS from guest memory.
  MachineReg LoadSingle() {
    auto reg = NewReg();
    builder_.Gen<MovssXRegOp>(reg, {.base = MachineRegs::kRAX});
    return reg;
  }

  // A register of which nothing is known: all of it is read from guest memory.
  MachineReg LoadVector() {
    auto reg = NewReg();
    builder_.Gen<MovdqaXRegOp>(reg, {.base = MachineRegs::kRAX});
    return reg;
  }

  MachineReg LoadSlot() {
    auto reg = NewReg();
    builder_.Gen<MovdqaXRegOp>(reg, {.base = kMachineRegRBP, .disp = kSlot});
    return reg;
  }

  void StoreSlot(MachineReg reg) {
    builder_.Gen<MovdqaOpXReg>({.base = kMachineRegRBP, .disp = kSlot}, reg);
  }

  // How the frontend clears bits 127:32 of a scalar.
  void InsertIntoZero(MachineReg dst, MachineReg src) {
    builder_.Gen<PseudoDefReg>(dst, kMeta<&kXmmReg>);
    builder_.Gen<PxorXRegXReg, kNoSSA>(dst, dst);
    builder_.Gen<MovssXRegXReg, kNoSSA>(dst, src);
  }

  // The instruction `distance` places before the jump that ends `bb`.
  static const berberis::MachineInsn* LastBeforeJump(MachineBasicBlock* bb, int distance) {
    return *std::prev(bb->insn_list().end(), 1 + distance);
  }

  void Simplify() {
    ASSERT_EQ(CheckMachineIR(ir_), kMachineIRCheckSuccess);
    SimplifyScalarSimdMoves(&ir_);
    ASSERT_EQ(CheckMachineIR(ir_), kMachineIRCheckSuccess);
  }

  Arena arena_;
  MachineIR ir_{&arena_};
  MachineIRBuilder builder_{&ir_};
};

TEST_F(SimplifyScalarSimdMovesTest, ScalarOpsKeepACleanUpperPart) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadSingle(), y = LoadVector(), merged = NewReg();
  builder_.Gen<MulssXRegXReg, kNoSSA>(x, y);
  builder_.Gen<Vfmadd231ssXRegXRegXReg, kNoSSA>(x, y, y);
  InsertIntoZero(merged, x);
  StoreSlot(merged);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpCopy);
}

TEST_F(SimplifyScalarSimdMovesTest, UnknownUpperPartIsCleared) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadSingle(), y = LoadVector(), merged = NewReg();
  // The result keeps the upper part of y.
  builder_.Gen<MulssXRegXReg, kNoSSA>(y, x);
  InsertIntoZero(merged, y);
  StoreSlot(merged);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpMovssXRegXReg);
}

// MAXPS gives 0 for the lanes that are 0 in both operands.
TEST_F(SimplifyScalarSimdMovesTest, PackedOpsKeepACleanUpperPart) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadSingle(), y = LoadSingle(), unknown = LoadVector();
  auto rounded = NewReg(), merged = NewReg(), merged_unknown = NewReg();
  builder_.Gen<MaxpsXRegXReg, kNoSSA>(x, y);
  builder_.Gen<RoundpsXRegXRegImm>(rounded, x, int8_t{1});
  builder_.Gen<MaxpsXRegXReg, kNoSSA>(y, unknown);
  InsertIntoZero(merged, rounded);
  StoreSlot(merged);
  InsertIntoZero(merged_unknown, y);
  StoreSlot(merged_unknown);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpMovssXRegXReg);
  EXPECT_EQ(LastBeforeJump(bb, 6)->opcode(), kMachineOpCopy);
}

TEST_F(SimplifyScalarSimdMovesTest, BlendOfCleanValuesIsClean) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadSingle(), y = LoadSingle(), unknown = LoadVector();
  auto blend = NewReg(), blend_unknown = NewReg();
  auto merged = NewReg(), merged_unknown = NewReg();
  builder_.Gen<VblendvpsXRegXRegXRegXReg>(blend, x, y, unknown);
  builder_.Gen<VblendvpsXRegXRegXRegXReg>(blend_unknown, x, unknown, y);
  InsertIntoZero(merged, blend);
  StoreSlot(merged);
  InsertIntoZero(merged_unknown, blend_unknown);
  StoreSlot(merged_unknown);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpMovssXRegXReg);
  EXPECT_EQ(LastBeforeJump(bb, 6)->opcode(), kMachineOpCopy);
}

class SimplifyFmaTest : public SimplifyScalarSimdMovesTest,
        public ::testing::WithParamInterface<bool> {};

TEST_P(SimplifyFmaTest, StartsWithACleanOperand) {
  const bool clean_first_factor = GetParam();
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto a = LoadVector(), sum = NewReg(), merged = NewReg();
  auto n = clean_first_factor ? LoadSingle() : LoadVector();
  auto m = clean_first_factor ? LoadVector() : LoadSingle();
  builder_.Gen<Copy>(sum, a, kMeta<&kXmmReg>);
  builder_.Gen<Vfnmadd231ssXRegXRegXReg, kNoSSA>(sum, n, m);
  InsertIntoZero(merged, sum);
  StoreSlot(merged);
  // The other operands are read in full too.
  StoreSlot(a);
  StoreSlot(n);
  StoreSlot(m);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 5)->opcode(), kMachineOpCopy);
  auto* fma = LastBeforeJump(bb, 8);
  auto* copy = LastBeforeJump(bb, 9);
  ASSERT_EQ(copy->opcode(), kMachineOpCopy);
  EXPECT_EQ(copy->RegAt(0), sum);
  EXPECT_EQ(fma->RegAt(0), sum);
  if (clean_first_factor) {
    EXPECT_EQ(fma->opcode(), kMachineOpVfnmadd132ssXRegXRegXReg);
    EXPECT_EQ(copy->RegAt(1), n);
    EXPECT_EQ(fma->RegAt(1), a);
    EXPECT_EQ(fma->RegAt(2), m);
  } else {
    EXPECT_EQ(fma->opcode(), kMachineOpVfnmadd213ssXRegXRegXReg);
    EXPECT_EQ(copy->RegAt(1), m);
    EXPECT_EQ(fma->RegAt(1), n);
    EXPECT_EQ(fma->RegAt(2), a);
  }
}

TEST_P(SimplifyFmaTest, KeepsSideEffects) {
  const bool has_side_effects = GetParam();
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto a = LoadVector(), n = LoadSingle(), m = LoadSingle(), sum = NewReg();
  builder_.Gen<Copy>(sum, a, kMeta<&kXmmReg>);
  auto* fma = builder_.Gen<Vfnmadd231ssXRegXRegXReg, kNoSSA>(sum, n, m);
  if (has_side_effects) fma->set_has_side_effects();
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 1)->opcode(), kMachineOpVfnmadd132ssXRegXRegXReg);
  EXPECT_EQ(LastBeforeJump(bb, 1)->has_side_effects(), has_side_effects);
}

INSTANTIATE_TEST_SUITE_P(, SimplifyFmaTest, ::testing::Bool());

// Only the low 4 bytes of the slot are read, and the load leaves the rest clean.
class SimplifyGuestLoadTest : public SimplifyScalarSimdMovesTest,
        public ::testing::WithParamInterface<bool> {};

TEST_P(SimplifyGuestLoadTest, ReadsFourBytesOfASingle) {
  const bool is_double = GetParam();
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = NewReg(), y = LoadVector(), merged = NewReg();
  builder_.Gen<MovsdXRegOp>(x, {.base = kMachineRegRBP, .disp = kSlot});
  if (is_double) {
    builder_.Gen<AddsdXRegXReg, kNoSSA>(x, y);
    builder_.Gen<MovqXRegXReg>(merged, x);
  } else {
    builder_.Gen<AddssXRegXReg, kNoSSA>(x, y);
    InsertIntoZero(merged, x);
  }
  StoreSlot(merged);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpCopy);
  auto* load = *std::next(bb->insn_list().begin());
  EXPECT_EQ(load->opcode(),
            is_double ? kMachineOpMovsdXRegMemBaseDisp : kMachineOpMovssXRegMemBaseDisp);
  EXPECT_EQ(load->RegAt(0), x);
  EXPECT_EQ(AsMachineInsnX86_64(load)->disp(), static_cast<uint32_t>(kSlot));
}

// The loads that the loop pass places before a loop have 16 bytes.
TEST_P(SimplifyGuestLoadTest, ReadsOnlyAScalarOfAVector) {
  const bool is_double = GetParam();
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadSlot(), merged = NewReg();
  if (is_double) {
    builder_.Gen<AddsdXRegXReg, kNoSSA>(x, x);
    builder_.Gen<MovqXRegXReg>(merged, x);
  } else {
    builder_.Gen<AddssXRegXReg, kNoSSA>(x, x);
    InsertIntoZero(merged, x);
  }
  StoreSlot(merged);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpCopy);
  auto* load = *bb->insn_list().begin();
  EXPECT_EQ(load->opcode(),
            is_double ? kMachineOpMovsdXRegMemBaseDisp : kMachineOpMovssXRegMemBaseDisp);
  EXPECT_EQ(load->RegAt(0), x);
  EXPECT_EQ(AsMachineInsnX86_64(load)->disp(), static_cast<uint32_t>(kSlot));
}

INSTANTIATE_TEST_SUITE_P(, SimplifyGuestLoadTest, ::testing::Bool());

TEST_F(SimplifyScalarSimdMovesTest, CleanDoubleIsNotACleanSingle) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = NewReg(), as_double = NewReg(), as_single = NewReg();
  builder_.Gen<MovsdXRegOp>(x, {.base = MachineRegs::kRAX});
  builder_.Gen<MovqXRegXReg>(as_double, x);
  StoreSlot(as_double);
  InsertIntoZero(as_single, x);
  StoreSlot(as_single);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpMovssXRegXReg);
  EXPECT_EQ(LastBeforeJump(bb, 6)->opcode(), kMachineOpCopy);
}

TEST_F(SimplifyScalarSimdMovesTest, UnreadUpperPartIsNotCleared) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadVector(), y = LoadVector(), narrow = NewReg(), wide = NewReg();
  auto* unread = builder_.Gen<MovqXRegXReg>(narrow, x);
  builder_.Gen<UcomissXRegXReg>(narrow, narrow, kMachineRegFLAGS);
  // Reading 8 bytes of a value cleared from byte 8 on needs no clearing, but
  // the stored result must be clean.
  builder_.Gen<MovqXRegXReg>(wide, y);
  StoreSlot(wide);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  auto& insns = bb->insn_list();
  EXPECT_EQ(std::find(insns.begin(), insns.end(), unread), insns.end());
  EXPECT_EQ(LastBeforeJump(bb, 2)->opcode(), kMachineOpMovqXRegXReg);
}

TEST_F(SimplifyScalarSimdMovesTest, UpperPartReadThroughAnotherOperation) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadVector(), cleared = NewReg();
  builder_.Gen<MovqXRegXReg>(cleared, x);
  // The sum keeps bits 127:32 of `cleared`, and the store writes them.
  builder_.Gen<AddssXRegXReg, kNoSSA>(cleared, x);
  StoreSlot(cleared);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(bb, 3)->opcode(), kMachineOpMovqXRegXReg);
}

// A loop keeps a scalar in a register. Its upper part is only clear on every
// path into the loop if the register is also clean before it.
TEST_F(SimplifyScalarSimdMovesTest, LoopCarriedScalar) {
  for (bool clean_before_loop : {false, true}) {
    Arena arena;
    MachineIR ir(&arena);
    MachineIRBuilder builder(&ir);
    auto* before = ir.NewBasicBlock();
    auto* body = ir.NewBasicBlock();
    auto* after = ir.NewBasicBlock();
    ir.AddEdge(before, body);
    ir.AddEdge(body, body);
    ir.AddEdge(body, after);
    auto x = ir.AllocVReg(), merged = ir.AllocVReg();

    builder.StartBasicBlock(before);
    if (clean_before_loop) {
      builder.Gen<MovssXRegOp>(x, {.base = MachineRegs::kRAX});
    } else {
      builder.Gen<MovdqaXRegOp>(x, {.base = MachineRegs::kRAX});
    }
    builder.Gen<Branch>(body);
    before->live_out().push_back(x);

    builder.StartBasicBlock(body);
    builder.Gen<AddssXRegXReg, kNoSSA>(x, x);
    builder.Gen<PseudoDefReg>(merged, kMeta<&kXmmReg>);
    builder.Gen<PxorXRegXReg, kNoSSA>(merged, merged);
    builder.Gen<MovssXRegXReg, kNoSSA>(merged, x);
    builder.Gen<Copy>(x, merged, kMeta<&kFpReg64>);
    builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, body, after, kMachineRegFLAGS);
    body->live_in().push_back(x);
    body->live_out().push_back(x);

    builder.StartBasicBlock(after);
    builder.Gen<MovdqaOpXReg>({.base = kMachineRegRBP, .disp = kSlot}, x);
    builder.Gen<Jump>(kNullGuestAddr);
    after->live_in().push_back(x);

    ASSERT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);
    SimplifyScalarSimdMoves(&ir);
    ASSERT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);
    auto it = std::prev(body->insn_list().end(), 3);
    EXPECT_EQ((*it)->opcode(), clean_before_loop ? kMachineOpCopy : kMachineOpMovssXRegXReg);
    // A copy the register allocator spills must carry the whole register.
    EXPECT_EQ((*std::next(it))->RegKindAt(0).RegClass(), &kXmmReg);
  }
}

TEST_F(SimplifyScalarSimdMovesTest, UnknownValueReachesVisitedBlock) {
  auto* before = ir_.NewBasicBlock();
  auto* head = ir_.NewBasicBlock();
  auto* latch = ir_.NewBasicBlock();
  auto* after = ir_.NewBasicBlock();
  ir_.AddEdge(before, head);
  ir_.AddEdge(head, latch);
  ir_.AddEdge(latch, head);
  ir_.AddEdge(latch, after);

  Start(before);
  auto x = LoadSingle(), y = LoadSingle(), merged = NewReg();
  builder_.Gen<Branch>(head);
  before->live_out().assign({x, y});

  // Clean are y in the first two iterations and x in the first.
  Start(head);
  InsertIntoZero(merged, y);
  StoreSlot(merged);
  builder_.Gen<Copy>(y, x, kMeta<&kXmmReg>);
  builder_.Gen<Branch>(latch);
  head->live_in().assign({x, y});
  head->live_out().assign({y});

  Start(latch);
  builder_.Gen<MovdqaXRegOp>(x, {.base = MachineRegs::kRAX});
  builder_.Gen<CondBranch>(CodeEmitter::Condition::kZero, head, after, kMachineRegFLAGS);
  latch->live_in().assign({y});
  latch->live_out().assign({x, y});

  Start(after);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(head, 3)->opcode(), kMachineOpMovssXRegXReg);
}

TEST_F(SimplifyScalarSimdMovesTest, UnknownValueReachesOwnBlock) {
  auto* before = ir_.NewBasicBlock();
  auto* body = ir_.NewBasicBlock();
  auto* after = ir_.NewBasicBlock();
  ir_.AddEdge(before, body);
  ir_.AddEdge(body, body);
  ir_.AddEdge(body, after);

  Start(before);
  auto x = LoadSingle(), y = LoadSingle(), merged = NewReg();
  builder_.Gen<Branch>(body);
  before->live_out().assign({x, y});

  // Clean are y in the first two iterations and x in the first.
  Start(body);
  InsertIntoZero(merged, y);
  StoreSlot(merged);
  builder_.Gen<Copy>(y, x, kMeta<&kXmmReg>);
  builder_.Gen<MovdqaXRegOp>(x, {.base = MachineRegs::kRAX});
  builder_.Gen<CondBranch>(CodeEmitter::Condition::kZero, body, after, kMachineRegFLAGS);
  body->live_in().assign({x, y});
  body->live_out().assign({x, y});

  Start(after);
  builder_.Gen<Jump>(kNullGuestAddr);
  Simplify();
  EXPECT_EQ(LastBeforeJump(body, 4)->opcode(), kMachineOpMovssXRegXReg);
}

// What a register is read for passes a block that does not name it.
TEST_F(SimplifyScalarSimdMovesTest, GuestLoadIsReadBehindAnotherBlock) {
  auto* load = ir_.NewBasicBlock();
  auto* between = ir_.NewBasicBlock();
  auto* use = ir_.NewBasicBlock();
  ir_.AddEdge(load, between);
  ir_.AddEdge(between, use);

  Start(load);
  auto x = NewReg(), y = NewReg();
  builder_.Gen<MovsdXRegOp>(x, {.base = kCPUStatePointer, .disp = kSlot});
  builder_.Gen<MovsdXRegOp>(y, {.base = kCPUStatePointer, .disp = kSlot});
  builder_.Gen<Branch>(between);
  load->live_out().assign({x, y});

  Start(between);
  builder_.Gen<Branch>(use);
  between->live_in().assign({x, y});
  between->live_out().assign({x, y});

  Start(use);
  builder_.Gen<UcomissXRegXReg>(x, x, kMachineRegFLAGS);
  builder_.Gen<UcomisdXRegXReg>(y, y, kMachineRegFLAGS);
  builder_.Gen<Jump>(kNullGuestAddr);
  use->live_in().assign({x, y});
  Simplify();
  EXPECT_EQ(LastBeforeJump(load, 2)->opcode(), kMachineOpMovssXRegMemBaseDisp);
  EXPECT_EQ(LastBeforeJump(load, 1)->opcode(), kMachineOpMovsdXRegMemBaseDisp);
}

// Behind the loop all of the running sum is stored, but in the first iteration
// only its low part is read. So the load can clear the rest, unless there is an
// exit from the loop before the sum has changed.
TEST_F(SimplifyScalarSimdMovesTest, LoopCarriedScalarStoredInFull) {
  for (bool has_exit_before_sum : {false, true}) {
    Arena arena;
    MachineIR ir(&arena);
    MachineIRBuilder builder(&ir);
    auto* before = ir.NewBasicBlock();
    auto* head = ir.NewBasicBlock();
    auto* body = ir.NewBasicBlock();
    auto* exit = ir.NewBasicBlock();
    auto* after = ir.NewBasicBlock();
    ir.AddEdge(before, head);
    ir.AddEdge(head, body);
    if (has_exit_before_sum) ir.AddEdge(head, exit);
    ir.AddEdge(body, head);
    ir.AddEdge(body, after);
    auto sum = ir.AllocVReg();

    builder.StartBasicBlock(before);
    builder.Gen<MovdqaXRegOp>(sum, {.base = kMachineRegRBP, .disp = kSlot});
    builder.Gen<Branch>(head);
    before->live_out().push_back(sum);

    builder.StartBasicBlock(head);
    if (has_exit_before_sum) {
      builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, body, exit, kMachineRegFLAGS);
    } else {
      builder.Gen<Branch>(body);
    }
    head->live_in().push_back(sum);
    head->live_out().push_back(sum);

    builder.StartBasicBlock(body);
    builder.Gen<AddsdXRegXReg, kNoSSA>(sum, sum);
    builder.Gen<MovqXRegXReg>(sum, sum);
    builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, head, after, kMachineRegFLAGS);
    body->live_in().push_back(sum);
    body->live_out().push_back(sum);

    for (auto* bb : {exit, after}) {
      if (bb == exit && !has_exit_before_sum) {
        ir.bb_list().remove(exit);
        continue;
      }
      builder.StartBasicBlock(bb);
      builder.Gen<MovdqaOpXReg>({.base = kMachineRegRBP, .disp = kSlot}, sum);
      builder.Gen<Jump>(kNullGuestAddr);
      bb->live_in().push_back(sum);
    }

    ASSERT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);
    SimplifyScalarSimdMoves(&ir);
    ASSERT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);
    EXPECT_EQ(before->insn_list().front()->opcode(),
              has_exit_before_sum ? kMachineOpMovdqaXRegMemBaseDisp
                                  : kMachineOpMovsdXRegMemBaseDisp);
    EXPECT_EQ((*std::prev(body->insn_list().end(), 2))->opcode(),
              has_exit_before_sum ? kMachineOpMovqXRegXReg : kMachineOpCopy);
  }
}

TEST_F(SimplifyScalarSimdMovesTest, ForwardReadOnlyCopies) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadVector(), y = LoadVector();
  auto read_only = NewReg(), written = NewReg(), outdated = NewReg(), live_out = NewReg();
  auto read_by_writer = NewReg();
  builder_.Gen<Copy>(read_only, x, kMeta<&kXmmReg>);
  auto* use = builder_.Gen<UcomissXRegXReg>(read_only, read_only, kMachineRegFLAGS);
  auto* copy_written = builder_.Gen<Copy>(written, x, kMeta<&kXmmReg>);
  builder_.Gen<AddssXRegXReg, kNoSSA>(written, y);
  auto* copy_outdated = builder_.Gen<Copy>(outdated, x, kMeta<&kXmmReg>);
  builder_.Gen<AddssXRegXReg, kNoSSA>(x, y);
  builder_.Gen<AddssXRegXReg, kNoSSA>(y, outdated);
  auto* copy_read_by_writer = builder_.Gen<Copy>(read_by_writer, y, kMeta<&kXmmReg>);
  builder_.Gen<AddssXRegXReg, kNoSSA>(y, read_by_writer);
  auto* copy_live_out = builder_.Gen<Copy>(live_out, y, kMeta<&kXmmReg>);
  builder_.Gen<Jump>(kNullGuestAddr);
  bb->live_out().push_back(live_out);

  ForwardReadOnlySimdCopies(&ir_);
  EXPECT_EQ(use->RegAt(0), x);
  EXPECT_EQ(use->RegAt(1), x);
  int copies = 0;
  for (auto* insn : bb->insn_list()) {
    if (insn->is_copy()) {
      EXPECT_TRUE(insn == copy_written || insn == copy_outdated || insn == copy_read_by_writer ||
                  insn == copy_live_out);
      copies++;
    }
  }
  EXPECT_EQ(copies, 4);
}

// SHA256RNDS2 reads its last operand from XMM0. Reading x there instead would
// tie x to XMM0 for its whole lifetime.
TEST_F(SimplifyScalarSimdMovesTest, KeepCopyToFixedRegister) {
  auto* bb = ir_.NewBasicBlock();
  Start(bb);
  auto x = LoadVector(), y = LoadVector(), z = LoadVector(), fixed = NewReg();
  builder_.Gen<Copy>(fixed, x, kMeta<&kXmmReg>);
  auto* rounds = builder_.Gen<Sha256rnds2XRegXRegReg, kNoSSA>(y, z, fixed);
  builder_.Gen<Jump>(kNullGuestAddr);
  const auto size = bb->insn_list().size();

  ForwardReadOnlySimdCopies(&ir_);
  EXPECT_EQ(rounds->RegAt(2), fixed);
  EXPECT_EQ(bb->insn_list().size(), size);
}

}  // namespace

}  // namespace berberis::x86_64
