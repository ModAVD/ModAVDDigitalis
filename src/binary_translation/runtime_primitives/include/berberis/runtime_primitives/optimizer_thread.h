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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_OPTIMIZER_THREAD_H_
#define BERBERIS_RUNTIME_PRIMITIVES_OPTIMIZER_THREAD_H_

#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

// Optimizes hot regions, so that the guest threads which find them do not have to wait: they keep
// running the first translation. Regions that wait their turn are locked by
// TranslationCache::LockForGearUpTranslation. See TranslationCache::ChooseGearUp for the order.
// The thread starts when needed and ends when idle, because a process only exits with its last
// thread.
class OptimizerThread {
 public:
  static constexpr size_t kMaxCodeSize = 200 * 4;
  // ARM64 may inspect a nearby leaf beyond the normal decoding window.
  static constexpr size_t kMaxSnapshotSize = 2048;

  struct Region {
    GuestAddr pc = 0;
    GuestCodeEntry* entry = nullptr;
    size_t code_size = 0;
    // A copy, since the guest may unmap the code at any time.
    alignas(8) uint8_t code[kMaxSnapshotSize];
  };

  struct Callbacks {
    // How much code there may be at pc. Called on the thread, with the entry locked: if the code
    // changes meanwhile, that cancels the entry.
    size_t (*get_code_size)(GuestAddr pc);
    // Has to call TranslationCache::SetTranslatedAndUnlock.
    void (*optimize)(const Region& region);
  };

  OptimizerThread();
  OptimizerThread(const OptimizerThread&) = delete;
  OptimizerThread& operator=(const OptimizerThread&) = delete;

  [[nodiscard]] static OptimizerThread* GetInstance();

  // Takes over the optimization of the region at pc. Returns false if there is no thread: the caller
  // has to do it.
  bool Add(GuestAddr pc, const Callbacks& callbacks);

  // Call while the code at pc is being invalidated, instead of waiting for the thread to get to it.
  void AbandonInvalidated(GuestAddr pc);

  // Ends the thread until the next Add. Zygotes may only fork without other threads.
  void Stop();

  // The same, but for good. A guest that filters its system calls does not expect new threads.
  void Disable();

  // With two processes in the same address space the worker can disappear
  // even while holding a lock. Optimize synchronously while the VM is shared.
  void BeginSharedClone();
  void EndSharedClone(bool still_shared);

  // A child gets a copy of every lock, also of those the thread holds, but not of the thread. Call
  // PauseForFork before a fork, then ResumeAfterFork in the parent and ResetAfterFork in the child.
  // Meanwhile no entry is locked for the thread.
  void PauseForFork();
  void ResumeAfterFork();
  void ResetAfterFork();

  void WaitUntilIdleForTesting();
  [[nodiscard]] bool IsStoppingForTesting();

 private:
  struct WaitingRegion {
    GuestAddr pc;
    GuestCodeEntry* entry;
  };

  // All the code that a game runs once per frame may arrive during the same frame. This is how much
  // of it that frame can take without a delay that shows. The rest comes in later frames.
  static constexpr size_t kMaxRegions = 1024;

  [[nodiscard]] static bool CopyCode(GuestAddr pc, size_t max_size, Region* region);
  [[nodiscard]] bool StartUnsafe();
  [[nodiscard]] WaitingRegion& WaitingUnsafe(size_t index) {
    return regions_[(first_waiting_ + index) % kMaxRegions];
  }
  WaitingRegion RemoveUnsafe(size_t index);
  void AbandonWaitingUnsafe();
  void Run();

  std::mutex mutex_;
  std::condition_variable changed_;
  const pid_t pid_;
  bool is_disabled_ = false;
  bool is_started_ = false;
  bool is_stopping_ = false;
  bool is_optimizing_ = false;
  GuestAddr optimizing_pc_ = 0;
  size_t num_forks_ = 0;
  size_t shared_clones_ = 0;
  Callbacks callbacks_{};
  // The regions that wait, oldest first, are num_waiting_ elements of this ring from first_waiting_.
  // Only changes with mutex_ held.
  WaitingRegion* regions_ = nullptr;
  size_t first_waiting_ = 0;
  std::atomic<size_t> num_waiting_ = 0;
};

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_OPTIMIZER_THREAD_H_
