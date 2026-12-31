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

#ifndef BERBERIS_HEAVY_OPTIMIZER_ARM64_HEAVY_OPTIMIZE_REGION_H_
#define BERBERIS_HEAVY_OPTIMIZER_ARM64_HEAVY_OPTIMIZE_REGION_H_

#include <cstddef>
#include <tuple>

#include "berberis/assembler/machine_code.h"
#include "berberis/guest_state/guest_addr.h"

namespace berberis {

struct IndirectCallProfile;

struct HeavyOptimizeParams {
  // Regions longer than ~200 insns are rare and the LivenessAnalyzer's memory
  // use grows with region length, so cap region size like the riscv64 tier.
  size_t max_number_of_instructions = 200;
  GuestAddr end_pc = GetGuestAddrRangeEnd();
  // The instructions from pc to end_pc, if not to be read from guest memory.
  const void* code = nullptr;
  // As in LiteTranslateParams.
  bool assume_untagged_addresses = false;
  // If set, the region checks that the registers its addresses come from have no
  // tag, once at its entry or where they are first used, instead of clearing the
  // top byte of every address. Returns the registers (bit n: Xn, bit 31: SP) that
  // failed the check at pc before: it is not worth it for them.
  uint32_t (*get_failed_tag_checks)(GuestAddr pc) = nullptr;
  // Regions that translate in full but have fewer instructions fail, as if the
  // frontend had not handled them. Decided before any code is generated.
  size_t min_number_of_instructions = 0;
  // The same for regions with a single-precision fused multiply-add. The lite
  // tier computes those as Arm does; FMA3 differs for NaNs, FZ, DN and in FPSR.
  size_t min_number_of_instructions_with_fma_single = 0;
  // The caller only uses a bailed region if it captured a loop: do not generate
  // code for one that did not.
  bool skip_bailed_without_backedge = false;
  const IndirectCallProfile* indirect_call_profile = nullptr;
  // If set, a region does not end at an unconditional branch: it goes on at the
  // next instruction that it jumps to and that has run before, says this
  // function, and leaves out the ones in between.
  bool (*has_run)(GuestAddr pc) = nullptr;
  // Optional immutable executable snapshot including nearby leaf functions.
  // On inlining, the returned end covers the leaf for cache invalidation.
  size_t snapshot_size = 0;
};

// A failed check leaves the region before the instruction at pc, for the
// interpreter, with this bit set in pc. No instruction has such an address.
inline constexpr GuestAddr kTagCheckFailed = 1;

// The same for an FNMSUB or FMLS .4S that needs RunFmaFlushInsn.
inline constexpr GuestAddr kNeedsFmaFlush = 2;

// Values below 2^48 pass the check, as all addresses of a process do.
inline constexpr int8_t kTagCheckShift = 48;

// Optimizing (second-gear) translation of the ARM64 region at `pc` into
// `machine_code`. Returns {stop_pc, success, number_of_instructions}:
//   success == false && stop_pc == pc  -> could not translate the first
//   instruction; the caller must fall back to the lite tier / interpreter.
//
// The frontend (heavy_optimizer/arm64/frontend.{h,cc}) drives the ARM64 decoder
// through the SemanticsPlayer into x86_64 MachineIR. Instructions it does not yet
// translate make it bail, so a geared-up region falls back to the lite tier.
// `out_has_in_region_backedge`, if non-null, is set to whether the region
// captured an in-region loop back-edge (a hot loop translated without
// per-iteration region-exit dispatch). The runtime uses it to decide whether a
// small or partially-translated (bailed) region is still worth installing heavy.
std::tuple<GuestAddr, bool, size_t> HeavyOptimizeRegion(
    GuestAddr pc,
    MachineCode* machine_code,
    const HeavyOptimizeParams& params = HeavyOptimizeParams(),
    bool* out_has_in_region_backedge = nullptr);

}  // namespace berberis

#endif  // BERBERIS_HEAVY_OPTIMIZER_ARM64_HEAVY_OPTIMIZE_REGION_H_
