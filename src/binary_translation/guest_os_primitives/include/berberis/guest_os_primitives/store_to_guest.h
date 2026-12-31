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

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

#include "berberis/base/copy_user.h"

namespace berberis {

// Despite the name of this file, there are loads from the guest here as well.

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

// The same for a load of one word. *word is unchanged if it returns false.
extern "C" __attribute__((__visibility__("hidden"))) bool berberis_LoadWordFromGuest(
    const void* addr,
    uint64_t* word);

// Whether HandleHostSignal gets the faults of the functions above, as far as that can be found out
// without system calls: not if the guest has set SIGSEGV or SIGBUS to SIG_DFL or SIG_IGN, or has a
// host function for one. Whether the thread blocks them is not known here.
bool GuestFaultsAreRecoverable();
#endif

// Like CopyFromUser and CopyToUser, but without system calls where GuestFaultsAreRecoverable. A
// word at a time, from the lowest address. On false, errno is EFAULT and part of the destination
// may have been written.
template <typename T>
inline bool CopyStructFromGuest(T* to, const void* from) {
  static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % sizeof(uint64_t) == 0);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
  if (GuestFaultsAreRecoverable()) {
    for (size_t offset = 0; offset < sizeof(T); offset += sizeof(uint64_t)) {
      uint64_t word;
      if (!berberis_LoadWordFromGuest(static_cast<const char*>(from) + offset, &word)) {
        errno = EFAULT;
        return false;
      }
      memcpy(reinterpret_cast<char*>(to) + offset, &word, sizeof(word));
    }
    return true;
  }
#endif
  return CopyFromUser(to, from, sizeof(T));
}

template <typename T>
inline bool CopyStructToGuest(void* to, const T& from) {
  static_assert(std::is_trivially_copyable_v<T> && sizeof(T) % sizeof(uint64_t) == 0);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
  if (GuestFaultsAreRecoverable()) {
    for (size_t offset = 0; offset < sizeof(T); offset += sizeof(uint64_t)) {
      uint64_t word;
      memcpy(&word, reinterpret_cast<const char*>(&from) + offset, sizeof(word));
      if (!berberis_StoreWordToGuest(static_cast<char*>(to) + offset, word)) {
        errno = EFAULT;
        return false;
      }
    }
    return true;
  }
#endif
  return CopyToUser(to, &from, sizeof(T));
}

}  // namespace berberis

#endif  // BERBERIS_GUEST_OS_PRIMITIVES_STORE_TO_GUEST_H_
