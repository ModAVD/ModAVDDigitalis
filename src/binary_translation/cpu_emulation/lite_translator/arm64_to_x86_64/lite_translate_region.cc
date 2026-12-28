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
#include "berberis/lite_translator/lite_translate_region.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstring>
#include <optional>
#include <tuple>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/checks.h"
#include "berberis/base/config_globals.h"
#include "berberis/base/tracing.h"
#include "berberis/code_gen_lib/code_gen_lib.h"
#include "berberis/decoder/arm64/decoder.h"
#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/guest_state/guest_addr.h"

#include "arm64_to_x86_64/lite_translator.h"

namespace berberis {

namespace {

void Finalize(LiteTranslator* translator, GuestAddr pc) {
  // A terminal transfer already emitted its exit.
  if (!translator->is_region_end_reached()) {
    translator->SpillNzcv();
    translator->ExitRegion(pc);
  }
  translator->EmitRecoveryExits();
  translator->as()->Finalize();
}

void GenIncrementProfileCounter(x86_64::Assembler* as, const LiteTranslateParams& params) {
  CHECK(params.counter_location);
  *params.counter_location = 0;

  as->Movq(as->rcx, std::bit_cast<int64_t>(params.counter_location));
  static_assert(sizeof(*params.counter_location) == 4);
  as->Addl({.base = as->rcx}, 1);
  as->Cmpl({.base = as->rcx}, params.counter_threshold);
  as->Jcc(x86_64::Assembler::Condition::kGreater, params.counter_threshold_callback);
}

struct PassResult {
  bool success;
  GuestAddr stop_pc;
  bool saw_self_back_edge;
  LiteTranslator::LoopEntryState loop_entry;
};

// Folds a run of instructions that only compute constants into one move per
// register: MOVZ, MOVN, MOVK, ADR, ADRP, and ADD or SUB of an immediate to a
// constant. Nothing sees the values in between, since none of these can fault
// and a region handles signals at its exits. Returns the size of the run, or 0
// if folding does not save a move.
uint8_t TryFoldConstants(LiteTranslator* translator, GuestAddr end_pc) {
  constexpr unsigned kMaxInsns = 12, kMaxRegs = 4;
  struct {
    uint8_t reg;
    uint64_t value;
  } constants[kMaxRegs];
  unsigned num_insns = 0, num_regs = 0;
  auto find = [&](uint8_t reg) {
    return std::find_if(
        constants, constants + num_regs, [reg](const auto& c) { return c.reg == reg; });
  };
  auto get = [&](uint8_t reg) -> std::optional<uint64_t> {
    auto* found = find(reg);
    return found != constants + num_regs ? found->value : translator->GetKnownConstant(reg);
  };

  for (GuestAddr pc = translator->GetInsnAddr(); num_insns < kMaxInsns && pc < end_pc;
       num_insns++, pc += 4) {
    const uint32_t insn = *static_cast<const uint32_t*>(translator->GetInsnPtr(pc));
    const bool is_64bit = insn >> 31;
    const uint8_t rd = insn & 31, rn = insn >> 5 & 31;
    uint64_t value;
    if ((insn & 0x1F80'0000) == 0x1280'0000) {  // MOVN, MOVZ, MOVK
      const unsigned opc = insn >> 29 & 3, shift = (insn >> 21 & 3) * 16;
      if (opc == 1 || (!is_64bit && shift > 16)) break;
      const uint64_t imm = uint64_t{insn >> 5 & 0xFFFF} << shift;
      value = opc == 0 ? ~imm : imm;
      if (opc == 3 && rd != 31) {
        const auto old_value = get(rd);
        if (!old_value) break;
        value |= *old_value & ~(uint64_t{0xFFFF} << shift);
      }
      if (!is_64bit) value = static_cast<uint32_t>(value);
    } else if ((insn & 0x1F00'0000) == 0x1000'0000) {  // ADR, ADRP
      const int64_t imm =
          int64_t{static_cast<int32_t>(insn << 8) >> 13} * 4 + (insn >> 29 & 3);
      const bool is_adrp = insn >> 31;
      value = is_adrp ? (pc & ~GuestAddr{0xFFF}) + imm * 0x1000 : pc + imm;
      // Constant pools often rematerialize the same page base between
      // independent loads (for example, the guest libm polynomial kernels).
      // An identical non-faulting ADR/ADRP write needs no x86 MOV. Reuse the
      // existing mapped-register constant proof: it is unavailable for
      // unmapped registers and for a preloaded in-region loop head.
      // Consume the original guest PC normally; all accesses and their
      // precise fault-recovery points remain intact.
      if (num_insns == 0 && rd != 31 && translator->GetKnownConstant(rd) == value) {
        return sizeof(uint32_t);
      }
    } else if ((insn & 0x3F80'0000) == 0x1100'0000 && rd != 31 && rn != 31) {  // ADD, SUB
      const auto src = get(rn);
      if (!src) break;
      const uint64_t imm = uint64_t{insn >> 10 & 0xFFF} << (insn >> 22 & 1) * 12;
      value = insn >> 30 & 1 ? *src - imm : *src + imm;
      if (!is_64bit) value = static_cast<uint32_t>(value);
    } else {
      break;
    }
    if (rd == 31) continue;  // XZR
    auto* constant = find(rd);
    if (constant == constants + num_regs) {
      if (num_regs == kMaxRegs) break;
      num_regs++;
    }
    *constant = {rd, value};
  }

  if (num_insns <= num_regs) return 0;
  for (unsigned i = 0; i < num_regs; i++) {
    translator->SetConstant(constants[i].reg, constants[i].value);
  }
  return num_insns * 4;
}

// One translation of the region into machine_code. With loop_entry, the
// region starts with its preload and loop head (LiteTranslator::EmitLoopHead).
PassResult TranslatePass(GuestAddr start_pc,
                         MachineCode* machine_code,
                         const LiteTranslateParams& params,
                         const LiteTranslator::LoopEntryState* loop_entry) {
  LiteTranslator translator(machine_code, start_pc, params);
  SemanticsPlayer sem_player(&translator);
  Decoder decoder(&sem_player);

  if (params.enable_self_profiling) {
    GenIncrementProfileCounter(translator.as(), params);
  }
  if (loop_entry != nullptr) {
    translator.EmitLoopHead(*loop_entry);
  }

  while (translator.GetInsnAddr() < params.end_pc && !translator.is_region_end_reached()) {
    // No early termination on register pressure: the allocator reserves a
    // fixed block of temp registers (Allocator::kReservedTempRegs) that
    // permanent mappings can never consume, so once the mapping pool is full,
    // guest-register accesses spill through ThreadState memory (GetReg/SetReg)
    // and translation continues to the region's natural end. Ending the region
    // here instead would split hot straight-line code (function prologues are
    // the worst case) into fragments too small for the heavy tier to gear up.
    translator.PrepareNzcv();
    // Every foldable prefix starts in the data-processing-immediate
    // encoding group (bits 28:25 = 100x). Other groups go to the decoder
    // without setting up a speculative multi-instruction scan.
    const auto* code = static_cast<const uint16_t*>(translator.GetInsnPtr(translator.GetInsnAddr()));
    uint32_t word;
    std::memcpy(&word, code, sizeof(word));
    uint8_t insn_size = 0;
    if ((word & 0x1c00'0000u) == 0x1000'0000u) {
      insn_size = TryFoldConstants(&translator, params.end_pc);
    }
    if (insn_size == 0) {
      insn_size = decoder.Decode(code);
    }
    if (!translator.success()) {
      if (RuntimeDiagnosticsEnabled()) {
        // JIT break profiling
        static std::atomic<uint64_t> breaks{0};
        const uint64_t break_count = breaks.fetch_add(1, std::memory_order_relaxed) + 1;
        if (break_count <= 20 || break_count % 50000 == 0) {
          GuestAddr fail_pc = translator.GetInsnAddr();
          uint32_t insn = *static_cast<const uint32_t*>(translator.GetInsnPtr(fail_pc));
          TRACE_AND_ALOGD("berberis: JIT break #%lu pc=0x%lx insn=0x%08x",
                          (unsigned long)break_count,
                          (unsigned long)fail_pc,
                          insn);
        }
      }
      return {false, translator.GetInsnAddr(), false, {}};
    }
    translator.FreeTempRegs();
    translator.IncrementInsnAddr(insn_size);
  }

  // A back-edge to the start always ends the region, so this is the state
  // every back-edge leaves.
  auto loop_state = translator.CaptureLoopEntryState();
  Finalize(&translator, translator.GetInsnAddr());

  return {translator.success(), translator.GetInsnAddr(), translator.saw_self_back_edge(),
          loop_state};
}

}  // namespace

// Returns the success status and
// - in case of success, the pc of the next instruction past the translated region
// - in case of failure, the pc of the failed instruction
// Specifically, returns input pc if we cannot translate even the first instruction.
std::tuple<bool, GuestAddr> TryLiteTranslateRegion(GuestAddr start_pc,
                                                   MachineCode* machine_code,
                                                   LiteTranslateParams params) {
  CHECK_LT(start_pc, params.end_pc);
  if (params.allow_in_region_loops && !params.enable_self_profiling) {
    // Pass 1 learns whether the region branches back to its start and the
    // register state at that back-edge. Without such a branch its code is
    // final: looping changes nothing else.
    auto probe = TranslatePass(start_pc, machine_code, params, nullptr);
    if (!probe.success || !probe.saw_self_back_edge) {
      return {probe.success, probe.stop_pc};
    }
    // Pass 2 preloads that state. The region may then not translate as before
    // (all mappings live from the start leave fewer temps to early
    // instructions), in which case it settles for the code without the loop.
    machine_code->Reset();
    auto looped = TranslatePass(start_pc, machine_code, params, &probe.loop_entry);
    if (looped.success && looped.stop_pc == probe.stop_pc) {
      return {true, looped.stop_pc};
    }
    machine_code->Reset();
  }
  params.allow_in_region_loops = false;
  auto result = TranslatePass(start_pc, machine_code, params, nullptr);
  return {result.success, result.stop_pc};
}

}  // namespace berberis
