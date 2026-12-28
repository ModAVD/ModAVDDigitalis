/*
 * Copyright (C) 2022 The Android Open Source Project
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

#ifndef BERBERIS_BASE_MMAP_POOL_H_
#define BERBERIS_BASE_MMAP_POOL_H_

#include <array>
#include <atomic>
#include <cstddef>

#include "berberis/base/checks.h"
#include "berberis/base/mmap.h"
#include "berberis/base/page_size.h"

namespace berberis {

// Pool of memory mappings to be used by berberis runtime.
// Thread-safe, signal-safe, reentrant.
// Singleton interface (no non-static members).
template <size_t kBlockSize, size_t kSizeLimit>
class MmapPool {
  static_assert(kBlockSize % kMaxPageSize == 0);
  static_assert(kBlockSize <= kSizeLimit);

  static_assert(kSizeLimit % kBlockSize == 0);
  static_assert(std::atomic<void*>::is_always_lock_free);

 public:
  static void* Alloc() {
    // Scan opposite to Free. With no contention this reuses recent blocks
    // first, keeping the same scratch space hot across translations.
    for (size_t remaining = slots_.size(); remaining != 0; --remaining) {
      auto& slot = slots_[remaining - 1];
      // A relaxed probe avoids writing empty slots. Only the exchange
      // transfers ownership, including when a block was replaced meanwhile.
      if (slot.load(std::memory_order_relaxed)) {
        if (void* block = slot.exchange(nullptr, std::memory_order_acquire)) {
          return block;
        }
      }
    }
    return MmapOrDie(kBlockSize);
  }

  static void Free(void* block) {
    for (auto& slot : slots_) {
      if (!slot.load(std::memory_order_relaxed)) {
        void* expected = nullptr;
        if (slot.compare_exchange_strong(
                expected, block, std::memory_order_release, std::memory_order_relaxed)) {
          return;
        }
      }
    }
    MunmapOrDie(block, kBlockSize);
  }

 private:
  // A slot is empty or exclusively owns one block. No links inside a
  // mapping or a recycled node are followed. A racing scan can miss a
  // free slot or block, which simply takes the normal fallback path.
  inline static constinit std::array<std::atomic<void*>, kSizeLimit / kBlockSize> slots_{};

  MmapPool() = delete;

  friend class MmapPoolTest;
};

}  // namespace berberis

#endif  // BERBERIS_BASE_MMAP_POOL_H_
