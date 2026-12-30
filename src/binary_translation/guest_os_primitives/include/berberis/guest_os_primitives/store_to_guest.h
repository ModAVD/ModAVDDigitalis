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

#ifndef BERBERIS_GUEST_OS_PRIMITIVES_STORE_TO_GUEST_H_
#define BERBERIS_GUEST_OS_PRIMITIVES_STORE_TO_GUEST_H_

#include <cstdint>

namespace berberis {

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
// Stores two words at an address that the guest has passed to a system call. For results that the
// guest asks for so often that they are found without the kernel, otherwise use CopyToUser.
//
// Returns false if the guest cannot write there. The store faults then, and HandleHostSignal, which
// knows its instructions, goes on behind them instead of sending the signal to the guest.
// ATTENTION: this needs HandleHostSignal. If the guest has blocked SIGSEGV or has set it to
// SIG_DFL, a bad address still ends the process.
extern "C" __attribute__((__visibility__("hidden"))) bool berberis_StorePairToGuest(
    void* addr, uint64_t first, uint64_t second);

// The same for one word.
extern "C" __attribute__((__visibility__("hidden"))) bool berberis_StoreWordToGuest(void* addr,
                                                                                    uint64_t word);
#endif

}  // namespace berberis

#endif  // BERBERIS_GUEST_OS_PRIMITIVES_STORE_TO_GUEST_H_
