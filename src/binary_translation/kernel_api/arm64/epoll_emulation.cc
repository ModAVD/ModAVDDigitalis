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

#include "epoll_emulation.h"

#include <linux/unistd.h>
#include <sys/epoll.h>
#include <sys/uio.h>
#include <unistd.h>

#include <bit>
#include <cerrno>
#include <cstddef>
#include <cstring>

#include "berberis/base/bit_util.h"
#include "berberis/base/gettid.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/interruptible_syscall.h"
#include "berberis/guest_os_primitives/store_to_guest.h"

#include "guest_types.h"

namespace berberis {

namespace {

// Note that we are doing somewhat dangerous operation here. We are converting array of epoll_event
// structs into array of Guest_epoll_event structs in place. This works because Guest_epoll_event
// is larger than epoll_event but contain the same data types, only alignment differs.
//
// So the end of the guest's array may be behind what the kernel could write. Returns the number of
// events before the first that the guest cannot have, like ep_send_events in Linux.
int ConvertHostEPollEventArrayToGuestInPlace(Guest_epoll_event* guest_events, int count) {
  static_assert(sizeof(Guest_epoll_event) == 16 && offsetof(Guest_epoll_event, data) == 8);
  auto host_events = reinterpret_cast<const epoll_event*>(guest_events);
  int num_converted = count;

  // From the last to the first, and each one read before it is stored: then a guest event only
  // overwrites host events that are converted already.
  while (count-- > 0) {
    epoll_event event;
    memcpy(&event, &host_events[count], sizeof(event));
    if (!berberis_StorePairToGuest(&guest_events[count], event.events, event.data.u64)) {
      num_converted = count;
    }
  }
  return num_converted;
}

}  // namespace

long RunGuestSyscall___NR_epoll_ctl(long arg_1, long arg_2, long arg_3, long arg_4) {
  if (arg_4 == 0 || static_cast<int>(arg_2) == EPOLL_CTL_DEL) {
    return syscall(__NR_epoll_ctl, arg_1, arg_2, arg_3, nullptr);
  }

  // Copy the guest layout before packing it for x86. A guest pointer can
  // straddle an unreadable page even if the first field is accessible.
  Guest_epoll_event guest_event;
  const iovec local{&guest_event, sizeof(guest_event)};
  const iovec remote{std::bit_cast<void*>(arg_4), sizeof(guest_event)};
  const ssize_t copied = process_vm_readv(GettidSyscall(), &local, 1, &remote, 1, 0);
  if (copied != sizeof(guest_event)) {
    if (copied >= 0) errno = EFAULT;
    return -1;
  }
  epoll_event host_event;
  host_event.events = guest_event.events;
  host_event.data.u64 = guest_event.data;
  return syscall(__NR_epoll_ctl, arg_1, arg_2, arg_3, &host_event);
}

long RunGuestSyscall___NR_epoll_pwait(InterruptibleSyscall& syscall,
                                      long arg_1,
                                      long arg_2,
                                      long arg_3,
                                      long arg_4,
                                      long arg_5,
                                      long arg_6) {
  long res = syscall(__NR_epoll_pwait, arg_1, arg_2, arg_3, arg_4, arg_5, arg_6);
  if (res > 0) {
    res = ConvertHostEPollEventArrayToGuestInPlace(std::bit_cast<Guest_epoll_event*>(arg_2),
                                                   static_cast<int>(res));
    if (res == 0) {
      errno = EFAULT;
      return -1;
    }
  }
  return res;
}

long RunGuestSyscall___NR_epoll_pwait2(long, long, long, long, long, long) {
  TRACE("unsupported syscall __NR_epoll_pwait2");
  errno = ENOSYS;
  return -1;
}

}  // namespace berberis
