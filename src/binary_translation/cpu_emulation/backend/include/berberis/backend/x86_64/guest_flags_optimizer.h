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

#ifndef BERBERIS_BACKEND_X86_64_GUEST_FLAGS_OPTIMIZER_H_
#define BERBERIS_BACKEND_X86_64_GUEST_FLAGS_OPTIMIZER_H_

#include "berberis/backend/x86_64/machine_ir.h"

namespace berberis::x86_64 {

// Takes the ARM64 NZCV materialization (LAHF, SETO, AND, XOR and the store to
// cpu.flags) off the paths that never read it. Must run after critical edges
// are removed and before RenameVRegs, while a vreg has one name in all blocks.
//
// 1. A branch or conditional move that tests cpu.flags repeats the compare
//    that produced them and uses the host flags.
// 2. A store that some path overwrites before reading moves to the paths that
//    need the value. "Need" includes the exits that resume at an instruction of
//    the region: a faulting guest memory access, a pending signal and an
//    instruction handed to the interpreter. They repeat the compare, so the
//    handler sees the exact NZCV.
//
// The one exception to exact NZCV is a resume exit that a loop's back edge
// reaches, e.g. a load at the head of a loop whose last instruction is a
// compare. If the code after the load overwrites NZCV before reading it, the
// store is dropped, and cpu.flags holds an older NZCV there. A store in every
// iteration would cost more than this pass gains in such loops.
void OptimizeGuestFlags(MachineIR* machine_ir);

// Lets the paths that meet in front of a B.cond branch on their own. CCMP
// joins the path that compares with the one that takes NZCV from the
// instruction, whose outcome is known. Must run before critical edges are
// removed.
void ThreadGuestFlagBranches(MachineIR* machine_ir);

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_GUEST_FLAGS_OPTIMIZER_H_
