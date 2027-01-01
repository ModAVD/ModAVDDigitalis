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
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <optional>
#include <span>

#include "berberis/base/gettid.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_call.h"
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

// Installs a handler of SIGUSR1 and SIGUSR2, calls code with args, and puts the old ones back.
template <size_t kHandlerSize, size_t kCodeSize, typename... Args>
void CallWithSignalHandler(const uint32_t (&handler)[kHandlerSize],
                           const uint32_t (&code)[kCodeSize],
                           unsigned long flags,
                           Args... args) {
  ScopedGuestSignalAction restore1(SIGUSR1);
  ScopedGuestSignalAction restore2(SIGUSR2);
  ScopedExecutableCode exec_handler(handler, sizeof(handler));
  ScopedExecutableCode exec_code(code, sizeof(code));
  Guest_sigaction action{};
  action.guest_sa_sigaction = ToGuestAddr(&handler[0]);
  action.sa_flags = SA_SIGINFO | flags;
  int err = 0;
  EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &action, nullptr, &err));
  EXPECT_TRUE(SetGuestSignalHandler(SIGUSR2, &action, nullptr, &err));
  GuestCall call;
  (call.AddArgInt64(args), ...);
  call.RunVoid(ToGuestAddr(&code[0]));
}

struct HostStackUse {
  uintptr_t first = 0;
  uintptr_t last = 0;
  uint32_t calls = 0;
};

void RecordHostStackUse(HostStackUse* use) {
  use->last = reinterpret_cast<uintptr_t>(__builtin_frame_address(0));
  if (use->calls++ == 0) {
    use->first = use->last;
  }
}

// The guest leaves its handler by a jump, as siglongjmp of a static libc does. Neither the host nor
// the guest can tell that from a handler that takes long, so a delivery must not leave anything on
// the host stack in the first place.
TEST(GuestSignalHandlingGlibcTest, HandlerLeftByJumpLeavesNothingOnHostStack) {
  static constexpr uint32_t kRounds = 64;
  HostStackUse use;
  pthread_t worker;
  ASSERT_EQ(0, pthread_create(
                   &worker,
                   nullptr,
                   [](void* use) -> void* {
                     InitBerberis();
                     WrapHostFunction(RecordHostStackUse, "RecordHostStackUse");
                     alignas(16) static const uint32_t handler[] = {
                         0x9100029f,  // mov sp, x20
                         0xd61f0340,  // br x26
                     };
                     alignas(16) static const uint32_t code[] = {
                         0xa9bf7bfd,                   // stp x29, x30, [sp, #-16]!
                         0xaa0003f5,                   // mov x21, x0 (pid)
                         0xaa0103f6,                   // mov x22, x1 (tid)
                         0xaa0203f7,                   // mov x23, x2 (HostStackUse)
                         0xaa0303f8,                   // mov x24, x3 (RecordHostStackUse)
                         0xd2800019 | (kRounds << 5),  // mov x25, #kRounds
                         0xaa1703e0,                   // 1: mov x0, x23
                         0xd63f0300,                   // blr x24
                         0x910003f4,                   // mov x20, sp
                         0x100000fa,                   // adr x26, 2f
                         0xaa1503e0,                   // mov x0, x21
                         0xaa1603e1,                   // mov x1, x22
                         0xd2800142,                   // mov x2, #10 (SIGUSR1)
                         0xd2801068,                   // mov x8, #131 (tgkill)
                         0xd4000001,                   // svc #0
                         0x14000000,                   // b . (the handler does not come back)
                         0xf1000739,                   // 2: subs x25, x25, #1
                         0x54fffea1,                   // b.ne 1b
                         0xa8c17bfd,                   // ldp x29, x30, [sp], #16
                         0xd65f03c0,                   // ret
                     };
                     // SA_NODEFER, so the handler need not unblock the signal.
                     CallWithSignalHandler(handler,
                                            code,
                                            SA_NODEFER,
                                            static_cast<uint64_t>(getpid()),
                                            static_cast<uint64_t>(GettidSyscall()),
                                            static_cast<uint64_t>(ToGuestAddr(use)),
                                            static_cast<uint64_t>(ToGuestAddr(&RecordHostStackUse)));
                     return nullptr;
                   },
                   &use));
  ASSERT_EQ(0, pthread_join(worker, nullptr));
  EXPECT_EQ(use.calls, kRounds);
  // A nested call of the handler takes more than 4 KiB for the ucontext alone.
  EXPECT_LT(use.first, use.last + 4096);
}

struct alignas(16) TwoStacks {
  uint64_t pid;           // 0
  uint64_t tid;           // 8
  uint64_t num_entered;   // 16
  uint64_t handler1_sp;   // 24
  uint64_t handler2_sp;   // 32
  uint64_t x27_of_main;   // 40
  uint64_t main_sp;       // 48
  uint64_t x27_of_other;  // 56
  uint64_t other_stack;   // 64
  uint64_t other_pc;      // 72
};

static_assert(offsetof(TwoStacks, handler1_sp) == 24);
static_assert(offsetof(TwoStacks, main_sp) == 48);
static_assert(offsetof(TwoStacks, other_pc) == 72);

// A preemptive scheduler of user threads: the handler goes on with another stack, whose own handler
// goes back to the first. So the handler that was entered first also returns first, and the second
// one returns when the first is long gone. Both have to get their own registers back.
TEST(GuestSignalHandlingGlibcTest, HandlersOnTwoStacksReturnInAnyOrder) {
  TwoStacks stacks{};
  pthread_t worker;
  ASSERT_EQ(
      0,
      pthread_create(
          &worker,
          nullptr,
          [](void* arg) -> void* {
            InitBerberis();
            auto* stacks = static_cast<TwoStacks*>(arg);
            alignas(16) static const uint32_t handler[] = {
                0xf81f0ffe,  // str x30, [sp, #-16]!
                0x910003e9,  // mov x9, sp
                0xf9400aaa,  // ldr x10, [x21, #16] (num_entered)
                0x9100054b,  // add x11, x10, #1
                0xf9000aab,  // str x11, [x21, #16]
                0xb50000ca,  // cbnz x10, 1f
                0xf9000ea9,  // str x9, [x21, #24] (handler1_sp)
                0xf94022a9,  // ldr x9, [x21, #64] (other_stack)
                0xf94026aa,  // ldr x10, [x21, #72] (other_pc)
                0x9100013f,  // mov sp, x9
                0xd61f0140,  // br x10
                0xf90012a9,  // 1: str x9, [x21, #32] (handler2_sp)
                0xf9400ea9,  // ldr x9, [x21, #24] (handler1_sp)
                0x9100013f,  // mov sp, x9
                0xf84107fe,  // ldr x30, [sp], #16
                0xd65f03c0,  // ret (from the first handler)
            };
            alignas(16) static const uint32_t code[] = {
                0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
                0xaa0003f5,  // mov x21, x0 (TwoStacks)
                0xd280015b,  // mov x27, #10
                0xa94006a0,  // ldp x0, x1, [x21] (pid, tid)
                0xd2800142,  // mov x2, #10 (SIGUSR1)
                0xd2801068,  // mov x8, #131 (tgkill)
                0xd4000001,  // svc #0
                0xf90016bb,  // str x27, [x21, #40] (x27_of_main)
                0x910003e9,  // mov x9, sp
                0xf9001aa9,  // str x9, [x21, #48] (main_sp)
                0xf94012a9,  // ldr x9, [x21, #32] (handler2_sp)
                0x9100013f,  // mov sp, x9
                0xf84107fe,  // ldr x30, [sp], #16
                0xd65f03c0,  // ret (from the second handler)
                0xf9401aa9,  // 1: ldr x9, [x21, #48] (main_sp)
                0x9100013f,  // mov sp, x9
                0xa8c17bfd,  // ldp x29, x30, [sp], #16
                0xd65f03c0,  // ret
                0xd280017b,  // other_pc: mov x27, #11
                0xa94006a0,  // ldp x0, x1, [x21] (pid, tid)
                0xd2800142,  // mov x2, #10 (SIGUSR1)
                0xd2801068,  // mov x8, #131 (tgkill)
                0xd4000001,  // svc #0
                0xf9001ebb,  // str x27, [x21, #56] (x27_of_other)
                0x17fffff6,  // b 1b
            };
            alignas(16) static uint8_t other_stack[64 * 1024];
            stacks->pid = getpid();
            stacks->tid = GettidSyscall();
            stacks->other_stack = ToGuestAddr(other_stack) + sizeof(other_stack);
            stacks->other_pc = ToGuestAddr(&code[18]);
            CallWithSignalHandler(
                handler, code, SA_NODEFER, static_cast<uint64_t>(ToGuestAddr(stacks)));
            return nullptr;
          },
          &stacks));
  ASSERT_EQ(0, pthread_join(worker, nullptr));
  EXPECT_EQ(stacks.num_entered, 2u);
  EXPECT_EQ(stacks.x27_of_main, 10u);
  EXPECT_EQ(stacks.x27_of_other, 11u);
}

// rt_sigreturn takes the mask from the ucontext, so a handler can change it for the code it returns
// to.
TEST(GuestSignalHandlingGlibcTest, HandlerReturnsToMaskInUcontext) {
  sigset_t mask;
  sigemptyset(&mask);
  pthread_t worker;
  ASSERT_EQ(0, pthread_create(
                   &worker,
                   nullptr,
                   [](void* mask) -> void* {
                     InitBerberis();
                     alignas(16) static const uint32_t handler[] = {
                         0xd281000a,  // mov x10, #0x800 (only SIGUSR2)
                         0xf900144a,  // str x10, [x2, #40] (uc_sigmask)
                         0xd65f03c0,  // ret
                     };
                     alignas(16) static const uint32_t code[] = {
                         0xd2800142,  // mov x2, #10 (SIGUSR1)
                         0xd2801068,  // mov x8, #131 (tgkill)
                         0xd4000001,  // svc #0
                         0xd65f03c0,  // ret
                     };
                     CallWithSignalHandler(handler,
                                            code,
                                            0,
                                            static_cast<uint64_t>(getpid()),
                                            static_cast<uint64_t>(GettidSyscall()));
                     pthread_sigmask(SIG_SETMASK, nullptr, static_cast<sigset_t*>(mask));
                     return nullptr;
                   },
                   &mask));
  ASSERT_EQ(0, pthread_join(worker, nullptr));
  EXPECT_EQ(sigismember(&mask, SIGUSR1), 0);
  EXPECT_EQ(sigismember(&mask, SIGUSR2), 1);
}

void SendTwoSignals() {
  syscall(SYS_tgkill, getpid(), GettidSyscall(), SIGUSR1);
  syscall(SYS_tgkill, getpid(), GettidSyscall(), SIGUSR2);
}

struct alignas(16) TwoSignals {
  uint64_t num_handled;  // 0
  uint64_t x27;          // 8
  uint64_t unused[2];
  struct {
    uint64_t signo;    // 0
    uint64_t sigmask;  // 8, uc_sigmask
    uint64_t sp;       // 16
    uint64_t unused;
  } handled[2];  // 32
  // Set before.
  void* alt_stack;
  size_t alt_stack_size;
};

static_assert(offsetof(TwoSignals, x27) == 8);
static_assert(offsetof(TwoSignals, handled) == 32);
static_assert(sizeof(TwoSignals::handled) == 64);

// Two signals arrive while host code runs that the guest has called. So both are in the queue when
// the dispatcher gets there. It enters the handler of the first, and must come back for the second.
void HandleTwoPendingSignals(TwoSignals* signals) {
  pthread_t worker;
  ASSERT_EQ(0, pthread_create(
                   &worker,
                   nullptr,
                   [](void* arg) -> void* {
                     InitBerberis();
                     auto* signals = static_cast<TwoSignals*>(arg);
                     WrapHostFunction(SendTwoSignals, "SendTwoSignals");
                     alignas(16) static const uint32_t handler[] = {
                         0xf94002a9,  // ldr x9, [x21] (num_handled)
                         0x9100052a,  // add x10, x9, #1
                         0xf90002aa,  // str x10, [x21]
                         0x8b0916a9,  // add x9, x21, x9, lsl #5
                         0xf940144a,  // ldr x10, [x2, #40] (uc_sigmask)
                         0xa9022920,  // stp x0, x10, [x9, #32] (signo, sigmask)
                         0x910003ea,  // mov x10, sp
                         0xf900192a,  // str x10, [x9, #48] (sp)
                         0xd280001b,  // mov x27, #0
                         0xd65f03c0,  // ret
                     };
                     alignas(16) static const uint32_t code[] = {
                         0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
                         0xaa0003f5,  // mov x21, x0 (TwoSignals)
                         0xd280015b,  // mov x27, #10
                         0xd63f0020,  // blr x1 (SendTwoSignals)
                         0xf90006bb,  // str x27, [x21, #8]
                         0xa8c17bfd,  // ldp x29, x30, [sp], #16
                         0xd65f03c0,  // ret
                     };
                     stack_t stack{};
                     stack.ss_sp = signals->alt_stack;
                     stack.ss_size = signals->alt_stack_size;
                     stack.ss_flags = signals->alt_stack ? 0 : SS_DISABLE;
                     int err = 0;
                     EXPECT_TRUE(GetCurrentGuestThread()->SigAltStack(&stack, nullptr, &err));
                     CallWithSignalHandler(handler,
                                           code,
                                           SA_ONSTACK,
                                           static_cast<uint64_t>(ToGuestAddr(signals)),
                                           static_cast<uint64_t>(ToGuestAddr(&SendTwoSignals)));
                     return nullptr;
                   },
                   signals));
  ASSERT_EQ(0, pthread_join(worker, nullptr));
  ASSERT_EQ(signals->num_handled, 2u);
  EXPECT_EQ(signals->x27, 10u);
  EXPECT_EQ(signals->handled[0].signo, static_cast<uint64_t>(SIGUSR1));
  EXPECT_EQ(signals->handled[1].signo, static_cast<uint64_t>(SIGUSR2));
  // Neither blocks the other: the first handler had returned, and its mask was gone.
  constexpr uint64_t kBoth = (1u << (SIGUSR1 - 1)) | (1u << (SIGUSR2 - 1));
  EXPECT_EQ(signals->handled[0].sigmask & kBoth, 0u);
  EXPECT_EQ(signals->handled[1].sigmask & kBoth, 0u);
}

TEST(GuestSignalHandlingGlibcTest, TwoPendingSignals) {
  TwoSignals signals{};
  HandleTwoPendingSignals(&signals);
}

TEST(GuestSignalHandlingGlibcTest, TwoPendingSignalsOnSmallestAltStack) {
  constexpr size_t kMinSigStackSize = 5120;
  ASSERT_EQ(GetGuest_MINSIGSTKSZ(), kMinSigStackSize);
  alignas(16) static uint8_t memory[1024 + kMinSigStackSize];
  memset(memory, 0xa5, sizeof(memory));
  TwoSignals signals{};
  signals.alt_stack = &memory[1024];
  signals.alt_stack_size = kMinSigStackSize;
  HandleTwoPendingSignals(&signals);
  for (const auto& handled : signals.handled) {
    EXPECT_GT(handled.sp, ToGuestAddr(&memory[1024]));
    EXPECT_LT(handled.sp, ToGuestAddr(&memory[0]) + sizeof(memory));
  }
  for (size_t i = 0; i < 1024; i++) {
    ASSERT_EQ(memory[i], 0xa5) << "written below the stack at " << i;
  }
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

// What clone3 does in the child for CLONE_CLEAR_SIGHAND.
TEST(GuestSignalHandlingGlibcTest, ClearedHandlersAreDefaultAndIgnoredSignalsStay) {
  pthread_t worker;
  auto body = [](void*) -> void* {
    InitBerberis();
    GuestThread* thread = GetCurrentGuestThread();
    ScopedGuestSignalAction restore_handled(SIGUSR1);
    ScopedGuestSignalAction restore_ignored(SIGUSR2);
    alignas(16) static const uint32_t handler[] = {
        0xd65f03c0,  // ret
    };
    Guest_sigaction handled{}, ignored{}, fault{}, queried{};
    handled.guest_sa_sigaction = ToGuestAddr(&handler[0]);
    handled.sa_flags = SA_SIGINFO;
    ignored.guest_sa_sigaction = Guest_SIG_IGN;
    int error = 0;
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &handled, nullptr, &error));
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR2, &ignored, nullptr, &error));
    EXPECT_TRUE(SetGuestSignalHandler(SIGSEGV, nullptr, &fault, &error));

    ClearGuestSignalHandlers(thread);

    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, nullptr, &queried, &error));
    EXPECT_EQ(queried.guest_sa_sigaction, Guest_SIG_DFL);
    EXPECT_EQ(queried.sa_flags, 0u);
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR2, nullptr, &queried, &error));
    EXPECT_EQ(queried.guest_sa_sigaction, Guest_SIG_IGN);
    // The translator still needs its own handler of faults.
    EXPECT_TRUE(SetGuestSignalHandler(SIGSEGV, nullptr, &queried, &error));
    EXPECT_EQ(queried.guest_sa_sigaction, fault.guest_sa_sigaction);
    return nullptr;
  };
  ASSERT_EQ(0, pthread_create(&worker, nullptr, body, nullptr));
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

constexpr unsigned long kSaRestorer = 0x0400'0000;  // Not in glibc.

// Where the handler of a signal starts: at the dispatcher, or in the middle of a system call, which
// waits for it.
enum class Arrival { kAtDispatcher, kInSyscall };

// The handlers find it in x21.
struct alignas(16) SignalRun {
  uint64_t handled;    // 0
  uint64_t restored;   // 8
  uint64_t came_back;  // 16
  uint64_t x27;        // 24, of the interrupted code: 10 if it got its registers back
  uint64_t mask;       // 32
  uint64_t pid;        // 40
  uint64_t tid;        // 48
  uint64_t unused;
  uint64_t seen[8];  // 64
};

static_assert(offsetof(SignalRun, came_back) == 16);
static_assert(offsetof(SignalRun, mask) == 32);
static_assert(offsetof(SignalRun, tid) == 48);
static_assert(offsetof(SignalRun, seen) == 64);

// Guest code gets SIGUSR1 in one of the two ways and goes on once its handler is done. The thread
// has alt_stack as its alternate stack, which is replaced by what the thread has in the end.
SignalRun DeliverSignal(Arrival arrival,
                        unsigned long flags,
                        std::span<const uint32_t> handler,
                        std::span<const uint32_t> restorer = {},
                        stack_t* alt_stack = nullptr) {
  struct Args {
    Arrival arrival;
    unsigned long flags;
    std::span<const uint32_t> handler;
    std::span<const uint32_t> restorer;
    stack_t* alt_stack;
    SignalRun run;
  };
  Args args{arrival, flags, handler, restorer, alt_stack, {}};
  auto body = [](void* arg) -> void* {
    InitBerberis();
    auto* args = static_cast<Args*>(arg);
    SignalRun& run = args->run;
    run.mask = uint64_t{1} << (SIGUSR1 - 1);
    run.pid = getpid();
    run.tid = GettidSyscall();
    alignas(16) static const uint32_t sends_signal[] = {
        0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
        0x910003fd,  // mov x29, sp
        0xaa0003f5,  // mov x21, x0
        0xd280015b,  // mov x27, #10
        0xa94286a0,  // ldp x0, x1, [x21, #40]
        0xd2800142,  // mov x2, #10 (SIGUSR1)
        0xd2801068,  // mov x8, #131 (tgkill)
        0xd4000001,  // svc #0
        0xf9000ebb,  // str x27, [x21, #24]
        0xa8c17bfd,  // ldp x29, x30, [sp], #16
        0xd65f03c0,  // ret
    };
    alignas(16) static const uint32_t unblocks_signal[] = {
        0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
        0x910003fd,  // mov x29, sp
        0xaa0003f5,  // mov x21, x0
        0xd280015b,  // mov x27, #10
        0xd2800020,  // mov x0, #1 (SIG_UNBLOCK)
        0x910082a1,  // add x1, x21, #32
        0xd2800002,  // mov x2, #0
        0xd2800103,  // mov x3, #8
        0xd28010e8,  // mov x8, #135 (rt_sigprocmask)
        0xd4000001,  // svc #0
        0xf9000ebb,  // str x27, [x21, #24]
        0xa8c17bfd,  // ldp x29, x30, [sp], #16
        0xd65f03c0,  // ret
    };
    ScopedExecutableCode exec_sends_signal(sends_signal, sizeof(sends_signal));
    ScopedExecutableCode exec_unblocks_signal(unblocks_signal, sizeof(unblocks_signal));
    ScopedExecutableCode exec_handler(args->handler.data(), args->handler.size_bytes());
    ScopedGuestSignalAction restore(SIGUSR1);
    Guest_sigaction action{};
    action.guest_sa_sigaction = ToGuestAddr(args->handler.data());
    action.sa_flags = SA_SIGINFO | args->flags;
    std::optional<ScopedExecutableCode> exec_restorer;
    if (!args->restorer.empty()) {
      exec_restorer.emplace(args->restorer.data(), args->restorer.size_bytes());
      action.sa_flags |= kSaRestorer;
      action.sa_restorer = ToGuestAddr(args->restorer.data());
    }
    int err = 0;
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &action, nullptr, &err));
    if (args->alt_stack != nullptr) {
      EXPECT_TRUE(GetCurrentGuestThread()->SigAltStack(args->alt_stack, nullptr, &err));
    }
    const bool is_in_syscall = args->arrival == Arrival::kInSyscall;
    if (is_in_syscall) {
      sigset_t mask;
      sigemptyset(&mask);
      sigaddset(&mask, SIGUSR1);
      EXPECT_EQ(pthread_sigmask(SIG_BLOCK, &mask, nullptr), 0);
      EXPECT_EQ(syscall(SYS_tgkill, getpid(), GettidSyscall(), SIGUSR1), 0);
    }
    GuestCall call;
    call.AddArgGuestAddr(ToGuestAddr(&run));
    call.RunVoid(ToGuestAddr(is_in_syscall ? &unblocks_signal[0] : &sends_signal[0]));
    if (args->alt_stack != nullptr) {
      EXPECT_TRUE(GetCurrentGuestThread()->SigAltStack(nullptr, args->alt_stack, &err));
    }
    return nullptr;
  };
  pthread_t worker;
  EXPECT_EQ(pthread_create(&worker, nullptr, body, &args), 0);
  EXPECT_EQ(pthread_join(worker, nullptr), 0);
  return args.run;
}

// Unwinders and crash reporters rely on what is where: siginfo at SP, ucontext behind it, and on
// top a record with the interrupted x29 and x30 that x29 points to.
TEST(GuestSignalHandlingGlibcTest, FrameHasLayoutOfKernel) {
  alignas(16) static const uint32_t handler[] = {
      0x910003e9,  // mov x9, sp
      0xa90406a9,  // stp x9, x1, [x21, #64]
      0xa90576a2,  // stp x2, x29, [x21, #80]
      0xa9402ba9,  // ldp x9, x10, [x29]
      0xa9062aa9,  // stp x9, x10, [x21, #96]
      0xf940d049,  // ldr x9, [x2, #416] (saved x29)
      0xf940d44a,  // ldr x10, [x2, #424] (saved x30)
      0xa9072aa9,  // stp x9, x10, [x21, #112]
      0xd65f03c0,  // ret
  };
  constexpr uint64_t kSiginfoSize = 128;
  constexpr uint64_t kUcontextSize = 4560;
  for (Arrival arrival : {Arrival::kAtDispatcher, Arrival::kInSyscall}) {
    SCOPED_TRACE(arrival == Arrival::kInSyscall ? "in syscall" : "at dispatcher");
    const SignalRun run = DeliverSignal(arrival, 0, handler);
    const uint64_t sp = run.seen[0];
    EXPECT_NE(sp, 0u);
    EXPECT_EQ(sp % 16, 0u);
    EXPECT_EQ(run.seen[1], sp);
    EXPECT_EQ(run.seen[2], sp + kSiginfoSize);
    EXPECT_EQ(run.seen[3], sp + kSiginfoSize + kUcontextSize);
    EXPECT_EQ(run.seen[4], run.seen[6]);
    EXPECT_EQ(run.seen[5], run.seen[7]);
    EXPECT_GT(run.seen[4], run.seen[3]) << "x29 of the interrupted code";
    EXPECT_EQ(run.x27, 10u);
  }
}

// Code that brings its own way out of a handler, as runtimes and static libraries do.
TEST(GuestSignalHandlingGlibcTest, HandlerEndsWithSigreturn) {
  alignas(16) static const uint32_t handler[] = {
      0xf94002a9,  // ldr x9, [x21]
      0x91000529,  // add x9, x9, #1
      0xf90002a9,  // str x9, [x21] (handled)
      0xd280001b,  // mov x27, #0
      0xd2801168,  // mov x8, #139 (rt_sigreturn)
      0xd4000001,  // svc #0
      0xf9000aa9,  // str x9, [x21, #16] (came_back)
      0xd65f03c0,  // ret
  };
  for (Arrival arrival : {Arrival::kAtDispatcher, Arrival::kInSyscall}) {
    SCOPED_TRACE(arrival == Arrival::kInSyscall ? "in syscall" : "at dispatcher");
    const SignalRun run = DeliverSignal(arrival, 0, handler);
    EXPECT_EQ(run.handled, 1u);
    EXPECT_EQ(run.came_back, 0u);
    EXPECT_EQ(run.x27, 10u);
  }
}

// The kernel has the handler return to sa_restorer, which may do something else before it ends the
// signal.
TEST(GuestSignalHandlingGlibcTest, HandlerReturnsToRestorer) {
  alignas(16) static const uint32_t handler[] = {
      0xf94002a9,  // ldr x9, [x21]
      0x91000529,  // add x9, x9, #1
      0xf90002a9,  // str x9, [x21] (handled)
      0xd280001b,  // mov x27, #0
      0xd65f03c0,  // ret
  };
  alignas(16) static const uint32_t restorer[] = {
      0xf94006a9,  // ldr x9, [x21, #8]
      0x91000529,  // add x9, x9, #1
      0xf90006a9,  // str x9, [x21, #8] (restored)
      0xd2801168,  // mov x8, #139 (rt_sigreturn)
      0xd4000001,  // svc #0
      0xf9000aa9,  // str x9, [x21, #16] (came_back)
      0xd65f03c0,  // ret
  };
  for (Arrival arrival : {Arrival::kAtDispatcher, Arrival::kInSyscall}) {
    SCOPED_TRACE(arrival == Arrival::kInSyscall ? "in syscall" : "at dispatcher");
    const SignalRun run = DeliverSignal(arrival, 0, handler, restorer);
    EXPECT_EQ(run.handled, 1u);
    EXPECT_EQ(run.restored, 1u);
    EXPECT_EQ(run.came_back, 0u);
    EXPECT_EQ(run.x27, 10u);
  }
}

// The handler of a signal that arrived in a system call jumps away, as siglongjmp of a static libc
// does. The host still waits for it when the next handler starts at the same place of the alternate
// stack, and must not take the end of that one for the end of the first.
TEST(GuestSignalHandlingGlibcTest, SigreturnAfterHandlerInSyscallWasLeftByJump) {
  alignas(16) static const uint32_t handler[] = {
      0xf94002a9,  // ldr x9, [x21]
      0x9100052a,  // add x10, x9, #1
      0xf90002aa,  // str x10, [x21] (handled)
      0x910003ea,  // mov x10, sp
      0xb5000169,  // cbnz x9, 1f
      0xf90022aa,  // str x10, [x21, #64]
      0xf94003bd,  // ldr x29, [x29] (of the interrupted code, the same as its sp)
      0x910003bf,  // mov sp, x29
      0xa94286a0,  // ldp x0, x1, [x21, #40]
      0xd2800142,  // mov x2, #10 (SIGUSR1)
      0xd2801068,  // mov x8, #131 (tgkill)
      0xd4000001,  // svc #0
      0xf9002abb,  // str x27, [x21, #80]
      0xa8c17bfd,  // ldp x29, x30, [sp], #16
      0xd65f03c0,  // ret (from the interrupted code)
      0xf90026aa,  // 1: str x10, [x21, #72]
      0xd280001b,  // mov x27, #0
      0xd2801168,  // mov x8, #139 (rt_sigreturn)
      0xd4000001,  // svc #0
      0xf9000aa9,  // str x9, [x21, #16] (came_back)
      0xd65f03c0,  // ret
  };
  alignas(16) static uint8_t memory[16 * 1024];
  stack_t stack{};
  stack.ss_sp = memory;
  stack.ss_size = sizeof(memory);
  const SignalRun run =
      DeliverSignal(Arrival::kInSyscall, SA_ONSTACK | SA_NODEFER, handler, {}, &stack);
  EXPECT_EQ(run.handled, 2u);
  EXPECT_NE(run.seen[0], 0u);
  EXPECT_EQ(run.seen[0], run.seen[1]) << "the case under test";
  EXPECT_EQ(run.came_back, 0u);
  EXPECT_EQ(run.seen[2], 10u) << "did not go on behind the second system call";
  EXPECT_EQ(run.x27, 0u) << "went on behind the first system call";
}

// The kernel refuses a frame that it does not understand, and the thread gets SIGSEGV.
alignas(16) const uint32_t kDamagesFrame[] = {
    0x52800029,  // mov w9, #1
    0xb901d049,  // str w9, [x2, #464] (fpsimd_context.head.magic)
    0xd65f03c0,  // ret
};

TEST(GuestSignalHandlingGlibcTest, DamagedFrameEndsWithSigsegv) {
  for (Arrival arrival : {Arrival::kAtDispatcher, Arrival::kInSyscall}) {
    SCOPED_TRACE(arrival == Arrival::kInSyscall ? "in syscall" : "at dispatcher");
    EXPECT_EXIT(
        {
          DeliverSignal(arrival, 0, kDamagesFrame);
          _exit(0);
        },
        ::testing::KilledBySignal(SIGSEGV),
        "");
  }
}

TEST(GuestSignalHandlingGlibcTest, GuestCannotIgnoreSigsegvOfDamagedFrame) {
  for (Arrival arrival : {Arrival::kAtDispatcher, Arrival::kInSyscall}) {
    SCOPED_TRACE(arrival == Arrival::kInSyscall ? "in syscall" : "at dispatcher");
    EXPECT_EXIT(
        {
          InitBerberis();
          Guest_sigaction action{};
          action.guest_sa_sigaction = Guest_SIG_IGN;
          int err = 0;
          if (!SetGuestSignalHandler(SIGSEGV, &action, nullptr, &err)) {
            _exit(1);
          }
          DeliverSignal(arrival, 0, kDamagesFrame);
          _exit(0);
        },
        ::testing::KilledBySignal(SIGSEGV),
        "");
  }
}

TEST(GuestSignalHandlingGlibcTest, GuestCanHandleSigsegvOfDamagedFrame) {
  alignas(16) static const uint32_t sigsegv_handler[] = {
      0xb9400829,  // ldr w9, [x1, #8] (si_code)
      0xf940082a,  // ldr x10, [x1, #16] (si_addr)
      0xa9042aa9,  // stp x9, x10, [x21, #64]
      0xf940d849,  // ldr x9, [x2, #432] (saved sp)
      0xf9002aa9,  // str x9, [x21, #80]
      0xd65f03c0,  // ret
  };
  InitBerberis();
  ScopedExecutableCode exec_sigsegv_handler(sigsegv_handler, sizeof(sigsegv_handler));
  ScopedGuestSignalAction restore(SIGSEGV);
  Guest_sigaction action{};
  action.guest_sa_sigaction = ToGuestAddr(&sigsegv_handler[0]);
  action.sa_flags = SA_SIGINFO;
  int err = 0;
  ASSERT_TRUE(SetGuestSignalHandler(SIGSEGV, &action, nullptr, &err));
  const SignalRun run = DeliverSignal(Arrival::kAtDispatcher, 0, kDamagesFrame);
  EXPECT_EQ(run.seen[0], static_cast<uint64_t>(SEGV_ACCERR));
  EXPECT_NE(run.seen[1], 0u);
  EXPECT_EQ(run.seen[1], run.seen[2]);
  EXPECT_EQ(run.x27, 10u);
}

// The stack is switched off while the handler runs on it, and the signal frame brings it back.
TEST(GuestSignalHandlingGlibcTest, AutodisarmedAltStackComesBack) {
  constexpr int kSsAutodisarm = static_cast<int>(1u << 31);  // Not in glibc.
  alignas(16) static const uint32_t handler[] = {
      0x910003e9,  // mov x9, sp
      0xf90022a9,  // str x9, [x21, #64]
      0xd2800000,  // mov x0, #0
      0x910142a1,  // add x1, x21, #80
      0xd2801088,  // mov x8, #132 (sigaltstack)
      0xd4000001,  // svc #0
      0xd65f03c0,  // ret
  };
  alignas(16) static uint8_t memory[16 * 1024];
  for (Arrival arrival : {Arrival::kAtDispatcher, Arrival::kInSyscall}) {
    SCOPED_TRACE(arrival == Arrival::kInSyscall ? "in syscall" : "at dispatcher");
    for (int flags : {0, kSsAutodisarm}) {
      stack_t stack{};
      stack.ss_sp = memory;
      stack.ss_size = sizeof(memory);
      stack.ss_flags = flags;
      const SignalRun run = DeliverSignal(arrival, SA_ONSTACK, handler, {}, &stack);
      EXPECT_EQ(run.x27, 10u);
      EXPECT_GE(run.seen[0], ToGuestAddr(&memory[0]));
      EXPECT_LT(run.seen[0], ToGuestAddr(&memory[0]) + sizeof(memory));
      stack_t in_handler;
      static_assert(sizeof(in_handler) == 3 * sizeof(run.seen[0]));
      memcpy(&in_handler, &run.seen[2], sizeof(in_handler));
      if (flags == 0) {
        EXPECT_EQ(in_handler.ss_sp, static_cast<void*>(memory));
        EXPECT_EQ(in_handler.ss_flags, SS_ONSTACK);
      } else {
        EXPECT_EQ(in_handler.ss_sp, nullptr);
        EXPECT_EQ(in_handler.ss_flags, SS_DISABLE);
      }
      EXPECT_EQ(stack.ss_sp, static_cast<void*>(memory));
      EXPECT_EQ(stack.ss_size, sizeof(memory));
      EXPECT_EQ(stack.ss_flags, flags);
    }
  }
}

// abort() of guest code gets to the guest's handler. The host has its own action back as soon as
// there is no such handler.
TEST(GuestSignalHandlingGlibcTest, GuestHandlesItsOwnAbort) {
  auto run = [] {
    InitBerberis();
    alignas(16) static const uint32_t handler[] = {
        0xf94002a9,  // ldr x9, [x21]
        0x91000529,  // add x9, x9, #1
        0xf90002a9,  // str x9, [x21] (handled)
        0xb9400829,  // ldr w9, [x1, #8] (si_code)
        0xf90022a9,  // str x9, [x21, #64]
        0xd65f03c0,  // ret
    };
    alignas(16) static const uint32_t code[] = {
        0xa9bf7bfd,  // stp x29, x30, [sp, #-16]!
        0x910003fd,  // mov x29, sp
        0xaa0503f5,  // mov x21, x5
        0xaa0003e8,  // mov x8, x0
        0xaa0103e0,  // mov x0, x1
        0xaa0203e1,  // mov x1, x2
        0xaa0303e2,  // mov x2, x3
        0xaa0403e3,  // mov x3, x4
        0xd4000001,  // svc #0
        0xa8c17bfd,  // ldp x29, x30, [sp], #16
        0xd65f03c0,  // ret
    };
    ScopedExecutableCode exec_handler(handler, sizeof(handler));
    ScopedExecutableCode exec_code(code, sizeof(code));
    struct sigaction host_before{}, host_after{};
    sigaction(SIGABRT, nullptr, &host_before);
    siginfo_t info{};
    info.si_code = SI_QUEUE;
    struct Call {
      uint64_t nr;
      int si_code;
    };
    bool ok = true;
    // tgkill, and rt_tgsigqueueinfo, which bionic's abort() uses.
    for (const Call& call : {Call{131, SI_TKILL}, Call{240, SI_QUEUE}}) {
      for (unsigned long flags : {0ul, static_cast<unsigned long>(SA_RESETHAND)}) {
        Guest_sigaction action{}, now{};
        action.guest_sa_sigaction = ToGuestAddr(&handler[0]);
        action.sa_flags = SA_SIGINFO | flags;
        int err = 0;
        ok &= SetGuestSignalHandler(SIGABRT, &action, nullptr, &err);
        ok &= SetGuestSignalHandler(SIGABRT, nullptr, &now, &err);
        ok &= now.guest_sa_sigaction == action.guest_sa_sigaction;
        ok &= now.sa_flags == action.sa_flags;
        SignalRun result{};
        GuestCall guest_call;
        guest_call.AddArgInt64(call.nr);
        guest_call.AddArgInt64(getpid());
        guest_call.AddArgInt64(GettidSyscall());
        guest_call.AddArgInt64(SIGABRT);
        guest_call.AddArgGuestAddr(ToGuestAddr(&info));
        guest_call.AddArgGuestAddr(ToGuestAddr(&result));
        ok &= guest_call.RunResInt64(ToGuestAddr(&code[0])) == 0;
        ok &= result.handled == 1;
        ok &= result.seen[0] == static_cast<uint32_t>(call.si_code);
        ok &= SetGuestSignalHandler(SIGABRT, nullptr, &now, &err);
        ok &= (now.guest_sa_sigaction == action.guest_sa_sigaction) == (flags == 0);
      }
    }
    sigaction(SIGABRT, nullptr, &host_after);
    ok &= host_before.sa_handler == host_after.sa_handler;
    _exit(ok ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// Counts its calls and keeps the last si_code. Can also run while the thread is in host code.
struct AbortHandler {
  uint64_t handled = 0;
  uint64_t si_code = 0;
  alignas(16) uint32_t code[8] = {
      0x580000c9,  // ldr x9, &code[6]
      0xf940012a,  // ldr x10, [x9]
      0x9100054a,  // add x10, x10, #1
      0xb9400828,  // ldr w8, [x1, #8] (si_code)
      0xa900212a,  // stp x10, x8, [x9]
      0xd65f03c0,  // ret
  };
  ScopedExecutableCode exec{code, sizeof(code)};

  AbortHandler() {
    const GuestAddr handled_addr = ToGuestAddr(&handled);
    memcpy(&code[6], &handled_addr, sizeof(handled_addr));
  }
};

long SendAbortTo(pid_t tid) {
  return syscall(SYS_tgkill, getpid(), tid, SIGABRT);
}

bool SetAbortAction(GuestAddr handler, unsigned long flags = 0) {
  Guest_sigaction action{};
  action.guest_sa_sigaction = handler;
  action.sa_flags = flags;
  int err = 0;
  return SetGuestSignalHandler(SIGABRT, &action, nullptr, &err);
}

// For a test in a child process. Call after InitBerberis, which makes the process ignore SIGALRM.
void SetTimeout() {
  signal(SIGALRM, SIG_DFL);
  alarm(30);
}

TEST(GuestSignalHandlingGlibcTest, GuestHandlesAbortFromElsewhere) {
  auto run = [] {
    InitBerberis();
    GetCurrentGuestThread();
    SetTimeout();
    AbortHandler handler;
    bool ok = SetAbortAction(ToGuestAddr(&handler.code[0]), SA_SIGINFO);
    // Another thread of the guest.
    pthread_t worker;
    static pid_t tid;
    tid = GettidSyscall();
    auto body = [](void*) -> void* {
      return reinterpret_cast<void*>(SendAbortTo(tid));
    };
    void* result = nullptr;
    ok &= pthread_create(&worker, nullptr, body, nullptr) == 0;
    ok &= pthread_join(worker, &result) == 0 && result == nullptr;
    ok &= handler.handled == 1 && handler.si_code == static_cast<uint32_t>(SI_TKILL);
    // Another process.
    const pid_t child = fork();
    if (child == 0) {
      _exit(kill(getppid(), SIGABRT) == 0 ? 0 : 1);
    }
    int status = 1;
    while (waitpid(child, &status, 0) == -1 && errno == EINTR) {
    }
    ok &= status == 0 && handler.handled == 2 && handler.si_code == SI_USER;
    // What the proxies of these functions do. Here the host sends it from its own code.
    ok &= pthread_kill(pthread_self(), SIGABRT) == 0;
    ok &= handler.handled == 3 && handler.si_code == static_cast<uint32_t>(SI_TKILL);
    ok &= pthread_sigqueue(pthread_self(), SIGABRT, sigval{}) == 0;
    ok &= handler.handled == 4 && handler.si_code == static_cast<uint32_t>(SI_QUEUE);
    _exit(ok ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// What counts is the action at the time when the signal gets through. But ignoring it drops what is
// already there.
TEST(GuestSignalHandlingGlibcTest, GuestChangesActionOfBlockedAbort) {
  auto run = [] {
    InitBerberis();
    GetCurrentGuestThread();
    AbortHandler handler;
    const GuestAddr handler_addr = ToGuestAddr(&handler.code[0]);
    sigset_t abort_only, old_mask;
    sigemptyset(&abort_only);
    sigaddset(&abort_only, SIGABRT);
    bool ok = sigprocmask(SIG_BLOCK, &abort_only, &old_mask) == 0;
    ok &= SendAbortTo(GettidSyscall()) == 0;
    ok &= SetAbortAction(handler_addr);
    ok &= sigprocmask(SIG_SETMASK, &old_mask, nullptr) == 0;
    ok &= handler.handled == 1;

    ok &= sigprocmask(SIG_BLOCK, &abort_only, nullptr) == 0;
    ok &= SendAbortTo(GettidSyscall()) == 0;
    ok &= SetAbortAction(Guest_SIG_IGN);
    ok &= SetAbortAction(handler_addr);
    ok &= sigprocmask(SIG_SETMASK, &old_mask, nullptr) == 0;
    ok &= handler.handled == 1;
    _exit(ok ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

TEST(GuestSignalHandlingGlibcTest, GuestIgnoresAbort) {
  auto run = [] {
    InitBerberis();
    GuestThread* thread = GetCurrentGuestThread();
    struct sigaction host_before{}, host_after{};
    sigaction(SIGABRT, nullptr, &host_before);
    Guest_sigaction ignored{}, now{};
    ignored.guest_sa_sigaction = Guest_SIG_IGN;
    ignored.sa_flags = SA_RESTART | SA_RESETHAND;
    ignored.sa_mask.__bits[0] = 1ul << (SIGUSR2 - 1);
    int err = 0;
    bool ok = SetGuestSignalHandler(SIGABRT, &ignored, nullptr, &err);
    siginfo_t info{};
    info.si_code = SI_QUEUE;
    info.si_pid = getpid();
    ok &= SendAbortTo(GettidSyscall()) == 0;
    ok &= syscall(SYS_rt_tgsigqueueinfo, getpid(), GettidSyscall(), SIGABRT, &info) == 0;
    ok &= syscall(SYS_rt_sigqueueinfo, getpid(), SIGABRT, &info) == 0;
    ok &= kill(getpid(), SIGABRT) == 0;
    // What clone3 does for CLONE_CLEAR_SIGHAND.
    ClearGuestSignalHandlers(thread);
    ok &= SetGuestSignalHandler(SIGABRT, nullptr, &now, &err);
    ok &= now.guest_sa_sigaction == Guest_SIG_IGN && now.sa_flags == ignored.sa_flags &&
          now.sa_mask.__bits[0] == ignored.sa_mask.__bits[0];
    ok &= SetAbortAction(Guest_SIG_DFL);
    ok &= SetGuestSignalHandler(SIGABRT, nullptr, &now, &err);
    ok &= now.guest_sa_sigaction == Guest_SIG_DFL && now.sa_flags == 0;
    sigaction(SIGABRT, nullptr, &host_after);
    ok &= host_before.sa_handler == host_after.sa_handler;
    _exit(ok ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// A failed check of the translator ends in the handler that the host had, whatever the guest has
// set.
TEST(GuestSignalHandlingGlibcTest, AbortOfHostGoesToHostHandler) {
  auto run = [](bool ignores, bool without_siginfo) {
    struct sigaction host{};
    host.sa_flags = SA_SIGINFO;
    host.sa_sigaction = [](int, siginfo_t*, void* context) {
      // Our handler blocks SIGUSR2. This one must have interrupted abort() and not that handler.
      _exit(sigismember(&static_cast<ucontext_t*>(context)->uc_sigmask, SIGUSR2) ? 3 : 42);
    };
    sigaction(SIGABRT, &host, nullptr);
    InitBerberis();
    GetCurrentGuestThread();
    SetTimeout();
    AbortHandler handler;
    Guest_sigaction action{};
    action.guest_sa_sigaction = ignores ? Guest_SIG_IGN : ToGuestAddr(&handler.code[0]);
    action.sa_flags = SA_NODEFER;
    action.sa_mask.__bits[0] = 1ul << (SIGUSR2 - 1);
    int err = 0;
    if (!SetGuestSignalHandler(SIGABRT, &action, nullptr, &err)) {
      _exit(1);
    }
    if (without_siginfo) {
      // The kernel has no memory for siginfo then and sends the signal without it.
      const rlimit none{};
      setrlimit(RLIMIT_SIGPENDING, &none);
    }
    abort();
  };
  for (bool ignores : {false, true}) {
    for (bool without_siginfo : {false, true}) {
      EXPECT_EXIT(run(ignores, without_siginfo), ::testing::ExitedWithCode(42), "");
    }
  }
}

// Host code that adds its handler to ours still calls it after the guest has changed the action.
TEST(GuestSignalHandlingGlibcTest, AbortOfHostWithHandlerAroundOurs) {
  static struct sigaction inner;
  auto run = [](bool guest_handles_again, bool host_handles) {
    struct sigaction host{};
    host.sa_handler = [](int) { _exit(42); };
    if (host_handles) {
      sigaction(SIGABRT, &host, nullptr);
    } else {
      // The handler of the host leads back to ours, so only the default action can end this.
      host.sa_flags = SA_SIGINFO;
      host.sa_sigaction = [](int sig, siginfo_t* info, void* context) {
        inner.sa_sigaction(sig, info, context);
      };
      sigaction(SIGABRT, &host, nullptr);
    }
    InitBerberis();
    GetCurrentGuestThread();
    AbortHandler handler;
    bool ok = SetAbortAction(ToGuestAddr(&handler.code[0]));
    struct sigaction outer{};
    outer.sa_flags = SA_SIGINFO;
    outer.sa_sigaction = [](int sig, siginfo_t* info, void* context) {
      inner.sa_sigaction(sig, info, context);
    };
    ok &= sigaction(SIGABRT, &outer, &inner) == 0;
    ok &= SetAbortAction(Guest_SIG_DFL);
    if (guest_handles_again) {
      ok &= SetAbortAction(ToGuestAddr(&handler.code[0]));
    }
    if (!ok) {
      _exit(1);
    }
    SetTimeout();  // In case the handlers call each other forever.
    abort();
  };
  EXPECT_EXIT(run(false, true), ::testing::ExitedWithCode(42), "");
  EXPECT_EXIT(run(true, true), ::testing::ExitedWithCode(42), "");
  EXPECT_EXIT(run(false, false), ::testing::KilledBySignal(SIGABRT), "");
  EXPECT_EXIT(run(true, false), ::testing::KilledBySignal(SIGABRT), "");
}

}  // namespace

}  // namespace berberis

#endif  // defined(__GLIBC__)
