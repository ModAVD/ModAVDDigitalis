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

#ifndef BERBERIS_GUEST_OS_PRIMITIVES_INTERRUPTIBLE_SYSCALL_H_
#define BERBERIS_GUEST_OS_PRIMITIVES_INTERRUPTIBLE_SYSCALL_H_

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)

#include "berberis/guest_state/guest_state_opaque.h"

namespace berberis {

class InterruptibleSyscall;

// Like syscall(2), also in that it takes only the arguments that the system call has, as long. If
// the pending signals status is kPendingSignalsPresent, it does not enter the kernel, but fails and
// sets needs_restart(). HandleHostSignal knows its instructions. If a signal arrives between the
// check and the system call, or the kernel is about to start the system call again (SA_RESTART), it
// has this function fail in that way as well. So the system call never waits while there is a
// signal for the guest.
extern "C" __attribute__((__visibility__("hidden"))) long berberis_InterruptibleSyscall(
    InterruptibleSyscall* self,
    long nr,
    ...);

// Where that function jumps to if it fails. Returns -1.
extern "C" __attribute__((__visibility__("hidden"))) long berberis_InterruptibleSyscallFailed(
    InterruptibleSyscall* self,
    long result);

// ERESTARTSYS of Linux, which no system call returns to a program.
inline constexpr int kErrnoRestartSyscall = 512;

// Replaces syscall() for a system call of the guest that may block, while pending signals are
// enabled. The handler of the guest then runs once the thread is back in the dispatcher, and so
// leaves nothing on the host stack.
//
// If needs_restart() is true after a call, the system call has had no effect. Then the guest has to
// run its SVC again after the handler, see GuestThread::RequestSyscallRestart. So nothing before
// this call may have an effect that must not happen twice. errno cannot say that: clones that share
// the host TLS also share errno.
class InterruptibleSyscall {
 public:
  // Not for the current thread, but for this state: clones that share the host TLS have no other
  // cheap way to find theirs.
  explicit InterruptibleSyscall(ThreadState* state)
      : status_(&GetPendingSignalsStatusAtomic(*state)) {}

  // Keep this a mere call, so that it can be a tail call. The kernel leaves nothing useful in the
  // return stack buffer of the processor. So each function that returns after the system call costs
  // several nanoseconds.
  template <typename... Args>
  long operator()(long nr, Args... args) {
    static_assert(sizeof...(Args) <= 6);
    return berberis_InterruptibleSyscall(this, nr, static_cast<long>(args)...);
  }

  [[nodiscard]] bool needs_restart() const { return needs_restart_; }

 private:
  friend long berberis_InterruptibleSyscallFailed(InterruptibleSyscall* self, long result);

  const void* status_;  // The first member, see berberis_InterruptibleSyscall.
  bool needs_restart_ = false;
};

}  // namespace berberis

#endif

#endif  // BERBERIS_GUEST_OS_PRIMITIVES_INTERRUPTIBLE_SYSCALL_H_
