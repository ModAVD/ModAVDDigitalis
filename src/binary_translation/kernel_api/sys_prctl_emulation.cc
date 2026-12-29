/*
 * Copyright (C) 2018 The Android Open Source Project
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

#include "berberis/kernel_api/sys_prctl_emulation.h"

#include <linux/filter.h>
#include <linux/prctl.h>
#include <linux/seccomp.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstddef>

#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/gettid.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/syscall_numbers.h"
// region digitalis
#include "berberis/runtime_primitives/optimizer_thread.h"
// endregion

namespace berberis {

namespace {

// Lets the kernel read guest memory, so that a bad pointer is an error and not a fault.
bool CopyFromGuest(void* to, const void* from, size_t size) {
  const iovec local{to, size};
  const iovec remote{const_cast<void*>(from), size};
  return process_vm_readv(GettidSyscall(), &local, 1, &remote, 1, 0) == static_cast<ssize_t>(size);
}

}  // namespace

int PrctlForGuest(int option,
                  unsigned long arg2,
                  unsigned long arg3,
                  unsigned long arg4,
                  unsigned long arg5) {
  if (option == PR_SET_SECCOMP && arg2 == SECCOMP_MODE_FILTER) {
    struct sock_fprog prog;
    if (!CopyFromGuest(&prog, std::bit_cast<const void*>(arg3), sizeof(prog))) {
      errno = EFAULT;
      return -1;
    }
    // Avoid malloc: a guest signal handler may run right here and need its lock.
    Arena arena;
    ArenaVector<struct sock_filter> filters(&arena);
    const bool valid_length = prog.len > 0 && prog.len <= BPF_MAXINSNS;
    if (valid_length) {
      filters.resize(prog.len);
    }
    if (!valid_length ||
        !CopyFromGuest(filters.data(), prog.filter, prog.len * sizeof(struct sock_filter))) {
      // Nothing gets installed. The kernel knows which error comes first.
      return prctl(option, arg2, &prog, arg4, arg5);
    }
    // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
    // As for seccomp() in arm64/syscall_emulation.cc, which has the reasons: report success and
    // install nothing. The filter is for AArch64. It would refuse the first system call of the
    // translator, which the kernel sees as an x86-64 process, and so end the program.
    TRACE("ignoring guest prctl(PR_SET_SECCOMP) filter with %d instructions", prog.len);
    return 0;
#else
    // endregion
    for (struct sock_filter& filter : filters) {
      if (BPF_CLASS(filter.code) != BPF_JMP) {
        continue;
      }
      // TODO(b/110423578): Even if we block host syscall this may not block
      // emulated guest syscall.
      int guest_nr = filter.k;
      int host_nr = ToHostSyscallNumber(guest_nr);
      if (host_nr == int{-1}) {
        TRACE_AND_ALOGE("Unsupported guest syscall number in PR_SET_SECCOMP: %d", guest_nr);
        TRACE_AND_ALOGE("Running prctl with invalid (-1) host syscall number...");
      }
      filter.k = host_nr;
    }
    // region digitalis
    OptimizerThread::GetInstance()->Disable();
    // endregion
    prog.filter = filters.data();
    return prctl(option, arg2, &prog, arg4, arg5);
    // region digitalis
#endif
    // endregion
  }

  return prctl(option, arg2, arg3, arg4, arg5);
}

}  // namespace berberis
