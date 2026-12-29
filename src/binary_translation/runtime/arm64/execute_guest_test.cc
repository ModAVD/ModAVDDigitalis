/*
 * Copyright (C) 2026 utzcoz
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

#include "berberis/runtime/execute_guest.h"

#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <mutex>
#include <new>
#include <thread>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/config.h"
#include "berberis/base/fd.h"
#include "berberis/guest_abi/guest_arguments_arch.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/kernel_api/sys_mman_emulation.h"
#include "berberis/runtime/berberis.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/code_pool.h"
#include "berberis/runtime_primitives/exec_region_anonymous.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/host_function_wrapper_impl.h"
#include "berberis/runtime_primitives/optimizer_thread.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

// Defined in translator_x86_64.cc, which has no header for it.
void ClearFailedTagChecksForTesting();

namespace {

TEST(Arm64ExecuteGuest, Basic) {
  const uint32_t code[] = {
      0x8b030041,  // add x1, x2, x3
      0x9ac42021,  // lsl x1, x1, x4  (LSLV — variable shift)
      0x14000001,  // b .+4  (exit the region to stop_pc)
  };

  InitBerberis();

  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(&code[0]), sizeof(code));

  GuestThread* thread = GetCurrentGuestThread();
  auto& cpu_state = thread->state()->cpu;
  cpu_state.insn_addr = ToGuestAddr(&code[0]);
  cpu_state.x[2] = 10;
  cpu_state.x[3] = 11;
  cpu_state.x[4] = 1;
  GuestAddr stop_pc = ToGuestAddr(&code[0]) + 12;
  auto cache = TranslationCache::GetInstance();
  cache->SetStop(stop_pc);
  ExecuteGuest(thread->state());
  cache->TestingClearStop(stop_pc);
  // x1 = (x2 + x3) << x4 = (10 + 11) << 1 = 42.
  EXPECT_EQ(cpu_state.x[1], 42u);

  GuestMapShadow::GetInstance()->ClearExecutable(ToGuestAddr(&code[0]), sizeof(code));
}

// An instruction only the interpreter runs must not keep the code after it out
// of the translator: control returns to the dispatcher right behind it.
TEST(Arm64ExecuteGuest, TranslatesCodeAfterInterpretedInsn) {
  alignas(16) static const uint32_t code[] = {
      0x91000421,  // loop: add x1, x1, #1
      0x918100a5,  // addg x5, x5, #16, #0  (neither tier translates it)
      0x918100a5,  // addg x5, x5, #16, #0
      0x91000442,  // add x2, x2, #1
      0xf1000400,  // subs x0, x0, #1
      0x54ffff61,  // b.ne loop
  };

  InitBerberis();

  GuestAddr pc = ToGuestAddr(&code[0]);
  GuestMapShadow::GetInstance()->SetExecutable(pc, sizeof(code));

  GuestThread* thread = GetCurrentGuestThread();
  auto& cpu_state = thread->state()->cpu;
  cpu_state.insn_addr = pc;
  cpu_state.x[0] = 1000;
  cpu_state.x[1] = 0;
  cpu_state.x[2] = 0;
  cpu_state.x[5] = 0;
  GuestAddr stop_pc = pc + sizeof(code);
  auto cache = TranslationCache::GetInstance();
  cache->SetStop(stop_pc);
  ExecuteGuest(thread->state());
  cache->TestingClearStop(stop_pc);
  EXPECT_EQ(cpu_state.x[1], 1000u);
  EXPECT_EQ(cpu_state.x[2], 1000u);
  EXPECT_EQ(cpu_state.x[5], 32000u);

  EXPECT_EQ(cache->GetHostCodePtr(pc + 4)->load(), kEntryInterpret);
  EXPECT_EQ(cache->GetHostCodePtr(pc + 8)->load(), kEntryInterpret);
  GuestCodeEntry* entry = cache->LookupGuestCodeEntryUnsafeForTesting(pc + 12);
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kLiteTranslated);

  GuestMapShadow::GetInstance()->ClearExecutable(pc, sizeof(code));
}

// Runs code up to its last instruction.
void RunToLastInsn(const uint32_t* code, size_t size) {
  GuestThread* thread = GetCurrentGuestThread();
  thread->state()->cpu.insn_addr = ToGuestAddr(code);
  GuestAddr stop_pc = ToGuestAddr(code) + size - 4;
  auto cache = TranslationCache::GetInstance();
  cache->SetStop(stop_pc);
  ExecuteGuest(thread->state());
  cache->TestingClearStop(stop_pc);
}

// Clearing the instruction cache is translated, changes no guest state, and
// ends the region: the code behind it may have changed.
TEST(Arm64ExecuteGuest, IcIvauKeepsState) {
  constexpr unsigned kNumRegs = 15;  // More than there are host registers.
  alignas(64) static uint32_t code[2 * kNumRegs + 50];
  size_t n = 0;
  auto increment_all = [&n] {
    for (unsigned r = 1; r <= kNumRegs; r++) {
      code[n++] = 0x91000400 | (r << 5) | r;  // add xr, xr, #1
    }
  };
  increment_all();
  code[n++] = 0xf1000c1f;  // cmp x0, #3
  code[n++] = 0x1e612800;  // fadd d0, d0, d1
  code[n++] = 0xd50b7534;  // ic ivau, x20
  const size_t behind = n;
  code[n++] = 0x1e612800;  // fadd d0, d0, d1
  code[n++] = 0x9a901610;  // cinc x16, x16, eq
  increment_all();
  code[n++] = 0xf1000400;  // subs x0, x0, #1
  const size_t branch = n++;
  code[branch] = 0x54000001 | ((-branch & 0x7ffff) << 5);  // b.ne start
  // The last instruction, where the test stops, is in no region.
  code[n] = 0x14000000 | (std::size(code) - 1 - n);  // b end
  const size_t size = sizeof(code);
  alignas(64) static const uint32_t other[32] = {0xd503201f, 0x14000001};  // nop; b .+4

  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(code), size);
  shadow->SetExecutable(ToGuestAddr(other), sizeof(other));
  auto* cache = TranslationCache::GetInstance();
  auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
  // Before, while and after the region gears up.
  for (uint64_t loops : {uint64_t{5}, uint64_t{3 * config::kGearSwitchThreshold}}) {
    for (unsigned r = 0; r <= 16; r++) {
      cpu_state.x[r] = r == 0 ? loops : 1000 * r;
    }
    cpu_state.x[20] = ToGuestAddr(other) + 60;
    cpu_state.v[0] = 0;
    cpu_state.v[1] = std::bit_cast<uint64_t>(1.0);
    RunToLastInsn(other, 12);
    EXPECT_NE(cache->GetHostCodePtr(ToGuestAddr(other))->load(), kEntryNotTranslated);
    RunToLastInsn(code, size);
    EXPECT_EQ(cache->GetHostCodePtr(ToGuestAddr(other))->load(), kEntryNotTranslated);
    for (unsigned r = 1; r <= kNumRegs; r++) {
      EXPECT_EQ(cpu_state.x[r], 1000 * r + 2 * loops) << r;
    }
    EXPECT_EQ(cpu_state.x[16], 16001u);
    EXPECT_EQ(std::bit_cast<double>(static_cast<uint64_t>(cpu_state.v[0])), 2.0 * loops);
    OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
    GuestCodeEntry* entry = cache->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(code));
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kLiteTranslated);
    EXPECT_EQ(entry->guest_size, behind * 4);
    entry = cache->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(&code[behind]));
    ASSERT_NE(entry, nullptr);
    EXPECT_EQ(entry->kind,
              loops > config::kGearSwitchThreshold ? GuestCodeEntry::Kind::kHeavyOptimized
                                                   : GuestCodeEntry::Kind::kLiteTranslated);
  }

  shadow->ClearExecutable(ToGuestAddr(code), size);
  shadow->ClearExecutable(ToGuestAddr(other), sizeof(other));
}

// Code may replace instructions right behind itself, which are part of the same
// region, and may name them by a tagged pointer.
TEST(Arm64ExecuteGuest, IcIvauOfTheRunningRegion) {
  // The last instruction, where the test stops, is in another cache line.
  alignas(64) static uint32_t code[17] = {
      0xb9000062,  // str w2, [x3]
      0xd50b7b23,  // dc cvau, x3
      0xd5033b9f,  // dsb ish
      0xd50b7523,  // ic ivau, x3
      0xd5033b9f,  // dsb ish
      0xd5033fdf,  // isb
      0xd2800001,  // mov x1, #0  (replaced)
      0x91000421,  // add x1, x1, #1
      0x14000008,  // b &code[16]
  };

  InitBerberis();
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
  auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
  for (uint64_t tag : {uint64_t{0}, uint64_t{0xb4} << 56}) {
    for (uint32_t i = 1; i < 20; i++) {
      cpu_state.x[2] = 0xd2800001 | (i << 5);  // mov x1, #i
      cpu_state.x[3] = ToGuestAddr(&code[6]) | tag;
      RunToLastInsn(code, sizeof(code));
      EXPECT_EQ(cpu_state.x[1], i + 1) << std::hex << tag;
    }
  }
  GuestMapShadow::GetInstance()->ClearExecutable(ToGuestAddr(code), sizeof(code));
}

// The low two bits of a branch target are ignored, whatever state the target is
// in: not translated, interpreted, lite translated, about to gear up, optimized.
TEST(Arm64ExecuteGuest, BranchToUnalignedAddress) {
  alignas(16) static const uint32_t caller[] = {
      0xd63f0120,  // loop: blr x9
      0xd63f0140,  // blr x10
      0xf1000400,  // subs x0, x0, #1
      0x54ffffa1,  // b.ne loop
      0xd503201f,  // nop
  };
  alignas(16) static const uint32_t callees[] = {
      0x91000421,  // add x1, x1, #1
      0xd65f03c0,  // ret
      0x4ee10c00,  // sqadd v0.2d, v0.2d, v1.2d  (interpreted)
      0xd65f03c0,  // ret
  };

  InitBerberis();

  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(caller), sizeof(caller));
  shadow->SetExecutable(ToGuestAddr(callees), sizeof(callees));
  auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
  constexpr uint64_t kCalls = 2 * config::kGearSwitchThreshold;
  for (uint64_t low_bits : {1, 2, 3}) {
    cpu_state.x[0] = kCalls;
    cpu_state.x[1] = 0;
    cpu_state.x[9] = ToGuestAddr(&callees[0]) + low_bits;
    cpu_state.x[10] = ToGuestAddr(&callees[2]) + low_bits;
    cpu_state.v[0] = 0;
    cpu_state.v[1] = 1;
    RunToLastInsn(caller, sizeof(caller));
    EXPECT_EQ(cpu_state.x[1], kCalls);
    EXPECT_EQ(cpu_state.v[0], __uint128_t{kCalls});
    // Start over, now with the caller hot.
    shadow->ClearExecutable(ToGuestAddr(callees), sizeof(callees));
    shadow->SetExecutable(ToGuestAddr(callees), sizeof(callees));
  }
  shadow->ClearExecutable(ToGuestAddr(caller), sizeof(caller));
  shadow->ClearExecutable(ToGuestAddr(callees), sizeof(callees));
}

template <uint64_t kIncrement>
void AddToX1(HostCode /* callee */, ThreadState* state) {
  state->cpu.x[1] += kIncrement;
}

// Host functions keep their address when they are wrapped for the guest, and it
// may be any address.
TEST(Arm64ExecuteGuest, CallUnalignedWrappedHostFunctions) {
  alignas(16) static const uint32_t caller[] = {
      0xd63f0120,  // loop: blr x9
      0xd63f0140,  // blr x10
      0xd63f0160,  // blr x11
      0xf1000400,  // subs x0, x0, #1
      0x54ffff81,  // b.ne loop
      0xd503201f,  // nop
  };
  alignas(4) static const uint8_t functions[4] = {};

  InitBerberis();

  GuestAddr pc = ToGuestAddr(functions);
  auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(caller), sizeof(caller));
  auto run = [&](uint64_t calls) {
    cpu_state.x[0] = calls;
    cpu_state.x[1] = 0;
    cpu_state.x[9] = pc + 3;
    cpu_state.x[10] = pc;
    cpu_state.x[11] = pc + 1;
    RunToLastInsn(caller, sizeof(caller));
    return cpu_state.x[1];
  };
  MakeTrampolineCallable(pc + 3, true, AddToX1<1>, nullptr, "f3");
  MakeTrampolineCallable(pc, true, AddToX1<100>, nullptr, "f0");
  MakeTrampolineCallable(pc + 1, true, AddToX1<10000>, nullptr, "f1");
  EXPECT_EQ(run(3), 30303u);
  EXPECT_EQ(run(2 * config::kGearSwitchThreshold), 10101u * 2 * config::kGearSwitchThreshold);
  EXPECT_EQ(UnwrapHostFunction(pc + 1), functions + 1);
  EXPECT_EQ(UnwrapHostFunction(pc + 2), nullptr);

  GuestMapShadow::GetInstance()->ClearExecutable(ToGuestAddr(caller), sizeof(caller));
  TranslationCache::GetInstance()->InvalidateGuestRange(pc, pc + sizeof(functions));
}

bool g_fence_pending_in_host_function;

void CheckPendingFence(HostCode /* callee */, ThreadState* state) {
  g_fence_pending_in_host_function = state->is_stlr_fence_pending;
}

// Translated code leaves the fence of an STLR to whoever needs it. Host code
// does not know about that, so it must not run before the fence.
TEST(Arm64ExecuteGuest, HostCodeRunsBehindFenceOfStlr) {
  constexpr uint32_t kStlrX0X1 = 0xc89ffc20;  // stlr x0, [x1]
  constexpr uint32_t kNop = 0xd503201f;
  alignas(16) static const uint32_t only_store[] = {
      kStlrX0X1,
      0x14000001,  // b .+4
      kNop,
  };
  alignas(16) static const uint32_t syscall[] = {
      kStlrX0X1,
      0xd2801588,  // mov x8, #172  (getpid)
      0xd4000001,  // svc #0
      kNop,
  };
  alignas(16) static const uint32_t host_call[] = {
      kStlrX0X1,
      0xd63f0120,  // blr x9
      kNop,
  };
  alignas(16) static const uint32_t function[] = {
      kStlrX0X1,
      0xd65f03c0,  // ret
  };
  alignas(4) static const uint8_t host_function[4] = {};

  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  ThreadState* state = GetCurrentGuestThread()->state();
  uint64_t cell = 0;
  auto run = [&]<size_t kSize>(const uint32_t (&code)[kSize]) {
    shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
    state->cpu.x[0] = ++cell + 1;
    state->cpu.x[1] = ToGuestAddr(&cell);
    state->cpu.x[9] = ToGuestAddr(host_function);
    RunToLastInsn(code, sizeof(code));
    shadow->ClearExecutable(ToGuestAddr(code), sizeof(code));
  };

  run(only_store);
  EXPECT_TRUE(state->is_stlr_fence_pending);

  run(syscall);
  EXPECT_FALSE(state->is_stlr_fence_pending);

  MakeTrampolineCallable(ToGuestAddr(host_function), true, CheckPendingFence, nullptr, "check");
  g_fence_pending_in_host_function = true;
  run(host_call);
  EXPECT_FALSE(g_fence_pending_in_host_function);
  TranslationCache::GetInstance()->InvalidateGuestRange(ToGuestAddr(host_function),
                                                        ToGuestAddr(host_function) + 4);

  shadow->SetExecutable(ToGuestAddr(function), sizeof(function));
  GuestArgumentBuffer buf{.argc = 2, .argv = {42, ToGuestAddr(&cell)}};
  RunGuestCall(ToGuestAddr(function), &buf);
  EXPECT_EQ(cell, 42u);
  EXPECT_FALSE(state->is_stlr_fence_pending);
  shadow->ClearExecutable(ToGuestAddr(function), sizeof(function));
}

// Several threads run the same regions through their gear-up while others drop
// translations, so gear-ups finish, get cancelled and hit invalidated regions.
TEST(Arm64ExecuteGuest, GearUpWhileOtherThreadsRunAndInvalidate) {
  constexpr size_t kThreads = 4, kCallees = 8, kCalleeInsns = 32;
  // x9: first callee, x10: callees left.
  alignas(16) static const uint32_t caller[] = {
      0xaa0903ec,  // loop: mov x12, x9
      0xd280010a,  // mov x10, #8
      0xd63f0180,  // next: blr x12
      0x9102018c,  // add x12, x12, #128
      0xf100054a,  // subs x10, x10, #1
      0x54ffffa1,  // b.ne next
      0xf1000400,  // subs x0, x0, #1
      0x54ffff21,  // b.ne loop
      0xd503201f,  // nop
  };
  alignas(128) static uint32_t callees[kCallees][kCalleeInsns];
  for (auto& callee : callees) {
    for (auto& insn : callee) {
      insn = 0x91000421;  // add x1, x1, #1
    }
    callee[kCalleeInsns - 1] = 0xd65f03c0;  // ret
  }

  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(caller), sizeof(caller));
  shadow->SetExecutable(ToGuestAddr(callees), sizeof(callees));
  GuestAddr stop_pc = ToGuestAddr(caller) + sizeof(caller) - 4;
  auto* cache = TranslationCache::GetInstance();
  cache->SetStop(stop_pc);

  constexpr uint64_t kLoops = 20 * config::kGearSwitchThreshold;
  std::atomic<size_t> running{kThreads};
  std::array<std::thread, kThreads> threads;
  for (auto& thread : threads) {
    thread = std::thread([&running] {
      ThreadState* state = GetCurrentGuestThread()->state();
      state->cpu.x[0] = kLoops;
      state->cpu.x[1] = 0;
      state->cpu.x[9] = ToGuestAddr(callees);
      state->cpu.insn_addr = ToGuestAddr(caller);
      ExecuteGuest(state);
      EXPECT_EQ(state->cpu.x[0], 0u);
      EXPECT_EQ(state->cpu.x[1], kLoops * kCallees * (kCalleeInsns - 1));
      running--;
    });
  }
  // From time to time update a callee, or something behind them that nobody runs.
  for (size_t i = 0; running.load() != 0; i++) {
    GuestAddr start = ToGuestAddr(callees) + (i % 3 == 0 ? i % kCallees * 128 + 64 : sizeof(callees));
    InvalidateGuestRange(start, start + 4);
    std::this_thread::sleep_for(std::chrono::microseconds(i % 7 * 20));
  }
  for (auto& thread : threads) {
    thread.join();
  }

  cache->TestingClearStop(stop_pc);
  shadow->ClearExecutable(ToGuestAddr(caller), sizeof(caller));
  shadow->ClearExecutable(ToGuestAddr(callees), sizeof(callees));
}

// Calls x10 functions of 32 bytes, starting at x9, x0 times.
alignas(16) constexpr uint32_t kCallFunctions[] = {
    0xaa0903ec,  // loop: mov x12, x9
    0xaa0a03ed,  // mov x13, x10
    0xd63f0180,  // next: blr x12
    0x9100818c,  // add x12, x12, #32
    0xf10005ad,  // subs x13, x13, #1
    0x54ffffa1,  // b.ne next
    0xf1000400,  // subs x0, x0, #1
    0x54ffff21,  // b.ne loop
    0xd503201f,  // nop
};

void WriteFunctions(uint32_t* code, size_t num) {
  for (size_t i = 0; i < num * 8; i++) {
    code[i] = i % 8 == 7 ? 0xd65f03c0 : 0x91000421;  // ret : add x1, x1, #1
  }
}

void CallFunctions(uint32_t* code, size_t num, uint64_t loops) {
  auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
  cpu_state.x[0] = loops;
  cpu_state.x[1] = 0;
  cpu_state.x[9] = ToGuestAddr(code);
  cpu_state.x[10] = num;
  RunToLastInsn(kCallFunctions, sizeof(kCallFunctions));
  EXPECT_EQ(cpu_state.x[1], loops * num * 7);
}

// Functions that run one after the other are optimized in this order, also on another thread, and end
// up next to each other, also if they do not fit in its queue at once. The second time each runs less
// than kGearSwitchThreshold times before.
TEST(Arm64ExecuteGuest, OptimizedCodeKeepsOrder) {
  constexpr size_t kFunctions = 3000;
  alignas(1024) static uint32_t code[kFunctions * 8];
  WriteFunctions(code, kFunctions);
  InitBerberis();
  auto* cache = TranslationCache::GetInstance();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
  for (bool is_steady : {false, true}) {
    CallFunctions(code, kFunctions, 2);
    if (is_steady) {
      for (size_t i = 0; i < kFunctions; i++) {
        cache->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(&code[i * 8]))->translation_time -=
            config::kSteadyRegionSeconds;
      }
    }
    CallFunctions(
        code, kFunctions, is_steady ? config::kGearCheckPeriod : config::kGearSwitchThreshold);
    auto get_entry = [&](size_t i) {
      return cache->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(&code[i * 8]));
    };
    for (size_t num_runs = 0, i = 0; i < kFunctions;) {
      if (get_entry(i)->kind == GuestCodeEntry::Kind::kHeavyOptimized) {
        i++;
        continue;
      }
      ASSERT_LT(num_runs, 10u) << i;
      num_runs++;
      CallFunctions(code, kFunctions, 64);
      OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
    }
    size_t num_in_order = 0;
    HostCodeAddr last = 0;
    for (size_t i = 0; i < kFunctions; i++) {
      const HostCodeAddr addr = get_entry(i)->host_code->load();
      num_in_order += last < addr && addr < last + 1024;
      last = addr;
    }
    // Not all: the thread may start before the last ones arrive, and the first ones run on.
    EXPECT_GT(num_in_order, kFunctions * 9 / 10);
    InvalidateGuestRange(ToGuestAddr(code), ToGuestAddr(std::end(code)));
  }
  shadow->ClearExecutable(ToGuestAddr(code), sizeof(code));
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// The kernel makes sure that a new mapping runs the new code, so a guest does not clear the
// instruction cache.
TEST(Arm64ExecuteGuest, MapNewCodeOverOldCode) {
  const size_t page_size = config::kGuestPageSize;
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  int fd = CreateMemfdOrDie("code");
  for (uint32_t page = 0; page < 2; page++) {
    const uint32_t function[] = {
        0x91000421 + (page << 10),  // add x1, x1, #(page + 1)
        0xd65f03c0,                 // ret
    };
    ASSERT_EQ(pwrite(fd, function, sizeof(function), page * page_size),
              static_cast<ssize_t>(sizeof(function)));
  }
  ASSERT_EQ(ftruncate(fd, 2 * page_size), 0);
  auto map = [&](void* addr, int flags, size_t page) {
    return MmapForGuest(
        addr, page_size, PROT_READ | PROT_EXEC, MAP_PRIVATE | flags, fd, page * page_size);
  };
  void* code = map(nullptr, 0, 0);
  ASSERT_NE(code, MAP_FAILED);
  auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
  // The old code is in the first tier, waits for the second one, or is there.
  for (uint64_t loops : {uint64_t{10},
                         uint64_t{config::kGearSwitchThreshold + 5},
                         uint64_t{3 * config::kGearSwitchThreshold}}) {
    for (size_t i = 0; i < 40 && !HasFailure(); i++) {
      const size_t page = i % 2;
      if (i % 4 < 2) {
        ASSERT_EQ(map(code, MAP_FIXED, page), code);
      } else {
        void* new_code = map(nullptr, 0, page);
        ASSERT_NE(new_code, MAP_FAILED);
        ASSERT_EQ(MremapForGuest(
                      new_code, page_size, page_size, MREMAP_MAYMOVE | MREMAP_FIXED, code),
                  code);
      }
      cpu_state.x[0] = loops;
      cpu_state.x[1] = 0;
      cpu_state.x[9] = ToGuestAddr(code);
      cpu_state.x[10] = 1;
      RunToLastInsn(kCallFunctions, sizeof(kCallFunctions));
      EXPECT_EQ(cpu_state.x[1], loops * (page + 1)) << i;
      if (i % 8 < 4) {
        OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
      }
    }
  }
  close(fd);
  EXPECT_EQ(MunmapForGuest(code, page_size), 0);
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// Guest code may disappear while OptimizerThread still has to optimize it. Here it is also right
// before a page that is mapped, but behind the end of the file.
TEST(Arm64ExecuteGuest, UnmapCodeBeingOptimized) {
  constexpr size_t kFunctions = 16;
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  const size_t page_size = config::kGuestPageSize;
  for (int i = 0; i < 100; i++) {
    int fd = CreateMemfdOrDie("code");
    ASSERT_EQ(ftruncate(fd, page_size), 0);
    void* ptr = mmap(nullptr, 2 * page_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    ASSERT_NE(ptr, MAP_FAILED);
    close(fd);
    auto* code = static_cast<uint32_t*>(ptr) + page_size / 4 - kFunctions * 8;
    WriteFunctions(code, kFunctions);
    shadow->SetExecutable(ToGuestAddr(ptr), 2 * page_size);
    CallFunctions(code, kFunctions, config::kGearSwitchThreshold + 2 + i % 3);
    if (i % 10 == 0) {
      OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
      auto* entry = TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(
          ToGuestAddr(code + (kFunctions - 1) * 8));
      ASSERT_NE(entry, nullptr);
      EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kHeavyOptimized);
      EXPECT_EQ(entry->guest_size, 32u);
    }
    shadow->ClearExecutable(ToGuestAddr(ptr), 2 * page_size);
    munmap(ptr, 2 * page_size);
  }
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// A function that gets hot near the end of a page does not need the next one, which another thread
// may unmap at any time.
TEST(Arm64ExecuteGuest, GearUpNextToChangingPage) {
  constexpr size_t kFunctions = 16;
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  const size_t page_size = config::kGuestPageSize;
  void* ptr = mmap(
      nullptr, 2 * page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(ptr, MAP_FAILED);
  uint8_t* next_page = static_cast<uint8_t*>(ptr) + page_size;
  auto* code = reinterpret_cast<uint32_t*>(next_page) - kFunctions * 8;
  WriteFunctions(code, kFunctions);
  shadow->SetExecutable(ToGuestAddr(ptr), page_size);
  std::atomic<bool> stop = false;
  std::thread other([&] {
    while (!stop) {
      // As for mprotect by the guest.
      mprotect(next_page, page_size, PROT_READ | PROT_WRITE);
      shadow->SetExecutable(ToGuestAddr(next_page), page_size);
      std::this_thread::yield();
      shadow->ClearExecutable(ToGuestAddr(next_page), page_size);
      mprotect(next_page, page_size, PROT_NONE);
    }
  });
  for (int i = 0; i < 1000; i++) {
    CallFunctions(code, kFunctions, config::kGearSwitchThreshold + 5);
    InvalidateGuestRange(ToGuestAddr(code), ToGuestAddr(next_page));
  }
  stop = true;
  other.join();
  shadow->ClearExecutable(ToGuestAddr(ptr), 2 * page_size);
  munmap(ptr, 2 * page_size);
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// Code in front of a page that changes all the time is translated once. If each change cancelled the
// translations before it, this could go on until no code memory is left.
TEST(Arm64ExecuteGuest, TranslateNextToChangingPage) {
  constexpr size_t kFunctions = 16;
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  auto* cache = TranslationCache::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  const size_t page_size = config::kGuestPageSize;
  void* ptr = mmap(
      nullptr, 2 * page_size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(ptr, MAP_FAILED);
  const GuestAddr next_page = ToGuestAddr(ptr) + page_size;
  auto* code = ToHostAddr<uint32_t>(next_page) - kFunctions * 8;
  WriteFunctions(code, kFunctions);
  shadow->SetExecutable(ToGuestAddr(ptr), page_size);
  std::atomic<bool> stop = false;
  std::atomic<bool> started = false;
  std::atomic<uint32_t> num_changes = 0, num_cancelled = 0;
  std::thread other([&] {
    started = true;
    while (!stop) {
      for (size_t i = 0; i < kFunctions; i++) {
        const GuestAddr pc = ToGuestAddr(code + i * 8);
        if (cache->PeekHostCode(pc) == kEntryTranslating) {
          shadow->SetExecutable(next_page, page_size);
          shadow->ClearExecutable(next_page, page_size);
          num_changes++;
          num_cancelled += cache->PeekHostCode(pc) == kEntryInvalidating;
        }
      }
    }
  });
  while (!started) {
    std::this_thread::yield();
  }
  // The other thread may not get a CPU for a while. Without a change this has tested nothing. The
  // limit is there because each translation takes new code memory.
  for (int i = 0; i < 2000 || (num_changes == 0 && i < 20'000); i++) {
    CallFunctions(code, kFunctions, 1);
    // Nothing is being translated now.
    InvalidateGuestRange(ToGuestAddr(code), next_page);
    if (i >= 2000) {
      std::this_thread::yield();
    }
  }
  stop = true;
  other.join();
  EXPECT_GT(num_changes, 0u);
  EXPECT_EQ(num_cancelled, 0u);
  shadow->ClearExecutable(ToGuestAddr(ptr), 2 * page_size);
  munmap(ptr, 2 * page_size);
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// A wrapped host function cannot be interpreted. The process must not go on to call address 0.
TEST(Arm64ExecuteGuest, WrapHostFunctionWithoutCodeMemory) {
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  auto run = [] {
    InitBerberis();
    constexpr size_t kSize = ExecRegionAnonymousFactory::kExecRegionSize;
    while (ExecRegionAnonymousFactory::TryCreate(kSize).begin() != nullptr) {
    }
    MachineCode code;
    code.AddU8(0);
    while (GetDefaultCodePoolInstance()->Add(&code) != kNullHostCodeAddr) {
    }
    alignas(4) static uint32_t function;
    MakeTrampolineCallable(
        ToGuestAddr(&function), true, [](HostCode, ThreadState*) {}, nullptr, "function");
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::KilledBySignal(SIGABRT), "");
}

// The child gets a copy of all locks and only one thread. Its parent waits for it.
TEST(Arm64ExecuteGuest, VforkWhileOptimizing) {
  constexpr size_t kFunctions = 256;
  alignas(16) static uint32_t code[kFunctions * 8], other_code[8];
  WriteFunctions(code, kFunctions);
  WriteFunctions(other_code, 1);
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
  shadow->SetExecutable(ToGuestAddr(other_code), sizeof(other_code));
  for (int i = 0; i < 50; i++) {
    CallFunctions(code, kFunctions, config::kGearSwitchThreshold + 1 + i % 5);
    pid_t pid = CloneGuestThread(GetCurrentGuestThread(), CLONE_VFORK | SIGCHLD, 0, 0, 0, 0);
    ASSERT_NE(pid, -1);
    if (pid == 0) {
      signal(SIGALRM, SIG_DFL);
      alarm(5);
      CallFunctions(other_code, 1, 1);
      CallFunctions(code, kFunctions, 1);
      _exit(::testing::Test::HasFailure() ? 1 : 0);
    }
    int status;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_EQ(status, 0) << i;
    InvalidateGuestRange(ToGuestAddr(code), ToGuestAddr(code) + sizeof(code));
  }
  shadow->ClearExecutable(ToGuestAddr(other_code), sizeof(other_code));
  shadow->ClearExecutable(ToGuestAddr(code), sizeof(code));
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// Such a clone only returns when the child has ended. Other threads go on meanwhile.
TEST(Arm64ExecuteGuest, OptimizesDuringVfork) {
  constexpr size_t kFunctions = 16;
  alignas(16) static uint32_t code[kFunctions * 8];
  WriteFunctions(code, kFunctions);
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
  // The child has its own copy of everything else.
  void* shared = mmap(
      nullptr, sizeof(std::atomic<int>), PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(shared, MAP_FAILED);
  auto& rounds = *new (shared) std::atomic<int>(0);
  std::atomic<bool> stop = false;
  std::thread other([&] {
    for (; !stop; rounds++) {
      CallFunctions(code, kFunctions, config::kGearSwitchThreshold + 5);
      InvalidateGuestRange(ToGuestAddr(code), ToGuestAddr(code) + sizeof(code));
      CallFunctions(code, kFunctions, 10);
    }
  });
  while (rounds < 10) {
    std::this_thread::yield();
  }
  int rounds_before = rounds;
  pid_t pid = CloneGuestThread(GetCurrentGuestThread(), CLONE_VFORK | SIGCHLD, 0, 0, 0, 0);
  ASSERT_NE(pid, -1);
  if (pid == 0) {
    // Ends when the other thread has gone on, or fails when that takes too long.
    for (int ms = 0; rounds <= rounds_before + 10; ms++) {
      if (ms == 10'000) {
        _exit(1);
      }
      usleep(1000);
    }
    _exit(0);
  }
  EXPECT_GT(rounds, rounds_before + 10);
  stop = true;
  other.join();
  int status;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  EXPECT_EQ(status, 0);
  munmap(shared, sizeof(std::atomic<int>));
  shadow->ClearExecutable(ToGuestAddr(code), sizeof(code));
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// OptimizerThread has a copy of the first part only, also when it falls back to the lite tier.
TEST(Arm64ExecuteGuest, GearUpLongRegion) {
  constexpr size_t kInsns = 400;
  alignas(16) static uint32_t code[kInsns + 3];
  code[0] = 0xd51b4202;  // msr nzcv, x2  (not optimized)
  for (size_t i = 1; i <= kInsns; i++) {
    code[i] = 0x91000421;  // add x1, x1, #1
  }
  code[kInsns + 1] = 0xd65f03c0;  // ret
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
  auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
  for (uint64_t loops : {uint64_t{3} * config::kGearSwitchThreshold, uint64_t{10}}) {
    cpu_state.x[0] = loops;
    cpu_state.x[1] = 0;
    cpu_state.x[2] = 0;
    cpu_state.x[9] = ToGuestAddr(code);
    cpu_state.x[10] = 1;
    RunToLastInsn(kCallFunctions, sizeof(kCallFunctions));
    EXPECT_EQ(cpu_state.x[1], loops * kInsns);
    OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
  }
  auto* entry =
      TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(code));
  ASSERT_NE(entry, nullptr);
  EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kLiteTranslated);
  EXPECT_EQ(entry->guest_size, OptimizerThread::kMaxCodeSize);
  shadow->ClearExecutable(ToGuestAddr(code), sizeof(code));
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// A function whose hot part and other part have unrelated code in between, which is not translated.
class Arm64ExecuteGuestSkippedInsns : public ::testing::Test {
 protected:
  void SetUp() override {
    InitBerberis();
    const uint32_t insns[] = {
        0xb4000082,  // cbz x2, 16
        0x91000421,  // add x1, x1, #1
        0xd65f03c0,  // ret
        0x00000000,  // udf
        0x91000821,  // other: add x1, x1, #2
        0xd65f03c0,  // ret
        0xd503201f,  // nop
        0xd503201f,  // nop
    };
    std::copy(std::begin(insns), std::end(insns), code_);
    auto* shadow = GuestMapShadow::GetInstance();
    shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
    shadow->SetExecutable(ToGuestAddr(code_), sizeof(code_));
  }
  void TearDown() override {
    OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
    InvalidateGuestRange(ToGuestAddr(code_), ToGuestAddr(std::end(code_)));
    auto* shadow = GuestMapShadow::GetInstance();
    shadow->ClearExecutable(ToGuestAddr(code_), sizeof(code_));
    shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  }
  // Returns what the function adds to x1.
  uint64_t Call(uint64_t loops, bool is_hot_part) {
    auto& cpu_state = GetCurrentGuestThread()->state()->cpu;
    cpu_state.x[0] = loops;
    cpu_state.x[1] = 0;
    cpu_state.x[2] = is_hot_part;
    cpu_state.x[9] = ToGuestAddr(code_);
    cpu_state.x[10] = 1;
    RunToLastInsn(kCallFunctions, sizeof(kCallFunctions));
    EXPECT_EQ(cpu_state.x[1] % loops, 0u);
    return cpu_state.x[1] / loops;
  }
  // Returns the size of the optimized region.
  uint32_t GearUp() {
    EXPECT_EQ(Call(3 * config::kGearSwitchThreshold, true), 1u);
    OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
    auto* entry =
        TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(code_));
    EXPECT_TRUE(entry && entry->kind == GuestCodeEntry::Kind::kHeavyOptimized);
    return entry ? entry->guest_size : 0;
  }
  void Change(size_t index, uint32_t insn) {
    code_[index] = insn;
    InvalidateGuestRange(ToGuestAddr(&code_[index]), ToGuestAddr(&code_[index + 1]));
  }

  alignas(64) static inline uint32_t code_[8];
};

TEST_F(Arm64ExecuteGuestSkippedInsns, RunsNewCode) {
  EXPECT_EQ(Call(10, false), 2u);
  EXPECT_EQ(GearUp(), 24u);
  EXPECT_EQ(Call(10, false), 2u);
  Change(4, 0x91000c21);  // add x1, x1, #3
  EXPECT_EQ(Call(10, false), 3u);
  EXPECT_EQ(Call(10, true), 1u);
  EXPECT_EQ(GearUp(), 24u);
  EXPECT_EQ(Call(10, false), 3u);
  // Now in between.
  Change(3, 0x91001021);  // add x1, x1, #4
  Change(0, 0xb4000062);  // cbz x2, 12
  EXPECT_EQ(Call(10, false), 7u);
  EXPECT_EQ(Call(10, true), 1u);
}

TEST_F(Arm64ExecuteGuestSkippedInsns, OnlyCodeThatHasRun) {
  EXPECT_EQ(GearUp(), 12u);
  EXPECT_EQ(Call(10, false), 2u);
}

// What runs at the address of a wrapped function is not its guest code.
TEST_F(Arm64ExecuteGuestSkippedInsns, NoWrappedFunction) {
  auto* cache = TranslationCache::GetInstance();
  const GuestAddr other = ToGuestAddr(&code_[4]);
  for (bool is_host_func : {false, true}) {
    auto* entry = cache->AddAndLockForWrapping(other);
    ASSERT_NE(entry, nullptr);
    cache->SetWrappedAndUnlock(other, entry, is_host_func, {kEntryInterpret, 0});
    EXPECT_EQ(GearUp(), 12u);
    InvalidateGuestRange(ToGuestAddr(code_), ToGuestAddr(std::end(code_)));
  }
}

// The thread holds no lock while the guest forks.
TEST(Arm64ExecuteGuest, ForkPausesOptimizerThread) {
  static std::mutex mutex;
  alignas(16) static const uint32_t code[] = {0xd65f03c0};  // ret
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  auto* cache = TranslationCache::GetInstance();
  shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
  for (int i = 0; i < 10; i++) {
    GuestCodeEntry* entry = cache->AddAndLockForTranslation(ToGuestAddr(code), 0);
    ASSERT_NE(entry, nullptr);
    cache->SetTranslatedAndUnlock(ToGuestAddr(code),
                                  entry,
                                  sizeof(code),
                                  GuestCodeEntry::Kind::kLiteTranslated,
                                  {kEntryInterpret, 0});
    static std::atomic<bool> is_locked;
    is_locked = false;
    ASSERT_TRUE(OptimizerThread::GetInstance()->Add(
        ToGuestAddr(code),
        {.get_code_size = [](GuestAddr) { return sizeof(code); },
         .optimize =
             [](const OptimizerThread::Region& region) {
               std::lock_guard<std::mutex> lock(mutex);
               is_locked = true;
               std::this_thread::sleep_for(std::chrono::milliseconds(5));
               TranslationCache::GetInstance()->SetTranslatedAndUnlock(
                   region.pc,
                   region.entry,
                   region.code_size,
                   GuestCodeEntry::Kind::kHeavyOptimized,
                   {kEntryInterpret, 0});
             }}));
    while (!is_locked) {
      std::this_thread::yield();
    }
    pid_t pid = CloneGuestThread(GetCurrentGuestThread(), SIGCHLD, 0, 0, 0, 0);
    ASSERT_NE(pid, -1);
    if (pid == 0) {
      _exit(mutex.try_lock() ? 0 : 1);
    }
    int status;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    ASSERT_EQ(status, 0);
    cache->InvalidateGuestRange(ToGuestAddr(code), ToGuestAddr(code) + sizeof(code));
  }
  shadow->ClearExecutable(ToGuestAddr(code), sizeof(code));
}

// The child has no OptimizerThread, but copies of its work and of all locks.
TEST(Arm64ExecuteGuest, ForkWhileOptimizing) {
  constexpr size_t kFunctions = 64;
  alignas(16) static uint32_t code[kFunctions * 8];
  WriteFunctions(code, kFunctions);
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  for (int i = 0; i < 50; i++) {
    shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
    CallFunctions(code, kFunctions, config::kGearSwitchThreshold + 2);
    pid_t pid = CloneGuestThread(GetCurrentGuestThread(), SIGCHLD, 0, 0, 0, 0);
    ASSERT_NE(pid, -1);
    if (pid == 0) {
      CallFunctions(code, kFunctions, 3 * config::kGearSwitchThreshold);
      OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
      auto* entry =
          TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(code));
      const bool ok = !::testing::Test::HasFailure() && entry &&
                      entry->kind == GuestCodeEntry::Kind::kHeavyOptimized;
      _exit(ok ? 0 : 1);
    }
    int status = -1;
    for (int ms = 0; waitpid(pid, &status, WNOHANG) == 0; ms++) {
      if (ms == 5000) {
        kill(pid, SIGKILL);
      }
      usleep(1000);
    }
    ASSERT_EQ(status, 0) << i;
    shadow->ClearExecutable(ToGuestAddr(code), sizeof(code));
  }
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// Threads replace their code and run it, all at the same time, while the process forks.
TEST(Arm64ExecuteGuest, RunNewCodeOnManyThreadsAndFork) {
  constexpr size_t kThreads = 6, kFunctions = 256, kRounds = 60;
  constexpr size_t kInsns = kFunctions * 8, kSize = kInsns * 4;
  // Function i: add x1, x1, #(value + i % 16); ret. Not in line with the blocks of the translation
  // cache, so that some of the threads share one.
  static auto write_and_call = [](uint32_t* code, uint32_t value) {
    uint64_t expected = 0;
    for (size_t i = 0; i < kFunctions; i++) {
      const uint32_t imm = value + i % 16;
      code[i * 8] = 0x91000021 | imm << 10;
      code[i * 8 + 1] = 0xd65f03c0;
      expected += imm;
    }
    InvalidateGuestRange(ToGuestAddr(code), ToGuestAddr(code) + kSize);
    ThreadState* state = GetCurrentGuestThread()->state();
    state->cpu.x[0] = 3;
    state->cpu.x[1] = 0;
    state->cpu.x[9] = ToGuestAddr(code);
    state->cpu.x[10] = kFunctions;
    state->cpu.insn_addr = ToGuestAddr(kCallFunctions);
    ExecuteGuest(state);
    return state->cpu.x[1] == 3 * expected;
  };
  InitBerberis();
  auto* shadow = GuestMapShadow::GetInstance();
  shadow->SetExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
  const GuestAddr stop_pc = ToGuestAddr(kCallFunctions) + sizeof(kCallFunctions) - 4;
  TranslationCache::GetInstance()->SetStop(stop_pc);
  void* ptr = mmap(
      nullptr, (kThreads + 1) * kSize, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(ptr, MAP_FAILED);
  auto* code = static_cast<uint32_t*>(ptr);
  shadow->SetExecutable(ToGuestAddr(code), (kThreads + 1) * kSize);
  ASSERT_TRUE(write_and_call(code, 1));

  std::atomic<size_t> num_running = kThreads;
  std::array<std::thread, kThreads> threads;
  for (size_t i = 0; i < kThreads; i++) {
    threads[i] = std::thread([&num_running, code = code + (i + 1) * kInsns] {
      for (size_t round = 0; round < kRounds; round++) {
        EXPECT_TRUE(write_and_call(code, round)) << round;
      }
      num_running--;
    });
  }
  for (uint32_t round = 0; num_running != 0 && !HasFailure(); round++) {
    EXPECT_TRUE(write_and_call(code, round % 1000));
    pid_t pid = CloneGuestThread(GetCurrentGuestThread(), SIGCHLD, 0, 0, 0, 0);
    ASSERT_NE(pid, -1);
    if (pid == 0) {
      signal(SIGALRM, SIG_DFL);
      alarm(20);
      // The code of the other threads may be half written, but nobody else changes it here.
      bool ok = true;
      for (size_t i = 0; i <= kThreads; i++) {
        ok &= write_and_call(code + i * kInsns, 2000);
      }
      _exit(ok ? 0 : 1);
    }
    int status;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_EQ(status, 0);
  }
  for (auto& thread : threads) {
    thread.join();
  }
  TranslationCache::GetInstance()->TestingClearStop(stop_pc);
  shadow->ClearExecutable(ToGuestAddr(code), (kThreads + 1) * kSize);
  munmap(ptr, (kThreads + 1) * kSize);
  shadow->ClearExecutable(ToGuestAddr(kCallFunctions), sizeof(kCallFunctions));
}

// Optimized code only checks that addresses have no tags. If one does it is
// translated again, once, without that check.
TEST(Arm64ExecuteGuest, OptimizedCodeMeetsAddressTags) {
  alignas(16) static const uint32_t code[] = {
      0xf9400024,  // callee: ldr x4, [x1]
      0xf9400082,  // ldr x2, [x4]
      0x8b020063,  // add x3, x3, x2
      0xd65f03c0,  // ret
      0x97fffffc,  // loop: bl callee
      0xf1000400,  // subs x0, x0, #1
      0x54ffffc1,  // b.ne loop
      0x14000001,  // b .+4  (exit the region to stop_pc)
  };
  constexpr uint64_t kLoops = 2 * config::kGearSwitchThreshold;
  constexpr uint64_t kTag = 0xb4ULL << 56;
  static const uint64_t value = 3;
  static uint64_t pointer;

  InitBerberis();
  ClearFailedTagChecksForTesting();
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
  auto* cache = TranslationCache::GetInstance();
  const GuestAddr callee = ToGuestAddr(code);
  const GuestAddr stop_pc = callee + sizeof(code);
  auto& cpu = GetCurrentGuestThread()->state()->cpu;
  auto run = [&](uint64_t pointer_tag, uint64_t value_tag) {
    pointer = ToGuestAddr(&value) | value_tag;
    // Each check that fails takes a round to be translated without.
    for (int round = 0; round < 3; round++) {
      cpu.x[0] = kLoops;
      cpu.x[1] = ToGuestAddr(&pointer) | pointer_tag;
      cpu.x[3] = 0;
      cpu.insn_addr = ToGuestAddr(&code[4]);
      cache->SetStop(stop_pc);
      ExecuteGuest(GetCurrentGuestThread()->state());
      cache->TestingClearStop(stop_pc);
      EXPECT_EQ(cpu.x[3], kLoops * value);
      OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
    }
    auto* entry = cache->LookupGuestCodeEntryUnsafeForTesting(callee);
    EXPECT_NE(entry, nullptr);
    EXPECT_EQ(entry->kind, GuestCodeEntry::Kind::kHeavyOptimized);
    return cache->GetHostCodePtr(callee)->load();
  };
  const auto checks_both = run(0, 0);
  EXPECT_EQ(run(0, 0), checks_both);
  const auto checks_first = run(0, kTag);
  EXPECT_NE(checks_first, checks_both);
  EXPECT_EQ(run(0, kTag), checks_first);
  EXPECT_EQ(run(0, 0), checks_first);
  const auto checks_none = run(kTag, kTag);
  EXPECT_NE(checks_none, checks_first);
  EXPECT_EQ(run(kTag, 0), checks_none);

  GuestMapShadow::GetInstance()->ClearExecutable(ToGuestAddr(code), sizeof(code));
}

// A 64-bit index is checked together with the base, so a negative one fails like a tag does: the
// region runs in the lite tier until it is hot again, and then has no check. An index of 32 bits is
// never checked.
TEST(Arm64ExecuteGuest, OptimizedCodeMeetsNegativeIndex) {
  constexpr uint64_t kHotLoops = 2 * config::kGearSwitchThreshold;
  constexpr auto kLite = GuestCodeEntry::Kind::kLiteTranslated;
  constexpr auto kHeavy = GuestCodeEntry::Kind::kHeavyOptimized;
  static const uint64_t data[] = {0x0123456789abcdef, 0x1122334455667788, 0xfedcba9876543210};
  // The exit is in front: the optimizer goes on at the target of a forward branch, which is not
  // meant to be part of the region.
  alignas(16) static const uint32_t code[] = {
      0xd503201f,  // nop  (stop_pc of the first load)
      0xf8656822,  // ldr x2, [x1, x5]
      0x17fffffe,  // b .-8  (exit the region to stop_pc)
      0xd503201f,  // nop  (stop_pc of the second load)
      0xf865c822,  // ldr x2, [x1, w5, sxtw]
      0x17fffffe,  // b .-8  (exit the region to stop_pc)
  };

  InitBerberis();
  ClearFailedTagChecksForTesting();
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
  auto* cache = TranslationCache::GetInstance();
  ThreadState* state = GetCurrentGuestThread()->state();
  auto& cpu = state->cpu;
  // A failed check is recorded for all registers with high bits. Let that be x5 only: the other
  // tests of these checks have it in no address.
  std::fill(std::begin(cpu.x), std::end(cpu.x), 0);
  auto load = [&](const uint32_t* insns, int64_t index, uint64_t loops) {
    const uint64_t expected = data[1 + index / 8];
    const GuestAddr stop_pc = ToGuestAddr(&insns[-1]);
    uint64_t num_wrong = 0;
    ASSERT_TRUE(cache->SetStop(stop_pc));
    for (uint64_t i = 0; i < loops; i++) {
      cpu.x[1] = ToGuestAddr(&data[1]);
      cpu.x[2] = 0;
      cpu.x[5] = static_cast<uint64_t>(index);
      cpu.insn_addr = ToGuestAddr(insns);
      ExecuteGuest(state);
      num_wrong += cpu.x[2] != expected;
    }
    cache->TestingClearStop(stop_pc);
    EXPECT_EQ(num_wrong, 0u) << "index " << index;
    OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
  };
  auto get_kind = [&](const uint32_t* insns) {
    auto* entry = cache->LookupGuestCodeEntryUnsafeForTesting(ToGuestAddr(insns));
    return entry ? entry->kind : GuestCodeEntry::Kind::kInterpreted;
  };
  auto get_host_code = [&](const uint32_t* insns) {
    return cache->GetHostCodePtr(ToGuestAddr(insns))->load();
  };

  const uint32_t* checked = &code[1];
  load(checked, 8, kHotLoops);
  ASSERT_EQ(get_kind(checked), kHeavy);
  const HostCodeAddr checks_index = get_host_code(checked);
  load(checked, -8, 1);
  ASSERT_EQ(get_kind(checked), kLite) << "a negative index did not leave the optimized code";
  load(checked, -8, kHotLoops);
  ASSERT_EQ(get_kind(checked), kHeavy);
  const HostCodeAddr checks_none = get_host_code(checked);
  EXPECT_NE(checks_none, checks_index);
  for (int i = 0; i < 16; i++) {
    load(checked, i % 2 == 0 ? 8 : -8, 1);
    EXPECT_EQ(get_kind(checked), kHeavy) << i;
    EXPECT_EQ(get_host_code(checked), checks_none) << i;
  }

  const uint32_t* extended = &code[4];
  load(extended, 8, kHotLoops);
  ASSERT_EQ(get_kind(extended), kHeavy);
  const HostCodeAddr extended_code = get_host_code(extended);
  for (int i = 0; i < 16; i++) {
    load(extended, i % 2 == 0 ? -8 : 8, 1);
    EXPECT_EQ(get_kind(extended), kHeavy) << i;
    EXPECT_EQ(get_host_code(extended), extended_code) << i;
  }

  GuestMapShadow::GetInstance()->ClearExecutable(ToGuestAddr(code), sizeof(code));
}

// Not once for each access through the same tagged pointer.
TEST(Arm64ExecuteGuest, OptimizedCodeMeetsTaggedObject) {
  alignas(16) static const uint32_t code[] = {
      0xf9400024,  // callee: ldr x4, [x1]
      0xf9400082,  // ldr x2, [x4]
      0xf9400482,  // ldr x2, [x4, #8]
      0xf9400882,  // ldr x2, [x4, #16]
      0xf9400c82,  // ldr x2, [x4, #24]
      0xf9401082,  // ldr x2, [x4, #32]
      0xf9401482,  // ldr x2, [x4, #40]
      0xd65f03c0,  // ret
      0x97fffff8,  // loop: bl callee
      0xf1000400,  // subs x0, x0, #1
      0x54ffffc1,  // b.ne loop
      0x14000001,  // b .+4  (exit the region to stop_pc)
  };
  static const uint64_t object[6] = {};
  static uint64_t pointer;

  InitBerberis();
  ClearFailedTagChecksForTesting();
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
  auto* cache = TranslationCache::GetInstance();
  const GuestAddr callee = ToGuestAddr(code);
  const GuestAddr stop_pc = callee + sizeof(code);
  auto& cpu = GetCurrentGuestThread()->state()->cpu;
  auto run = [&](uint64_t tag) {
    pointer = ToGuestAddr(object) | tag;
    cpu.x[0] = 3 * config::kGearSwitchThreshold;
    cpu.x[1] = ToGuestAddr(&pointer);
    cpu.insn_addr = ToGuestAddr(&code[8]);
    cache->SetStop(stop_pc);
    ExecuteGuest(GetCurrentGuestThread()->state());
    cache->TestingClearStop(stop_pc);
    OptimizerThread::GetInstance()->WaitUntilIdleForTesting();
    return cache->GetHostCodePtr(callee)->load();
  };
  const auto checks = run(0);
  const auto masks = run(0xb4ULL << 56);
  EXPECT_NE(masks, checks);
  EXPECT_EQ(run(0xb4ULL << 56), masks);

  GuestMapShadow::GetInstance()->ClearExecutable(ToGuestAddr(code), sizeof(code));
}

}  // namespace

}  // namespace berberis
