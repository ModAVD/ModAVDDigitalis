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

#include "berberis/backend/x86_64/liveness_analyzer.h"

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/vreg_bit_set.h"
#include "berberis/base/arena_vector.h"

namespace berberis {

namespace x86_64 {

void LivenessAnalyzer::PropagateLiveIns() {
  // Take the blocks from the end of the list, to foster faster liveness
  // propagation from successors to predecessors.
  // TODO(b/179708579): For better post order approximation need to implement an
  // analog of BackwardDataFlowWorkList from High-level IR.
  ArenaVector<MachineBasicBlock*> worklist(machine_ir_->bb_list().begin(),
                                           machine_ir_->bb_list().end(),
                                           machine_ir_->arena());
  ArenaVector<bool> in_worklist(live_in_.size(), true, machine_ir_->arena());
  while (!worklist.empty()) {
    auto* bb = worklist.back();
    worklist.pop_back();
    in_worklist[bb->id()] = false;
    // Exit blocks have all regs dead at the end.
    bool changed = false;
    for (auto edge : bb->out_edges()) {
      changed |= live_in_[bb->id()].AddAllExcept(live_in_[edge->dst()->id()], defs_[bb->id()]);
    }
    if (changed) {
      // Since there is a change we need to process preds again.
      for (auto edge : bb->in_edges()) {
        auto* pred_bb = edge->src();
        if (!in_worklist[pred_bb->id()]) {
          in_worklist[pred_bb->id()] = true;
          worklist.push_back(pred_bb);
        }
      }
    }
  }
}

}  // namespace x86_64

}  // namespace berberis
