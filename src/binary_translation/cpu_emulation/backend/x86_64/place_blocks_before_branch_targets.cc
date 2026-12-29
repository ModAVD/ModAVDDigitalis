#include "berberis/backend/x86_64/place_blocks_before_branch_targets.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_analysis.h"
#include "berberis/base/arena_vector.h"

namespace berberis::x86_64 {

namespace {

// Loop nesting deeper than this weighs the same.
constexpr uint32_t kMaxWeightedDepth = 8;

const MachineBasicBlock* UncondBranchTarget(const MachineBasicBlock* bb) {
  if (bb->insn_list().empty()) {
    return nullptr;
  }
  const auto* last = bb->insn_list().back();
  if (last->opcode() != kMachineOpBranch) {
    return nullptr;
  }
  return static_cast<const Branch*>(last)->then_bb();
}

// Whether `from` falls through to `to` when `to` is laid out right after it:
// one of its branch arms goes there.
bool BranchesTo(const MachineBasicBlock* from, const MachineBasicBlock* to) {
  if (from == nullptr || to == nullptr || from->insn_list().empty()) {
    return false;
  }
  const auto* last = from->insn_list().back();
  if (last->opcode() == kMachineOpBranch) {
    return static_cast<const Branch*>(last)->then_bb() == to;
  }
  if (last->opcode() == kMachineOpCondBranch) {
    const auto* branch = static_cast<const CondBranch*>(last);
    return branch->then_bb() == to || branch->else_bb() == to;
  }
  return false;
}

// Moves blocks that lie between the blocks of a loop without belonging to it,
// such as its exits, to right behind the loop. Reverse postorder often leaves
// the exit of the bottom test in front of the block that checks for pending
// signals and branches back: every iteration then takes a jump over the exit.
void MoveOtherBlocksBehindLoops(MachineIR* machine_ir, LoopVector* loops) {
  // Inner loops first. Blocks moved for an outer loop are in none of its inner
  // loops, so these stay in one piece.
  std::sort(loops->begin(), loops->end(), [](const Loop* a, const Loop* b) {
    return a->size() < b->size();
  });
  auto& bb_list = machine_ir->bb_list();
  ArenaVector<const Loop*> in_loop(machine_ir->NumBasicBlocks(), nullptr, machine_ir->arena());
  for (const auto* loop : *loops) {
    for (const auto* bb : *loop) {
      in_loop[bb->id()] = loop;
    }
    auto first = std::find_if(bb_list.begin(), bb_list.end(), [&](const auto* bb) {
      return in_loop[bb->id()] == loop;
    });
    auto end = bb_list.end();
    while (end != first && in_loop[(*std::prev(end))->id()] != loop) {
      --end;
    }
    size_t num_left = std::distance(first, end);
    for (auto it = first; num_left != 0; num_left--) {
      auto bb_it = it++;
      if (in_loop[(*bb_it)->id()] != loop) {
        bb_list.splice(end, bb_list, bb_it);
      }
    }
  }
}

}  // namespace

void PlaceBlocksBeforeBranchTargets(MachineIR* machine_ir) {
  auto& bb_list = machine_ir->bb_list();
  if (bb_list.size() < 3) {
    return;
  }

  // Moving a block leaves its position valid.
  ArenaVector<MachineBasicBlockList::iterator> position(
      machine_ir->NumBasicBlocks(), bb_list.end(), machine_ir->arena());
  bool may_have_loop = false;
  for (auto it = bb_list.begin(); it != bb_list.end(); ++it) {
    position[(*it)->id()] = it;
    for (const auto* edge : (*it)->out_edges()) {
      may_have_loop |= position[edge->dst()->id()] != bb_list.end();
    }
  }
  LoopVector loops(machine_ir->arena());
  if (may_have_loop) {
    loops = FindLoops(machine_ir);
    MoveOtherBlocksBehindLoops(machine_ir, &loops);
  }

  ArenaVector<uint32_t> depth(machine_ir->NumBasicBlocks(), 0, machine_ir->arena());
  for (const auto* loop : loops) {
    for (const auto* bb : *loop) {
      depth[bb->id()]++;
    }
  }
  auto weight = [&depth](const MachineBasicBlock* bb) -> uint64_t {
    if (bb == nullptr) {
      return 0;
    }
    return uint64_t{1} << (3 * std::min(depth[bb->id()], kMaxWeightedDepth));
  };

  const MachineBasicBlock* entry = bb_list.front();
  ArenaVector<MachineBasicBlock*> candidates(bb_list.begin(), bb_list.end(), machine_ir->arena());
  for (auto* bb : candidates) {
    const MachineBasicBlock* target = UncondBranchTarget(bb);
    if (bb == entry || bb->is_recovery() || target == nullptr || target == bb ||
        target == entry || target->is_recovery()) {
      continue;
    }
    auto bb_it = position[bb->id()];
    auto target_it = position[target->id()];
    if (target_it == bb_list.end()) {
      continue;
    }
    const MachineBasicBlock* target_prev = *std::prev(target_it);
    if (target_prev == bb) {
      continue;
    }
    // bb_it is not the first block, so it has a layout predecessor.
    const MachineBasicBlock* bb_prev = *std::prev(bb_it);
    auto bb_next_it = std::next(bb_it);
    const MachineBasicBlock* bb_next = bb_next_it == bb_list.end() ? nullptr : *bb_next_it;

    // Before: bb_prev, bb, bb_next ... target_prev, target.
    // After:  bb_prev, bb_next ... target_prev, bb, target.
    uint64_t gain = weight(bb);
    uint64_t loss = 0;
    if (BranchesTo(target_prev, bb)) {
      gain += weight(target_prev);
    }
    if (BranchesTo(target_prev, target)) {
      loss += weight(target_prev);
    }
    if (BranchesTo(bb_prev, bb)) {
      loss += weight(bb_prev);
    }
    if (BranchesTo(bb_prev, bb_next)) {
      gain += weight(bb_prev);
    }
    if (gain <= loss) {
      continue;
    }
    bb_list.splice(target_it, bb_list, bb_it);
  }
}

}  // namespace berberis::x86_64
