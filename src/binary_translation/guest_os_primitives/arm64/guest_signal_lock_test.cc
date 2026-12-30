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

// Outside of generated code guest signal handlers run right away. They must not wait for a lock
// that the interrupted code holds.

#include "gtest/gtest.h"

#include <cxxabi.h>
#include <linux/futex.h>
#include <linux/sched.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <mutex>
#include <thread>

#include "berberis/base/config.h"
#include "berberis/base/mmap.h"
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
#include "berberis/runtime_primitives/code_pool.h"
#include "berberis/runtime_primitives/guest_function_wrapper_impl.h"
#include "berberis/runtime_primitives/host_function_wrapper_impl.h"
#include "berberis/runtime_primitives/optimizer_thread.h"
#include "berberis/runtime_primitives/translation_cache.h"

#include "guest_thread_manager_impl.h"

namespace berberis {

namespace {

// A handler that has to be translated in part each time it runs.
GuestAddr GetNewCodeHandler() {
  static uint32_t rets[1 << 17];
  std::fill(std::begin(rets), std::end(rets), 0xd65f03c0);
  static uint32_t* next = rets;
  alignas(8) static uint32_t handler[8] = {
      0x580000c9,  // ldr x9, &handler[6]
      0xf940012a,  // ldr x10, [x9]
      0x9100114b,  // add x11, x10, #4
      0xf900012b,  // str x11, [x9]
      0xd61f0140,  // br x10  (to a ret that has not been translated)
  };
  const GuestAddr next_addr = ToGuestAddr(&next);
  memcpy(&handler[6], &next_addr, sizeof(next_addr));
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(rets), sizeof(rets));
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
  return ToGuestAddr(handler);
}

// Runs body, which returns whether all went well, while the thread gets a signal every period
// microseconds. Exits with 0 then, and with 2 if the thread hangs.
// A thread that is not a guest thread becomes one for each signal. That may take longer than a short
// period, and then the thread hardly gets to run body at all. So it is a guest thread from the
// start, unless the test is about one that is not and has a long period.
template <typename Body>
[[noreturn]] void RunWhileSignalsArrive(GuestAddr (*get_handler)(),
                                        const Body& body,
                                        int period = 20,
                                        bool is_guest_thread = true) {
  InitBerberis();
  if (is_guest_thread) {
    GetCurrentGuestThread();
  }
  static GuestAddr handler;
  handler = get_handler();
  static std::atomic<bool> started = false;
  static std::atomic<bool> stop = false;
  static const pid_t tid = syscall(SYS_gettid);
  pthread_t thread;
  if (pthread_create(
          &thread,
          nullptr,
          [](void* arg) -> void* {
            // This makes the thread that calls it a guest thread, so the other one must not.
            Guest_sigaction action{}, old_action{};
            action.guest_sa_sigaction = handler;
            action.sa_flags = SA_SIGINFO | SA_RESTART;
            int error = 0;
            if (!SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error)) {
              _exit(3);
            }
            started = true;
            const time_t begin = time(nullptr);
            while (!stop) {
              if (time(nullptr) > begin + 20) {
                _exit(2);
              }
              syscall(SYS_tgkill, getpid(), tid, SIGUSR1);
              usleep(*static_cast<int*>(arg));
            }
            return nullptr;
          },
          &period) != 0) {
    _exit(3);
  }
  while (!started) {
    usleep(20);
  }
  const bool ok = body();
  stop = true;
  pthread_join(thread, nullptr);
  _exit(ok ? 0 : 1);
}

uint64_t CallGuestSyscall(uint64_t nr, uint64_t arg0, uint64_t arg1 = 0, uint64_t arg2 = 0) {
  static const uint32_t code[] = {
      0xaa0003e8,  // mov x8, x0
      0xaa0103e0,  // mov x0, x1
      0xaa0203e1,  // mov x1, x2
      0xaa0303e2,  // mov x2, x3
      0xd4000001,  // svc #0
      0xd65f03c0,  // ret
  };
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
  GuestCall call;
  call.AddArgInt64(nr);
  call.AddArgInt64(arg0);
  call.AddArgInt64(arg1);
  call.AddArgInt64(arg2);
  return call.RunResInt64(ToGuestAddr(code));
}

constexpr uint64_t kGuestNrClose = 57;
constexpr uint64_t kGuestNrClone = 220;
constexpr uint64_t kGuestNrMprotect = 226;

// Code that loses the right to execute loses its translations, too.
bool RunAndDropCode(int times) {
  const size_t size = getpagesize();
  void* page = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  *static_cast<uint32_t*>(page) = 0xd65f03c0;  // ret
  const GuestAddr addr = ToGuestAddr(page);
  bool ok = true;
  for (int i = 0; ok && i < times; i++) {
    ok &= CallGuestSyscall(kGuestNrMprotect, addr, size, PROT_READ | PROT_EXEC) == 0;
    GuestCall().RunVoid(addr);
    ok &= CallGuestSyscall(kGuestNrMprotect, addr, size, PROT_READ) == 0;
  }
  return ok;
}

TEST(GuestSignalLock, MprotectWhileSignalsArrive) {
  EXPECT_EXIT(RunWhileSignalsArrive(GetNewCodeHandler, [] { return RunAndDropCode(50000); }),
              ::testing::ExitedWithCode(0),
              "");
}

// Stops the other threads in a signal handler and runs new code meanwhile, like the garbage
// collector of Unity. No thread may stop with a lock.
TEST(GuestSignalLock, StopTheWorld) {
  auto run = [] {
    InitBerberis();
    static struct {
      std::atomic<uint32_t> num_stopped;
      std::atomic<uint32_t> stop;
    } world;
    alignas(8) static uint32_t handler[18] = {
        0x58000209,  // ldr x9, &handler[16]
        0x885ffd2a,  // 1: ldaxr w10, [x9]
        0x1100054a,  // add w10, w10, #1
        0x880bfd2a,  // stlxr w11, w10, [x9]
        0x35ffffab,  // cbnz w11, 1b
        0xd2800f88,  // 2: mov x8, #124 (sched_yield)
        0xd4000001,  // svc #0
        0xb940052a,  // ldr w10, [x9, #4]
        0x35ffffaa,  // cbnz w10, 2b
        0x885ffd2a,  // 3: ldaxr w10, [x9]
        0x5100054a,  // sub w10, w10, #1
        0x880bfd2a,  // stlxr w11, w10, [x9]
        0x35ffffab,  // cbnz w11, 3b
        0xd65f03c0,  // ret
    };
    const GuestAddr world_addr = ToGuestAddr(&world);
    memcpy(&handler[16], &world_addr, sizeof(world_addr));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    int error = 0;
    if (!SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error)) {
      _exit(3);
    }
    static std::atomic<pid_t> tids[3];
    pthread_t thread;
    for (auto& tid : tids) {
      auto body = [](void* tid) -> void* {
        *static_cast<std::atomic<pid_t>*>(tid) = syscall(SYS_gettid);
        for (;;) {
          RunAndDropCode(1000);
        }
      };
      pthread_create(&thread, nullptr, body, &tid);
      while (tid == 0) {
        usleep(20);
      }
    }
    auto watchdog = [](void*) -> void* {
      sleep(20);
      _exit(2);
    };
    pthread_create(&thread, nullptr, watchdog, nullptr);
    static uint32_t rets[2000];
    std::fill(std::begin(rets), std::end(rets), 0xd65f03c0);
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(rets), sizeof(rets));
    for (auto& ret : rets) {
      world.stop = 1;
      for (auto& tid : tids) {
        syscall(SYS_tgkill, getpid(), tid.load(), SIGUSR1);
      }
      while (world.num_stopped != std::size(tids)) {
        usleep(20);
      }
      GuestCall().RunVoid(ToGuestAddr(&ret));
      world.stop = 0;
      while (world.num_stopped != 0) {
        usleep(20);
      }
    }
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

template <uint32_t kMovX8Nr>
GuestAddr GetSyscallHandler() {
  static const uint32_t handler[] = {
      0x92800000,  // mov x0, #-1
      0xd2800001,  // mov x1, #0
      0xd2800002,  // mov x2, #0
      kMovX8Nr,
      0xd4000001,  // svc #0
      0xd65f03c0,  // ret
  };
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
  return ToGuestAddr(handler);
}

bool RepeatFailingSyscall(uint64_t nr, int error) {
  for (int i = 0; i < 1000000; i++) {
    if (CallGuestSyscall(nr, -1) != static_cast<uint64_t>(-error)) {
      return false;
    }
  }
  return true;
}

TEST(GuestSignalLock, CloseWhileHandlersClose) {
  EXPECT_EXIT(RunWhileSignalsArrive(GetSyscallHandler<0xd2800728>,  // mov x8, #57
                                    [] { return RepeatFailingSyscall(kGuestNrClose, EBADF); }),
              ::testing::ExitedWithCode(0),
              "");
}

TEST(GuestSignalLock, MprotectWhileHandlersMprotect) {
  EXPECT_EXIT(RunWhileSignalsArrive(GetSyscallHandler<0xd2801c48>,  // mov x8, #226
                                    [] { return RepeatFailingSyscall(kGuestNrMprotect, EINVAL); }),
              ::testing::ExitedWithCode(0),
              "");
}

TEST(GuestSignalLock, ForkWhileSignalsArrive) {
  EXPECT_EXIT(RunWhileSignalsArrive(GetNewCodeHandler,
                                    [] {
                                      bool ok = true;
                                      for (int i = 0; ok && i < 200; i++) {
                                        const pid_t pid = CallGuestSyscall(kGuestNrClone, SIGCHLD);
                                        if (pid == 0) {
                                          _exit(0);
                                        }
                                        int status = -1;
                                        while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {
                                        }
                                        ok = status == 0;
                                      }
                                      return ok;
                                    }),
              ::testing::ExitedWithCode(0),
              "");
}

void DoNothing(HostCode, ProcessState*) {}

bool WrapManyFunctions() {
  static uint32_t functions[1 << 17];
  for (auto& function : functions) {
    MakeTrampolineCallable(ToGuestAddr(&function), true, DoNothing, nullptr, "function");
  }
  return UnwrapHostFunction(ToGuestAddr(functions)) == functions;
}

TEST(GuestSignalLock, WrapHostFunctionsWhileSignalsArrive) {
  EXPECT_EXIT(RunWhileSignalsArrive(GetNewCodeHandler,
                                    [] { return GetCurrentGuestThread() && WrapManyFunctions(); }),
              ::testing::ExitedWithCode(0),
              "");
}

// The thread is only a guest thread while it handles a signal, which takes long.
TEST(GuestSignalLock, WrapHostFunctionsInHostThreadWhileSignalsArrive) {
  EXPECT_EXIT(RunWhileSignalsArrive(GetNewCodeHandler, WrapManyFunctions, 2000, false),
              ::testing::ExitedWithCode(0),
              "");
}

// A signal may arrive while the thread becomes a guest thread, or stops being one.
TEST(GuestSignalLock, AttachWhileSignalsArrive) {
  EXPECT_EXIT(RunWhileSignalsArrive(
                  GetNewCodeHandler,
                  [] {
                    for (int i = 0; i < 500; i++) {
                      bool attached = false;
                      GuestThread* thread = AttachCurrentThread(false, &attached);
                      if (!thread || !attached) {
                        return false;
                      }
                      DetachCurrentThread();
                    }
                    return true;
                  },
                  2000,
                  false),
              ::testing::ExitedWithCode(0),
              "");
}

// With a raw clone on its host TLS a thread looks itself up in the table of threads.
TEST(GuestSignalLock, FlushCodeWhileSignalsArrive) {
  EXPECT_EXIT(RunWhileSignalsArrive(GetNewCodeHandler,
                                    [] {
                                      GetCurrentGuestThread();
                                      BeginHostTlsSharing();
                                      for (int i = 0; i < 300000; i++) {
                                        FlushGuestCodeCache();
                                      }
                                      return true;
                                    }),
              ::testing::ExitedWithCode(0),
              "");
}

// The hook runs before the thread gets a signal for calling something that is not guest code.
TEST(GuestSignalLock, NoHandlerWithinNoExecHook) {
  auto run = [] {
    InitBerberis();
    static uint32_t handled = 0;
    alignas(8) static uint32_t handler[6] = {
        0x58000089,  // ldr x9, &handler[4]
        0x5280002a,  // mov w10, #1
        0xb900012a,  // str w10, [x9]
        0xd65f03c0,  // ret
    };
    const GuestAddr handled_addr = ToGuestAddr(&handled);
    memcpy(&handler[4], &handled_addr, sizeof(handled_addr));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    int error = 0;
    bool ok = SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error);
    static uint32_t handled_within_hook = 1;
    SetHandleNoExecHook([](ThreadState* state) {
      syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1);
      handled_within_hook = handled;
      CPUState& cpu = GetCPUState(*state);
      SetInsnAddr(cpu, GetLinkRegister(cpu));
      return true;
    });
    // Other tests may have made static data executable.
    void* page = mmap(nullptr, getpagesize(), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    GuestCall().RunVoid(ToGuestAddr(page));
    _exit(ok && handled_within_hook == 0 && handled == 1 ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// The translation cache remembers that the code was not executable, but only until it is.
TEST(GuestSignal, HandlerMakesCodeExecutable) {
  auto run = [] {
    InitBerberis();
    alignas(8) static const uint32_t handler[] = {
        0xf9400820,  // ldr x0, [x1, #16] (si_addr)
        0x9274cc00,  // and x0, x0, #~0xfff
        0xd2820001,  // mov x1, #4096
        0xd28000a2,  // mov x2, #5 (PROT_READ | PROT_EXEC)
        0xd2801c48,  // mov x8, #226 (mprotect)
        0xd4000001,  // svc #0
        0xd65f03c0,  // ret
    };
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    bool ok = SetGuestSignalHandler(SIGSEGV, &action, &old_action, &error);
    void* page =
        mmap(nullptr, getpagesize(), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    *static_cast<uint32_t*>(page) = 0xd65f03c0;  // ret
    signal(SIGALRM, SIG_DFL);
    alarm(5);  // The signal must not come again and again.
    GuestCall().RunVoid(ToGuestAddr(page));
    _exit(ok ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// DC ZVA writes a whole block, but a fault has the address that the program gave.
TEST(GuestSignal, AddressOfDcZvaFault) {
  auto run = [] {
    InitBerberis();
    alignas(8) static const uint32_t code[] = {
        0xd50b7420,  // dc zva, x0
        0xd65f03c0,  // ret
    };
    alignas(8) static const uint32_t handler[] = {
        0xf9400820,  // ldr x0, [x1, #16] (si_addr)
        0xd2800bc8,  // mov x8, #94 (exit_group)
        0xd4000001,  // svc #0
    };
    auto* shadow = GuestMapShadow::GetInstance();
    shadow->SetExecutable(ToGuestAddr(code), sizeof(code));
    shadow->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    if (!SetGuestSignalHandler(SIGSEGV, &action, &old_action, &error)) {
      _exit(99);
    }
    void* page = mmap(nullptr, getpagesize(), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    GuestCall call;
    call.AddArgGuestAddr(ToGuestAddr(page) + 0x155);
    call.RunVoid(ToGuestAddr(code));
    _exit(98);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0x55), "");  // The low byte of the address.
}

// Executing data and executing nothing at all differ in si_code only. An address that is no multiple
// of 4 is another signal, whatever is there.
TEST(GuestSignal, CodeOfNoExecFault) {
  auto run = [] {
    InitBerberis();
    alignas(8) static const uint32_t handler[] = {
        0xb9400820,  // ldr w0, [x1, #8] (si_code)
        0xd2800bc8,  // mov x8, #94 (exit_group)
        0xd4000001,  // svc #0
    };
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    if (!SetGuestSignalHandler(SIGSEGV, &action, &old_action, &error)) {
      _exit(99);
    }
    alignas(8) static const uint32_t bus_handler[] = {
        0xb9400820,  // ldr w0, [x1, #8] (si_code)
        0x11010000,  // add w0, w0, #64
        0xd2800bc8,  // mov x8, #94 (exit_group)
        0xd4000001,  // svc #0
    };
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(bus_handler), sizeof(bus_handler));
    action.guest_sa_sigaction = ToGuestAddr(bus_handler);
    if (!SetGuestSignalHandler(SIGBUS, &action, &old_action, &error)) {
      _exit(99);
    }
  };
  auto run_mapped = [run] {
    run();
    void* page = mmap(nullptr, getpagesize(), PROT_READ, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    GuestCall().RunVoid(ToGuestAddr(page) + 8);
    _exit(98);
  };
  auto run_null = [run] {
    run();
    GuestCall().RunVoid(0);
    _exit(98);
  };
  auto run_misaligned = [run] {
    run();
    GuestCall().RunVoid(4095);
    _exit(98);
  };
  EXPECT_EXIT(run_misaligned(), ::testing::ExitedWithCode(64 + BUS_ADRALN), "");
  EXPECT_EXIT(run_mapped(), ::testing::ExitedWithCode(SEGV_ACCERR), "");
  EXPECT_EXIT(run_null(), ::testing::ExitedWithCode(SEGV_MAPERR), "");
}

// The clone caller blocks signals and may be suspended in the kernel. Keep the
// deadline outside the process group, so it also covers the child and setup.
template <typename Body>
void CheckFork(const Body& body) {
  pid_t pid = fork();
  ASSERT_NE(pid, -1);
  if (pid == 0) {
    if (setpgid(0, 0) != 0) {
      _exit(1);
    }
    InitBerberis();
    body();
    _exit(0);
  }
  auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  int status;
  while (true) {
    pid_t result = waitpid(pid, &status, WNOHANG);
    if (result == pid) {
      if (status != 0) {
        kill(-pid, SIGKILL);
      }
      ASSERT_EQ(status, 0);
      return;
    }
    ASSERT_TRUE(result == 0 || errno == EINTR);
    if (std::chrono::steady_clock::now() >= deadline) {
      kill(-pid, SIGKILL);
      kill(pid, SIGKILL);
      while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {
      }
      FAIL() << "fork timed out";
    }
    usleep(1000);
  }
}

bool ExitedCleanly(pid_t pid) {
  int status;
  return pid > 0 && waitpid(pid, &status, 0) == pid && status == 0;
}

// The ARM64 libc proxy's DoThunk___clone_for_fork calls host fork(), then
// restores the calling guest thread in the child. It never calls CloneGuestThread.
pid_t ForkLikeLibcProxy() {
  auto* thread = GetCurrentGuestThread();
  pid_t pid = fork();
  if (pid == 0) {
    ResetCurrentGuestThreadAfterFork(thread);
  }
  return pid;
}

void CheckWrapperCache(pid_t (*make_child)()) {
  CheckFork([make_child] {
    static const uint32_t code = 0xd65f03c0;  // ret
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(&code), sizeof(code));
    std::atomic<bool> held = false;
    std::thread holder([&] {
      auto& mutex = GuestFunctionWrapperMutexForFork();
      std::lock_guard lock(mutex);
      held = true;
      // On glibc and bionic the first word is the mutex futex. Release only
      // after observing a real waiter, independently of scheduling or timing.
      long waiters;
      while ((waiters = syscall(SYS_futex, mutex.native_handle(), FUTEX_WAKE_PRIVATE, 1)) == 0) {
        sched_yield();
      }
      if (waiters != 1) {
        _exit(4);
      }
      // Complete the same lock sequence as WrapperCache::Insert. Taking
      // these locks in the opposite order in the fork would deadlock here.
      auto* pool = GetFunctionWrapperCodePoolInstance();
      pool->LockForFork();
      pool->UnlockAfterFork();
    });
    while (!held) {
      sched_yield();
    }
    pid_t pid = make_child();
    if (pid != 0) {
      holder.join();
      if (!ExitedCleanly(pid)) {
        _exit(2);
      }
    }
    if (!WrapGuestFunctionImpl(
            ToGuestAddr(&code), "v", [](GuestAddr, GuestArgumentBuffer*) {}, "callback")) {
      _exit(3);
    }
    _exit(0);
  });
}

TEST(GuestFork, WaitsForWrapperCache) {
  CheckWrapperCache([] { return static_cast<pid_t>(CallGuestSyscall(kGuestNrClone, SIGCHLD)); });
}

TEST(GuestFork, LibcForkWaitsForWrapperCache) {
  CheckWrapperCache(ForkLikeLibcProxy);
}

void CheckUnfinishedTranslation(pid_t (*make_child)()) {
  CheckFork([make_child] {
    alignas(64) static uint32_t code = 0xd65f03c0;  // ret
    GuestAddr pc = ToGuestAddr(&code);
    GuestMapShadow::GetInstance()->SetExecutable(pc, sizeof(code));
    auto* cache = TranslationCache::GetInstance();
    // Keep the entry in kEntryTranslating until the child exits. Only the
    // child's copy of the cache may drop it and translate this instruction.
    auto* entry = cache->AddAndLockForTranslation(pc, 0);
    if (!entry) {
      _exit(2);
    }
    pid_t pid = make_child();
    if (pid == 0) {
      GuestCall().RunVoid(pc);
      // The caller is itself a fork child.
      pid_t nested = CallGuestSyscall(kGuestNrClone, CLONE_VFORK | SIGCHLD);
      _exit(nested == 0 || ExitedCleanly(nested) ? 0 : 4);
    }
    if (!ExitedCleanly(pid) || cache->PeekHostCode(pc) != kEntryTranslating) {
      _exit(3);
    }
    cache->SetTranslatedAndUnlock(
        pc, entry, sizeof(code), GuestCodeEntry::Kind::kLiteTranslated, {kEntryInterpret, 0});
  });
}

TEST(GuestFork, VforkWithoutVmDropsUnfinishedTranslation) {
  CheckUnfinishedTranslation(
      [] { return static_cast<pid_t>(CallGuestSyscall(kGuestNrClone, CLONE_VFORK | SIGCHLD)); });
}

TEST(GuestFork, LibcForkDropsUnfinishedTranslation) {
  CheckUnfinishedTranslation(ForkLikeLibcProxy);
}

TEST(GuestFork, ConcurrentLibcForksRestoreSignalMasks) {
  CheckFork([] {
    std::atomic<int> ready = 0;
    auto run = [&](int blocked, int unblocked) {
      sigset_t mask;
      sigemptyset(&mask);
      sigaddset(&mask, blocked);
      if (pthread_sigmask(SIG_SETMASK, &mask, nullptr) != 0) {
        _exit(2);
      }
      auto* thread = GetCurrentGuestThread();
      ++ready;
      while (ready != 2) {
        sched_yield();
      }
      for (int i = 0; i < 16; ++i) {
        pid_t pid = ForkLikeLibcProxy();
        if (pthread_sigmask(SIG_SETMASK, nullptr, &mask) != 0 || !sigismember(&mask, blocked) ||
            sigismember(&mask, unblocked) || GetCurrentGuestThread() != thread) {
          _exit(3);
        }
        if (pid == 0) {
          _exit(0);
        }
        if (!ExitedCleanly(pid)) {
          _exit(4);
        }
      }
    };
    std::thread sibling(run, SIGUSR1, SIGUSR2);
    run(SIGUSR2, SIGUSR1);
    sibling.join();
  });
}

// While the clone caller is suspended, the child may depend on a sibling
// acquiring a lock taken for the fork. Start the acquisition from the child
// so that it cannot complete before the kernel has copied the address space.
TEST(GuestFork, VforkWithoutVmLetsSiblingUseWrapperCache) {
  CheckFork([] {
    int request[2], reply[2];
    if (pipe(request) != 0 || pipe(reply) != 0) {
      _exit(2);
    }
    std::thread sibling([&] {
      char token;
      if (read(request[0], &token, 1) != 1) {
        _exit(3);
      }
      std::lock_guard lock{GuestFunctionWrapperMutexForFork()};
      if (write(reply[1], &token, 1) != 1) {
        _exit(4);
      }
    });
    pid_t pid = CallGuestSyscall(kGuestNrClone, CLONE_VFORK | SIGCHLD);
    if (pid == 0) {
      char token;
      _exit(write(request[1], "x", 1) == 1 && read(reply[0], &token, 1) == 1 ? 0 : 5);
    }
    if (!ExitedCleanly(pid)) {
      _exit(6);
    }
    sibling.join();
  });
}

TEST(GuestFork, FailedClonesAndReturningVforkResumeOptimizer) {
  CheckFork([] {
    auto* thread = GetCurrentGuestThread();
    // SIGHAND requires VM. PIDFD and PARENT_SETTID cannot share the same output.
    alignas(16) static uint8_t stack[64 * 1024];
    if (CloneGuestThread(thread, CLONE_VFORK | CLONE_SIGHAND | SIGCHLD, 0, 0, 0, 0) != -1 ||
        errno != EINVAL ||
        CloneGuestThread(thread,
                         CLONE_VM | CLONE_PIDFD | CLONE_PARENT_SETTID | SIGCHLD,
                         ToGuestAddr(stack + sizeof(stack)),
                         0,
                         0,
                         0) != -1 ||
        errno != EINVAL) {
      _exit(2);
    }
    pid_t pid = CloneGuestThread(thread, SIGCHLD, 0, 0, 0, 0);
    if (pid == 0) {
      _exit(0);
    }
    if (!ExitedCleanly(pid)) {
      _exit(3);
    }
    // The temporary pause must also end after a successful sharing vfork.
    static const uint32_t child[] = {
        0xd4000001,  // svc (skipped)
        0xd2800ba8,  // mov x8, #93 (__NR_exit, x0 already holds 0)
        0xd4000001,  // svc
    };
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(child), sizeof(child));
    thread->state()->cpu.insn_addr = ToGuestAddr(child);
    if (!ExitedCleanly(CloneGuestThread(thread,
                                        CLONE_VM | CLONE_VFORK | SIGCHLD,
                                        ToGuestAddr(stack + sizeof(stack)),
                                        0,
                                        0,
                                        0))) {
      _exit(7);
    }
    alignas(64) static uint32_t code = 0xd65f03c0;
    auto* cache = TranslationCache::GetInstance();
    GuestAddr pc = ToGuestAddr(&code);
    auto* entry = cache->AddAndLockForTranslation(pc, 0);
    if (!entry) {
      _exit(4);
    }
    cache->SetTranslatedAndUnlock(
        pc, entry, sizeof(code), GuestCodeEntry::Kind::kLiteTranslated, {kEntryInterpret, 0});
    auto* optimizer = OptimizerThread::GetInstance();
    static std::atomic<bool> ran;
    if (!optimizer->Add(pc,
                        {[](GuestAddr) { return sizeof(code); },
                         [](const OptimizerThread::Region& region) {
                           TranslationCache::GetInstance()->AbandonGearUp(region.pc, region.entry);
                           ran = true;
                         }})) {
      _exit(5);
    }
    optimizer->WaitUntilIdleForTesting();
    _exit(ran ? 0 : 6);
  });
}

void CheckOptimizerOwnerExit(int flags) {
  CheckFork([flags] {
    static int gate[2];
    if (pipe(gate) != 0) {
      _exit(2);
    }
    pid_t owner = fork();
    if (owner == 0) {
      static std::atomic<bool> ready, returned, optimizing;
      alignas(64) static uint32_t code[] = {0xd4000001, 0xd65f03c0};  // svc (skipped), trampoline
      alignas(16) static uint8_t stack[64 * 1024];
      MakeTrampolineCallable(
          ToGuestAddr(&code[1]),
          true,
          [](HostCode, ThreadState*) {
            ready = true;
            char c;
            if (read(gate[0], &c, 1) != 1) {
              _exit(3);
            }
            pid_t pid = CloneGuestThread(GetCurrentGuestThread(), SIGCHLD, 0, 0, 0, 0);
            _exit(pid == 0 || ExitedCleanly(pid) ? 0 : 4);
          },
          nullptr,
          "survivor");
      GuestAddr pc = ToGuestAddr(code);
      auto* cache = TranslationCache::GetInstance();
      auto* entry = cache->AddAndLockForTranslation(pc, 0);
      if (!entry) {
        _exit(6);
      }
      cache->SetTranslatedAndUnlock(
          pc, entry, sizeof(uint32_t), GuestCodeEntry::Kind::kLiteTranslated, {kEntryInterpret, 0});
      // Use a sibling thread: the cloning thread may be suspended in vfork.
      // If it is still possible to start the worker, exit the whole process
      // while it is busy. Its peer would wait forever in PauseForFork.
      std::thread exit_owner([pc, flags] {
        while (!ready || (!(flags & CLONE_VFORK) && !returned)) {
          sched_yield();
        }
        OptimizerThread::Callbacks callbacks{[](GuestAddr) { return sizeof(uint32_t); },
                                             [](const OptimizerThread::Region&) {
                                               optimizing = true;
                                               for (;;) {
                                                 pause();
                                               }
                                             }};
        if (OptimizerThread::GetInstance()->Add(pc, callbacks)) {
          while (!optimizing) {
            sched_yield();
          }
        }
        _exit(0);
      });
      auto* thread = GetCurrentGuestThread();
      thread->state()->cpu.insn_addr = pc;
      // Make both processes children of the test, so it can reap the owner
      // before letting the other process fork.
      if (CloneGuestThread(thread,
                           CLONE_VM | CLONE_PARENT | SIGCHLD | flags,
                           ToGuestAddr(stack + sizeof(stack)),
                           0,
                           0,
                           0) <= 0) {
        _exit(5);
      }
      returned = true;
      exit_owner.join();
    }
    int status;
    if (!ExitedCleanly(owner) || write(gate[1], "x", 1) != 1 || waitpid(-1, &status, 0) <= 0 ||
        status != 0) {
      _exit(7);
    }
  });
}

TEST(GuestFork, SharedVmOutlivesOptimizerOwner) {
  CheckOptimizerOwnerExit(0);
}

TEST(GuestFork, SharedVmOutlivesSuspendedVforkOwner) {
  CheckOptimizerOwnerExit(CLONE_VFORK);
}

// Forks while another thread runs body. Then the child does, too: it has a copy of the locks, but
// not of the other thread.
[[noreturn]] void ForkWhileOtherThreadRuns(void (*body)()) {
  InitBerberis();
  static void (*other_body)() = body;
  static std::atomic<bool> started = false;
  pthread_t thread;
  if (pthread_create(
          &thread,
          nullptr,
          [](void*) -> void* {
            for (;;) {
              other_body();
              started = true;
            }
          },
          nullptr) != 0) {
    _exit(3);
  }
  while (!started) {
    usleep(20);
  }
  for (int i = 0; i < 1000; i++) {
    pid_t pid = CallGuestSyscall(kGuestNrClone, SIGCHLD);
    if (pid == 0) {
      body();
      _exit(0);
    }
    const time_t begin = time(nullptr);
    int status = -1;
    while (waitpid(pid, &status, WNOHANG) == 0) {
      if (time(nullptr) > begin + 10) {
        kill(pid, SIGKILL);
        _exit(2);
      }
      usleep(20);
    }
    if (status != 0) {
      _exit(1);
    }
  }
  _exit(0);
}

TEST(GuestFork, WhileOtherThreadFlushesCode) {
  EXPECT_EXIT(ForkWhileOtherThreadRuns(FlushGuestCodeCache), ::testing::ExitedWithCode(0), "");
}

TEST(GuestFork, WhileOtherThreadSetsHandler) {
  EXPECT_EXIT(ForkWhileOtherThreadRuns([] {
                Guest_sigaction old_action{};
                int error = 0;
                SetGuestSignalHandler(SIGUSR1, nullptr, &old_action, &error);
              }),
              ::testing::ExitedWithCode(0),
              "");
}

TEST(GuestFork, WhileOtherThreadCloses) {
  EXPECT_EXIT(ForkWhileOtherThreadRuns([] { CallGuestSyscall(kGuestNrClose, -1); }),
              ::testing::ExitedWithCode(0),
              "");
}

// Runs a ret in a part of the address space (16 MB) in which nothing ran before.
void RunInNewRegion() {
  static std::atomic<uintptr_t> next = 0x100000000000;
  const size_t size = getpagesize();
  const uintptr_t addr = next.fetch_add(1 << 24);
  void* page = mmap(reinterpret_cast<void*>(addr), size, PROT_READ | PROT_WRITE,
                    MAP_PRIVATE | MAP_ANONYMOUS | kMmapFixedNoReplace, -1, 0);
  if (page == MAP_FAILED) {
    _exit(4);
  }
  *static_cast<uint32_t*>(page) = 0xd65f03c0;  // ret
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(page), size);
  GuestCall().RunVoid(ToGuestAddr(page));
}

TEST(GuestFork, WhileOtherThreadMprotects) {
  EXPECT_EXIT(ForkWhileOtherThreadRuns([] { CallGuestSyscall(kGuestNrMprotect, -1); }),
              ::testing::ExitedWithCode(0),
              "");
}

TEST(GuestFork, WhileOtherThreadRunsInNewRegions) {
  auto run = [] {
    InitBerberis();
    static std::atomic<bool> started = false;
    pthread_t thread;
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          for (int i = 0; i < 6000; i++) {
            RunInNewRegion();
            started = true;
          }
          return nullptr;
        },
        nullptr);
    while (!started) {
      usleep(20);
    }
    for (int i = 0; i < 300; i++) {
      pid_t pid = CallGuestSyscall(kGuestNrClone, SIGCHLD);
      if (pid == 0) {
        RunInNewRegion();
        _exit(0);
      }
      const time_t begin = time(nullptr);
      int status = -1;
      while (waitpid(pid, &status, WNOHANG) == 0) {
        if (time(nullptr) > begin + 5) {
          kill(pid, SIGKILL);
          _exit(2);
        }
        usleep(20);
      }
      if (status != 0) {
        _exit(1);
      }
    }
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// Waits for a child to exit with 0. Kills it if that takes longer than the given time.
bool Reap(pid_t pid, int seconds, int index) {
  const time_t begin = time(nullptr);
  int status = -1;
  while (waitpid(pid, &status, WNOHANG) == 0) {
    if (time(nullptr) > begin + seconds) {
      fprintf(stderr, "child %d hangs\n", index);
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      return false;
    }
    usleep(50);
  }
  return status == 0;
}

// Initializing a function-local static takes a lock of libc++ that is common to all statics, and a
// fork cannot take it. See InitConfigGlobals.
TEST(GuestFork, WhileOtherThreadInitializesStatics) {
  // Needs a process that has not optimized anything yet.
  ::testing::FLAGS_gtest_death_test_style = "threadsafe";
  auto run = [] {
    InitBerberis();
    alignas(64) static const uint32_t code[] = {
        0xaa1e03ea,  // mov x10, x30
        0xd5033bbf,  // loop: dmb ish
        0x4ea1c800,  // urecpe v0.4s, v0.4s
        0x6ea1c821,  // ursqrte v1.4s, v1.4s
        0x4c408002,  // ld2 {v2.16b, v3.16b}, [x0]
        0x10000049,  // adr x9, next
        0xd63f0120,  // blr x9
        0xf1000421,  // next: subs x1, x1, #1
        0x54ffff21,  // b.ne loop
        0xd65f0140,  // ret x10
    };
    alignas(64) static const uint32_t ret = 0xd65f03c0;
    const GuestAddr loop = ToGuestAddr(&code[1]);
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(&ret), sizeof(ret));
    // The parent has run guest code, but none that is hot.
    GuestCall().RunVoid(ToGuestAddr(&ret));
    static std::atomic<bool> started = false;
    std::thread([] {
      for (;;) {
        uint64_t guard = 0;  // Of a static that nobody has used yet.
        abi::__cxa_guard_acquire(&guard);
        abi::__cxa_guard_release(&guard);
        started = true;
      }
    }).detach();
    while (!started) {
      usleep(20);
    }
    for (int i = 0; i < 200; i++) {
      pid_t pid = CloneGuestThread(GetCurrentGuestThread(), SIGCHLD, 0, 0, 0, 0);
      if (pid == 0) {
        GuestCall call;
        call.AddArgInt64(ToGuestAddr(code));
        call.AddArgInt64(2 * config::kGearSwitchThreshold);
        call.RunVoid(ToGuestAddr(code));
        auto* entry = TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(loop);
        _exit(entry && entry->kind == GuestCodeEntry::Kind::kHeavyOptimized ? 0 : 3);
      }
      if (!Reap(pid, 5, i)) {
        _exit(1);
      }
    }
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// A thread whose host TLS is shared with a raw clone looks itself up in the table of threads when
// a signal arrives, whatever it holds at that moment.
TEST(GuestFork, WhileSignalsArriveInThreadThatSharesTls) {
  auto run = [] {
    InitBerberis();
    const GuestAddr handler = GetSyscallHandler<0xd2800728>();  // close(-1)
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    int error = 0;
    if (!SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error)) {
      _exit(3);
    }
    static std::atomic<pid_t> tid;
    pthread_t thread;
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          GetCurrentGuestThread();
          BeginHostTlsSharing();
          tid = syscall(SYS_gettid);
          for (;;) {
            RunAndDropCode(1000);
          }
        },
        nullptr);
    while (tid == 0) {
      usleep(20);
    }
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          for (;;) {
            syscall(SYS_tgkill, getpid(), tid.load(), SIGUSR1);
            usleep(20);
          }
        },
        nullptr);
    usleep(500000);  // The first translations are logged, and logging takes locks, too.
    static std::atomic<int> num_forks;
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          for (int last = -1;; last = num_forks) {
            sleep(5);
            if (num_forks == last) {
              fprintf(stderr, "no fork ends anymore after %d\n", last);
              _exit(2);
            }
          }
        },
        nullptr);
    constexpr int kNumForks = 3000;
    for (; num_forks < kNumForks; num_forks++) {
      pid_t pid = CallGuestSyscall(kGuestNrClone, SIGCHLD);
      if (pid == 0) {
        _exit(0);
      }
      if (!Reap(pid, 3, num_forks)) {
        _exit(1);
      }
    }
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// Clearing the instruction cache runs within generated code, as far as HandleHostSignal can tell: it
// looks for recovery code in the code pools, whatever the thread holds at that moment.
TEST(GuestFork, WhileSignalsArriveInThreadThatClearsICache) {
  auto run = [] {
    InitBerberis();
    const GuestAddr handler = GetSyscallHandler<0xd2800728>();  // close(-1)
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    int error = 0;
    if (!SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error)) {
      _exit(3);
    }
    static std::atomic<pid_t> tid;
    pthread_t thread;
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          alignas(64) static uint32_t rets[64][16];
          std::fill_n(&rets[0][0], sizeof(rets) / sizeof(uint32_t), 0xd65f03c0);
          alignas(64) static const uint32_t clear[] = {
              0xd50b7520,  // loop: ic ivau, x0
              0x91010000,  // add x0, x0, #64
              0xf1000421,  // subs x1, x1, #1
              0x54ffffa1,  // b.ne loop
              0xd65f03c0,  // ret
          };
          GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(rets), sizeof(rets));
          GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(clear), sizeof(clear));
          GetCurrentGuestThread();
          tid = syscall(SYS_gettid);
          for (;;) {
            for (auto& ret : rets) {
              GuestCall().RunVoid(ToGuestAddr(ret));
            }
            GuestCall call;
            call.AddArgInt64(ToGuestAddr(rets));
            call.AddArgInt64(64);
            call.RunVoid(ToGuestAddr(clear));
          }
        },
        nullptr);
    while (tid == 0) {
      usleep(20);
    }
    // More guest threads make FlushGuestCodeCache take longer.
    for (int i = 0; i < 200; i++) {
      pthread_create(
          &thread,
          nullptr,
          [](void*) -> void* {
            GetCurrentGuestThread();
            for (;;) {
              pause();
            }
          },
          nullptr);
    }
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          for (;;) {
            syscall(SYS_tgkill, getpid(), tid.load(), SIGUSR1);
            usleep(5);
          }
        },
        nullptr);
    usleep(500000);
    static std::atomic<int> num_forks;
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          for (int last = -1;; last = num_forks) {
            sleep(5);
            if (num_forks == last) {
              fprintf(stderr, "no fork ends anymore after %d\n", last);
              _exit(2);
            }
          }
        },
        nullptr);
    constexpr int kNumForks = 5000;
    for (; num_forks < kNumForks; num_forks++) {
      pid_t pid = CallGuestSyscall(kGuestNrClone, SIGCHLD);
      if (pid == 0) {
        _exit(0);
      }
      if (!Reap(pid, 3, num_forks)) {
        _exit(1);
      }
    }
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// One finds itself in the table of threads, the other in its host TLS. No fork.
TEST(GuestSignalLock, TwoKindsOfThreads) {
  auto run = [] {
    InitBerberis();
    const GuestAddr handler = GetSyscallHandler<0xd2800728>();  // close(-1)
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = handler;
    action.sa_flags = SA_SIGINFO | SA_RESTART;
    int error = 0;
    if (!SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error)) {
      _exit(3);
    }
    static std::atomic<pid_t> tid, tid2;
    static std::atomic<int> rounds, rounds2;
    pthread_t thread;
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          alignas(64) static uint32_t rets[64][16];
          std::fill_n(&rets[0][0], sizeof(rets) / sizeof(uint32_t), 0xd65f03c0);
          alignas(64) static const uint32_t clear[] = {
              0xd50b7520,  // loop: ic ivau, x0
              0x91010000,  // add x0, x0, #64
              0xf1000421,  // subs x1, x1, #1
              0x54ffffa1,  // b.ne loop
              0xd65f03c0,  // ret
          };
          GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(rets), sizeof(rets));
          GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(clear), sizeof(clear));
          GetCurrentGuestThread();
          tid = syscall(SYS_gettid);
          for (;;) {
            for (auto& ret : rets) {
              GuestCall().RunVoid(ToGuestAddr(ret));
            }
            GuestCall call;
            call.AddArgInt64(ToGuestAddr(rets));
            call.AddArgInt64(64);
            call.RunVoid(ToGuestAddr(clear));
            rounds++;
          }
        },
        nullptr);
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          GetCurrentGuestThread();
          BeginHostTlsSharing();
          tid2 = syscall(SYS_gettid);
          for (;;) {
            RunAndDropCode(1000);
            rounds2++;
          }
        },
        nullptr);
    while (tid == 0 || tid2 == 0) {
      usleep(20);
    }
    // More guest threads make FlushGuestCodeCache take longer.
    for (int i = 0; i < 200; i++) {
      pthread_create(
          &thread,
          nullptr,
          [](void*) -> void* {
            GetCurrentGuestThread();
            for (;;) {
              pause();
            }
          },
          nullptr);
    }
    pthread_create(
        &thread,
        nullptr,
        [](void*) -> void* {
          for (;;) {
            syscall(SYS_tgkill, getpid(), tid.load(), SIGUSR1);
            syscall(SYS_tgkill, getpid(), tid2.load(), SIGUSR1);
            usleep(5);
          }
        },
        nullptr);
    usleep(500000);
    for (int i = 0; i < 10; i++) {
      const int last = rounds, last2 = rounds2;
      sleep(3);
      if (rounds == last || rounds2 == last2) {
        fprintf(stderr, "stuck after %d s: %d %d\n", i * 3, last, last2);
        _exit(2);
      }
    }
    _exit(0);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

}  // namespace

}  // namespace berberis
