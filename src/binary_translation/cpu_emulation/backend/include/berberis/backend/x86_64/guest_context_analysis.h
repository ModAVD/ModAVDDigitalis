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

#ifndef BERBERIS_BACKEND_X86_64_GUEST_CONTEXT_ANALYSIS_H_
#define BERBERIS_BACKEND_X86_64_GUEST_CONTEXT_ANALYSIS_H_

#include <cstdint>

#include "berberis/backend/x86_64/machine_ir.h"

namespace berberis::x86_64 {

// The bytes [begin, end) of ThreadState an instruction accesses. Empty if none.
struct GuestContextRange {
  int32_t begin = 0;
  int32_t end = 0;
  // A load or store the context optimizers model. Any other instruction may
  // read and write the whole range.
  bool is_get = false;
  bool is_put = false;
};

[[nodiscard]] GuestContextRange GetGuestContextRange(const MachineIR* machine_ir,
                                                     const berberis::MachineInsn* insn);

// Whether the block leaves the region only to come back to an instruction that
// the region otherwise continues with: after a fault, a pending signal, or a
// guest instruction the interpreter runs. Unlike at any other exit, the guest
// code behind it is known.
[[nodiscard]] bool IsResumeExit(const MachineBasicBlock* bb);

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_GUEST_CONTEXT_ANALYSIS_H_
