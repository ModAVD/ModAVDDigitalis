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

#include "guest_signal_action.h"

#include <bit>
#include <cerrno>
#include <csignal>
#include <cstddef>

#include "berberis/base/checks.h"
#include "berberis/base/host_signal.h"
#include "berberis/base/scoped_errno.h"
// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
#include "berberis/base/tracing.h"
#endif
// endregion digitalis
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/runtime_primitives/host_function_wrapper_impl.h"  // UnwrapHostFunction

// glibc doesn't define SA_RESTORER globally.
#ifndef SA_RESTORER
#define SA_RESTORER 0x0400'0000
#endif

namespace berberis {

namespace {

bool DoSigaction(int sig, const HostStructSigaction* sa, HostStructSigaction* old_sa, int* error) {
  ScopedErrno scoped_errno;
  if (HostSigaction(sig, sa, old_sa) == 0) {
    return true;
  }
  *error = errno;
  return false;
}

void ConvertHostSigactionToGuest(const HostStructSigaction* host_sa, Guest_sigaction* guest_sa) {
  guest_sa->guest_sa_sigaction = WrapHostSigactionForGuest(*host_sa);

  // We don't support SA_RESTORER flag for non-canonical handlers.  See: b/36458045
  if (bool(host_sa->sa_flags & SA_RESTORER)) {
    // Recognize canonical (kernel-provided) x86 handlers.
    // ATTENTION: kernel tolerates the case when SA_RESTORER is set but sa_restorer is null!
    if (host_sa->sa_restorer) {
      [[maybe_unused]] const char* handler = std::bit_cast<const char*>(host_sa->sa_restorer);
#if defined(__i386__)
      if ((memcmp(handler, "\x58\xb8\x77\x00\x00\x00\xcd\x80", 8) != 0) &&  // x86 sigreturn
          (memcmp(handler, "\xb8\xad\x00\x00\x00\xcd\x80", 7) != 0)) {      // x86 rt_sigreturn
        // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
        TRACE("Unrecognised x86 sa_restorer in host sigaction; tolerating");
#else
        // endregion digitalis
        LOG_ALWAYS_FATAL("Unknown x86 sa_restorer in host sigaction!");
        // region digitalis
#endif
        // endregion digitalis
      }
#elif defined(__x86_64__)
      if (memcmp(handler, "\x48\xc7\xc0\x0f\x00\x00\x00\x0f\x05", 9) != 0) {  // x86_64 sigreturn
        // region digitalis
        // Tolerate a non-canonical host sa_restorer instead of aborting. On
        // Android the host is bionic with ART's libsigchain interposed on the
        // signal chain, so a previously-installed host handler reports an
        // sa_restorer that does not byte-match the canonical glibc/kernel
        // sigreturn trampoline. The restorer is irrelevant to the guest
        // (SA_RESTORER is stripped below and the guest gets its own restorer
        // via ResetSigactionRestorer), so an unrecognised value is harmless.
        // Apps that install a SIGSEGV handler and read back the old action via
        // sigaction(.., &old) -- crash reporters such as uCrash/Breakpad/
        // crashpad -- hit this path; a fatal abort here took the process down.
        // The arm64-guest behaviour change is scoped to the arm64 build so the
        // upstream riscv64 build keeps its original fatal check.
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
        TRACE("Unrecognised x86_64 sa_restorer in host sigaction; tolerating");
#else
        // endregion digitalis
        LOG_ALWAYS_FATAL("Unknown x86_64 sa_restorer in host sigaction!");
        // region digitalis
#endif
        // endregion digitalis
      }
#elif defined(__riscv)
      LOG_ALWAYS_FATAL("Unimplemented for riscv64");
#elif defined(__aarch64__)
      LOG_ALWAYS_FATAL("Unimplemented for arm64");
#else
#error "Unknown host arch"
#endif
    }
  }

  // The host has an int here. SA_RESETHAND is its sign bit.
  guest_sa->sa_flags = static_cast<unsigned int>(host_sa->sa_flags) & ~SA_RESTORER;
  ResetSigactionRestorer(guest_sa);
  ConvertToSmallSigset(host_sa->sa_mask, &guest_sa->sa_mask);
}

bool ConvertGuestSigactionToHost(const Guest_sigaction* guest_sa,
                                 GuestSignalAction::host_sa_sigaction_t claimed_host_sa_sigaction,
                                 HostStructSigaction* host_sa) {
  bool claim = false;
  // region digitalis
  // if (guest_sa->sa_flags & SA_SIGINFO) {
  // SA_SIGINFO only says how to call a handler. The kernel does not look at it for SIG_IGN and
  // SIG_DFL.
  if (guest_sa->guest_sa_sigaction == Guest_SIG_IGN) {
    host_sa->sa_handler = SIG_IGN;
  } else if (guest_sa->sa_flags & SA_SIGINFO) {
    // endregion
    if (guest_sa->guest_sa_sigaction == 0) {
      // It can happen that we are requested to set SIG_DFL (= 0) _sigaction_ (not _handler_)!
      // Don't claim and just keep host responsible for this!
      host_sa->sa_sigaction = nullptr;
    } else if (void* func = UnwrapHostFunction(guest_sa->guest_sa_sigaction)) {
      host_sa->sa_sigaction = reinterpret_cast<GuestSignalAction::host_sa_sigaction_t>(func);
    } else {
      host_sa->sa_sigaction = claimed_host_sa_sigaction;
      claim = true;
    }
  } else if (guest_sa->guest_sa_sigaction == Guest_SIG_DFL) {
    host_sa->sa_handler = SIG_DFL;
  } else if (guest_sa->guest_sa_sigaction == Guest_SIG_IGN) {
    host_sa->sa_handler = SIG_IGN;
  } else if (guest_sa->guest_sa_sigaction == Guest_SIG_ERR) {
    host_sa->sa_handler = SIG_ERR;
  } else {
    void* func = UnwrapHostFunction(guest_sa->guest_sa_sigaction);
    if (func) {
      host_sa->sa_handler = reinterpret_cast<void (*)(int)>(func);
    } else {
      host_sa->sa_sigaction = claimed_host_sa_sigaction;
      claim = true;
    }
  }

  // We don't support SA_RESTORER flag for non-canonical handlers.  See: b/36458045
  if (bool(guest_sa->sa_flags & SA_RESTORER)) {
    CheckSigactionRestorer(guest_sa);
  }

  host_sa->sa_flags = guest_sa->sa_flags & ~SA_RESTORER;
  host_sa->sa_restorer = nullptr;
  if (claim) {
    host_sa->sa_flags |= SA_SIGINFO;
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    // The host handler often only queues the signal. If the kernel reset the action already then,
    // the next signal would end the process before the guest's handler had a chance to run and to
    // install itself again. TakeSignalHandler resets it when the guest's handler starts.
    host_sa->sa_flags &= ~SA_RESETHAND;
#endif
    // endregion
  }

  // ATTENTION: it might seem tempting to run claimed_host_sa_sigaction with all signals blocked.
  // But, guest signal handler should run with current thread signal mask + guest action signal
  // mask, and might expect certain signals to interrupt. If pending signals are disabled, then
  // claimed_host_sa_sigaction executes guest signal handler within, so at that point signal mask
  // should be correct. Unfortunately, if claimed_host_sa_sigaction gets invoked with all signals
  // blocked, there seems to be no way to restore the correct signal mask before running guest
  // signal handler.
  ConvertToBigSigset(guest_sa->sa_mask, &host_sa->sa_mask);

  return claim;
}

}  // namespace

bool GuestSignalAction::Change(int sig,
                               const Guest_sigaction* new_sa,
                               host_sa_sigaction_t claimed_host_sa_sigaction,
                               Guest_sigaction* old_sa,
                               int* error) {
  HostStructSigaction host_sa{};

  Guest_sigaction saved_new_sa{};
  HostStructSigaction* new_host_sa = nullptr;
  bool claim = false;
  if (new_sa) {
    // ATTENTION: new_sa and old_sa might point to the same object!
    // Make a copy of new_sa so we can write to old_sa before all reads of new_sa!
    saved_new_sa = *new_sa;
    new_sa = &saved_new_sa;

    new_host_sa = &host_sa;
    claim = ConvertGuestSigactionToHost(new_sa, claimed_host_sa_sigaction, new_host_sa);
  }

  // region digitalis
  // IsClaimedUnlocked must not be true while the host has another action. So it becomes false
  // before the host gives up the claimed one, and true (see Claim) only after the host has it.
  if (new_sa && !claim) {
    SetHostClaimed(false);
  }
  // endregion

  // Even if we only set new action for already claimed signal, we still need to call host
  // sigaction to update kernel action mask and flags!
  HostStructSigaction* old_host_sa = &host_sa;
  if (!DoSigaction(sig, new_host_sa, old_host_sa, error)) {
    // region digitalis
    SetHostClaimed(IsClaimed());
    // endregion
    return false;
  }

  if (old_sa) {
    if (IsClaimed()) {
      *old_sa = GetClaimedGuestAction();
    } else {
      ConvertHostSigactionToGuest(old_host_sa, old_sa);
      // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
      // Host code may have set another action since then.
      if (old_sa->guest_sa_sigaction == unclaimed_handler_) {
        old_sa->sa_flags |= unclaimed_flags_ & SA_RESTORER;
        old_sa->sa_restorer = unclaimed_restorer_;
      }
#endif
      // endregion
    }
  }

  if (new_sa) {
    if (claim) {
      Claim(new_sa);
    } else {
      Unclaim();
      // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
      unclaimed_handler_ = new_sa->guest_sa_sigaction;
      unclaimed_restorer_ = new_sa->sa_restorer;
      unclaimed_flags_ = static_cast<uint32_t>(new_sa->sa_flags);
#endif
      // endregion
    }
  }

  return true;
}

// region digitalis
namespace {

HostStructSigaction g_host_abort_action;
bool g_has_host_abort_action = false;

}  // namespace

const HostStructSigaction& GuestSignalAction::GetHostAbortAction() {
  return g_host_abort_action;
}

bool GuestSignalAction::ChangeAbort(const Guest_sigaction* new_sa,
                                    host_sa_sigaction_t handle,
                                    host_sa_sigaction_t ignore,
                                    Guest_sigaction* old_sa,
                                    int* error) {
  HostStructSigaction current_host_sa{};
  if (!DoSigaction(SIGABRT, nullptr, &current_host_sa, error)) {
    return false;
  }
  // new_sa and old_sa might point to the same object here, too.
  const Guest_sigaction saved_new_sa = new_sa ? *new_sa : Guest_sigaction{};
  if (old_sa) {
    if (guest_only_) {
      *old_sa = claimed_guest_sa_;
    } else {
      ConvertHostSigactionToGuest(&current_host_sa, old_sa);
    }
  }
  if (!new_sa) {
    return true;
  }

  HostStructSigaction host_sa{};
  bool claim = ConvertGuestSigactionToHost(&saved_new_sa, handle, &host_sa);
  if (saved_new_sa.guest_sa_sigaction == Guest_SIG_IGN) {
    claim = true;
    host_sa = {};
    host_sa.sa_sigaction = ignore;
    host_sa.sa_flags = SA_SIGINFO | SA_RESTART;
  }
  if (claim) {
    // Only the first time. Later, host code may have a handler that calls ours. And our handlers
    // read this without a lock, so it must not change once one of them is there.
    if (!g_has_host_abort_action) {
      g_host_abort_action = current_host_sa;
      g_has_host_abort_action = true;
    }
    if (saved_new_sa.guest_sa_sigaction == Guest_SIG_IGN) {
      // Drops what the kernel still has in its queues, which our handler alone would not do.
      HostStructSigaction kernel_ignore{};
      kernel_ignore.sa_handler = SIG_IGN;
      if (!DoSigaction(SIGABRT, &kernel_ignore, nullptr, error)) {
        return false;
      }
    }
    if (!DoSigaction(SIGABRT, &host_sa, nullptr, error)) {
      return false;
    }
    Claim(&saved_new_sa);
    guest_only_ = true;
    return true;
  }

  if (IsClaimed()) {
    const bool is_ours = (current_host_sa.sa_flags & SA_SIGINFO) &&
                         (current_host_sa.sa_sigaction == handle ||
                          current_host_sa.sa_sigaction == ignore);
    SetHostClaimed(false);
    if (is_ours && !DoSigaction(SIGABRT, &g_host_abort_action, nullptr, error)) {
      SetHostClaimed(true);
      return false;
    }
  }
  Unclaim();
  // A handler of the host, which the guest got from here, stands for the action that the host has.
  guest_only_ = saved_new_sa.guest_sa_sigaction == Guest_SIG_DFL;
  if (guest_only_) {
    claimed_guest_sa_ = saved_new_sa;
  }
  return true;
}
// endregion

}  // namespace berberis
