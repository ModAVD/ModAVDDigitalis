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

// Generic implementation that relies on guest arch-specific headers. This file must be compiled
// separately for each guest architecture.

#include "berberis/guest_os_primitives/guest_signal.h"

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
#include <sys/syscall.h>
#include <unistd.h>

#include <csignal>

#include "berberis/base/gettid.h"
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/virtual_guest_call_frame.h"
#endif
#include <cstring>

#include "berberis/base/bit_util.h"
// endregion
#include "berberis/base/host_signal.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_abi/guest_call.h"
#include "berberis/guest_os_primitives/guest_signal_arch.h"
#include "berberis/guest_os_primitives/guest_thread.h"

#include "guest_context_arch.h"
#include "scoped_signal_blocker.h"

namespace berberis {

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
namespace {

// An ARM64 signal handler entry PC must be 4-byte aligned; a misaligned
// handler cannot execute — real hardware raises a PC-alignment fault and, for
// a synchronous fatal signal masked in its own handler, terminates the
// process. Some hardened/anti-tamper libraries deliberately register random,
// misaligned handlers as tamper traps that are never meant to fire; delivering
// to one here makes the interpreter fetch 4-byte-misaligned garbage, raise
// SIGILL, deliver that to another misaligned handler, and livelock forever
// (the app "hangs at a black screen", pinning a CPU). Match hardware: take the
// signal's default action (terminate) instead of jumping into garbage.
// Returns whether it did so. The signal is sent once more for that, so it must
// not stay blocked.
bool TerminateIfMisaligned(const Guest_sigaction* sa, const Guest_siginfo_t* info) {
  if ((static_cast<uint64_t>(sa->guest_sa_sigaction) & 3) == 0) {
    return false;
  }
  TRACE("berberis: guest signal %d handler=%p is misaligned (invalid ARM64 PC); "
        "taking default action (terminate) instead of livelocking",
        info->si_signo,
        ToHostAddr<void>(sa->guest_sa_sigaction));
  // Reset to the host default disposition and re-raise so the host kernel
  // performs the default action for this signal (terminate + tombstone).
  struct sigaction dfl {};
  dfl.sa_handler = SIG_DFL;
  sigaction(info->si_signo, &dfl, nullptr);
  syscall(__NR_tgkill, GetpidSyscall(), GettidSyscall(), info->si_signo);
  return true;
}

// The ucontext is behind the siginfo, which is at the SP that the handler starts with. Unwinders
// look for it there. See struct rt_sigframe in the kernel's arch/arm64/kernel/signal.c.
constexpr size_t kUcontextOffset = sizeof(Guest_siginfo_t);
static_assert(kUcontextOffset == 128);

// SA_RESTORER, which glibc does not define.
constexpr unsigned long kGuestSaRestorer = 0x0400'0000;

// Like setup_rt_frame in the kernel: saves ctx and info on the stack of the handler, and sets the
// state to the start of the handler. On top of the frame is a record with the interrupted x29 and
// x30, and x29 points to it. So whoever follows the frame records gets from the handler to the
// interrupted code. This takes no more stack than the kernel does: MINSIGSTKSZ is enough.
// The handler returns to return_address, or to the guest's restorer if it has one. That is expected
// to call rt_sigreturn.
// Returns the address of the ucontext.
GuestAddr PushSignalFrame(CPUState* cpu,
                          const Guest_sigaction* sa,
                          const Guest_siginfo_t* info,
                          GuestContext* ctx,
                          GuestAddr return_address) {
  const uint64_t frame_record[] = {cpu->x[29], cpu->x[30]};
  const GuestAddr record_addr = AlignDown(GetStackRegister(*cpu) - sizeof(frame_record), 16);
  const GuestAddr ucontext_addr = AlignDown(record_addr - ctx->size(), 16);
  const GuestAddr info_addr = ucontext_addr - kUcontextOffset;
  memcpy(ToHostAddr<void>(record_addr), frame_record, sizeof(frame_record));
  memcpy(ToHostAddr<void>(ucontext_addr), ctx->ptr(), ctx->size());
  memcpy(ToHostAddr<void>(info_addr), info, sizeof(*info));

  // void (*sa_sigaction)(int, siginfo_t*, void*), or a sa_handler that ignores the rest.
  cpu->x[0] = info->si_signo;
  cpu->x[1] = info_addr;
  cpu->x[2] = ucontext_addr;
  cpu->x[29] = record_addr;
  cpu->x[30] = (sa->sa_flags & kGuestSaRestorer) ? sa->sa_restorer : return_address;
  SetStackRegister(*cpu, info_addr);
  SetInsnAddr(*cpu, sa->guest_sa_sigaction);
  // The kernel starts the handler with an ERET. The one after the handler does not suffice: the
  // guest may leave it by a longjmp.
  cpu->reservation_address = 0;
  return ucontext_addr;
}

// Like restore_sigframe and restore_altstack in the kernel, for all but the signal mask. If the
// handler has damaged the frame, the FP registers are lost, and the thread gets SIGSEGV as soon as
// it goes on.
void RestoreFromFrame(ThreadState* state, const GuestContext& ctx) {
  ctx.Restore(&GetCPUState(*state));
  if (!ctx.IsValid()) {
    TRACE("berberis: a signal handler has damaged its ucontext");
    state->instruction_signal = SIGSEGV;
    SetPendingSignalsStatusAtomic(*state, kPendingSignalsPresent);
    return;
  }
  GetGuestThread(*state)->RestoreSigAltStack(ctx.GetSigAltStack());
}

}  // namespace

bool EnterGuestSignalHandler(GuestThread* thread,
                             const Guest_sigaction* sa,
                             const Guest_siginfo_t* info) {
  CHECK_NE(sa->guest_sa_sigaction, Guest_SIG_DFL);
  CHECK_NE(sa->guest_sa_sigaction, Guest_SIG_IGN);
  CHECK_NE(sa->guest_sa_sigaction, Guest_SIG_ERR);
  if (TerminateIfMisaligned(sa, info)) {
    return false;
  }

  HostSigset block_mask;
  ConvertToBigSigset(sa->sa_mask, &block_mask);
  if ((sa->sa_flags & SA_NODEFER) == 0u) {
    HostSigaddset(&block_mask, info->si_signo);
  }
  HostSigset old_mask{};
  RTSigprocmaskSyscallOrDie(SIG_BLOCK, &block_mask, &old_mask);
  thread->TakeInterruptedMask(&old_mask);

  CPUState& cpu = GetCPUState(*thread->state());
  GuestContext ctx;
  ctx.Save(&cpu);
  ctx.SetSignalMask(old_mask);
  ctx.SetSigAltStack(thread->GetSigAltStack());
  ctx.SaveHostPart();
  const uint64_t interrupted_sp = GetStackRegister(cpu);
  if (sa->sa_flags & SA_ONSTACK) {
    thread->SwitchToSigAltStack();
  }
  thread->DisarmSigAltStack();

  TRACE(
      "berberis: entering handler=%p of signal %d guest_pc=0x%lx "
      "fault_addr=%p si_code=%d pre_sp=0x%lx post_sp=0x%lx sa_flags=0x%lx",
      ToHostAddr<void>(sa->guest_sa_sigaction),
      info->si_signo,
      (unsigned long)GetInsnAddr(cpu),
      info->si_addr,
      info->si_code,
      (unsigned long)interrupted_sp,
      (unsigned long)GetStackRegister(cpu),
      (unsigned long)sa->sa_flags);
  PushSignalFrame(&cpu, sa, info, &ctx, ScopedVirtualGuestCallFrame::GetSignalReturnAddress());
  thread->NoteSignalHandlerEntered();
  return true;
}

void LeaveGuestSignalHandler(ThreadState* state) {
  CPUState& cpu = GetCPUState(*state);
  // Go by SP alone, like the kernel. The handler that returns need not be the last one entered: the
  // guest may have left that one by a jump, or it is still waiting on another stack.
  GuestContext ctx;
  ctx.Load(ToHostAddr<void>(GetStackRegister(cpu) + kUcontextOffset), &cpu);
  RestoreFromFrame(state, ctx);
  HostSigset mask;
  ctx.GetSignalMask(&mask);
  RTSigprocmaskSyscallOrDie(SIG_SETMASK, &mask, nullptr);
}

void RunGuestSigreturn(GuestThread* thread) {
  CPUState& cpu = GetCPUState(*thread->state());
  const GuestCallExecution* guest_call = thread->guest_call_execution();
  // The SP alone does not tell. If the guest has left a handler of ProcessGuestSignal by a jump,
  // its guest call is still the last one, and the next handler on the same alternate stack has the
  // same SP. Only the frames of EnterGuestSignalHandler have a host part.
  if (guest_call != nullptr && guest_call->sp == GetStackRegister(cpu) &&
      !GuestContext::HasHostPart(ToHostAddr<void>(guest_call->sp + kUcontextOffset))) {
    // ProcessGuestSignal started this handler and waits for it. It takes the state from the frame.
    SetInsnAddr(cpu, ScopedVirtualGuestCallFrame::GetReturnAddress());
    return;
  }
  LeaveGuestSignalHandler(thread->state());
}
#endif  // NATIVE_BRIDGE_GUEST_ARCH_ARM64
// endregion

void ProcessGuestSignal(GuestThread* thread,
                        const Guest_sigaction* sa,
                        Guest_siginfo_t* info,
                        [[maybe_unused]] const HostSigset* interrupted_mask) {
  // ATTENTION: action mask is ADDED to currently blocked signals!
  // Should be no-op if invoked from HandleHostSignal, as it must run under guest action mask!
  HostSigset block_mask;
  ConvertToBigSigset(sa->sa_mask, &block_mask);
  if ((sa->sa_flags & SA_NODEFER) == 0u) {
    HostSigaddset(&block_mask, info->si_signo);
  }
  ScopedSignalBlocker signal_blocker(&block_mask);

  // Save state to ucontext.
  ThreadState* state = thread->state();
  GuestContext ctx;
  ctx.Save(&state->cpu);

  // region digitalis - capture pre-altstack SP for diagnostics (arm64-guest
  // only; consumed by the forensics TRACE below).
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  ctx.SetSignalMask(interrupted_mask ? *interrupted_mask : *signal_blocker.old_mask());
  ctx.SetSigAltStack(thread->GetSigAltStack());
  uint64_t pre_altstack_sp = GetStackRegister(GetCPUState(*state));
#endif
  // endregion

  // Switch to alternate stack.
  if (sa->sa_flags & SA_ONSTACK) {
    thread->SwitchToSigAltStack();
  }

  // region digitalis - signal-delivery forensics for FB-breakpad and similar
  // (arm64-guest only).
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  thread->DisarmSigAltStack();
  TRACE(
      "berberis: delivering signal %d to handler=%p guest_pc=0x%lx "
      "fault_addr=%p si_code=%d pre_sp=0x%lx post_sp=0x%lx sa_flags=0x%lx",
      info->si_signo,
      ToHostAddr<void>(sa->guest_sa_sigaction),
      (unsigned long)GetInsnAddr(GetCPUState(*state)),
      info->si_addr,
      info->si_code,
      (unsigned long)pre_altstack_sp,
      (unsigned long)GetStackRegister(GetCPUState(*state)),
      (unsigned long)sa->sa_flags);
#endif
  // endregion
  TRACE("delivering signal %d at %p", info->si_signo, ToHostAddr<void>(sa->guest_sa_sigaction));
  // We get here only if guest set a custom signal action, default actions are handled by host.
  CHECK_NE(sa->guest_sa_sigaction, Guest_SIG_DFL);
  CHECK_NE(sa->guest_sa_sigaction, Guest_SIG_IGN);
  CHECK_NE(sa->guest_sa_sigaction, Guest_SIG_ERR);
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  if (TerminateIfMisaligned(sa, info)) {
    // The re-raised signal fires once the ScopedSignalBlocker at the top of this
    // function unblocks it on return; nothing below should run.
    return;
  }
#endif  // NATIVE_BRIDGE_GUEST_ARCH_ARM64
  // endregion
  // Run guest signal handler. Assume this is
  //   void (*sa_sigaction)(int, siginfo_t*, void*);
  // If this is actually
  //   void (*sa_handler)(int);
  // then extra args will be just ignored.
  // region digitalis
  // Like the kernel, put the ucontext on the stack the handler runs on, right
  // above the handler's frames. A stop-the-world GC (e.g. Boehm in IL2CPP)
  // suspends a thread in a signal handler and scans its stack from the
  // handler's SP up, so the interrupted registers must be saved in that range.
  CPUState& cpu = GetCPUState(*state);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // The same frame as in EnterGuestSignalHandler. Only the return address is that of a guest call,
  // as this one waits for the handler.
  const GuestAddr ucontext_addr = PushSignalFrame(
      &cpu, sa, info, &ctx, ScopedVirtualGuestCallFrame::GetReturnAddress());
  {
    ScopedPendingSignalsEnabler scoped_pending_signals_enabler(thread);
    ExecuteGuestCall(state);
    FencePendingStlr(state);
  }
#else
  GuestAddr ucontext_addr = AlignDown(GetStackRegister(cpu) - ctx.size(), 16);
  memcpy(ToHostAddr<void>(ucontext_addr), ctx.ptr(), ctx.size());
  SetStackRegister(cpu, ucontext_addr);
  // endregion
  GuestCall guest_call;
  guest_call.AddArgInt32(info->si_signo);
  guest_call.AddArgGuestAddr(ToGuestAddr(info));
  // region digitalis
  // guest_call.AddArgGuestAddr(ToGuestAddr(ctx.ptr()));
  guest_call.AddArgGuestAddr(ucontext_addr);
  // endregion
  guest_call.RunVoid(sa->guest_sa_sigaction);
  // region digitalis
#endif
  // endregion
  TRACE("signal %d delivered", info->si_signo);

  // region digitalis
  memcpy(ctx.ptr(), ToHostAddr<void>(ucontext_addr), ctx.size());
  // endregion
  // Restore state from ucontext, it may be updated by the handler.
  // region digitalis
  // Except for uc_sigmask: signal_blocker, and the return from the host handler, go back to the old
  // mask whatever the handler has written there. Only LeaveGuestSignalHandler takes it from the
  // ucontext, as Linux does. So a change of it has no effect if the signal arrived in host code
  // that runs with pending signals disabled.
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  RestoreFromFrame(state, ctx);
#else
  // endregion
  ctx.Restore(&state->cpu);
  // region digitalis
#endif
  // endregion
}

}  // namespace berberis
