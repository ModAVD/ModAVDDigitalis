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

#include <fcntl.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <tuple>

#include "berberis/base/gettid.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/kernel_api/fcntl_emulation.h"
#include "berberis/kernel_api/sys_ptrace_emulation.h"

#include "arm64/guest_types.h"

namespace berberis {

std::tuple<bool, int> GuestFcntlArch(int fd, int cmd, long arg) {
  // ARM64 and x86_64 use the same OFD commands and LP64 flock layout.
  // Keep the pointer in the kernel for GETLK writeback and EFAULT.
  static_assert(F_OFD_GETLK == 36 && F_OFD_SETLK == 37 && F_OFD_SETLKW == 38);
  static_assert(sizeof(struct flock) == 32 && offsetof(struct flock, l_start) == 8 &&
                offsetof(struct flock, l_len) == 16 && offsetof(struct flock, l_pid) == 24);
  switch (cmd) {
    case F_OFD_GETLK:
    case F_OFD_SETLK:
    case F_OFD_SETLKW:
      return {true, static_cast<int>(syscall(__NR_fcntl, fd, cmd, arg))};
    default:
      return {false, -1};
  }
}

std::tuple<bool, int> PtraceForGuestArch(int, pid_t, void*, void*) {
  return {false, -1};
}

int ConvertHostStatToGuestArch(const struct stat& host_stat, GuestAddr guest_addr) {
  Guest_stat guest_stat{};
  guest_stat.st_dev = host_stat.st_dev;
  guest_stat.st_ino = host_stat.st_ino;
  guest_stat.st_mode = host_stat.st_mode;
  guest_stat.st_nlink = host_stat.st_nlink;
  guest_stat.st_uid = host_stat.st_uid;
  guest_stat.st_gid = host_stat.st_gid;
  guest_stat.st_rdev = host_stat.st_rdev;
  guest_stat.st_size = host_stat.st_size;
  guest_stat.st_blksize = host_stat.st_blksize;
  guest_stat.st_blocks = host_stat.st_blocks;
  guest_stat.st_atim = host_stat.st_atim;
  guest_stat.st_mtim = host_stat.st_mtim;
  guest_stat.st_ctim = host_stat.st_ctim;

  // The host stat is larger and cannot be written to the guest buffer.
  // Have the kernel perform just the final copy to the guest in this process.
  const iovec local{&guest_stat, sizeof(guest_stat)};
  const iovec remote{ToHostAddr<void>(guest_addr), sizeof(guest_stat)};
  const ssize_t copied = process_vm_writev(GettidSyscall(), &local, 1, &remote, 1, 0);
  if (copied != sizeof(guest_stat)) {
    if (copied >= 0) errno = EFAULT;
    return -1;
  }
  return 0;
}

}  // namespace berberis
