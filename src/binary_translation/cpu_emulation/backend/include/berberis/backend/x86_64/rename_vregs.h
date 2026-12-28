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

#ifndef BERBERIS_BACKEND_X86_64_RENAME_VREGS_H_
#define BERBERIS_BACKEND_X86_64_RENAME_VREGS_H_

#include "berberis/backend/x86_64/liveness_analyzer.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/logging.h"

namespace berberis::x86_64 {

// Exported for testing only.
class VRegMap {
 public:
  explicit VRegMap(MachineIR* machine_ir)
      : machine_ir_(machine_ir),
        liveness_(machine_ir),
        vregs_(machine_ir->NumVReg(), VReg{}, machine_ir->arena()),
        map_(machine_ir->arena()) {}

  // Rename vregs so that they have different numbers in different basic blocks.
  // Remember the mapping of those that are live-in somewhere, so that it can be retrieved by Get().
  void AssignNewVRegs();

  // Liveness of the vregs before renaming.
  [[nodiscard]] const LivenessAnalyzer& liveness() const { return liveness_; }

  MachineReg Get(MachineReg reg, const MachineBasicBlock* bb) {
    const int live_in = vregs_[reg.GetVRegIndex()].live_in;
    CHECK_NE(live_in, -1);
    MachineReg& mapped_reg = map_[bb->id() * num_live_in_ + live_in];
    if (mapped_reg == kInvalidMachineReg) {
      mapped_reg = machine_ir_->AllocVReg();
    }
    return mapped_reg;
  }

  [[nodiscard]] const MachineRegClass* GetMaxRegClass(MachineReg reg) const {
    return vregs_[reg.GetVRegIndex()].max_width_reg_class;
  }

 private:
  struct VReg {
    const MachineRegClass* max_width_reg_class = nullptr;
    // Basic block where the vreg was seen last, and its number there.
    const MachineBasicBlock* bb = nullptr;
    MachineReg mapped_reg;
    // Column in the map, if the vreg is live-in somewhere.
    int live_in = -1;
  };

  MachineIR* machine_ir_;
  LivenessAnalyzer liveness_;
  ArenaVector<VReg> vregs_;
  size_t num_live_in_ = 0;
  // A row for each basic block. Most vregs are local to a basic block and have no column.
  ArenaVector<MachineReg> map_;
};

void RenameVRegs(MachineIR* machine_ir);

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_RENAME_VREGS_H_
