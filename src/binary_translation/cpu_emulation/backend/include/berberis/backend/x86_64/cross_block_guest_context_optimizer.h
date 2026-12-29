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

#ifndef BERBERIS_BACKEND_X86_64_CROSS_BLOCK_GUEST_CONTEXT_OPTIMIZER_H_
#define BERBERIS_BACKEND_X86_64_CROSS_BLOCK_GUEST_CONTEXT_OPTIMIZER_H_

#include <cstddef>

#include "berberis/backend/x86_64/machine_ir.h"

namespace berberis::x86_64 {

struct OptimizeCrossBlockParams {
  // Estimated number of live registers a longer lifetime may lead to.
  size_t general_reg_limit = 12;
  size_t simd_reg_limit = 14;
};

// Every guest memory access ends a basic block, so most uses of a guest
// register are in another block than its definition. This pass works on all
// blocks a definition reaches alone:
//
// 1. A read of a guest register copies the host register that still holds it.
// 2. A write that some path overwrites before reading it moves to the paths
//    that need it, among them the exits that resume in the region, e.g. after a
//    fault. The state is exact at every exit.
//
// Both keep a host register live for longer, which is only done while the
// estimated number of live registers allows it.
//
// Must run after critical edges are removed and before RenameVRegs, which
// connects the values across the blocks.
void OptimizeGuestContextAcrossBlocks(
    MachineIR* machine_ir,
    const OptimizeCrossBlockParams& params = OptimizeCrossBlockParams());

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_CROSS_BLOCK_GUEST_CONTEXT_OPTIMIZER_H_
