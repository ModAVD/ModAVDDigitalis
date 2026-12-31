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

// Native code calls guest functions by their address, as it does after a guest library has put one
// of its functions into the GOT of a system library.

#include "gtest/gtest.h"

#if defined(__x86_64__)

#include <android/log.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <pthread.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xmmintrin.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <thread>
#include <vector>

#include "berberis/base/gettid.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_call.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_os_primitives/guest_signal_arch.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime/berberis.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/exclusive_monitor.h"

#include "guest_thread_manager_impl.h"
#include "guest_thread_map.h"

namespace berberis {

extern pthread_key_t g_guest_thread_key;

namespace {

// The tests run in processes of their own, where failures are told by the exit code.
#define REQUIRE(condition)                                                \
  do {                                                                    \
    if (!(condition)) {                                                   \
      fprintf(stderr, "%s:%d: not %s\n", __FILE__, __LINE__, #condition); \
      _exit(1);                                                           \
    }                                                                     \
  } while (0)

#define EXPECT_SUCCESS(...) EXPECT_EXIT((__VA_ARGS__)(), ::testing::ExitedWithCode(0), "")

// Call after InitBerberis, which makes the process ignore SIGALRM.
void SetTimeout() {
  signal(SIGALRM, SIG_DFL);
  alarm(60);
}

// Compilers cannot see through this, like through a GOT slot.
template <typename Func>
Func* InGot(const void* guest_function) {
  static void* volatile slot;
  slot = const_cast<void*>(guest_function);
  return reinterpret_cast<Func*>(slot);
}

template <size_t kSize>
void SetExecutable(const uint32_t (&code)[kSize]) {
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
}

alignas(8) const uint32_t kAdd[] = {
    0x8b010000,  // add x0, x0, x1
    0xd65f03c0,  // ret
};
using AddFunc = uint64_t(uint64_t, uint64_t);

struct alignas(16) Record {
  uint64_t x[8];
  double v[8][2];
  uint64_t stack[8];
  uint64_t sp;
  uint64_t unused;
  uint64_t x_results[2];
  double v_results[2][2];
};
static_assert(offsetof(Record, stack) == 192);
static_assert(offsetof(Record, sp) == 256);
static_assert(offsetof(Record, x_results) == 272);
static_assert(offsetof(Record, v_results) == 288);

Record g_record;

// Writes everything that may be an argument to g_record and returns the results from there.
const void* GetRecordArgs() {
  alignas(8) static uint32_t code[] = {
      0x58000289,  // ldr x9, &code[20]
      0xa9000520,  // stp x0, x1, [x9]
      0xa9010d22,  // stp x2, x3, [x9, #16]
      0xa9021524,  // stp x4, x5, [x9, #32]
      0xa9031d26,  // stp x6, x7, [x9, #48]
      0xad020520,  // stp q0, q1, [x9, #64]
      0xad030d22,  // stp q2, q3, [x9, #96]
      0xad041524,  // stp q4, q5, [x9, #128]
      0xad051d26,  // stp q6, q7, [x9, #160]
      0xad4047f0,  // ldp q16, q17, [sp]
      0xad064530,  // stp q16, q17, [x9, #192]
      0xad4147f0,  // ldp q16, q17, [sp, #32]
      0xad074530,  // stp q16, q17, [x9, #224]
      0x910003ea,  // mov x10, sp
      0xf900812a,  // str x10, [x9, #256]
      0xa9510520,  // ldp x0, x1, [x9, #272]
      0xad490520,  // ldp q0, q1, [x9, #288]
      0xd65f03c0,  // ret
      0xd503201f,  // nop
      0xd503201f,  // nop
      0,           // &g_record
      0,
  };
  const uint64_t record = ToGuestAddr(&g_record);
  memcpy(&code[20], &record, sizeof(record));
  SetExecutable(code);
  return code;
}

// uint64_t f(uint64_t arg) { return host_function(arg) + arg; }
template <size_t kIndex>
const void* GetCallHost(uint64_t (*host_function)(uint64_t)) {
  alignas(8) static uint32_t code[] = {
      0xa9be7bfd,  // stp x29, x30, [sp, #-32]!
      0xf9000bf3,  // str x19, [sp, #16]
      0x910003fd,  // mov x29, sp
      0xaa0003f3,  // mov x19, x0
      0x580000c9,  // ldr x9, &code[10]
      0xd63f0120,  // blr x9
      0x8b130000,  // add x0, x0, x19
      0xf9400bf3,  // ldr x19, [sp, #16]
      0xa8c27bfd,  // ldp x29, x30, [sp], #32
      0xd65f03c0,  // ret
      0,           // host_function
      0,
  };
  WrapHostFunction(host_function, "host_function");
  const uint64_t addr = ToGuestAddr(host_function);
  memcpy(&code[10], &addr, sizeof(addr));
  SetExecutable(code);
  return code;
}

TEST(NativeCallsGuest, Integers) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    const void* function = GetRecordArgs();
    g_record.x_results[0] = 0xfedcba9876543210;
    auto* six = InGot<uint64_t(uint64_t, int, const void*, uint64_t, short, uint64_t)>(function);
    REQUIRE(six(0x123456789abcdef0, -2, &g_record, ~0ULL, -5, 6) == 0xfedcba9876543210);
    REQUIRE(g_record.x[0] == 0x123456789abcdef0);
    REQUIRE(static_cast<int>(g_record.x[1]) == -2);
    REQUIRE(g_record.x[2] == ToGuestAddr(&g_record));
    REQUIRE(g_record.x[3] == ~0ULL);
    REQUIRE(static_cast<short>(g_record.x[4]) == -5);
    REQUIRE(g_record.x[5] == 6);
    REQUIRE(g_record.sp % 16 == 0);
    _exit(0);
  });
}

TEST(NativeCallsGuest, FloatingPoint) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    const void* function = GetRecordArgs();
    g_record.v_results[0][0] = -0.125;
    auto* mixed =
        InGot<double(double, int, double, float, uint64_t, double, double, double, double, double)>(
            function);
    REQUIRE(mixed(1.5, 11, 2.5, 3.5f, 12, 4.5, 5.5, 6.5, 7.5, 8.5) == -0.125);
    REQUIRE(g_record.v[0][0] == 1.5);
    REQUIRE(g_record.v[1][0] == 2.5);
    float third;
    memcpy(&third, g_record.v[2], sizeof(third));
    REQUIRE(third == 3.5f);
    for (int i = 3; i < 8; i++) {
      REQUIRE(g_record.v[i][0] == i + 1.5);
    }
    REQUIRE(static_cast<int>(g_record.x[0]) == 11);
    REQUIRE(g_record.x[1] == 12);

    auto* vectors = InGot<__m128(__m128, __m128)>(function);
    const __m128 one = _mm_setr_ps(1, 2, 3, 4), two = _mm_setr_ps(5, 6, 7, 8);
    g_record.v_results[0][1] = 17.25;
    const __m128 result = vectors(one, two);
    REQUIRE(memcmp(g_record.v[0], &one, sizeof(one)) == 0);
    REQUIRE(memcmp(g_record.v[1], &two, sizeof(two)) == 0);
    REQUIRE(memcmp(g_record.v_results[0], &result, sizeof(result)) == 0);
    _exit(0);
  });
}

TEST(NativeCallsGuest, StackArguments) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    const void* function = GetRecordArgs();
    auto* many = InGot<void(uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t,
                            uint64_t)>(function);
    many(100, 101, 102, 103, 104, 105, 106, 107, 108, 109, 110, 111, 112, 113, 114, 115);
    for (uint64_t i = 0; i < 8; i++) {
      REQUIRE(g_record.x[i] == 100 + i);
      REQUIRE(g_record.stack[i] == 108 + i);
    }
    REQUIRE(g_record.sp % 16 == 0);
    _exit(0);
  });
}

TEST(NativeCallsGuest, VariableArguments) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    const void* function = GetRecordArgs();
    g_record.x_results[0] = 7;
    auto* print = InGot<int(const char*, ...)>(function);
    REQUIRE(print("%d", 1, 2.5, 3L, 4.5, 5, 6, 7, 8L, 9L, 10L) == 7);
    REQUIRE(strcmp(reinterpret_cast<const char*>(g_record.x[0]), "%d") == 0);
    REQUIRE(static_cast<int>(g_record.x[1]) == 1);
    REQUIRE(g_record.x[2] == 3);
    REQUIRE(static_cast<int>(g_record.x[3]) == 5);
    REQUIRE(static_cast<int>(g_record.x[4]) == 6);
    REQUIRE(static_cast<int>(g_record.x[5]) == 7);
    REQUIRE(g_record.x[6] == 8);
    REQUIRE(g_record.x[7] == 9);
    REQUIRE(g_record.stack[0] == 10);
    REQUIRE(g_record.v[0][0] == 2.5);
    REQUIRE(g_record.v[1][0] == 4.5);
    _exit(0);
  });
}

TEST(NativeCallsGuest, PairsAsResults) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    const void* function = GetRecordArgs();
    g_record.x_results[0] = 21;
    g_record.x_results[1] = 22;
    g_record.v_results[0][0] = 23.5;
    g_record.v_results[1][0] = 24.5;
    struct Integers {
      uint64_t a, b;
    };
    struct Doubles {
      double a, b;
    };
    const Integers integers = InGot<Integers()>(function)();
    REQUIRE(integers.a == 21 && integers.b == 22);
    const Doubles doubles = InGot<Doubles()>(function)();
    REQUIRE(doubles.a == 23.5 && doubles.b == 24.5);
    _exit(0);
  });
}

// Returns 0 if function leaves the registers alone that a caller may rely on. The stack is off by
// offset (0 or 8) from the alignment that a call should have.
extern "C" [[gnu::naked]] uint64_t CheckSavedRegisters(const void* /* function */,
                                                       uint64_t /* offset */) {
  asm("push %rbp\n"
      "push %rbx\n"
      "push %r12\n"
      "push %r13\n"
      "push %r14\n"
      "push %r15\n"
      "sub $24, %rsp\n"
      "sub %rsi, %rsp\n"
      "mov %rdi, %rax\n"
      "mov $0x1111, %rbx\n"
      "mov $0x2222, %rbp\n"
      "mov $0x3333, %r12\n"
      "mov $0x4444, %r13\n"
      "mov $0x5555, %r14\n"
      "mov %rsp, %r15\n"
      "call *%rax\n"
      "sub %rsp, %r15\n"
      "xor $0x1111, %rbx\n"
      "xor $0x2222, %rbp\n"
      "xor $0x3333, %r12\n"
      "xor $0x4444, %r13\n"
      "xor $0x5555, %r14\n"
      "mov %r15, %rax\n"
      "or %rbx, %rax\n"
      "or %rbp, %rax\n"
      "or %r12, %rax\n"
      "or %r13, %rax\n"
      "or %r14, %rax\n"
      // Undo the offset.
      "add $15, %rsp\n"
      "and $-16, %rsp\n"
      "add $24, %rsp\n"
      "pop %r15\n"
      "pop %r14\n"
      "pop %r13\n"
      "pop %r12\n"
      "pop %rbx\n"
      "pop %rbp\n"
      "ret\n");
}

TEST(NativeCallsGuest, SavedRegisters) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    const void* function = GetRecordArgs();
    REQUIRE(CheckSavedRegisters(function, 0) == 0);
    REQUIRE(CheckSavedRegisters(function, 8) == 0);
    REQUIRE(g_record.sp % 16 == 0);
    _exit(0);
  });
}

// Rounding is up to the caller, on both sides.
TEST(NativeCallsGuest, RoundingMode) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    alignas(8) static const uint32_t divide[] = {
        0x1e611800,  // fdiv d0, d0, d1
        0xd65f03c0,  // ret
    };
    SetExecutable(divide);
    auto* function = InGot<double(double, double)>(divide);
    double nearest = function(1, 3), up;
    _MM_SET_ROUNDING_MODE(_MM_ROUND_UP);
    const unsigned before = _mm_getcsr() & ~_MM_EXCEPT_MASK;
    up = function(1, 3);
    const unsigned after = _mm_getcsr() & ~_MM_EXCEPT_MASK;
    _MM_SET_ROUNDING_MODE(_MM_ROUND_NEAREST);
    uint64_t bits;
    memcpy(&bits, &nearest, sizeof(bits));
    REQUIRE(bits == 0x3fd5555555555555);
    memcpy(&bits, &up, sizeof(bits));
    REQUIRE(bits == 0x3fd5555555555556);
    REQUIRE(before == after);
    _exit(0);
  });
}

int g_seen_errno;

uint64_t FailWithEagain(uint64_t) {
  g_seen_errno = errno;
  errno = EAGAIN;
  return -1;
}

// Guest code on Android has the same errno. Here a host function stands in for its access to it.
TEST(NativeCallsGuest, Errno) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    auto* function = InGot<uint64_t(uint64_t)>(GetCallHost<0>(FailWithEagain));
    // The first call attaches the thread and translates the function.
    for (int i = 0; i < 3; i++) {
      errno = ENOTTY;
      const uint64_t result = function(0);
      const int error = errno;
      REQUIRE(result == ~0ULL);
      REQUIRE(g_seen_errno == ENOTTY);
      REQUIRE(error == EAGAIN);
    }
    // A function that does not touch it.
    SetExecutable(kAdd);
    errno = ENOTTY;
    const uint64_t sum = InGot<AddFunc>(kAdd)(1, 2);
    const int error = errno;
    REQUIRE(sum == 3);
    REQUIRE(error == ENOTTY);
    _exit(0);
  });
}

// A function that gets hot is translated once more, by a thread that is started for this. The
// system calls for that may fail. That is not the business of the code that runs.
TEST(NativeCallsGuest, ErrnoWhenHot) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    // Without this call the optimizer cannot start.
    sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_process_vm_readv, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    const sock_fprog program{std::size(filter), filter};
    REQUIRE(prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) == 0);
    REQUIRE(prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program) == 0);
    SetExecutable(kAdd);
    for (uint64_t i = 0; i < 20000; i++) {
      errno = ENOTTY;
      const uint64_t sum = InGot<AddFunc>(kAdd)(i, 1);
      const int error = errno;
      REQUIRE(sum == i + 1);
      REQUIRE(error == ENOTTY);
    }
    _exit(0);
  });
}

uint64_t (*volatile g_nest)(uint64_t);

uint64_t Nest(uint64_t depth) {
  return depth == 0 ? 1000 : g_nest(depth - 1);
}

// Native code, a guest function called by address, native code called from there, and so on.
TEST(NativeCallsGuest, Nested) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    g_nest = InGot<uint64_t(uint64_t)>(GetCallHost<1>(Nest));
    // f(n) = f(n - 1) + n
    REQUIRE(g_nest(20) == 1000 + 20 * 21 / 2);
    // Like a system library that JNI code calls: the outermost call comes from the guest.
    GuestCall call;
    call.AddArgInt64(20);
    REQUIRE(call.RunResInt64(ToGuestAddr(reinterpret_cast<void*>(g_nest))) == 1000 + 20 * 21 / 2);
    _exit(0);
  });
}

TEST(NativeCallsGuest, ThreadIsAttachedAndStaysSo) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetExecutable(kAdd);
    std::thread([] {
      REQUIRE(FindCurrentThread() == nullptr);
      REQUIRE(InGot<AddFunc>(kAdd)(3, 4) == 7);
      GuestThread* thread = FindCurrentThread();
      REQUIRE(thread != nullptr);
      REQUIRE(InGot<AddFunc>(kAdd)(5, 6) == 11);
      REQUIRE(FindCurrentThread() == thread);
      REQUIRE(thread->guest_call_execution() == nullptr);
      // A raw clone on the same host TLS makes it look in the table of threads.
      BeginHostTlsSharing();
      REQUIRE(InGot<AddFunc>(kAdd)(7, 8) == 15);
      EndHostTlsSharing();
    }).join();
    _exit(0);
  });
}

// All threads are new, and so is the function.
TEST(NativeCallsGuest, FirstCallsInManyThreads) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetTimeout();
    constexpr int kNumFunctions = 200, kNumThreads = 16;
    static uint32_t code[kNumFunctions][32];
    for (auto& function : code) {
      std::copy(std::begin(kAdd), std::end(kAdd), function);
    }
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
    static std::atomic<int> ready, errors;
    for (auto& function : code) {
      ready = 0;
      std::vector<std::thread> threads;
      for (int i = 0; i < kNumThreads; i++) {
        threads.emplace_back([&function, i] {
          auto* add = reinterpret_cast<AddFunc*>(function);
          ready++;
          while (ready != kNumThreads) {
          }
          for (int j = 0; j < 10; j++) {
            if (add(i, j) != static_cast<uint64_t>(i + j)) {
              errors++;
            }
          }
        });
      }
      for (auto& thread : threads) {
        thread.join();
      }
    }
    REQUIRE(errors == 0);
    _exit(0);
  });
}

// Waits for a child to exit with 0.
bool Reap(pid_t pid) {
  const time_t begin = time(nullptr);
  int status = -1;
  while (waitpid(pid, &status, WNOHANG) == 0) {
    if (time(nullptr) > begin + 5) {
      fprintf(stderr, "child hangs\n");
      kill(pid, SIGKILL);
      return false;
    }
    usleep(50);
  }
  return status == 0;
}

// The first such call of a child, while other threads of the parent make them all the time.
[[noreturn]] void ForkAndCall(bool attached, pid_t (*make_child)()) {
  InitBerberis();
  // Each is new to the child. The parent uses the others.
  static uint32_t code[4096][16];
  for (auto& function : code) {
    std::copy(std::begin(kAdd), std::end(kAdd), function);
  }
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
  static std::atomic<int> calls;
  for (int i = 0; i < 3; i++) {
    std::thread([i] {
      for (unsigned j = i;; j += 3) {
        // Threads come and go, too.
        auto* add = reinterpret_cast<AddFunc*>(code[j % 2048]);
        if (j % 64 < 3) {
          std::thread([add] { REQUIRE(add(1, 2) == 3); }).join();
        }
        REQUIRE(add(j, 1) == j + 1ULL);
        calls++;
      }
    }).detach();
  }
  while (calls < 100) {
    usleep(20);
  }
  if (attached) {
    REQUIRE(reinterpret_cast<AddFunc*>(code[2048])(1, 1) == 2);
  }
  for (int i = 0; i < 300; i++) {
    const pid_t pid = make_child();
    if (pid == 0) {
      auto* add = reinterpret_cast<AddFunc*>(code[2049 + i]);
      const bool ok = add(i, 2) == i + 2ULL && add(i, 3) == i + 3ULL;
      _exit(ok ? 0 : 1);
    }
    REQUIRE(pid > 0);
    REQUIRE(Reap(pid));
  }
  _exit(0);
}

TEST(NativeCallsGuest, FirstCallInForkedChildOfNativeThread) {
  EXPECT_SUCCESS([] { ForkAndCall(false, fork); });
}

TEST(NativeCallsGuest, FirstCallInForkedChildOfGuestThread) {
  EXPECT_SUCCESS([] { ForkAndCall(true, fork); });
}

// What the guest's fork() does.
TEST(NativeCallsGuest, FirstCallInChildForkedByGuest) {
  EXPECT_SUCCESS([] {
    ForkAndCall(true, [] {
      GuestThread* thread = GetCurrentGuestThread();
      const pid_t pid = fork();
      if (pid == 0) {
        ResetCurrentGuestThreadAfterFork(thread);
      }
      return pid;
    });
  });
}

// What DoThunk___clone_for_fork in the libc proxy does.
uint64_t ForkForGuest(uint64_t) {
  GuestThread* thread = GetCurrentGuestThread();
  const pid_t pid = fork();
  if (pid == 0) {
    ResetCurrentGuestThreadAfterFork(thread);
  }
  return pid;
}

// On a real CPU, fork() is a syscall and so clears the exclusive monitor.
TEST(NativeCallsGuest, ForkedChildStartsWithoutReservation) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetTimeout();
    alignas(8) static uint32_t code[] = {
        0xa9be7bfd,  // stp x29, x30, [sp, #-32]!
        0xf9000bf3,  // str x19, [sp, #16]
        0x910003fd,  // mov x29, sp
        0xaa0003f3,  // mov x19, x0
        0xc85ffe6a,  // ldaxr x10, [x19]
        0x580000e9,  // ldr x9, &code[12]
        0xd63f0120,  // blr x9
        0xc80afe7f,  // stlxr w10, xzr, [x19]
        0xb9000a6a,  // str w10, [x19, #8]
        0xf9400bf3,  // ldr x19, [sp, #16]
        0xa8c27bfd,  // ldp x29, x30, [sp], #32
        0xd65f03c0,  // ret
        0,           // ForkForGuest
        0,
    };
    WrapHostFunction(ForkForGuest, "ForkForGuest");
    const uint64_t fork_addr = ToGuestAddr(ForkForGuest);
    memcpy(&code[12], &fork_addr, sizeof(fork_addr));
    SetExecutable(code);

    alignas(16) static uint64_t cells[4];
    // As if another thread was just in a store-exclusive.
    const GuestAddr locked_addr = ToGuestAddr(&cells[2]);
    std::atomic<uint64_t>* locked = GetExclusiveMonitorEntry(locked_addr);
    REQUIRE(TryLockExclusiveMonitor(locked_addr, GetExclusiveMonitorVersion(locked_addr)));
    const auto pid = static_cast<pid_t>(InGot<uint64_t(uint64_t*)>(code)(cells));
    REQUIRE(cells[1] == 1);
    if (pid == 0) {
      REQUIRE((*locked & 0xff) == 0);
      _exit(0);
    }
    REQUIRE(pid > 0);
    REQUIRE((*locked & 0xff) != 0);
    UnlockExclusiveMonitor(locked_addr);
    REQUIRE(Reap(pid));
    _exit(0);
  });
}

// Some shared memory calls keep the parent waiting: it must not lose its guest state.
TEST(NativeCallsGuest, CallInVforkedChild) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetExecutable(kAdd);
    static AddFunc* add = InGot<AddFunc>(kAdd);
    REQUIRE(add(1, 2) == 3);
    for (int i = 0; i < 100; i++) {
      static volatile uint64_t result;
      const pid_t pid = vfork();
      if (pid == 0) {
        result = add(3, 4);
        _exit(0);
      }
      REQUIRE(pid > 0);
      int status = -1;
      REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
      REQUIRE(result == 7);
      REQUIRE(add(5, 6) == 11);
    }
    _exit(0);
  });
}

// The child gets a copy of the parent's CPUState, which is only a part of the reservation.
TEST(NativeCallsGuest, VforkedChildStartsWithoutReservation) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    alignas(8) static const uint32_t code[] = {
        0xc801fc1f,  // stlxr w1, xzr, [x0]
        0x2a0103e0,  // mov w0, w1
        0xd65f03c0,  // ret
    };
    SetExecutable(code);
    static auto* func = InGot<uint32_t(uint64_t*)>(code);
    alignas(16) static uint64_t cell;
    REQUIRE(func(&cell) == 1);
    CPUState& cpu = GetCurrentGuestThread()->state()->cpu;
    cpu.reservation_address = ToGuestAddr(&cell);
    cpu.reservation_value = 0;
    // The reservation_version of a new ThreadState fails it anyway, so look at the address, too.
    GuestThread* clone =
        GuestThread::CreateClone(GetCurrentGuestThread(), /* share_signal_actions= */ true);
    REQUIRE(clone != nullptr);
    REQUIRE(clone->state()->cpu.reservation_address == 0);
    GuestThread::Destroy(clone);
    static volatile uint32_t result;
    const pid_t pid = vfork();
    if (pid == 0) {
      result = func(&cell);
      _exit(0);
    }
    REQUIRE(pid > 0);
    REQUIRE(Reap(pid));
    REQUIRE(result == 1);
    _exit(0);
  });
}

// The guest has its own handler for this signal, as apps with a crash reporter do. It must not see
// these calls.
TEST(NativeCallsGuest, GuestSignalHandlerIsNotCalled) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    alignas(8) static const uint32_t handler[] = {
        0xd2800120,  // mov x0, #9
        0xd2800bc8,  // mov x8, #94 (exit_group)
        0xd4000001,  // svc #0
    };
    SetExecutable(handler);
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    REQUIRE(SetGuestSignalHandler(SIGSEGV, &action, &old_action, &error));
    SetExecutable(kAdd);
    REQUIRE(InGot<AddFunc>(kAdd)(1, 2) == 3);
    g_nest = InGot<uint64_t(uint64_t)>(GetCallHost<2>(Nest));
    REQUIRE(g_nest(5) == 1000 + 15);
    _exit(0);
  });
}

TEST(NativeCallsGuest, WhileSignalsArrive) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    alignas(8) static uint32_t handler[] = {
        0x58000089,  // ldr x9, &handler[4]
        0xb940012a,  // ldr w10, [x9]
        0x1100054a,  // add w10, w10, #1
        0x14000003,  // b .+12
        0,           // &handled
        0,
        0xb900012a,  // str w10, [x9]
        0xd65f03c0,  // ret
    };
    static volatile uint32_t handled;
    const GuestAddr handled_addr = ToGuestAddr(const_cast<uint32_t*>(&handled));
    memcpy(&handler[4], &handled_addr, sizeof(handled_addr));
    SetExecutable(handler);
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    int error = 0;
    REQUIRE(SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error));
    SetTimeout();
    static const pid_t tid = syscall(SYS_gettid);
    std::thread([] {
      for (;;) {
        syscall(SYS_tgkill, getpid(), tid, SIGUSR1);
        usleep(20);
      }
    }).detach();
    g_nest = InGot<uint64_t(uint64_t)>(GetCallHost<3>(Nest));
    SetExecutable(kAdd);
    for (uint64_t i = 0; i < 100000; i++) {
      errno = i % 100;
      const uint64_t sum = InGot<AddFunc>(kAdd)(i, 1);
      const uint64_t error = errno;
      REQUIRE(sum == i + 1);
      REQUIRE(error == i % 100);
      if (i % 16 == 0) {
        REQUIRE(g_nest(3) == 1000 + 6);
      }
    }
    REQUIRE(handled > 100);
    _exit(0);
  });
}

// A signal handler starts and returns by an ERET, which clears the exclusive monitor.
TEST(NativeCallsGuest, SignalHandlerClearsExclusiveMonitor) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    static uint64_t cell;
    static std::atomic<uint32_t> handled;
    // The second one tries to use the reservation of the interrupted code.
    alignas(8) static uint32_t handlers[2][10] = {
        {
            0x580000c9,  // ldr x9, &handler[6]
            0x580000ea,  // ldr x10, &handler[8]
            0x5280002b,  // mov w11, #1
            0x1100056b,  // add w11, w11, #1
            0xb900012b,  // str w11, [x9]
            0xd65f03c0,  // ret
            0,           // &handled
            0,
            0,  // &cell
            0,
        },
        {
            0x580000c9,  // ldr x9, &handler[6]
            0x580000ea,  // ldr x10, &handler[8]
            0xc80bfd5f,  // stlxr w11, xzr, [x10]
            0x1100056b,  // add w11, w11, #1
            0xb900012b,  // str w11, [x9]
            0xd65f03c0,  // ret
            0,           // &handled
            0,
            0,  // &cell
            0,
        },
    };
    const GuestAddr addrs[] = {ToGuestAddr(&handled), ToGuestAddr(&cell)};
    for (auto& handler : handlers) {
      memcpy(&handler[6], addrs, sizeof(addrs));
      SetExecutable(handler);
    }
    SetTimeout();

    // Waits for the handler between a load-exclusive and its store-exclusive.
    alignas(8) static const uint32_t code[] = {
        0xc85ffc03,  // ldaxr x3, [x0]
        0x52800024,  // mov w4, #1
        0x889ffc24,  // stlr w4, [x1]
        0x88dffc45,  // ldar w5, [x2]
        0x34ffffe5,  // cbz w5, .-4
        0xc806fc03,  // stlxr w6, x3, [x0]
        0x2a0603e0,  // mov w0, w6
        0xd65f03c0,  // ret
    };
    SetExecutable(code);
    auto* func =
        InGot<uint32_t(uint64_t*, std::atomic<uint32_t>*, std::atomic<uint32_t>*)>(code);
    static std::atomic<uint32_t> has_loaded;
    handled = 1;
    REQUIRE(func(&cell, &has_loaded, &handled) == 0);

    for (const auto& handler : handlers) {
      Guest_sigaction action{}, old_action{};
      action.guest_sa_sigaction = ToGuestAddr(handler);
      action.sa_flags = SA_SIGINFO;
      int error = 0;
      REQUIRE(SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error));
      for (int i = 0; i < 100; i++) {
        handled = 0;
        has_loaded = 0;
        const pid_t tid = syscall(SYS_gettid);
        std::thread sender([tid] {
          while (!has_loaded) {
          }
          syscall(SYS_tgkill, getpid(), tid, SIGUSR1);
        });
        REQUIRE(func(&cell, &has_loaded, &handled) == 1);
        REQUIRE(handled == 2);
        sender.join();
      }
    }
    _exit(0);
  });
}

// The first call in a process is logged. A guest signal handler must not run within that: it has to
// be translated and may log, too, and then waits for a lock that its own thread holds.
TEST(NativeCallsGuest, NoGuestSignalHandlerWhileLogging) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    alignas(8) static uint32_t handler[] = {
        0x58000069,  // ldr x9, &handler[3]
        0xb9000120,  // str w0, [x9]
        0xd65f03c0,  // ret
        0,           // &handled
        0,
        0,
    };
    static volatile uint32_t handled;
    static bool logged;
    const GuestAddr handled_addr = ToGuestAddr(const_cast<uint32_t*>(&handled));
    memcpy(&handler[3], &handled_addr, sizeof(handled_addr));
    SetExecutable(handler);
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    REQUIRE(SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error));
    SetExecutable(kAdd);
    __android_log_set_logger([](const __android_log_message* message) {
      if (strstr(message->message, "by its address") != nullptr) {
        raise(SIGUSR1);
        REQUIRE(handled == 0);
        logged = true;
      }
    });
    REQUIRE(InGot<AddFunc>(kAdd)(3, 4) == 7);
    REQUIRE(logged);
    REQUIRE(handled == SIGUSR1);
    _exit(0);
  });
}

extern "C" [[gnu::naked]] uint64_t CallOnStack(const void* /* function */, void* /* stack_top */) {
  asm("push %rbp\n"
      "mov %rsp, %rbp\n"
      "mov %rsi, %rsp\n"
      "mov %rdi, %rax\n"
      "mov $30, %edi\n"
      "mov $12, %esi\n"
      "call *%rax\n"
      "mov %rbp, %rsp\n"
      "pop %rbp\n"
      "ret\n");
}

// There may be nothing to read behind the return address.
TEST(NativeCallsGuest, AtTheEndOfTheStack) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    const size_t page = getpagesize(), size = 256 * page;
    char* stack = static_cast<char*>(
        mmap(nullptr, size + page, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    REQUIRE(stack != MAP_FAILED);
    REQUIRE(mprotect(stack + size, page, PROT_NONE) == 0);
    SetExecutable(kAdd);
    REQUIRE(CallOnStack(kAdd, stack + size) == 42);
    REQUIRE(CallOnStack(kAdd, stack + size - 32) == 42);
    REQUIRE(munmap(stack + size, page) == 0);
    REQUIRE(CallOnStack(kAdd, stack + size) == 42);
    _exit(0);
  });
}

// --- What the guest function does with the native one it has replaced ---

struct Large {
  uint64_t values[5];
};

Large Original(Large large,
               int integer,
               double d0,
               double d1,
               double d2,
               double d3,
               double d4,
               double d5,
               double d6,
               double d7,
               double d8,
               double d9,
               long double extended,
               uint64_t i1,
               uint64_t i2,
               uint64_t i3,
               uint64_t i4,
               uint64_t i5,
               uint64_t i6) {
  const bool ok = integer == -1 && d0 == 0.5 && d1 == 1.5 && d2 == 2.5 && d3 == 3.5 && d4 == 4.5 &&
                  d5 == 5.5 && d6 == 6.5 && d7 == 7.5 && d8 == 8.5 && d9 == 9.5 &&
                  extended == 10.5L && i1 == 1 && i2 == 2 && i3 == 3 && i4 == 4 && i5 == 5 &&
                  i6 == 6;
  for (auto& value : large.values) {
    value = ok ? value + 1 : 0;
  }
  errno = ERANGE;
  return large;
}

double OriginalSum(int count, ...) {
  va_list args;
  va_start(args, count);
  double sum = 0;
  for (int i = 0; i < count; i++) {
    sum += va_arg(args, int);
    sum += va_arg(args, double);
  }
  va_end(args);
  return sum;
}

int g_num_native_calls;

bool CallNativeIfHook(ThreadState* state) {
  const auto* execution = GetGuestThread(*state)->guest_call_execution();
  if (execution == nullptr || !execution->called_by_address) {
    return false;
  }
  g_num_native_calls++;
  CallNativeFunction(state);
  return true;
}

// A function that goes on with the one at *original, with all arguments as they are.
const void* GetPassOn(const void* original) {
  uint32_t code[] = {
      0x58000050,  // ldr x16, &code[2]
      0xd61f0200,  // br x16
      0,           // original
      0,
  };
  memcpy(&code[2], &original, sizeof(original));
  static uint32_t* next = static_cast<uint32_t*>(
      mmap(nullptr, getpagesize(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  uint32_t* function = next;
  next += std::size(code);
  memcpy(function, code, sizeof(code));
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(function), sizeof(code));
  return function;
}

TEST(NativeCallsGuest, PassesOnToNativeFunction) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetHandleNoExecHook(CallNativeIfHook);
    auto* original = InGot<decltype(Original)>(GetPassOn(reinterpret_cast<void*>(Original)));
    for (int i = 0; i < 3; i++) {
      errno = 0;
      const Large large = original({{10, 20, 30, 40, 50}},
                                   -1,
                                   0.5,
                                   1.5,
                                   2.5,
                                   3.5,
                                   4.5,
                                   5.5,
                                   6.5,
                                   7.5,
                                   8.5,
                                   9.5,
                                   10.5L,
                                   1,
                                   2,
                                   3,
                                   4,
                                   5,
                                   6);
      const int error = errno;
      REQUIRE(error == ERANGE);
      for (uint64_t j = 0; j < 5; j++) {
        REQUIRE(large.values[j] == 10 * j + 11);
      }
    }
    auto* sum = InGot<decltype(OriginalSum)>(GetPassOn(reinterpret_cast<void*>(OriginalSum)));
    REQUIRE(sum(0) == 0);
    REQUIRE(sum(6, 1, 0.5, 2, 1.5, 3, 2.5, 4, 3.5, 5, 4.5, 6, 5.5) == 39);
    REQUIRE(
        sum(10, 1, 0.5, 2, 1.5, 3, 2.5, 4, 3.5, 5, 4.5, 6, 5.5, 7, 6.5, 8, 7.5, 9, 8.5, 10, 9.5) ==
        105);
    REQUIRE(g_num_native_calls == 6);
    _exit(0);
  });
}

// --- The child of a vfork() by native code shares the parent's memory and TLS ---

// Ends the child in the way that never returns through the call. Only returns if that fails.
void ExecTrue(int (*exec)(const char*, char* const*, char* const*)) {
  char name[] = "true";
  char* argv[] = {name, nullptr};
  char* envp[] = {nullptr};
  for (const char* path : {"/system/bin/true", "/bin/true", "/usr/bin/true"}) {
    exec(path, argv, envp);
  }
}

decltype(execve)* g_exec;

// What calls leave as it was in the guest thread.
struct GuestThreadView {
  GuestThread* thread;
  CPUState cpu;
  GuestCallExecution* execution;
  GuestAddr tls;
  uint8_t pending_signals;

  static GuestThreadView Get() {
    GuestThread* thread = GetCurrentGuestThread();
    ThreadState* state = thread->state();
    return {thread,
            state->cpu,
            thread->guest_call_execution(),
            GetTlsAddr(*state),
            GetPendingSignalsStatusAtomic(*state)};
  }

  bool operator==(const GuestThreadView& other) const {
    return thread == other.thread && execution == other.execution && tls == other.tls &&
           pending_signals == other.pending_signals && cpu.sp == other.cpu.sp &&
           cpu.insn_addr == other.cpu.insn_addr &&
           // x18 is the shadow call stack.
           std::equal(cpu.x + 18, cpu.x + 31, other.cpu.x + 18);
  }
};

uint64_t RecordGuestStack(uint64_t arg) {
  *ToHostAddr<GuestAddr>(arg) = GetCurrentGuestThread()->state()->cpu.sp;
  return 0;
}

// The guest calls this, as JNI code calls a system library which starts a program.
uint64_t VforkAndExec(uint64_t arg) {
  auto* record_stack = InGot<uint64_t(uint64_t)>(GetCallHost<7>(RecordGuestStack));
  const GuestThreadView before = GuestThreadView::Get();
  static GuestAddr first_child_sp, child_sp;
  for (int i = 0; i < 20; i++) {
    const pid_t pid = vfork();
    if (pid == 0) {
      // Calls that return, then one that does not.
      REQUIRE(InGot<AddFunc>(kAdd)(3, 4) == 7);
      record_stack(ToGuestAddr(&child_sp));
      ExecTrue(g_exec);
      _exit(1);
    }
    REQUIRE(pid > 0);
    int status = -1;
    REQUIRE(waitpid(pid, &status, 0) == pid);
    REQUIRE(status == 0);
    // No child finds anything of the one before it.
    if (i == 0) {
      first_child_sp = child_sp;
    }
    REQUIRE(child_sp == first_child_sp);
    if (i % 3 == 0) {
      // Not every time, as it cleans up.
      REQUIRE(InGot<AddFunc>(kAdd)(5, 6) == 11);
      REQUIRE(GuestThreadView::Get() == before);
      // Its host TLS and the table both have the thread.
      auto* map = GuestThreadMap::GetInstance();
      REQUIRE(map->RemoveThread(GettidSyscall()) == before.thread);
      REQUIRE(FindCurrentThread() == before.thread);
      map->InsertThread(GettidSyscall(), before.thread);
    }
  }
  return arg * 2;
}

TEST(NativeCallsGuest, VforkedChildCallsExecInGuestCall) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetHandleNoExecHook(CallNativeIfHook);
    SetExecutable(kAdd);
    g_exec = InGot<decltype(execve)>(GetPassOn(reinterpret_cast<void*>(execve)));
    // f(arg) = VforkAndExec(arg) + arg, with arg kept in the guest's x19 meanwhile.
    const GuestAddr function = ToGuestAddr(GetCallHost<5>(VforkAndExec));
    for (uint64_t i = 1; i < 4; i++) {
      GuestCall call;
      call.AddArgInt64(i);
      REQUIRE(call.RunResInt64(function) == 3 * i);
      // The same if native code has called the outer function by its address, too.
      REQUIRE(InGot<uint64_t(uint64_t)>(ToHostAddr<void>(function))(i) == 3 * i);
    }
    _exit(0);
  });
}

TEST(NativeCallsGuest, VforkedChildOfUnattachedThread) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetHandleNoExecHook(CallNativeIfHook);
    SetExecutable(kAdd);
    g_exec = InGot<decltype(execve)>(GetPassOn(reinterpret_cast<void*>(execve)));
    for (const bool exec : {false, true}) {
      for (const bool attach : {false, true}) {
        std::thread([exec, attach] {
          for (int i = 0; i < 20; i++) {
            const pid_t pid = vfork();
            if (pid == 0) {
              REQUIRE(InGot<AddFunc>(kAdd)(3, 4) == 7);
              if (exec) {
                ExecTrue(g_exec);
              }
              _exit(exec ? 1 : 0);
            }
            REQUIRE(pid > 0);
            int status = -1;
            REQUIRE(waitpid(pid, &status, 0) == pid);
            REQUIRE(status == 0);
            // The parent is as unattached as before.
            REQUIRE(FindCurrentThread() == nullptr);
            REQUIRE(pthread_getspecific(g_guest_thread_key) == nullptr);
          }
          if (attach) {
            REQUIRE(InGot<AddFunc>(kAdd)(5, 6) == 11);
            GuestThread* thread = FindCurrentThread();
            REQUIRE(thread != nullptr);
            REQUIRE(GuestThreadMap::GetInstance()->FindThread(GettidSyscall()) == thread);
            REQUIRE(pthread_getspecific(g_guest_thread_key) == thread);
          }
          // Its end removes the thread from the table, if it is there.
        }).join();
      }
    }
    _exit(0);
  });
}

TEST(NativeCallsGuest, VforkedChildExitsInGuestFunction) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetExecutable(kAdd);
    // One ends the thread, the other the process. For a process of one thread it is the same.
    alignas(8) static const uint32_t exits[][4] = {
        {0xd2800ba8, 0xd4000001},  // mov x8, #93 (exit); svc #0
        {0xd2800bc8, 0xd4000001},  // mov x8, #94 (exit_group); svc #0
    };
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(exits), sizeof(exits));
    const GuestThreadView before = GuestThreadView::Get();
    for (const auto& code : exits) {
      const pid_t pid = vfork();
      if (pid == 0) {
        InGot<void(int)>(code)(42);
        _exit(1);
      }
      REQUIRE(pid > 0);
      int status = -1;
      REQUIRE(waitpid(pid, &status, 0) == pid);
      REQUIRE(WIFEXITED(status) && WEXITSTATUS(status) == 42);
      REQUIRE(InGot<AddFunc>(kAdd)(5, 6) == 11);
      REQUIRE(GuestThreadView::Get() == before);
    }
    _exit(0);
  });
}

// Everything in the call sees the child's own guest thread, which is on the parent's guest TLS.
TEST(NativeCallsGuest, GuestThreadOfVforkedChild) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetExecutable(kAdd);
    static GuestThreadView child, nested;
    static auto* look = +[](uint64_t depth) -> uint64_t {
      (depth == 0 ? child : nested) = GuestThreadView::Get();
      REQUIRE(FindCurrentThread() == GetCurrentGuestThread());
      if (depth == 0) {
        REQUIRE(InGot<AddFunc>(kAdd)(3, 4) == 7);
        GuestCall call;
        call.AddArgInt64(1);
        call.RunVoid(ToGuestAddr(reinterpret_cast<void*>(g_nest)));
      }
      return 0;
    };
    g_nest = InGot<uint64_t(uint64_t)>(GetCallHost<6>(look));
    const GuestThreadView before = GuestThreadView::Get();
    const pid_t pid = vfork();
    if (pid == 0) {
      g_nest(0);
      _exit(0);
    }
    REQUIRE(pid > 0);
    int status = -1;
    REQUIRE(waitpid(pid, &status, 0) == pid && status == 0);
    REQUIRE(child.thread != before.thread);
    REQUIRE(child.tls == before.tls);
    REQUIRE(nested.thread == child.thread);
    REQUIRE(GuestThreadView::Get() == before);
    _exit(0);
  });
}

// --- Guest functions in the place of fork() and vfork() ---

GuestThread* g_forking_thread;

// Runs in the guest function right after the fork, in both processes.
uint64_t CheckGuestThreadAfterFork(uint64_t pid) {
  REQUIRE(FindCurrentThread() == g_forking_thread);
  REQUIRE(GetCurrentGuestThread() == g_forking_thread);
  REQUIRE(GuestThreadMap::GetInstance()->FindThread(GettidSyscall()) == g_forking_thread);
  // Native code and the guest call each other as before.
  REQUIRE(InGot<AddFunc>(kAdd)(5, 6) == 11);
  return pid;
}

// pid_t f() { return CheckGuestThreadAfterFork(make_child()); }
pid_t (*GetForkHook(pid_t (*make_child)()))() {
  alignas(8) static uint32_t code[] = {
      0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
      0x910003fd,  // mov x29, sp
      0x580000c9,  // ldr x9, &code[8]
      0xd63f0120,  // blr x9
      0x580000c9,  // ldr x9, &code[10]
      0xd63f0120,  // blr x9
      0xa8c17bfd,  // ldp x29, x30, [sp], #16
      0xd65f03c0,  // ret
      0,           // make_child
      0,
      0,  // CheckGuestThreadAfterFork
      0,
  };
  WrapHostFunction(CheckGuestThreadAfterFork, "CheckGuestThreadAfterFork");
  auto* check = &CheckGuestThreadAfterFork;
  memcpy(&code[8], &make_child, sizeof(make_child));
  memcpy(&code[10], &check, sizeof(check));
  SetExecutable(code);
  return InGot<pid_t()>(code);
}

[[noreturn]] void TestForkHook(pid_t (*make_child)()) {
  InitBerberis();
  SetHandleNoExecHook(CallNativeIfHook);
  SetExecutable(kAdd);
  auto* hooked_fork = GetForkHook(make_child);
  g_forking_thread = GetCurrentGuestThread();
  const GuestThreadView before = GuestThreadView::Get();
  for (int i = 0; i < 20; i++) {
    const pid_t pid = hooked_fork();
    REQUIRE(pid >= 0);
    REQUIRE(GuestThreadView::Get() == before);
    if (pid == 0) {
      // And once more.
      const pid_t grandchild = hooked_fork();
      REQUIRE(grandchild >= 0);
      REQUIRE(grandchild == 0 || Reap(grandchild));
      _exit(0);
    }
    REQUIRE(Reap(pid));
  }
  _exit(0);
}

TEST(NativeCallsGuest, PassesOnToFork) {
  EXPECT_SUCCESS([] { TestForkHook(fork); });
}

TEST(NativeCallsGuest, PassesOnToVfork) {
  EXPECT_SUCCESS([] { TestForkHook(vfork); });
}

// A child of vfork() that goes on in a child of its own.
TEST(NativeCallsGuest, VforkedChildForks) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetHandleNoExecHook(CallNativeIfHook);
    SetExecutable(kAdd);
    static auto* hooked_fork =
        InGot<pid_t()>(GetPassOn(reinterpret_cast<void*>(static_cast<pid_t (*)()>(fork))));
    const GuestThreadView before = GuestThreadView::Get();
    for (int i = 0; i < 20; i++) {
      const pid_t pid = vfork();
      if (pid == 0) {
        const pid_t grandchild = hooked_fork();
        REQUIRE(InGot<AddFunc>(kAdd)(3, 4) == 7);
        if (grandchild == 0) {
          REQUIRE(GuestThreadMap::GetInstance()->FindThread(GettidSyscall()) ==
                  GetCurrentGuestThread());
          _exit(0);
        }
        _exit(grandchild > 0 && Reap(grandchild) ? 0 : 1);
      }
      REQUIRE(pid > 0);
      REQUIRE(Reap(pid));
      REQUIRE(InGot<AddFunc>(kAdd)(5, 6) == 11);
      REQUIRE(GuestThreadView::Get() == before);
    }
    _exit(0);
  });
}

// --- More of what guest functions do with the native one ---

// Memory that native code maps through such a function stays executable for native code.
TEST(NativeCallsGuest, MmapForNativeCode) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetHandleNoExecHook(CallNativeIfHook);
    auto* map = InGot<decltype(mmap)>(GetPassOn(reinterpret_cast<void*>(mmap)));
    void* page = map(nullptr,
                     getpagesize(),
                     PROT_READ | PROT_WRITE | PROT_EXEC,
                     MAP_PRIVATE | MAP_ANONYMOUS,
                     -1,
                     0);
    REQUIRE(page != MAP_FAILED);
    REQUIRE(!GuestMapShadow::GetInstance()->IsExecutable(ToGuestAddr(page), 1));
    static const uint8_t code[] = {0xb8, 42, 0, 0, 0, 0xc3};  // mov $42, %eax; ret
    memcpy(page, code, sizeof(code));
    REQUIRE(reinterpret_cast<int (*)()>(page)() == 42);
    errno = 0;
    REQUIRE(map(nullptr, 0, PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED);
    REQUIRE(errno == EINVAL);
    _exit(0);
  });
}

// Only the function that native code has called by address stands for a native one, not what runs
// before it or in a further call below it.
TEST(NativeCallsGuest, OnlyMarksTheInnermostCall) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    static int marked, unmarked;
    static auto* check = +[](uint64_t arg) -> uint64_t {
      (GetCurrentGuestThread()->guest_call_execution()->called_by_address ? marked : unmarked)++;
      if (arg != 0) {
        GuestCall call;
        call.AddArgInt64(0);
        call.RunVoid(ToGuestAddr(reinterpret_cast<void*>(g_nest)));
      }
      return 0;
    };
    g_nest = InGot<uint64_t(uint64_t)>(GetCallHost<4>(check));
    g_nest(1);
    REQUIRE(marked == 1 && unmarked == 1);
    GuestCall call;
    call.AddArgInt64(0);
    call.RunVoid(ToGuestAddr(reinterpret_cast<void*>(g_nest)));
    REQUIRE(marked == 1 && unmarked == 2);
    _exit(0);
  });
}

// --- Which calls are taken over ---

// What the first fault that is no call has to look like.
struct ExpectedFault {
  int num_redirected;  // Calls that are taken over before it.
  int code;
  const void* addr;
  bool is_fetch;  // Of an instruction. Then addr is the pc.
};

ExpectedFault g_expected_fault;
int g_num_redirected;
int g_num_rejected;
struct sigaction g_next_action;

// Runs before the handler of Berberis and asks RedirectNativeCallToGuest itself. That a process
// dies of SIGSEGV does not tell whether the fault was left alone, or taken for a call that crashed
// then.
void WatchRedirect(int sig, siginfo_t* info, void* context) {
  auto& gregs = static_cast<ucontext_t*>(context)->uc_mcontext.gregs;
  gregset_t expected_gregs;
  memcpy(expected_gregs, gregs, sizeof(gregs));
  const auto pc = static_cast<uintptr_t>(gregs[REG_RIP]);
  const int old_errno = errno;
  constexpr int kErrno = 4321;
  errno = kErrno;

  const bool redirected = RedirectNativeCallToGuest(sig, info, context);
  REQUIRE(errno == kErrno);
  errno = old_errno;
  if (redirected) {
    expected_gregs[REG_R11] = pc;
    expected_gregs[REG_RIP] = reinterpret_cast<greg_t>(&berberis_entry_NativeCallsGuest);
  }
  REQUIRE(memcmp(gregs, expected_gregs, sizeof(gregs)) == 0);
  if (redirected) {
    g_num_redirected++;
    REQUIRE(g_num_redirected <= g_expected_fault.num_redirected);
    return;
  }

  if (g_num_rejected++ == 0) {
    REQUIRE(g_num_redirected == g_expected_fault.num_redirected);
    REQUIRE(info->si_code == g_expected_fault.code);
    REQUIRE(info->si_addr == g_expected_fault.addr);
    REQUIRE((pc == reinterpret_cast<uintptr_t>(info->si_addr)) == g_expected_fault.is_fetch);
    fprintf(stderr, "left alone\n");
  }
  g_next_action.sa_sigaction(sig, info, context);
}

// Call after InitBerberis.
void WatchRedirects(const ExpectedFault& expected_fault) {
  g_expected_fault = expected_fault;
  REQUIRE(sigaction(SIGSEGV, nullptr, &g_next_action) == 0);
  REQUIRE((g_next_action.sa_flags & SA_SIGINFO) != 0);
  struct sigaction action = g_next_action;
  action.sa_sigaction = WatchRedirect;
  REQUIRE(sigaction(SIGSEGV, &action, nullptr) == 0);
  // Some of these processes crash. A core dump with all the address space that is reserved takes
  // half a minute.
  REQUIRE(prctl(PR_SET_DUMPABLE, 0, 0, 0, 0) == 0);
}

TEST(NativeCallsGuest, EachCallIsTakenOverOnce) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetExecutable(kAdd);
    WatchRedirects({.num_redirected = 5});
    for (uint64_t i = 0; i < 5; i++) {
      REQUIRE(InGot<AddFunc>(kAdd)(i, 10) == i + 10);
      REQUIRE(g_num_redirected == static_cast<int>(i + 1));
    }
    REQUIRE(g_num_rejected == 0);
    _exit(0);
  });
}

// A wrong address that is one of guest code cannot be told from the right one. It is as on a
// device: whatever is there runs.
TEST(NativeCallsGuest, AnyInstructionCanBeCalled) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetExecutable(kAdd);
    WatchRedirects({.num_redirected = 1});
    REQUIRE(InGot<AddFunc>(&kAdd[1])(3, 4) == 3);  // Only the ret.
    REQUIRE(g_num_redirected == 1 && g_num_rejected == 0);
    _exit(0);
  });
  EXPECT_EXIT(([] {
                InitBerberis();
                alignas(8) static const uint32_t undefined[] = {0, 0};  // udf #0
                SetExecutable(undefined);
                WatchRedirects({.num_redirected = 1});
                InGot<void()>(undefined)();
                _exit(0);
              }()),
              ::testing::KilledBySignal(SIGILL),
              "");
}

// --- Everything else is an error as before ---

void* MapPage(int prot) {
  void* page =
      mmap(nullptr, getpagesize(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  REQUIRE(page != MAP_FAILED);
  for (int i = 0; i < getpagesize() / 4; i++) {
    static_cast<uint32_t*>(page)[i] = 0xd65f03c0;  // ret
  }
  REQUIRE(mprotect(page, getpagesize(), prot) == 0);
  return page;
}

// The code has to call WatchRedirects. The process dies of the fault that this expects.
#define EXPECT_SEGV(...) \
  EXPECT_EXIT(((__VA_ARGS__)(), _exit(0)), ::testing::KilledBySignal(SIGSEGV), "left alone\n")

TEST(NativeCallsGuest, DataIsNoFunction) {
  EXPECT_SEGV([] {
    InitBerberis();
    void* page = MapPage(PROT_READ);
    WatchRedirects({.code = SEGV_ACCERR, .addr = page, .is_fetch = true});
    InGot<void()>(page)();
  });
}

TEST(NativeCallsGuest, UnmappedMemoryIsNoFunction) {
  EXPECT_SEGV([] {
    InitBerberis();
    void* page = MapPage(PROT_READ);
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(page), getpagesize());
    munmap(page, getpagesize());
    WatchRedirects({.code = SEGV_MAPERR, .addr = page, .is_fetch = true});
    InGot<void()>(page)();
  });
}

TEST(NativeCallsGuest, NullIsNoFunction) {
  EXPECT_SEGV([] {
    InitBerberis();
    WatchRedirects({.code = SEGV_MAPERR, .addr = nullptr, .is_fetch = true});
    InGot<void()>(nullptr)();
  });
}

TEST(NativeCallsGuest, MisalignedAddressIsNoFunction) {
  EXPECT_SEGV([] {
    InitBerberis();
    char* page = static_cast<char*>(MapPage(PROT_READ));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(page), getpagesize());
    WatchRedirects({.code = SEGV_ACCERR, .addr = page + 2, .is_fetch = true});
    InGot<void()>(page + 2)();
  });
}

TEST(NativeCallsGuest, DataAccessIsNoCall) {
  EXPECT_SEGV([] {
    InitBerberis();
    char* page = static_cast<char*>(MapPage(PROT_READ));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(page), getpagesize());
    WatchRedirects({.code = SEGV_ACCERR, .addr = page});
    *static_cast<volatile char*>(page) = 1;
  });
}

// Returns to a guest function, as after an overflow of a buffer on the stack.
extern "C" [[gnu::naked]] void ReturnTo(const void* /* function */, uint64_t /* next */) {
  asm("push %rsi\n"
      "push %rdi\n"
      "ret\n");
}

TEST(NativeCallsGuest, ReturnIsNoCall) {
  EXPECT_SEGV([] {
    InitBerberis();
    SetExecutable(kAdd);
    WatchRedirects({.code = SEGV_ACCERR, .addr = kAdd, .is_fetch = true});
    ReturnTo(kAdd, 0);
  });
  EXPECT_SEGV([] {
    InitBerberis();
    SetExecutable(kAdd);
    static const uint8_t data[64] = {};
    WatchRedirects({.code = SEGV_ACCERR, .addr = kAdd, .is_fetch = true});
    ReturnTo(kAdd, ToGuestAddr(&data[32]));
  });
}

// Translated code goes to guest code through the translation cache. If it ends up at the address
// itself, it is broken.
TEST(NativeCallsGuest, TranslatedCodeDoesNotCallByAddress) {
  EXPECT_SUCCESS([] {
    InitBerberis();
    SetExecutable(kAdd);
    static ThreadState* state = GetCurrentGuestThread()->state();
    REQUIRE(sigaction(SIGSEGV, nullptr, &g_next_action) == 0);
    struct sigaction action = g_next_action;
    action.sa_sigaction = [](int sig, siginfo_t* info, void* context) {
      SetResidence(*state, kInsideGeneratedCode);
      REQUIRE(!RedirectNativeCallToGuest(sig, info, context));
      // The very same fault is a call otherwise.
      SetResidence(*state, kOutsideGeneratedCode);
      REQUIRE(RedirectNativeCallToGuest(sig, info, context));
    };
    REQUIRE(sigaction(SIGSEGV, &action, nullptr) == 0);
    REQUIRE(InGot<AddFunc>(kAdd)(3, 4) == 7);
    _exit(0);
  });
}

// A guest function that crashes does so after it has been called by address, too. The fault is the
// one of its load.
TEST(NativeCallsGuest, CrashInGuestFunction) {
  EXPECT_SEGV([] {
    InitBerberis();
    alignas(8) static const uint32_t load[] = {
        0xf9400000,  // ldr x0, [x0]
        0xd65f03c0,  // ret
    };
    SetExecutable(load);
    WatchRedirects({.num_redirected = 1, .code = SEGV_MAPERR, .addr = reinterpret_cast<void*>(16)});
    InGot<uint64_t(uint64_t)>(load)(16);
  });
}
}  // namespace

}  // namespace berberis

#endif  // defined(__x86_64__)
