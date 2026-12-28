#include "gtest/gtest.h"

#include <algorithm>
#include <cstdlib>
#include <vector>

#include "berberis/backend/code_emitter.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_builder.h"
#include "berberis/backend/x86_64/machine_ir_check.h"
#include "berberis/backend/x86_64/place_blocks_before_branch_targets.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/guest_state/guest_addr.h"

namespace berberis::x86_64 {

namespace {

std::vector<const MachineBasicBlock*> Layout(const MachineIR& machine_ir) {
  return {machine_ir.bb_list().begin(), machine_ir.bb_list().end()};
}

// bb0 enters the loop at its header bb3, which the builder laid out after the
// exit block; the latch bb1 branches back to bb3 or leaves through bb2.
TEST(MachineIRPlaceBlocksBeforeBranchTargetsTest, MovesLoopHeaderBeforeItsBody) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb0 = machine_ir.NewBasicBlock();
  auto* bb1 = machine_ir.NewBasicBlock();
  auto* bb2 = machine_ir.NewBasicBlock();
  auto* bb3 = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(bb0, bb3);
  machine_ir.AddEdge(bb1, bb3);
  machine_ir.AddEdge(bb1, bb2);
  machine_ir.AddEdge(bb3, bb1);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(bb0);
  builder.Gen<Branch>(bb3);
  builder.StartBasicBlock(bb1);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, bb3, bb2, kMachineRegFLAGS);
  builder.StartBasicBlock(bb2);
  builder.Gen<Jump>(kNullGuestAddr);
  builder.StartBasicBlock(bb3);
  builder.Gen<Branch>(bb1);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  PlaceBlocksBeforeBranchTargets(&machine_ir);

  EXPECT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);
  EXPECT_EQ(Layout(machine_ir), (std::vector<const MachineBasicBlock*>{bb0, bb3, bb1, bb2}));
}

// A loop with a bottom test in bb1 and its exit bb2 in front of bb3, which
// closes the loop unless it leaves through bb4. The exit moves out of the way,
// so that an iteration takes no other jump than the one back.
TEST(MachineIRPlaceBlocksBeforeBranchTargetsTest, MovesExitBehindLoop) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb0 = machine_ir.NewBasicBlock();
  auto* bb1 = machine_ir.NewBasicBlock();
  auto* bb2 = machine_ir.NewBasicBlock();
  auto* bb3 = machine_ir.NewBasicBlock();
  auto* bb4 = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(bb0, bb1);
  machine_ir.AddEdge(bb1, bb3);
  machine_ir.AddEdge(bb1, bb2);
  machine_ir.AddEdge(bb3, bb4);
  machine_ir.AddEdge(bb3, bb1);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(bb0);
  builder.Gen<Branch>(bb1);
  builder.StartBasicBlock(bb1);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kNotZero, bb3, bb2, kMachineRegFLAGS);
  builder.StartBasicBlock(bb2);
  builder.Gen<Jump>(kNullGuestAddr);
  builder.StartBasicBlock(bb3);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kEqual, bb4, bb1, kMachineRegFLAGS);
  builder.StartBasicBlock(bb4);
  builder.Gen<Jump>(kNullGuestAddr);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  PlaceBlocksBeforeBranchTargets(&machine_ir);

  EXPECT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);
  EXPECT_EQ(Layout(machine_ir), (std::vector<const MachineBasicBlock*>{bb0, bb1, bb3, bb2, bb4}));
}

// bb3 leaves the inner loop {bb2, bb4} for the latch bb5 of the outer loop
// {bb1, bb2, bb3, bb4, bb5}, whose exit is bb6.
TEST(MachineIRPlaceBlocksBeforeBranchTargetsTest, KeepsNestedLoopsInOnePiece) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb0 = machine_ir.NewBasicBlock();
  auto* bb1 = machine_ir.NewBasicBlock();
  auto* bb2 = machine_ir.NewBasicBlock();
  auto* bb3 = machine_ir.NewBasicBlock();
  auto* bb6 = machine_ir.NewBasicBlock();
  auto* bb4 = machine_ir.NewBasicBlock();
  auto* bb5 = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(bb0, bb1);
  machine_ir.AddEdge(bb1, bb2);
  machine_ir.AddEdge(bb1, bb6);
  machine_ir.AddEdge(bb2, bb4);
  machine_ir.AddEdge(bb2, bb3);
  machine_ir.AddEdge(bb3, bb5);
  machine_ir.AddEdge(bb4, bb2);
  machine_ir.AddEdge(bb5, bb1);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(bb0);
  builder.Gen<Branch>(bb1);
  builder.StartBasicBlock(bb1);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kNotZero, bb2, bb6, kMachineRegFLAGS);
  builder.StartBasicBlock(bb2);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kNotZero, bb4, bb3, kMachineRegFLAGS);
  builder.StartBasicBlock(bb3);
  builder.Gen<Branch>(bb5);
  builder.StartBasicBlock(bb6);
  builder.Gen<Jump>(kNullGuestAddr);
  builder.StartBasicBlock(bb4);
  builder.Gen<Branch>(bb2);
  builder.StartBasicBlock(bb5);
  builder.Gen<Branch>(bb1);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  PlaceBlocksBeforeBranchTargets(&machine_ir);

  EXPECT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);
  EXPECT_EQ(machine_ir.bb_list().front(), bb0);
  EXPECT_EQ(machine_ir.bb_list().back(), bb6);
  auto layout = Layout(machine_ir);
  auto position = [&](const MachineBasicBlock* bb) {
    return std::find(layout.begin(), layout.end(), bb) - layout.begin();
  };
  EXPECT_EQ(std::abs(position(bb2) - position(bb4)), 1);
}

// Moving bb1 before bb3 would let bb0 fall through to bb2 instead, and bb2
// would stop falling through to bb3: no jump is saved, so nothing moves.
TEST(MachineIRPlaceBlocksBeforeBranchTargetsTest, KeepsLayoutWhenNoJumpIsSaved) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb0 = machine_ir.NewBasicBlock();
  auto* bb1 = machine_ir.NewBasicBlock();
  auto* bb2 = machine_ir.NewBasicBlock();
  auto* bb3 = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(bb0, bb1);
  machine_ir.AddEdge(bb0, bb2);
  machine_ir.AddEdge(bb1, bb3);
  machine_ir.AddEdge(bb2, bb3);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(bb0);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, bb1, bb2, kMachineRegFLAGS);
  builder.StartBasicBlock(bb1);
  builder.Gen<Branch>(bb3);
  builder.StartBasicBlock(bb2);
  builder.Gen<Branch>(bb3);
  builder.StartBasicBlock(bb3);
  builder.Gen<Jump>(kNullGuestAddr);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  PlaceBlocksBeforeBranchTargets(&machine_ir);

  EXPECT_EQ(Layout(machine_ir), (std::vector<const MachineBasicBlock*>{bb0, bb1, bb2, bb3}));
}

// Moving bb2 before bb4 would let bb1 fall through to bb3, but every iteration
// of the loop bb3 pays for a jump behind it.
TEST(MachineIRPlaceBlocksBeforeBranchTargetsTest, KeepsLoopOfOneBlockNextToItsExit) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb0 = machine_ir.NewBasicBlock();
  auto* bb1 = machine_ir.NewBasicBlock();
  auto* bb2 = machine_ir.NewBasicBlock();
  auto* bb3 = machine_ir.NewBasicBlock();
  auto* bb4 = machine_ir.NewBasicBlock();
  auto* bb5 = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(bb0, bb1);
  machine_ir.AddEdge(bb0, bb2);
  machine_ir.AddEdge(bb1, bb3);
  machine_ir.AddEdge(bb1, bb5);
  machine_ir.AddEdge(bb2, bb4);
  machine_ir.AddEdge(bb3, bb3);
  machine_ir.AddEdge(bb3, bb4);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(bb0);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, bb1, bb2, kMachineRegFLAGS);
  builder.StartBasicBlock(bb1);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, bb3, bb5, kMachineRegFLAGS);
  builder.StartBasicBlock(bb2);
  builder.Gen<Branch>(bb4);
  builder.StartBasicBlock(bb3);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, bb3, bb4, kMachineRegFLAGS);
  builder.StartBasicBlock(bb4);
  builder.Gen<Jump>(kNullGuestAddr);
  builder.StartBasicBlock(bb5);
  builder.Gen<Jump>(kNullGuestAddr);
  ASSERT_EQ(CheckMachineIR(machine_ir), kMachineIRCheckSuccess);

  PlaceBlocksBeforeBranchTargets(&machine_ir);

  EXPECT_EQ(Layout(machine_ir),
            (std::vector<const MachineBasicBlock*>{bb0, bb1, bb2, bb3, bb4, bb5}));
}

// The entry block stays first even though it jumps over bb1, and a recovery
// block that branches back is not pulled out of the cold tail.
TEST(MachineIRPlaceBlocksBeforeBranchTargetsTest, KeepsEntryAndRecoveryBlocksInPlace) {
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* bb0 = machine_ir.NewBasicBlock();
  auto* bb1 = machine_ir.NewBasicBlock();
  auto* bb2 = machine_ir.NewBasicBlock();
  auto* bb3 = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(bb0, bb2);
  machine_ir.AddEdge(bb1, bb2);
  machine_ir.AddEdge(bb3, bb2);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(bb0);
  builder.Gen<Branch>(bb2);
  builder.StartBasicBlock(bb1);
  builder.Gen<Branch>(bb2);
  builder.StartBasicBlock(bb2);
  builder.Gen<Jump>(kNullGuestAddr);
  builder.StartBasicBlock(bb3);
  builder.Gen<Branch>(bb2);
  bb3->MarkAsRecovery();

  PlaceBlocksBeforeBranchTargets(&machine_ir);

  EXPECT_EQ(Layout(machine_ir), (std::vector<const MachineBasicBlock*>{bb0, bb1, bb2, bb3}));
}

}  // namespace

}  // namespace berberis::x86_64
