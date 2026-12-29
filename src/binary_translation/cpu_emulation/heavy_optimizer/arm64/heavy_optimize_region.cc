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

#include "berberis/heavy_optimizer/arm64/heavy_optimize_region.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <tuple>
#include <utility>

#include "berberis/assembler/machine_code.h"
#include "berberis/backend/x86_64/code_gen.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/base/config_globals.h"
#include "berberis/base/tracing.h"
#include "berberis/decoder/arm64/decoder.h"
#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_primitives/indirect_call_profile.h"

#include "address_bounds.h"
#include "frontend.h"

namespace berberis {

namespace {

bool IsFmaSingle(uint32_t insn) {
  return (insn & 0xffc0'0000) == 0x1f00'0000 ||  // FMADD/FMSUB/FNMADD/FNMSUB Sd
         (insn & 0xbf60'fc00) == 0x0e20'cc00 ||  // FMLA/FMLS .2S/.4S
         (insn & 0xafc0'b400) == 0x0f80'1000;    // FMLA/FMLS by element, vector and scalar
}

// Guest code further away than this is not worth it: a region is invalidated as
// a whole. A separately bounded leaf may extend its invalidation span.
constexpr GuestAddr kMaxSizeWithSkippedInsns = 800;

// Non-faulting integer operations only. No flags, SP, PC-relative values,
// calls or writes to LR. A call has unknown result bounds for every SetReg
// (AddressBounds::GetResult), so no tag assumption survives a clobber.
bool IsLeafOp(uint32_t op) {
  if ((op & 31) >= 30) {
    return false;
  }
  // MOVN/MOVZ/MOVK. No reserved opc, no 32-bit shift of 32 or 48.
  if ((op & 0x1f80'0000) == 0x1280'0000) {
    return ((op >> 29) & 3) != 1 && ((op >> 31) || !(op & (1u << 22)));
  }
  // MADD/MSUB, including MUL/MNEG with Ra == 31. No long or high products.
  if ((op & 0x7fe0'0000) == 0x1b00'0000) {
    return true;
  }
  // ADD/SUB immediate without a flag write or an SP operand.
  if ((op & 0x3f80'0000) == 0x1100'0000) {
    return ((op >> 5) & 31) != 31;
  }
  if (!(op >> 31) && (op & (1u << 15))) {
    return false;
  }
  if ((op & 0xbf20'0000) == 0x0b00'0000) {  // ADD/SUB shifted register
    return ((op >> 22) & 3) != 3;
  }
  if ((op & 0x1f00'0000) == 0x0a00'0000) {  // logical shifted register
    return ((op >> 29) & 3) != 3;
  }
  // UBFM, including immediate LSL and LSR. N == sf, valid imms and immr.
  return (op & 0xffc0'0000) == 0xd340'0000 || (op & 0xffe0'8000) == 0x5300'0000;
}

struct LoopLeaf {
  GuestAddr begin;
  GuestAddr ret;
  GuestAddr loop_end;
  uint8_t target_reg;  // 31 for BL, never inline BLR XZR.
  bool guard_at_entry;
};

// Only fold a forward call with a short arithmetic continuation that branches
// back over this call. The backedge retains the normal pending-signal poll.
std::optional<LoopLeaf> FindLoopLeaf(const HeavyOptimizerFrontend& frontend,
                                     const HeavyOptimizeParams& params,
                                     GuestAddr start,
                                     uint32_t bl,
                                     size_t budget) {
  const GuestAddr call = frontend.GetInsnAddr();
  GuestAddr begin;
  uint8_t target_reg = 31;
  if ((bl >> 25) == 0x4a) {
    begin = call + ((bl & 0x01ff'ffff) << 2);
  } else if ((bl & 0xffff'fc1f) == 0xd63f'0000 && params.indirect_call_profile) {
    auto [first, second] = params.indirect_call_profile->PredictionsAt(call);
    target_reg = (bl >> 5) & 31;
    if (!first || second || target_reg == 31) {
      return std::nullopt;
    }
    begin = first;
  } else {
    return std::nullopt;
  }
  if (!params.code || !params.snapshot_size || IsConfigFlagSet(kDisableLinkJumpsWithinRegion) ||
      IsConfigFlagSet(kDisableLinkJumpsBetweenRegions)) {
    return std::nullopt;
  }
  // Predictions are only hints. Read the bounded instruction snapshot and
  // cover the entire inlined range on invalidation, exactly as for BL.
  const GuestAddr limit = start + params.snapshot_size;
  if (begin <= call || begin >= limit) {
    return std::nullopt;
  }
  auto read = [&](GuestAddr addr) {
    return *static_cast<const uint32_t*>(frontend.GetInsnPtr(addr));
  };
  // For a BLR at the region entry there can be only one backedge.
  // All accepted arithmetic has a single destination in bits [4:0].
  // A branch to the entry that keeps both Rn and LR can reuse the guard.
  bool invariant = call == start && target_reg < 30;
  for (GuestAddr pc = call + 4; pc <= call + 40 && pc < begin && pc < params.end_pc; pc += 4) {
    uint32_t op = read(pc);
    if ((op & 0xff80'0010) == 0x5480'0000 && (op & 15) < 14) {  // backward B.cond
      GuestAddr distance = (0x80000 - ((op >> 5) & 0x7ffff)) * 4;
      if (distance > pc - start || pc - distance > call) {
        break;
      }
      for (GuestAddr ret = begin; ret <= begin + 32 && ret + 4 <= limit; ret += 4) {
        uint32_t insn = read(ret);
        if (insn == 0xd65f03c0 && ret != begin &&
            (pc - call + ret - begin) / 4 + 2 <= budget &&
            params.has_run(begin) && params.has_run(call + 4)) {
          return LoopLeaf{begin, ret, pc + 4, target_reg, invariant};
        }
        invariant &= (insn & 31) != target_reg;
        if (!IsLeafOp(insn)) {
          break;
        }
      }
      break;
    }
    invariant &= (op & 31) != target_reg && (op & 31) != 30;
    // Straight-line arithmetic only up to the conditional branch.
    if (!IsLeafOp(op) && (op & 0x1f80'0000) != 0x1100'0000 &&  // ADD/SUB immediate
        (op & 0x1f20'0000) != 0x0b00'0000 &&                  // CMP etc.
        (op & 0x1f80'0000) != 0x1280'0000) {                  // move wide
      break;
    }
  }
  return std::nullopt;
}

// Returns nothing if the region has to be translated again: because its back
// edges ask for it, see AddressBounds, or without skipping instructions.
std::optional<std::tuple<GuestAddr, bool, size_t>> OptimizeRegion(
    GuestAddr pc,
    MachineCode* machine_code,
    const HeavyOptimizeParams& params,
    bool* out_has_in_region_backedge,
    AddressBounds::LoopHeads* loop_heads,
    bool* may_skip_insns) {
  Arena arena;
  x86_64::MachineIR machine_ir(&arena);
  HeavyOptimizerFrontend frontend(&machine_ir, pc, params, loop_heads);
  SemanticsPlayer sem_player(&frontend);
  Decoder decoder(&sem_player);
  size_t number_of_instructions = 0;
  bool has_fma_single = false;
  GuestAddr covered_end = pc;
  GuestAddr decode_end = params.end_pc;

  const GuestAddr max_target = std::min(params.end_pc, pc + kMaxSizeWithSkippedInsns);
  while (number_of_instructions != params.max_number_of_instructions &&
         frontend.GetInsnAddr() < decode_end &&
         (!frontend.IsRegionEndReached() ||
          (*may_skip_insns && frontend.SkipToForwardTarget(max_target, params.has_run)))) {
    frontend.StartInsn();
    const void* insn = frontend.GetInsnPtr(frontend.GetInsnAddr());
    if (*may_skip_insns && covered_end == pc) {
      auto leaf = FindLoopLeaf(frontend, params, pc, *static_cast<const uint32_t*>(insn),
                               params.max_number_of_instructions - number_of_instructions);
      if (leaf) {
        // The non-faulting leaf executes at the call position. Keep the
        // architectural link even when the return is implicit.
        if (leaf->target_reg == 31) {
          frontend.SetReg(30, frontend.GetImm(frontend.GetInsnAddr() + 4));
        } else {
          frontend.GuardLoopCall(leaf->target_reg, leaf->begin, leaf->guard_at_entry);
        }
        for (GuestAddr addr = leaf->begin; addr < leaf->ret; addr += 4) {
          auto length = decoder.Decode(static_cast<const uint16_t*>(frontend.GetInsnPtr(addr)));
          if (length != 4 || !frontend.success() || frontend.IsRegionEndReached()) {
            // Discard all partial IR and translate normally.
            *may_skip_insns = false;
            *loop_heads = {};
            return std::nullopt;
          }
        }
        covered_end = leaf->ret + 4;
        decode_end = leaf->loop_end;
        frontend.IncrementInsnAddr(4);
        number_of_instructions += 2 + (leaf->ret - leaf->begin) / 4;
        continue;
      }
    }
    auto size = decoder.Decode(static_cast<const uint16_t*>(insn));
    if (!frontend.success()) {
      // Do not increment the insn counter if we could not generate the instruction.
      break;
    }
    has_fma_single |= IsFmaSingle(*static_cast<const uint32_t*>(insn));
    frontend.IncrementInsnAddr(size);
    number_of_instructions++;
  }

  size_t min_number_of_instructions = params.min_number_of_instructions;
  if (has_fma_single) {
    min_number_of_instructions = std::max(min_number_of_instructions,
                                          params.min_number_of_instructions_with_fma_single);
  }
  const bool is_too_short = (frontend.success() || has_fma_single) &&
                            number_of_instructions < min_number_of_instructions;
  if ((!frontend.success() || is_too_short) &&
      (frontend.has_skipped_insns() || covered_end != pc)) {
    // The first part of the region may be fine.
    *may_skip_insns = false;
    *loop_heads = {};
    return std::nullopt;
  }
  if (!frontend.address_bounds_hold()) {
    return std::nullopt;
  }

  auto stop_pc = frontend.GetInsnAddr();
  if (is_too_short) {
    if (out_has_in_region_backedge) {
      *out_has_in_region_backedge = false;
    }
    return std::tuple{stop_pc, false, number_of_instructions};
  }
  frontend.Finalize(stop_pc);

  if (out_has_in_region_backedge) {
    *out_has_in_region_backedge = frontend.has_in_region_backedge();
  }
  if (params.skip_bailed_without_backedge && !frontend.success() &&
      !frontend.has_in_region_backedge()) {
    return std::tuple{stop_pc, false, number_of_instructions};
  }

  if (IsConfigFlagSet(kVerboseTranslation) || IsConfigFlagSet(kPrintTranslatedAddrs)) {
    // Trace only after all the potential failure points.
    TRACE("Heavy optimizing 0x%lx (%lu bytes)", pc, stop_pc - pc);
  }

  x86_64::GenCode(&machine_ir, machine_code);

  // Finalize uses the real fallthrough PC. Invalidation also covers every
  // byte used from the callee, including its terminating RET.
  return std::tuple{std::max(stop_pc, covered_end), frontend.success(), number_of_instructions};
}

}  // namespace

// Optimizing (second-gear) translation of the ARM64 region at `pc`. Drives the
// ARM64 decoder through the SemanticsPlayer into the HeavyOptimizerFrontend,
// then lowers the resulting x86_64 MachineIR with x86_64::GenCode. Mirrors
// heavy_optimizer/riscv64/heavy_optimize_region.cc.
//
// Any instruction the frontend does not lower makes it bail (success_ = false),
// so the loop stops and the caller falls back to the lite translator /
// interpreter for that region.
std::tuple<GuestAddr, bool, size_t> HeavyOptimizeRegion(GuestAddr pc,
                                                        MachineCode* machine_code,
                                                        const HeavyOptimizeParams& params,
                                                        bool* out_has_in_region_backedge) {
  constexpr int kMaxTranslations = 5;
  bool may_skip_insns = params.has_run != nullptr;
  do {
    AddressBounds::LoopHeads loop_heads;
    while (loop_heads.num_translations < kMaxTranslations) {
      auto result = OptimizeRegion(
          pc, machine_code, params, out_has_in_region_backedge, &loop_heads, &may_skip_insns);
      if (result) {
        return *result;
      }
    }
  } while (std::exchange(may_skip_insns, false));
  return *OptimizeRegion(pc,
                         machine_code,
                         params,
                         out_has_in_region_backedge,
                         /*loop_heads=*/nullptr,
                         &may_skip_insns);
}

}  // namespace berberis
