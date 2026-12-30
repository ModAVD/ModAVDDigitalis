/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef BERBERIS_BASE_CONFIG_H_
#define BERBERIS_BASE_CONFIG_H_

#include <cstddef>
#include <cstdint>

#include "berberis/base/page_size.h"

namespace berberis::config {

// Pick faster or smaller codegeneration.
inline constexpr bool kUseLowDemultiplexer = true;

// Print intrinsic names for non-inlined intrinsincs.
inline constexpr enum {
  kDoNotPrintCallIntrinsicNames,
  kPrintCallIntrinsicStemNames,
  kPrintCallIntrinsicFullNames
} kPrintCallIntrinsicNamesMode = kPrintCallIntrinsicStemNames;

// Guest page size. Not inline: initializing an inline variable takes the lock that InitConfigGlobals
// is about, whenever a library that includes this is loaded.
const size_t kGuestPageSize = berberis::kPageSize;

// Size of the stack frame allocated in translated code prologue.
// As translated code ('slow') prologue executes much less frequently than
// region ('fast') prologue, it makes sense to allocate a frame there that
// suits most regions. Outstanding regions will expand it in their prologue.
// Assume the stack is properly aligned when entering translated code.
// TODO(b/232598137): If we discover that most regions don't need stack frame
// at all, then we might want to avoid extra altering of stack pointer in
// translated code prologue and keep stack misaligned. Then we'll need a
// kStackMisalignAtTranslatedCode config variable.
// TODO(b/232598137): 12 is what we get on x86-32 after stack alignment, update
// with, say, 90-percentile of (dynamic) frame size.
inline constexpr uint32_t kFrameSizeAtTranslatedCode = sizeof(size_t) == 4 ? 12u : 8u;
// Attention: This flag traces every entry to RunGeneratedCode which
// may be *very* slow especially if kAllJumpsExitGeneratedCode flag is
// enabled.
inline constexpr bool kTraceGeneratedCode = false;
// Number of hard registers assumed by the register allocator.
inline constexpr uint32_t kMaxHardRegs = 64u;
// Threshold for switching between gears. It takes about 100 us to optimize a region, and saves a
// few ns each time it runs.
inline constexpr uint32_t kGearSwitchThreshold = 8192;
// But a region that still runs this long after it was translated probably goes on, e.g. once in
// every frame of a game, which adds up to few times in a minute. That one switches as soon as it has
// run kGearCheckPeriod times.
inline constexpr uint32_t kSteadyRegionSeconds = 10;
inline constexpr uint32_t kGearCheckPeriod = 1024;
// Scratch area size for use in intrinsics with instructions which may only work with memory.
inline constexpr uint32_t kScratchAreaSize = 32;
// Scratch area alignment (important if we would use Movaps/Movapd).
inline constexpr uint32_t kScratchAreaAlign = 16;
// Scratch area slot size if more than one scratch is needed.
inline constexpr uint32_t kScratchAreaSlotSize = 8;
// Flag for testing mode of unimplemented instructions.
inline constexpr bool kInstructionsBringupMode = false;

}  // namespace berberis::config

#endif  // BERBERIS_BASE_CONFIG_H_
