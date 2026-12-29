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

#if defined(__GLIBC__)

#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

#include "berberis/base/gettid.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime/berberis.h"
#include "berberis/runtime/execute_guest.h"
#include "berberis/runtime_primitives/translation_cache.h"

#include "guest_signal_action.h"

namespace berberis {

namespace {

class ScopedExecutableCode {
 public:
  ScopedExecutableCode(const void* code, size_t size) : addr_(ToGuestAddr(code)), size_(size) {
    GuestMapShadow::GetInstance()->SetExecutable(addr_, size_);
  }
  ~ScopedExecutableCode() { GuestMapShadow::GetInstance()->ClearExecutable(addr_, size_); }

 private:
  GuestAddr addr_;
  size_t size_;
};

class ScopedGuestSignalAction {
 public:
  explicit ScopedGuestSignalAction(int sig) : sig_(sig) {
    int err = 0;
    SetGuestSignalHandler(sig_, nullptr, &saved_, &err);
  }
  ~ScopedGuestSignalAction() {
    int err = 0;
    SetGuestSignalHandler(sig_, &saved_, nullptr, &err);
  }

 private:
  int sig_;
  Guest_sigaction saved_{};
};

struct alignas(16) SignalCapture {
  int32_t sig = 0;
  int32_t info_signo = 0;
  uint64_t info_addr = 0;
  uint64_t ucontext_addr = 0;
  uint64_t handler_sp = 0;
  uint64_t saved_x0 = 0;
  uint64_t saved_pc = 0;
  uint64_t saved_mask = 0;
};

static_assert(offsetof(SignalCapture, sig) == 0);
static_assert(offsetof(SignalCapture, info_signo) == 4);
static_assert(offsetof(SignalCapture, info_addr) == 8);
static_assert(offsetof(SignalCapture, ucontext_addr) == 16);
static_assert(offsetof(SignalCapture, handler_sp) == 24);
static_assert(offsetof(SignalCapture, saved_x0) == 32);
static_assert(offsetof(SignalCapture, saved_pc) == 40);
static_assert(offsetof(SignalCapture, saved_mask) == 48);

TEST(GuestSignalHandlingGlibcTest, DeliversSigusr1WithUcontextOnGuestStack) {
  pthread_t worker;
  ASSERT_EQ(0, pthread_create(
                   &worker,
                   nullptr,
                   [](void*) -> void* {
                     InitBerberis();
                     GuestThread* thread = GetCurrentGuestThread();
                     if (thread == nullptr) {
                       ADD_FAILURE() << "GetCurrentGuestThread returned nullptr";
                       return nullptr;
                     }

                     ScopedGuestSignalAction restore(SIGUSR1);

                     SignalCapture capture{};
                     uint64_t capture_addr = ToGuestAddr(&capture);

                     alignas(16) uint32_t handler_code[] = {
                         0x58000229,  // ldr x9, .+68 (&capture)
                         0xb9000120,  // str w0, [x9, #0]
                         0xf9000521,  // str x1, [x9, #8]
                         0xb940002a,  // ldr w10, [x1, #0] (info->si_signo)
                         0xb900052a,  // str w10, [x9, #4]
                         0xf9000922,  // str x2, [x9, #16]
                         0x910003ea,  // mov x10, sp
                         0xf9000d2a,  // str x10, [x9, #24]
                         0xf9405c4a,  // ldr x10, [x2, #184] (saved x0)
                         0xf900112a,  // str x10, [x9, #32]
                         0xf940dc4a,  // ldr x10, [x2, #440] (saved pc)
                         0xf900152a,  // str x10, [x9, #40]
                         0xf940144a,  // ldr x10, [x2, #40] (uc_sigmask)
                         0xf900192a,  // str x10, [x9, #48]
                         0xd280054a,  // mov x10, #42
                         0xf9005c4a,  // str x10, [x2, #184] (replace saved x0)
                         0xd65f03c0,  // ret
                         static_cast<uint32_t>(capture_addr & 0xffffffffULL),
                         static_cast<uint32_t>(capture_addr >> 32),
                     };
                     ScopedExecutableCode exec_handler(handler_code, sizeof(handler_code));

                     Guest_sigaction new_sa{};
                     new_sa.guest_sa_sigaction = ToGuestAddr(&handler_code[0]);
                     new_sa.sa_flags = SA_SIGINFO;
                     int err = 0;
                     EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &new_sa, nullptr, &err));
                     EXPECT_EQ(err, 0);

                     // Guest caller invokes ARM64 __NR_tgkill (131), then continues past nop to stop_pc.
                     alignas(16) const uint32_t caller_code[] = {
                         0xd4000001,  // svc #0 (__NR_tgkill(x0=pid, x1=tid, x2=SIGUSR1))
                         0xd503201f,  // nop
                         0x14000001,  // b .+4
                     };
                     ScopedExecutableCode exec_caller(caller_code, sizeof(caller_code));

                     GuestAddr stack_base = 0;
                     size_t stack_size = 0;
                     size_t guard_size = 0;
                     thread->GetAttr(&stack_base, &stack_size, &guard_size);
                     GuestAddr pre_signal_sp = thread->GetStackTop();
                     EXPECT_NE(stack_base, 0u);
                     EXPECT_GT(pre_signal_sp, stack_base);

                     auto& cpu = thread->state()->cpu;
                     cpu.insn_addr = ToGuestAddr(&caller_code[0]);
                     cpu.sp = pre_signal_sp;
                     cpu.x[8] = 131;  // ARM64 __NR_tgkill
                     cpu.x[0] = static_cast<uint64_t>(getpid());
                     cpu.x[1] = static_cast<uint64_t>(GettidSyscall());
                     cpu.x[2] = static_cast<uint64_t>(SIGUSR1);

                     GuestAddr stop_pc = ToGuestAddr(&caller_code[0]) + sizeof(caller_code);
                     auto* cache = TranslationCache::GetInstance();
                     cache->SetStop(stop_pc);
                     sigset_t blocked;
                     sigemptyset(&blocked);
                     sigaddset(&blocked, SIGUSR2);
                     EXPECT_EQ(0, pthread_sigmask(SIG_BLOCK, &blocked, nullptr));
                     {
                       ScopedPendingSignalsEnabler pending(thread);
                       ExecuteGuest(thread->state());
                     }
                     cache->TestingClearStop(stop_pc);

                     EXPECT_EQ(cpu.insn_addr, stop_pc);
                     EXPECT_EQ(capture.sig, SIGUSR1);
                     EXPECT_EQ(capture.saved_x0, 0u);
                     EXPECT_EQ(capture.saved_pc, ToGuestAddr(&caller_code[1]));
                     EXPECT_EQ(capture.saved_mask & (1u << (SIGUSR1 - 1)), 0u);
                     EXPECT_NE(capture.saved_mask & (1u << (SIGUSR2 - 1)), 0u);
                     EXPECT_EQ(cpu.x[0], 42u);
                     EXPECT_EQ(capture.info_signo, SIGUSR1);
                     EXPECT_NE(capture.info_addr, 0u);
                     EXPECT_NE(capture.ucontext_addr, 0u);
                     EXPECT_EQ(capture.ucontext_addr % 16, 0u);
                     EXPECT_LT(capture.ucontext_addr, pre_signal_sp);
                     EXPECT_GE(capture.ucontext_addr, stack_base);
                     EXPECT_LE(capture.handler_sp, capture.ucontext_addr);
                     return nullptr;
                   },
                   nullptr));
  ASSERT_EQ(0, pthread_join(worker, nullptr));
}

TEST(GuestSignalHandlingGlibcTest, OneShotHandlerIsResetWhenItRuns) {
  pthread_t worker;
  auto body = [](void*) -> void* {
    InitBerberis();
    GetCurrentGuestThread();
    ScopedGuestSignalAction restore(SIGUSR1);

    uint64_t sum = 0;
    alignas(8) uint32_t handler[8] = {
        0x580000c9,  // ldr x9, &handler[6]
        0xf940012a,  // ldr x10, [x9]
        0x9100114b,  // add x11, x10, #4
        0xf900012b,  // str x11, [x9]
        0xd65f03c0,  // ret
    };
    const GuestAddr sum_addr = ToGuestAddr(&sum);
    memcpy(&handler[6], &sum_addr, sizeof(sum_addr));
    ScopedExecutableCode exec_handler(handler, sizeof(handler));

    // As in the kernel only the handler is reset, for each kind of handler.
    for (unsigned long flags : {0ul, static_cast<unsigned long>(SA_SIGINFO | SA_RESTART)}) {
      flags |= SA_RESETHAND;
      sum = 0;
      Guest_sigaction action{};
      action.guest_sa_sigaction = ToGuestAddr(&handler[0]);
      action.sa_flags = flags;
      action.sa_mask.__bits[0] = 1ul << (SIGUSR2 - 1);
      int error = 0;
      EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &action, nullptr, &error));

      Guest_sigaction queried{};
      EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, nullptr, &queried, &error));
      EXPECT_EQ(queried.guest_sa_sigaction, action.guest_sa_sigaction);
      EXPECT_EQ(queried.sa_flags, flags);
      // The host handler may only queue the signal, so the kernel must not reset it.
      struct sigaction host{};
      EXPECT_EQ(sigaction(SIGUSR1, nullptr, &host), 0);
      EXPECT_EQ(static_cast<unsigned int>(host.sa_flags) & SA_RESETHAND, 0u);

      EXPECT_EQ(syscall(SYS_tgkill, getpid(), GettidSyscall(), SIGUSR1), 0);
      EXPECT_EQ(sum, 4u);
      EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, nullptr, &queried, &error));
      EXPECT_EQ(queried.guest_sa_sigaction, Guest_SIG_DFL);
      EXPECT_EQ(queried.sa_flags, flags);
      EXPECT_EQ(queried.sa_mask.__bits[0], action.sa_mask.__bits[0]);
      EXPECT_EQ(sigaction(SIGUSR1, nullptr, &host), 0);
      EXPECT_EQ(host.sa_handler, SIG_DFL);
    }
    return nullptr;
  };
  ASSERT_EQ(0, pthread_create(&worker, nullptr, body, nullptr));
  ASSERT_EQ(0, pthread_join(worker, nullptr));
}

TEST(GuestSignalHandlingGlibcTest, SigAltStackAliasedInputAndOutput) {
  ThreadState* state = CreateThreadState();
  ASSERT_NE(nullptr, state);
  GuestThread* thread = GuestThread::CreateForTest(state);
  ASSERT_NE(nullptr, thread);
  alignas(16) char storage[8192];
  stack_t stack{};
  stack.ss_sp = storage;
  stack.ss_size = sizeof(storage);
  int error = 0;
  EXPECT_TRUE(thread->SigAltStack(&stack, &stack, &error));
  EXPECT_EQ(stack.ss_flags, SS_DISABLE);
  EXPECT_EQ(stack.ss_sp, nullptr);
  EXPECT_EQ(stack.ss_size, 0u);

  // A rejected update must not write the old stack to the output.
  stack.ss_flags = -1;
  EXPECT_FALSE(thread->SigAltStack(&stack, &stack, &error));
  EXPECT_EQ(stack.ss_flags, -1);
  stack.ss_flags = SS_DISABLE;
  EXPECT_TRUE(thread->SigAltStack(&stack, &stack, &error));
  EXPECT_EQ(stack.ss_sp, static_cast<void*>(storage));
  EXPECT_EQ(stack.ss_size, sizeof(storage));
  EXPECT_EQ(stack.ss_flags, 0);
  GuestThread::Destroy(thread);
}

TEST(GuestSignalHandlingGlibcTest, SigactionRoundTripPreservesFlagsOnGlibc) {
  ScopedGuestSignalAction restore(SIGUSR2);

  alignas(16) const uint32_t dummy_handler[] = {
      0xd65f03c0,  // ret
  };
  Guest_sigaction new_sa{};
  new_sa.guest_sa_sigaction = ToGuestAddr(&dummy_handler[0]);
  new_sa.sa_flags = SA_SIGINFO | SA_RESTART;

  int err = 0;
  ASSERT_TRUE(SetGuestSignalHandler(SIGUSR2, &new_sa, nullptr, &err));
  EXPECT_EQ(err, 0);

  Guest_sigaction queried{};
  ASSERT_TRUE(SetGuestSignalHandler(SIGUSR2, nullptr, &queried, &err));
  EXPECT_EQ(err, 0);
  EXPECT_EQ(queried.guest_sa_sigaction, new_sa.guest_sa_sigaction);
  EXPECT_EQ(queried.sa_flags, static_cast<unsigned long>(SA_SIGINFO | SA_RESTART));

  Guest_sigaction set_dfl{};
  set_dfl.guest_sa_sigaction = Guest_SIG_DFL;
  Guest_sigaction prev{};
  ASSERT_TRUE(SetGuestSignalHandler(SIGUSR2, &set_dfl, &prev, &err));
  EXPECT_EQ(err, 0);
  EXPECT_EQ(prev.guest_sa_sigaction, new_sa.guest_sa_sigaction);
  EXPECT_EQ(prev.sa_flags, static_cast<unsigned long>(SA_SIGINFO | SA_RESTART));
}

}  // namespace

}  // namespace berberis

#endif  // defined(__GLIBC__)
