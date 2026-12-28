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

#include "berberis/backend/x86_64/rename_copy_uses.h"

#include <algorithm>
#include <cstdint>
#include <list>
#include <utility>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_analysis.h"
#include "berberis/base/algorithm.h"
#include "berberis/base/checks.h"

namespace berberis::x86_64 {

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
namespace {

// Whether an operand can read the source of a copy instead of its destination:
// it only reads, and no more bits than the copy moved.
bool CanReadCopySource(const MachineRegKind& kind, const MachineRegClass* copied) {
  return kind.IsInput() && !kind.IsDef() && kind.RegClass()->HasSameRegs(copied) &&
         kind.RegClass()->RegSize() <= copied->RegSize();
}

bool IsFullWidthCopy(const berberis::MachineInsn* insn) {
  if (insn->opcode() != kMachineOpCopy) {
    return false;
  }
  const auto* reg_class = insn->RegKindAt(0).RegClass();
  return reg_class == &kGeneralReg64 || reg_class == &kXmmReg;
}

}  // namespace

// ARM64 mixes two-address updates and SSA operations. Once LEA and VEX
// selection have made inputs read-only, fold local full-width copies into
// those inputs without globally renaming mutable registers.
void ForwardLocalCopies(MachineIR* ir) {
  struct LocalCopy {
    MachineInsnList* insns;
    MachineInsnList::iterator it;
    berberis::MachineInsn* insn;
  };
  ArenaVector<LocalCopy> copies(ir->arena());
  // The operands that define or read the register, and whether it is live out.
  constexpr unsigned kLiveOut = 1u << 31;
  ArenaVector<unsigned> refs(ir->NumVReg(), 0, ir->arena());
  for (auto* bb : ir->bb_list()) {
    for (MachineReg reg : bb->live_out()) {
      if (reg.IsVReg()) refs[reg.GetVRegIndex()] |= kLiveOut;
    }
    for (auto it = bb->insn_list().begin(); it != bb->insn_list().end(); ++it) {
      auto* insn = *it;
      for (int i = 0; i < insn->NumRegOperands(); ++i) {
        MachineReg reg = insn->RegAt(i);
        if (reg.IsVReg()) ++refs[reg.GetVRegIndex()];
      }
      // A 32-bit read ignores the high half of a GP copy. Even a zero-extending
      // MOVL can go away if only such reads use it. Keep the extension for
      // 64-bit consumers, especially addresses.
      if ((insn->opcode() == kMachineOpMovlRegReg || IsFullWidthCopy(insn)) &&
          insn->RegAt(0).IsVReg() && insn->RegAt(1).IsVReg() &&
          refs[insn->RegAt(0).GetVRegIndex()] < kLiveOut) {
        copies.push_back({&bb->insn_list(), it, insn});
      }
    }
  }

  constexpr int kMaxDistance = 32;
  MachineInsnList::iterator uses[kMaxDistance];
  for (const auto& [insns, copy_it, copy] : copies) {
    MachineReg src = copy->RegAt(1);
    MachineReg dst = copy->RegAt(0);
    // This also skips a copy erased below.
    if (dst == src || refs[dst.GetVRegIndex()] >= kLiveOut || refs[dst.GetVRegIndex()] < 2) {
      continue;
    }
    const bool zero_extend = copy->opcode() == kMachineOpMovlRegReg;
    const auto* cls = zero_extend ? &kGeneralReg32 : copy->RegKindAt(0).RegClass();

    // Find every use before the source changes, or keep the copy.
    int num_uses = 0;
    unsigned remaining = refs[dst.GetVRegIndex()] - 1;
    auto next = std::next(copy_it);
    for (int n = 0; remaining != 0 && n < kMaxDistance && next != insns->end(); ++n, ++next) {
      auto* op = *next;
      bool conflict = false;
      bool redefines_src = false;
      const unsigned remaining_before = remaining;
      for (int i = 0; i < op->NumRegOperands(); ++i) {
        const MachineReg reg = op->RegAt(i);
        if (reg == src && op->RegKindAt(i).IsDef()) {
          redefines_src = true;
          conflict |= op->RegKindAt(i).IsDefEarlyClobber();
        }
        if (reg == dst) {
          --remaining;
          // A GPR Copy can read a full 64-bit value even with the 32-bit
          // register class. Its emitter uses MOVQ or coalesces the registers.
          // A real MOVL must still clear the high half for this use.
          conflict |= !CanReadCopySource(op->RegKindAt(i), cls) ||
                      (zero_extend && op->opcode() == kMachineOpCopy);
        }
      }
      if (conflict || (redefines_src && remaining != 0)) {
        remaining = 1;
        break;
      }
      // A copy of a register to itself on the way goes as well.
      if (remaining != remaining_before || (op->is_copy() && op->RegAt(0) == op->RegAt(1))) {
        uses[num_uses++] = next;
      }
    }
    if (remaining != 0) {
      continue;
    }
    refs[src.GetVRegIndex()] += refs[dst.GetVRegIndex()] - 2;
    insns->erase(copy_it);
    for (int n = 0; n < num_uses; ++n) {
      auto* use = *uses[n];
      for (int i = 0; i < use->NumRegOperands(); ++i) {
        if (use->RegAt(i) == dst) use->SetRegAt(i, src);
      }
      if (use->is_copy() && use->RegAt(0) == use->RegAt(1)) {
        // The value went back to where it came from.
        refs[src.GetVRegIndex()] -= 2;
        insns->erase(uses[n]);
      }
    }
  }
}

// Loop context optimization turns every read of a mapped guest register into a
// copy that is still used behind the next recovery split. Read the mapped
// register instead while it holds the value, so that its copies die.
void ForwardCopiesAcrossBlocks(MachineIR* ir) {
  struct RegInfo {
    unsigned num_defs = 0;
    unsigned num_uses = 0;
    // If the only definition is a copy: its source, class and the last visited
    // block in which the source still holds the copied value.
    MachineReg src;
    // Whether the register is the source of such a copy.
    bool is_copied = false;
    const MachineBasicBlock* bb = nullptr;
    const MachineRegClass* reg_class = nullptr;
  };

  ArenaVector<RegInfo> regs(ir->NumVReg(), RegInfo{}, ir->arena());
  ArenaVector<MachineInsnList::iterator> first_copy(ir->NumBasicBlocks(), {}, ir->arena());
  for (auto* bb : ir->bb_list()) {
    auto& insns = bb->insn_list();
    first_copy[bb->id()] = insns.end();
    for (auto it = insns.begin(); it != insns.end(); ++it) {
      auto* insn = *it;
      if (insn->opcode() == kMachineOpCopy && first_copy[bb->id()] == insns.end()) {
        first_copy[bb->id()] = it;
      }
      for (int i = 0; i < insn->NumRegOperands(); ++i) {
        MachineReg reg = insn->RegAt(i);
        if (!reg.IsVReg()) continue;
        regs[reg.GetVRegIndex()].num_defs += insn->RegKindAt(i).IsDef();
        regs[reg.GetVRegIndex()].num_uses += insn->RegKindAt(i).IsInput();
      }
    }
  }

  ArenaVector<std::pair<MachineBasicBlock*, MachineInsnList::iterator>> all_copies(ir->arena());
  // The destinations of the copies that hold at the current instruction, and at
  // the end of each block visited so far, as a range of all_copies_out.
  MachineRegVector copies(ir->arena());
  MachineRegVector all_copies_out(ir->arena());
  ArenaVector<std::pair<uint32_t, uint32_t>> copies_out(ir->NumBasicBlocks(), {0, 0}, ir->arena());
  for (auto* bb : GetReversePostOrderBBList(ir)) {
    copies.clear();
    if (bb->in_edges().size() == 1) {
      const auto [begin, end] = copies_out[bb->in_edges().front()->src()->id()];
      for (uint32_t i = begin; i < end; ++i) {
        copies.push_back(all_copies_out[i]);
        regs[all_copies_out[i].GetVRegIndex()].bb = bb;
      }
    }
    // Nothing changes before the first copy.
    auto it = copies.empty() ? first_copy[bb->id()] : bb->insn_list().begin();
    while (it != bb->insn_list().end()) {
      auto* insn = *it++;
      bool changes_source = false;
      for (int i = 0; i < insn->NumRegOperands(); ++i) {
        MachineReg reg = insn->RegAt(i);
        if (!reg.IsVReg()) continue;
        auto& info = regs[reg.GetVRegIndex()];
        changes_source |= info.is_copied && insn->RegKindAt(i).IsDef();
        if (info.bb == bb && CanReadCopySource(insn->RegKindAt(i), info.reg_class)) {
          insn->SetRegAt(i, info.src);
          --info.num_uses;
          ++regs[info.src.GetVRegIndex()].num_uses;
        }
      }
      if (insn->is_copy() && insn->RegAt(0) == insn->RegAt(1)) {
        bb->insn_list().erase(std::prev(it));
        continue;
      }
      if (changes_source) {
        std::erase_if(copies, [&](MachineReg dst) {
          auto& info = regs[dst.GetVRegIndex()];
          for (int i = 0; i < insn->NumRegOperands(); ++i) {
            if (insn->RegKindAt(i).IsDef() && insn->RegAt(i) == info.src) {
              info.bb = nullptr;
              return true;
            }
          }
          return false;
        });
      }
      if (IsFullWidthCopy(insn)) {
        MachineReg dst = insn->RegAt(0);
        MachineReg src = insn->RegAt(1);
        if (dst.IsVReg() && src.IsVReg() && dst != src && regs[dst.GetVRegIndex()].num_defs == 1) {
          auto& info = regs[dst.GetVRegIndex()];
          info.src = src;
          info.bb = bb;
          info.reg_class = insn->RegKindAt(0).RegClass();
          regs[src.GetVRegIndex()].is_copied = true;
          copies.push_back(dst);
          all_copies.push_back({bb, std::prev(it)});
        }
      }
    }
    // Only single-predecessor successors import copies. Do not materialize
    // an outgoing list at exits or when all successors are joins.
    const auto& edges = bb->out_edges();
    if (copies.empty() || std::none_of(edges.begin(), edges.end(), [](auto* edge) {
          return edge->dst()->in_edges().size() == 1;
        })) {
      continue;
    }
    const uint32_t begin = all_copies_out.size();
    for (MachineReg dst : copies) {
      if (regs[dst.GetVRegIndex()].num_uses) all_copies_out.push_back(dst);
    }
    copies_out[bb->id()] = {begin, static_cast<uint32_t>(all_copies_out.size())};
  }
  // Remove dead copies now, before RenameVRegs connects their sources.
  while (!all_copies.empty()) {
    auto [bb, copy] = all_copies.back();
    all_copies.pop_back();
    if (!regs[(*copy)->RegAt(0).GetVRegIndex()].num_uses) {
      --regs[(*copy)->RegAt(1).GetVRegIndex()].num_uses;
      bb->insn_list().erase(copy);
    }
  }
}
#endif
// endregion

MachineReg RenameCopyUsesMap::Get(MachineReg reg) const {
  MachineReg renamed = RenameDataForReg(reg).renamed;
  if (renamed == kInvalidMachineReg) {
    return kInvalidMachineReg;
  }
  if (RenameDataForReg(renamed).last_def_time > RenameDataForReg(reg).renaming_time) {
    return kInvalidMachineReg;
  }
  return renamed;
}

void RenameCopyUsesMap::RenameUseIfMapped(berberis::MachineInsn* insn, int i) {
  if (insn->RegKindAt(i).RegClass()->NumRegs() == 1) {
    return;
  }
  MachineReg reg = insn->RegAt(i);
  if (!reg.IsVReg()) {
    return;
  }
  // Renaming is only possible for USE without DEF.
  MachineReg mapped = Get(reg);
  // region digitalis
  // An early-clobber def is written before the uses are read, so a use must never be renamed
  // to the register it clobbers.
  if (mapped != kInvalidMachineReg) {
    for (int j = 0; j < insn->NumRegOperands(); ++j) {
      if (insn->RegKindAt(j).IsDefEarlyClobber() && insn->RegAt(j) == mapped) {
        return;
      }
    }
  }
  // endregion
  if (mapped != kInvalidMachineReg) {
    insn->SetRegAt(i, mapped);
  }
}

void RenameCopyUsesMap::ProcessDef(berberis::MachineInsn* insn, int i) {
  MachineReg reg = insn->RegAt(i);

  if (!reg.IsVReg()) {
    return;
  }

  RenameDataForReg(reg) = {kInvalidMachineReg, 0, time_};
}

void RenameCopyUsesMap::ProcessCopy(berberis::MachineInsn* copy) {
  auto dst = copy->RegAt(0);
  auto src = copy->RegAt(1);
  if (!dst.IsVReg() || !src.IsVReg()) {
    return;
  }

  if (Contains(bb_->live_out(), dst) && !Contains(bb_->live_out(), src)) {
    // If dst is a live-out then renaming it to src won't help eliminate the copy. So instead we
    // rename src to dst.
    // When dst and src are both live-out, we choose to rename dst to src. This means that when
    // either dst or src is copied to another live-out register, say dst2, both dst and dst2 will
    // be renamed to src by the global renamer.
    RenameDataForReg(src).renamed = dst;
    RenameDataForReg(src).renaming_time = time_;
  } else {
    RenameDataForReg(dst) = {src, time_, time_};
  }
}

void RenameCopyUsesMap::StartBasicBlock(MachineBasicBlock* bb) {
  bb_ = bb;
  for (auto& data : map_) {
    data = {kInvalidMachineReg, 0, 0};
  }
}

void DuplicateLiveOutsMap::SaveDuplicates(int bb_id, MachineReg reg1, MachineReg reg2) {
  CHECK(reg1.IsVReg() && reg2.IsVReg());
  CHECK_NE(reg1.GetVRegIndex(), reg2.GetVRegIndex());
  duplicate_live_outs_map_.at(bb_id).at(reg1.GetVRegIndex()) = reg2;
  bb_contains_duplicates_map_.at(bb_id) = true;
}

void DuplicateLiveOutsMap::ProcessDef(const berberis::MachineBasicBlock* bb,
                                      const berberis::MachineInsn* insn,
                                      int i) {
  MachineReg reg = insn->RegAt(i);
  if (!reg.IsVReg()) {
    return;
  }
  registers_defined_map_.at(bb->id()).at(reg.GetVRegIndex()) = true;
}

void DuplicateLiveOutsMap::RenameAndRemoveDuplicateLiveIns(
    berberis::MachineIR* machine_ir,
    berberis::MachineBasicBlock* bb,
    const berberis::MachineBasicBlock* prev_bb) {
  ArenaVector<bool> bb_renamed_live_in_registers_map(
      machine_ir->NumVReg(), false, machine_ir->arena());
  ArenaVector<bool> live_ins_map(machine_ir->NumVReg(), false, machine_ir->arena());
  for (auto live_in : bb->live_in()) {
    live_ins_map.at(live_in.GetVRegIndex()) = true;
  }
  bool live_in_register_renaming_occurred = false;
  for (auto* insn : bb->insn_list()) {
    for (int i = 0; i < insn->NumRegOperands(); ++i) {
      auto reg = insn->RegAt(i);
      if (Contains(bb->live_out(), reg)) {
        continue;
      }
      auto mapped_reg = GetDuplicate(prev_bb, reg);
      if (mapped_reg.IsInvalidReg()) {
        continue;
      }
      if (BasicBlockDefinesRegister(bb, reg) || BasicBlockDefinesRegister(bb, mapped_reg)) {
        continue;
      }
      CHECK(live_ins_map.at(reg.GetVRegIndex()));
      // 'mapped_reg' may not live-in into this block and only be used in another successor of
      // 'prev_bb'. In this case, we can introduce it as a new live_in register to replace reg.
      if (!live_ins_map.at(mapped_reg.GetVRegIndex())) {
        bb->live_in().push_back(mapped_reg);
        live_ins_map.at(mapped_reg.GetVRegIndex()) = true;
      }
      live_in_register_renaming_occurred = true;
      bb_renamed_live_in_registers_map.at(reg.GetVRegIndex()) = true;
      insn->SetRegAt(i, mapped_reg);
    }
  }
  if (!live_in_register_renaming_occurred) {
    return;
  }
  auto& live_in = bb->live_in();
  std::erase_if(live_in, [&](MachineReg live_in_reg) {
    return bb_renamed_live_in_registers_map.at(live_in_reg.GetVRegIndex());
  });
}

void ComputeDuplicateLiveOuts(MachineIR* machine_ir,
                              MachineBasicBlock* bb,
                              const RenameCopyUsesMap* rename_copy_uses_map,
                              DuplicateLiveOutsMap* duplicate_live_outs_map) {
  ArenaVector<bool> bb_live_outs_set(machine_ir->NumVReg(), false, machine_ir->arena());
  for (auto reg : bb->live_out()) {
    CHECK(reg.IsVReg());
    bb_live_outs_set.at(reg.GetVRegIndex()) = true;
  }
  for (auto reg : bb->live_out()) {
    MachineReg mapped = rename_copy_uses_map->Get(reg);
    if (mapped.IsInvalidReg()) {
      continue;
    }
    if (bb_live_outs_set.at(mapped.GetVRegIndex())) {
      // We should never see a reg mapped to a mapped reg
      CHECK(rename_copy_uses_map->Get(mapped).IsInvalidReg());
      // Note that bb->live_out() can contain multiple instances of the same vreg, and so
      // SaveDuplicates may be called multiple times for the same pair, but SaveDuplicates is
      // implemented such that this is harmless.
      duplicate_live_outs_map->SaveDuplicates(bb->id(), reg, mapped);
    }
  }
}

void RemoveRedundantLiveOuts(MachineBasicBlock* bb) {
  auto& live_out = bb->live_out();
  std::erase_if(live_out, [&](MachineReg live_out_reg) {
    for (auto* edge : bb->out_edges()) {
      if (Contains(edge->dst()->live_in(), live_out_reg)) {
        return false;
      }
    }
    return true;
  });
}

void RenameCopyUsesInBasicBlock(MachineBasicBlock* bb,
                                RenameCopyUsesMap* rename_copy_uses_map,
                                DuplicateLiveOutsMap* duplicate_live_outs_map) {
  rename_copy_uses_map->StartBasicBlock(bb);
  for (auto* insn : bb->insn_list()) {
    // region digitalis
    // An instruction reads its uses before it writes its defs, so rename every use
    // first: otherwise a def that comes earlier in the operand list (`pmovsxbw x, x`
    // after `x = copy y`) drops the mapping its own use still needs, and the copy
    // stays. Upstream still interleaves both in one pass.
    for (int i = 0; i < insn->NumRegOperands(); ++i) {
      // Note that Def-Use operands cannot be renamed, so we handle them as Defs.
      if (!insn->RegKindAt(i).IsDef()) {
        rename_copy_uses_map->RenameUseIfMapped(insn, i);
      }
    }  // for use operand in insn
    for (int i = 0; i < insn->NumRegOperands(); ++i) {
      if (insn->RegKindAt(i).IsDef()) {
        rename_copy_uses_map->ProcessDef(insn, i);
        duplicate_live_outs_map->ProcessDef(bb, insn, i);
      }
    }  // for def operand in insn
    // endregion

    // Note that we intentionally rename copy's use before attempting to create a mapping, so that
    // the existing mappings are applied and propagated further.
    if (insn->is_copy()) {
      rename_copy_uses_map->ProcessCopy(insn);
    }
    rename_copy_uses_map->Tick();
  }  // For insn in bb
}

void RenameCopyUses(MachineIR* machine_ir) {
  RenameCopyUsesMap rename_copy_uses_map(machine_ir);
  DuplicateLiveOutsMap duplicate_live_outs_map(machine_ir);

  for (auto* bb : machine_ir->bb_list()) {
    RenameCopyUsesInBasicBlock(bb, &rename_copy_uses_map, &duplicate_live_outs_map);
    ComputeDuplicateLiveOuts(machine_ir, bb, &rename_copy_uses_map, &duplicate_live_outs_map);
  }

  for (auto* bb : machine_ir->bb_list()) {
    // This implementation only applies the optimization to basic blocks which have exactly one
    // predecessor. This is because extending this optimization to handle basic blocks with
    // multiple predecessors increases translation overhead, and we have never seen a case of a
    // basic block with multiple predecessors which can be optimized this way.
    // See b/448293427#comment16 for more details.
    if (bb->in_edges().size() != 1 || bb->live_in().size() < 1) {
      continue;
    }
    auto prev_bb = bb->in_edges().at(0)->src();
    if (!duplicate_live_outs_map.BasicBlockContainsDuplicateLiveOuts(prev_bb)) {
      continue;
    }
    duplicate_live_outs_map.RenameAndRemoveDuplicateLiveIns(machine_ir, bb, prev_bb);
  }

  for (auto* bb : machine_ir->bb_list()) {
    if (!duplicate_live_outs_map.BasicBlockContainsDuplicateLiveOuts(bb)) {
      continue;
    }
    RemoveRedundantLiveOuts(bb);
  }
}

}  // namespace berberis::x86_64
