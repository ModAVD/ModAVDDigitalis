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

#include <ucontext.h>

#include <atomic>
#include <bit>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <memory>
#include <mutex>
// region digitalis
#include <algorithm>

#include <android/log.h>
#include <dlfcn.h>
#include <link.h>
#include <sys/auxv.h>
#include <sys/syscall.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif
// endregion

#if defined(__BIONIC__)
#include <platform/bionic/reserved_signals.h>
#endif

#include "berberis/base/checks.h"
#include "berberis/base/config_globals.h"
#include "berberis/base/forever_alloc.h"
// region digitalis
#include "berberis/base/gettid.h"
// endregion
#include "berberis/base/host_signal.h"
// region digitalis
#include "berberis/base/scoped_errno.h"
// endregion
#include "berberis/base/tracing.h"
// region digitalis
#include "berberis/guest_os_primitives/guest_map_shadow.h"
// endregion
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
// region digitalis
#include "berberis/guest_os_primitives/interruptible_syscall.h"
#include "berberis/guest_os_primitives/store_to_guest.h"
// endregion
#include "berberis/guest_os_primitives/syscall_numbers.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state_opaque.h"
// region digitalis
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime_library/runtime_library.h"
// endregion
#include "berberis/runtime_primitives/crash_reporter.h"
#include "berberis/runtime_primitives/interpret_helpers.h"
#include "berberis/runtime_primitives/recovery_code.h"

#include "guest_signal_action.h"
#include "guest_thread_manager_impl.h"  // AttachCurrentThread, DetachCurrentThread
#include "scoped_signal_blocker.h"

// Glibc didn't define this macro for i386 and x86_64 at the moment of adding
// its use below. This condition still stands though.
#ifndef SI_FROMKERNEL
#define SI_FROMKERNEL(siptr) ((siptr)->si_code > 0)
#endif

namespace berberis {

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
// See store_to_guest.h. Only the accesses to (%rdi) and 8(%rdi) can fault.
extern "C" __attribute__((__visibility__("hidden"))) const char berberis_StorePairToGuest_second[];
extern "C" __attribute__((__visibility__("hidden"))) const char berberis_StorePairToGuest_failed[];

__asm__(
    R"(
   .pushsection .text
   .globl berberis_StorePairToGuest
   .hidden berberis_StorePairToGuest
   .type berberis_StorePairToGuest, @function
   .balign 16
berberis_StorePairToGuest:
   movq %rsi, (%rdi)
   .globl berberis_StorePairToGuest_second
   .hidden berberis_StorePairToGuest_second
berberis_StorePairToGuest_second:
   movq %rdx, 8(%rdi)
   movl $1, %eax
   ret
   .globl berberis_StorePairToGuest_failed
   .hidden berberis_StorePairToGuest_failed
berberis_StorePairToGuest_failed:
   xorl %eax, %eax
   ret
   .size berberis_StorePairToGuest, .-berberis_StorePairToGuest

   .globl berberis_StoreWordToGuest
   .hidden berberis_StoreWordToGuest
   .type berberis_StoreWordToGuest, @function
   .balign 16
berberis_StoreWordToGuest:
   movq %rsi, (%rdi)
   movl $1, %eax
   ret
   .size berberis_StoreWordToGuest, .-berberis_StoreWordToGuest

   .globl berberis_LoadWordFromGuest
   .hidden berberis_LoadWordFromGuest
   .type berberis_LoadWordFromGuest, @function
   .balign 16
berberis_LoadWordFromGuest:
   movq (%rdi), %rax
   movq %rax, (%rsi)
   movl $1, %eax
   ret
   .size berberis_LoadWordFromGuest, .-berberis_LoadWordFromGuest
   .popsection
)");

// See interruptible_syscall.h. The signal handler looks at where it has interrupted this:
// - From _check up to the syscall instruction the guest's signal is not in what _check has read,
//   and the system call has not begun, or the kernel starts it again.
// - At _done it has ended, with a result or with EINTR.
// The system call keeps no register that is free here, so the object is in the red zone meanwhile.
// Like syscall(2), this passes on whatever is in the place of arguments that the caller left out.
extern "C" __attribute__((__visibility__("hidden"))) const char
    berberis_InterruptibleSyscall_check[];
extern "C" __attribute__((__visibility__("hidden"))) const char
    berberis_InterruptibleSyscall_done[];
extern "C" __attribute__((__visibility__("hidden"))) const char
    berberis_InterruptibleSyscall_restart[];
static_assert(kPendingSignalsPresent == 2);
static_assert(kErrnoRestartSyscall == 512);

__asm__(
    R"(
   .pushsection .text
   .globl berberis_InterruptibleSyscall
   .hidden berberis_InterruptibleSyscall
   .type berberis_InterruptibleSyscall, @function
   .balign 16
berberis_InterruptibleSyscall:
   .cfi_startproc
   movq %rdi, -8(%rsp)
   movq (%rdi), %r11
   movq %rsi, %rax
   movq %rdx, %rdi
   movq %rcx, %rsi
   movq %r8, %rdx
   movq %r9, %r10
   movq 8(%rsp), %r8
   movq 16(%rsp), %r9
   .globl berberis_InterruptibleSyscall_check
   .hidden berberis_InterruptibleSyscall_check
berberis_InterruptibleSyscall_check:
   cmpb $2, (%r11)
   je berberis_InterruptibleSyscall_restart
   syscall
   .globl berberis_InterruptibleSyscall_done
   .hidden berberis_InterruptibleSyscall_done
berberis_InterruptibleSyscall_done:
   cmpq $-4095, %rax
   jae 1f
   ret
   .globl berberis_InterruptibleSyscall_restart
   .hidden berberis_InterruptibleSyscall_restart
berberis_InterruptibleSyscall_restart:
   movq $-512, %rax
1:
   movq -8(%rsp), %rdi
   movq %rax, %rsi
   jmp berberis_InterruptibleSyscallFailed
   .cfi_endproc
   .size berberis_InterruptibleSyscall, .-berberis_InterruptibleSyscall
   .popsection
)");

long berberis_InterruptibleSyscallFailed(InterruptibleSyscall* self, long result) {
  static_assert(offsetof(InterruptibleSyscall, status_) == 0);
  if (result == -kErrnoRestartSyscall) {
    self->needs_restart_ = true;
    errno = EINTR;
  } else {
    errno = static_cast<int>(-result);
  }
  return -1;
}
#endif
// endregion

namespace {

bool IsPotentiallyFatalSignal(int signal) {
  switch (signal) {
    case SIGSEGV:
    case SIGBUS:
    case SIGILL:
    case SIGFPE:
      return true;
    default:
      return false;
  }
}
// Execution cannot proceed until the next pending signals check for _kernel_ sent
// synchronious signals: the faulty instruction will be executed again, leading
// to the infinite recursion. So crash immediately to simplify debugging.
//
// Note that a _user_ sent signal which is typically synchronious, such as SIGSEGV,
// can continue until pending signals check.
bool IsPendingSignalWithoutRecoveryCodeFatal(siginfo_t* info) {
  return IsPotentiallyFatalSignal(info->si_signo) && SI_FROMKERNEL(info);
}

// Technically guest threads may work with different signal action tables, so it's possible to
// optimize by using different mutexes. But it's rather an exotic corner case, so we keep it simple.
std::mutex* GetSignalActionsGuardMutex() {
  static auto* g_mutex = NewForever<std::mutex>();
  return g_mutex;
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
void HandleHostSignal(int sig, siginfo_t* info, void* context);
void HandleHostAbort(int sig, siginfo_t* info, void* context);
void IgnoreHostAbort(int sig, siginfo_t* info, void* context);

// In an app some signals, SIGSEGV for one, belong to ART's libsigchain, which passes them on to
// the app's action. Its sigaction() shows the app's action, only the kernel knows who gets the
// signal.
bool BelongsToLibsigchain(int signal) {
  uintptr_t kernel_action[4]{};  // The handler comes first, the mask has 8 bytes.
  return syscall(SYS_rt_sigaction, signal, nullptr, kernel_action, _NSIG / 8) == 0 &&
         kernel_action[0] != reinterpret_cast<uintptr_t>(&HandleHostSignal);
}

// The kernel resets a one-shot action on signal entry, together with choosing it. Only the handler
// changes, the flags and the mask stay. Call with the lock of the actions.
bool ResetHandler(GuestSignalAction& entry, int signal) {
  Guest_sigaction reset = *entry.TryGetGuestAction();
  reset.guest_sa_sigaction = Guest_SIG_DFL;
  int error;
  if (signal == SIGABRT) {
    return entry.ChangeAbort(&reset, HandleHostAbort, IgnoreHostAbort, nullptr, &error);
  }
  // libsigchain ignores SA_RESETHAND. So on a device such a handler stays, and here it has to stay
  // as well: libsigchain would call the null handler.
  if (BelongsToLibsigchain(signal)) {
    return true;
  }
  return entry.Change(signal, &reset, HandleHostSignal, nullptr, &error);
}

// For ARM64, return a nullable pointer so unclaimed signals get the kernel
// default action (terminate) instead of CHECK-failing.
// A one-shot action is reset here (see ResetHandler), and *one_shot has the copy to run.
const Guest_sigaction* TakeSignalHandler(GuestSignalActionsTable& signal_actions,
                                         int signal,
                                         Guest_sigaction* one_shot) {
  CHECK_GT(signal, 0);
  CHECK_LE(signal, Guest__KERNEL__NSIG);
  std::lock_guard<std::mutex> lock(*GetSignalActionsGuardMutex());
  GuestSignalAction& entry = signal_actions.at(signal - 1);
  const Guest_sigaction* sa = entry.TryGetGuestAction();
  if (sa && (sa->sa_flags & SA_RESETHAND) && sa->guest_sa_sigaction != Guest_SIG_IGN) {
    *one_shot = *sa;
    ResetHandler(entry, signal);
    return one_shot;
  }
  return sa;
}
#else
// endregion
const Guest_sigaction* FindSignalHandler(const GuestSignalActionsTable& signal_actions,
                                         int signal) {
  CHECK_GT(signal, 0);
  CHECK_LE(signal, Guest__KERNEL__NSIG);
  std::lock_guard<std::mutex> lock(*GetSignalActionsGuardMutex());
  return &signal_actions.at(signal - 1).GetClaimedGuestAction();
}
// region digitalis
#endif
// endregion

uintptr_t GetHostRegIP(const ucontext_t* ucontext) {
#if defined(__i386__)
  return ucontext->uc_mcontext.gregs[REG_EIP];
#elif defined(__x86_64__)
  return ucontext->uc_mcontext.gregs[REG_RIP];
#elif defined(__riscv)
  return ucontext->uc_mcontext.__gregs[REG_PC];
#elif defined(__aarch64__)
  return ucontext->uc_mcontext.pc;
#else
#error "Unknown host arch"
#endif
}

// region digitalis
// void SetHostRegIP(ucontext* ucontext, uintptr_t addr) {
void SetHostRegIP(ucontext_t* ucontext, uintptr_t addr) {
// endregion
#if defined(__i386__)
  ucontext->uc_mcontext.gregs[REG_EIP] = addr;
#elif defined(__x86_64__)
  ucontext->uc_mcontext.gregs[REG_RIP] = addr;
#elif defined(__riscv)
  ucontext->uc_mcontext.__gregs[REG_PC] = addr;
#elif defined(__aarch64__)
  ucontext->uc_mcontext.pc = addr;
#else
#error "Unknown host arch"
#endif
}

// region digitalis - nested-signal recursion depth tracking
// Thread-local count of how many HandleHostSignal frames are active on this
// thread right now. depth > 1 means a nested signal arrived while we were
// already handling one (e.g. breakpad's signal handler itself faulted).
// Used purely for diagnostics — does not change recovery behaviour.
static thread_local int g_handle_host_signal_depth = 0;

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
// If this is a fault of one of the accesses in store_to_guest.h, has that function return false.
bool RecoverStoreToGuest(int sig, const siginfo_t* info, ucontext_t* ucontext) {
  if ((sig != SIGSEGV && sig != SIGBUS) || !SI_FROMKERNEL(info)) {
    return false;
  }
  const uintptr_t pc = GetHostRegIP(ucontext);
  if (pc != reinterpret_cast<uintptr_t>(&berberis_StorePairToGuest) &&
      pc != reinterpret_cast<uintptr_t>(berberis_StorePairToGuest_second) &&
      pc != reinterpret_cast<uintptr_t>(&berberis_StoreWordToGuest) &&
      pc != reinterpret_cast<uintptr_t>(&berberis_LoadWordFromGuest)) {
    return false;
  }
  SetHostRegIP(ucontext, reinterpret_cast<uintptr_t>(berberis_StorePairToGuest_failed));
  return true;
}

// Call this once the signal sig is in the queue. If it has interrupted
// berberis_InterruptibleSyscall, makes sure that the thread gets to the dispatcher now, and with
// the right signal mask.
void InterruptSyscall(GuestThread* thread, int sig, ucontext_t* ucontext) {
  const uintptr_t pc = GetHostRegIP(ucontext);
  const auto done = reinterpret_cast<uintptr_t>(berberis_InterruptibleSyscall_done);
  if (pc < reinterpret_cast<uintptr_t>(berberis_InterruptibleSyscall_check) || pc > done) {
    return;
  }
  if (pc != done) {
    SetHostRegIP(ucontext, reinterpret_cast<uintptr_t>(berberis_InterruptibleSyscall_restart));
  }
  // The kernel has the mask of before the system call in ucontext, even if that had one of its own.
  // That one decides which signals get through now, and the handlers run with it. So keep it until
  // they have started. It is the current mask but for sig, which only this host handler blocks. The
  // same is true for sa_mask, but the guest's handler of sig is going to block that anyway.
  constexpr size_t kKernelSigsetSize = _NSIG / 8;  // There is no more in ucontext.
  HostSigset old_mask{}, syscall_mask{};
  memcpy(&old_mask, &ucontext->uc_sigmask, kKernelSigsetSize);
  RTSigprocmaskSyscallOrDie(SIG_BLOCK, nullptr, &syscall_mask);
  HostSigdelset(&syscall_mask, sig);
  if (memcmp(&old_mask, &syscall_mask, kKernelSigsetSize) != 0) {
    memcpy(&ucontext->uc_sigmask, &syscall_mask, kKernelSigsetSize);
    thread->SetInterruptedMask(old_mask);
  }
}
#endif
// endregion

// Can be interrupted by another HandleHostSignal!
void HandleHostSignal(int sig, siginfo_t* info, void* context) {
  ucontext_t* ucontext = std::bit_cast<ucontext_t*>(context);
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
  if (RedirectNativeCallToGuest(sig, info, context)) {
    return;
  }
#endif
  ++g_handle_host_signal_depth;
  int depth = g_handle_host_signal_depth;
  // Only a handler of the guest may change what the interrupted code finds in errno.
  const int interrupted_errno = errno;
  // endregion
  TRACE("Handle host signal %s (%d) at pc=%p si_addr=%p depth=%d",
        strsignal(sig),
        sig,
        std::bit_cast<void*>(GetHostRegIP(ucontext)),
        info->si_addr,
        depth);

  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
  if (RecoverStoreToGuest(sig, info, ucontext)) {
    --g_handle_host_signal_depth;
    return;
  }
#endif
  // endregion

  bool attached;
  GuestThread* thread = AttachCurrentThread(false, &attached);

  // If pending signals are enabled, just add this signal to currently pending.
  // If pending signals are disabled, run handlers for currently pending signals
  // and for this signal now. While running the handlers, enable nested signals
  // to be pending.
  bool prev_pending_signals_enabled = thread->TestAndEnablePendingSignals();
  // A deferred handler runs after the kernel has restored the mask. Only
  // immediate delivery and fatal signal reporting need the host context.
  const bool save_context = !prev_pending_signals_enabled || IsPotentiallyFatalSignal(sig);
  thread->EnqueueSignalFromHost(*info, save_context ? ucontext : nullptr);
  if (!prev_pending_signals_enabled) {
    CHECK_EQ(GetResidence(*thread->state()), kOutsideGeneratedCode);
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
    // The kernel starts a host handler with a default MXCSR, but an Arm one with the FPCR and FPSR
    // of the interrupted code.
    _mm_setcsr(ucontext->uc_mcontext.fpregs->mxcsr);
#endif
    errno = interrupted_errno;
    // endregion
    thread->ProcessAndDisablePendingSignals();
    // region digitalis
    const int handler_errno = errno;
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
    // sigreturn sets MXCSR and the signal mask. The handler may have changed FPCR or FPSR, see
    // GuestContext::Restore. So may the handler of another signal, until they are blocked.
    HostSigset mask;
    HostSigfillset(&mask);
    RTSigprocmaskSyscallOrDie(SIG_BLOCK, &mask, nullptr);
    ucontext->uc_mcontext.fpregs->mxcsr = _mm_getcsr();
#endif
    // endregion
    if (attached) {
      DetachCurrentThread();
    }
    // region digitalis
    errno = handler_errno;
    // endregion
  } else {
    // region digitalis
    errno = interrupted_errno;
    ScopedErrno scoped_errno;  // There are several returns below.
    // endregion
    // We can't make signals pendings as we need to detach the thread!
    CHECK(!attached);
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
    InterruptSyscall(thread, sig, ucontext);
#endif
    // endregion

    // Run recovery code to restore precise context and exit generated code.
    uintptr_t addr = GetHostRegIP(ucontext);
    // region digitalis
    // uintptr_t recovery_addr = FindRecoveryCode(addr, thread->state());
    // Another signal would lock the mutex of the code pool again.
    uintptr_t recovery_addr;
    {
      ScopedSignalBlocker signal_blocker;
      recovery_addr = FindRecoveryCode(addr, thread->state());
    }
    // endregion

    if (recovery_addr) {
      if (!IsConfigFlagSet(kAccurateSigsegv)) {
        // We often get asynchronious signals at instructions with recovery code.
        // This is okay when the recovery is accurate, but highly fragile with inaccurate recovery.
        if (!IsPendingSignalWithoutRecoveryCodeFatal(info)) {
          TRACE("Skipping imprecise context recovery for non-fatal signal");
          TRACE("Guest signal handler suspended, continue");
          // region digitalis
          --g_handle_host_signal_depth;
          // endregion
          return;
        }
        TRACE(
            "Imprecise context at recovery, only guest pc is in sync."
            " Other registers may be stale.");
      }
      SetHostRegIP(ucontext, recovery_addr);
      TRACE("guest signal handler suspended, run recovery for host pc %p at host pc %p",
            std::bit_cast<void*>(addr),
            std::bit_cast<void*>(recovery_addr));
      // region digitalis - NULL-page / low-address fault forensics.
      // For any SIGSEGV/SIGBUS where si_addr lies below 4 GB, dump the
      // guest CPU. On Android ARM64 real heap/stack/lib mappings are
      // always >= 0x10000000000, so anything < 0x100000000 is a
      // truncated or bogus pointer. Dump caller PC (x30), arg regs
      // (x0..x7), and callee-saved + iterator regs (x16..x29) — the
      // latter group commonly holds loop pointers (x21 was the buggy
      // value in FB libcoldstart Yoga layout). The
      // "Imprecise context" warning still applies for JIT execution —
      // for interpreter execution state is precise.
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
      if (thread &&
          (sig == SIGSEGV || sig == SIGBUS) &&
          reinterpret_cast<uintptr_t>(info->si_addr) < 0x100000000ULL) {
        auto& cpu = thread->state()->cpu;
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "LowAddr fault: sig=%d si_addr=%p si_code=%d guest_pc=0x%lx "
            "x30(lr)=0x%lx x0=0x%lx x1=0x%lx tls=0x%lx",
            sig, info->si_addr, info->si_code,
            (unsigned long)cpu.insn_addr,
            (unsigned long)cpu.x[30],
            (unsigned long)cpu.x[0],
            (unsigned long)cpu.x[1],
            (unsigned long)thread->state()->tls);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  x2=0x%lx x3=0x%lx x4=0x%lx x5=0x%lx x6=0x%lx x7=0x%lx "
            "sp=0x%lx x29(fp)=0x%lx",
            (unsigned long)cpu.x[2], (unsigned long)cpu.x[3],
            (unsigned long)cpu.x[4], (unsigned long)cpu.x[5],
            (unsigned long)cpu.x[6], (unsigned long)cpu.x[7],
            (unsigned long)cpu.sp, (unsigned long)cpu.x[29]);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  x16=0x%lx x17=0x%lx x18=0x%lx x19=0x%lx x20=0x%lx x21=0x%lx "
            "x22=0x%lx x23=0x%lx",
            (unsigned long)cpu.x[16], (unsigned long)cpu.x[17],
            (unsigned long)cpu.x[18], (unsigned long)cpu.x[19],
            (unsigned long)cpu.x[20], (unsigned long)cpu.x[21],
            (unsigned long)cpu.x[22], (unsigned long)cpu.x[23]);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  x24=0x%lx x25=0x%lx x26=0x%lx x27=0x%lx x28=0x%lx",
            (unsigned long)cpu.x[24], (unsigned long)cpu.x[25],
            (unsigned long)cpu.x[26], (unsigned long)cpu.x[27],
            (unsigned long)cpu.x[28]);
      }
#endif  // NATIVE_BRIDGE_GUEST_ARCH_ARM64

      // if this is a NESTED host signal (depth > 1) the
      // first frame is still mid-ProcessGuestSignal (guest handler in flight).
      // Recording the guest CPU here gives forensic data the existing
      // "delivering signal" trace doesn't capture for the inner fault.
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
      if (depth > 1 && thread) {
        auto& cpu = thread->state()->cpu;
        TRACE(
            "NESTED host signal: depth=%d sig=%d host_pc=0x%lx host_recovery=0x%lx "
            "fault_addr=%p si_code=%d guest_insn_addr=0x%lx guest_sp=0x%lx "
            "guest_x30=0x%lx guest_x29=0x%lx",
            depth,
            sig,
            (unsigned long)addr,
            (unsigned long)recovery_addr,
            info->si_addr,
            info->si_code,
            (unsigned long)cpu.insn_addr,
            (unsigned long)cpu.sp,
            (unsigned long)cpu.x[30],
            (unsigned long)cpu.x[29]);
      }
#endif  // NATIVE_BRIDGE_GUEST_ARCH_ARM64
      // endregion
    } else {
      // Failed to find recovery code.
      // Translated code should be arranged to continue till
      // the next pending signals check unless it's fatal.
      if (IsPendingSignalWithoutRecoveryCodeFatal(info)) {
        // region digitalis - log fatal no-recovery host signals to logcat.
        // Promoted from TRACE-only (visible only when berberis.tracing is set)
        // to __android_log_print so the diagnostic is captured unconditionally.
        // The FB Katana / breakpad-style second-SEGV path enters this branch
        // when the inner host fault has no Berberis recovery entry. Without
        // the guest CPU dump here, the second-fault's host PC + guest state
        // remain unknown — exactly the gap earlier forensics flagged.
        // Fires for both depth==1 (first fatal) and depth>1 (nested).
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
        if (thread) {
          auto& cpu = thread->state()->cpu;
          __android_log_print(ANDROID_LOG_ERROR, "berberis",
              "FATAL host signal NO-RECOVERY: depth=%d sig=%d host_pc=0x%lx "
              "fault_addr=%p si_code=%d guest_insn_addr=0x%lx",
              depth, sig, (unsigned long)addr,
              info->si_addr, info->si_code,
              (unsigned long)cpu.insn_addr);
          __android_log_print(ANDROID_LOG_ERROR, "berberis",
              "  x0=0x%lx x1=0x%lx x2=0x%lx x3=0x%lx x4=0x%lx x5=0x%lx "
              "x6=0x%lx x7=0x%lx",
              (unsigned long)cpu.x[0], (unsigned long)cpu.x[1],
              (unsigned long)cpu.x[2], (unsigned long)cpu.x[3],
              (unsigned long)cpu.x[4], (unsigned long)cpu.x[5],
              (unsigned long)cpu.x[6], (unsigned long)cpu.x[7]);
          __android_log_print(ANDROID_LOG_ERROR, "berberis",
              "  x16=0x%lx x17=0x%lx x18=0x%lx x19=0x%lx x20=0x%lx x21=0x%lx "
              "x22=0x%lx x23=0x%lx",
              (unsigned long)cpu.x[16], (unsigned long)cpu.x[17],
              (unsigned long)cpu.x[18], (unsigned long)cpu.x[19],
              (unsigned long)cpu.x[20], (unsigned long)cpu.x[21],
              (unsigned long)cpu.x[22], (unsigned long)cpu.x[23]);
          __android_log_print(ANDROID_LOG_ERROR, "berberis",
              "  x24=0x%lx x25=0x%lx x26=0x%lx x27=0x%lx x28=0x%lx "
              "x29(fp)=0x%lx x30(lr)=0x%lx sp=0x%lx",
              (unsigned long)cpu.x[24], (unsigned long)cpu.x[25],
              (unsigned long)cpu.x[26], (unsigned long)cpu.x[27],
              (unsigned long)cpu.x[28], (unsigned long)cpu.x[29],
              (unsigned long)cpu.x[30], (unsigned long)cpu.sp);
        } else {
          __android_log_print(ANDROID_LOG_ERROR, "berberis",
              "FATAL host signal NO-RECOVERY (no guest thread): depth=%d "
              "sig=%d host_pc=0x%lx fault_addr=%p si_code=%d",
              depth, sig, (unsigned long)addr,
              info->si_addr, info->si_code);
        }
#else
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "FATAL host signal NO-RECOVERY: depth=%d sig=%d host_pc=0x%lx "
            "fault_addr=%p si_code=%d",
            depth, sig, (unsigned long)addr,
            info->si_addr, info->si_code);
#endif  // NATIVE_BRIDGE_GUEST_ARCH_ARM64
        // endregion
        HandleFatalSignal(sig, info, context);
        // If the raised signal is blocked we may need to return from the handler to unblock it.
        TRACE("Detected return from HandleFatalSignal, continue");
        // region digitalis
        --g_handle_host_signal_depth;
        // endregion
        return;
      }
      TRACE("guest signal handler suspended, continue");
    }
  }
  // region digitalis
  --g_handle_host_signal_depth;
  // endregion
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
struct HostCodeRange {
  uintptr_t begin = 0;
  uintptr_t end = 0;

  [[nodiscard]] bool Contains(uintptr_t addr) const { return addr > begin && addr < end; }
};

// Written once at startup, so that signal handlers can read them.
HostCodeRange g_host_abort;
HostCodeRange g_host_linker;

void FindHostAbort() {
  // dladdr only says to which function an address belongs. So look for the last one in abort().
  const auto begin = reinterpret_cast<uintptr_t>(&abort);
  uintptr_t last = begin;
  for (uintptr_t step = 1024; step != 0; step /= 2) {
    Dl_info info;
    if (dladdr(reinterpret_cast<void*>(last + step), &info) != 0 &&
        info.dli_saddr == reinterpret_cast<void*>(&abort)) {
      last += step;
    }
  }
  if (last == begin) {
    __android_log_print(ANDROID_LOG_ERROR, "berberis", "Cannot find the end of the host's abort()");
  }
  g_host_abort = {begin, last + 1};

  // The dynamic linker of Android has an abort() of its own, which it does not export.
  const uintptr_t base = getauxval(AT_BASE);
  if (base == 0) {
    return;
  }
  const auto* ehdr = reinterpret_cast<const ElfW(Ehdr)*>(base);
  const auto* phdr = reinterpret_cast<const ElfW(Phdr)*>(base + ehdr->e_phoff);
  for (int i = 0; i < ehdr->e_phnum; i++) {
    if (phdr[i].p_type == PT_LOAD && (phdr[i].p_flags & PF_X)) {
      const uintptr_t segment = base + phdr[i].p_vaddr;
      g_host_linker = {segment, segment + phdr[i].p_memsz};
    }
  }
}

// Whether SIGABRT has interrupted the host's abort(). That function sends the signal to its own
// thread and does not block it, so the signal comes right behind that system call. Nothing in
// siginfo tells it from what guest code sends, and without memory for siginfo the kernel drops it.
bool IsHostAbort(const void* context) {
#if defined(__x86_64__)
  const greg_t* regs = static_cast<const ucontext_t*>(context)->uc_mcontext.gregs;
  const auto pc = static_cast<uintptr_t>(regs[REG_RIP]);
  if (g_host_abort.Contains(pc)) {
    return true;
  }
  if (g_host_linker.Contains(pc)) {
    // The arguments of tgkill or rt_tgsigqueueinfo.
    return regs[REG_RDI] == GetpidSyscall() && regs[REG_RSI] == GettidSyscall() &&
           regs[REG_RDX] == SIGABRT;
  }
  // The system call is in abort() itself, except in Android 11, which calls syscall() there. That
  // one has no stack frame. glibc only runs tests here. It has some functions in between.
#if defined(__BIONIC__)
  constexpr int kStackWords = 1;
#else
  constexpr int kStackWords = 64;
#endif
  const auto* stack = reinterpret_cast<const uintptr_t*>(regs[REG_RSP]);
  return std::any_of(
      stack, stack + kStackWords, [](uintptr_t word) { return g_host_abort.Contains(word); });
#else
#error "Unsupported host arch"
#endif
}

// A failed check of the translator or of other host code. It is reported by the host, and not by
// guest code that may need what is broken. The signal comes again as soon as this handler is done,
// so the host's own handler finds the context of abort(). This takes no lock.
void PassAbortToHost(siginfo_t* info) {
  static std::atomic<pid_t> g_last_tid = 0;
  const pid_t tid = GettidSyscall();
  // If the host's handler leads back to here, end the process without it.
  if (g_last_tid.exchange(tid) == tid) {
    HostStructSigaction default_action{};
    default_action.sa_handler = SIG_DFL;
    HostSigaction(SIGABRT, &default_action, nullptr);
  } else {
    HostSigaction(SIGABRT, &GuestSignalAction::GetHostAbortAction(), nullptr);
  }
  // With SA_NODEFER from the guest it would come right here. The end of this handler unblocks it.
  HostSigset mask{};
  HostSigaddset(&mask, SIGABRT);
  RTSigprocmaskSyscallOrDie(SIG_BLOCK, &mask, nullptr);
  syscall(SYS_rt_tgsigqueueinfo, GetpidSyscall(), tid, SIGABRT, info);
}

void HandleHostAbort(int sig, siginfo_t* info, void* context) {
  if (IsHostAbort(context)) {
    PassAbortToHost(info);
    return;
  }
  HandleHostSignal(sig, info, context);
}

void IgnoreHostAbort(int /*sig*/, siginfo_t* info, void* context) {
  if (IsHostAbort(context)) {
    PassAbortToHost(info);
  }
}
#endif
// endregion

bool IsReservedSignal(int signal) {
  switch (signal) {
    // Disallow guest action for SIGABRT to simplify debugging (b/32167022).
    case SIGABRT:
#if defined(__BIONIC__)
    // Disallow overwriting the host profiler handler from guest code. Otherwise
    // guest __libc_init_profiling_handlers() would install its own handler, which
    // is not yet supported for guest code (at least need a proxy for
    // heapprofd_client.so) and fundamentally cannot be supported for host code.
    // TODO(b/167966989): Instead intercept __libc_init_profiling_handlers.
    case BIONIC_SIGNAL_PROFILER:
#endif
      return true;
  }
  return false;
}

void ConvertHostSiginfoToGuest(siginfo_t* signal_info, const ThreadState* state) {
  switch (signal_info->si_signo) {
    case SIGILL:
    // region digitalis - BRK raises a synchronous SIGTRAP; like SIGILL/SIGFPE
    // its faulting address is the current guest instruction (the BRK), which a
    // guest breakpoint/sanitizer handler reads to recover the BRK immediate.
    case SIGTRAP:
    // endregion
    case SIGFPE:
      signal_info->si_addr = ToHostAddr<void>(GetInsnAddr(GetCPUState(*state)));
      break;
    case SIGSYS:
      signal_info->si_syscall = ToGuestSyscallNumber(signal_info->si_syscall);
      break;
  }
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
// SS_AUTODISARM, which glibc does not define.
constexpr int kSsAutodisarm = static_cast<int>(1u << 31);
#else
constexpr int kSsAutodisarm = 0;  // Not supported.
#endif
// endregion

GuestSignalActionsTable* g_default_signal_actions;

const GuestAddr kFatalGuestHandlerStub = ToGuestAddr(&kFatalGuestHandlerStub);

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
// Returns the guest's action for a fault of its own, or SIG_DFL if there is none that can run. Then
// *is_forced is whether the guest ignores or blocks the signal. The kernel does not let it, see
// force_sig_info_to_task.
Guest_sigaction TakeFaultHandler(GuestThread* thread, int signo, bool* is_forced) {
  ScopedSignalBlocker blocked;
  std::lock_guard<std::mutex> lock(*GetSignalActionsGuardMutex());
  auto& entry = thread->GetSignalActionsTable()->at(signo - 1);
  const auto* sa = entry.TryGetGuestAction();
  *is_forced = sigismember(blocked.old_mask(), signo);
  if (!sa || sa->guest_sa_sigaction == kFatalGuestHandlerStub || *is_forced) {
    if (!*is_forced && !sa) {
      struct sigaction host_action {};
      *is_forced =
          sigaction(signo, nullptr, &host_action) == 0 && host_action.sa_handler == SIG_IGN;
    }
    return {};
  }
  const Guest_sigaction action = *sa;
  if ((action.sa_flags & SA_RESETHAND) && !ResetHandler(entry, signo)) {
    return {};
  }
  return action;
}

// Ends the process by a fault that the guest ignores or blocks. Pending signals must be enabled.
void ForceFatalFault(const Guest_siginfo_t& info) {
  const int signo = info.si_signo;
  struct sigaction host_action {};
  if (sigaction(signo, nullptr, &host_action) == 0 && host_action.sa_handler == SIG_IGN) {
    host_action = {};
    host_action.sa_handler = SIG_DFL;
    sigaction(signo, &host_action, nullptr);
  }
  // Unless the guest has set SIG_IGN or SIG_DFL, HandleHostSignal takes it for a fault without
  // recovery code and reports the crash.
  HostSigset mask{};
  HostSigaddset(&mask, signo);
  RTSigprocmaskSyscallOrDie(SIG_UNBLOCK, &mask, nullptr);
  syscall(SYS_rt_tgsigqueueinfo, GetpidSyscall(), GettidSyscall(), signo, &info);
}

// The kernel drops the pending signals of a kind that a process begins to ignore. Not a fault: that
// cannot be ignored.
bool IsIgnoredSinceQueued(siginfo_t* info) {
  struct sigaction host_action {};
  return !IsPendingSignalWithoutRecoveryCodeFatal(info) &&
         sigaction(info->si_signo, nullptr, &host_action) == 0 &&
         host_action.sa_handler == SIG_IGN;
}

// Whether the guest blocks the signal, which has come from the queue. That happens if it has
// arrived just before the guest blocked it, or if a handler that starts first blocks it. Then this
// gives it back to the kernel, where it waits for everything that can let it through or take it:
// rt_sigprocmask, the mask of ppoll, rt_sigtimedwait and so on.
bool ReturnSignalIfBlocked(siginfo_t* info) {
  HostSigset mask{};
  RTSigprocmaskSyscallOrDie(SIG_BLOCK, nullptr, &mask);
  if (sigismember(&mask, info->si_signo) != 1) {
    return false;
  }
  ScopedErrno scoped_errno;
  // It fails only for a real-time signal if there are too many. Better run its handler than lose
  // it.
  return syscall(
             SYS_rt_tgsigqueueinfo, GetpidSyscall(), GettidSyscall(), info->si_signo, info) == 0;
}

// Only deliver a decoded instruction trap to a guest handler. Keep default
// dispositions and the crash reporter on the existing host signal path.
// SIGSEGV is for a damaged signal frame, see arm64_notify_segfault in the kernel.
void DeliverInstructionTrap(GuestThread* thread, int signo, bool from_dispatcher) {
  const GuestAddr pc = GetInsnAddr(GetCPUState(*thread->state()));
  Guest_siginfo_t info{};
  info.si_signo = signo;
  if (signo == SIGSEGV) {
    info.si_code = SEGV_ACCERR;
    info.si_addr = ToHostAddr<void>(GetStackRegister(GetCPUState(*thread->state())));
  } else {
    info.si_code = signo == SIGTRAP ? int{TRAP_BRKPT} : int{ILL_ILLOPC};
    info.si_addr = ToHostAddr<void>(pc);
  }
  bool is_forced;
  const Guest_sigaction action = TakeFaultHandler(thread, signo, &is_forced);
  if (action.guest_sa_sigaction == Guest_SIG_DFL) {
    if (signo == SIGTRAP) {
      BreakpointInsn(pc);
    } else if (signo == SIGSEGV) {
      ForceFatalFault(info);
    } else {
      UndefinedInsn(pc);
    }
  } else if (from_dispatcher) {
    EnterGuestSignalHandler(thread, &action, &info);
  } else {
    ProcessGuestSignal(thread, &action, &info);
  }
}
#endif

}  // namespace

void InitGuestSignalHandling() {
  // region digitalis
  // NewForever has less than a page for it, and only checks that at run time.
  static_assert(sizeof(GuestSignalActionsTable) < 4096);
  // endregion
  g_default_signal_actions = NewForever<GuestSignalActionsTable>();

  // Let crash reporter memorize the original sigactions before we redefine them.
  InitCrashReporter();
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  FindHostAbort();
#endif
  // endregion

  // For some signals we want to call HandleFatalSignal if there is no custom guest signal handler
  // installed. But we also want HandleHostSignal to run first to try and restore consistent guest
  // CPU state. This is because the host handler may read the guest state, e.g. guest stack
  // unwinding in debuggerd. HandleHostSignal is designed to work with guest handlers, so we set up
  // a guest handler stub, which we treat specially inside ProcessPendingSignalsImpl. Note that we
  // intentionally do not wrap HandleFatalSignal into a callable guest handler because calling a
  // guest handler clobbers the guest state. Hint: use berberis.flags=accurate-sigsegv to
  // synchronize all the registers and not just PC. This should be the default on emulators.
  Guest_sigaction guest_action{
      .guest_sa_sigaction = kFatalGuestHandlerStub,
      .sa_flags = SA_SIGINFO,
  };

  for (int signal : {SIGSEGV, SIGILL, SIGBUS, SIGFPE}) {
    int error;
    bool success = g_default_signal_actions->at(signal - 1)
                       .Change(signal,
                               &guest_action,
                               HandleHostSignal,
                               // Old actions are already memorized in InitCrashReporter().
                               nullptr,
                               &error);
    if (!success) {
      TRACE("Setting up fatal signal handler for signal=%d failed with error=%d", signal, error);
    }
  }
}

void GuestThread::SetDefaultSignalActionsTable() {
  CHECK(g_default_signal_actions);
  // We need to initialize shared_ptr, but we don't want to attempt to delete the default
  // signal actions when guest thread terminates. Hence we specify a void deleter.
  signal_actions_ = std::shared_ptr<GuestSignalActionsTable>(g_default_signal_actions, [](auto) {});
}

void GuestThread::CloneSignalActionsTableFrom(GuestSignalActionsTable* from_table) {
  // region digitalis
  // A signal that is handled right here would lock the mutex again.
  ScopedSignalBlocker signal_blocker;
  // endregion
  // Need lock to make sure from_table isn't changed concurrently.
  std::lock_guard<std::mutex> lock(*GetSignalActionsGuardMutex());
  signal_actions_ = std::make_shared<GuestSignalActionsTable>(*from_table);
}

// Can be interrupted by another EnqueueSignalFromHost!
void GuestThread::EnqueueSignalFromHost(const siginfo_t& host_info, const ucontext_t* ucontext) {
  siginfo_t* allocated_info = pending_signals_.AllocSignal();

  // Convert host siginfo to guest.
  *allocated_info = host_info;

  // This is never interrupted by code that clears queue or status,
  // so the order in which to set them is not important.
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // The interrupted mask precedes both sa_mask and the signal's automatic
  // blocking. The live mask already includes them during immediate delivery.
  pending_signals_.EnqueueSignal(allocated_info, ucontext);
#else
  pending_signals_.EnqueueSignal(allocated_info,
                                 IsPotentiallyFatalSignal(host_info.si_signo) ? ucontext : nullptr);
#endif

  // Check that pending signals are not disabled and mark them as present.
  uint8_t old_status = GetPendingSignalsStatusAtomic(*state_).exchange(kPendingSignalsPresent,
                                                                       std::memory_order_relaxed);
  CHECK_NE(kPendingSignalsDisabled, old_status);
}

bool GuestThread::SigAltStack(const stack_t* ss, stack_t* old_ss, int* error) {
  // The following code is not reentrant!
  ScopedSignalBlocker signal_blocker;

  // Copy out the old stack only after accepting the new one. In
  // particular, ss and old_ss may point to the same stack_t.
  stack_t previous{};
  if (old_ss) {
    if (sig_alt_stack_) {
      previous.ss_sp = sig_alt_stack_;
      previous.ss_size = sig_alt_stack_size_;
      previous.ss_flags = IsOnSigAltStack() ? SS_ONSTACK : 0;
    } else {
      previous.ss_flags = SS_DISABLE;
    }
    previous.ss_flags |= sig_alt_stack_flags_ & kSsAutodisarm;
  }
  if (ss) {
    if (sig_alt_stack_ && IsOnSigAltStack()) {
      *error = EPERM;
      return false;
    }
    const int mode = ss->ss_flags & ~kSsAutodisarm;
    if (mode == SS_DISABLE) {
      sig_alt_stack_ = nullptr;
      sig_alt_stack_size_ = 0;
    } else if (mode != 0 && mode != SS_ONSTACK) {
      *error = EINVAL;
      return false;
    } else if (ss->ss_size < GetGuest_MINSIGSTKSZ()) {
      *error = ENOMEM;
      return false;
    } else {
      sig_alt_stack_ = ss->ss_sp;
      sig_alt_stack_size_ = ss->ss_size;
    }
    sig_alt_stack_flags_ = ss->ss_flags;
  }
  if (old_ss) *old_ss = previous;
  return true;
}

// region digitalis
stack_t GuestThread::GetSigAltStack() const {
  stack_t stack{};
  stack.ss_sp = sig_alt_stack_;
  stack.ss_size = sig_alt_stack_size_;
  stack.ss_flags = sig_alt_stack_flags_;
  return stack;
}

void GuestThread::DisarmSigAltStack() {
  if (sig_alt_stack_flags_ & kSsAutodisarm) {
    sig_alt_stack_ = nullptr;
    sig_alt_stack_size_ = 0;
    sig_alt_stack_flags_ = SS_DISABLE;
  }
}

void GuestThread::RestoreSigAltStack(const stack_t& stack) {
  if (stack.ss_sp != sig_alt_stack_ || stack.ss_size != sig_alt_stack_size_ ||
      stack.ss_flags != sig_alt_stack_flags_) {
    int error;  // The kernel ignores it as well.
    SigAltStack(&stack, nullptr, &error);
  }
}
// endregion

void GuestThread::SwitchToSigAltStack() {
  if (sig_alt_stack_ && !IsOnSigAltStack()) {
    // TODO(b/289563835): Try removing `- 16` while ensuring app compatibility.
    // Reliable context on why we use `- 16` here seems to be lost.
    SetStackRegister(GetCPUState(*state_), ToGuestAddr(sig_alt_stack_) + sig_alt_stack_size_ - 16);
  }
}

bool GuestThread::IsOnSigAltStack() const {
  CHECK_NE(sig_alt_stack_, nullptr);
  // region digitalis
  if (sig_alt_stack_flags_ & kSsAutodisarm) {
    // See on_sig_stack in the kernel: the handler that runs there has disarmed it.
    return false;
  }
  // endregion
  const char* ss_start = static_cast<const char*>(sig_alt_stack_);
  const char* ss_curr = ToHostAddr<const char>(GetStackRegister(GetCPUState(*state_)));
  return ss_curr >= ss_start && ss_curr < ss_start + sig_alt_stack_size_;
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
void GuestThread::NoteSignalHandlerEntered() {
  handler_start_pc_ = GetInsnAddr(GetCPUState(*state_));
  handler_start_sp_ = GetStackRegister(GetCPUState(*state_));
}

bool GuestThread::IsAtSignalHandlerStart() const {
  return GetInsnAddr(GetCPUState(*state_)) == handler_start_pc_ &&
         GetStackRegister(GetCPUState(*state_)) == handler_start_sp_;
}

bool GuestThread::HasRoomForSignalHandler() const {
  return !sig_alt_stack_ || !IsOnSigAltStack() ||
         GetStackRegister(GetCPUState(*state_)) - ToGuestAddr(sig_alt_stack_) >=
             GetGuest_MINSIGSTKSZ();
}
#endif
// endregion

void GuestThread::ProcessPendingSignals() {
  for (;;) {
    // Process pending signals while present.
    uint8_t status = GetPendingSignalsStatusAtomic(*state_).load(std::memory_order_acquire);
    CHECK_NE(kPendingSignalsDisabled, status);
    if (status == kPendingSignalsEnabled) {
      return;
    }
    // region digitalis
    // ProcessPendingSignalsImpl();
    ProcessPendingSignalsImpl(/* from_dispatcher= */ true);
    // endregion
  }
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
void GuestThread::ReturnFromSignalHandler() {
  LeaveGuestSignalHandler(state_);
  // Signals that were pending together with the one of this handler are still in the queue.
  GetPendingSignalsStatusAtomic(*state_).store(kPendingSignalsPresent, std::memory_order_relaxed);
}

void GuestThread::RequestSigreturn() {
  is_sigreturn_requested_ = true;
  GetPendingSignalsStatusAtomic(*state_).store(kPendingSignalsPresent, std::memory_order_relaxed);
}

void GuestThread::RequestSyscallRestart() {
  is_syscall_restart_requested_ = true;
  syscall_restart_pc_ = GetInsnAddr(GetCPUState(*state_));
  GetPendingSignalsStatusAtomic(*state_).store(kPendingSignalsPresent, std::memory_order_relaxed);
}

void GuestThread::SetInterruptedMask(const HostSigset& mask) {
  if (has_interrupted_mask_) {
    return;  // Another signal right behind the system call: mask is that of the system call.
  }
  interrupted_mask_ = mask;
  has_interrupted_mask_ = true;
}

bool GuestThread::TakeInterruptedMask(HostSigset* mask) {
  if (!has_interrupted_mask_) {
    return false;
  }
  has_interrupted_mask_ = false;
  *mask = interrupted_mask_;
  return true;
}
#endif
// endregion

bool GuestThread::ProcessAndDisablePendingSignals() {
  for (;;) {
    // If pending signals are not present, cas should disable them.
    // Otherwise, process pending signals and try again.
    uint8_t old_status = kPendingSignalsEnabled;
    if (GetPendingSignalsStatusAtomic(*state_).compare_exchange_weak(
            old_status, kPendingSignalsDisabled, std::memory_order_acq_rel)) {
      return true;
    }
    if (old_status == kPendingSignalsDisabled) {
      return false;
    }
    // region digitalis
    // ProcessPendingSignalsImpl();
    ProcessPendingSignalsImpl(/* from_dispatcher= */ false);
    // endregion
  }
}

bool GuestThread::TestAndEnablePendingSignals() {
  // If pending signals are disabled, cas should mark them enabled.
  // Otherwise, pending signals are already enabled.
  uint8_t old_status = kPendingSignalsDisabled;
  return !GetPendingSignalsStatusAtomic(*state_).compare_exchange_strong(
      old_status, kPendingSignalsEnabled, std::memory_order_acq_rel);
}

// Return if another iteration is needed.
// ATTENTION: Can be interrupted by SetSignal!
// region digitalis
// void GuestThread::ProcessPendingSignalsImpl() {
void GuestThread::ProcessPendingSignalsImpl([[maybe_unused]] bool from_dispatcher) {
  // endregion
  // Clear pending signals status and queue.
  // ATTENTION: It is important to change status before the queue!
  // Otherwise if interrupted by SetSignal, we might end up with
  // no pending signals status but with non-empty queue!
  GetPendingSignalsStatusAtomic(*state_).store(kPendingSignalsEnabled, std::memory_order_relaxed);

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // Before the signals in the queue: the frame may unblock them.
  if (is_sigreturn_requested_) {
    is_sigreturn_requested_ = false;
    RunGuestSigreturn(this);
  }
  if (is_syscall_restart_requested_) {
    is_syscall_restart_requested_ = false;
    SetInsnAddr(GetCPUState(*state_), syscall_restart_pc_);
  }
  // Consume before entering the handler, which may itself trap or longjmp.
  if (int signo = state_->instruction_signal) {
    state_->instruction_signal = 0;
    DeliverInstructionTrap(this, signo, from_dispatcher);
  }
  // Like the kernel on its way back to the program, the dispatcher starts the handlers of all
  // signals that are not blocked, each on top of the one before. So the last one runs first. None
  // may stay in the queue: a handler can wait for it, or never return.
#endif

  siginfo_t* signal_info;
  while ((signal_info = pending_signals_.DequeueSignalUnsafe())) {
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    if (!SignalQueue::IsFault(*signal_info)) {
      if (from_dispatcher && IsAtSignalHandlerStart() && !HasRoomForSignalHandler()) {
        // The kernel would write below the stack. But signals are less likely to meet there, as
        // here they gather until the dispatcher runs. This one can wait until the last handler
        // returns.
        HostSigset mask{};
        HostSigaddset(&mask, signal_info->si_signo);
        RTSigprocmaskSyscallOrDie(SIG_BLOCK, &mask, nullptr);
      }
      // With a ucontext, it is the one that HandleHostSignal has to deliver at once. Only that host
      // handler blocks it.
      const bool is_immediate =
          !from_dispatcher && pending_signals_.GetUcontext(signal_info)->has_value();
      if (!is_immediate && ReturnSignalIfBlocked(signal_info)) {
        pending_signals_.FreeSignal(signal_info);
        continue;
      }
    }
    Guest_sigaction one_shot;
    const Guest_sigaction* sa =
        TakeSignalHandler(*signal_actions_, signal_info->si_signo, &one_shot);
    // Android 16 converted the host siginfo as the signal was enqueued, so both
    // paths below saw guest values. Upstream converts at dequeue instead, in the
    // branch this one replaces, so convert here -- once, ahead of both paths,
    // because the SIGSYS arm rewrites si_syscall and is not idempotent.
    // A real kill/tgkill carries sender credentials in the same union as
    // si_addr. Do not overwrite them with the PC of the interrupted guest.
    const bool sent = (signal_info->si_signo == SIGILL || signal_info->si_signo == SIGTRAP) &&
                      !SI_FROMKERNEL(signal_info);
    if (!sent || !sa || sa->guest_sa_sigaction == kFatalGuestHandlerStub) {
      ConvertHostSiginfoToGuest(signal_info, state_);
    }
    if (sa && sa->guest_sa_sigaction == Guest_SIG_IGN) {
      // Only for SIGABRT. The guest ignores it since it got into the queue.
      pending_signals_.FreeSignal(signal_info);
    } else if (!sa && IsIgnoredSinceQueued(signal_info)) {
      pending_signals_.FreeSignal(signal_info);
    } else if (sa && sa->guest_sa_sigaction == kFatalGuestHandlerStub) {
      // InitGuestSignalHandling claims SIGSEGV/SIGILL/SIGBUS/SIGFPE with this
      // stub so that HandleHostSignal runs first and restores a consistent
      // guest CPU state before the crash is reported. The stub is the address
      // of a host variable, not guest code, so it must never reach
      // ProcessGuestSignal: the guest would branch into libberberis_arm64's
      // data segment, trap in berberis_HandleNoExec, raise SIGSEGV again and
      // re-enter this loop forever -- a 100% CPU spin with no crash and no
      // progress. Beach Buggy Racing hits it the moment its GLES code calls
      // through an unresolved function pointer and never renders a frame.
      // These four signals used to reach the guest-state dump in the
      // null-action arm below; now that they are dispatched here, the dump
      // belongs here too, or a fatal guest fault loses the only record of the
      // guest registers that produced it.
      {
        auto& cpu = GetCPUState(*state_);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "Guest signal %d (fault_addr=%p, pc=%p) has no guest handler",
            signal_info->si_signo, signal_info->si_addr,
            ToHostAddr<void>(GetInsnAddr(cpu)));
        for (int i = 0; i < 31; i += 4) {
          __android_log_print(ANDROID_LOG_ERROR, "berberis",
              "  x%-2d=%016llx x%-2d=%016llx x%-2d=%016llx x%-2d=%016llx",
              i, (unsigned long long)cpu.x[i],
              i + 1, (unsigned long long)(i + 1 < 31 ? cpu.x[i + 1] : 0),
              i + 2, (unsigned long long)(i + 2 < 31 ? cpu.x[i + 2] : 0),
              i + 3, (unsigned long long)(i + 3 < 31 ? cpu.x[i + 3] : 0));
        }
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  SP=%016llx", (unsigned long long)cpu.sp);
      }
      auto* host_ucontext = pending_signals_.GetUcontext(signal_info);
      CHECK(host_ucontext->has_value());
      HandleFatalSignal(signal_info->si_signo, signal_info, &host_ucontext->value());
      pending_signals_.FreeSignal(signal_info);
    } else if (sa && from_dispatcher) {
      EnterGuestSignalHandler(this, sa, signal_info);
      pending_signals_.FreeSignal(signal_info);
    } else if (sa) {
      // The dispatcher within this handler looks at the rest of the queue first.
      GetPendingSignalsStatusAtomic(*state_).store(kPendingSignalsPresent,
                                                   std::memory_order_relaxed);
      const auto& interrupted = *pending_signals_.GetUcontext(signal_info);
      ProcessGuestSignal(this, sa, signal_info, interrupted ? &interrupted->uc_sigmask : nullptr);
      pending_signals_.FreeSignal(signal_info);
    } else {
      int signo = signal_info->si_signo;
      void* fault_addr = signal_info->si_addr;
      pending_signals_.FreeSignal(signal_info);

      {
        auto& cpu = GetCPUState(*state_);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "Guest signal %d (fault_addr=%p, pc=%p) has no handler — "
            "applying default action (terminate)",
            signo, fault_addr, ToHostAddr<void>(GetInsnAddr(cpu)));
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  x0=%p x1=%p x2=%p x3=%p",
            (void*)cpu.x[0], (void*)cpu.x[1], (void*)cpu.x[2], (void*)cpu.x[3]);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  x8=%p x9=%p x10=%p x17=%p x28=%p x29=%p x30=%p",
            (void*)cpu.x[8], (void*)cpu.x[9], (void*)cpu.x[10],
            (void*)cpu.x[17], (void*)cpu.x[28], (void*)cpu.x[29], (void*)cpu.x[30]);
        uint64_t sp_val = cpu.sp;
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  SP=%p", (void*)sp_val);
      }

      if (signo == SIGABRT) {
        // The host reports it. Some handler of the host that calls ours may still be there.
        HostSigaction(SIGABRT, &GuestSignalAction::GetHostAbortAction(), nullptr);
      } else {
        ::signal(signo, SIG_DFL);
      }
      raise(signo);
    }
#else
    // endregion
    const Guest_sigaction* sa = FindSignalHandler(*signal_actions_.get(), signal_info->si_signo);
    if (sa->guest_sa_sigaction == kFatalGuestHandlerStub) {
      auto* host_ucontext = pending_signals_.GetUcontext(signal_info);
      CHECK(host_ucontext->has_value());
      HandleFatalSignal(signal_info->si_signo, signal_info, &host_ucontext->value());
    } else {
      ConvertHostSiginfoToGuest(signal_info, state_);
      ProcessGuestSignal(this, sa, signal_info);
    }
    pending_signals_.FreeSignal(signal_info);
    // region digitalis
#endif
    // endregion
  }
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // No handler is going to return to it.
  if (HostSigset mask; TakeInterruptedMask(&mask)) {
    RTSigprocmaskSyscallOrDie(SIG_SETMASK, &mask, nullptr);
  }
#endif
  // endregion
}

bool SetGuestSignalHandler(int signal,
                           const Guest_sigaction* act,
                           Guest_sigaction* old_act,
                           int* error) {
#if defined(__riscv)
  TRACE("ATTENTION: SetGuestSignalHandler is unimplemented - skipping it without raising an error");
  return true;
#endif
  if (signal < 1 || signal > Guest__KERNEL__NSIG) {
    *error = EINVAL;
    return false;
  }

  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  if (signal == SIGABRT) {
    // Whatever the guest sets, a failed check of the translator or of other host code is reported.
    ScopedSignalBlocker signal_blocker;
    std::lock_guard<std::mutex> lock(*GetSignalActionsGuardMutex());
    GuestSignalAction& action = GetCurrentGuestThread()->GetSignalActionsTable()->at(signal - 1);
    return action.ChangeAbort(act, HandleHostAbort, IgnoreHostAbort, old_act, error);
  }
#endif
  // endregion

  if (act && IsReservedSignal(signal)) {
    TRACE("sigaction for reserved signal %d not set", signal);
    act = nullptr;
  }

  // region digitalis
  // A signal that is handled right here would lock the mutex again.
  ScopedSignalBlocker signal_blocker;
  // endregion
  std::lock_guard<std::mutex> lock(*GetSignalActionsGuardMutex());
  GuestSignalAction& action = GetCurrentGuestThread()->GetSignalActionsTable()->at(signal - 1);
  return action.Change(signal, act, HandleHostSignal, old_act, error);
}

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
bool DeliverNoExecFault(GuestThread* thread, const Guest_siginfo_t& info) {
  bool is_forced;
  const Guest_sigaction action = TakeFaultHandler(thread, info.si_signo, &is_forced);
  if (is_forced) {
    ForceFatalFault(info);
    return true;
  }
  if (action.guest_sa_sigaction == Guest_SIG_DFL) {
    return false;
  }
  // If it cannot run, the thread has got the signal once more, with the default action.
  EnterGuestSignalHandler(thread, &action, &info);
  return true;
}
#endif

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
bool GuestFaultsAreRecoverable() {
  // Without it, callers use the kernel. GetCurrentGuestThread could take more system calls than
  // that.
  GuestThread* thread = GetCachedGuestThread();
  if (thread == nullptr) {
    return false;
  }
  const GuestSignalActionsTable* actions = thread->GetSignalActionsTable();
  return actions != nullptr && actions->at(SIGSEGV - 1).IsClaimedUnlocked() &&
         actions->at(SIGBUS - 1).IsClaimedUnlocked();
}
#endif

void LockSignalActionsForFork() {
  GetSignalActionsGuardMutex()->lock();
}

void UnlockSignalActionsAfterFork() {
  GetSignalActionsGuardMutex()->unlock();
}

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
void ClearGuestSignalHandlers(GuestThread* thread) {
  // A signal that is handled right here would lock the mutex again.
  ScopedSignalBlocker signal_blocker;
  std::lock_guard<std::mutex> lock(*GetSignalActionsGuardMutex());
  for (int signal = 1; signal <= Guest__KERNEL__NSIG; signal++) {
    GuestSignalAction& entry = thread->GetSignalActionsTable()->at(signal - 1);
    const Guest_sigaction* sa = entry.TryGetGuestAction();
    const Guest_sigaction default_action{};
    int error;
    if (signal == SIGABRT) {
      if (sa != nullptr && sa->guest_sa_sigaction != Guest_SIG_IGN) {
        entry.ChangeAbort(&default_action, HandleHostAbort, IgnoreHostAbort, nullptr, &error);
      }
      continue;
    }
    // The stub stands for the default action already. libsigchain has its own idea of the actions,
    // which a child that shares the memory must not change: there the handler stays.
    if (sa == nullptr || sa->guest_sa_sigaction == kFatalGuestHandlerStub ||
        BelongsToLibsigchain(signal)) {
      continue;
    }
    if (!entry.Change(signal, &default_action, HandleHostSignal, nullptr, &error)) {
      TRACE("Clearing the handler of signal %d failed with error=%d", signal, error);
    }
  }
}

namespace {

// Fault handler for FaultyLoad/FaultyStore recovery.
// After redirecting to recovery code, queues the signal for guest delivery.
// If the guest has a handler, it runs. If not, ProcessPendingSignalsImpl
// applies the kernel default action (terminate for SIGSEGV/SIGBUS).
void HandleFaultForRecovery(int sig, siginfo_t* info, void* context) {
  ucontext_t* ucontext = std::bit_cast<ucontext_t*>(context);
  uintptr_t fault_pc = GetHostRegIP(ucontext);

  GuestThread* thread = GetCurrentGuestThread();
  if (thread) {
    uintptr_t recovery = FindRecoveryCode(fault_pc, thread->state());
    if (recovery) {
      SetHostRegIP(ucontext, recovery);

      // Queue the signal for guest delivery. On real hardware, a SIGSEGV
      // during guest execution would be delivered to the guest's signal handler.
      // If no handler is registered, the default action (terminate) applies.
      // This ensures matching behavior under translation.
      // Log for any fault in the first page (NULL + small offset). FB's
      // libcoldstart.so faults at NULL+8 (ldp w22, w23, [x0, #8]); capturing
      // x30 here points at the caller that passed x0=NULL.
      if (reinterpret_cast<uintptr_t>(info->si_addr) < 0x1000) {
        auto& cpu = thread->state()->cpu;
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "Guest NULL-page deref: sig=%d si_addr=%p guest_pc=0x%llx x30(lr)=0x%llx",
            sig,
            info->si_addr,
            (unsigned long long)cpu.insn_addr,
            (unsigned long long)cpu.x[30]);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  x0=0x%llx x1=0x%llx x2=0x%llx x3=0x%llx",
            (unsigned long long)cpu.x[0], (unsigned long long)cpu.x[1],
            (unsigned long long)cpu.x[2], (unsigned long long)cpu.x[3]);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  x4=0x%llx x5=0x%llx x6=0x%llx x7=0x%llx",
            (unsigned long long)cpu.x[4], (unsigned long long)cpu.x[5],
            (unsigned long long)cpu.x[6], (unsigned long long)cpu.x[7]);
        __android_log_print(ANDROID_LOG_ERROR, "berberis",
            "  sp=0x%llx x29(fp)=0x%llx",
            (unsigned long long)cpu.sp, (unsigned long long)cpu.x[29]);
      }
      thread->TestAndEnablePendingSignals();
      thread->EnqueueSignalFromHost(*info, ucontext);
      return;
    }
  }

  // No recovery found. Re-raise with default handler to terminate.
  ::signal(sig, SIG_DFL);
  raise(sig);
}

}  // namespace

void ClaimHostFaultSignals() {
  // Register a minimal fault handler for SIGSEGV/SIGBUS so that
  // FaultyLoad/FaultyStore recovery works before guest code sets up handlers.
  for (int sig : {SIGSEGV, SIGBUS}) {
    struct sigaction sa = {};
    sa.sa_sigaction = HandleFaultForRecovery;
    sa.sa_flags = SA_SIGINFO | SA_RESTART | SA_NODEFER;
    sigfillset(&sa.sa_mask);
    sigaction(sig, &sa, nullptr);
  }

  // Neutralize a handler-less SIGALRM deadman watchdog.
  //
  // Anti-tamper SDKs (e.g. com.kuaishou.weapon / libweapon982.so) arm an
  // ITIMER_REAL / alarm() / timer_create(SIGALRM) "deadman" timer and expect
  // their integrity check to clear it before it fires; they deliberately leave
  // SIGALRM with no handler so a missed deadline default-terminates the process
  // (a check for debuggers / slow execution). Guest setitimer/timer_create
  // forward straight to the host kernel, which raises a REAL host SIGALRM.
  // Berberis installs no host handler for SIGALRM, so the host default action
  // (Term) kills the process before any guest code runs ("exited due to signal
  // 14 (Alarm clock)"). Under translation the integrity check runs slower than
  // on bare metal, loses the race, and the app dies a few seconds after the SDK
  // loads; on a fast host it passes.
  //
  // Set the baseline host disposition for SIGALRM to SIG_IGN so a handler-less
  // deadman fire is discarded harmlessly. This only changes the UNHANDLED
  // default from Term to Ignore: the moment the guest installs its own SIGALRM
  // action, SetGuestSignalHandler -> GuestSignalAction::Change -> DoSigaction
  // calls host sigaction(SIGALRM, ...) and replaces this SIG_IGN with the
  // claimed guest wrapper (SIGALRM is not an IsReservedSignal), so a guest that
  // legitimately uses alarm()/SIGALRM with a handler is unaffected. We only
  // override when the disposition is still the untouched SIG_DFL. Covers every
  // SIGALRM source (setitimer/alarm/timer_create) uniformly because it acts on
  // the terminal disposition, not the arming syscall. arm64-guest only (this
  // whole function is arm64-only).
  {
    struct sigaction old_sa = {};
    if (sigaction(SIGALRM, nullptr, &old_sa) == 0 && (old_sa.sa_flags & SA_SIGINFO) == 0 &&
        old_sa.sa_handler == SIG_DFL) {
      struct sigaction sa = {};
      sa.sa_handler = SIG_IGN;
      sigemptyset(&sa.sa_mask);
      sigaction(SIGALRM, &sa, nullptr);
      TRACE("Berberis: host SIGALRM default set to SIG_IGN (deadman-watchdog guard)");
    }
  }
}

#if defined(__x86_64__)
namespace {

// Whether the instruction that ends here is a call: e8 (rel32) or ff /2 (register or memory). Reads
// the last 7 bytes at most.
bool IsBehindCall(const uint8_t* end) {
  if (end[-5] == 0xe8) {
    return true;
  }
  for (int size = 2; size <= 7; size++) {
    const uint8_t* insn = end - size;
    const int mod = insn[1] >> 6, reg = insn[1] >> 3 & 7, rm = insn[1] & 7;
    if (insn[0] != 0xff || reg != 2) {
      continue;
    }
    int expected_size = 2;
    int base = rm;
    if (mod != 3 && rm == 4) {
      if (size == 2) {
        continue;
      }
      base = insn[2] & 7;  // From the SIB byte.
      expected_size = 3;
    }
    if (mod == 1) {
      expected_size += 1;
    } else if (mod == 2 || (mod == 0 && base == 5)) {
      expected_size += 4;
    }
    if (size == expected_size) {
      return true;
    }
  }
  return false;
}

}  // namespace

// On a device a library may put the address of one of its functions into the GOT of a system
// library, or pass it on by some other way the loader and JNI know nothing about, and have native
// code call it. Here native code is x86_64, and guest code is not executable for the host. So the
// call faults on the first instruction, with everything still as the caller has left it.
//
// All that happens in the signal handler is to let the thread continue in a function of ours, with
// the address of the guest function in a register that has no meaning in a call. Whatever needs
// memory or may take long, like attaching the thread or translating the function, runs there.
//
// Each such call costs a signal, some 1.5 us. To save it, the caller would need another address, but
// the one it has is data that the guest has written and may check.
bool RedirectNativeCallToGuest(int sig, const siginfo_t* info, void* context) {
  auto* ucontext = static_cast<ucontext_t*>(context);
  const uintptr_t pc = GetHostRegIP(ucontext);
  auto& gregs = ucontext->uc_mcontext.gregs;
  // Bit 4 of the page fault error code is set for an instruction fetch.
  if (sig != SIGSEGV || info->si_code != SEGV_ACCERR || ToGuestAddr(info->si_addr) != pc ||
      (gregs[REG_ERR] & 0x10) == 0 || pc % 4 != 0 ||
      !GuestMapShadow::GetInstance()->IsExecutable(pc, 4)) {
    return false;
  }
  ScopedErrno scoped_errno;
  // Translated code never branches to the address of guest code. If it does, something is broken.
  GuestThread* thread = FindCurrentThread();
  if (thread != nullptr && GetResidence(*thread->state()) == kInsideGeneratedCode) {
    return false;
  }
  // The same if this is no call, but a return to a damaged address, for example.
  const auto* stack = reinterpret_cast<const uint8_t* const*>(gregs[REG_RSP]);
  if (!IsReadable(stack) || !IsReadable(*stack - 8) || !IsBehindCall(*stack)) {
    return false;
  }
  gregs[REG_R11] = pc;
  SetHostRegIP(ucontext, reinterpret_cast<uintptr_t>(&berberis_entry_NativeCallsGuest));
  return true;
}
#endif
#endif
// endregion

}  // namespace berberis
