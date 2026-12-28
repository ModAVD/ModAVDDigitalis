// Loop guest context optimizer: slots it must keep in memory because they are
// accessed at more than one width or overlap another accessed slot's bytes.

#include "gtest/gtest.h"

#include "berberis/backend/x86_64/loop_guest_context_optimizer.h"

#include "berberis/backend/code_emitter.h"
#include "berberis/backend/x86_64/machine_ir_analysis.h"
#include "berberis/backend/x86_64/machine_ir_builder.h"
#include "berberis/backend/x86_64/machine_ir_check.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/guest_state/guest_state_opaque.h"

namespace berberis::x86_64 {

namespace {

bool HasSimdSlots() {
  return DoesCpuStateHaveDedicatedSimdRegs() || DoesCpuStateHaveDedicatedVecRegs();
}

int32_t SimdSlotOffset(int index) {
  return DoesCpuStateHaveDedicatedSimdRegs() ? GetThreadStateSimdRegOffset(index)
                                             : GetThreadStateVRegOffset(index);
}

TEST(MachineIRLoopGuestContextOptimizerOverlap, CollectLoopAccessesFindsUnmappableOffsets) {
  if (!HasSimdSlots()) {
    GTEST_SKIP() << "Guest CPU doesn't have SIMD registers";
  }
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* body = machine_ir.NewBasicBlock();
  MachineIRBuilder builder(&machine_ir);
  auto gp = machine_ir.AllocVReg();
  auto xmm = machine_ir.AllocVReg();

  builder.StartBasicBlock(body);
  // Slot 0: 64-bit and 128-bit SIMD accesses. One register can serve both.
  builder.GenSetSimd<8>(SimdSlotOffset(0), xmm);
  builder.GenGetSimd<16>(xmm, SimdSlotOffset(0));
  // Slot 3: the same widths, but the narrow access uses a general register.
  builder.GenGet(gp, SimdSlotOffset(3));
  builder.GenGetSimd<16>(xmm, SimdSlotOffset(3));
  // Slot 1: 128-bit, with its upper half also accessed at its own offset.
  builder.GenGetSimd<16>(xmm, SimdSlotOffset(1));
  builder.GenSetSimd<8>(SimdSlotOffset(1) + 8, xmm);
  // Slot 2 and a general register: one width each, no overlap.
  builder.GenGetSimd<16>(xmm, SimdSlotOffset(2));
  builder.GenSetSimd<16>(SimdSlotOffset(2), xmm);
  builder.GenGet(gp, GetThreadStateRegOffset(0));
  builder.GenPut(GetThreadStateRegOffset(0), gp);
  builder.Gen<Jump>(kNullGuestAddr);

  Loop loop(machine_ir.arena());
  loop.AddToBody(body);
  loop.AddEntryBlock(body);
  auto accesses = CollectLoopAccesses(&machine_ir, &loop);
  EXPECT_FALSE(accesses.At(SimdSlotOffset(0)).is_unmappable);
  EXPECT_TRUE(accesses.At(SimdSlotOffset(3)).is_unmappable);
  EXPECT_TRUE(accesses.At(SimdSlotOffset(1)).is_unmappable);
  EXPECT_TRUE(accesses.At(SimdSlotOffset(1) + 8).is_unmappable);
  EXPECT_FALSE(accesses.At(SimdSlotOffset(2)).is_unmappable);
  EXPECT_FALSE(accesses.At(GetThreadStateRegOffset(0)).is_unmappable);
}

// The second offset overlaps the first one only by the widest access there, and
// the last one overlaps the first one, but not the one between them.
TEST(MachineIRLoopGuestContextOptimizerOverlap, CollectLoopAccessesComparesWidestAccesses) {
  if (!HasSimdSlots()) {
    GTEST_SKIP() << "Guest CPU doesn't have SIMD registers";
  }
  Arena arena;
  MachineIR machine_ir(&arena);
  auto* body = machine_ir.NewBasicBlock();
  MachineIRBuilder builder(&machine_ir);
  auto gp = machine_ir.AllocVReg();
  auto xmm = machine_ir.AllocVReg();

  builder.StartBasicBlock(body);
  builder.GenGetSimd<8>(xmm, SimdSlotOffset(0));
  builder.GenSetSimd<16>(SimdSlotOffset(0), xmm);
  builder.GenGetSimd<8>(xmm, SimdSlotOffset(0) + 8);
  builder.GenSetSimd<16>(SimdSlotOffset(2), xmm);
  builder.Gen<MovwRegOp>(
      gp, {.base = kCPUStatePointer, .disp = static_cast<int32_t>(SimdSlotOffset(2) + 2)});
  builder.GenGetSimd<8>(xmm, SimdSlotOffset(2) + 8);
  builder.Gen<Jump>(kNullGuestAddr);

  Loop loop(machine_ir.arena());
  loop.AddToBody(body);
  loop.AddEntryBlock(body);
  auto accesses = CollectLoopAccesses(&machine_ir, &loop);
  ASSERT_EQ(accesses.offsets.size(), 5UL);
  for (const auto& accessed : accesses.offsets) {
    EXPECT_TRUE(accessed.is_unmappable) << accessed.offset;
  }
}

// The upper half's reader comes first, so the slots are not mixed-width at
// either offset: only the overlap keeps them in memory.
TEST(MachineIRLoopGuestContextOptimizerOverlap, OverlappingSlotsStayInMemory) {
  if (!HasSimdSlots()) {
    GTEST_SKIP() << "Guest CPU doesn't have SIMD registers";
  }
  Arena arena;
  MachineIR machine_ir(&arena);

  auto* preloop = machine_ir.NewBasicBlock();
  auto* body = machine_ir.NewBasicBlock();
  auto* afterloop = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(preloop, body);
  machine_ir.AddEdge(body, body);
  machine_ir.AddEdge(body, afterloop);

  auto upper = machine_ir.AllocVReg();
  auto wide = machine_ir.AllocVReg();
  const auto offset = SimdSlotOffset(0);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(preloop);
  builder.Gen<Branch>(body);

  builder.StartBasicBlock(body);
  builder.GenGetSimd<8>(upper, offset + 8);
  builder.GenSetSimd<16>(offset, wide);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, body, afterloop, kMachineRegFLAGS);

  builder.StartBasicBlock(afterloop);
  builder.Gen<Jump>(kNullGuestAddr);

  Loop loop(machine_ir.arena());
  loop.AddToBody(body);
  loop.AddEntryBlock(body);
  OptimizeLoop(&machine_ir, &loop);
  ASSERT_EQ(CheckMachineIR(machine_ir), x86_64::kMachineIRCheckSuccess);

  EXPECT_EQ(preloop->insn_list().size(), 1UL);
  ASSERT_EQ(body->insn_list().size(), 3UL);
  auto it = body->insn_list().begin();
  EXPECT_EQ((*it)->opcode(), kMachineOpMovsdXRegMemBaseDisp);
  EXPECT_EQ(AsMachineInsnX86_64(*it)->disp(), static_cast<uint32_t>(offset + 8));
  it++;
  EXPECT_EQ((*it)->opcode(), kMachineOpMovdqaMemBaseDispXReg);
  EXPECT_EQ(AsMachineInsnX86_64(*it)->disp(), static_cast<uint32_t>(offset));
  EXPECT_EQ(afterloop->insn_list().size(), 1UL);
}

// A scalar FP register of the ARM64 guest: read at 64 bits, written at 128.
// The 64-bit read comes first, and still the whole register is mapped.
TEST(MachineIRLoopGuestContextOptimizerOverlap, MixedWidthSimdSlotIsMappedWhole) {
  if (!HasSimdSlots()) {
    GTEST_SKIP() << "Guest CPU doesn't have SIMD registers";
  }
  Arena arena;
  MachineIR machine_ir(&arena);

  auto* preloop = machine_ir.NewBasicBlock();
  auto* body = machine_ir.NewBasicBlock();
  auto* afterloop = machine_ir.NewBasicBlock();
  machine_ir.AddEdge(preloop, body);
  machine_ir.AddEdge(body, body);
  machine_ir.AddEdge(body, afterloop);

  auto narrow = machine_ir.AllocVReg();
  auto wide = machine_ir.AllocVReg();
  const auto offset = SimdSlotOffset(0);

  MachineIRBuilder builder(&machine_ir);
  builder.StartBasicBlock(preloop);
  builder.Gen<Branch>(body);

  builder.StartBasicBlock(body);
  builder.GenGetSimd<8>(narrow, offset);
  builder.GenSetSimd<16>(offset, wide);
  builder.GenSetSimd<8>(offset, narrow);
  builder.Gen<CondBranch>(CodeEmitter::Condition::kZero, body, afterloop, kMachineRegFLAGS);

  builder.StartBasicBlock(afterloop);
  builder.Gen<Jump>(kNullGuestAddr);

  Loop loop(machine_ir.arena());
  loop.AddToBody(body);
  loop.AddEntryBlock(body);
  OptimizeLoop(&machine_ir, &loop);
  ASSERT_EQ(CheckMachineIR(machine_ir), x86_64::kMachineIRCheckSuccess);

  ASSERT_EQ(preloop->insn_list().size(), 2UL);
  auto* get = preloop->insn_list().front();
  EXPECT_EQ(get->opcode(), kMachineOpMovdqaXRegMemBaseDisp);
  EXPECT_EQ(AsMachineInsnX86_64(get)->disp(), static_cast<uint32_t>(offset));
  auto mapped = get->RegAt(0);

  ASSERT_EQ(body->insn_list().size(), 4UL);
  auto it = body->insn_list().begin();
  // MOVSD from memory clears the upper half.
  EXPECT_EQ((*it)->opcode(), kMachineOpMovqXRegXReg);
  EXPECT_EQ((*it)->RegAt(0), narrow);
  EXPECT_EQ((*it)->RegAt(1), mapped);
  it++;
  EXPECT_EQ((*it)->opcode(), kMachineOpCopy);
  EXPECT_EQ((*it)->RegAt(0), mapped);
  EXPECT_EQ((*it)->RegAt(1), wide);
  EXPECT_EQ((*it)->RegKindAt(0).RegClass(), &kXmmReg);
  it++;
  // MOVSD to memory keeps the upper half.
  EXPECT_EQ((*it)->opcode(), kMachineOpMovsdXRegXReg);
  EXPECT_EQ((*it)->RegAt(0), mapped);
  EXPECT_EQ((*it)->RegAt(1), narrow);

  ASSERT_EQ(afterloop->insn_list().size(), 2UL);
  auto* put = afterloop->insn_list().front();
  EXPECT_EQ(put->opcode(), kMachineOpMovdqaMemBaseDispXReg);
  EXPECT_EQ(put->RegAt(1), mapped);
}

}  // namespace

}  // namespace berberis::x86_64
