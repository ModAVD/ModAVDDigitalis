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

#include "gtest/gtest.h"

#include <sched.h>
#include <signal.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>
#include <vector>

#include "berberis/base/config.h"
#include "berberis/base/host_signal.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/optimizer_thread.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

namespace {

using Kind = GuestCodeEntry::Kind;

constexpr HostCodeAddr kLiteCode = 0x1000;
constexpr HostCodeAddr kHeavyCode = 0x2000;
constexpr size_t kNumRegions = 1100;

alignas(64) uint32_t g_code[kNumRegions][16];

// What the optimizer thread did, and what lets it continue.
std::mutex g_mutex;
std::vector<GuestAddr> g_optimized;
std::vector<uint32_t> g_first_insns;
std::atomic<bool> g_hold;
std::atomic<bool> g_is_held;

void Optimize(const OptimizerThread::Region& region) {
  while (g_hold) {
    g_is_held = true;
    std::this_thread::sleep_for(std::chrono::microseconds(100));
  }
  {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_optimized.push_back(region.pc);
    uint32_t insn;
    memcpy(&insn, region.code, sizeof(insn));
    g_first_insns.push_back(insn);
  }
  TranslationCache::GetInstance()->SetTranslatedAndUnlock(
      region.pc, region.entry, region.code_size, Kind::kHeavyOptimized, {kHeavyCode, 1});
}

constexpr OptimizerThread::Callbacks kCallbacks{
    .get_code_size = [](GuestAddr) { return sizeof(g_code[0]); },
    .optimize = Optimize,
};

class OptimizerThreadTest : public ::testing::Test {
 protected:
  void SetUp() override {
    g_optimized.clear();
    g_first_insns.clear();
    g_hold = false;
    LiteTranslate(0, kNumRegions);
  }

  void LiteTranslate(size_t begin, size_t end) {
    for (size_t i = begin; i < end; i++) {
      g_code[i][0] = i;
      GuestCodeEntry* entry = cache_->AddAndLockForTranslation(Pc(i), 0);
      ASSERT_NE(entry, nullptr);
      cache_->SetTranslatedAndUnlock(
          Pc(i), entry, sizeof(g_code[i]), Kind::kLiteTranslated, {kLiteCode, 1});
    }
  }

  void TearDown() override {
    g_hold = false;
    thread_->WaitUntilIdleForTesting();
    cache_->InvalidateGuestRange(Pc(0), Pc(kNumRegions));
  }

  static GuestAddr Pc(size_t i) { return ToGuestAddr(&g_code[0]) + i * sizeof(g_code[0]); }
  GuestCodeEntry* Entry(size_t i) { return cache_->LookupGuestCodeEntryUnsafeForTesting(Pc(i)); }
  bool Add(size_t i) { return thread_->Add(Pc(i), kCallbacks); }

  // Keeps the thread busy with this region, so that others have to wait.
  void Hold(size_t i) {
    g_hold = true;
    g_is_held = false;
    ASSERT_TRUE(Add(i));
    while (!g_is_held) {
      std::this_thread::yield();
    }
  }

  void Release() {
    g_hold = false;
    thread_->WaitUntilIdleForTesting();
  }

  TranslationCache* cache_ = TranslationCache::GetInstance();
  OptimizerThread* thread_ = OptimizerThread::GetInstance();
};

TEST_F(OptimizerThreadTest, OptimizesCopy) {
  Hold(0);
  EXPECT_EQ(Entry(0)->host_code->load(), kLiteCode);
  g_code[0][0] = 0xdead;
  ASSERT_TRUE(Add(1));
  EXPECT_EQ(Entry(1)->kind, Kind::kGearingUp);
  // Nobody has to run it for a second request.
  ASSERT_TRUE(Add(1));
  Release();
  EXPECT_EQ(g_optimized, (std::vector{Pc(0), Pc(1)}));
  EXPECT_EQ(g_first_insns, (std::vector{0u, 1u}));
  EXPECT_EQ(Entry(1)->host_code->load(), kHeavyCode);
}

TEST_F(OptimizerThreadTest, HottestFirst) {
  Hold(0);
  for (size_t i = 1; i <= 4; i++) {
    ASSERT_TRUE(Add(i));
  }
  Entry(1)->invocation_counter += 5;
  Entry(2)->invocation_counter += 700;
  Entry(3)->invocation_counter += 3'000'000'000u;  // The signed value is positive again.
  Release();
  EXPECT_EQ(g_optimized, (std::vector{Pc(0), Pc(3), Pc(2), Pc(1), Pc(4)}));
}

// A loop that starts when many regions wait is next, although it came last.
TEST_F(OptimizerThreadTest, HotLatecomerFirst) {
  Hold(0);
  for (size_t i = 1; i <= 1000; i++) {
    ASSERT_TRUE(Add(i));
  }
  Entry(990)->invocation_counter += 1000;
  Release();
  ASSERT_EQ(g_optimized.size(), 1001u);
  EXPECT_EQ(g_optimized[1], Pc(990));
  EXPECT_EQ(g_optimized[2], Pc(1));
}

TEST_F(OptimizerThreadTest, SkipsUnreadable) {
  constexpr OptimizerThread::Callbacks kUnreadable{
      .get_code_size = [](GuestAddr pc) -> size_t { return pc == Pc(1) ? 0 : sizeof(g_code[0]); },
      .optimize = Optimize,
  };
  Hold(0);
  ASSERT_TRUE(thread_->Add(Pc(1), kUnreadable));
  ASSERT_TRUE(thread_->Add(Pc(2), kUnreadable));
  Release();
  EXPECT_EQ(g_optimized, (std::vector{Pc(0), Pc(2)}));
  EXPECT_EQ(Entry(1)->kind, Kind::kLiteTranslated);
}

// Regions that run one after the other should end up next to each other.
TEST_F(OptimizerThreadTest, KeepsOrder) {
  Hold(0);
  std::vector<GuestAddr> expected{Pc(0)};
  for (size_t i = 1; i <= 1000; i++) {
    const size_t region = i * 10 % 1001;
    ASSERT_TRUE(Add(region));
    Entry(region)->invocation_counter += i % 200;
    expected.push_back(Pc(region));
  }
  cache_->InvalidateGuestRange(Pc(500), Pc(500) + 4);
  thread_->AbandonInvalidated(Pc(500));
  Release();
  // Those before it end in time.
  std::erase(expected, Pc(500));
  EXPECT_EQ(expected.size(), 1000u);
  ASSERT_EQ(g_optimized.size(), expected.size());
  for (size_t i = 0; i < expected.size(); i++) {
    ASSERT_EQ(g_optimized[i], expected[i]) << i;
  }
}

TEST_F(OptimizerThreadTest, SkipsInvalidated) {
  Hold(0);
  for (size_t i = 1; i <= 3; i++) {
    ASSERT_TRUE(Add(i));
  }
  // Drops the lite translation of region 2 too. Region 1 ends before it.
  cache_->InvalidateGuestRange(Pc(2), Pc(2) + 4);
  EXPECT_EQ(Entry(2)->host_code->load(), kEntryInvalidating);
  Release();
  EXPECT_EQ(g_optimized, (std::vector{Pc(0), Pc(1), Pc(3)}));
  EXPECT_EQ(Entry(1)->kind, Kind::kHeavyOptimized);
  EXPECT_EQ(Entry(1)->host_code->load(), kHeavyCode);
  EXPECT_EQ(Entry(2), nullptr);
  EXPECT_EQ(cache_->GetHostCodePtr(Pc(2))->load(), kEntryNotTranslated);
}

// Threads that need the new code do not wait for the thread to get to the old one.
TEST_F(OptimizerThreadTest, AbandonsInvalidatedOnRequest) {
  Hold(0);
  for (size_t i = 1; i <= 3; i++) {
    ASSERT_TRUE(Add(i));
  }
  thread_->AbandonInvalidated(Pc(2));
  EXPECT_EQ(Entry(2)->kind, Kind::kGearingUp);
  cache_->InvalidateGuestRange(Pc(2), Pc(2) + 4);
  EXPECT_EQ(Entry(2)->host_code->load(), kEntryInvalidating);
  thread_->AbandonInvalidated(Pc(2));
  EXPECT_EQ(Entry(2), nullptr);
  EXPECT_EQ(cache_->GetHostCodePtr(Pc(2))->load(), kEntryNotTranslated);
  Release();
  EXPECT_EQ(g_optimized, (std::vector{Pc(0), Pc(1), Pc(3)}));
}

TEST_F(OptimizerThreadTest, Disable) {
  Hold(0);
  ASSERT_TRUE(Add(1));
  Release();
  pid_t pid = fork();
  ASSERT_NE(pid, -1);
  if (pid == 0) {
    bool ok = Add(2);
    thread_->Disable();
    ok &= !Add(3) && Entry(3)->kind == Kind::kLiteTranslated;
    thread_->ResetAfterFork();
    _exit(ok && !Add(4) ? 0 : 1);
  }
  int status;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  EXPECT_EQ(status, 0);
}

TEST_F(OptimizerThreadTest, PutsOffWhatDoesNotFit) {
  Hold(0);
  for (size_t i = 1; i < kNumRegions; i++) {
    ASSERT_TRUE(Add(i));
  }
  size_t num_gearing_up = 0;
  for (size_t i = 0; i < kNumRegions; i++) {
    num_gearing_up += Entry(i)->kind == Kind::kGearingUp;
  }
  EXPECT_LT(num_gearing_up, kNumRegions);
  EXPECT_EQ(Entry(kNumRegions - 1)->kind, Kind::kLiteTranslated);
  EXPECT_GT(Entry(kNumRegions - 1)->invocation_counter, config::kGearCheckPeriod / 2);
  EXPECT_LT(Entry(kNumRegions - 1)->invocation_counter, config::kGearCheckPeriod);
  Release();
  EXPECT_EQ(g_optimized.size(), num_gearing_up);
  ASSERT_TRUE(Add(kNumRegions - 1));
  thread_->WaitUntilIdleForTesting();
  EXPECT_EQ(Entry(kNumRegions - 1)->kind, Kind::kHeavyOptimized);
}

TEST_F(OptimizerThreadTest, Stop) {
  Hold(0);
  ASSERT_TRUE(Add(1));
  std::thread release([this] {
    // Region 1 must still wait when the thread is told to stop.
    while (!thread_->IsStoppingForTesting()) {
      std::this_thread::yield();
    }
    g_hold = false;
  });
  thread_->Stop();
  release.join();
  EXPECT_LE(g_optimized.size(), 1u);
  EXPECT_EQ(Entry(0)->kind, Kind::kHeavyOptimized);
  EXPECT_EQ(Entry(1)->kind, Kind::kLiteTranslated);
  EXPECT_EQ(Entry(1)->invocation_counter, 0u);
  thread_->Stop();
  ASSERT_TRUE(Add(1));
  thread_->WaitUntilIdleForTesting();
  EXPECT_EQ(Entry(1)->kind, Kind::kHeavyOptimized);
}

// Whatever the thread does, the child gets no lock that it holds, and can start one of its own.
TEST_F(OptimizerThreadTest, Fork) {
  for (int i = 0; i < 100; i++) {
    for (size_t j = 1; j <= 100; j++) {
      ASSERT_TRUE(Add(j));
    }
    pid_t pid = fork();
    ASSERT_NE(pid, -1);
    if (pid == 0) {
      // Regions that were waiting are not locked for good.
      cache_->InvalidateGuestRange(Pc(1), Pc(101));
      bool ok = true;
      for (size_t j = 1; j <= 100; j++) {
        ok &= cache_->GetHostCodePtr(Pc(j))->load() == kEntryNotTranslated;
      }
      ok &= Add(0);
      thread_->WaitUntilIdleForTesting();
      _exit(ok && Entry(0)->kind == Kind::kHeavyOptimized ? 0 : 1);
    }
    int status = -1;
    for (int ms = 0; waitpid(pid, &status, WNOHANG) == 0; ms++) {
      if (ms == 5000) {
        kill(pid, SIGKILL);
      }
      usleep(1000);
    }
    ASSERT_EQ(status, 0) << i;
    ASSERT_TRUE(Add(1));
    thread_->WaitUntilIdleForTesting();
    ASSERT_EQ(Entry(1)->kind, Kind::kHeavyOptimized);
    cache_->InvalidateGuestRange(Pc(1), Pc(101));
    LiteTranslate(1, 101);
  }
}

// Nothing depends on which thread came first, and no handler of the guest runs on this one.
TEST_F(OptimizerThreadTest, Environment) {
  static cpu_set_t cpus;
  static int policy;
  static int priority;
  static HostSigset mask;
  thread_->Stop();
  std::thread starter([this] {
    cpu_set_t one_cpu;
    CPU_ZERO(&one_cpu);
    CPU_SET(sched_getcpu(), &one_cpu);
    ASSERT_EQ(sched_setaffinity(0, sizeof(one_cpu), &one_cpu), 0);
    sched_param param{};
    ASSERT_EQ(sched_setscheduler(0, SCHED_BATCH, &param), 0);
    ASSERT_EQ(setpriority(PRIO_PROCESS, 0, 5), 0);
    ASSERT_TRUE(
        thread_->Add(Pc(0), {kCallbacks.get_code_size, [](const OptimizerThread::Region& region) {
                               sched_getaffinity(0, sizeof(cpus), &cpus);
                               policy = sched_getscheduler(0);
                               priority = getpriority(PRIO_PROCESS, 0);
                               RTSigprocmaskSyscallOrDie(SIG_BLOCK, nullptr, &mask);
                               Optimize(region);
                             }}));
  });
  starter.join();
  thread_->WaitUntilIdleForTesting();
  cpu_set_t all_cpus;
  ASSERT_EQ(sched_getaffinity(0, sizeof(all_cpus), &all_cpus), 0);
  EXPECT_TRUE(CPU_EQUAL(&cpus, &all_cpus));
  EXPECT_EQ(policy, SCHED_OTHER);
  // Raising it again may not be allowed.
  EXPECT_TRUE(priority == 0 || priority == 5) << priority;
  for (int sig : {SIGTRAP, SIGABRT, SIGUSR1, SIGCHLD, SIGPROF, SIGSEGV, SIGBUS, SIGRTMIN, SIGRTMAX}) {
    EXPECT_EQ(sigismember(&mask, sig), 1) << sig;
  }
#if defined(__BIONIC__)
  // BIONIC_SIGNAL_BACKTRACE. It is not a member for libc.
  uint64_t bits;
  memcpy(&bits, &mask, sizeof(bits));
  EXPECT_EQ(bits >> 32 & 1, 0u);
#endif
}

// The child would take the thread with it when it ends.
TEST_F(OptimizerThreadTest, DoesNotStartInVforkChild) {
  thread_->Stop();
  alignas(16) static char stack[64 << 10];
  static bool is_added;
  is_added = true;
  pid_t pid = clone(
      [](void* thread) {
        is_added = static_cast<OptimizerThread*>(thread)->Add(Pc(0), kCallbacks);
        return 0;
      },
      std::end(stack),
      CLONE_VM | CLONE_VFORK | SIGCHLD,
      thread_);
  ASSERT_NE(pid, -1);
  ASSERT_EQ(waitpid(pid, nullptr, 0), pid);
  EXPECT_FALSE(is_added);
  ASSERT_TRUE(Add(0));
  thread_->WaitUntilIdleForTesting();
  EXPECT_EQ(Entry(0)->kind, Kind::kHeavyOptimized);
}

}  // namespace

}  // namespace berberis
