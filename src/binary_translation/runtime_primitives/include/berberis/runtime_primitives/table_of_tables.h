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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_TABLE_OF_TABLES_H_
#define BERBERIS_RUNTIME_PRIMITIVES_TABLE_OF_TABLES_H_

#include <sys/mman.h>

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "berberis/base/checks.h"
// region digitalis
#include "berberis/base/fd.h"
#include "berberis/base/tracing.h"
// endregion
#include "berberis/base/logging.h"
#include "berberis/base/memfd_backed_mmap.h"
#include "berberis/base/mmap.h"

namespace berberis {

template <typename Key, typename T>
class TableOfTables {
 public:
  // The table ignores the lowest unused_key_bits bits of its keys: keys that
  // only differ there share a value.
  explicit TableOfTables(T default_value, size_t unused_key_bits = 0)
      : unused_key_bits_(unused_key_bits),
        child_table_bytes_((kTableSize >> unused_key_bits) * sizeof(T)),
        default_value_(default_value) {
    static_assert(sizeof(T) == sizeof(uintptr_t) || sizeof(T) == sizeof(uint32_t));
    CHECK_NE(default_value, T{0});
    default_table_ = MapDefaultMemfdUnsafe();

    int main_memfd = CreateAndFillMemfd("main", kMainMemfdRegionSize, default_table_);
    main_table_ = static_cast<decltype(main_table_)>(
        CreateMemfdBackedMapOrDie(main_memfd, kTableSize * sizeof(T*), kMainMemfdRegionSize));
    // region digitalis - CreateAndFillMemfd tags its memfds as host-owned;
    // close with the tag so the fdsan slot is left clean for reuse.
    // close(main_memfd);
    CloseHostOwnedFdUnsafe(main_memfd);
    // endregion

    // The default table is read-only.
    MprotectOrDie(default_table_, child_table_bytes_, PROT_READ);
  }

  ~TableOfTables() {
    for (size_t i = 0; i < kTableSize; ++i) {
      if (main_table_[i] != default_table_) {
        MunmapOrDie(main_table_[i], child_table_bytes_);
      }
    }

    MunmapOrDie(main_table_, kTableSize * sizeof(T*));
    MunmapOrDie(default_table_, child_table_bytes_);
    CloseDefaultMemfdUnsafe();
  }

  /*may_discard*/ std::atomic<T>* Put(Key key, T value) {
    SplitKey split_key(key, unused_key_bits_);

    AllocateIfNecessary(split_key.high);

    main_table_[split_key.high][split_key.low] = value;
    return &main_table_[split_key.high][split_key.low];
  }

  [[nodiscard]] T Get(Key key) const {
    SplitKey split_key(key, unused_key_bits_);
    return main_table_[split_key.high][split_key.low];
  }

  // This function returns a value address.
  //
  // Note that since this function has additional checks and may
  // result in memory allocation, it is considerably slower than Get().
  [[nodiscard]] std::atomic<T>* GetPointer(Key key) {
    SplitKey split_key(key, unused_key_bits_);

    AllocateIfNecessary(split_key.high);

    return &main_table_[split_key.high][split_key.low];
  }

  // Child tables remain stable until the table is destroyed.
  [[nodiscard]] const std::atomic<T>* GetPointerIfAllocated(Key key) const {
    SplitKey split_key(key, unused_key_bits_);
    auto* child = main_table_[split_key.high].load(std::memory_order_acquire);
    return child == default_table_ ? nullptr : &child[split_key.low];
  }

  [[nodiscard]] const std::atomic<std::atomic<T>*>* main_table() const { return main_table_; }

  [[nodiscard]] size_t unused_key_bits() const { return unused_key_bits_; }

  // See TranslationCache::LockForFork.
  void LockForFork() { mutex_.lock(); }
  void UnlockAfterFork() { mutex_.unlock(); }

  void CloseDefaultMemfdUnsafe() {
    if (default_memfd_ == -1) {
      return;
    }
    // region digitalis - CreateAndFillMemfd tags its memfds as host-owned;
    // close with the tag so the fdsan slot is left clean for reuse.
    // close(default_memfd_);
    CloseHostOwnedFdUnsafe(default_memfd_);
    // endregion
    default_memfd_ = -1;
  }

 private:
  struct SplitKey {
    // region digitalis - mask top bits before splitting so PAC (ARMv8.3
    // pointer authentication) and TBI (top byte ignore) pointer tags
    // carried in bits 48-63 of a guest PC don't trip the table-range
    // check. With kTableBits = 24 on LP64, only the lower 48 bits index
    // the two-level table; the masked bits are guaranteed to fit. On
    // 32-bit Key types and on RISC-V (which doesn't use pointer tagging)
    // the mask is a no-op.
    SplitKey(Key key, size_t unused_key_bits)
        : low((key & (kTableSize - 1)) >> unused_key_bits),
          high((key >> kTableBits) & (kTableSize - 1)) {
      // (No CHECK needed — the mask on 'high' makes the range invariant
      // hold trivially. Without the mask, ARM64 PAC-signed PCs would
      // fail the previous CHECK_EQ(high & ~(kTableSize-1), 0).)
    }
    // endregion

    const uint32_t low;
    const uint32_t high;
    static_assert(sizeof(Key) <= sizeof(low) * 2);
  };

  int GetOrAllocDefaultMemfdUnsafe() {
    // region digitalis - self-validate the cached default memfd before reuse.
    // Translator fds share the guest's fd table. The fdsan host-owner tag stops
    // a guest close/close_range sweep from raw-closing this memfd, but a guest
    // dup2/dup3(x, default_memfd_) is legal POSIX and the emulation only TRACEs
    // and proceeds, so the kernel silently swaps our memfd for x's file
    // description. Reusing the stolen slot would let CreateMemfdBackedMapOrDie
    // below mmap x's unrelated contents as a child translation table -- silent
    // corruption, worse than the EBADF abort the tagging already prevents. So
    // stamp the memfd's identity (st_dev/st_ino) at creation and re-fstat on
    // every use; if it no longer matches (replaced, or closed and reused), heal
    // by recreating the default memfd. This is the last-resort net for the
    // legal-dup path, and works on every host (fdsan is bionic-only).
    if (default_memfd_ != -1 && !FdIdentityMatches(GetFdIdentityUnsafe(default_memfd_),
                                                   default_memfd_id_)) {
      TRACE("TableOfTables: default memfd fd=%d was replaced under us (guest "
            "dup2/dup3 onto a translator fd); healing by recreating it",
            default_memfd_);
      // The slot now names someone else's open file description; abandon our
      // reference without closing it (closing would destroy the guest's fd).
      default_memfd_ = -1;
    }
    // endregion
    if (default_memfd_ == -1) {
      default_memfd_ = CreateAndFillMemfd("child", ChildMemfdRegionSize(), default_value_);
      // region digitalis - stamp the memfd identity so a later dup replacement
      // is detectable above.
      default_memfd_id_ = GetFdIdentityUnsafe(default_memfd_);
      // endregion
    }
    return default_memfd_;
  }

  // No more than one child table is backed by the same part of the file.
  [[nodiscard]] size_t ChildMemfdRegionSize() const {
    return std::min(child_table_bytes_, kMemfdRegionSize);
  }

  std::atomic<T>* MapDefaultMemfdUnsafe() {
    return static_cast<std::atomic<T>*>(CreateMemfdBackedMapOrDie(
        GetOrAllocDefaultMemfdUnsafe(), child_table_bytes_, ChildMemfdRegionSize()));
  }

  // TODO(b/191390557): Inlining this function breaks app execution. Need to figure out
  // the root cause and remove noinline.
  void __attribute__((noinline)) AllocateIfNecessary(uint32_t high_word) {
    // Fast fallback to avoid expensive mutex lock.
    if (main_table_[high_word] != default_table_) {
      return;
    }

    std::lock_guard<std::mutex> lock(mutex_);
    // Check again since the value could have been modified by other threads.
    if (main_table_[high_word] == default_table_) {
      auto tmp = MapDefaultMemfdUnsafe();
      // Use fence to make sure the allocated table has been fully initialized
      // before main_table_ is updated to point to it.
      std::atomic_thread_fence(std::memory_order_release);
      main_table_[high_word] = tmp;
    }
  }

#if defined(__LP64__) && defined(BERBERIS_GUEST_LP64)
  // On 64-bit architectures the effective pointer bits are limited to 48
  // which makes it possible to split tables into 2^24 + 2^24.
  static constexpr size_t kTableBits = 24;
  // Use a 16Mb memfd region to fill the main/default table.
  // Linux has a limited number of maps (sysctl vm.max_map_count).
  // A larger region size allows us to stay within the limit.
  // region digitalis - the memfds were 16Mb, commented below. Every process that
  // runs guest code fills both of them, at half a millisecond per Mb, and they
  // stay in memory: keep them small. Each chunk is mapped at file offset 0, so
  // chunks never coalesce -- every chunk is its own VMA, which matters inside a
  // VMA-heavy translated host near vm.max_map_count (e.g. a Chromium
  // GPU/renderer process): the 16Mb child table of an arm64 guest takes four, the
  // only main table 128.
  // static constexpr size_t kMemfdRegionSize = 1 << 24;
  static constexpr size_t kMemfdRegionSize = 1 << 22;
  static constexpr size_t kMainMemfdRegionSize = 1 << 20;
  // endregion
  static_assert(sizeof(Key) == 8);
#elif !defined(BERBERIS_GUEST_LP64)
  static constexpr size_t kTableBits = 16;
  // Use a 64k memfd region to fill the main/default table.
  // Linux has a limited number of maps (sysctl vm.max_map_count).
  // A larger region size allows us to stay within the limit.
  static constexpr size_t kMemfdRegionSize = 1 << 16;
  static constexpr size_t kMainMemfdRegionSize = kMemfdRegionSize;
  static_assert(sizeof(Key) == 4);
#else
#error "Unsupported combination of a 32-bit host with a 64-bit guest"
#endif
  static constexpr size_t kTableSize = 1 << kTableBits;
  const size_t unused_key_bits_;
  const size_t child_table_bytes_;
  std::mutex mutex_;
  std::atomic<std::atomic<T>*>* main_table_;
  std::atomic<T>* default_table_;
  int default_memfd_{-1};
  // region digitalis - identity of default_memfd_'s backing file, stamped at
  // creation so GetOrAllocDefaultMemfdUnsafe can detect a guest dup2/dup3 that
  // silently replaced the fd and heal instead of mmapping foreign contents.
  FdIdentity default_memfd_id_{};
  // endregion
  T default_value_;
};

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_TABLE_OF_TABLES_H_
