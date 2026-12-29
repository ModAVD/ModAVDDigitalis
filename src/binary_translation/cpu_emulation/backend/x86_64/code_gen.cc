/*
 * Copyright (C) 2021 The Android Open Source Project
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

#include "berberis/backend/x86_64/code_gen.h"

#include "berberis/assembler/machine_code.h"
#include "berberis/backend/code_emitter.h"
#include "berberis/backend/common/machine_ir_opt.h"
#include "berberis/backend/common/reg_alloc.h"
#include "berberis/backend/x86_64/insn_folding.h"
#include "berberis/backend/x86_64/local_guest_context_optimizer.h"
#include "berberis/backend/x86_64/loop_guest_context_optimizer.h"
#include "berberis/backend/x86_64/lower_ssa_instructions.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_check.h"
#include "berberis/backend/x86_64/machine_ir_opt.h"
#include "berberis/backend/x86_64/merge_basic_blocks.h"
#include "berberis/backend/x86_64/read_flags_optimizer.h"
// region digitalis
#include "berberis/backend/x86_64/cross_block_guest_context_optimizer.h"
#include "berberis/backend/x86_64/guest_flags_optimizer.h"
#include "berberis/backend/x86_64/place_blocks_before_branch_targets.h"
#include "berberis/backend/x86_64/remove_nop_reg_moves.h"
#include "berberis/backend/x86_64/simplify_scalar_simd_moves.h"
#include "berberis/backend/x86_64/use_lea_for_copied_adds.h"
#include "berberis/backend/x86_64/use_vex_three_operand_forms.h"
// endregion
#include "berberis/backend/x86_64/rename_copy_uses.h"
#include "berberis/backend/x86_64/rename_vregs.h"
#include "berberis/base/checks.h"
#include "berberis/base/config_globals.h"
#include "berberis/base/tracing.h"
// region digitalis
#include "berberis/runtime_primitives/platform.h"
// endregion

namespace berberis::x86_64 {

void GenCode(MachineIR* machine_ir, MachineCode* machine_code, const GenCodeParams& params) {
  LowerSSAInstructions(machine_ir);
  // region digitalis
  // MachineIR validation costs a full IR walk per translation: only the tests
  // (see tests_main.cc) and debugging ask for it.
  if (IsConfigFlagSet(kEnableIrCheck)) {
    // endregion
    CHECK_EQ(CheckMachineIR(*machine_ir), kMachineIRCheckSuccess);
    // region digitalis
  }
  // endregion
  if (IsConfigFlagSet(kVerboseTranslation) || IsConfigFlagSet(kPrintIRs)) {
    TRACE("MachineIR before optimizations {\n");
    TRACE("%s", machine_ir->GetDebugString().c_str());
    TRACE("}\n\n");
  }

  if (!IsConfigFlagSet(kDisableHeavyOptimizations)) {
    // Must be called before any IR passes which introduce bb live_in's and live_out's
    MergeBasicBlocks(machine_ir);
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    ThreadGuestFlagBranches(machine_ir);
#endif
    // endregion
  }

  // Required unconditionally by RenameVRegs.
  RemoveCriticalEdges(machine_ir);

  if (!IsConfigFlagSet(kDisableHeavyOptimizations)) {
    MoveColdBlocksToEnd(machine_ir);
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    OptimizeGuestFlags(machine_ir);
#endif
    // endregion
    RemoveLoopGuestContextAccesses(machine_ir);
    // region digitalis
    OptimizeGuestContextAcrossBlocks(machine_ir);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    ForwardCopiesAcrossBlocks(machine_ir);
#endif
    // endregion digitalis
  }

  // Required unconditionally for the correct work of AllocRegs.
  RenameVRegs(machine_ir);

  if (!IsConfigFlagSet(kDisableHeavyOptimizations)) {
    // region digitalis
    // The passes before RenameVRegs also work within a block and see through
    // resume exits, so there is nothing left for these two.
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    ReorderBasicBlocksInReversePostOrder(machine_ir);
#else
    // endregion
    RemoveLocalGuestContextAccesses(machine_ir);
    RemoveRedundantPut(machine_ir);
    // region digitalis
#endif
    // endregion
    FoldInsns(machine_ir);
    // Call this after all phases that create copy instructions.
    // region digitalis
    // Skipped for the ARM64 guest. This frontend's IR mixes forms: some
    // emissions go through the builder, which inserts copies of its own, while
    // most write their register in place and the frontend copies the guest
    // value itself before mutating it. Renaming over that IR breaks two
    // independent invariants of the pass, each an abort rather than bad code:
    //
    //   rename_copy_uses.cc: CHECK failed:
    //       rename_copy_uses_map->Get(mapped).IsInvalidReg()
    //   lifetime.h: CHECK failed: <reg> != <reg>
    //
    // Upstream's frontend emits one uniform SSA form and hits neither. The
    // cost here is an optimization, not correctness: the copies the pass would
    // have renamed away simply stay, so the code is bigger and a little
    // slower. Making the frontend emit one form is the real fix and is a
    // codegen change for the benchmark gate to drive.
#if !defined(BERBERIS_GUEST_FRONTEND_EMITS_NON_SSA)
    // endregion
    RenameCopyUses(machine_ir);
    // region digitalis
#endif
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    SimplifyScalarSimdMoves(machine_ir);
#endif
    // endregion
    RemoveDeadCode(machine_ir);
    OptimizeReadFlags(machine_ir);
    // region digitalis
    if (host_platform::kHasAVX) {
      UseVexThreeOperandForms(machine_ir);
    }
    UseLeaForCopiedAdds(machine_ir);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    ForwardReadOnlySimdCopies(machine_ir);
    ForwardLocalCopies(machine_ir);
#endif
    // endregion
  }

  AllocRegs(machine_ir);

  if (!IsConfigFlagSet(kDisableHeavyOptimizations)) {
    RemoveNopCopyAndMovq(machine_ir);
        // region digitalis
    RemoveNopRegMoves(machine_ir);
    // endregion
    x86_64::RemoveForwarderBlocks(machine_ir);
    // region digitalis
    PlaceBlocksBeforeBranchTargets(machine_ir);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    // Context optimization reorders blocks into reverse postorder. Restore
    // fall-through across loads/stores after the last layout change, keeping
    // every explicit recovery edge and the faulting guest PC intact.
    MoveColdBlocksToEnd(machine_ir);
#endif
    // endregion
  }

  // region digitalis
  if (IsConfigFlagSet(kEnableIrCheck)) {
    // endregion
    CHECK_EQ(CheckMachineIR(*machine_ir), kMachineIRCheckSuccess);
    // region digitalis
  }
  // endregion

  if (IsConfigFlagSet(kVerboseTranslation) || IsConfigFlagSet(kPrintIRs)) {
    TRACE("MachineIR before emit {\n");
    TRACE("%s", machine_ir->GetDebugString().c_str());
    TRACE("}\n\n");
  }

  if (IsConfigFlagSet(kPrintIRsAsDot)) {
    TRACE("MachineIR before emit as Dot {\n");
    TRACE("%s", machine_ir->GetDebugStringAsDot().c_str());
    TRACE("}\n\n");
  }

  if (!params.skip_emit) {
    CodeEmitter emitter(
        machine_code, machine_ir->FrameSize(), machine_ir->NumBasicBlocks(), machine_ir->arena());
    bool region_contains_calls = machine_ir->Emit(&emitter);
    if (region_contains_calls) {
      machine_ir->set_contains_calls();
    }
    emitter.Finalize();
  }
}

}  // namespace berberis::x86_64
