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

#ifndef BERBERIS_GUEST_OS_PRIMITIVES_GUEST_SIGNAL_H_
#define BERBERIS_GUEST_OS_PRIMITIVES_GUEST_SIGNAL_H_

#include <csignal>
#include <cstring>

#include "berberis/base/host_signal.h"  // HostStructSigaction
#include "berberis/base/struct_check.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_state/guest_addr.h"

namespace berberis {

// Maximum number of signals for the guest kernel.
constexpr int Guest__KERNEL__NSIG = 64;

const GuestAddr Guest_SIG_DFL = GuestAddr{0U};
const GuestAddr Guest_SIG_IGN = GuestAddr{1U};
const GuestAddr Guest_SIG_ERR = GuestAddr{~0U};

// Guest siginfo_t, as expected by guest rt_sigqueueinfo syscall.
using Guest_siginfo_t = siginfo_t;

// Guest sigset_t, as expected by guest rt_sigprocmask syscall.
#if defined(BERBERIS_GUEST_LP64)
struct Guest_sigset_t {
  unsigned long __bits[1];
};
CHECK_STRUCT_LAYOUT(Guest_sigset_t, 64, 64);
#else
// TODO(b/283352810): Explicitly support ILP32 guest data model.
// This condition currently assumes ILP32 support.
struct Guest_sigset_t {
  unsigned long __bits[2];
};
CHECK_STRUCT_LAYOUT(Guest_sigset_t, 64, 32);
#endif

// TODO(b/280551353): check other SA_* flags!
static_assert(SA_NODEFER == 0x4000'0000, "Host and guest SA_NODEFER don't match");

template <typename SmallSigset, typename BigSigset>
inline void ConvertToSmallSigset(const BigSigset& big_sigset, SmallSigset* small_sigset) {
  static_assert(sizeof(SmallSigset) <= sizeof(BigSigset), "wrong sigset size");
  memcpy(small_sigset, &big_sigset, sizeof(SmallSigset));
}

template <typename SmallSigset, typename BigSigset>
inline void ConvertToBigSigset(const SmallSigset& small_sigset, BigSigset* big_sigset) {
  static_assert(sizeof(SmallSigset) <= sizeof(BigSigset), "wrong sigset size");
  memset(big_sigset, 0, sizeof(BigSigset));
  memcpy(big_sigset, &small_sigset, sizeof(SmallSigset));
}

size_t GetGuest_MINSIGSTKSZ();

struct Guest_sigaction;
bool SetGuestSignalHandler(int signal,
                           const Guest_sigaction* act,
                           Guest_sigaction* old_act,
                           int* error);

// Recognize canonical (kernel-provided) handlers and log a fatal message otherwise.
void CheckSigactionRestorer(const Guest_sigaction* guest_sa);
void ResetSigactionRestorer(Guest_sigaction* guest_sa);

GuestAddr WrapHostSigactionForGuest(const HostStructSigaction& host_sa);

void ProcessGuestSignal(GuestThread* thread,
                        const Guest_sigaction* sa,
                        Guest_siginfo_t* info,
                        const HostSigset* interrupted_mask = nullptr);

void InitGuestSignalHandling();
// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
// Like the kernel on delivery: saves the guest state and the signal mask on the stack of the handler,
// and sets both for the handler. The caller has to continue with the guest state.
// Returns false if the handler cannot run. Then guest state and mask are as before.
bool EnterGuestSignalHandler(GuestThread* thread,
                             const Guest_sigaction* sa,
                             const Guest_siginfo_t* info);
// Like rt_sigreturn: takes the guest state and the signal mask from what is on the stack now.
void LeaveGuestSignalHandler(ThreadState* state);
// The same for the system call. It has to find out whether host code waits for the handler: the
// return addresses differ, but the call is the same.
void RunGuestSigreturn(GuestThread* thread);

// The guest has jumped to where it has no code. Has the dispatcher go on with the guest's handler
// of the SIGSEGV or SIGBUS in info. As in the kernel, the process ends if the guest blocks or
// ignores it. Returns false if there is no handler: then the host has to send the signal. Only call
// it from the dispatcher, with the guest state in sync.
bool DeliverNoExecFault(GuestThread* thread, const Guest_siginfo_t& info);

// Register HandleHostSignal for fault signals (SIGSEGV, SIGBUS) so that
// FaultyLoad/FaultyStore recovery works before guest code sets up handlers.
void ClaimHostFaultSignals();

#if defined(__x86_64__)
// Call this first for a host signal. Returns true if native code has called a guest function by its
// address, which only is an error for x86_64. Then the signal handler has to return: the function
// runs after that, in place of the call, and not in the signal handler.
// Otherwise returns false and changes nothing, so that the fault is handled and reported as before.
// This includes calls to a wrong address: null, not mapped, data or not aligned like an
// instruction. Another address in guest code cannot be told from the right one. What is there runs,
// as on a device.
bool RedirectNativeCallToGuest(int sig, const siginfo_t* info, void* context);
#endif
#endif
// endregion

}  // namespace berberis

#endif  // BERBERIS_GUEST_OS_PRIMITIVES_GUEST_SIGNAL_H_
