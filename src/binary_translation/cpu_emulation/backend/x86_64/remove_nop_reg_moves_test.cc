#include "gtest/gtest.h"

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_builder.h"
#include "berberis/backend/x86_64/machine_ir_check.h"
#include "berberis/backend/x86_64/remove_nop_reg_moves.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/guest_state/guest_addr.h"

namespace berberis::x86_64 {

namespace {

constexpr auto kMachineRegRBX = MachineRegs::kRBX;
constexpr auto kMachineRegRCX = MachineRegs::kRCX;
constexpr auto kMachineRegXMM0 = MachineRegs::kXMM0;
constexpr auto kMachineRegXMM3 = MachineRegs::kXMM3;
constexpr auto kMachineRegXMM4 = MachineRegs::kXMM4;
constexpr auto kMachineRegXMM5 = MachineRegs::kXMM5;

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
TEST(MachineIRRemoveNopRegMovesTest, AdjacentCopiesKeepTruncation) {
  Arena arena;
  MachineIR ir(&arena);
  auto* bb = ir.NewBasicBlock();
  MachineIRBuilder builder(&ir);
  builder.StartBasicBlock(bb);
  builder.Gen<Copy>(kMachineRegRBX, kMachineRegRCX, kMeta<&kGeneralReg64>);
  builder.Gen<MovqRegReg>(kMachineRegRCX, kMachineRegRBX);
  builder.Gen<MovqRegReg>(kMachineRegRBX, kMachineRegRCX);
  builder.Gen<MovlRegReg>(kMachineRegRCX, kMachineRegRBX);
  builder.Gen<MovdqaXRegXReg>(kMachineRegXMM0, kMachineRegXMM3);
  builder.Gen<Copy>(kMachineRegXMM3, kMachineRegXMM0, kMeta<&kXmmReg>);
  builder.Gen<Jump>(kNullGuestAddr);
  RemoveNopRegMoves(&ir);
  ASSERT_EQ(bb->insn_list().size(), 4u);
  EXPECT_EQ((*std::next(bb->insn_list().begin()))->opcode(), kMachineOpMovlRegReg);
}

TEST(MachineIRRemoveNopRegMovesTest, RecoveryLoadCopiesOnlyWhenScratchDies) {
  for (int mode = 0; mode < 7; ++mode) {
    Arena arena;
    MachineIR ir(&arena);
    MachineIRBuilder builder(&ir);
    auto* first = ir.NewBasicBlock();
    auto* next = ir.NewBasicBlock();
    auto* fault = ir.NewBasicBlock();
    auto* exit = ir.NewBasicBlock();
    builder.StartBasicBlock(first);
    builder.Gen<MovqRegOp>(kMachineRegRBX, {.base = kMachineRegRCX});
    builder.SetRecoveryPointAtLastInsn(fault);
    builder.Gen<berberis::Branch>(next);
    ir.AddEdge(first, next);
    ir.AddEdge(first, fault);
    builder.StartBasicBlock(fault);
    builder.Gen<MovqOpReg>({.base = kMachineRegRBP}, kMachineRegRCX);
    builder.Gen<Jump>(kNullGuestAddr);
    builder.StartBasicBlock(next);
    builder.Gen<Copy>(kMachineRegRCX, kMachineRegRBX, kMeta<&kGeneralReg64>);
    if (mode == 1) builder.Gen<MovqOpReg>({.base = kMachineRegRBP}, kMachineRegRBX);
    if (mode == 2 || mode == 3) builder.Gen<MovqRegImm>(kMachineRegRBX, int64_t{1});
    if (mode == 6) builder.Gen<MovlRegImm>(kMachineRegRBX, 1);
    if (mode == 4) {
      builder.Gen<MovqRegOp>(kMachineRegRBX, {.base = kMachineRegRCX});
      builder.SetRecoveryPointAtLastInsn(fault);
      ir.AddEdge(next, fault);
      fault->insn_list().front()->SetRegAt(1, kMachineRegRBX);
    }
    builder.Gen<berberis::Branch>(exit);
    ir.AddEdge(next, exit);
    builder.StartBasicBlock(exit);
    if (mode == 2 || mode == 5 || mode == 6) {
      builder.Gen<MovqOpReg>({.base = kMachineRegRBP}, kMachineRegRBX);
    }
    builder.Gen<Jump>(kNullGuestAddr);
    const auto size = next->insn_list().size();
    RemoveNopRegMoves(&ir);
    const bool fold = mode == 0 || mode == 2 || mode == 3 || mode == 6;
    EXPECT_EQ(next->insn_list().size(), size - fold);
    EXPECT_EQ(first->insn_list().front()->RegAt(0), fold ? kMachineRegRCX : kMachineRegRBX);
    EXPECT_EQ(first->insn_list().front()->recovery_bb(), fault);
  }
}

TEST(MachineIRRemoveNopRegMovesTest, FoldIndexedVectorLoadWithRecovery) {
  Arena arena;
  MachineIR ir(&arena);
  MachineIRBuilder builder(&ir);
  auto* first = ir.NewBasicBlock();
  auto* next = ir.NewBasicBlock();
  auto* fault = ir.NewBasicBlock();
  builder.StartBasicBlock(first);
  builder.Gen<MovdquXRegOp>(kMachineRegXMM0,
                            {.base = kMachineRegRBX, .index = kMachineRegRCX, .disp = 32});
  builder.SetRecoveryPointAtLastInsn(fault);
  builder.Gen<berberis::Branch>(next);
  ir.AddEdge(first, fault);
  ir.AddEdge(first, next);
  builder.StartBasicBlock(fault);
  builder.Gen<Jump>(kNullGuestAddr);
  builder.StartBasicBlock(next);
  builder.Gen<Copy>(kMachineRegXMM3, kMachineRegXMM0, kMeta<&kXmmReg>);
  builder.Gen<Jump>(kNullGuestAddr);
  RemoveNopRegMoves(&ir);
  EXPECT_EQ(next->insn_list().size(), 1u);
  EXPECT_EQ(first->insn_list().front()->RegAt(0), kMachineRegXMM3);
  EXPECT_EQ(first->insn_list().front()->recovery_bb(), fault);
}

TEST(MachineIRRemoveNopRegMovesTest, FoldOnlyInPlaceContextExtensions) {
  for (int mode = 0; mode < 6; ++mode) {
    Arena arena;
    MachineIR ir(&arena);
    auto* bb = ir.NewBasicBlock();
    MachineIRBuilder builder(&ir);
    builder.StartBasicBlock(bb);
    const int32_t disp = mode == 3 ? offsetof(ThreadState, cpu.flags)
                                  : offsetof(ThreadState, cpu.x[7]);
    builder.Gen<MovqRegOp>(kMachineRegRBX,
                           {.base = mode == 2 ? kMachineRegRCX : kMachineRegRBP, .disp = disp});
    if (mode == 4) builder.Gen<MovlRegImm>(kMachineRegRCX, 1);
    if (mode == 5) {
      builder.Gen<MovsxlqRegReg>(kMachineRegRBX, kMachineRegRBX);
    } else {
      builder.Gen<MovlRegReg>(mode == 1 ? kMachineRegRCX : kMachineRegRBX, kMachineRegRBX);
    }
    builder.Gen<Jump>(kNullGuestAddr);
    const auto size = bb->insn_list().size();
    RemoveNopRegMoves(&ir);
    EXPECT_EQ(bb->insn_list().size(), size - (mode == 0 || mode == 5));
    const auto* first = bb->insn_list().front();
    EXPECT_EQ(first->opcode(), mode == 0 ? kMachineOpMovlRegMemBaseDisp
                               : mode == 5 ? kMachineOpMovsxlqRegMemBaseDisp
                                           : kMachineOpMovqRegMemBaseDisp);
    EXPECT_EQ(AsMachineInsnX86_64(first)->disp(), static_cast<uint32_t>(disp));
  }
}

TEST(MachineIRRemoveNopRegMovesTest, LogicMayFeedMatchingRegisterZeroBranch) {
  for (int mode = 0; mode < 5; ++mode) {
    Arena arena;
    MachineIR ir(&arena);
    auto* bb = ir.NewBasicBlock();
    auto* taken = ir.NewBasicBlock();
    auto* other = ir.NewBasicBlock();
    MachineIRBuilder builder(&ir);
    builder.StartBasicBlock(bb);
    builder.Gen<XorlRegReg, kNoSSA>(kMachineRegRBX, kMachineRegRCX, kMachineRegFLAGS);
    if (mode == 1) {
      builder.Gen<TestqRegReg>(kMachineRegRBX, kMachineRegRBX, kMachineRegFLAGS);
    } else {
      if (mode == 2) builder.Gen<MovlRegImm>(kMachineRegRBX, 1);
      builder.Gen<TestlRegReg>(mode == 3 ? kMachineRegRCX : kMachineRegRBX,
                               mode == 4 ? kMachineRegRCX : kMachineRegRBX,
                               kMachineRegFLAGS);
    }
    builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, taken, other, kMachineRegFLAGS);
    for (auto* succ : {taken, other}) {
      ir.AddEdge(bb, succ);
      builder.StartBasicBlock(succ);
      builder.Gen<Jump>(kNullGuestAddr);
    }
    const auto size = bb->insn_list().size();
    RemoveNopRegMoves(&ir);
    EXPECT_EQ(bb->insn_list().size(), size - (mode == 0));
    EXPECT_EQ(CheckMachineIR(ir), kMachineIRCheckSuccess);
  }
}
#endif
// endregion

TEST(MachineIRRemoveNopRegMovesTest, RemovesHostRegisterMovedToItself) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb = machine_ir.NewBasicBlock();
  MachineIRBuilder builder(&machine_ir);

  builder.StartBasicBlock(bb);
  builder.Gen<MovdqaXRegXReg>(kMachineRegXMM3, kMachineRegXMM3);
  builder.Gen<MovsdXRegXReg, kNoSSA>(kMachineRegXMM4, kMachineRegXMM4);
  builder.Gen<MovssXRegXReg, kNoSSA>(kMachineRegXMM5, kMachineRegXMM5);
  builder.Gen<MovqRegReg>(kMachineRegRBX, kMachineRegRBX);
  builder.Gen<Jump>(kNullGuestAddr);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  RemoveNopRegMoves(&machine_ir);

  EXPECT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);
  ASSERT_EQ(bb->insn_list().size(), 1u);
  EXPECT_EQ(bb->insn_list().front()->opcode(), kMachineOpJump);
}

TEST(MachineIRRemoveNopRegMovesTest, KeepsMovesThatChangeTheirDestination) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb = machine_ir.NewBasicBlock();
  MachineIRBuilder builder(&machine_ir);

  builder.StartBasicBlock(bb);
  // Different registers.
  builder.Gen<MovdqaXRegXReg>(kMachineRegXMM3, kMachineRegXMM4);
  builder.Gen<MovqRegReg>(kMachineRegRBX, kMachineRegRCX);
  // MOVL clears bits 32..63 of its destination.
  builder.Gen<MovlRegReg>(kMachineRegRBX, kMachineRegRBX);
  builder.Gen<Jump>(kNullGuestAddr);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  RemoveNopRegMoves(&machine_ir);

  ASSERT_EQ(bb->insn_list().size(), 4u);
  auto it = bb->insn_list().begin();
  EXPECT_EQ((*it++)->opcode(), kMachineOpMovdqaXRegXReg);
  EXPECT_EQ((*it++)->opcode(), kMachineOpMovqRegReg);
  EXPECT_EQ((*it++)->opcode(), kMachineOpMovlRegReg);
  EXPECT_EQ((*it)->opcode(), kMachineOpJump);
}

TEST(MachineIRRemoveNopRegMovesTest, KeepsVirtualRegisterMovedToItself) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb = machine_ir.NewBasicBlock();
  MachineIRBuilder builder(&machine_ir);

  MachineReg vreg = machine_ir.AllocVReg();
  builder.StartBasicBlock(bb);
  // Before allocation this defines vreg.
  builder.Gen<MovdqaXRegXReg>(vreg, vreg);
  builder.Gen<MovdqaXRegXReg>(kMachineRegXMM0, vreg);
  builder.Gen<Jump>(kNullGuestAddr);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  RemoveNopRegMoves(&machine_ir);

  EXPECT_EQ(bb->insn_list().size(), 3u);
}

}  // namespace

}  // namespace berberis::x86_64
