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

#include "berberis/runtime_primitives/exclusive_monitor.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>

#include "berberis/base/checks.h"
#include "berberis/base/mmap.h"

namespace berberis {

namespace {

constexpr size_t kTableSize = kExclusiveMonitorEntries * sizeof(uint64_t);

// Not a function-local static: the child of a fork must not find its guard taken by a thread it
// does not have.
std::atomic<int32_t> g_table{0};

int32_t MapTable() {
  void* table = MmapImplOrDie({.size = kTableSize, .berberis_flags = kMmapBerberis32Bit});
  const auto addr = reinterpret_cast<uintptr_t>(table);
  // The last byte.
  CHECK_LE(addr + kTableSize - 1, static_cast<uintptr_t>(std::numeric_limits<int32_t>::max()));
  int32_t current = 0;
  if (!g_table.compare_exchange_strong(current, static_cast<int32_t>(addr))) {
    MunmapOrDie(table, kTableSize);
    return current;
  }
  return static_cast<int32_t>(addr);
}

}  // namespace

int32_t GetExclusiveMonitorTable() {
  const int32_t table = g_table.load(std::memory_order_acquire);
  return table != 0 ? table : MapTable();
}

void UnlockExclusiveMonitorAfterFork() {
  const int32_t table = g_table.load(std::memory_order_relaxed);
  if (table == 0) return;
  auto* entries = reinterpret_cast<std::atomic<uint64_t>*>(static_cast<uintptr_t>(table));
  for (size_t i = 0; i < kExclusiveMonitorEntries; i++) {
    const uint64_t entry = entries[i].load(std::memory_order_relaxed);
    // Its owner may have written already, so this is the next version.
    if ((entry & 0xff) != 0) {
      entries[i].store(entry + kExclusiveMonitorUnlock, std::memory_order_relaxed);
    }
  }
}

}  // namespace berberis
