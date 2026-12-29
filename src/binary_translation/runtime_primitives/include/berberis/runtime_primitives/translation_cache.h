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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_TRANSLATION_CACHE_H_
#define BERBERIS_RUNTIME_PRIMITIVES_TRANSLATION_CACHE_H_

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <mutex>

#include "berberis/base/config.h"
#include "berberis/base/forever_map.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/checks.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/spinning_mutex.h"
#include "berberis/runtime_primitives/table_of_tables.h"

namespace berberis {

// No translated region is longer than this: translators look at no more than
// what is left of the first guest page, and one more page.
inline const size_t kMaxGuestRegionSize = 2 * config::kGuestPageSize;

struct IndirectCallProfile;

// Translated code entry.
// ATTENTION: associated guest pc never changes!
// TODO(b/232598137): consider making TranslationCache-internal!
struct GuestCodeEntry {
  // Fields are protected by the mutex of TranslationCache::Shard.

  // The slot for guest pc in TranslationCache::address_map_, unless that slot
  // is shared, see TranslationCache::GetHostCodePtrForEntryUnsafe.
  std::atomic<HostCodeAddr>* host_code;

  uint32_t host_size;

  // Must be greater than zero even for special entries, such as wrapped or
  // translation-in-progress.
  uint32_t guest_size;

  enum class Kind : uint8_t {
    kInterpreted,
    kLiteTranslated,
    kHeavyOptimized,
    kGuestWrapped,
    kHostWrapped,
    // E.g. translating, wrapping, invalidating.
    kUnderProcessing,
    // E.g. non-executable, unpredictable.
    kSpecialHandler,
    // Lite translated, and a thread is optimizing the region. Other threads
    // keep running the lite translation.
    kGearingUp,
    // The same, but the optimized translation is going to be thrown away, since
    // guest code was updated in the meantime.
    kGearUpCancelled,
  };

  Kind kind;

  // How often TranslationCache::IsGearUpDue has said no, and PutOffGearUp has put it off since then.
  uint8_t num_gear_checks;

  // When the entry was translated, see TranslationCache::GetSeconds.
  uint16_t translation_time;

  // The number of times this entry has been invoked, for a lite translation since the last check.
  uint32_t invocation_counter;

  // Written by the translation owner before publishing first-tier code;
  // read by the promotion owner after acquiring the entry lock.
  IndirectCallProfile* indirect_call_profile = nullptr;

  // Sampled under the shard mutex before promotion. A hint, never a saved PC.
  GuestAddr return_hint = 0;

  // The lowest address behind the guest pc that was updated during the translation in progress.
  GuestAddr updated_from = ~GuestAddr{0};
};

// Cache of translated code regions:
// - Thread-safe: coordinates translation across threads.
// - Provides host code to execute for a given guest pc.
//   This is lock- and wait-free.
// - Tracks translated regions and invalidates them when corresponding guest code is updated.
//   This is protected by mutexes. Each is for the entries of some blocks of guest code, so that
//   threads that translate different code hardly ever wait for each other.
//
// Each guest code cache entry is not necessarily translated code. Each entry is a _state machine_,
// where only one state actually contains translated guest code. However, each entry always contains
// a pointer to code that should be executed; such code will either be translated code, or an
// berberis function e.g. to call the interpreter or to call a 'trampoline' function which
// calls a host function, or a no-op function for when the entry is to be invalidated, etc.
//
// The possible guest entry states are:
// - Not Translated. Execution should interpret or translate.
//   Nothing to track.
// - Translating. 'Locked' by a translating thread. Execution should interpret or wait for
//   translation to complete.
//   At this point the guest range for a region is still unknown, since we don't know how much of
//   the guest code at the start address can be translated to a continuous region until it is
//   translated.
//   If the guest code at the start address gets updated, translation should be abandoned
//   (invalidated). If the update is less than kMaxGuestRegionSize after it, the end of the region
//   decides, once it is known. Updates must not disturb a translation that does not overlap with
//   them: a thread that keeps changing a page would keep all others from translating the code in
//   front of it, and each attempt takes code memory, which is never freed.
// - Gearing up. 'Locked' by a thread that optimizes a translated region. Execution should run the
//   existing generated code.
//   The new translation should be abandoned for the same updates as above, or if the existing one
//   overlaps the update, which is then invalidated.
// - Invalidating. Execution should interpret or wait.
//   'Locked' by a translating thread, which should abandon the translation.
//   Nothing to track.
// - Translated. Execution should run generated code.
//   Guest range is now known. If guest code that overlaps the region gets updated, the entry should
//   be invalidated.
//
// There are more entries that do not correspond to real guest code:
// - wrapping. Execution should wait.
//   'locked' by a wrapper generating thread.
//   Nothing to track.
// - wrapped. Execution should run generated code.
//   Nothing to track.
//
class TranslationCache {
 public:
  TranslationCache() = default;
  TranslationCache(const TranslationCache&) = delete;
  TranslationCache& operator=(const TranslationCache&) = delete;

  [[nodiscard]] static TranslationCache* GetInstance();

  bool SetStop(GuestAddr pc) {
    auto expected = kEntryNotTranslated;  // expect default value.
    auto host_code_ptr = GetHostCodePtrWritable(pc);
    if (host_code_ptr->compare_exchange_strong(expected, kEntryStop)) {
      return true;
    }
    return expected == kEntryStop;
  }

  void TestingClearStop(GuestAddr pc) {
    GetHostCodePtrWritable(pc)->store(kEntryNotTranslated);  // set default value.
  }

  // Inserts NotTranslated entry for the given PC if not inserted already. Then transitions from
  // NotTranslated state to Translating, or returns nullptr if the entry has not yet been
  // interpreted at least counter_threshold times, in which case the entry's interpretation counter
  // will be incremented. Also returns nullptr if the state was not Translating, or if somehow there
  // is no entry for the given PC.
  [[nodiscard]] GuestCodeEntry* AddAndLockForTranslation(GuestAddr pc, uint32_t counter_threshold);

  // Locks entry for the given PC for translation if it's currently in LiteTranslated state.
  // If successful returns the locked entry, otherwise returns nullptr.
  // Until SetTranslatedAndUnlock other threads run the lite translation. This also stops its
  // counter from reaching the threshold again.
  [[nodiscard]] GuestCodeEntry* LockForGearUpTranslation(GuestAddr pc);

  // Gives up an entry locked by LockForGearUpTranslation. If its lite translation is still valid,
  // that counts up to the next attempt.
  void AbandonGearUp(GuestAddr pc, GuestCodeEntry* entry);

  // Does so, and returns true, if the lite translation has been invalidated.
  bool AbandonGearUpIfInvalidated(GuestAddr pc, GuestCodeEntry* entry);

  // Lets a lite translated entry try to gear up again soon: after 16 invocations, so that a game does
  // not need many seconds until all the code of a frame has had its turn, then after 32 and 64.
  void PutOffGearUp(GuestAddr pc);

  // Call when the lite translation of pc has counted to config::kGearCheckPeriod. Returns whether to
  // optimize it now. If not, it counts again.
  [[nodiscard]] bool IsGearUpDue(GuestAddr pc, GuestAddr return_hint = 0);

  // The clock starts again every 18 hours. The worst that can happen is that a region has to run
  // more often to gear up.
  [[nodiscard]] static uint16_t GetSeconds();

  // Which of num entries locked by LockForGearUpTranslation, in this order, to translate next:
  // returns its index and true. That is the first, so that regions which run one after the other end
  // up next to each other. A thread that wakes up for every frame of a game, with cold caches, may
  // take 20% more time otherwise. But one of the last kMaxLatecomers goes first if it has run
  // kMuchHotter times more since it was locked: a loop that has just started must not wait for all
  // the others. If it finds an entry that is not wanted anymore, returns that and false.
  // Needs no mutex: nobody erases locked entries, and the choice may be a little outdated.
  template <typename GetEntry>
  [[nodiscard]] static std::pair<size_t, bool> ChooseGearUp(size_t num, GetEntry&& get_entry) {
    constexpr uint32_t kMuchHotter = 256;
    constexpr size_t kMaxLatecomers = 128;
    size_t best = 0;
    uint32_t best_count = 0;
    for (size_t i = 0; i < num; i = std::max(i + 1, num - std::min(num, kMaxLatecomers))) {
      GuestCodeEntry* entry = get_entry(i);
      if (std::atomic_ref(entry->kind).load(std::memory_order_relaxed) ==
          GuestCodeEntry::Kind::kGearUpCancelled) {
        return {i, false};
      }
      const uint32_t count =
          std::atomic_ref(entry->invocation_counter).load(std::memory_order_relaxed) -
          kFarBelowThreshold;
      if (i == 0) {
        best_count = count + kMuchHotter;
      } else if (count > best_count) {
        best = i;
        best_count = count;
      }
    }
    return {best, true};
  }

  // Transitions the entry for the given guest address from Translating to Translated, making it
  // available to other threads.
  void SetTranslatedAndUnlock(GuestAddr pc,
                              GuestCodeEntry* entry,
                              uint32_t guest_size,
                              GuestCodeEntry::Kind kind,
                              HostCodePiece code);

  // ATTENTION: interpreter doesn't handle code that is being wrapped!
  [[nodiscard]] GuestCodeEntry* AddAndLockForWrapping(GuestAddr pc);

  void SetWrappedAndUnlock(GuestAddr pc,
                           GuestCodeEntry* entry,
                           bool is_host_func,
                           HostCodePiece code);

  [[nodiscard]] bool IsHostFunctionWrapped(GuestAddr pc) const;

  // Whether the guest code at pc has been translated. A wrapped function has not: its guest code is
  // not what runs there.
  [[nodiscard]] bool IsTranslated(GuestAddr pc) const;

  // TODO(b/232598137): flawed, used only in profiler - replace or remove!
  [[nodiscard]] GuestCodeEntry* ProfilerLookupGuestCodeEntryByGuestPC(GuestAddr pc);

  [[nodiscard]] uint32_t GetInvocationCounter(GuestAddr pc) const;

  // Find guest entry pc by a host pc.
  // WARNING: SUPER SLOW! Use it with caution.
  GuestAddr SlowLookupGuestCodeEntryPCByHostPC(HostCode pc);

  // Invalidate region of entries.
  // Returns true iff it invalidated any already-translated (executable) or
  // being-wrapped entry — i.e. code a running thread might still be executing,
  // for which callers must flush the guest code cache. Freshly-written code
  // with no translation in range returns false, letting the caller skip the
  // very expensive FlushGuestCodeCache (which forces every guest thread to the
  // dispatcher) — critical for large IC IVAU flush loops over decrypted code.
  bool InvalidateGuestRange(GuestAddr start, GuestAddr end);

  // Schedules gear shift translation for all lite-translated regions that are within range from
  // target.
  void TriggerGearShift(GuestAddr target, size_t range);

  [[nodiscard]] const std::atomic<std::atomic<HostCodeAddr>*>* main_table_ptr() const {
    return address_map_.main_table();
  }

  // Low bits of the program counter that main_table_ptr() is not indexed by.
  [[nodiscard]] size_t num_unused_pc_bits() const { return address_map_.unused_key_bits(); }

  // Ignores the low bits of a guest pc that are zero for any instruction: a
  // branch to an unaligned address goes to the instruction it points into.
  [[nodiscard]] const std::atomic<HostCodeAddr>* GetHostCodePtr(GuestAddr pc) {
    return address_map_.GetPointer(pc);
  }

  // Read without allocating a child table.
  // Use GetHostCodePtr to obtain a stable slot address for generated code.
  [[nodiscard]] HostCodeAddr PeekHostCode(GuestAddr pc) const {
    return address_map_.Get(pc);
  }

  [[nodiscard]] const std::atomic<HostCodeAddr>* GetHostCodePtrIfAllocated(GuestAddr pc) const {
    return address_map_.GetPointerIfAllocated(pc);
  }

  // Returns the host code to run for a pc for which GetHostCodePtr or
  // PeekHostCode says kEntryExitGeneratedCode. Slow.
  [[nodiscard]] HostCodeAddr GetHostCodeFromSharedSlot(GuestAddr pc) const;

  // A forked process only has a copy of the forking thread. Keep the others out
  // of the cache during the fork, so that the copy is consistent and unlocked.
  void LockForFork() {
    for (Shard& shard : shards_) {
      shard.mutex.lock();
    }
    address_map_.LockForFork();
  }
  void UnlockAfterFork(bool in_child);

  void PreZygoteForkUnsafe() {
    // Zygote's fork doesn't allow unrecognized open file descriptors, so we close them.
    address_map_.CloseDefaultMemfdUnsafe();
  }

  [[nodiscard]] GuestCodeEntry* LookupGuestCodeEntryUnsafeForTesting(GuestAddr pc) {
    return GetShard(pc).LookupGuestCodeEntryUnsafe(pc);
  }

 private:
  // The lite translation compares its counter as a signed value, so this keeps it running for longer
  // than a gear-up takes. But not for good: it does not update the counter atomically, so that a
  // thread may restore this value when the counter has just been reset.
  static constexpr uint32_t kFarBelowThreshold = -(1U << 20);

  static constexpr int kMaxGearChecks = config::kGearSwitchThreshold / config::kGearCheckPeriod;

  // The entries for guest code that starts in some of the blocks of kShardBlockSize, see GetShard.
  // ATTENTION: all GuestCodeEntry state transitions must be protected by the mutex! Nobody needs to
  // lock more than one, except for a fork.
  struct alignas(64) Shard {
    [[nodiscard]] GuestCodeEntry* LookupGuestCodeEntryUnsafe(GuestAddr pc);
    [[nodiscard]] const GuestCodeEntry* LookupGuestCodeEntryUnsafe(GuestAddr pc) const;

    // Add call record for an address, reuse if already here.
    [[nodiscard]] GuestCodeEntry* AddUnsafe(GuestAddr pc,
                                            std::atomic<HostCodeAddr>* host_code_ptr,
                                            HostCodePiece host_code_piece,
                                            uint32_t guest_size,
                                            GuestCodeEntry::Kind kind,
                                            bool* added);

    [[gnu::visibility("hidden")]] void TrackTranslationUnsafe(GuestAddr pc, GuestCodeEntry* entry);
    [[nodiscard, gnu::visibility("hidden")]] bool UntrackTranslationUnsafe(GuestAddr pc);
    void LockForTranslationUnsafe(GuestAddr pc, GuestCodeEntry* entry);

    [[nodiscard]] bool UnlockIfCancelledUnsafe(GuestAddr pc, GuestCodeEntry* entry);

    [[nodiscard]] bool InvalidateGuestRange(GuestAddr start, GuestAddr end);

    void InvalidateEntriesBeingTranslatedUnsafe(GuestAddr start, GuestAddr end);

    // Call when an entry starts to cover these addresses.
    void UpdateEmptyRangeUnsafe(GuestAddr pc, uint32_t guest_size);

    mutable SpinningMutex mutex;

    // Most shards have at most one translation in flight. Track that one
    // here without allocating a temporary map node. The map holds any
    // concurrent translations. Both are protected by mutex, and neither
    // owns the entries, which continue to live in guest_entries.
    GuestAddr translating_pc = 0;
    GuestCodeEntry* translating_entry = nullptr;
    ForeverMap<GuestAddr, GuestCodeEntry*> translating;

    // Guest code entries for all guest PCs ever looked up.
    ForeverMap<GuestAddr, GuestCodeEntry> guest_entries;

    // The size of the largest entry.
    // Wrapped entries do not update it, so if we only have wrapped the size
    // should be 1 at least. This is practically only important for tests.
    size_t max_guest_size{1};

    // No entry overlaps with this range. Guest code that clears the instruction cache for a large
    // area, line by line, stays in it, and needs no lookup per line.
    GuestAddr empty_start{0};
    GuestAddr empty_end{0};
  };

  static constexpr size_t kNumShards = 16;
  static constexpr size_t kShardBlockSize = 256 * 1024;

  [[nodiscard]] Shard& GetShard(GuestAddr pc) {
    const GuestAddr block = pc / kShardBlockSize;
    // Threads may well be at the same offset in mappings of the same size.
    return shards_[(block ^ block / kNumShards) % kNumShards];
  }
  [[nodiscard]] const Shard& GetShard(GuestAddr pc) const {
    return const_cast<TranslationCache*>(this)->GetShard(pc);
  }

  static void SetInvocationCounterUnsafe(GuestCodeEntry* entry, uint32_t value);

  [[nodiscard]] std::atomic<HostCodeAddr>* GetHostCodePtrWritable(GuestAddr pc) {
    return address_map_.GetPointer(pc);
  }

  // Returns where the entry for pc, existing or about to be added, keeps its
  // host code. The shard of pc must be locked.
  [[nodiscard]] std::atomic<HostCodeAddr>* GetHostCodePtrForEntryUnsafe(GuestAddr pc);

  Shard shards_[kNumShards];

  // Maps guest code addresses to the host address of the translated code.
  TableOfTables<GuestAddr, HostCodeAddr> address_map_{kEntryNotTranslated,
                                                      GetNumUnusedProgramCounterBits()};
};

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_TRANSLATION_CACHE_H_
