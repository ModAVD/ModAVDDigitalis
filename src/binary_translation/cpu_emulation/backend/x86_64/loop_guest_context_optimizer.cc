/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "berberis/backend/x86_64/loop_guest_context_optimizer.h"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <iterator>
#include <optional>
#include <tuple>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/base/algorithm.h"
#include "berberis/base/logging.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_state/guest_state_opaque.h"

namespace berberis::x86_64 {

void ReplaceGetAndUpdateMap(MachineIR* ir,
                            const MachineInsnList::iterator insn_it,
                            MemRegMap& mem_reg_map) {
  auto* insn = AsMachineInsnX86_64(*insn_it);
  auto disp = insn->disp();

  MovType regtype;
  switch (insn->opcode()) {
    case kMachineOpMovqRegMemBaseDisp:
      regtype = MovType::kMovq;
      break;
    case kMachineOpMovdqaXRegMemBaseDisp:
      regtype = MovType::kMovdqa;
      break;
    case kMachineOpMovwRegMemBaseDisp:
      regtype = MovType::kMovw;
      break;
    case kMachineOpMovsdXRegMemBaseDisp:
      regtype = MovType::kMovsd;
      break;
    default:
      LOG_ALWAYS_FATAL("Unrecognized Get instruction opcode");
  }

  if (!mem_reg_map[disp].has_value()) {
    auto reg = ir->AllocVReg();
    mem_reg_map[disp] = {reg, regtype, false};
  }

  auto dst = insn->RegAt(0);
  // region digitalis
  if (regtype == MovType::kMovsd && mem_reg_map[disp].value().mov_type == MovType::kMovdqa) {
    // The register holds the whole slot. MOVSD from memory clears the upper half.
    *insn_it = ir->NewInsn<MovqXRegXReg>(dst, mem_reg_map[disp].value().reg);
    return;
  }
  // endregion digitalis
  auto* new_insn =
      regtype == MovType::kMovdqa
          ? ir->NewInsn<Copy>(dst, mem_reg_map[disp].value().reg, kMeta<&kXmmReg>)
      : regtype == MovType::kMovsd
          ? ir->NewInsn<Copy>(dst, mem_reg_map[disp].value().reg, kMeta<&kFpReg64>)
          : ir->NewInsn<Copy>(dst, mem_reg_map[disp].value().reg, kMeta<&kGeneralReg64>);
  *insn_it = new_insn;
}

void ReplacePutAndUpdateMap(MachineIR* ir,
                            const MachineInsnList::iterator insn_it,
                            MemRegMap& mem_reg_map) {
  auto* insn = AsMachineInsnX86_64(*insn_it);
  auto disp = insn->disp();

  MovType regtype;
  switch (insn->opcode()) {
    case kMachineOpMovqMemBaseDispReg:
    case kMachineOpMovqMemBaseDispImm:
      regtype = MovType::kMovq;
      break;
    case kMachineOpMovdqaMemBaseDispXReg:
      regtype = MovType::kMovdqa;
      break;
    case kMachineOpMovwMemBaseDispReg:
      regtype = MovType::kMovw;
      break;
    case kMachineOpMovsdMemBaseDispXReg:
      regtype = MovType::kMovsd;
      break;
    default:
      LOG_ALWAYS_FATAL("Unrecognized Put instruction opcode");
  }

  if (!mem_reg_map[disp].has_value()) {
    auto reg = ir->AllocVReg();
    mem_reg_map[disp] = {reg, regtype, true};
  } else {
    mem_reg_map[disp].value().is_modified = true;
  }

  if (insn->opcode() == kMachineOpMovqMemBaseDispImm) {
    uint64_t imm = AsMachineInsnX86_64(insn)->imm();
    auto* new_insn = static_cast<berberis::MachineInsn*>(
        ir->NewInsn<MovqRegImm>(mem_reg_map[disp].value().reg, imm));
    *insn_it = new_insn;
  // region digitalis
  } else if (regtype == MovType::kMovsd &&
             mem_reg_map[disp].value().mov_type == MovType::kMovdqa) {
    // Like the store, replace the low half of the whole slot and keep the upper one.
    *insn_it = ir->NewInsn<MovsdXRegXReg, kNoSSA>(mem_reg_map[disp].value().reg, insn->RegAt(1));
  // endregion digitalis
  } else {
    MachineReg src = insn->RegAt(1);
    auto* new_insn =
        regtype == MovType::kMovdqa
            ? ir->NewInsn<Copy>(mem_reg_map[disp].value().reg, src, kMeta<&kXmmReg>)
        : regtype == MovType::kMovsd
            ? ir->NewInsn<Copy>(mem_reg_map[disp].value().reg, src, kMeta<&kFpReg64>)
            : ir->NewInsn<Copy>(mem_reg_map[disp].value().reg, src, kMeta<&kGeneralReg64>);
    *insn_it = new_insn;
  }
}

void GenerateGetInsns(MachineIR* ir,
                      MachineBasicBlock* bb,
                      const MemRegMap& mem_reg_map,
                      const ArenaVector<size_t>& mapped_offsets) {
  // Check that there is no critical edge.
  CHECK_EQ(bb->out_edges().size(), 1);

  auto insert_it = std::prev(bb->insn_list().end());
  CHECK_LE(mem_reg_map.size(), size_t{std::numeric_limits<int32_t>::max()});
  for (int32_t disp : mapped_offsets) {
    // It's tempting to generate Get only if there is a Get insn for the guest register in the loop,
    // but it would be incorrect because the loop can exit without updating
    // the mapped register, making the afterloop loading from the uninitialized
    // mapped register.

    // TODO(b/203826752) Do not generate the Get insn if the initialization of the mapped
    // register is not needed.
    auto reg_info = mem_reg_map[disp].value();
    berberis::MachineInsn* get_insn;
    switch (reg_info.mov_type) {
      case MovType::kMovq:
        get_insn = ir->NewInsn<MovqRegOp>(reg_info.reg, {.base = kMachineRegRBP, .disp = disp});
        break;
      case MovType::kMovdqa:
        get_insn = ir->NewInsn<MovdqaXRegOp>(reg_info.reg, {.base = kMachineRegRBP, .disp = disp});
        break;
      case MovType::kMovw:
        get_insn = ir->NewInsn<MovwRegOp>(reg_info.reg, {.base = kMachineRegRBP, .disp = disp});
        break;
      case MovType::kMovsd:
        get_insn = ir->NewInsn<MovsdXRegOp>(reg_info.reg, {.base = kMachineRegRBP, .disp = disp});
        break;
    }
    bb->insn_list().insert(insert_it, get_insn);
  }
}

void GeneratePutInsns(MachineIR* ir,
                      MachineBasicBlock* bb,
                      const MemRegMap& mem_reg_map,
                      const ArenaVector<size_t>& mapped_offsets) {
  // Check that there is no critical edge.
  CHECK_EQ(bb->in_edges().size(), 1);

  auto insert_it = bb->insn_list().begin();
  CHECK(static_cast<size_t>(static_cast<int32_t>(mem_reg_map.size())) == mem_reg_map.size());
  for (int32_t disp : mapped_offsets) {
    auto reg_info = mem_reg_map[disp].value();
    if (!reg_info.is_modified) {
      continue;
    }

    berberis::MachineInsn* put_insn;
    switch (reg_info.mov_type) {
      case MovType::kMovq:
        put_insn = ir->NewInsn<MovqOpReg>({.base = kMachineRegRBP, .disp = disp}, reg_info.reg);
        break;
      case MovType::kMovdqa:
        put_insn = ir->NewInsn<MovdqaOpXReg>({.base = kMachineRegRBP, .disp = disp}, reg_info.reg);
        break;
      case MovType::kMovw:
        put_insn = ir->NewInsn<MovwOpReg>({.base = kMachineRegRBP, .disp = disp}, reg_info.reg);
        break;
      case MovType::kMovsd:
        put_insn = ir->NewInsn<MovsdOpXReg>({.base = kMachineRegRBP, .disp = disp}, reg_info.reg);
        break;
    }

    bb->insn_list().insert(insert_it, put_insn);
  }
}

void GenerateGetsInPreloop(MachineIR* ir,
                           const Loop* loop,
                           const MemRegMap& mem_reg_map,
                           const ArenaVector<size_t>& mapped_offsets) {
  for (auto* entry_block : loop->entry_blocks()) {
    CHECK_GE(entry_block->in_edges().size(), 2);
    for (auto in_edge : entry_block->in_edges()) {
      if (Contains(*loop, in_edge->src())) {
        // The source of the edge is inside the loop.
        continue;
      }

      GenerateGetInsns(ir, in_edge->src(), mem_reg_map, mapped_offsets);
    }
  }
}

void GeneratePutsInPostloop(MachineIR* ir,
                            const Loop* loop,
                            const MemRegMap& mem_reg_map,
                            const ArenaVector<size_t>& mapped_offsets) {
  for (auto bb : *loop) {
    for (auto* out_edge : bb->out_edges()) {
      if (Contains(*loop, out_edge->dst())) {
        continue;
      }

      GeneratePutInsns(ir, out_edge->dst(), mem_reg_map, mapped_offsets);
    }
  }
}

// region digitalis
// A SIMD slot accessed as 64-bit MOVSD and 128-bit MOVDQA (every ARM64 scalar
// FP register: reads are narrow, writes clear the rest of the register) is
// mapped at its full width, see OptimizeLoop. Any other mix of widths or
// register classes stays in memory: one mapped register has one class, and the
// pre-loop load and post-loop store move one width.
//
// The same holds for a slot whose bytes another offset's access also covers
// (PMULL2 reads the upper half of a vector register at its own offset): a
// register mapped for either offset would hide the other access's write, or
// miss it. Leave both slots in memory.
LoopAccesses CollectLoopAccesses(const MachineIR* ir, const Loop* loop) {
  LoopAccesses accesses(ir->arena());
  auto& offsets = accesses.offsets;
  ArenaVector<int16_t> index_by_offset(sizeof(CPUState), -1, ir->arena());
  for (auto* bb : *loop) {
    for (auto insn_it = bb->insn_list().begin(); insn_it != bb->insn_list().end(); ++insn_it) {
      if (!ir->IsCPUStateGet(*insn_it) && !ir->IsCPUStatePut(*insn_it)) {
        continue;
      }
      accesses.insns.push_back(insn_it);
      const size_t disp = AsMachineInsnX86_64(*insn_it)->disp();
      const auto access = GetContextAccess(*insn_it);
      auto& index = index_by_offset.at(disp);
      if (index < 0) {
        index = offsets.size();
        offsets.push_back({disp, 1, access, false});
        continue;
      }
      auto& seen = offsets[index];
      seen.count++;
      if (seen.access.is_simd != access.is_simd ||
          (seen.access.size != access.size && !access.is_simd)) {
        seen.is_unmappable = true;
      }
      seen.access.size = std::max(seen.access.size, access.size);
    }
  }

  std::sort(offsets.begin(), offsets.end(), [](const auto& left, const auto& right) {
    return left.offset < right.offset;
  });
  size_t end = 0;
  for (size_t i = 0; i < offsets.size(); i++) {
    // `end` is behind all bytes of the offsets before this one.
    offsets[i].is_unmappable |= offsets[i].offset < end;
    end = std::max(end, offsets[i].offset + offsets[i].access.size);
    offsets[i].is_unmappable |= i + 1 < offsets.size() &&
                                offsets[i + 1].offset < offsets[i].offset + offsets[i].access.size;
  }
  return accesses;
}

const AccessedOffset& LoopAccesses::At(size_t offset) const {
  auto it = std::lower_bound(
      offsets.begin(), offsets.end(), offset, [](const auto& accessed, size_t offset) {
        return accessed.offset < offset;
      });
  CHECK(it != offsets.end() && it->offset == offset);
  return *it;
}
// endregion digitalis

OffsetCounterMap GetSortedOffsetCounters(const MachineIR* ir, const LoopAccesses& accesses) {
  OffsetCounterMap offset_counter_map(ir->arena());
  for (const auto& accessed : accesses.offsets) {
    offset_counter_map.push_back({accessed.offset, accessed.count});
  }

  std::sort(offset_counter_map.begin(), offset_counter_map.end(), [](auto pair1, auto pair2) {
    return std::get<1>(pair1) > std::get<1>(pair2);
  });

  return offset_counter_map;
}

void OptimizeLoop(MachineIR* machine_ir, Loop* loop, const OptimizeLoopParams& params) {
  const auto accesses = CollectLoopAccesses(machine_ir, loop);
  OffsetCounterMap sorted_offsets = GetSortedOffsetCounters(machine_ir, accesses);
  ArenaVector<bool> optimized_offsets(sizeof(CPUState), false, machine_ir->arena());

  size_t general_reg_count = 0;
  size_t simd_reg_count = 0;
  for (auto [offset, unused_counter] : sorted_offsets) {
    // region digitalis
    if (accesses.At(offset).is_unmappable) {
      continue;
    }
    // Never hoist the guest flags slot into a register around a loop. Upstream's
    // only guest has no such slot -- riscv64's DoesCpuStateHaveFlags() is false
    // and its GetThreadStateFlagOffset() CHECK-fails -- so this pass has never
    // had to keep one live across a loop, and doing so for the ARM64 guest
    // produces a region that computes wrong results: several Unity titles
    // rendered a blank frame, while the same regions are correct in the lite
    // tier, in the interpreter, and with this pass disabled.
    //
    // The slot is also the least rewarding thing to hoist, since nearly every
    // guest instruction writes it, so leaving it in memory costs almost nothing.
    if (DoesCpuStateHaveFlags() && offset == GetThreadStateFlagOffset()) {
      continue;
    }
    // endregion
    // TODO(b/232598137) Account for f and v register classes.
    // Simd regs.
    if (IsSimdOffset(offset)) {
      if (simd_reg_count++ < params.simd_reg_limit) {
        optimized_offsets[offset] = true;
      }
      continue;
    }
    // General regs and flags.
    if (general_reg_count++ < params.general_reg_limit) {
      optimized_offsets[offset] = true;
    }
  }

  MemRegMap mem_reg_map(sizeof(CPUState), std::nullopt, machine_ir->arena());
  // region digitalis
  // One 128-bit access makes the mapped register hold the whole slot, also
  // when a 64-bit access comes first.
  for (auto insn_it : accesses.insns) {
    if (GetContextAccess(*insn_it).size == 16) {
      auto disp = AsMachineInsnX86_64(*insn_it)->disp();
      if (optimized_offsets.at(disp) && !mem_reg_map[disp].has_value()) {
        mem_reg_map[disp] = {machine_ir->AllocVReg(), MovType::kMovdqa, false};
      }
    }
  }
  // endregion digitalis
  // Replace gets and puts with copy and update mem_reg_map.
  for (auto insn_it : accesses.insns) {
    // Skip insn if it accesses regs with low priority
    if (!optimized_offsets.at(AsMachineInsnX86_64(*insn_it)->disp())) {
      continue;
    }

    if (machine_ir->IsCPUStateGet(*insn_it)) {
      ReplaceGetAndUpdateMap(machine_ir, insn_it, mem_reg_map);
    } else {
      ReplacePutAndUpdateMap(machine_ir, insn_it, mem_reg_map);
    }
  }

  ArenaVector<size_t> mapped_offsets(machine_ir->arena());
  for (const auto& accessed : accesses.offsets) {
    if (optimized_offsets[accessed.offset]) {
      mapped_offsets.push_back(accessed.offset);
    }
  }
  GenerateGetsInPreloop(machine_ir, loop, mem_reg_map, mapped_offsets);
  GeneratePutsInPostloop(machine_ir, loop, mem_reg_map, mapped_offsets);
}

bool ContainsCall(Loop* loop) {
  for (auto* bb : *loop) {
    for (auto* insn : bb->insn_list()) {
      if (AsMachineInsnX86_64(insn)->opcode() == kMachineOpCallImm) {
        return true;
      }
    }
  }
  return false;
}

template <typename PredicateFunction>
void OptimizeLoopTree(MachineIR* machine_ir, LoopTreeNode* node, PredicateFunction predicate) {
  // region digitalis
  // A loop holding two or more sibling inner loops is not optimized as a whole:
  // each mapped guest register would stay live in a host register through every
  // inner loop, also those that never touch it, and the union of the siblings'
  // working sets spills inside the hot inner loop. An image-row loop with a
  // vector body and a scalar tail ran about 10% slower that way than with each inner
  // loop optimized on its own. A nest with at most one inner loop keeps the
  // outermost choice, which saves the gets and puts on every outer iteration.
  if (node->loop() && node->NumInnerloops() > 1) {
    for (size_t i = 0; i < node->NumInnerloops(); i++) {
      OptimizeLoopTree(machine_ir, node->GetInnerloopNode(i), predicate);
    }
    return;
  }
  // endregion digitalis
  if (node->loop() && predicate(node)) {
    OptimizeLoop(machine_ir, node->loop());
    return;
  }

  for (size_t i = 0; i < node->NumInnerloops(); i++) {
    OptimizeLoopTree(machine_ir, node->GetInnerloopNode(i), predicate);
  }
}

// region digitalis
// Every loop, whatever the order of the blocks, has an edge that doesn't lead
// to a later block. Most regions have no such edge.
bool MayHaveLoops(const MachineIR* machine_ir) {
  ArenaVector<bool> is_behind(machine_ir->NumBasicBlocks(), false, machine_ir->arena());
  for (auto* bb : machine_ir->bb_list()) {
    is_behind[bb->id()] = true;
    for (auto* edge : bb->out_edges()) {
      if (is_behind[edge->dst()->id()]) {
        return true;
      }
    }
  }
  return false;
}
// endregion digitalis

void RemoveLoopGuestContextAccesses(MachineIR* machine_ir) {
  // region digitalis
  if (!MayHaveLoops(machine_ir)) {
    return;
  }
  // endregion digitalis
  // TODO(b/203826752): Provide a better heuristic for deciding which loop to optimize.
  auto loop_tree = BuildLoopTree(machine_ir);
  if (IsConfigFlagSet(kVerboseTranslation) && machine_ir->contains_irreducible_loops()) {
    TRACE("Region contains at least one irreducible loop.");
  }

  auto predicate = [](LoopTreeNode* node) -> bool {
    // TODO(b/203826752): Avoid repeating calling the predicate for innerloops.
    return !ContainsCall(node->loop());
  };

  OptimizeLoopTree(machine_ir, loop_tree.root(), predicate);
}

}  // namespace berberis::x86_64
