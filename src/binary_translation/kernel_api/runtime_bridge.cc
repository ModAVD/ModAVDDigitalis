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

#include "berberis/kernel_api/runtime_bridge.h"

#include <bit>
#include <cerrno>
#include <cstdlib>
#include <cstring>

#include <linux/sched.h>

#include "berberis/base/config.h"
// region digitalis
#include "berberis/base/copy_user.h"
// endregion
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_signal.h"
// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
#include "berberis/guest_os_primitives/guest_signal_arch.h"
#endif
// endregion
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
#include "berberis/guest_os_primitives/store_to_guest.h"
#endif
#include "berberis/kernel_api/open_emulation.h"
// endregion
#include "berberis/kernel_api/sys_mman_emulation.h"

#include "sigevent_emulation.h"

namespace berberis {

namespace {

struct Guest_clone_args {
  uint64_t flags;
  uint64_t pidfd;
  uint64_t child_tid;
  uint64_t parent_tid;
  uint64_t exit_signal;
  uint64_t stack;
  uint64_t stack_size;
  uint64_t tls;
  uint64_t set_tid;
  uint64_t set_tid_size;
  uint64_t cgroup;
};

// region digitalis
long CloneCurrentGuestThread(int flags,
                             GuestAddr guest_stack_top,
                             GuestAddr parent_tid,
                             GuestAddr new_tls,
                             GuestAddr child_tid,
                             bool clear_signal_handlers = false) {
  return CloneGuestThread(
      GetCurrentGuestThread(),
      flags,
      guest_stack_top,
      parent_tid,
      new_tls,
      child_tid,
      {LockEmulatedFileDescriptorsForFork, UnlockEmulatedFileDescriptorsAfterFork},
      clear_signal_handlers);
}
// endregion

}  // namespace

long RunGuestSyscall___NR_rt_sigaction(long sig_num_arg,
                                       long act_arg,
                                       long old_act_arg,
                                       long sigset_size_arg) {
  TRACE("'rt_sigaction' called for signal %ld", sig_num_arg);
  int sig_num = static_cast<int>(sig_num_arg);
  const Guest_sigaction* act = std::bit_cast<const Guest_sigaction*>(act_arg);
  Guest_sigaction* old_act = std::bit_cast<Guest_sigaction*>(old_act_arg);
  size_t sigset_size = std::bit_cast<size_t>(sigset_size_arg);

  if (sigset_size != sizeof(Guest_sigset_t)) {
    errno = EINVAL;
    return -1;
  }

  int error;
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // Like the kernel, copy before and after: a bad pointer is EFAULT, and if it is the one for the
  // old action, the new action stays.
  Guest_sigaction new_action{}, old_action{};
  if (act != nullptr && !CopyStructFromGuest(&new_action, act)) {
    return -1;
  }
  if (!SetGuestSignalHandler(sig_num,
                             act != nullptr ? &new_action : nullptr,
                             old_act != nullptr ? &old_action : nullptr,
                             &error)) {
    errno = error;
    return -1;
  }
  if (old_act != nullptr && !CopyStructToGuest(old_act, old_action)) {
    return -1;
  }
  return 0;
#else
  // endregion
  if (SetGuestSignalHandler(sig_num, act, old_act, &error)) {
    return 0;
  }
  errno = error;
  return -1;
  // region digitalis
#endif
  // endregion
}

long RunGuestSyscall___NR_sigaltstack(long stack, long old_stack) {
  int error;
  // region digitalis
  // if (GetCurrentGuestThread()->SigAltStack(
  //         std::bit_cast<const stack_t*>(stack), std::bit_cast<stack_t*>(old_stack), &error)) {
  //   return 0;
  // }
  // errno = error;
  // return -1;
  // See rt_sigaction.
  stack_t new_ss{}, old_ss{};
  if (stack != 0 && !CopyFromUser(&new_ss, std::bit_cast<const void*>(stack), sizeof(new_ss))) {
    return -1;
  }
  if (!GetCurrentGuestThread()->SigAltStack(
          stack != 0 ? &new_ss : nullptr, old_stack != 0 ? &old_ss : nullptr, &error)) {
    errno = error;
    return -1;
  }
  if (old_stack != 0 && !CopyToUser(std::bit_cast<void*>(old_stack), &old_ss, sizeof(old_ss))) {
    return -1;
  }
  return 0;
  // endregion
}

long RunGuestSyscall___NR_timer_create(long arg_1, long arg_2, long arg_3) {
  struct sigevent host_sigevent;
  // region digitalis
  // return syscall(__NR_timer_create,
  //                arg_1,
  //                ConvertGuestSigeventToHost(std::bit_cast<struct sigevent*>(arg_2),
  //                                           &host_sigevent),
  //                arg_3);
  // See rt_sigaction.
  struct sigevent guest_sigevent{};
  if (arg_2 != 0 &&
      !CopyFromUser(&guest_sigevent, std::bit_cast<const void*>(arg_2), sizeof(guest_sigevent))) {
    return -1;
  }
  return syscall(
      __NR_timer_create,
      arg_1,
      ConvertGuestSigeventToHost(arg_2 != 0 ? &guest_sigevent : nullptr, &host_sigevent),
      arg_3);
  // endregion
}

long RunGuestSyscall___NR_exit(long code) {
  ExitCurrentThread(code);
  return 0;
}

long RunGuestSyscall___NR_clone(long arg_1, long arg_2, long arg_3, long arg_4, long arg_5) {
  // NOTE: clone syscall argument ordering is architecture dependent.  This implementation assumes
  // CLONE_BACKWARDS is enabled (tls before child_tid), which is true for both x86 and RISC-V.
  // region digitalis
  // return CloneGuestThread(GetCurrentGuestThread(), arg_1, arg_2, arg_3, arg_4, arg_5);
  return CloneCurrentGuestThread(arg_1, arg_2, arg_3, arg_4, arg_5);
  // endregion
}

long RunGuestSyscall___NR_clone3(long arg_1, long arg_2) {
  GuestAddr guest_args_addr = static_cast<GuestAddr>(arg_1);
  size_t guest_args_size = static_cast<size_t>(arg_2);

  // region digitalis
  // if (guest_args_size == 0) {
  //   errno = EINVAL;
  //   return -1;
  // }
  // Like copy_clone_args_from_user in Linux.
  constexpr size_t kMaxArgsSize = 4096;
  constexpr size_t kMinArgsSize = 64;  // CLONE_ARGS_SIZE_VER0
  if (guest_args_size > kMaxArgsSize || guest_args_size < kMinArgsSize) {
    errno = guest_args_size > kMaxArgsSize ? E2BIG : EINVAL;
    return -1;
  }
  // endregion

  Guest_clone_args local_args = {};
  size_t copy_size = std::min(guest_args_size, sizeof(Guest_clone_args));

  if (guest_args_addr == 0) {
    errno = EFAULT;
    return -1;
  }

  // Copy to ensure that when copy_size is less than sizeof(Guest_clone_args)
  // the rest of the struct is zero-initialized.
  // region digitalis
  // memcpy(&local_args, std::bit_cast<void*>(guest_args_addr), copy_size);
  char guest_args[kMaxArgsSize];
  if (!CopyFromUser(guest_args, std::bit_cast<const void*>(guest_args_addr), guest_args_size)) {
    return -1;
  }
  memcpy(&local_args, guest_args, copy_size);
  // endregion

  // If guest_args_size is larger than the size we know about, we must verify
  // that all additional bytes are zero, following the extensible system call
  // convention (copy_struct_from_user contract in the Linux kernel).
  // If any extra byte is non-zero, it means the guest is trying to use a newer
  // feature that we don't support, so we must fail with E2BIG.
  if (guest_args_size > sizeof(Guest_clone_args)) {
    // region digitalis
    // const char* extra_bytes =
    //     std::bit_cast<const char*>(guest_args_addr) + sizeof(Guest_clone_args);
    const char* extra_bytes = guest_args + sizeof(Guest_clone_args);
    // endregion
    size_t extra_size = guest_args_size - sizeof(Guest_clone_args);
    for (size_t i = 0; i < extra_size; ++i) {
      if (extra_bytes[i] != 0) {
        errno = E2BIG;
        return -1;
      }
    }
  }

  // region digitalis
  // The upper half has the flags that only clone3 knows. Not all headers have them.
  constexpr uint64_t kCloneClearSighand = uint64_t{1} << 32;  // CLONE_CLEAR_SIGHAND
  constexpr uint64_t kCloneIntoCgroup = uint64_t{1} << 33;    // CLONE_INTO_CGROUP
  const bool clear_signal_handlers = (local_args.flags & kCloneClearSighand) != 0;
  // Like clone3_args_valid in Linux.
  if ((local_args.flags & ~(uint64_t{0xffff'ffff} | kCloneClearSighand | kCloneIntoCgroup)) != 0 ||
      (clear_signal_handlers && (local_args.flags & CLONE_SIGHAND) != 0)) {
    errno = EINVAL;
    return -1;
  }
  // endregion

  // Check for unsupported features.
  // region digitalis
  // if (local_args.set_tid != 0 || local_args.cgroup != 0) {
  if (local_args.set_tid != 0 || local_args.cgroup != 0 ||
      (local_args.flags & kCloneIntoCgroup) != 0) {
    // endregion
    TRACE("clone3: set_tid or cgroup is not supported");
    errno = ENOSYS;
    return -1;
  }

  // Combine flags and exit_signal.
  // CSIGNAL is 0xff on Linux.
  int legacy_flags = (static_cast<int>(local_args.flags) & ~0xff) |
                     (static_cast<int>(local_args.exit_signal) & 0xff);

  // Calculate guest_stack_top.
  GuestAddr guest_stack_top = 0;
  if (local_args.stack != 0) {
    guest_stack_top = local_args.stack + local_args.stack_size;
  }

  // Handle pidfd and parent_tid.
  if ((local_args.flags & CLONE_PIDFD) && (local_args.flags & CLONE_PARENT_SETTID)) {
    TRACE("clone3: both CLONE_PIDFD and CLONE_PARENT_SETTID are set, not supported");
    errno = ENOSYS;
    return -1;
  }

  GuestAddr parent_tid_arg = kNullGuestAddr;
  if (local_args.flags & CLONE_PIDFD) {
    parent_tid_arg = local_args.pidfd;
  } else if (local_args.flags & CLONE_PARENT_SETTID) {
    parent_tid_arg = local_args.parent_tid;
  }

  GuestAddr child_tid_arg = kNullGuestAddr;
  // pthread_create in glibc only sets CLONE_CHILD_CLEARTID. Without the address, the word that
  // pthread_join waits for is never cleared.
  if (local_args.flags & (CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID)) {
    child_tid_arg = local_args.child_tid;
  }

  GuestAddr tls_arg = kNullGuestAddr;
  if (local_args.flags & CLONE_SETTLS) {
    tls_arg = local_args.tls;
  }

  // region digitalis
  // return CloneGuestThread(GetCurrentGuestThread(),
  //                         legacy_flags,
  //                         guest_stack_top,
  //                         parent_tid_arg,
  //                         tls_arg,
  //                         child_tid_arg);
  return CloneCurrentGuestThread(legacy_flags,
                                 guest_stack_top,
                                 parent_tid_arg,
                                 tls_arg,
                                 child_tid_arg,
                                 clear_signal_handlers);
  // endregion
}

long RunGuestSyscall___NR_mmap(long arg_1,
                               long arg_2,
                               long arg_3,
                               long arg_4,
                               long arg_5,
                               long arg_6) {
  return std::bit_cast<long>(MmapForGuest(std::bit_cast<void*>(arg_1),    // addr
                                          std::bit_cast<size_t>(arg_2),   // length
                                          static_cast<int>(arg_3),        // prot
                                          static_cast<int>(arg_4),        // flags
                                          static_cast<int>(arg_5),        // fd
                                          static_cast<off64_t>(arg_6)));  // offset
}

long RunGuestSyscall___NR_mmap2(long arg_1,
                                long arg_2,
                                long arg_3,
                                long arg_4,
                                long arg_5,
                                long arg_6) {
  return std::bit_cast<long>(
      MmapForGuest(std::bit_cast<void*>(arg_1),                             // addr
                   std::bit_cast<size_t>(arg_2),                            // length
                   static_cast<int>(arg_3),                                 // prot
                   static_cast<int>(arg_4),                                 // flags
                   static_cast<int>(arg_5),                                 // fd
                   static_cast<off64_t>(arg_6) * config::kGuestPageSize));  // pgoffset to offset
}

long RunGuestSyscall___NR_munmap(long arg_1, long arg_2) {
  return static_cast<long>(MunmapForGuest(std::bit_cast<void*>(arg_1),     // addr
                                          std::bit_cast<size_t>(arg_2)));  // length
}

long RunGuestSyscall___NR_mprotect(long arg_1, long arg_2, long arg_3) {
  return static_cast<long>(MprotectForGuest(std::bit_cast<void*>(arg_1),   // addr
                                            std::bit_cast<size_t>(arg_2),  // length
                                            static_cast<int>(arg_3)));     // prot
}

long RunGuestSyscall___NR_mremap(long arg_1, long arg_2, long arg_3, long arg_4, long arg_5) {
  return std::bit_cast<long>(MremapForGuest(std::bit_cast<void*>(arg_1),    // old_addr
                                            std::bit_cast<size_t>(arg_2),   // old_size
                                            std::bit_cast<size_t>(arg_3),   // new_size
                                            static_cast<int>(arg_4),        // flags
                                            std::bit_cast<void*>(arg_5)));  // new_addr
}

}  // namespace berberis
