/*
 * Copyright (C) 2026 The Android Open Source Project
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

#ifndef BERBERIS_BACKEND_X86_64_SIMPLIFY_SCALAR_SIMD_MOVES_H_
#define BERBERIS_BACKEND_X86_64_SIMPLIFY_SCALAR_SIMD_MOVES_H_

#include "berberis/backend/x86_64/machine_ir.h"

namespace berberis::x86_64 {

// A guest scalar FP write clears the rest of its vector register, and a scalar
// read takes only the low part. The frontend emits a MOVSS into a zeroed
// register for each write and the loop pass a MOVQ for each narrow read. Most
// of them change nothing, or change only bytes that no one reads:
//
//   xmm.s = load;  xmm.s *= y      // bytes 4..15 are still zero: no MOVSS
//   t = MOVQ(v);   x.s += t.s      // only 4 bytes of t are read: no MOVQ
//
// Replaces those with a full-width Copy, which later passes and the register
// allocator can remove. Also loads only 4 or 8 bytes of a guest register if no
// more are read, which gives the value a clean upper part.
//
// Must run after RenameVRegs (each virtual register crosses a block boundary
// only through live_in and live_out) and the guest context passes, which do not
// know the 4-byte loads, and before RemoveDeadCode, which drops the zeroed
// registers left without a use.
void SimplifyScalarSimdMoves(MachineIR* machine_ir);

// Reads the source of a full-width XMM Copy directly where the block neither
// changes the copy nor, before the last read of the copy, the source.
void ForwardReadOnlySimdCopies(MachineIR* machine_ir);

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_SIMPLIFY_SCALAR_SIMD_MOVES_H_
