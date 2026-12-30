/*
 * Copyright (C) 2015 The Android Open Source Project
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

#ifndef BERBERIS_BASE_CONFIG_GLOBALS_H_
#define BERBERIS_BASE_CONFIG_GLOBALS_H_

#include <cstddef>
#include <cstdint>
#include <string_view>

namespace berberis {

class ConfigStr {
 public:
  ConfigStr(const char* env_name, const char* prop_name);
  [[nodiscard]] const char* get() const { return value_; }

 private:
  const char* value_ = nullptr;
};

void SetMainExecutableRealPath(std::string_view path);
const char* GetMainExecutableRealPath();
const char** GetMainExecutableRealPathPointer();

void SetAppPackageName(std::string_view name);
const char* GetAppPackageName();

void SetAppPrivateDir(std::string_view name);
const char* GetAppPrivateDir();

const char* GetTracingConfig();

const char* GetTranslationModeConfig();

const char* GetProfilingConfig();
// Lower every guest barrier that needs a host fence to MFENCE (see StoreLoadFence of the
// translators). For diagnosis.
bool AreMfenceBarriersForced();

// Optimize hot regions on a thread of their own instead of the one that runs them. On by default;
// berberis.optimizer_thread=0 turns it off.
[[nodiscard]] bool IsOptimizerThreadEnabled();

// The heavy optimizer traces how often it gave up on a region, and why, every that many times.
// 0 (default): never. For diagnosis.
size_t GetHeavyBailDumpEvery();

uintptr_t GetEntryPointOverride();

enum ConfigFlag {
  kTopByteIgnore,
  kDisableHeavyOptimizations,
  kDisableRegMap,
  kDisableAdjacentRegionsTranslation,
  kVerboseTranslation,
  kAccurateSigsegv,
  kDisableIntrinsicInlining,
  kMergeProfilesForSameModeRegions,
  kPrintTranslatedAddrs,
  kDeterministicTracing,
  kPrintIRs,
  kPrintIRsAsDot,
  kPrintCodePoolSize,
  // A convenience flag with no specific implied feature. Use it to conduct local experiments
  // without recompilation and without the need to add a new flag.
  kLocalExperiment,
  // A convenience flag which enables a custom platform capability.
  kPlatformCustomCPUCapability,
  kOptimizedInterRegionABI,
  // Setting this flag enables instrumentation of every executed region in the
  // main translation loop (ExecuteGuest).
  kAllJumpsExitGeneratedCode,
  // Disables translation cache search when jumping to the next region. Instead
  // we exit generated code to the main translation loop.
  kDisableLinkJumpsBetweenRegions,
  // Disables linking local jumps with target address within the
  // current region. Instead we dispatch to another region. Also
  // disables loops (back jumps).
  kDisableLinkJumpsWithinRegion,
  kGlobalContextOptimization,
  // region digitalis
  // Validate the MachineIR of every optimized region in GenCode. The tests turn
  // it on; on a device it costs compile time and is off by default.
  kEnableIrCheck,
  // Read the host bionic pthread_internal_t* for a new guest thread from
  // TLS_SLOT_NATIVE_BRIDGE_GUEST_STATE instead of TLS_SLOT_THREAD_ID. Set this
  // when the translator runs on a glibc host under a bionic compatibility
  // layer: there %fs+0x08 (TLS_SLOT_THREAD_ID) is glibc's DTV pointer and
  // %fs+0x48 (TLS_SLOT_BIONIC_TLS) is not a bionic_tls. The host may seed a
  // bionic pthread record in the guest-state slot; for a thread without one,
  // Berberis creates it (GuestThread::GetGlibcHostPthreadRecord). The guest's
  // thread id and bionic_tls slots come from that record. Never set it on a
  // real bionic host.
  kGlibcHostThreadIdHandoff,
  // endregion
  // Opt-in sampled ARM64 runtime statistics (not the gear-up counter).
  kRuntimeDiagnostics,
  kNumConfigFlags
};

[[nodiscard]] bool IsConfigFlagSet(ConfigFlag flag);

// Cache the diagnostic opt-in (like other process configuration) so the
// default execution path does not access counters or format log arguments.
inline bool RuntimeDiagnosticsEnabled() {
  static const bool enabled = IsConfigFlagSet(kRuntimeDiagnostics);
  return enabled;
}

// Reads the settings that are used while guest code runs. InitBerberis does this because the first
// use of a function-local static that is not constant-initialized calls __cxa_guard_acquire, which
// takes the one lock libc++ has for this. If another thread holds that lock when the guest forks,
// nobody releases it in the child. So whatever the translator needs has to be constant-initialized
// or initialized by InitBerberis.
void InitConfigGlobals();

}  // namespace berberis

#endif  // BERBERIS_BASE_CONFIG_GLOBALS_H_
