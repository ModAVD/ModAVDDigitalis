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

#ifndef BERBERIS_BACKEND_X86_64_LIVENESS_ANALYZER_H_
#define BERBERIS_BACKEND_X86_64_LIVENESS_ANALYZER_H_

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/vreg_bit_set.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/logging.h"

namespace berberis::x86_64 {

// Which registers are live at the beginning of each basic block. Leaves it to its user to walk over
// machine IR, see VRegMap::AssignNewVRegs().
class LivenessAnalyzer {
 public:
  explicit LivenessAnalyzer(const MachineIR* machine_ir)
      : machine_ir_(machine_ir),
        num_vreg_(machine_ir->NumVReg()),
        live_in_(machine_ir->arena()),
        defs_(machine_ir->arena()) {
    live_in_.reserve(machine_ir->NumBasicBlocks());
    defs_.reserve(machine_ir->NumBasicBlocks());
    for (size_t i = 0; i < machine_ir->NumBasicBlocks(); ++i) {
      live_in_.emplace_back(num_vreg_, machine_ir->arena());
      defs_.emplace_back(num_vreg_, machine_ir->arena());
    }
  }

  // Each basic block needs AddUse() for the registers that it uses before it writes them, and
  // AddDef() for all others that it writes. Then PropagateLiveIns() computes the result.
  void AddUse(const MachineBasicBlock* bb, MachineReg reg) { live_in_[bb->id()].Set(reg); }
  void AddDef(const MachineBasicBlock* bb, MachineReg reg) { defs_[bb->id()].Set(reg); }
  void PropagateLiveIns();

  bool IsLiveIn(const MachineBasicBlock* bb, MachineReg reg) const {
    return live_in_[bb->id()][reg];
  }

  const VRegBitSet& GetLiveIns(const MachineBasicBlock* bb) const { return live_in_[bb->id()]; }

  MachineReg GetFirstLiveIn(const MachineBasicBlock* bb) const {
    return GetNextLiveIn(bb, kInvalidMachineReg);
  }

  MachineReg GetNextLiveIn(const MachineBasicBlock* bb, MachineReg prev) const {
    CHECK(prev == kInvalidMachineReg || prev.IsVReg());
    CHECK(prev == kInvalidMachineReg || prev.GetVRegIndex() < static_cast<uint32_t>(num_vreg_));

    const VRegBitSet& live_in = live_in_[bb->id()];
    size_t vreg_index = live_in.FindFrom(prev == kInvalidMachineReg ? 0 : prev.GetVRegIndex() + 1);
    return vreg_index == live_in.Size() ? kInvalidMachineReg
                                        : MachineReg::CreateVRegFromIndex(vreg_index);
  }

 private:
  const MachineIR* machine_ir_;
  const int num_vreg_;
  // Contains a bit-set of live registers for each basic block.
  // Before PropagateLiveIns() these are only the registers that the basic block itself uses.
  ArenaVector<VRegBitSet> live_in_;
  // Registers that are written in the basic block.
  ArenaVector<VRegBitSet> defs_;
};

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_LIVENESS_ANALYZER_H_
