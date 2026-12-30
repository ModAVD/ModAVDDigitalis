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

#ifndef BERBERIS_BASE_COPY_USER_H_
#define BERBERIS_BASE_COPY_USER_H_

#include <sys/types.h>
#include <sys/uio.h>

#include <cerrno>
#include <cstddef>

#include "berberis/base/gettid.h"

namespace berberis {

// Like the functions of the kernel with these names, for an address that the guest has passed to a
// system call. The kernel does the copy, so a bad address is no signal, but false and EFAULT in
// errno. That takes two system calls: do not use it where the guest calls often.
inline bool CopyFromUser(void* to, const void* from, size_t size) {
  const iovec local{to, size};
  const iovec remote{const_cast<void*>(from), size};
  const ssize_t copied = process_vm_readv(GettidSyscall(), &local, 1, &remote, 1, 0);
  if (copied == static_cast<ssize_t>(size)) {
    return true;
  }
  if (copied >= 0) {
    errno = EFAULT;
  }
  return false;
}

inline bool CopyToUser(void* to, const void* from, size_t size) {
  const iovec local{const_cast<void*>(from), size};
  const iovec remote{to, size};
  const ssize_t copied = process_vm_writev(GettidSyscall(), &local, 1, &remote, 1, 0);
  if (copied == static_cast<ssize_t>(size)) {
    return true;
  }
  if (copied >= 0) {
    errno = EFAULT;
  }
  return false;
}

}  // namespace berberis

#endif  // BERBERIS_BASE_COPY_USER_H_
