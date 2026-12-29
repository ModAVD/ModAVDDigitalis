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

#include "berberis/runtime_primitives/translation_cache.h"

#include <time.h>

#include <algorithm>
#include <atomic>
#include <bit>
#include <map>
#include <mutex>  // std::lock_guard, std::mutex

#include "berberis/base/bit_util.h"
#include "berberis/base/checks.h"
#include "berberis/base/config.h"
#include "berberis/base/forever_alloc.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/host_code.h"

namespace berberis {

TranslationCache* TranslationCache::GetInstance() {
  static auto* g_translation_cache = NewForever<TranslationCache>();
  return g_translation_cache;
}

GuestCodeEntry* TranslationCache::AddAndLockForTranslation(GuestAddr pc,
                                                           uint32_t counter_threshold) {
  // The first write to a page of the table copies the page, and interrupts all CPUs that run a
  // thread of this process. Get it done before others may have to wait for the mutex.
  auto expected = kEntryNotTranslated;
  auto* slot = GetHostCodePtrWritable(pc);
  slot->compare_exchange_strong(expected, kEntryNotTranslated);

  // Make sure host code is updated under the mutex, so that it's in sync with
  // the set of the translating regions (e.g as invalidation observes it).
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);

  // The child table stays allocated for the lifetime of the cache. Reuse
  // its slot only after checking under the lock that a wrapper has not
  // turned this address into a shared slot. The shared/unaligned path
  // still resolves the exact PC and may allocate its own code pointer.
  auto* host_code_ptr =
      IsAligned(pc, size_t{1} << num_unused_pc_bits()) && slot->load() != kEntryExitGeneratedCode
          ? slot
          : GetHostCodePtrForEntryUnsafe(pc);
  bool added;
  auto* entry = shard.AddUnsafe(pc,
                                host_code_ptr,
                                {kEntryNotTranslated, 0},  // TODO(b/232598137): set true host_size?
                                1,                         // Non-zero size simplifies invalidation.
                                GuestCodeEntry::Kind::kInterpreted,
                                &added);
  CHECK(entry);

  // Must not be translated yet.
  if (entry->host_code->load() != kEntryNotTranslated) {
    return nullptr;
  }

  // Check the threshold.
  if (entry->invocation_counter < counter_threshold) {
    ++entry->invocation_counter;
    return nullptr;
  }

  shard.LockForTranslationUnsafe(pc, entry);
  return entry;
}

GuestCodeEntry* TranslationCache::LockForGearUpTranslation(GuestAddr pc) {
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);

  auto* entry = shard.LookupGuestCodeEntryUnsafe(pc);
  if (!entry) {
    // Entry could have been invalidated and erased.
    return nullptr;
  }

  if (entry->kind == GuestCodeEntry::Kind::kGearingUp ||
      entry->kind == GuestCodeEntry::Kind::kGearUpCancelled) {
    // Lite translations do not update the counter atomically: another thread
    // may have overwritten the value set below with an old one.
    SetInvocationCounterUnsafe(entry, kFarBelowThreshold);
    return nullptr;
  }

  // This method should be called for lite-translated region, but we cannot
  // guarantee they stay as such before we lock the mutex.
  if (entry->kind != GuestCodeEntry::Kind::kLiteTranslated) {
    return nullptr;
  }

  entry->kind = GuestCodeEntry::Kind::kGearingUp;
  entry->updated_from = ~GuestAddr{0};
  SetInvocationCounterUnsafe(entry, kFarBelowThreshold);
  shard.TrackTranslationUnsafe(pc, entry);
  return entry;
}

void TranslationCache::SetInvocationCounterUnsafe(GuestCodeEntry* entry, uint32_t value) {
  // Lite translator may update the counter non-atomically for efficiency, but here
  // we can be more strict.
  std::bit_cast<std::atomic<uint32_t>*>(&entry->invocation_counter)->store(value);
}

void TranslationCache::Shard::TrackTranslationUnsafe(GuestAddr pc, GuestCodeEntry* entry) {
  if (!translating_entry && translating.empty()) {
    translating_pc = pc;
    translating_entry = entry;
    return;
  }
  CHECK(!translating_entry || translating_pc != pc);
  const bool inserted = translating.emplace(pc, entry).second;
  CHECK(inserted);
}

// Returns false if the translation is not tracked anymore, because it has been cancelled.
bool TranslationCache::Shard::UntrackTranslationUnsafe(GuestAddr pc) {
  if (translating_entry && translating_pc == pc) {
    translating_entry = nullptr;
    return true;
  }
  return translating.erase(pc) != 0;
}

void TranslationCache::Shard::LockForTranslationUnsafe(GuestAddr pc, GuestCodeEntry* entry) {
  entry->host_code->store(kEntryTranslating);
  entry->kind = GuestCodeEntry::Kind::kUnderProcessing;
  entry->updated_from = ~GuestAddr{0};

  TrackTranslationUnsafe(pc, entry);
}

namespace {

// For an entry that is not tracked as being translated anymore. The thread that translates it finds
// out in UnlockIfCancelledUnsafe.
void CancelTranslationUnsafe(GuestCodeEntry* entry) {
  if (entry->kind == GuestCodeEntry::Kind::kGearingUp) {
    // InvalidateGuestRange looks at the existing translation.
    // ChooseGearUp may be looking.
    std::atomic_ref(entry->kind)
        .store(GuestCodeEntry::Kind::kGearUpCancelled, std::memory_order_relaxed);
    return;
  }
  CHECK(entry->kind == GuestCodeEntry::Kind::kUnderProcessing);
  CHECK_EQ(entry->host_code->load(), kEntryTranslating);
  entry->host_code->store(kEntryInvalidating);
  entry->host_size = 0;  // TODO(b/232598137): set true host_size?
  // entry->guest_size and entry->kind remain from 'translating'.
  // The entry will be erased on SetTranslatedAndUnlock.
}

}  // namespace

// Returns true if the translation, wanted when the entry was locked, is not wanted anymore.
bool TranslationCache::Shard::UnlockIfCancelledUnsafe(GuestAddr pc, GuestCodeEntry* entry) {
  if (entry->host_code->load() == kEntryInvalidating) {
    // ATTENTION: all transitions from kEntryInvalidating are protected by mutex!
    entry->host_code->store(kEntryNotTranslated);
    guest_entries.erase(pc);
    return true;
  }
  if (entry->kind == GuestCodeEntry::Kind::kGearUpCancelled) {
    // The update was somewhere else, the lite translation is still good. Count
    // up to the next attempt.
    entry->kind = GuestCodeEntry::Kind::kLiteTranslated;
    SetInvocationCounterUnsafe(entry, 0);
    return true;
  }
  return false;
}

void TranslationCache::AbandonGearUp(GuestAddr pc, GuestCodeEntry* entry) {
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  if (shard.UnlockIfCancelledUnsafe(pc, entry)) {
    return;
  }
  CHECK(entry->kind == GuestCodeEntry::Kind::kGearingUp);
  CHECK(shard.UntrackTranslationUnsafe(pc));
  entry->kind = GuestCodeEntry::Kind::kLiteTranslated;
  SetInvocationCounterUnsafe(entry, 0);
}

bool TranslationCache::AbandonGearUpIfInvalidated(GuestAddr pc, GuestCodeEntry* entry) {
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  return entry->host_code->load() == kEntryInvalidating && shard.UnlockIfCancelledUnsafe(pc, entry);
}

void TranslationCache::PutOffGearUp(GuestAddr pc) {
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  auto* entry = shard.LookupGuestCodeEntryUnsafe(pc);
  if (!entry) {
    return;
  }
  if (entry->kind == GuestCodeEntry::Kind::kGearingUp ||
      entry->kind == GuestCodeEntry::Kind::kGearUpCancelled) {
    // As in LockForGearUpTranslation.
    SetInvocationCounterUnsafe(entry, kFarBelowThreshold);
  } else if (entry->kind == GuestCodeEntry::Kind::kLiteTranslated) {
    const int num_tries = std::clamp(entry->num_gear_checks - (kMaxGearChecks - 1), 0, 2);
    entry->num_gear_checks = kMaxGearChecks + num_tries;
    SetInvocationCounterUnsafe(entry, config::kGearCheckPeriod - (16 << num_tries));
  }
}

bool TranslationCache::IsGearUpDue(GuestAddr pc, GuestAddr return_hint) {
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  auto* entry = shard.LookupGuestCodeEntryUnsafe(pc);
  if (!entry || entry->kind != GuestCodeEntry::Kind::kLiteTranslated) {
    // LockForGearUpTranslation deals with it.
    return true;
  }
  // Only the lite state is writable here. LockForGearUpTranslation changes
  // the kind under this same mutex before the optimizer reads the sample.
  entry->return_hint = return_hint;
  const uint16_t age = GetSeconds() - entry->translation_time;
  if (age >= config::kSteadyRegionSeconds || entry->num_gear_checks + 1 >= kMaxGearChecks) {
    return true;
  }
  entry->num_gear_checks++;
  SetInvocationCounterUnsafe(entry, 0);
  return false;
}

uint16_t TranslationCache::GetSeconds() {
  timespec now;
  clock_gettime(CLOCK_MONOTONIC_COARSE, &now);
  return static_cast<uint16_t>(now.tv_sec);
}

void TranslationCache::SetTranslatedAndUnlock(GuestAddr pc,
                                              GuestCodeEntry* entry,
                                              uint32_t guest_size,
                                              GuestCodeEntry::Kind kind,
                                              HostCodePiece code) {
  CHECK(kind != GuestCodeEntry::Kind::kUnderProcessing);
  CHECK(kind != GuestCodeEntry::Kind::kGuestWrapped);
  CHECK(kind != GuestCodeEntry::Kind::kHostWrapped);
  CHECK(kind != GuestCodeEntry::Kind::kGearingUp);
  CHECK(kind != GuestCodeEntry::Kind::kGearUpCancelled);
  // Make sure host code is updated under the mutex, so that it's in sync with
  // the set of the translating regions (e.g as invalidation observes it).
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);

  // Only now it is known whether the region contains the code that was updated behind pc. If it is
  // not tracked anymore, it has been cancelled already.
  if (pc + guest_size > entry->updated_from && shard.UntrackTranslationUnsafe(pc)) {
    CancelTranslationUnsafe(entry);
  }

  // Might have been invalidated while translating.
  if (shard.UnlockIfCancelledUnsafe(pc, entry)) {
    return;
  }

  // Must be translating
  if (entry->kind != GuestCodeEntry::Kind::kGearingUp) {
    CHECK_EQ(entry->host_code->load(), kEntryTranslating);
    CHECK(entry->kind == GuestCodeEntry::Kind::kUnderProcessing);
  }

  // ATTENTION: all transitions from kEntryTranslating are protected by mutex!
  entry->host_code->store(code.code);

  CHECK_GT(guest_size, 0);
  // InvalidateEntriesBeingTranslatedUnsafe relies on it.
  CHECK_LE(guest_size, kMaxGuestRegionSize);
  entry->host_size = code.size;
  entry->guest_size = guest_size;
  entry->kind = kind;
  entry->num_gear_checks = 0;
  entry->translation_time = GetSeconds();
  shard.UpdateEmptyRangeUnsafe(pc, guest_size);

  CHECK(shard.UntrackTranslationUnsafe(pc));

  if (shard.max_guest_size < guest_size) {
    shard.max_guest_size = guest_size;
  }
}

GuestCodeEntry* TranslationCache::AddAndLockForWrapping(GuestAddr pc) {
  // This should be relatively rare, don't need a fast pass.
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);

  // ATTENTION: kEntryWrapping is a locked state, can return the entry.
  bool locked;
  auto* entry = shard.AddUnsafe(pc,
                                GetHostCodePtrForEntryUnsafe(pc),
                                {kEntryWrapping, 0},  // TODO(b/232598137): set true host_size?
                                1,                    // Non-zero size simplifies invalidation.
                                GuestCodeEntry::Kind::kUnderProcessing,
                                &locked);
  return locked ? entry : nullptr;
}

void TranslationCache::SetWrappedAndUnlock(GuestAddr pc,
                                           GuestCodeEntry* entry,
                                           bool is_host_func,
                                           HostCodePiece code) {
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);

  auto current = entry->host_code->load();

  // Might have been invalidated while wrapping.
  if (current == kEntryInvalidating) {
    // ATTENTION: all transitions from kEntryInvalidating are protected by mutex!
    entry->host_code->store(kEntryNotTranslated);
    shard.guest_entries.erase(pc);
    return;
  }

  // Must be wrapping.
  CHECK_EQ(current, kEntryWrapping);
  CHECK(entry->kind == GuestCodeEntry::Kind::kUnderProcessing);

  // ATTENTION: all transitions from kEntryWrapping are protected by mutex!
  entry->host_code->store(code.code);

  entry->host_size = code.size;
  entry->kind =
      is_host_func ? GuestCodeEntry::Kind::kHostWrapped : GuestCodeEntry::Kind::kGuestWrapped;
  // entry->guest_size remains from 'wrapping'.
  CHECK_EQ(entry->guest_size, 1);
}

bool TranslationCache::IsHostFunctionWrapped(GuestAddr pc) const {
  const Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  if (auto* entry = shard.LookupGuestCodeEntryUnsafe(pc)) {
    return entry->kind == GuestCodeEntry::Kind::kHostWrapped;
  }
  return false;
}

bool TranslationCache::IsTranslated(GuestAddr pc) const {
  if (PeekHostCode(pc) == kEntryNotTranslated) {
    return false;
  }
  const Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  auto* entry = shard.LookupGuestCodeEntryUnsafe(pc);
  return entry && (entry->kind == GuestCodeEntry::Kind::kLiteTranslated ||
                   entry->kind == GuestCodeEntry::Kind::kHeavyOptimized ||
                   entry->kind == GuestCodeEntry::Kind::kGearingUp ||
                   entry->kind == GuestCodeEntry::Kind::kGearUpCancelled);
}

// Guest instructions are aligned, but host functions wrapped at their own
// address need not be. Such a function shares its slot in address_map_ with all
// addresses that only differ in the unused low bits, and maybe with another
// wrapped function. From then on the slot holds kEntryExitGeneratedCode, so that
// all threads go through ExecuteGuest, which looks up the exact address.
std::atomic<HostCodeAddr>* TranslationCache::GetHostCodePtrForEntryUnsafe(GuestAddr pc) {
  Shard& shard = GetShard(pc);
  auto* slot = GetHostCodePtrWritable(pc);
  if (slot->load() != kEntryExitGeneratedCode) {
    const GuestAddr aligned_pc = AlignDown(pc, size_t{1} << num_unused_pc_bits());
    if (pc == aligned_pc) {
      return slot;
    }
    if (auto* entry = shard.LookupGuestCodeEntryUnsafe(aligned_pc)) {
      entry->host_code = NewForever<std::atomic<HostCodeAddr>>();
      entry->host_code->store(slot->load());
    }
    slot->store(kEntryExitGeneratedCode);
  }
  if (auto* entry = shard.LookupGuestCodeEntryUnsafe(pc)) {
    return entry->host_code;
  }
  // Initialized with the code of the new entry in AddUnsafe.
  return NewForever<std::atomic<HostCodeAddr>>();
}

HostCodeAddr TranslationCache::GetHostCodeFromSharedSlot(GuestAddr pc) const {
  const Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  auto* entry = shard.LookupGuestCodeEntryUnsafe(pc);
  if (!entry) {
    entry = shard.LookupGuestCodeEntryUnsafe(AlignDown(pc, size_t{1} << num_unused_pc_bits()));
  }
  return entry ? entry->host_code->load() : kEntryNotTranslated;
}

GuestCodeEntry* TranslationCache::Shard::AddUnsafe(GuestAddr pc,
                                                   std::atomic<HostCodeAddr>* host_code_ptr,
                                                   HostCodePiece host_code_piece,
                                                   uint32_t guest_size,
                                                   GuestCodeEntry::Kind kind,
                                                   bool* added) {
  auto [it, inserted] = guest_entries.emplace(
      std::pair{pc, GuestCodeEntry{host_code_ptr, host_code_piece.size, guest_size, kind, 0, 0, 0}});

  if (inserted) {
    UpdateEmptyRangeUnsafe(pc, guest_size);
    host_code_ptr->store(host_code_piece.code);
  }

  *added = inserted;
  return &it->second;
}

GuestCodeEntry* TranslationCache::ProfilerLookupGuestCodeEntryByGuestPC(GuestAddr pc) {
  Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  return shard.LookupGuestCodeEntryUnsafe(pc);
}

uint32_t TranslationCache::GetInvocationCounter(GuestAddr pc) const {
  const Shard& shard = GetShard(pc);
  std::lock_guard lock(shard.mutex);
  auto* entry = shard.LookupGuestCodeEntryUnsafe(pc);
  if (entry == nullptr) {
    return 0;
  }
  return entry->invocation_counter;
}

GuestCodeEntry* TranslationCache::Shard::LookupGuestCodeEntryUnsafe(GuestAddr pc) {
  auto it = guest_entries.find(pc);
  if (it != std::end(guest_entries)) {
    return &it->second;
  }

  return nullptr;
}

const GuestCodeEntry* TranslationCache::Shard::LookupGuestCodeEntryUnsafe(GuestAddr pc) const {
  return const_cast<Shard*>(this)->LookupGuestCodeEntryUnsafe(pc);
}

GuestAddr TranslationCache::SlowLookupGuestCodeEntryPCByHostPC(HostCode pc) {
  const auto pc_addr = AsHostCodeAddr(pc);

  for (Shard& shard : shards_) {
    std::lock_guard lock(shard.mutex);
    for (auto& it : shard.guest_entries) {
      auto* entry = &it.second;
      auto host_code = entry->host_code->load();
      // region digitalis
      // if (host_code <= pc_addr && pc_addr < host_code + entry->host_size) {
      const uint64_t end = static_cast<uint64_t>(host_code) + entry->host_size;
      if (host_code <= pc_addr && pc_addr < end) {
        // endregion
        return it.first;
      }
    }
  }
  return 0;
}

void TranslationCache::Shard::UpdateEmptyRangeUnsafe(GuestAddr pc, uint32_t guest_size) {
  if (pc < empty_end && pc + guest_size > empty_start) {
    empty_end = empty_start;
  }
}

// Cancels the translations in progress that overlap with the range. Leaves a note for those that may
// turn out to.
void TranslationCache::Shard::InvalidateEntriesBeingTranslatedUnsafe(GuestAddr start,
                                                                     GuestAddr end) {
  // Returns true if the translation is cancelled and must not be tracked anymore.
  auto update = [start](GuestAddr pc, GuestCodeEntry* entry) {
    // While gearing up, guest_size is that of the existing translation, which InvalidateGuestRange
    // is about to drop if it overlaps.
    if (pc + entry->guest_size <= start) {
      entry->updated_from = std::min(entry->updated_from, start);
      return false;
    }
    CancelTranslationUnsafe(entry);
    return true;
  };
  // Same half-open range as the map below, including addresses near zero.
  if (translating_entry && translating_pc < end &&
      (start < kMaxGuestRegionSize || translating_pc > start - kMaxGuestRegionSize) &&
      update(translating_pc, translating_entry)) {
    translating_entry = nullptr;
  }
  auto it = start < kMaxGuestRegionSize ? translating.begin()
                                        : translating.upper_bound(start - kMaxGuestRegionSize);
  while (it != translating.end() && it->first < end) {
    it = update(it->first, it->second) ? translating.erase(it) : std::next(it);
  }
}

bool TranslationCache::InvalidateGuestRange(GuestAddr start, GuestAddr end) {
  // Regions that start in the block before may extend into the range.
  const GuestAddr first_block =
      (start - std::min<GuestAddr>(start, kMaxGuestRegionSize)) / kShardBlockSize;
  const GuestAddr num_blocks = std::max(start, end - 1) / kShardBlockSize - first_block + 1;
  if (num_blocks == 1) {  // Guest code clears the instruction cache line by line.
    return GetShard(start).InvalidateGuestRange(start, end);
  }
  bool invalidated_executable = false;
  for (size_t i = 0; i < std::min<GuestAddr>(num_blocks, kNumShards); i++) {
    Shard& shard =
        num_blocks < kNumShards ? GetShard((first_block + i) * kShardBlockSize) : shards_[i];
    invalidated_executable |= shard.InvalidateGuestRange(start, end);
  }
  return invalidated_executable;
}

bool TranslationCache::Shard::InvalidateGuestRange(GuestAddr start, GuestAddr end) {
  std::lock_guard lock(mutex);

  InvalidateEntriesBeingTranslatedUnsafe(start, end);

  if (start >= empty_start && end <= empty_end) {
    return false;
  }

  std::map<GuestAddr, GuestCodeEntry>::iterator first;
  if (start <= max_guest_size) {
    first = guest_entries.begin();
  } else {
    first = guest_entries.upper_bound(start - max_guest_size);
  }

  // Tracks whether we invalidated any entry that a running thread might still be
  // executing (already-translated or being-wrapped). Only then must the caller
  // flush the guest code cache; a range with no such entry (e.g. freshly-written
  // code not yet translated) lets the caller skip that very expensive step.
  bool invalidated_executable = false;

  while (first != guest_entries.end()) {
    auto curr = first++;
    auto guest_pc = curr->first;
    GuestCodeEntry* entry = &curr->second;

    CHECK_GT(entry->guest_size, 0);
    if (guest_pc + entry->guest_size <= start) {
      continue;
    }
    if (guest_pc >= end) {
      first = curr;
      break;
    }

    HostCodeAddr current = entry->host_code->load();

    if (current == kEntryInvalidating) {
      // Translating but invalidated entry is handled in SetTranslatedAndUnlock.
    } else if (current == kEntryWrapping) {
      // The wrapping range is known in advance, so the in-flight
      // translation trackers do not include this entry.
      entry->host_code->store(kEntryInvalidating);
      invalidated_executable = true;
      // Wrapping but invalidated entry is handled in SetWrappedAndUnlock.
    } else if (entry->kind == GuestCodeEntry::Kind::kGearUpCancelled) {
      // Another thread holds on to the entry, and still has to call
      // SetTranslatedAndUnlock.
      entry->host_code->store(kEntryInvalidating);
      invalidated_executable = true;
    } else {
      entry->host_code->store(kEntryNotTranslated);
      guest_entries.erase(curr);
      invalidated_executable = true;
    }
  }
  if (!invalidated_executable) {
    // Entries that are being invalidated may be in there. Nobody has to invalidate them again.
    empty_start = start;
    empty_end = first == guest_entries.end() ? ~GuestAddr{0} : first->first;
  }
  return invalidated_executable;
}

void TranslationCache::UnlockAfterFork(bool in_child) {
  address_map_.UnlockAfterFork();
  for (Shard& shard : shards_) {
    if (in_child) {
      // The threads which locked these entries do not exist here.
      for (auto it = shard.guest_entries.begin(); it != shard.guest_entries.end();) {
        auto curr = it++;
        GuestCodeEntry* entry = &curr->second;
        const bool gearing_up = entry->kind == GuestCodeEntry::Kind::kGearingUp ||
                                entry->kind == GuestCodeEntry::Kind::kGearUpCancelled;
        if (gearing_up && entry->host_code->load() != kEntryInvalidating) {
          entry->kind = GuestCodeEntry::Kind::kLiteTranslated;
          SetInvocationCounterUnsafe(entry, 0);
        } else if (gearing_up || entry->kind == GuestCodeEntry::Kind::kUnderProcessing) {
          entry->host_code->store(kEntryNotTranslated);
          shard.guest_entries.erase(curr);
        }
      }
      shard.translating_entry = nullptr;
      shard.translating.clear();
    }
    shard.mutex.unlock();
  }
}

void TranslationCache::TriggerGearShift(GuestAddr target, size_t range) {
  GuestAddr start = (target > range) ? target - range : kNullGuestAddr;

  for (Shard& shard : shards_) {
    std::lock_guard lock(shard.mutex);
    for (auto it = shard.guest_entries.lower_bound(start); it != shard.guest_entries.end(); ++it) {
      auto& [guest_pc, entry] = *it;
      CHECK_GT(entry.guest_size, 0);
      if ((guest_pc > target) && ((guest_pc - target) > range)) {
        break;
      }
      if (entry.kind == GuestCodeEntry::Kind::kLiteTranslated) {
        entry.num_gear_checks = kMaxGearChecks;
        SetInvocationCounterUnsafe(&entry, config::kGearSwitchThreshold);
      }
    }
  }
}

}  // namespace berberis
