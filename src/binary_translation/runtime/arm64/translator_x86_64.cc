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

#include "translator.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <tuple>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/checks.h"
#include "berberis/base/config.h"
#include "berberis/base/config_globals.h"
#include "berberis/base/macros.h"
#include "berberis/base/scoped_errno.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state_opaque.h"
#include "berberis/heavy_optimizer/arm64/heavy_optimize_region.h"
#include "berberis/interpreter/arm64/interpreter.h"
#include "berberis/lite_translator/lite_translate_region.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/optimizer_thread.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

namespace {

// Syntax sugar.
GuestCodeEntry::Kind kSpecialHandler = GuestCodeEntry::Kind::kSpecialHandler;
GuestCodeEntry::Kind kInterpreted = GuestCodeEntry::Kind::kInterpreted;
GuestCodeEntry::Kind kLiteTranslated = GuestCodeEntry::Kind::kLiteTranslated;
GuestCodeEntry::Kind kHeavyOptimized = GuestCodeEntry::Kind::kHeavyOptimized;

// Translation strategy. The default is the two-gear tier: lite-translate every
// region first, then re-translate hot regions (those crossing the hotness
// counter) with the heavy optimizer (integer, branch, load/store, scalar FP,
// NEON integer). Instructions the heavy frontend does not yet handle make it
// bail, and a bailed region re-lite-translates rather than dropping to the
// interpreter. The single-gear lite tier and interpret-only remain available,
// opt-in via `berberis.mode=<name>` / BERBERIS_MODE (e.g. for bisection).
enum class TranslationMode {
  kInterpretOnly,
  kLiteTranslateOrFallbackToInterpret,
  kTwoGear,
  kNumModes,
};

TranslationMode g_translation_mode = TranslationMode::kTwoGear;

void UpdateTranslationMode() {
  // Indices must match the TranslationMode enum order.
  constexpr const char* kTranslationModeNames[] = {
      "interpret-only",
      "lite-translate-or-interpret",
      "two-gear",
  };
  static_assert(static_cast<int>(TranslationMode::kNumModes) ==
                sizeof(kTranslationModeNames) / sizeof(char*));

  const char* config_mode = GetTranslationModeConfig();
  if (!config_mode) {
    return;
  }
  for (int i = 0; i < static_cast<int>(TranslationMode::kNumModes); i++) {
    if (0 == strcmp(config_mode, kTranslationModeNames[i])) {
      g_translation_mode = TranslationMode(i);
      TRACE("translation mode is manually set to '%s'", config_mode);
      return;
    }
  }
  LOG_ALWAYS_FATAL("Unrecognized translation mode '%s'", config_mode);
}

enum class TranslationGear {
  kFirst,
  kSecond,
};

size_t GetExecutableRegionSize(GuestAddr pc) {
  // With kGuestPageSize>=4k we scan at least 1k instructions, which should be enough for a single
  // region.
  auto [is_exec, exec_size] =
      GuestMapShadow::GetInstance()->GetExecutableRegionSize(pc, config::kGuestPageSize);
  // Must be called on pc which is already proven to be executable.
  CHECK(is_exec);
  return exec_size;
}

// The registers that failed a tag check at an instruction, see
// HeavyOptimizeParams::get_failed_tag_checks. Instructions that share a slot by
// chance only miss an optimization.
std::array<std::atomic<uint32_t>, 1 << 14> g_failed_tag_checks;

std::atomic<uint32_t>* GetFailedTagChecksSlot(GuestAddr pc) {
  return &g_failed_tag_checks[(pc >> 2) % g_failed_tag_checks.size()];
}

uint32_t GetFailedTagChecks(GuestAddr pc) {
  return GetFailedTagChecksSlot(pc)->load(std::memory_order_relaxed);
}

bool HasRun(GuestAddr pc) {
  return TranslationCache::GetInstance()->IsTranslated(pc);
}

// Has the regions with this check translated again, without it.
void HandleFailedTagCheck(const ThreadState& state) {
  auto is_tagged = [](uint64_t value) { return value >> kTagCheckShift != 0; };
  uint32_t regs = is_tagged(state.cpu.sp) ? uint32_t{1} << 31 : 0;
  for (size_t reg = 0; reg < std::size(state.cpu.x); reg++) {
    regs |= is_tagged(state.cpu.x[reg]) ? uint32_t{1} << reg : 0;
  }
  if (regs == 0) {
    regs = ~regs;  // A pre-index offset made the address negative.
  }
  const GuestAddr pc = state.cpu.insn_addr;
  GetFailedTagChecksSlot(pc)->fetch_or(regs, std::memory_order_relaxed);
  TranslationCache::GetInstance()->InvalidateGuestRange(pc, pc + 4);
}

}  // namespace

size_t GetGearUpMinInsns();

void InitTranslatorArch() {
  // Install Berberis's host SIGSEGV/SIGBUS handler. This used to live in
  // runtime/berberis.cc inside `#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)`,
  // but that file is compiled into the host-agnostic libberberis_runtime which
  // does not get the ARM64 cflag — the call was silently elided. Hooking it
  // here (the arm64-specific translator) ensures the host fault signals are
  // claimed for arm64 guest processes.
  ClaimHostFaultSignals();
  UpdateTranslationMode();
  UNUSED(GetGearUpMinInsns());  // See InitConfigGlobals.
}

// Exported for testing only. A test that expects a check to fail needs this: code of an earlier test
// at a multiple of 64 KiB from it may have left a record in the slot, and then there is no check.
void ClearFailedTagChecksForTesting() {
  for (auto& regs : g_failed_tag_checks) {
    regs.store(0, std::memory_order_relaxed);
  }
}

// Exported for testing only.
std::tuple<bool, HostCodePiece, size_t, GuestCodeEntry::Kind> TryLiteTranslateAndInstallRegion(
    GuestAddr pc,
    LiteTranslateParams params = LiteTranslateParams()) {
  MachineCode machine_code;

  if (!params.code) {
    params.end_pc = pc + GetExecutableRegionSize(pc);
  }
  // enable direct dispatch
  // JIT is stable (16 breaks total, all register pressure). Enable direct
  // dispatch so regions chain directly through the translation cache instead
  // of returning to the ExecuteGuest loop on every region boundary.
  params.allow_dispatch = true;
  // Diagnostic knob: BERBERIS_FLAGS=disable-reg-map (or
  // `setprop berberis.flags disable-reg-map`) turns off cross-instruction
  // guest->host register mapping so every guest register read/write goes
  // through ThreadState memory. Mirrors the riscv64 translator; used to bisect
  // register-mapping codegen bugs from the interpreter-equivalent path.
  if (IsConfigFlagSet(kDisableRegMap)) {
    params.enable_reg_mapping = false;
  }
  auto [success, stop_pc] = TryLiteTranslateRegion(pc, &machine_code, params);

  size_t size = stop_pc - pc;


  if (success) {
    // region digitalis
    // A null install means the code pool could not get an executable region
    // (memory pressure). Report failure so the caller installs an interpreted
    // entry -- never kill the app over a JIT allocation.
    HostCodePiece piece = InstallTranslated(&machine_code, pc, size, "lite");
    if (piece.code == kNullHostCodeAddr) {
      return {false, {}, 0, {}};
    }
    return {true, piece, size, kLiteTranslated};
    // endregion
  }

  if (size == 0) {
    // Cannot translate even single instruction - the attempt failed.
    return {false, {}, 0, {}};
  }

  // Partial success: re-translate up to the point of failure with end_pc clamped.
  MachineCode another_machine_code;
  params.end_pc = stop_pc;
  std::tie(success, stop_pc) = TryLiteTranslateRegion(pc, &another_machine_code, params);
  CHECK(success);
  CHECK_EQ(stop_pc, params.end_pc);

  // region digitalis
  HostCodePiece range_piece = InstallTranslated(&another_machine_code, pc, size, "lite_range");
  if (range_piece.code == kNullHostCodeAddr) {
    return {false, {}, 0, {}};
  }
  // endregion
  return {true, range_piece, size, kLiteTranslated};
}

// Diagnostic-only global counters. The sampling ordinal is process-wide; unrelated
// totals read for the same log line may be at slightly different points in time.
// None of these atomics participate in region installation or tiering.
struct TranslationStats {
  std::atomic<uint64_t> total_translations{0};
  std::atomic<uint64_t> jit_successes{0};
  std::atomic<uint64_t> jit_failures{0};
  std::atomic<uint64_t> total_jit_insns{0};
  std::atomic<uint64_t> interpret_invocations{0};
};
static TranslationStats g_translation_stats;

// Regions with fewer guest instructions stay in the lite tier. There is no
// such region by default: measured shape by shape (calls, getters, selects,
// compare chains, loops, FP helpers), regions of a few instructions gain from
// the heavy tier or run as fast, except for loops around one scalar FP
// accumulator. BERBERIS_GEARUP_MIN_INSNS overrides it for measurement sweeps.
constexpr size_t kDefaultGearUpMinInsns = 1;

// Except with a single-precision fused multiply-add, which only the lite tier
// computes exactly: do not take small helpers away from it. In a larger region
// the heavy tier's speed has always been preferred.
constexpr size_t kGearUpMinInsnsWithFmaSingle = 20;

size_t GetGearUpMinInsns() {
  static const size_t value = []() -> size_t {
    static ConfigStr config("BERBERIS_GEARUP_MIN_INSNS", "berberis.gearup_min_insns");
    const char* str = config.get();
    if (str) {
      char* end = nullptr;
      unsigned long parsed = strtoul(str, &end, 10);
      if (end != str && (*end == '\0' || *end == '\n')) {
        return static_cast<size_t>(parsed);
      }
    }
    return kDefaultGearUpMinInsns;
  }();
  return value;
}

// Optimizing (second-gear) translation install. The heavy optimizer translates
// the region; if it bails on an instruction it does not yet handle, or declines
// a region under the gear-up minimum, this returns {false, ...} and the caller
// re-lite-translates the whole region without self-profiling, so the region
// settles on the lite tier instead of re-attempting gear-up every threshold.
// The region is read from the code_size bytes at code, if given.
std::tuple<bool, HostCodePiece, size_t, GuestCodeEntry::Kind> HeavyOptimizeAndInstallRegionWithProfile(
    GuestAddr pc,
    const void* code,
    size_t code_size,
    const IndirectCallProfile* indirect_call_profile,
    GuestAddr return_hint = 0) {
  MachineCode machine_code;
  bool has_in_region_backedge = false;
  auto [stop_pc, success, number_of_instructions] =
      HeavyOptimizeRegion(pc,
                          &machine_code,
                          {.end_pc = pc + (code ? std::min(code_size, OptimizerThread::kMaxCodeSize)
                                                : GetExecutableRegionSize(pc)),
                           .code = code,
                           .get_failed_tag_checks = GetFailedTagChecks,
                           .min_number_of_instructions = GetGearUpMinInsns(),
                           .min_number_of_instructions_with_fma_single = kGearUpMinInsnsWithFmaSingle,
                           .skip_bailed_without_backedge = true,
                           .indirect_call_profile = indirect_call_profile,
                           .return_hint = return_hint,
                           .has_run = HasRun,
                           .snapshot_size = code ? code_size : 0},
                          &has_in_region_backedge);
  // When the heavy frontend bails partway through, the prefix it did translate is
  // still a valid region ending in an exit to the bailing PC. Install that prefix
  // ONLY when it captured an in-region loop back-edge — i.e. the hot loop is
  // fully inside the prefix and runs without the per-iteration region-exit
  // dispatch the lite tier pays. That is the case a real-app integrity/CRC loop
  // sitting in a function whose tail uses an unsupported instruction hits, and
  // it is the heavy tier's biggest win. Without a captured back-edge, a partial
  // prefix would just fragment a still-incomplete loop into extra region
  // boundaries (slower than the single lite region) — so discard and re-lite.
  if (!success && !has_in_region_backedge) {
    return {false, {}, 0, {}};
  }
  size_t size = stop_pc - pc;
  // region digitalis
  HostCodePiece heavy_piece = InstallTranslated(&machine_code, pc, size, "heavy");
  if (heavy_piece.code == kNullHostCodeAddr) {
    return {false, {}, 0, {}};
  }
  return {true, heavy_piece, size, kHeavyOptimized};
  // endregion
}

std::tuple<bool, HostCodePiece, size_t, GuestCodeEntry::Kind> HeavyOptimizeAndInstallRegion(
    GuestAddr pc, const void* code = nullptr, size_t code_size = 0) {
  return HeavyOptimizeAndInstallRegionWithProfile(pc, code, code_size, nullptr);
}

template <TranslationGear kGear>
void TranslateLockedRegion(GuestAddr pc,
                           GuestCodeEntry* entry,
                           const void* code = nullptr,
                           size_t code_size = 0);

template <TranslationGear kGear = TranslationGear::kFirst>
void TranslateRegion(GuestAddr pc) {
  TranslationCache* cache = TranslationCache::GetInstance();

  GuestCodeEntry* entry;
  if constexpr (kGear == TranslationGear::kFirst) {
    entry = cache->AddAndLockForTranslation(pc, 0);
  } else {
    CHECK(g_translation_mode == TranslationMode::kTwoGear);
    entry = cache->LockForGearUpTranslation(pc);
  }
  if (!entry) {
    return;
  }

  GuestMapShadow* guest_map_shadow = GuestMapShadow::GetInstance();
  auto [is_executable, first_insn_size] = IsPcExecutable(pc, guest_map_shadow);
  if (!is_executable) {
    cache->SetTranslatedAndUnlock(pc, entry, first_insn_size, kSpecialHandler, {kEntryNoExec, 0});
    return;
  }
  TranslateLockedRegion<kGear>(pc, entry);
}

template <TranslationGear kGear>
void TranslateLockedRegion(GuestAddr pc,
                           GuestCodeEntry* entry,
                           const void* code,
                           size_t code_size) {
  TranslationCache* cache = TranslationCache::GetInstance();
  constexpr size_t kInsnSize = 4;
  bool success = false;
  HostCodePiece host_code_piece{kEntryInterpret, 0};
  size_t size = kInsnSize;
  GuestCodeEntry::Kind kind = kInterpreted;

  if (g_translation_mode == TranslationMode::kInterpretOnly) {
    // berberis.mode=interpret-only: install the interpreter for every region,
    // bypassing the JIT. Diagnostic knob to bisect a JIT codegen bug (correct
    // under interpret-only) from an interpreter/syscall/proxy bug (still wrong).
    // success stays false -> counts as a jit_failure below, as before.
  } else if (g_translation_mode == TranslationMode::kTwoGear &&
             kGear == TranslationGear::kSecond) {
    // Hot region gearing up: try the optimizing tier; if the heavy frontend
    // bails on an instruction it does not yet handle, re-lite so the hot region
    // stays JIT-compiled; only then interpret.
    std::tie(success, host_code_piece, size, kind) =
        HeavyOptimizeAndInstallRegionWithProfile(
            pc, code, code_size, entry->indirect_call_profile, entry->return_hint);
    if (!success) {
      // The region is hot and settles on the lite tier for good (no
      // self-profiling), so let a loop back to its start run in-region.
      LiteTranslateParams params;
      params.allow_in_region_loops = true;
      params.indirect_call_profile = entry->indirect_call_profile;
      params.return_hint = entry->return_hint;
      if (code) {
        params.code = code;
        params.end_pc = pc + std::min(code_size, OptimizerThread::kMaxCodeSize);
      }
      std::tie(success, host_code_piece, size, kind) =
          TryLiteTranslateAndInstallRegion(pc, params);
    }
  } else {
    // First gear: lite-translate, falling back to the interpreter. In two-gear
    // mode enable self-profiling so the hotness counter can trigger the gear-up
    // (berberis_HandleLiteCounterThresholdReached); the default mode leaves it
    // off, preserving the historical single-gear behaviour exactly.
    LiteTranslateParams params;
    if (g_translation_mode == TranslationMode::kTwoGear) {
      params.enable_self_profiling = true;
      params.counter_location = &entry->invocation_counter;
      params.indirect_call_profile_out = &entry->indirect_call_profile;
      params.counter_threshold = config::kGearCheckPeriod;
    }
    std::tie(success, host_code_piece, size, kind) = TryLiteTranslateAndInstallRegion(pc, params);
  }

  if (!success) {
    host_code_piece = {kEntryInterpret, 0};
    size = kInsnSize;
    kind = kInterpreted;
  }
  cache->SetTranslatedAndUnlock(pc, entry, size, kind, host_code_piece);

  if (RuntimeDiagnosticsEnabled()) {
    if (success) {
      g_translation_stats.jit_successes.fetch_add(1, std::memory_order_relaxed);
      g_translation_stats.total_jit_insns.fetch_add(size / 4, std::memory_order_relaxed);
    } else {
      g_translation_stats.jit_failures.fetch_add(1, std::memory_order_relaxed);
    }
    const uint64_t n =
        g_translation_stats.total_translations.fetch_add(1, std::memory_order_relaxed) + 1;
    if (std::has_single_bit(n)) {
      const auto jit = g_translation_stats.jit_successes.load(std::memory_order_relaxed);
      const auto interp = g_translation_stats.jit_failures.load(std::memory_order_relaxed);
      const auto insns = g_translation_stats.total_jit_insns.load(std::memory_order_relaxed);
      TRACE_AND_ALOGD("berberis: trans#%lu pc=0x%lx size=%lu %s jit=%lu interp=%lu avg=%lu",
                      (unsigned long)n,
                      (unsigned long)pc,
                      (unsigned long)(success ? size / 4 : 0),
                      kind == kHeavyOptimized ? "HEAVY" : (success ? "JIT" : "INTERP"),
                      (unsigned long)jit,
                      (unsigned long)interp,
                      (unsigned long)(jit ? insns / jit : 0));
    }
  }
}

// Arm raises an alignment fault for a branch to an address that is not a
// multiple of 4. The dispatch between regions does not look at these bits (see
// TranslationCache::GetHostCodePtr) and goes to the instruction the address
// points into. Do the same wherever such an address may arrive here.
GuestAddr GetInsnPc(GuestAddr pc) {
  return pc & ~GuestAddr{3};
}

constexpr OptimizerThread::Callbacks kOptimizerCallbacks{
    .get_code_size = [](GuestAddr pc) -> size_t {
      auto [is_exec, size] = GuestMapShadow::GetInstance()->GetExecutableRegionSize(
          pc, OptimizerThread::kMaxSnapshotSize);
      return is_exec ? size : 0;
    },
    .optimize =
        [](const OptimizerThread::Region& region) {
          TranslateLockedRegion<TranslationGear::kSecond>(
              region.pc, region.entry, region.code, region.code_size);
        },
};

// The guest shares errno with native code, and translating may leave something there even if it
// succeeds. So the functions that generated code or ExecuteGuest call for that have to keep it.

// ATTENTION: This symbol gets called directly, without PLT. To keep text
// sharable we should prevent preemption of this symbol, so do not export it!
extern "C" __attribute__((used, __visibility__("hidden"))) void berberis_HandleNotTranslated(
    ThreadState* state) {
  ScopedErrno scoped_errno;
  TranslateRegion(GetInsnPc(state->cpu.insn_addr));
}

extern "C" __attribute__((used, __visibility__("hidden"))) void berberis_HandleInterpret(
    ThreadState* state) {
  // Only the first 25 interpreter entries are sampled (including failed-tag
  // entries). The counter saturates: after warmup, even opt-in runs only load it.
  uint64_t sample = 0;
  if (RuntimeDiagnosticsEnabled()) {
    auto& count = g_translation_stats.interpret_invocations;
    auto n = count.load(std::memory_order_relaxed);
    while (n < 25) {
      if (count.compare_exchange_weak(n, n + 1, std::memory_order_relaxed)) {
        sample = n + 1;
        break;
      }
    }
  }
  const bool is_failed_tag_check = state->cpu.insn_addr & kTagCheckFailed;
  state->cpu.insn_addr = GetInsnPc(state->cpu.insn_addr);
  if (is_failed_tag_check) {
    ScopedErrno scoped_errno;
    HandleFailedTagCheck(*state);
    return;
  }
  uint64_t pre_x0 = 0;
  if (sample) {
    pre_x0 = state->cpu.x[0];
    TRACE_AND_ALOGD("berberis: interp #%lu pc=0x%lx x8=%lu x0=0x%lx x1=0x%lx x2=0x%lx",
                    (unsigned long)sample,
                    (unsigned long)state->cpu.insn_addr,
                    (unsigned long)state->cpu.x[8],
                    (unsigned long)state->cpu.x[0],
                    (unsigned long)state->cpu.x[1],
                    (unsigned long)state->cpu.x[2]);
  }
  InterpretBatch(state, 500, TranslationCache::GetInstance());
  // post-SVC diagnostics
  if (sample && state->cpu.x[0] != pre_x0) {
    TRACE_AND_ALOGD("berberis: post-interp x0=0x%lx (was 0x%lx) pc=0x%lx",
                    (unsigned long)state->cpu.x[0],
                    (unsigned long)pre_x0,
                    (unsigned long)state->cpu.insn_addr);
  }
}

extern "C" __attribute__((used, __visibility__("hidden"))) const void* berberis_GetDispatchAddress(
    ThreadState* state) {
  CHECK(state);
  // dispatch watchdog for hang diagnosis
  if (RuntimeDiagnosticsEnabled()) {
    static thread_local uint64_t dispatch_count = 0;
    dispatch_count++;
    if (dispatch_count % 10000 == 0) {
      TRACE_AND_ALOGD("berberis: dispatch#%lu pc=0x%lx x0=0x%lx x29=0x%lx x30=0x%lx x1=0x%lx",
                      (unsigned long)dispatch_count,
                      (unsigned long)state->cpu.insn_addr,
                      (unsigned long)state->cpu.x[0],
                      (unsigned long)state->cpu.x[29],
                      (unsigned long)state->cpu.x[30],
                      (unsigned long)state->cpu.x[1]);  // x1 for context
    }
  }
  if (ArePendingSignalsPresent(*state)) {
    return AsHostCode(kEntryExitGeneratedCode);
  }
  return AsHostCode(TranslationCache::GetInstance()->PeekHostCode(state->cpu.insn_addr));
}

extern "C" __attribute__((used, __visibility__("hidden"))) void
berberis_HandleLiteCounterThresholdReached(ThreadState* state) {
  // Only reachable in two-gear mode: the hotness counter is only emitted when
  // self-profiling is enabled, which the default (single-gear) mode never does.
  CHECK(g_translation_mode == TranslationMode::kTwoGear);
  const GuestAddr pc = GetInsnPc(state->cpu.insn_addr);
  if (!TranslationCache::GetInstance()->IsGearUpDue(pc, state->cpu.x[30])) {
    return;
  }
  ScopedErrno scoped_errno;
  if (!IsOptimizerThreadEnabled() ||
      !OptimizerThread::GetInstance()->Add(pc, kOptimizerCallbacks)) {
    TranslateRegion<TranslationGear::kSecond>(pc);
  }
}

}  // namespace berberis
