// A handler must see the FP environment of the code it interrupts, as the kernel leaves it on Arm.

#include "gtest/gtest.h"

#include <pthread.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
#include <xmmintrin.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <iterator>

#include "berberis/guest_abi/guest_call.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_os_primitives/guest_signal_arch.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime/berberis.h"

namespace berberis {

namespace {

struct Result {
  uint64_t fpsr;           // MRS in the handler.
  uint64_t ucontext_fpsr;  // In fpsimd_context.
  uint64_t two_thirds;     // Computed in the handler.
  uint64_t restored_fpsr;
  uint64_t restored_fpcr;
  uint64_t restored_two_thirds;
  uint64_t restored_after_fdiv_fpsr;
};

// The signal is delivered inside a syscall, so the guest handler runs on top of the host's.
TEST(GuestSignalFpEnv, HandlerInheritsFpcrAndFpsr) {
  pthread_t thread;
  Result result{};
  auto body = [](void* arg) -> void* {
    InitBerberis();
    alignas(8) static const uint32_t handler[] = {
        0xd53b442a,  // mrs x10, fpsr
        0xb941d84b,  // ldr w11, [x2, #472] (fpsimd_context.fpsr)
        0xa9002eaa,  // stp x10, x11, [x21]
        0x1e201000,  // fmov s0, #2.0
        0x1e211001,  // fmov s1, #3.0
        0x1e211800,  // fdiv s0, s0, s1
        0x1e26000a,  // fmov w10, s0
        0xf9000aaa,  // str x10, [x21, #16]
        0xb901d85f,  // str wzr, [x2, #472] (clear restored FPSR)
        0x52a0080a,  // mov w10, #0x400000 (round toward +infinity)
        0xb901dc4a,  // str w10, [x2, #476] (restore FPCR)
        0xd65f03c0,  // ret
    };
    static const uint32_t code[] = {
        0xa9bf57fe,  // stp x30, x21, [sp, #-16]!
        0xaa0003f5,  // mov x21, x0
        0xaa0103e0,  // mov x0, x1
        0xaa0203e1,  // mov x1, x2
        0xd2800142,  // mov x2, #10 (SIGUSR1)
        0x52a01803,  // mov w3, #0xc00000
        0xd51b4403,  // msr fpcr, x3 (round toward zero)
        0xd51b443f,  // msr fpsr, xzr
        0x1e2e1000,  // fmov s0, #1.0
        0x1e2703e1,  // fmov s1, wzr
        0x1e211800,  // fdiv s0, s0, s1
        0xd2801068,  // mov x8, #131 (tgkill)
        0xd4000001,  // svc #0
        0xd53b442a,  // mrs x10, fpsr
        0xd53b440b,  // mrs x11, fpcr
        0xa901aeaa,  // stp x10, x11, [x21, #24]
        0x1e201000,  // fmov s0, #2.0
        0x1e211001,  // fmov s1, #3.0
        0x1e211800,  // fdiv s0, s0, s1
        0x1e26000a,  // fmov w10, s0
        0xf90016aa,  // str x10, [x21, #40]
        0xd53b442a,  // mrs x10, fpsr
        0xf9001aaa,  // str x10, [x21, #48]
        0xd51b441f,  // msr fpcr, xzr
        0xd51b443f,  // msr fpsr, xzr
        0xa8c157fe,  // ldp x30, x21, [sp], #16
        0xd65f03c0,  // ret
    };
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error));
    GuestCall call;
    call.AddArgGuestAddr(ToGuestAddr(arg));
    call.AddArgInt64(getpid());
    call.AddArgInt64(syscall(SYS_gettid));
    call.RunVoid(ToGuestAddr(code));
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &old_action, nullptr, &error));
    return nullptr;
  };
  ASSERT_EQ(0, pthread_create(&thread, nullptr, body, &result));
  ASSERT_EQ(0, pthread_join(thread, nullptr));
  EXPECT_EQ(result.fpsr, 2u);  // DZC
  EXPECT_EQ(result.ucontext_fpsr, 2u);
  EXPECT_EQ(result.two_thirds, 0x3f2aaaaau);  // Rounded to nearest it ends in b.
  EXPECT_EQ(result.restored_fpsr, 0u);  // Handler explicitly cleared saved FPSR.
  EXPECT_EQ(result.restored_fpcr, 0x400000u);
  EXPECT_EQ(result.restored_two_thirds, 0x3f2aaaabu);  // New rounding applies to FP hardware.
  EXPECT_EQ(result.restored_after_fdiv_fpsr, 0x10u);  // Only IXC, not old DZC.
}

// The signal arrives in translated code, which handles it at the next loop iteration.
TEST(GuestSignalFpEnv, InterruptedCodeKeepsItsFpcr) {
  struct Shared {
    std::atomic<uint32_t> tid;
    std::atomic<uint32_t> started;
    std::atomic<uint32_t> handled;
    uint32_t unused;
    uint64_t third;
    uint64_t fpcr;
  };
  Shared shared{};
  auto body = [](void* arg) -> void* {
    InitBerberis();
    alignas(8) static const uint32_t handler[] = {
        0x52a01803,  // mov w3, #0xc00000
        0xd51b4403,  // msr fpcr, x3 (round toward zero)
        0x5280002a,  // mov w10, #1
        0xb9000aaa,  // str w10, [x21, #8]
        0xd65f03c0,  // ret
    };
    static const uint32_t code[] = {
        0xa9bf57fe,  // stp x30, x21, [sp, #-16]!
        0xaa0003f5,  // mov x21, x0
        0x5280002a,  // mov w10, #1
        0xb90006aa,  // str w10, [x21, #4]
        0xb9400aab,  // ldr w11, [x21, #8]
        0x34ffffeb,  // cbz w11, .-4
        0x1e2e1000,  // fmov s0, #1.0
        0x1e211001,  // fmov s1, #3.0
        0x1e211800,  // fdiv s0, s0, s1
        0x1e26000a,  // fmov w10, s0
        0xf9000aaa,  // str x10, [x21, #16]
        0xd53b440a,  // mrs x10, fpcr
        0xf9000eaa,  // str x10, [x21, #24]
        0xd51b441f,  // msr fpcr, xzr
        0xa8c157fe,  // ldp x30, x21, [sp], #16
        0xd65f03c0,  // ret
    };
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error));
    static_cast<Shared*>(arg)->tid = syscall(SYS_gettid);
    GuestCall call;
    call.AddArgGuestAddr(ToGuestAddr(arg));
    call.RunVoid(ToGuestAddr(code));
    EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &old_action, nullptr, &error));
    return nullptr;
  };
  pthread_t thread;
  ASSERT_EQ(0, pthread_create(&thread, nullptr, body, &shared));
  while (shared.started == 0) {
    usleep(100);
  }
  ASSERT_EQ(0, syscall(SYS_tgkill, getpid(), shared.tid.load(), SIGUSR1));
  ASSERT_EQ(0, pthread_join(thread, nullptr));
  EXPECT_EQ(shared.third, 0x3eaaaaabu);  // Rounded toward zero it ends in a.
  EXPECT_EQ(shared.fpcr, 0u);
}

// The signal arrives in host code, on a thread that runs no guest code but the handler.
TEST(GuestSignalFpEnv, InterruptedHostCodeKeepsItsMxcsr) {
  static constexpr uint32_t kMxcsr =
      _MM_MASK_MASK | _MM_ROUND_DOWN | _MM_FLUSH_ZERO_ON | _MM_EXCEPT_DIV_ZERO;
  struct Mxcsr {
    uint32_t unchanged;
    uint32_t changed;
    uint32_t default_nan;
  };
  Mxcsr mxcsr{};
  auto body = [](void* arg) -> void* {
    InitBerberis();
    alignas(8) static const uint32_t handler[] = {
        0x52a01803,  // mov w3, #0xc00000
        0xd51b4403,  // msr fpcr, x3 (round toward zero)
        0x1e201000,  // fmov s0, #2.0
        0x1e211001,  // fmov s1, #3.0
        0x1e211800,  // fdiv s0, s0, s1
        0xd65f03c0,  // ret
    };
    alignas(8) static const uint32_t changing_handler[] = {
        0x52a0080a,  // mov w10, #0x400000 (round toward +infinity)
        0xb901dc4a,  // str w10, [x2, #476] (fpsimd_context.fpcr)
        0xd65f03c0,  // ret
    };
    alignas(8) static const uint32_t default_nan_handler[] = {
        0xb941dc4a,  // ldr w10, [x2, #476] (fpsimd_context.fpcr)
        0x3207014a,  // orr w10, w10, #0x2000000 (DN, which MXCSR does not have)
        0xb901dc4a,  // str w10, [x2, #476]
        0xd65f03c0,  // ret
    };
    auto run = [](const uint32_t* handler, size_t size) {
      GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), size);
      Guest_sigaction action{}, old_action{};
      action.guest_sa_sigaction = ToGuestAddr(handler);
      action.sa_flags = SA_SIGINFO;
      int error = 0;
      EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error));
      const uint32_t saved = _mm_getcsr();
      _mm_setcsr(kMxcsr);
      syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), SIGUSR1);
      const uint32_t mxcsr = _mm_getcsr();
      _mm_setcsr(saved);
      EXPECT_TRUE(SetGuestSignalHandler(SIGUSR1, &old_action, nullptr, &error));
      return mxcsr;
    };
    *static_cast<Mxcsr*>(arg) = {.unchanged = run(handler, sizeof(handler)),
                                 .changed = run(changing_handler, sizeof(changing_handler)),
                                 .default_nan =
                                     run(default_nan_handler, sizeof(default_nan_handler))};
    return nullptr;
  };
  pthread_t thread;
  ASSERT_EQ(0, pthread_create(&thread, nullptr, body, &mxcsr));
  ASSERT_EQ(0, pthread_join(thread, nullptr));
  EXPECT_EQ(mxcsr.unchanged, kMxcsr);
  EXPECT_EQ(mxcsr.changed, _MM_MASK_MASK | _MM_ROUND_UP | _MM_FLUSH_ZERO_ON | _MM_EXCEPT_DIV_ZERO);
  EXPECT_EQ(mxcsr.default_nan, kMxcsr);
}

// A signal may arrive while this thread changes the table of signal actions.
TEST(GuestSignalAction, SetHandlerWhileSignalsArrive) {
  auto run = [] {
    InitBerberis();
    alignas(8) static const uint32_t handler[] = {0xd65f03c0};  // ret
    GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(handler), sizeof(handler));
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    bool ok = SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error);
    static std::atomic<bool> stop = false;
    static const pid_t tid = syscall(SYS_gettid);
    pthread_t thread;
    ok &= pthread_create(
              &thread,
              nullptr,
              [](void*) -> void* {
                const time_t begin = time(nullptr);
                while (!stop) {
                  if (time(nullptr) > begin + 20) {
                    _exit(2);  // The other thread hangs.
                  }
                  syscall(SYS_tgkill, getpid(), tid, SIGUSR1);
                  usleep(20);
                }
                return nullptr;
              },
              nullptr) == 0;
    for (int i = 0; ok && i < 100000; i++) {
      ok &= SetGuestSignalHandler(SIGUSR2, &action, &old_action, &error);
    }
    stop = true;
    pthread_join(thread, nullptr);
    _exit(ok ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

// Signals run their handler right away during a syscall. One that arrives during a fork must not
// wait for a lock which the fork holds, to translate its handler.
TEST(GuestSignalAction, ForkWhileSignalsArrive) {
  auto run = [] {
    InitBerberis();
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
    Guest_sigaction action{}, old_action{};
    action.guest_sa_sigaction = ToGuestAddr(handler);
    action.sa_flags = SA_SIGINFO;
    int error = 0;
    bool ok = SetGuestSignalHandler(SIGUSR1, &action, &old_action, &error);
    static std::atomic<bool> stop = false;
    static const pid_t tid = syscall(SYS_gettid);
    pthread_t thread;
    ok &= pthread_create(
              &thread,
              nullptr,
              [](void*) -> void* {
                const time_t begin = time(nullptr);
                while (!stop && next < std::end(rets) - 1) {
                  if (time(nullptr) > begin + 20) {
                    _exit(2);  // The other thread hangs.
                  }
                  syscall(SYS_tgkill, getpid(), tid, SIGUSR1);
                  usleep(20);
                }
                return nullptr;
              },
              nullptr) == 0;
    for (int i = 0; ok && i < 200; i++) {
      pid_t pid = CloneGuestThread(GetCurrentGuestThread(), SIGCHLD, 0, 0, 0, 0);
      if (pid == 0) {
        _exit(0);
      }
      int status = -1;
      while (waitpid(pid, &status, 0) == -1 && errno == EINTR) {
      }
      ok &= status == 0;
    }
    stop = true;
    pthread_join(thread, nullptr);
    _exit(ok && next != rets ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

}  // namespace

}  // namespace berberis
