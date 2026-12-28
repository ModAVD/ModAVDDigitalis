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

#include "berberis/backend/x86_64/rename_vregs.h"

#include "berberis/backend/x86_64/liveness_analyzer.h"
#include "berberis/backend/x86_64/machine_ir.h"

namespace berberis::x86_64 {

namespace {

// Whether the instruction reads the register of its operand 'index'. No operand before that has the
// same register.
bool IsUsed(const berberis::MachineInsn* insn, int index) {
  for (int i = index; i < insn->NumRegOperands(); ++i) {
    if (insn->RegAt(i) == insn->RegAt(index) && insn->RegKindAt(i).IsInput()) {
      return true;
    }
  }
  return false;
}

}  // namespace

void VRegMap::AssignNewVRegs() {
  struct Renamed {
    MachineReg reg;
    MachineReg mapped_reg;
    const MachineBasicBlock* bb;
  };
  ArenaVector<Renamed> renamed(machine_ir_->arena());
  renamed.reserve(vregs_.size() * 2);

  for (auto* bb : machine_ir_->bb_list()) {
    for (auto* insn : bb->insn_list()) {
      for (int i = 0; i < insn->NumRegOperands(); ++i) {
        auto reg = insn->RegAt(i);
        if (!reg.IsVReg()) {
          continue;
        }
        VReg& vreg = vregs_[reg.GetVRegIndex()];
        if (vreg.bb != bb) {
          // First access in this basic block. That's all we need to know for liveness.
          if (IsUsed(insn, i)) {
            liveness_.AddUse(bb, reg);
          } else {
            liveness_.AddDef(bb, reg);
          }
          vreg.bb = bb;
          vreg.mapped_reg = machine_ir_->AllocVReg();
          renamed.push_back({reg, vreg.mapped_reg, bb});
        }
        insn->SetRegAt(i, vreg.mapped_reg);
        const auto* reg_class = insn->RegKindAt(i).RegClass();
        if (!vreg.max_width_reg_class) {
          vreg.max_width_reg_class = reg_class;
        } else if (vreg.max_width_reg_class != reg_class) {
          CHECK_EQ(IsGReg(vreg.max_width_reg_class), IsGReg(reg_class));
          CHECK_EQ(IsXReg(vreg.max_width_reg_class), IsXReg(reg_class));
          if (reg_class->RegSize() > vreg.max_width_reg_class->RegSize()) {
            vreg.max_width_reg_class = reg_class;
          }
        }
      }
    }
  }

  liveness_.PropagateLiveIns();

  VRegBitSet live_ins(vregs_.size(), machine_ir_->arena());
  for (const auto* bb : machine_ir_->bb_list()) {
    live_ins |= liveness_.GetLiveIns(bb);
  }
  for (size_t i = live_ins.FindFrom(0); i != live_ins.Size(); i = live_ins.FindFrom(i + 1)) {
    vregs_[i].live_in = num_live_in_++;
  }
  map_.resize(machine_ir_->NumBasicBlocks() * num_live_in_);
  for (auto [reg, mapped_reg, bb] : renamed) {
    if (int live_in = vregs_[reg.GetVRegIndex()].live_in; live_in != -1) {
      map_[bb->id() * num_live_in_ + live_in] = mapped_reg;
    }
  }
}

namespace {

// Builds the moves for all vregs that are live from 'pred_bb' into 'succ_bb'.
void GenInterBasicBlockMoves(MachineIR* machine_ir,
                             VRegMap* vreg_map,
                             MachineBasicBlock* pred_bb,
                             MachineBasicBlock* succ_bb) {
  const LivenessAnalyzer& liveness = vreg_map->liveness();
  const bool has_single_pred = succ_bb->in_edges().size() == 1;
  const size_t num_live_ins = liveness.GetLiveIns(succ_bb).Count();
  succ_bb->live_in().reserve(num_live_ins);
  pred_bb->live_out().reserve(num_live_ins);
  for (auto vreg = liveness.GetFirstLiveIn(succ_bb); vreg != kInvalidMachineReg;
       vreg = liveness.GetNextLiveIn(succ_bb, vreg)) {
    MachineReg pred_vreg = vreg_map->Get(vreg, pred_bb);
    MachineReg succ_vreg = vreg_map->Get(vreg, succ_bb);
    Copy* insn = machine_ir->NewInsn<Copy>(succ_vreg, pred_vreg, vreg_map->GetMaxRegClass(vreg));

    if (has_single_pred) {
      // Successor has single pred.
      // Build move at the beginning of succ.
      succ_bb->insn_list().push_front(insn);
      succ_bb->live_in().push_back(pred_vreg);
      pred_bb->live_out().push_back(pred_vreg);
    } else {
      // Successor has multiple preds.
      // Assume no critical edges, so pred has just one succ.
      // Build move at the end of pred.
      CHECK_EQ(pred_bb->out_edges().size(), 1);
      pred_bb->insn_list().insert(--pred_bb->insn_list().end(), insn);
      succ_bb->live_in().push_back(succ_vreg);
      pred_bb->live_out().push_back(succ_vreg);
    }
  }
}

}  // namespace

// Rename vregs so that they have different names in different basic blocks
// and build the data-flow connecting moves.
void RenameVRegs(MachineIR* machine_ir) {
  VRegMap vreg_map(machine_ir);
  vreg_map.AssignNewVRegs();

  // Build moves connecting the data-flow.
  for (auto* bb : machine_ir->bb_list()) {
    for (auto* edge : bb->out_edges()) {
      GenInterBasicBlockMoves(machine_ir, &vreg_map, bb, edge->dst());
    }
  }
}

}  // namespace berberis::x86_64
