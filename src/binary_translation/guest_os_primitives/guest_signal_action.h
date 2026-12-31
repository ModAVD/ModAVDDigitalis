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

#ifndef BERBERIS_GUEST_OS_PRIMITIVES_GUEST_SIGNAL_ACTION_H_
#define BERBERIS_GUEST_OS_PRIMITIVES_GUEST_SIGNAL_ACTION_H_

#include <array>
#include <csignal>
#include <cstdint>

#include "berberis/base/checks.h"
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_os_primitives/guest_signal_arch.h"

namespace berberis {

// Signal is 'claimed' when it has guest handler/action. For a claimed signal, actual host action
// is a wrapper that invokes guest code (or suspends handling until region exit).
class GuestSignalAction {
 public:
  using host_sa_sigaction_t = void (*)(int, siginfo_t*, void*);

  constexpr GuestSignalAction()
      : claimed_guest_sa_{.guest_sa_sigaction = Guest_SIG_DFL, .sa_flags = 0, .sa_mask = {}} {}

  GuestSignalAction(const GuestSignalAction& other) = default;
  GuestSignalAction& operator=(const GuestSignalAction& other) = default;

  bool Change(int sig,
              const Guest_sigaction* new_sa,
              host_sa_sigaction_t claimed_host_sa_sigaction,
              Guest_sigaction* old_sa,
              int* error);

  const Guest_sigaction& GetClaimedGuestAction() const {
    CHECK(IsClaimed());
    return claimed_guest_sa_;
  }

  // region digitalis
  // Like Change for a signal whose host action must stay as it is. So only a guest handler can be
  // set, and who sends the signal has to look for it here. Anything else takes the handler away.
  bool ChangeGuestOnly(int sig,
                       const Guest_sigaction* new_sa,
                       Guest_sigaction* old_sa,
                       int* error);

  // Returns guest action if a handler is registered, nullptr otherwise.
  // Unlike GetClaimedGuestAction(), this does not CHECK-fail for unclaimed signals,
  // allowing callers to apply the kernel default action instead.
  const Guest_sigaction* TryGetGuestAction() const {
    if (!IsClaimed()) return nullptr;
    return &claimed_guest_sa_;
  }

  // Whether the host action is the claimed one. Unlike the rest, this needs no lock of the actions.
  // Another thread may change the action right after. Not for the signals of ChangeGuestOnly.
  [[nodiscard]] bool IsClaimedUnlocked() const {
    return __atomic_load_n(&host_claimed_, __ATOMIC_ACQUIRE);
  }
  // endregion

 private:
  bool IsClaimed() const { return claimed_guest_sa_.guest_sa_sigaction != Guest_SIG_DFL; }

  void Claim(const Guest_sigaction* sa) {
    CHECK_NE(Guest_SIG_DFL, sa->guest_sa_sigaction);
    claimed_guest_sa_ = *sa;
    SetHostClaimed(true);
  }

  void Unclaim() {
    claimed_guest_sa_.guest_sa_sigaction = Guest_SIG_DFL;
    SetHostClaimed(false);
  }

  void SetHostClaimed(bool claimed) { __atomic_store_n(&host_claimed_, claimed, __ATOMIC_RELEASE); }

  Guest_sigaction claimed_guest_sa_;  // Guest_SIG_DFL when not claimed.
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // The last action the guest has set without a handler of its own, for its SA_RESTORER and
  // sa_restorer: the action the host has instead does not keep them. Not a Guest_sigaction, with
  // its mask the table of all signals would not fit into the page NewForever has for it. For the
  // same reason the flags are cut to the 32 bits the kernel defines, and these are not a struct.
  GuestAddr unclaimed_handler_{};
  GuestAddr unclaimed_restorer_{};
  uint32_t unclaimed_flags_{};
#endif
  // For IsClaimedUnlocked. A copy of the object reads it plainly, so copy only with the lock of the
  // actions, which all writers hold.
  bool host_claimed_ = false;
  // endregion
};

// It's essentially a typedef. But we make it a class to forward declare in guest_thread.h.
class GuestSignalActionsTable : public std::array<GuestSignalAction, Guest__KERNEL__NSIG> {
 public:
  GuestSignalActionsTable() = default;
  GuestSignalActionsTable(const GuestSignalActionsTable& other) = default;
  GuestSignalActionsTable& operator=(const GuestSignalActionsTable& other) = default;
};

// region digitalis
// See TranslationCache::LockForFork.
void LockSignalActionsForFork();
void UnlockSignalActionsAfterFork();

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
// Sets the signals that thread has a guest handler for to SIG_DFL. Ignored signals stay ignored.
// Call it in the process of thread, which must not share its actions with another one.
void ClearGuestSignalHandlers(GuestThread* thread);
#endif
// endregion

}  // namespace berberis

#endif  // BERBERIS_GUEST_OS_PRIMITIVES_GUEST_SIGNAL_ACTION_H_
