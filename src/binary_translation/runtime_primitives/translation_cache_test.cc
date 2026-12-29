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

#include "gtest/gtest.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>  // chrono_literals::operator""ms
#include <initializer_list>
#include <memory>
#include <random>
#include <string>
#include <thread>  // this_thread::sleep_for
#include <vector>

#include "berberis/base/config.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_library/runtime_library.h"  // kEntry*
#include "berberis/runtime_primitives/checks.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

namespace {

using std::chrono_literals::operator""ms;
// A test guest pc that is valid in both 32bit and 64bit modes.
constexpr GuestAddr kGuestPC = 0x1234'5678;

// region digitalis
TEST(TranslationCacheTest, HostRangeEndingAt4GiBDoesNotWrap) {
  TranslationCache tc;
  constexpr HostCodeAddr kStart = 0xfffff000u;
  GuestCodeEntry* entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_NE(entry, nullptr);
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 4, GuestCodeEntry::Kind::kSpecialHandler, {kStart, 4096});
  EXPECT_EQ(tc.SlowLookupGuestCodeEntryPCByHostPC(AsHostCode(kStart)), kGuestPC);
  EXPECT_EQ(tc.SlowLookupGuestCodeEntryPCByHostPC(AsHostCode(HostCodeAddr{0xfffffff0u})), kGuestPC);
  EXPECT_EQ(tc.SlowLookupGuestCodeEntryPCByHostPC(AsHostCode(kStart - 1)), 0u);
  EXPECT_EQ(tc.SlowLookupGuestCodeEntryPCByHostPC(AsHostCode(HostCodeAddr{0})), 0u);
}
// endregion

TEST(TranslationCacheTest, DefaultNotTranslated) {
  TranslationCache tc;

  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNotTranslated);
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC + 1024)->load(), kEntryNotTranslated);
  EXPECT_EQ(tc.GetInvocationCounter(kGuestPC), 0U);
}

TEST(TranslationCacheTest, PeekUntranslatedDoesNotAllocate) {
  TranslationCache tc;

  // Low addresses all use child 0, for both widths of the guest address.
  constexpr GuestAddr kPc = 0x100;
  const auto* const main_table = tc.main_table_ptr();
  auto* const default_child = main_table[0].load();
  for (GuestAddr offset = 0; offset < 64; offset += 4) {
    EXPECT_EQ(tc.PeekHostCode(kPc + offset), kEntryNotTranslated);
    EXPECT_EQ(tc.GetHostCodePtrIfAllocated(kPc + offset), nullptr);
    EXPECT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(kPc + offset));
  }
  EXPECT_EQ(main_table[0].load(), default_child);

  // The ordinary pointer lookup must allocate a stable writable child.
  // This proves the pointer identity above detects an unwanted allocation.
  EXPECT_EQ(tc.GetHostCodePtr(kPc)->load(), kEntryNotTranslated);
  EXPECT_NE(main_table[0].load(), default_child);
  EXPECT_EQ(tc.PeekHostCode(kPc), kEntryNotTranslated);
  const auto* slot = tc.GetHostCodePtrIfAllocated(kPc);
  ASSERT_NE(slot, nullptr);
  EXPECT_EQ(slot, tc.GetHostCodePtr(kPc));
  ASSERT_TRUE(tc.SetStop(kPc));
  EXPECT_EQ(slot->load(), kEntryStop);
  tc.TestingClearStop(kPc);
  EXPECT_EQ(slot->load(), kEntryNotTranslated);
}

TEST(TranslationCacheTest, PeekStop) {
  TranslationCache tc;
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryNotTranslated);
  ASSERT_TRUE(tc.SetStop(kGuestPC));
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryStop);
  tc.TestingClearStop(kGuestPC);
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryNotTranslated);
}

TEST(TranslationCacheTest, UpdateInvocationCounter) {
  TranslationCache tc;

  // Create entry
  GuestCodeEntry* entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  EXPECT_EQ(entry->invocation_counter, 0U);
  entry->invocation_counter = 42;
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 1, GuestCodeEntry::Kind::kSpecialHandler, {kEntryNoExec, 0});

  EXPECT_EQ(tc.GetInvocationCounter(kGuestPC), 42U);
}

TEST(TranslationCacheTest, AddAndLockForTranslation) {
  TranslationCache tc;

  // Cannot lock if counter is below the threshold, but entry is created anyway.
  ASSERT_FALSE(tc.AddAndLockForTranslation(kGuestPC, 1));
  GuestCodeEntry* entry = tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC);
  ASSERT_TRUE(entry);
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNotTranslated);
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kInterpreted);
  EXPECT_EQ(tc.GetInvocationCounter(kGuestPC), 1U);

  // Lock when counter is equal or above the threshold.
  entry = tc.AddAndLockForTranslation(kGuestPC, 1);
  ASSERT_TRUE(entry);
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryTranslating);
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kUnderProcessing);
  EXPECT_EQ(tc.GetInvocationCounter(kGuestPC), 1U);

  // Cannot lock locked.
  ASSERT_FALSE(tc.AddAndLockForTranslation(kGuestPC, 0));

  // Unlock.
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 1, GuestCodeEntry::Kind::kSpecialHandler, {kEntryNoExec, 0});
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNoExec);
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kSpecialHandler);

  // Cannot lock translated.
  ASSERT_FALSE(tc.AddAndLockForTranslation(kGuestPC, 0));
}

constexpr bool kWrappedHostFunc = true;

TEST(TranslationCacheTest, AddAndLockForWrapping) {
  TranslationCache tc;

  // Add and lock nonexistent.
  GuestCodeEntry* entry = tc.AddAndLockForWrapping(kGuestPC);
  ASSERT_TRUE(entry);
  ASSERT_EQ(kEntryWrapping, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kUnderProcessing);

  // Cannot lock locked.
  ASSERT_FALSE(tc.AddAndLockForWrapping(kGuestPC));

  // Unlock.
  tc.SetWrappedAndUnlock(kGuestPC, entry, kWrappedHostFunc, {kEntryNoExec, 0});
  ASSERT_EQ(kEntryNoExec, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kHostWrapped);

  // Cannot lock wrapped.
  ASSERT_FALSE(tc.AddAndLockForWrapping(kGuestPC));

  // Cannot lock not translated but already interpreted.
  ASSERT_FALSE(tc.AddAndLockForTranslation(kGuestPC + 64, 1));
  entry = tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC + 64);
  ASSERT_TRUE(entry);
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kInterpreted);
  ASSERT_FALSE(tc.AddAndLockForWrapping(kGuestPC + 64));
}

HostCodeAddr kHostCodeStub = AsHostCodeAddr(AsHostCode(0xdead'beef));

// As in ExecuteGuest, resolve a shared slot by exact PC. A neighbour can
// move entry->host_code under the shard lock even while this entry is busy.
HostCodeAddr ReadHostCodeForPc(const TranslationCache* tc, GuestAddr pc) {
  auto code = tc->PeekHostCode(pc);
  return code == kEntryExitGeneratedCode ? tc->GetHostCodeFromSharedSlot(pc) : code;
}

void TestWrappingWorker(TranslationCache* tc, GuestAddr pc) {
  while (true) {
    GuestCodeEntry* entry = tc->AddAndLockForWrapping(pc);
    if (entry) {
      EXPECT_EQ(ReadHostCodeForPc(tc, pc), kEntryWrapping);
      EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kUnderProcessing);
      // Give other threads some time to run the loop. Typical test
      // time is 1 ms, make sleep order of magnitude longer - 10ms.
      std::this_thread::sleep_for(10ms);
      tc->SetWrappedAndUnlock(pc, entry, kWrappedHostFunc, {kHostCodeStub, 0});
      EXPECT_EQ(ReadHostCodeForPc(tc, pc), kHostCodeStub);
      EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kHostWrapped);
      return;
    }

    auto host_code = ReadHostCodeForPc(tc, pc);

    // Warning: the order of comparisons here is
    // important since code can change in between.
    if (host_code == kEntryWrapping) {
      continue;
    }

    EXPECT_EQ(host_code, kHostCodeStub);
    break;
  }

  return;
}

void TestTranslationWorker(TranslationCache* tc, GuestAddr pc) {
  while (true) {
    GuestCodeEntry* entry = tc->AddAndLockForTranslation(pc, 0);
    if (entry) {
      EXPECT_EQ(ReadHostCodeForPc(tc, pc), kEntryTranslating);
      EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kUnderProcessing);
      // Give other threads some time to run the loop. Typical test
      // time is 1 ms, make sleep order of magnitude longer - 10ms.
      std::this_thread::sleep_for(10ms);
      tc->SetTranslatedAndUnlock(
          pc, entry, 1, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 0});
      EXPECT_EQ(ReadHostCodeForPc(tc, pc), kHostCodeStub);
      return;
    }

    auto host_code = ReadHostCodeForPc(tc, pc);
    if (host_code == kEntryTranslating) {
      continue;
    }
    EXPECT_EQ(host_code, kHostCodeStub);
    break;
  }

  return;
}

template <void(WorkerFunc)(TranslationCache*, GuestAddr)>
void TranslationCacheTestRunThreads() {
  TranslationCache tc;
  constexpr uint32_t kNumThreads = 16;
  std::array<std::thread, kNumThreads> threads;

  // First test situation, when every thread has its own pc.
  for (uint32_t i = 0; i < kNumThreads; i++) {
    threads[i] = std::thread(WorkerFunc, &tc, i);
  }

  for (auto& thread : threads) {
    thread.join();
  }

  // Now introduce heavy contention.
  for (auto& thread : threads) {
    thread = std::thread(WorkerFunc, &tc, kGuestPC);
  }

  for (auto& thread : threads) {
    thread.join();
  }
}

TEST(TranslationCacheTest, InvalidateNotTranslated) {
  TranslationCache tc;

  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());

  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 1);

  // Not translated stays not translated
  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC));
}

TEST(TranslationCacheTest, InvalidateTranslated) {
  TranslationCache tc;

  GuestCodeEntry* entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  ASSERT_EQ(kEntryTranslating, tc.GetHostCodePtr(kGuestPC)->load());

  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 1, GuestCodeEntry::Kind::kHeavyOptimized, {kHostCodeStub, 4});
  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC)->load());

  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 1);

  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC));
}

TEST(TranslationCacheTest, InvalidateTranslating) {
  TranslationCache tc;

  GuestCodeEntry* entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  ASSERT_EQ(kEntryTranslating, tc.GetHostCodePtr(kGuestPC)->load());

  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 1);
  ASSERT_EQ(kEntryInvalidating, tc.GetHostCodePtr(kGuestPC)->load());
  entry = tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC);
  ASSERT_TRUE(entry);
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kUnderProcessing);

  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 1, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 4});
  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC));
}

TEST(TranslationCacheTest, InvalidateTranslatingOutOfRange) {
  TranslationCache tc;

  GuestCodeEntry* entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  ASSERT_EQ(kEntryTranslating, tc.GetHostCodePtr(kGuestPC)->load());

  // The translated region cannot overlap with these.
  tc.InvalidateGuestRange(kGuestPC - 100, kGuestPC);
  tc.InvalidateGuestRange(kGuestPC + kMaxGuestRegionSize, kGuestPC + kMaxGuestRegionSize + 100);
  ASSERT_EQ(kEntryTranslating, tc.GetHostCodePtr(kGuestPC)->load());

  // Invalidate ranges that do *not* contain translating address.
  // The translated region is only known after translation, and it might overlap with these.
  tc.InvalidateGuestRange(kGuestPC + 8, kGuestPC + 12);
  tc.InvalidateGuestRange(kGuestPC + kMaxGuestRegionSize - 1, kGuestPC + kMaxGuestRegionSize);
  ASSERT_EQ(kEntryTranslating, tc.GetHostCodePtr(kGuestPC)->load());

  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 9, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 4});
  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC));

  // It does not. An earlier attempt does not matter.
  entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  tc.InvalidateGuestRange(kGuestPC + 12, kGuestPC + 16);
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 12, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 4});
  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC)->load());
  // From now on the region is known.
  ASSERT_FALSE(tc.InvalidateGuestRange(kGuestPC + 12, kGuestPC + 16));
  ASSERT_TRUE(tc.InvalidateGuestRange(kGuestPC + 8, kGuestPC + 12));
}

bool Translate(TranslationCache* tc, GuestAddr pc, uint32_t size, HostCodeAddr host_code) {
  GuestCodeEntry* entry = tc->AddAndLockForTranslation(pc, 0);
  if (!entry) {
    return false;
  }
  tc->SetTranslatedAndUnlock(
      pc, entry, size, GuestCodeEntry::Kind::kSpecialHandler, {host_code, 4});
  return true;
}

// First behind the start, then at the start: the second update cancels it, nothing is left to do for
// the first one.
TEST(TranslationCacheTest, InvalidateTranslatingTwice) {
  TranslationCache tc;
  GuestCodeEntry* entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  tc.InvalidateGuestRange(kGuestPC + 4, kGuestPC + 8);
  ASSERT_EQ(kEntryTranslating, tc.GetHostCodePtr(kGuestPC)->load());
  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4);
  ASSERT_EQ(kEntryInvalidating, tc.GetHostCodePtr(kGuestPC)->load());
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 8, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 4});
  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());

  // The same while gearing up.
  ASSERT_TRUE(Translate(&tc, kGuestPC, 4, kHostCodeStub));
  tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC)->kind = GuestCodeEntry::Kind::kLiteTranslated;
  entry = tc.LockForGearUpTranslation(kGuestPC);
  ASSERT_TRUE(entry);
  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC + 4, kGuestPC + 8));
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kGearingUp);
  EXPECT_TRUE(tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4));
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 8, GuestCodeEntry::Kind::kHeavyOptimized, {kEntryNoExec, 0});
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNotTranslated);
  EXPECT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC));
}

TEST(TranslationCacheTest, InvalidateOneOfTranslating) {
  TranslationCache tc;
  const GuestAddr pcs[] = {kGuestPC, kGuestPC + kMaxGuestRegionSize, kGuestPC + 8 * kMaxGuestRegionSize};
  GuestCodeEntry* entries[3];
  for (size_t i = 0; i < 3; i++) {
    entries[i] = tc.AddAndLockForTranslation(pcs[i], 0);
    ASSERT_TRUE(entries[i]);
  }

  tc.InvalidateGuestRange(pcs[1], pcs[1] + 4);
  EXPECT_EQ(tc.GetHostCodePtr(pcs[0])->load(), kEntryTranslating);
  EXPECT_EQ(tc.GetHostCodePtr(pcs[1])->load(), kEntryInvalidating);
  EXPECT_EQ(tc.GetHostCodePtr(pcs[2])->load(), kEntryTranslating);

  for (size_t i = 0; i < 3; i++) {
    tc.SetTranslatedAndUnlock(
        pcs[i], entries[i], 4, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 4});
    EXPECT_EQ(tc.GetHostCodePtr(pcs[i])->load(), i == 1 ? kEntryNotTranslated : kHostCodeStub);
  }
}

TEST(TranslationCacheTest, PeekTranslationAndInvalidation) {
  TranslationCache tc;
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryNotTranslated);
  auto* entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryTranslating);
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 4, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 4});
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kHostCodeStub);
  EXPECT_TRUE(tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4));
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryNotTranslated);

  entry = tc.AddAndLockForTranslation(kGuestPC, 0);
  ASSERT_TRUE(entry);
  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4);
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryInvalidating);
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 4, GuestCodeEntry::Kind::kSpecialHandler, {kHostCodeStub, 4});
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryNotTranslated);
}

TEST(TranslationCacheTest, PeekConcurrentPublication) {
  TranslationCache tc;
  constexpr GuestAddr kPc = 0x100;
  std::atomic<bool> ready{false};
  std::atomic<bool> done{false};
  std::atomic<bool> bad{false};

  std::thread reader([&] {
    bad.store(tc.PeekHostCode(kPc) != kEntryNotTranslated);
    ready.store(true);
    while (!done.load()) {
      const auto code = tc.PeekHostCode(kPc);
      if (code != kEntryNotTranslated && code != kEntryTranslating && code != kHostCodeStub) {
        bad.store(true);
      }
    }
    if (tc.PeekHostCode(kPc) != kHostCodeStub) {
      bad.store(true);
    }
  });

  while (!ready.load()) {
    std::this_thread::yield();
  }
  // Only this thread modifies entries. Repeated publication and
  // invalidation are concurrent with the read-only table lookup.
  bool translated = true;
  for (int i = 0; i < 64; ++i) {
    if (!Translate(&tc, kPc, 4, kHostCodeStub)) {
      translated = false;
      break;
    }
    if (!tc.InvalidateGuestRange(kPc, kPc + 4)) {
      translated = false;
      break;
    }
  }
  // Publish a final known value before signalling the reader to stop.
  translated = Translate(&tc, kPc, 4, kHostCodeStub) && translated;
  done.store(true);
  reader.join();
  EXPECT_TRUE(translated);
  EXPECT_FALSE(bad.load());
}

TEST(TranslationCacheTest, InvalidateInFlightAtRangeBoundaries) {
  // Exercise both the inline slot and the ordered fallback at each boundary.
  for (bool reverse : {false, true}) {
    for (bool near_zero : {false, true}) {
      TranslationCache tc;
      GuestCodeEntry* entries[2];
      for (int i = 0; i < 2; ++i) {
        const int idx = reverse ? 1 - i : i;
        entries[idx] = tc.AddAndLockForTranslation(idx * 4, 0);
        ASSERT_NE(entries[idx], nullptr);
      }
      // A PC at the exclusive end cannot overlap. Neither can a PC
      // exactly kMaxGuestRegionSize bytes below the invalidated range,
      // even if its region is as large as possible.
      if (near_zero) {
        tc.InvalidateGuestRange(1, 4);
      } else {
        tc.InvalidateGuestRange(kMaxGuestRegionSize, kMaxGuestRegionSize + 1);
      }
      for (int i = 0; i < 2; ++i) {
        const bool canceled = (i == 0) == near_zero;
        const GuestAddr pc = i * 4;
        // The update is behind the start of both. The size decides.
        EXPECT_EQ(tc.PeekHostCode(pc), kEntryTranslating);
        tc.SetTranslatedAndUnlock(pc,
                                  entries[i],
                                  near_zero ? 4 : kMaxGuestRegionSize,
                                  GuestCodeEntry::Kind::kLiteTranslated,
                                  {kHostCodeStub, 4});
        EXPECT_EQ(tc.PeekHostCode(pc), canceled ? kEntryNotTranslated : kHostCodeStub);
      }
    }
  }
}

TEST(TranslationCacheTest, ReuseTrackingSlotAcrossInvalidationAndGearUp) {
  TranslationCache tc;
  constexpr GuestAddr kOther = kGuestPC + 64;
  using Kind = GuestCodeEntry::Kind;
  for (int i = 0; i < 4; ++i) {
    // Two overlapping lifetimes in one shard. Cancel only the lower PC.
    auto* a = tc.AddAndLockForTranslation(kGuestPC, 0);
    auto* b = tc.AddAndLockForTranslation(kOther, 0);
    ASSERT_NE(a, nullptr);
    ASSERT_NE(b, nullptr);
    tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4);
    tc.SetTranslatedAndUnlock(kGuestPC, a, 4, Kind::kLiteTranslated, {kHostCodeStub, 4});
    tc.SetTranslatedAndUnlock(kOther, b, 4, Kind::kLiteTranslated, {kHostCodeStub, 4});
    EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryNotTranslated);
    EXPECT_EQ(tc.PeekHostCode(kOther), kHostCodeStub);

    auto* hot = tc.LockForGearUpTranslation(kOther);
    ASSERT_NE(hot, nullptr);
    tc.AbandonGearUp(kOther, hot);
    EXPECT_EQ(tc.PeekHostCode(kOther), kHostCodeStub);
    // Reuse the slot for a different PC before replacing the old entry.
    ASSERT_TRUE(Translate(&tc, kGuestPC, 4, kHostCodeStub));
    tc.InvalidateGuestRange(kGuestPC, kOther + 4);
    EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryNotTranslated);
    EXPECT_EQ(tc.PeekHostCode(kOther), kEntryNotTranslated);
  }
}

TEST(TranslationCacheTest, LockForGearUpTranslation) {
  TranslationCache tc;

  // Cannot lock if not yet added.
  ASSERT_FALSE(tc.LockForGearUpTranslation(kGuestPC));

  ASSERT_TRUE(Translate(&tc, kGuestPC + 0, 1, kHostCodeStub));
  GuestCodeEntry* entry = tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC);
  ASSERT_TRUE(entry);
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kSpecialHandler);

  // Cannot lock if kind is not kLiteTranslated.
  ASSERT_FALSE(tc.LockForGearUpTranslation(kGuestPC));

  entry->kind = GuestCodeEntry::Kind::kLiteTranslated;

  // The existing translation stays in use.
  entry = tc.LockForGearUpTranslation(kGuestPC);
  ASSERT_TRUE(entry);
  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kGearingUp);
  // The comparison in the lite translation is signed.
  EXPECT_LT(static_cast<int32_t>(entry->invocation_counter), 0);

  // Another thread runs it, reaches the threshold as well and must not get stuck.
  entry->invocation_counter = config::kGearSwitchThreshold + 1;
  ASSERT_FALSE(tc.LockForGearUpTranslation(kGuestPC));
  EXPECT_LT(static_cast<int32_t>(entry->invocation_counter), 0);
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kGearingUp);

  // Unlock.
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 1, GuestCodeEntry::Kind::kHeavyOptimized, {kEntryNoExec, 0});
  ASSERT_EQ(kEntryNoExec, tc.GetHostCodePtr(kGuestPC)->load());
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kHeavyOptimized);

  // Cannot lock translated.
  ASSERT_FALSE(tc.AddAndLockForTranslation(kGuestPC, 0));
}

TEST(TranslationCacheTest, InvalidateGearingUp) {
  TranslationCache tc;
  ASSERT_TRUE(Translate(&tc, kGuestPC, 8, kHostCodeStub));
  tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC)->kind = GuestCodeEntry::Kind::kLiteTranslated;
  GuestCodeEntry* entry = tc.LockForGearUpTranslation(kGuestPC);
  ASSERT_TRUE(entry);

  // The update overlaps with the lite translation. Threads must leave it.
  EXPECT_TRUE(tc.InvalidateGuestRange(kGuestPC + 4, kGuestPC + 5));
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryInvalidating);
  EXPECT_FALSE(tc.LockForGearUpTranslation(kGuestPC));
  EXPECT_FALSE(tc.AddAndLockForTranslation(kGuestPC, 0));
  // Nothing is left to invalidate.
  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC, kGuestPC + 8));

  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 8, GuestCodeEntry::Kind::kHeavyOptimized, {kEntryNoExec, 0});
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNotTranslated);
  EXPECT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC));
}

TEST(TranslationCacheTest, InvalidateGearingUpOutOfRange) {
  TranslationCache tc;
  ASSERT_TRUE(Translate(&tc, kGuestPC, 8, kHostCodeStub));
  tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC)->kind = GuestCodeEntry::Kind::kLiteTranslated;
  GuestCodeEntry* entry = tc.LockForGearUpTranslation(kGuestPC);
  ASSERT_TRUE(entry);

  // Neither translation can overlap with these.
  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC - 4, kGuestPC));
  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC + kMaxGuestRegionSize,
                                       kGuestPC + kMaxGuestRegionSize + 4));
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kGearingUp);

  // Only the new translation might overlap with the update.
  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC + 8, kGuestPC + 9));
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kGearingUp);
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kHostCodeStub);
  // Still locked.
  EXPECT_FALSE(tc.LockForGearUpTranslation(kGuestPC));

  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 16, GuestCodeEntry::Kind::kHeavyOptimized, {kEntryNoExec, 0});
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kHostCodeStub);
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kLiteTranslated);
  EXPECT_EQ(entry->guest_size, 8u);
  EXPECT_EQ(entry->invocation_counter, 0u);

  // The next attempt succeeds: this update is behind the new translation, too.
  ASSERT_EQ(tc.LockForGearUpTranslation(kGuestPC), entry);
  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC + 16, kGuestPC + 20));
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 16, GuestCodeEntry::Kind::kHeavyOptimized, {kEntryNoExec, 0});
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNoExec);
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kHeavyOptimized);
  EXPECT_EQ(entry->guest_size, 16u);
}

TEST(TranslationCacheTest, InvalidateRange) {
  TranslationCache tc;

  // The distance of instructions, which have slots of their own for any guest.
  ASSERT_TRUE(Translate(&tc, kGuestPC + 0, 1, kHostCodeStub));
  ASSERT_TRUE(Translate(&tc, kGuestPC + 4, 1, kHostCodeStub));
  ASSERT_TRUE(Translate(&tc, kGuestPC + 8, 1, kHostCodeStub));

  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC + 0)->load());
  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC + 4)->load());
  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC + 8)->load());

  tc.InvalidateGuestRange(kGuestPC + 4, kGuestPC + 5);

  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC + 0)->load());
  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC + 4)->load());
  ASSERT_EQ(kHostCodeStub, tc.GetHostCodePtr(kGuestPC + 8)->load());
}

// A range that was empty is not any more when a region grows into it.
TEST(TranslationCacheTest, InvalidateRangeAfterGearUp) {
  TranslationCache tc;
  ASSERT_TRUE(Translate(&tc, kGuestPC, 8, kHostCodeStub));
  tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC)->kind = GuestCodeEntry::Kind::kLiteTranslated;
  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC + 8, kGuestPC + 12));

  GuestCodeEntry* entry = tc.LockForGearUpTranslation(kGuestPC);
  ASSERT_TRUE(entry);
  tc.SetTranslatedAndUnlock(
      kGuestPC, entry, 16, GuestCodeEntry::Kind::kHeavyOptimized, {kEntryNoExec, 0});
  EXPECT_TRUE(tc.InvalidateGuestRange(kGuestPC + 8, kGuestPC + 12));
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNotTranslated);
}

// Random operations, compared with a plain list of what is translated.
void TestInvalidateRandomRanges(GuestAddr start) {
  constexpr uint32_t kSlots = 64;
  constexpr uint32_t kMaxSlotsPerRegion = 9;
  struct Region {
    enum State { kNone, kLite, kGearingUp, kTranslating } state = kNone;
    bool cancelled = false;  // Of a translation in progress.
    uint32_t updated = ~0u;  // The first slot behind it that was updated meanwhile.
    bool alive = false;      // The lite translation while gearing up.
    uint32_t size = 0;
    GuestCodeEntry* entry = nullptr;
  };
  TranslationCache tc;
  Region regions[kSlots];
  auto pc = [start](uint32_t slot) { return start + slot * 4; };
  std::mt19937 rng(7);
  auto finish = [&](uint32_t slot, uint32_t size) {
    Region& r = regions[slot];
    const bool gear_up = r.state == Region::kGearingUp;
    r.cancelled |= slot + size > r.updated;
    // Optimized regions count as lite ones here, so that they can be optimized again.
    tc.SetTranslatedAndUnlock(
        pc(slot), r.entry, size * 4, GuestCodeEntry::Kind::kLiteTranslated, {kHostCodeStub, 4});
    if (!r.cancelled) {
      r.size = size;
      r.state = Region::kLite;
    } else {
      r.state = gear_up && r.alive ? Region::kLite : Region::kNone;
    }
    r.cancelled = false;
    r.updated = ~0u;
  };

  static_assert(kSlots * 4 <= 4096);  // All regions are closer than kMaxGuestRegionSize.
  uint32_t next = 0;
  for (int i = 0; i < 200000; i++) {
    const uint32_t slot = rng() % kSlots;
    const uint32_t size = 1 + rng() % kMaxSlotsPerRegion;
    Region& r = regions[slot];
    switch (rng() % 8) {
      case 0:
      case 1:
      case 2:
        if (r.state == Region::kNone) {
          r.entry = tc.AddAndLockForTranslation(pc(slot), 0);
          ASSERT_TRUE(r.entry);
          r.state = Region::kTranslating;
        } else if (r.state == Region::kLite) {
          r.entry = tc.LockForGearUpTranslation(pc(slot));
          ASSERT_TRUE(r.entry);
          r.state = Region::kGearingUp;
          r.alive = true;
        }
        break;
      case 3:
      case 4:
      case 5:
        if (r.state == Region::kTranslating || r.state == Region::kGearingUp) {
          finish(slot, size);
        }
        break;
      default: {
        // Mostly step through the area, as guest code does, but also go back a little.
        const uint32_t step = rng() % 8;
        const uint32_t first = step == 0 ? slot : (next + (step == 1 ? kSlots - 2 : 0)) % kSlots;
        next = first + 1;
        bool expected = false;
        for (uint32_t s = 0; s < kSlots; s++) {
          Region& other = regions[s];
          if (other.state == Region::kTranslating || other.state == Region::kGearingUp) {
            other.cancelled |= s == first;
            if (s < first) {
              other.updated = std::min(other.updated, first);
            }
          }
          const bool translated = other.state == Region::kLite ||
                                  (other.state == Region::kGearingUp && other.alive);
          if (translated && s <= first && s + other.size > first) {
            expected = true;
            other.alive = false;
            other.cancelled |= other.state == Region::kGearingUp;
            if (other.state == Region::kLite) {
              other.state = Region::kNone;
            }
          }
        }
        ASSERT_EQ(tc.InvalidateGuestRange(pc(first), pc(first + 1)), expected) << i;
      }
    }
    const HostCodeAddr code = tc.GetHostCodePtr(pc(slot))->load();
    const bool translated =
        r.state == Region::kLite || (r.state == Region::kGearingUp && r.alive);
    ASSERT_EQ(code == kHostCodeStub, translated) << i;
  }
}

// TranslationCache::kShardBlockSize.
constexpr GuestAddr kBlockSize = 256 * 1024;

TEST(TranslationCacheTest, InvalidateRandomRanges) {
  TestInvalidateRandomRanges(kGuestPC);
}

TEST(TranslationCacheTest, InvalidateRandomRangesAcrossBlocks) {
  TestInvalidateRandomRanges(5 * kBlockSize - 32 * 4);
}

TEST(TranslationCacheTest, InvalidateManyBlocks) {
  constexpr size_t kNumBlocks = 40;
  for (size_t num : {1, 2, 15, 16, 17, 33}) {
    auto pc = [num](size_t i) { return (num * 13 + i) * kBlockSize + 128; };
    TranslationCache tc;
    for (size_t i = 0; i < kNumBlocks; i++) {
      ASSERT_TRUE(Translate(&tc, pc(i), 8, kHostCodeStub));
    }
    // The first region just overlaps, the one behind the last just does not.
    EXPECT_FALSE(tc.InvalidateGuestRange(pc(3) + 8, pc(4)));
    EXPECT_TRUE(tc.InvalidateGuestRange(pc(3) + 7, pc(3 + num)));
    EXPECT_FALSE(tc.InvalidateGuestRange(pc(3) + 7, pc(3 + num)));
    for (size_t i = 0; i < kNumBlocks; i++) {
      EXPECT_EQ(tc.GetHostCodePtr(pc(i))->load(),
                i >= 3 && i < 3 + num ? kEntryNotTranslated : kHostCodeStub)
          << num << " " << i;
    }
  }
}

// Threads translate regions that overlap and optimize them, while others change the guest code and
// the process forks. No translation of old code may survive an invalidation.
TEST(TranslationCacheTest, TranslateInvalidateAndForkOnManyThreads) {
  // Two groups of regions, each on both sides of the border between two blocks.
  static constexpr uint32_t kSlots = 32, kSlotsPerGroup = 16, kMaxSlotsPerRegion = 4;
  static constexpr uint32_t kMaxTranslations = 1 << 20;
  struct Translation {
    uint32_t slot, size, versions[kMaxSlotsPerRegion];
  };
  struct Test {
    TranslationCache tc;
    std::atomic<uint32_t> guest_code[kSlots];
    std::atomic<uint32_t> num_translations{0};
    std::vector<Translation> translations{kMaxTranslations};
    std::atomic<bool> stop{false};
    std::atomic<uint32_t> num_tables{0};
    std::atomic<uint32_t> num_errors{0};

    static GuestAddr Pc(uint32_t slot) {
      return (slot < kSlotsPerGroup ? 7 : 24) * kBlockSize + slot % kSlotsPerGroup * 4 - 32;
    }

    void Translate(std::mt19937* rng) {
      const uint32_t slot = (*rng)() % kSlots;
      const GuestAddr pc = Pc(slot);
      GuestCodeEntry* entry =
          (*rng)() % 2 ? tc.AddAndLockForTranslation(pc, 0) : tc.LockForGearUpTranslation(pc);
      if (!entry) {
        return;
      }
      const uint32_t index = num_translations++ % kMaxTranslations;
      Translation& translation = translations[index];
      translation.slot = slot;
      translation.size =
          1 + (*rng)() % std::min(kMaxSlotsPerRegion, kSlotsPerGroup - slot % kSlotsPerGroup);
      for (uint32_t i = 0; i < translation.size; i++) {
        translation.versions[i] = guest_code[slot + i];
      }
      // Regions can be optimized again and again here.
      tc.SetTranslatedAndUnlock(
          pc, entry, translation.size * 4, GuestCodeEntry::Kind::kLiteTranslated, {index + 1, 1});
    }

    // Looks at code far away from everything else, for which the cache needs another table.
    void UseNewTable() {
      static constexpr uint32_t kMaxTables = 2048;
      const uint32_t table = num_tables++;
      if (table < kMaxTables &&
          tc.GetHostCodePtr((GuestAddr{table} << 24) + (GuestAddr{1} << 32))->load() !=
              kEntryNotTranslated) {
        num_errors++;
      }
    }

    // Only one thread may update a slot.
    void Update(uint32_t slot) {
      const uint32_t version = ++guest_code[slot];
      tc.InvalidateGuestRange(Pc(slot), Pc(slot) + 4);
      for (uint32_t s = slot / kSlotsPerGroup * kSlotsPerGroup; s <= slot; s++) {
        const HostCodeAddr code = tc.GetHostCodePtr(Pc(s))->load();
        if (code == kNullHostCodeAddr || code > kMaxTranslations) {
          continue;
        }
        const Translation& translation = translations[code - 1];
        if (translation.slot != s ||
            (s + translation.size > slot && translation.versions[slot - s] < version)) {
          num_errors++;
        }
      }
    }
  };
  auto test = std::make_unique<Test>();
  std::vector<std::thread> threads;
  for (uint32_t i = 0; i < 4; i++) {
    threads.emplace_back([&test, i] {
      for (std::mt19937 rng(i); !test->stop;) {
        test->Translate(&rng);
      }
    });
  }
  for (uint32_t i = 0; i < 2; i++) {
    threads.emplace_back([&test, i] {
      for (std::mt19937 rng(i); !test->stop && test->num_translations < kMaxTranslations;) {
        test->Update(rng() % kSlots / 2 * 2 + i);
      }
    });
  }
  threads.emplace_back([&test] {
    while (!test->stop) {
      test->UseNewTable();
    }
  });
  for (int i = 0; i < 10 && !HasFailure(); i++) {
    std::this_thread::sleep_for(10ms);
    test->tc.LockForFork();
    pid_t pid = fork();
    test->tc.UnlockAfterFork(/* in_child= */ pid == 0);
    if (pid == 0) {
      signal(SIGALRM, SIG_DFL);
      alarm(10);
      test->num_tables = 0;
      for (int k = 0; k < 2048; k++) {
        test->UseNewTable();
      }
      // On its own now, so everything can be translated.
      for (uint32_t slot = 0; slot < kSlots; slot++) {
        test->Update(slot);
      }
      for (std::mt19937 rng(i); test->num_errors == 0 && rng() % 1000 != 0;) {
        test->Translate(&rng);
        test->Update(rng() % kSlots);
      }
      for (uint32_t slot = 0; slot < kSlots; slot++) {
        test->Update(slot);
        if (!test->tc.AddAndLockForTranslation(Test::Pc(slot), 0)) {
          test->num_errors++;
        }
      }
      _exit(test->num_errors == 0 ? 0 : 1);
    }
    ASSERT_NE(pid, -1);
    int status;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_EQ(status, 0);
  }
  test->stop = true;
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(test->num_errors, 0u);
  EXPECT_GT(test->num_translations, 1000u);
}

bool Wrap(TranslationCache* tc, GuestAddr pc, HostCodeAddr host_code) {
  GuestCodeEntry* entry = tc->AddAndLockForWrapping(pc);
  if (!entry) {
    return false;
  }
  tc->SetWrappedAndUnlock(pc, entry, kWrappedHostFunc, {host_code, 0});
  return true;
}

TEST(TranslationCacheTest, InvalidateWrapped) {
  TranslationCache tc;

  ASSERT_TRUE(Wrap(&tc, kGuestPC, kEntryNoExec));

  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 1);

  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());
}

// Host functions may be closer to each other than guest instructions.
TEST(TranslationCacheTest, UnalignedWrappedFunctionsKeepTheirOwnCode) {
  if (GetNumUnusedProgramCounterBits() != 2) {
    GTEST_SKIP() << "Needs a guest with aligned instructions";
  }
  static_assert(kGuestPC % 4 == 0);
  constexpr HostCodeAddr kCode0{0x1000}, kCode1{0x2000}, kCode3{0x3000};
  TranslationCache tc;

  // The first function is still being wrapped when the second one appears.
  GuestCodeEntry* entry = tc.AddAndLockForWrapping(kGuestPC);
  ASSERT_TRUE(entry);
  const auto* slot = tc.GetHostCodePtr(kGuestPC);
  ASSERT_EQ(slot->load(), kEntryWrapping);
  ASSERT_TRUE(Wrap(&tc, kGuestPC + 1, kCode1));
  EXPECT_EQ(slot->load(), kEntryExitGeneratedCode);
  EXPECT_EQ(ReadHostCodeForPc(&tc, kGuestPC), kEntryWrapping);
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC), kEntryWrapping);
  tc.SetWrappedAndUnlock(kGuestPC, entry, kWrappedHostFunc, {kCode0, 0});
  ASSERT_TRUE(Wrap(&tc, kGuestPC + 3, kCode3));

  for (GuestAddr offset = 0; offset < 4; offset++) {
    EXPECT_EQ(tc.GetHostCodePtr(kGuestPC + offset)->load(), kEntryExitGeneratedCode);
    // Peek must preserve the shared-slot sentinel and leave resolution to
    // the caller, exactly as the stable pointer lookup does.
    EXPECT_EQ(tc.PeekHostCode(kGuestPC + offset), kEntryExitGeneratedCode);
  }
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC), kCode0);
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC + 1), kCode1);
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC + 3), kCode3);
  EXPECT_TRUE(tc.IsHostFunctionWrapped(kGuestPC + 1));
  // Nobody wrapped this one: the unused bits are ignored as usual.
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC + 2), kCode0);
  EXPECT_FALSE(tc.IsHostFunctionWrapped(kGuestPC + 2));
  // Not wrapped again.
  EXPECT_FALSE(tc.AddAndLockForWrapping(kGuestPC + 3));

  EXPECT_TRUE(tc.InvalidateGuestRange(kGuestPC + 1, kGuestPC + 2));
  EXPECT_FALSE(tc.IsHostFunctionWrapped(kGuestPC + 1));
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC), kCode0);
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC + 3), kCode3);
  ASSERT_TRUE(Wrap(&tc, kGuestPC + 1, kCode3));
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC + 1), kCode3);

  // The slot stays shared, also for translated code.
  EXPECT_TRUE(tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4));
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC), kEntryNotTranslated);
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC + 3), kEntryNotTranslated);
  ASSERT_TRUE(Translate(&tc, kGuestPC, 4, kCode1));
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryExitGeneratedCode);
  EXPECT_EQ(tc.PeekHostCode(kGuestPC), kEntryExitGeneratedCode);
  EXPECT_EQ(tc.GetHostCodeFromSharedSlot(kGuestPC), kCode1);
  // Neighbours are not affected.
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC + 4)->load(), kEntryNotTranslated);
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC - 4)->load(), kEntryNotTranslated);
}

TEST(TranslationCacheTest, InvalidateWrappedInRangeThatWasEmpty) {
  TranslationCache tc;

  EXPECT_FALSE(tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4));
  ASSERT_TRUE(Wrap(&tc, kGuestPC, kHostCodeStub));
  EXPECT_TRUE(tc.InvalidateGuestRange(kGuestPC, kGuestPC + 4));
  EXPECT_EQ(tc.GetHostCodePtr(kGuestPC)->load(), kEntryNotTranslated);
}

TEST(TranslationCacheTest, InvalidateWrappingWrap) {
  TranslationCache tc;

  GuestCodeEntry* entry = tc.AddAndLockForWrapping(kGuestPC);
  ASSERT_TRUE(entry);

  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 1);
  ASSERT_EQ(kEntryInvalidating, tc.GetHostCodePtr(kGuestPC)->load());

  tc.SetWrappedAndUnlock(kGuestPC, entry, kWrappedHostFunc, {kEntryNoExec, 0});
  ASSERT_EQ(kEntryNotTranslated, tc.GetHostCodePtr(kGuestPC)->load());

  ASSERT_TRUE(Wrap(&tc, kGuestPC, kEntryNoExec));
}

TEST(TranslationCacheTest, WrapInvalidateWrap) {
  TranslationCache tc;

  ASSERT_TRUE(Wrap(&tc, kGuestPC, kEntryNoExec));

  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 1);

  ASSERT_TRUE(Wrap(&tc, kGuestPC, kEntryNoExec));
}

TEST(TranslationCacheTest, WrapInvalidateTranslate) {
  TranslationCache tc;

  ASSERT_TRUE(Wrap(&tc, kGuestPC, kEntryNoExec));

  tc.InvalidateGuestRange(kGuestPC, kGuestPC + 1);

  ASSERT_TRUE(Translate(&tc, kGuestPC, 1, kEntryNoExec));
}

TEST(TranslationCacheTest, WrappingStatesTest) {
  TranslationCacheTestRunThreads<TestWrappingWorker>();
}

TEST(TranslationCacheTest, TranslationStatesTest) {
  TranslationCacheTestRunThreads<TestTranslationWorker>();
}

TEST(TranslationCacheTest, IsGearUpDue) {
  constexpr uint32_t kMaxChecks = config::kGearSwitchThreshold / config::kGearCheckPeriod;
  TranslationCache tc;
  ASSERT_TRUE(Translate(&tc, kGuestPC, 4, kHostCodeStub));
  GuestCodeEntry* entry = tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC);
  entry->kind = GuestCodeEntry::Kind::kLiteTranslated;
  EXPECT_LE(static_cast<uint16_t>(TranslationCache::GetSeconds() - entry->translation_time), 1);
  auto is_due = [&] {
    entry->invocation_counter = config::kGearCheckPeriod + 1;
    return tc.IsGearUpDue(kGuestPC);
  };
  for (uint32_t i = 1; i < kMaxChecks; i++) {
    EXPECT_FALSE(is_due());
    EXPECT_EQ(entry->invocation_counter, 0u);
  }
  EXPECT_TRUE(is_due());
  // It stays so if it has to wait, longer each time.
  for (uint32_t num : {16, 32, 64, 64}) {
    tc.PutOffGearUp(kGuestPC);
    EXPECT_EQ(entry->invocation_counter, config::kGearCheckPeriod - num);
    EXPECT_TRUE(is_due());
  }

  // Code that goes on for long does not have to run that often.
  entry->num_gear_checks = 0;
  entry->translation_time = TranslationCache::GetSeconds() - config::kSteadyRegionSeconds / 2;
  EXPECT_FALSE(is_due());
  entry->translation_time = TranslationCache::GetSeconds() - config::kSteadyRegionSeconds;
  EXPECT_TRUE(is_due());
  tc.PutOffGearUp(kGuestPC);
  EXPECT_EQ(entry->invocation_counter, config::kGearCheckPeriod - 16);

  // The others are for LockForGearUpTranslation.
  ASSERT_NE(tc.LockForGearUpTranslation(kGuestPC), nullptr);
  const uint32_t counter = entry->invocation_counter;
  EXPECT_TRUE(tc.IsGearUpDue(kGuestPC));
  EXPECT_EQ(entry->invocation_counter, counter);
  EXPECT_TRUE(tc.IsGearUpDue(kGuestPC + 4));

  // Lite code does not update its counter atomically and may undo what that has done.
  entry->invocation_counter = config::kGearCheckPeriod + 1;
  tc.PutOffGearUp(kGuestPC);
  EXPECT_EQ(entry->invocation_counter, counter);
}

constexpr size_t kGuestGearShiftRange = 64;

void TestTriggerGearShiftForAddresses(
    GuestAddr pc,
    std::initializer_list<std::tuple<GuestAddr, uint32_t>> addr_and_expected_counter_list) {
  TranslationCache tc;
  // Lite translate interesting addresses.
  for (auto [pc, unused_counter] : addr_and_expected_counter_list) {
    ASSERT_TRUE(Translate(&tc, pc, 1, kHostCodeStub));
    GuestCodeEntry* entry = tc.LookupGuestCodeEntryUnsafeForTesting(pc);
    ASSERT_TRUE(entry);
    ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kSpecialHandler);
    ASSERT_EQ(entry->invocation_counter, 0u);
    entry->kind = GuestCodeEntry::Kind::kLiteTranslated;
  }

  tc.TriggerGearShift(pc, kGuestGearShiftRange);

  for (auto [pc, expected_counter] : addr_and_expected_counter_list) {
    ASSERT_EQ(tc.LookupGuestCodeEntryUnsafeForTesting(pc)->invocation_counter, expected_counter)
        << "pc=" << pc;
    if (expected_counter != 0) {
      EXPECT_TRUE(tc.IsGearUpDue(pc)) << "pc=" << pc;
    }
  }
}

TEST(TranslationCacheTest, UnlockAfterFork) {
  TranslationCache tc;
  auto pc = [](size_t i) { return kGuestPC + i * 4; };
  auto code = [&](size_t i) { return tc.GetHostCodePtr(pc(i))->load(); };
  auto kind = [&](size_t i) { return tc.LookupGuestCodeEntryUnsafeForTesting(pc(i))->kind; };
  auto lite_translate = [&](size_t i) {
    GuestCodeEntry* entry = tc.AddAndLockForTranslation(pc(i), 0);
    tc.SetTranslatedAndUnlock(
        pc(i), entry, 4, GuestCodeEntry::Kind::kLiteTranslated, {kHostCodeStub, 4});
  };
  for (size_t i = 0; i < 4; i++) {
    lite_translate(i);
  }
  // 0: translated, 1: gearing up, code behind it updated, 2: cancelled gear-up, 3: gearing up,
  // 4: invalidating,
  // 5: translating, 6: wrapping.
  ASSERT_TRUE(tc.LockForGearUpTranslation(pc(1)));
  ASSERT_TRUE(tc.LockForGearUpTranslation(pc(2)));
  ASSERT_TRUE(tc.AddAndLockForTranslation(pc(4), 0));
  tc.InvalidateGuestRange(pc(2), pc(3));
  tc.InvalidateGuestRange(pc(4), pc(5));
  ASSERT_TRUE(tc.LockForGearUpTranslation(pc(3)));
  ASSERT_TRUE(tc.AddAndLockForTranslation(pc(5), 0));
  ASSERT_TRUE(tc.AddAndLockForWrapping(pc(6)));
  ASSERT_EQ(kind(1), GuestCodeEntry::Kind::kGearingUp);
  ASSERT_EQ(kind(2), GuestCodeEntry::Kind::kGearUpCancelled);
  ASSERT_EQ(code(2), kEntryInvalidating);
  ASSERT_EQ(code(4), kEntryInvalidating);

  // The parent goes on as before.
  tc.LockForFork();
  tc.UnlockAfterFork(/* in_child= */ false);
  EXPECT_EQ(kind(1), GuestCodeEntry::Kind::kGearingUp);
  EXPECT_EQ(kind(2), GuestCodeEntry::Kind::kGearUpCancelled);
  EXPECT_EQ(code(2), kEntryInvalidating);
  EXPECT_EQ(kind(3), GuestCodeEntry::Kind::kGearingUp);
  EXPECT_EQ(code(4), kEntryInvalidating);
  EXPECT_EQ(code(5), kEntryTranslating);
  EXPECT_EQ(code(6), kEntryWrapping);

  // Nobody is going to unlock the entries in the child.
  tc.LockForFork();
  tc.UnlockAfterFork(/* in_child= */ true);
  for (size_t i : {0, 1, 3}) {
    EXPECT_EQ(code(i), kHostCodeStub);
    EXPECT_EQ(kind(i), GuestCodeEntry::Kind::kLiteTranslated);
    EXPECT_TRUE(tc.LockForGearUpTranslation(pc(i)));
  }
  for (size_t i : {2, 4, 5, 6}) {
    EXPECT_EQ(code(i), kEntryNotTranslated);
    EXPECT_FALSE(tc.LookupGuestCodeEntryUnsafeForTesting(pc(i)));
    EXPECT_TRUE(tc.AddAndLockForTranslation(pc(i), 0));
  }
}

TEST(TranslationCacheTest, TriggerGearShift) {
  TestTriggerGearShiftForAddresses(kGuestPC,
                                   {{kGuestPC, config::kGearSwitchThreshold},
                                    {kGuestPC - kGuestGearShiftRange, config::kGearSwitchThreshold},
                                    {kGuestPC - kGuestGearShiftRange - 1, 0},
                                    {kGuestPC + kGuestGearShiftRange, config::kGearSwitchThreshold},
                                    {kGuestPC + kGuestGearShiftRange + 1, 0}});
}

TEST(TranslationCacheTest, TriggerGearShiftTargetLessThanRange) {
  constexpr GuestAddr kSmallGuestPC = kGuestGearShiftRange / 2;
  TestTriggerGearShiftForAddresses(
      kSmallGuestPC,
      {{kSmallGuestPC, config::kGearSwitchThreshold},
       {kNullGuestAddr, config::kGearSwitchThreshold},
       {kSmallGuestPC + kGuestGearShiftRange, config::kGearSwitchThreshold}});
}

TEST(TranslationCacheTest, TriggerGearShiftDoesNotAffectNotLiteTranslated) {
  TranslationCache tc;
  ASSERT_TRUE(Translate(&tc, kGuestPC, 1, kHostCodeStub));
  GuestCodeEntry* entry = tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC);
  ASSERT_TRUE(entry);
  ASSERT_EQ(entry->kind, GuestCodeEntry::Kind::kSpecialHandler);
  ASSERT_EQ(entry->invocation_counter, 0u);

  tc.TriggerGearShift(kGuestPC, kGuestGearShiftRange);

  ASSERT_EQ(tc.LookupGuestCodeEntryUnsafeForTesting(kGuestPC)->invocation_counter, 0u);
}

}  // namespace

}  // namespace berberis
