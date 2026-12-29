/*
 * Copyright (C) 2026 utzcoz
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

#include "berberis/backend/x86_64/guest_context_analysis.h"

#include <cstddef>
#include <iterator>

#include "berberis/backend/x86_64/local_guest_context_optimizer.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/guest_state/guest_state_arch.h"

namespace berberis::x86_64 {

GuestContextRange GetGuestContextRange(const MachineIR* machine_ir,
                                       const berberis::MachineInsn* insn) {
  constexpr int32_t kEnd = sizeof(ThreadState);
  if (insn->opcode() == kMachineOpCallImm || insn->recovery_pc() != kNullGuestAddr) {
    return {.begin = 0, .end = kEnd};
  }
  for (int i = 0; i < insn->NumRegOperands(); i++) {
    if (insn->RegAt(i) != kCPUStatePointer) {
      continue;
    }
    const bool is_get = machine_ir->IsCPUStateGet(insn);
    if (is_get || machine_ir->IsCPUStatePut(insn)) {
      const int32_t disp = AsMachineInsnX86_64(insn)->disp();
      const int32_t size = GetContextAccess(insn).size;
      return {.begin = disp, .end = disp + size, .is_get = is_get, .is_put = !is_get};
    }
    // Only [base + disp] has a known range. Unused displacement fields are
    // uninitialized, and an index can reach any slot.
    auto [base, index] = OpcodeHasMemoryBaseIndex(insn->opcode(), 0);
    bool simple = base && !index;
    for (size_t operand = 1; operand < 3; ++operand) {
      auto [extra_base, extra_index] = OpcodeHasMemoryBaseIndex(insn->opcode(), operand);
      simple = simple && !extra_base && !extra_index;
    }
    if (!simple) {
      return {.begin = 0, .end = kEnd};
    }
    constexpr int32_t kMaxAccessSize = 32;
    const int32_t disp = AsMachineInsnX86_64(insn)->disp();
    return {.begin = disp, .end = disp + kMaxAccessSize};
  }
  return {};
}

bool IsResumeExit(const MachineBasicBlock* bb) {
  if (!bb->out_edges().empty() || bb->in_edges().size() != 1) {
    return false;
  }
  if (bb->is_recovery()) {
    return true;
  }
  if (bb->insn_list().empty() || bb->insn_list().back()->opcode() != kMachineOpJump) {
    return false;
  }
  const auto* pred = bb->in_edges().front()->src();
  if (pred->out_edges().size() != 2 || pred->insn_list().back()->opcode() != kMachineOpCondBranch) {
    return false;
  }
  switch (static_cast<const Jump*>(bb->insn_list().back())->kind()) {
    case Jump::Kind::kInterpret:
      return bb->IsCold();
    case Jump::Kind::kExitGeneratedCode: {
      if (pred->insn_list().size() < 2) {
        return false;
      }
      const auto* check = *std::prev(pred->insn_list().end(), 2);
      return check->opcode() == kMachineOpCmpbMemBaseDispImm &&
             check->RegAt(0) == kCPUStatePointer &&
             AsMachineInsnX86_64(check)->disp() == offsetof(ThreadState, pending_signals_status);
    }
    default:
      return false;
  }
}

}  // namespace berberis::x86_64
