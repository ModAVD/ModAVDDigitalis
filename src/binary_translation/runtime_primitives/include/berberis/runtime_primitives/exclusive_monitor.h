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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_EXCLUSIVE_MONITOR_H_
#define BERBERIS_RUNTIME_PRIMITIVES_EXCLUSIVE_MONITOR_H_

#include <atomic>
#include <cstddef>
#include <cstdint>

#include "berberis/guest_state/guest_addr.h"

namespace berberis {

// The global exclusive monitor of Arm: whether a store-exclusive has written to an address since a
// load-exclusive. Comparing values alone would miss a value that was changed and changed back.
//
// Every 16-byte granule of guest memory, the most an exclusive pair covers, has an entry in a
// table; granules 256 KiB apart share one. An entry has a lock in its low byte and a version above
// it.
// - A load-exclusive notes the version, then reads the value. If the entry is locked, it notes the
//   version without the lock: that one is outdated once the owner of the lock has written.
// - A store-exclusive takes the lock if the version is still the same, compares and swaps the
//   value, and unlocks with the next version. If it does not get the lock, it fails. Nobody ever
//   waits: the guest tries again anyway.
//
// Without the lock, a store-exclusive that is suspended between its look at the version and its
// write would miss everything others do in the meantime.
//
// Nobody else takes part: not the other atomics (LSE), plain stores, host code or the kernel. If
// one of them writes between a load-exclusive and its store-exclusive, that fails because the value
// differs, and as it is a CMPXCHG, it does not overwrite such a write either. But it does not
// notice if they have changed the value and changed it back. The same goes for a store-exclusive
// through another mapping of the same page, or in another process that shares the page: it uses
// another entry, or the table of that process.
//
// Translated code does the same inline, see LoadStoreExclusive in the translators. No guest code,
// signal handlers included, runs between locking and unlocking. If the write faults, the recovery
// code of translated code unlocks. The interpreter has none and tries the access before it locks.
inline constexpr size_t kExclusiveMonitorEntries = 1 << 14;
inline constexpr int32_t kExclusiveMonitorNextVersion = 1 << 8;
// Added to an entry one has locked: unlocks it with the next version.
inline constexpr int32_t kExclusiveMonitorUnlock = kExclusiveMonitorNextVersion - 1;
// Selects the version.
inline constexpr int32_t kExclusiveMonitorVersionMask = -kExclusiveMonitorNextVersion;

// The offset of an entry in the table is (address >> kShift) & kOffsetMask.
inline constexpr int8_t kExclusiveMonitorShift = 1;
inline constexpr int32_t kExclusiveMonitorOffsetMask =
    static_cast<int32_t>((kExclusiveMonitorEntries - 1) * sizeof(uint64_t));

// Translated code uses the address of the table as a displacement, hence the type.
int32_t GetExclusiveMonitorTable();

// addr must not have a tag.
inline std::atomic<uint64_t>* GetExclusiveMonitorEntry(GuestAddr addr) {
  return reinterpret_cast<std::atomic<uint64_t>*>(
      static_cast<uintptr_t>(GetExclusiveMonitorTable()) +
      ((addr >> kExclusiveMonitorShift) & kExclusiveMonitorOffsetMask));
}

// For a load-exclusive, before it reads the value.
inline uint64_t GetExclusiveMonitorVersion(GuestAddr addr) {
  return GetExclusiveMonitorEntry(addr)->load(std::memory_order_acquire) &
         static_cast<uint64_t>(int64_t{kExclusiveMonitorVersionMask});
}

// For a store-exclusive. Nothing may fault until it unlocks.
inline bool TryLockExclusiveMonitor(GuestAddr addr, uint64_t version) {
  return GetExclusiveMonitorEntry(addr)->compare_exchange_strong(version, version + 1);
}

inline void UnlockExclusiveMonitor(GuestAddr addr) {
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(addr);
  entry->store(entry->load(std::memory_order_relaxed) + kExclusiveMonitorUnlock,
               std::memory_order_release);
}

// For the child of a fork that has its own copy of the memory, before it runs guest code. Another
// thread of the parent may have had a lock, and in the child nobody else would unlock it.
void UnlockExclusiveMonitorAfterFork();

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_EXCLUSIVE_MONITOR_H_
