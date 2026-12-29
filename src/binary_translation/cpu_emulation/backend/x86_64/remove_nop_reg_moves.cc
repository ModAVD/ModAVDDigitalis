#include "berberis/backend/x86_64/remove_nop_reg_moves.h"

#include <iterator>
#include <utility>

#include "berberis/backend/x86_64/machine_ir.h"

namespace berberis::x86_64 {

namespace {

bool IsNopRegMove(const berberis::MachineInsn* insn) {
  switch (insn->opcode()) {
    case kMachineOpMovdqaXRegXReg:
    case kMachineOpMovsdXRegXReg:
    case kMachineOpMovssXRegXReg:
    case kMachineOpMovqRegReg:
      break;
    default:
      return false;
  }
  // Before allocation a vreg moved to itself is how a lowering gives a vreg a
  // definition; only an allocated host register moved to itself is a no-op.
  return insn->RegAt(0).IsHardReg() && insn->RegAt(0) == insn->RegAt(1);
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
// Adjacent full-width moves which repeat or undo the same copy leave both
// registers equal. MOVL and scalar SIMD moves do not have this property.
bool IsFullMove(const berberis::MachineInsn* op) {
  if (op->opcode() != kMachineOpMovqRegReg && op->opcode() != kMachineOpMovdqaXRegXReg &&
      op->opcode() != kMachineOpCopy) return false;
  const auto a = op->RegAt(0);
  const auto b = op->RegAt(1);
  if (op->has_side_effects()) return false;
  const auto size = op->RegKindAt(0).RegClass()->RegSize();
  return (IsGReg(a) && IsGReg(b) && size == 8) || (IsXReg(a) && IsXReg(b) && size == 16);
}

bool RepeatsMove(const berberis::MachineInsn* prior, const berberis::MachineInsn* op) {
  if (!IsFullMove(op) || !IsFullMove(prior)) return false;
  const auto a = prior->RegAt(0);
  const auto b = prior->RegAt(1);
  return (op->RegAt(0) == a && op->RegAt(1) == b) ||
         (op->RegAt(0) == b && op->RegAt(1) == a);
}

// Faulting loads end a block. Their normal continuation often starts with
// a copy to a loop-carried register. Allocation cannot normally coalesce
// those registers because the recovery edge still needs the old value.
//
// Check the allocated scratch on every path after the copy. A later fault
// observes registers *before* any output of that instruction is committed.
// Bound the search so a long generation-time walk just keeps the copy.
bool ScratchDiesAfterCopy(const MachineBasicBlock* start, MachineReg scratch) {
  const MachineBasicBlock* queue[16] = {start};
  int count = 1;
  int budget = 96;
  auto enqueue = [&](const MachineBasicBlock* next) {
    // Entry zero starts after the copy. A backedge must scan from the start.
    for (int i = 1; i < count; ++i) {
      if (queue[i] == next) return true;
    }
    if (count == 16) return false;
    queue[count++] = next;
    return true;
  };
  for (int i = 0; i < count; ++i) {
    const auto* bb = queue[i];
    const auto& ops = bb->insn_list();
    bool killed = false;
    for (auto it = i == 0 ? std::next(ops.begin()) : ops.begin(); it != ops.end(); ++it) {
      const auto* op = *it;
      if (--budget < 0 || op->opcode() == kMachineOpCallImm) return false;
      if (op->recovery_bb() && !enqueue(op->recovery_bb())) return false;
      for (int r = 0; r < op->NumRegOperands(); ++r) {
        if (op->RegAt(r) != scratch) continue;
        const auto kind = op->RegKindAt(r);
        if (kind.IsInput() || !kind.IsDef() || op->opcode() == kMachineOpPseudoDefReg) return false;
        // MOVL also overwrites the high half of a general register.
        if (kind.RegClass()->RegSize() < (IsXReg(scratch) ? 16 : 8) &&
            op->opcode() != kMachineOpMovlRegImm && op->opcode() != kMachineOpMovlRegReg &&
            op->opcode() != kMachineOpMovlRegMemBaseDisp &&
            op->opcode() != kMachineOpMovlRegMemBaseIndexDisp) return false;
        killed = true;
      }
      if (killed) break;
    }
    if (killed) continue;
    for (const auto* edge : bb->out_edges()) {
      if (!enqueue(edge->dst())) return false;
    }
  }
  return true;
}

void FoldRecoveryLoadCopy(MachineBasicBlock* bb, const MachineBasicBlock* entry) {
  auto& ops = bb->insn_list();
  if (ops.size() < 2 || ops.back()->opcode() != kMachineOpBranch ||
      bb->out_edges().size() != 2) return;
  auto* load = *std::prev(ops.end(), 2);
  if (!load->recovery_bb()) return;
  switch (load->opcode()) {
    case kMachineOpMovqRegMemBaseDisp:
    case kMachineOpMovqRegMemBaseIndexDisp:
    case kMachineOpMovlRegMemBaseDisp:
    case kMachineOpMovlRegMemBaseIndexDisp:
    case kMachineOpMovdquXRegMemBaseDisp:
    case kMachineOpMovdquXRegMemBaseIndexDisp:
      break;
    default:
      return;
  }
  auto* next = bb->out_edges()[0]->dst();
  auto* fault = bb->out_edges()[1]->dst();
  if (next == load->recovery_bb()) std::swap(next, fault);
  if (fault != load->recovery_bb() || next == bb || next == entry || next->is_recovery() ||
      next != static_cast<const berberis::Branch*>(ops.back())->then_bb() ||
      next->in_edges().size() != 1 || next->insn_list().empty()) return;
  const auto* copy = next->insn_list().front();
  if (copy->opcode() != kMachineOpCopy && copy->opcode() != kMachineOpMovqRegReg &&
      copy->opcode() != kMachineOpMovdqaXRegXReg) return;
  const auto dst = copy->RegAt(0);
  const auto src = copy->RegAt(1);
  if (src != load->RegAt(0) || dst == src || dst == kMachineRegRBP || dst == kMachineRegRSP ||
      copy->has_side_effects() || copy->recovery_bb() || copy->recovery_pc() ||
      !((IsGReg(src) && IsGReg(dst)) || (IsXReg(src) && IsXReg(dst))) ||
      !ScratchDiesAfterCopy(next, src)) return;
  // A single x86 MOV uses the old address even if dst is the base or index,
  // and leaves dst untouched on a fault. Keep the load and its recovery edge.
  load->SetRegAt(0, dst);
  next->insn_list().pop_front();
}

// W-register arguments frequently start as a 64-bit context load followed
// by a self MOVL. After allocation the same physical register proves that
// the wide value dies here. Narrow only ordinary X0..X30 slots, never a
// faulting guest load, a spill, a reservation or a thread control field.
bool FoldContextExtension(MachineIR* ir, MachineInsnList::iterator load,
                          const berberis::MachineInsn* ext) {
  auto* read = *load;
  if (read->opcode() != kMachineOpMovqRegMemBaseDisp || read->RegAt(1) != kMachineRegRBP ||
      read->has_side_effects() || read->recovery_bb() || read->recovery_pc() != kNullGuestAddr ||
      ext->NumRegOperands() != 2 || ext->has_side_effects() || ext->recovery_bb() ||
      ext->recovery_pc() != kNullGuestAddr) {
    return false;
  }
  const auto dst = read->RegAt(0);
  if (!dst.IsHardReg() || dst == kMachineRegRBP ||
      ext->RegAt(0) != dst || ext->RegAt(1) != dst) {
    return false;
  }
  const uint32_t disp = AsMachineInsnX86_64(read)->disp();
  constexpr uint32_t first = offsetof(ThreadState, cpu.x[0]);
  constexpr uint32_t last = offsetof(ThreadState, cpu.x[30]);
  if (disp - first > last - first || (disp - first) % sizeof(uint64_t) != 0) return false;
  const MemoryOperand mem{.base = kMachineRegRBP, .disp = static_cast<int32_t>(disp)};
  switch (ext->opcode()) {
    case kMachineOpMovlRegReg: *load = ir->NewInsn<MovlRegOp>(dst, mem); break;
    case kMachineOpMovsxlqRegReg: *load = ir->NewInsn<MovsxlqRegOp>(dst, mem); break;
    case kMachineOpMovzxblRegReg: *load = ir->NewInsn<MovzxblRegOp>(dst, mem); break;
    case kMachineOpMovzxwlRegReg: *load = ir->NewInsn<MovzxwlRegOp>(dst, mem); break;
    case kMachineOpMovsxblRegReg: *load = ir->NewInsn<MovsxblRegOp>(dst, mem); break;
    case kMachineOpMovsxwlRegReg: *load = ir->NewInsn<MovsxwlRegOp>(dst, mem); break;
    case kMachineOpMovsxbqRegReg: *load = ir->NewInsn<MovsxbqRegOp>(dst, mem); break;
    case kMachineOpMovsxwqRegReg: *load = ir->NewInsn<MovsxwqRegOp>(dst, mem); break;
    default: return false;
  }
  return true;
}

// At the end of a block EOR/AND/ORR followed by CBZ/CBNZ can use the
// logic instruction's ZF directly. After allocation the copies between
// them are gone. Keep the test for mismatched widths or non-register inputs.
void RemoveRedundantZeroTest(MachineInsnList& insns) {
  if (insns.size() < 3 || insns.back()->opcode() != kMachineOpCondBranch) return;
  auto test = std::prev(insns.end(), 2);
  auto* op = *std::prev(test);
  if ((*test)->opcode() != kMachineOpTestlRegReg && (*test)->opcode() != kMachineOpTestqRegReg) {
    return;
  }
  switch (op->opcode()) {
    case kMachineOpAndlRegReg:
    case kMachineOpAndlRegImm:
    case kMachineOpOrlRegReg:
    case kMachineOpOrlRegImm:
    case kMachineOpXorlRegReg:
    case kMachineOpXorlRegImm:
      if ((*test)->opcode() != kMachineOpTestlRegReg) return;
      break;
    case kMachineOpAndqRegReg:
    case kMachineOpAndqRegImm:
    case kMachineOpOrqRegReg:
    case kMachineOpOrqRegImm:
    case kMachineOpXorqRegReg:
    case kMachineOpXorqRegImm:
      if ((*test)->opcode() != kMachineOpTestqRegReg) return;
      break;
    default:
      return;
  }
  // Logic and TEST have identical SF/ZF/PF and clear CF and OF.
  auto reg = op->RegAt(0);
  if (reg.IsHardReg() && (*test)->RegAt(0) == reg && (*test)->RegAt(1) == reg &&
      !(*test)->has_side_effects() && (*test)->RegAt(2) == kMachineRegFLAGS &&
      op->RegAt(op->NumRegOperands() - 1) == kMachineRegFLAGS &&
      insns.back()->RegAt(0) == kMachineRegFLAGS) {
    insns.erase(test);
  }
}
#endif
// endregion

}  // namespace

void RemoveNopRegMoves(MachineIR* machine_ir) {
  for (auto* machine_bb : machine_ir->bb_list()) {
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    auto& ops = machine_bb->insn_list();
    for (auto it = ops.begin(); it != ops.end();) {
      if (IsNopRegMove(*it) ||
          (it != ops.begin() && (RepeatsMove(*std::prev(it), *it) ||
                                 FoldContextExtension(machine_ir, std::prev(it), *it)))) {
        it = ops.erase(it);
      } else {
        ++it;
      }
    }
    RemoveRedundantZeroTest(ops);
    FoldRecoveryLoadCopy(machine_bb, machine_ir->bb_list().front());
#else
    machine_bb->insn_list().remove_if(IsNopRegMove);
#endif
    // endregion
  }
}

}  // namespace berberis::x86_64
