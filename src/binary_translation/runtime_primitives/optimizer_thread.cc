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

#include "berberis/runtime_primitives/optimizer_thread.h"

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/uio.h>

#include <algorithm>
#include <chrono>
#include <cstring>
#include <mutex>
#include <utility>

#include "berberis/base/bit_util.h"
#include "berberis/base/checks.h"
#include "berberis/base/forever_alloc.h"
#include "berberis/base/gettid.h"
#include "berberis/base/host_signal.h"
#include "berberis/base/mmap.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

namespace {

// For functions called where guest signal handlers run right away: a handler may get to Add.
class ScopedAllSignalsBlocker {
 public:
  ScopedAllSignalsBlocker() {
    HostSigset mask;
    HostSigfillset(&mask);
    RTSigprocmaskSyscallOrDie(SIG_BLOCK, &mask, &old_mask_);
  }
  ~ScopedAllSignalsBlocker() { RTSigprocmaskSyscallOrDie(SIG_SETMASK, &old_mask_, nullptr); }
  ScopedAllSignalsBlocker(const ScopedAllSignalsBlocker&) = delete;
  ScopedAllSignalsBlocker& operator=(const ScopedAllSignalsBlocker&) = delete;

 private:
  HostSigset old_mask_;
};

}  // namespace

OptimizerThread::OptimizerThread() : pid_(GetpidSyscall()) {}

OptimizerThread* OptimizerThread::GetInstance() {
  static auto* g_optimizer_thread = NewForever<OptimizerThread>();
  return g_optimizer_thread;
}

// The region may end long before max_size. Nothing keeps the page behind it from going away, and a
// mapping may be longer than its file: let the kernel copy what is there.
bool OptimizerThread::CopyCode(GuestAddr pc, size_t max_size, Region* region) {
  iovec dst{region->code, std::min(max_size, kMaxSnapshotSize)};
  iovec src{ToHostAddr<void>(pc), dst.iov_len};
  const ssize_t size = process_vm_readv(GettidSyscall(), &dst, 1, &src, 1, 0);
  if (size < static_cast<ssize_t>(sizeof(uint32_t))) {
    return false;
  }
  region->code_size = AlignDown(static_cast<size_t>(size), sizeof(uint32_t));
  return true;
}

bool OptimizerThread::StartUnsafe() {
  if (is_disabled_ || shared_clones_ != 0) {
    return false;
  }
  if (GetpidSyscall() != pid_) {
    // The child of a vfork shares this memory, but would take the thread with it.
    return false;
  }
  alignas(4) static const uint8_t kCode[4] = {};
  if (Region region; !CopyCode(ToGuestAddr(kCode), sizeof(kCode), &region)) {
    // The process may not use this system call.
    is_disabled_ = true;
    return false;
  }
  // Leave the signals of the process to the threads of the guest: a handler must not run here. That
  // includes SIGSEGV, so the kernel ends the process without a tombstone if this thread faults.
  // Except for the signals that libc keeps to itself: ART waits 10 seconds for an answer to one
  // when it dumps the stacks.
  HostSigset mask, old_mask;
  HostSigfillset(&mask);
  for (int sig = __SIGRTMIN; sig < SIGRTMIN; sig++) {
    HostSigdelset(&mask, sig);
  }
  pthread_attr_t attr;
  pthread_attr_init(&attr);
  pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
  pthread_t thread;
  RTSigprocmaskSyscallOrDie(SIG_BLOCK, &mask, &old_mask);
  int error = pthread_create(
      &thread,
      &attr,
      [](void* arg) -> void* {
        static_cast<OptimizerThread*>(arg)->Run();
        return nullptr;
      },
      this);
  RTSigprocmaskSyscallOrDie(SIG_SETMASK, &old_mask, nullptr);
  pthread_attr_destroy(&attr);
  if (!regions_) {
    regions_ = static_cast<WaitingRegion*>(MmapOrDie(kMaxRegions * sizeof(WaitingRegion)));
  }
  is_started_ = error == 0;
  is_disabled_ = error != 0;  // Do not try again for each region.
  return is_started_;
}

bool OptimizerThread::Add(GuestAddr pc, const Callbacks& callbacks) {
  auto* cache = TranslationCache::GetInstance();
  if (num_waiting_ == kMaxRegions) {
    // It comes back if it stays hot. Do not take the mutex: when a lot of code gets hot at once,
    // all threads come here all the time.
    cache->PutOffGearUp(pc);
    return true;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  if (!is_started_ && !StartUnsafe()) {
    return false;
  }
  if (num_waiting_ == kMaxRegions || num_forks_ != 0) {
    cache->PutOffGearUp(pc);
    return true;
  }
  GuestCodeEntry* entry = cache->LockForGearUpTranslation(pc);
  if (!entry) {
    return true;
  }
  // Do as little as possible here: a thread may come with a thousand regions in the same frame.
  WaitingUnsafe(num_waiting_) = {pc, entry};
  num_waiting_++;
  callbacks_ = callbacks;
  changed_.notify_all();
  return true;
}

void OptimizerThread::AbandonInvalidated(GuestAddr pc) {
  std::unique_lock<std::mutex> lock(mutex_);
  for (size_t i = num_waiting_; i-- > 0;) {
    const WaitingRegion& region = WaitingUnsafe(i);
    if (TranslationCache::GetInstance()->AbandonGearUpIfInvalidated(region.pc, region.entry)) {
      RemoveUnsafe(i);
    }
  }
  // Sleep: the thread may need this CPU to finish.
  changed_.wait(lock, [this, pc] { return !is_optimizing_ || optimizing_pc_ != pc; });
}

// Keeps the others in order.
OptimizerThread::WaitingRegion OptimizerThread::RemoveUnsafe(size_t index) {
  const WaitingRegion region = WaitingUnsafe(index);
  for (size_t i = index; i > 0; i--) {
    WaitingUnsafe(i) = WaitingUnsafe(i - 1);
  }
  first_waiting_ = (first_waiting_ + 1) % kMaxRegions;
  num_waiting_--;
  return region;
}

void OptimizerThread::AbandonWaitingUnsafe() {
  while (num_waiting_ != 0) {
    const WaitingRegion& region = WaitingUnsafe(--num_waiting_);
    TranslationCache::GetInstance()->AbandonGearUp(region.pc, region.entry);
  }
}

void OptimizerThread::Run() {
  pthread_setname_np(pthread_self(), "optimizer");
  // Do not inherit the priority and the CPUs of whichever thread came first.
  sched_param param{};
  sched_setscheduler(0, SCHED_OTHER, &param);
  setpriority(PRIO_PROCESS, 0, 0);
  cpu_set_t cpus;
  memset(&cpus, 0xff, sizeof(cpus));
  sched_setaffinity(0, sizeof(cpus), &cpus);

  constexpr std::chrono::seconds kMaxIdleTime{1};
  auto* cache = TranslationCache::GetInstance();
  Region region;
  std::unique_lock<std::mutex> lock(mutex_);
  while (true) {
    is_optimizing_ = false;
    changed_.notify_all();
    bool is_ready = changed_.wait_for(lock, kMaxIdleTime, [this] {
      return is_stopping_ || (num_waiting_ != 0 && num_forks_ == 0);
    });
    if (is_stopping_ || num_waiting_ == 0) {
      break;
    }
    if (!is_ready) {
      continue;
    }
    is_optimizing_ = true;
    auto [index, is_wanted] =
        cache->ChooseGearUp(num_waiting_, [this](size_t i) { return WaitingUnsafe(i).entry; });
    const WaitingRegion waiting = RemoveUnsafe(index);
    region.pc = waiting.pc;
    region.entry = waiting.entry;
    optimizing_pc_ = region.pc;
    const Callbacks callbacks = callbacks_;
    lock.unlock();
    if (is_wanted && CopyCode(region.pc, callbacks.get_code_size(region.pc), &region)) {
      callbacks.optimize(region);
    } else {
      cache->AbandonGearUp(region.pc, region.entry);
    }
    lock.lock();
  }
  AbandonWaitingUnsafe();
  is_started_ = false;
  changed_.notify_all();
}

void OptimizerThread::Disable() {
  {
    ScopedAllSignalsBlocker signal_blocker;
    std::lock_guard<std::mutex> lock(mutex_);
    is_disabled_ = true;
  }
  Stop();
}

void OptimizerThread::BeginSharedClone() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++shared_clones_;
  }
  Stop();
}

void OptimizerThread::EndSharedClone(bool still_shared) {
  std::lock_guard<std::mutex> lock(mutex_);
  --shared_clones_;
  // A failed clone or a returning vfork no longer shares memory. Otherwise
  // there is no notification when the peer detaches from this address space.
  is_disabled_ |= still_shared;
}

void OptimizerThread::Stop() {
  ScopedAllSignalsBlocker signal_blocker;
  std::unique_lock<std::mutex> lock(mutex_);
  is_stopping_ = true;
  changed_.notify_all();
  changed_.wait(lock, [this] { return !is_started_; });
  AbandonWaitingUnsafe();
  is_stopping_ = false;
}

void OptimizerThread::PauseForFork() {
  ScopedAllSignalsBlocker signal_blocker;
  std::unique_lock<std::mutex> lock(mutex_);
  num_forks_++;
  changed_.wait(lock, [this] { return !is_optimizing_; });
  AbandonWaitingUnsafe();
}

void OptimizerThread::ResumeAfterFork() {
  ScopedAllSignalsBlocker signal_blocker;
  std::lock_guard<std::mutex> lock(mutex_);
  num_forks_--;
  changed_.notify_all();
}

void OptimizerThread::ResetAfterFork() {
  // Another thread may have been in Add.
  WaitingRegion* regions = regions_;
  bool is_disabled = is_disabled_;
  new (this) OptimizerThread();
  regions_ = regions;
  is_disabled_ = is_disabled;
}

void OptimizerThread::WaitUntilIdleForTesting() {
  std::unique_lock<std::mutex> lock(mutex_);
  changed_.wait(lock, [this] { return num_waiting_ == 0 && !is_optimizing_; });
}

bool OptimizerThread::IsStoppingForTesting() {
  std::lock_guard<std::mutex> lock(mutex_);
  return is_stopping_;
}

}  // namespace berberis
