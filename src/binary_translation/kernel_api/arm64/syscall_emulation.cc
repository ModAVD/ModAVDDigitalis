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

#include <fcntl.h>  // AT_FDCWD, AT_SYMLINK_NOFOLLOW
#include <linux/futex.h>
#include <linux/sched.h>
#include <linux/seccomp.h>
#include <linux/unistd.h>
#include <sys/stat.h>
#include <sys/sysinfo.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <time.h>

#include <bit>
#include <cerrno>
#include <cstring>
#include <optional>

#include "berberis/base/config_globals.h"
#include "berberis/base/copy_user.h"
#include "berberis/base/gettid.h"
#include "berberis/base/macros.h"
#include "berberis/base/scoped_errno.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/instrument/syscall.h"
#include "berberis/kernel_api/main_executable_real_path_emulation.h"
#include "berberis/kernel_api/open_emulation.h"
#include "berberis/kernel_api/runtime_bridge.h"
#include "berberis/kernel_api/syscall_emulation_common.h"

#include "berberis/guest_os_primitives/gen_syscall_numbers.h"
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/interruptible_syscall.h"
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
#include "berberis/guest_os_primitives/store_to_guest.h"
#include "berberis/runtime_library/runtime_library.h"

#include "epoll_emulation.h"
#include "guest_types.h"

namespace berberis {

namespace {

// AArch64 uses the generic syscall ABI (asm-generic/unistd.h); these numbers are
// the arm64 guest's, NOT the host's. The host runs as x86_64, so its __NR_*
// differ — e.g. guest futex is 98 while host x86_64 __NR_futex is 202 — and must
// never be used to match guest_nr here. Named so the hot-syscall special-cases
// below read by name (mirrors kGuestO* in open_emulation.cc).
constexpr long kGuestNrPipe2 = 59;           // asm-generic __NR_pipe2
constexpr long kGuestNrFutex = 98;           // asm-generic __NR_futex
constexpr long kGuestNrClockGettime = 113;   // asm-generic __NR_clock_gettime
constexpr long kGuestNrUname = 160;          // asm-generic __NR_uname
constexpr long kGuestNrGettimeofday = 169;   // asm-generic __NR_gettimeofday
constexpr long kGuestNrSeccomp = 277;        // asm-generic __NR_seccomp

int FstatatForGuest(int dirfd, const char* path, struct stat* buf, int flags) {
  const char* real_path = nullptr;
  // For the usual stat(path), a non-link's lstat already contains the complete
  // result. Keep the path in the kernel, including on a guest EFAULT. Never
  // reuse metadata across requests or across directory descriptors.
  if (dirfd == AT_FDCWD && flags == 0 && GetMainExecutableRealPath()) {
    int result = syscall(__NR_newfstatat, dirfd, path, buf, AT_SYMLINK_NOFOLLOW);
    if (result == 0) {
      if (!S_ISLNK(buf->st_mode)) {
        return 0;
      }
      real_path = TryMatchMainExecutableLink(buf->st_dev, buf->st_ino);
    } else if (errno == ENOENT || errno == ENOTDIR) {
      return -1;
    }
    // For other failures, retry with exactly the original guest flags.
  } else if ((flags & AT_SYMLINK_NOFOLLOW) == 0) {
    real_path = TryReadLinkToMainExecutableRealPath(dirfd, path);
  }
  return syscall(__NR_newfstatat, dirfd, real_path ? real_path : path, buf, flags);
}

long RunGuestSyscall___NR_execveat(long arg_1, long arg_2, long arg_3, long arg_4, long arg_5) {
  UNUSED(arg_1, arg_2, arg_3, arg_4, arg_5);
  TRACE("unimplemented syscall __NR_execveat");
  errno = ENOSYS;
  return -1;
}

// sys_fadvise64 has a different entry-point symbol name between arm64 and x86_64.
#ifdef __x86_64__
long RunGuestSyscall___NR_fadvise64(long arg_1, long arg_2, long arg_3, long arg_4) {
  // on 64-bit architectures, sys_fadvise64 and sys_fadvise64_64 are equal.
  return syscall(__NR_fadvise64, arg_1, arg_2, arg_3, arg_4);
}
#endif

// ioctl translation
//
// Both arm64 and x86_64 use the asm-generic ioctl encoding
// (<asm-generic/ioctl.h>) -- bionic's kernel-headers include
// <asm-generic/ioctl.h> from asm-arm64/asm/ioctl.h and asm-x86/asm/ioctl.h
// alike. The 32-bit cmd layout is:
//
//   bits [31:30] dir | [29:16] size | [15:8] type | [7:0] nr
//
// Both architectures are LP64 (`long` = 8 bytes, pointer = 8 bytes, alignof
// identical), so for ioctls whose payload struct contains only fixed-width
// integers, __u64, pointers, or `long`, the encoded size -- and therefore the
// full cmd -- is bitwise-identical between arm64 and x86_64. This covers every
// Android ioctl family currently exercised by the sample suite and by the
// prebuilt third-party APKs we test against: ASHMEM, binder, fbdev, evdev,
// tty, DRM, V4L2, ION, gralloc, sndcontrol, uhid, etc.
//
// The hook below decodes the cmd into (dir, size, type, nr) so a future
// per-family conversion can be inserted if a struct ever turns up whose
// layout actually differs (none today). For now every cmd is passed through
// unmodified after a structured TRACE.
namespace {

constexpr struct {
  uint8_t type;
  const char* family;
} kKnownIoctlFamilies[] = {
    {0x77, "ashmem"},     // <linux/ashmem.h>           __ASHMEMIOC = 0x77
    {'b', "binder"},      // <linux/android/binder.h>
    {'F', "fbdev"},       // <linux/fb.h>
    {'E', "evdev"},       // <linux/input.h>
    {'T', "tty"},         // <asm-generic/ioctls.h>
    {'d', "drm"},         // <drm/drm.h>
    {'V', "v4l2"},        // <linux/videodev2.h>
    {'I', "ion-iio"},     // <linux/ion.h>, <linux/iio/...>
    {0xF7, "uhid"},       // <linux/uhid.h>
    {'M', "sndcontrol"},  // <sound/asound.h>
    {'U', "sndtimer"},    // <sound/asound.h>           SNDRV_TIMER_*
    {'A', "sndpcm"},      // <sound/asound.h>           SNDRV_PCM_*
    {0x12, "blkdev"},     // <linux/fs.h>               BLK*
};

const char* IoctlFamilyName(uint8_t type) {
  for (const auto& entry : kKnownIoctlFamilies) {
    if (entry.type == type) return entry.family;
  }
  return "unknown";
}

}  // namespace

long RunGuestSyscall___NR_ioctl(InterruptibleSyscall& syscall,
                                long arg_1,
                                long arg_2,
                                long arg_3) {
  const unsigned long cmd = static_cast<unsigned long>(arg_2);
  const unsigned int dir = (cmd >> 30) & 0x3u;        // _IOC_DIR
  const unsigned int size = (cmd >> 16) & 0x3FFFu;    // _IOC_SIZE (14 bits)
  const unsigned int type = (cmd >> 8) & 0xFFu;       // _IOC_TYPE
  const unsigned int nr = cmd & 0xFFu;                // _IOC_NR
  TRACE(
      "ioctl fd=%ld cmd=0x%lx dir=%u type=0x%02x(%s) nr=0x%02x size=%u"
      " -- arm64/x86_64 LP64 cmd identical, passing through",
      arg_1, cmd, dir, type, IoctlFamilyName(static_cast<uint8_t>(type)), nr,
      size);
  return syscall(__NR_ioctl, arg_1, arg_2, arg_3);
}

long RunGuestSyscall___NR_newfstatat(long arg_1, long arg_2, long arg_3, long arg_4) {
  struct stat host_stat;
  int result = FstatatForGuest(static_cast<int>(arg_1),       // dirfd
                               std::bit_cast<const char*>(arg_2),  // path
                               &host_stat,
                               static_cast<int>(arg_4));  // flags
  if (result != -1) {
    return ConvertHostStatToGuestArch(host_stat, std::bit_cast<GuestAddr>(arg_3));
  }
  return result;
}

long RunGuestSyscall___NR_openat2(InterruptibleSyscall& syscall,
                                  long arg_1,
                                  long arg_2,
                                  long arg_3,
                                  long arg_4) {
  constexpr long kNrOpenat2 = 437;       // The same on x86_64.
  constexpr size_t kMinHowSize = 24;     // OPEN_HOW_SIZE_VER0
  constexpr size_t kMaxHowSize = 4096;   // The kernel refuses more than a page.
  const size_t size = static_cast<size_t>(arg_4);
  if (size < kMinHowSize) {
    errno = EINVAL;
    return -1;
  }
  if (size > kMaxHowSize) {
    errno = E2BIG;
    return -1;
  }
  // Change the flags in a copy. The kernel checks everything else, including
  // the bytes behind the part of the structure that it knows.
  alignas(uint64_t) uint8_t how[kMaxHowSize];
  const iovec local{how, size};
  const iovec remote{std::bit_cast<void*>(arg_3), size};
  const ssize_t copied = process_vm_readv(GettidSyscall(), &local, 1, &remote, 1, 0);
  if (copied != static_cast<ssize_t>(size)) {
    if (copied >= 0) errno = EFAULT;
    return -1;
  }
  uint64_t flags;  // The first field.
  memcpy(&flags, how, sizeof(flags));
  // The upper half has no flags, and the kernel refuses any bit in it.
  flags = (flags & ~uint64_t{0xffff'ffff}) |
          static_cast<uint32_t>(ToHostOpenFlags(static_cast<int>(flags)));
  memcpy(how, &flags, sizeof(flags));
  return syscall(kNrOpenat2, arg_1, arg_2, std::bit_cast<long>(&how[0]), arg_4);
}

// The system calls of the guest. A member named syscall, and functions for what may block in spite
// of having an emulation, take precedence within the generated table. So everything that may wait
// there is an InterruptibleSyscall. What else runs is quick, or waits for something other than a
// signal.
struct GuestSyscallTable {
  InterruptibleSyscall syscall;

  long RunGuestSyscall___NR_epoll_pwait(long arg_1,
                                        long arg_2,
                                        long arg_3,
                                        long arg_4,
                                        long arg_5,
                                        long arg_6) {
    return berberis::RunGuestSyscall___NR_epoll_pwait(
        syscall, arg_1, arg_2, arg_3, arg_4, arg_5, arg_6);
  }

  long RunGuestSyscall___NR_fcntl(long arg_1, long arg_2, long arg_3) {
    // struct flock is the same, see GuestFcntlArch.
    const int cmd = static_cast<int>(arg_2);
    if (cmd == F_SETLKW || cmd == F_OFD_SETLKW) {
      return syscall(__NR_fcntl, arg_1, arg_2, arg_3);
    }
    return GuestFcntl(arg_1, arg_2, arg_3);
  }

  long RunGuestSyscall___NR_ioctl(long arg_1, long arg_2, long arg_3) {
    return berberis::RunGuestSyscall___NR_ioctl(syscall, arg_1, arg_2, arg_3);
  }

  long RunGuestSyscall___NR_openat(long arg_1, long arg_2, long arg_3, long arg_4) {
    return OpenatForGuest(syscall,
                          static_cast<int>(arg_1),            // dirfd
                          std::bit_cast<const char*>(arg_2),  // path
                          static_cast<int>(arg_3),            // flags
                          static_cast<mode_t>(arg_4));        // mode
  }

  long RunGuestSyscall___NR_openat2(long arg_1, long arg_2, long arg_3, long arg_4) {
    return berberis::RunGuestSyscall___NR_openat2(syscall, arg_1, arg_2, arg_3, arg_4);
  }

// RunGuestSyscallImpl.
// ARM64 uses the same generic Linux syscall table as RISC-V.
// The syscall numbers are identical, so we reuse the same translation table.
#if defined(__x86_64__)
#include "gen_syscall_emulation_arm64_to_x86_64-inl.h"
#else
#error "Unsupported host arch"
#endif
};

// These need the thread as it is, or never come back. Signals that arrive meanwhile run their
// handler within them.
bool NeedsSignalsDelivered(long guest_nr) {
  switch (guest_nr) {
    case GUEST_NR_clone:
    case GUEST_NR_clone3:
    case GUEST_NR_execve:
    case GUEST_NR_execveat:
    case GUEST_NR_exit:
      return true;
    default:
      return false;
  }
}

// futex BSS workaround
// Bionic's pthread_mutex uses 16-bit atomics for the state field (offset 0-1),
// leaving the adjacent __pad field (offset 2-3) untouched. When __futex_wait_ex
// passes the 16-bit state as the expected 32-bit value, it assumes __pad is zero.
// However, if the mutex is in a .bss section whose partial page wasn't zeroed by
// the guest linker's memset (e.g., file data left behind), the __pad bytes contain
// garbage, causing the kernel's 32-bit comparison to fail (EAGAIN) and the thread
// to spin instead of sleeping.
//
// Fix: after such an EAGAIN of FUTEX_WAIT/FUTEX_WAIT_BITSET, if the lower 16 bits
// of the expected value match the actual 32-bit word but the upper 16 bits differ
// (expected has upper=0, actual has upper=garbage), wait once more with the actual
// value so the kernel comparison succeeds and the thread properly sleeps.
//
// Only after EAGAIN: the kernel has read the word then, so it can be read here.
// For a bad address the kernel has returned EFAULT already.
long RetryFutexWait(GuestSyscallTable& table, const ThreadState* state) {
  const int op = static_cast<int>(state->cpu.x[1]) & FUTEX_CMD_MASK;
  if (op != FUTEX_WAIT && op != FUTEX_WAIT_BITSET) {
    return -1;
  }
  const uint32_t actual = *reinterpret_cast<const volatile uint32_t*>(state->cpu.x[0]);
  const uint32_t expected = static_cast<uint32_t>(state->cpu.x[2]);
  if ((actual & 0xFFFF) != (expected & 0xFFFF) || (expected >> 16) != 0 || (actual >> 16) == 0) {
    return -1;
  }
  return table.RunGuestSyscallImpl(kGuestNrFutex,
                                   state->cpu.x[0],
                                   state->cpu.x[1],
                                   static_cast<long>(static_cast<int32_t>(actual)),
                                   state->cpu.x[3],
                                   state->cpu.x[4],
                                   state->cpu.x[5]);
}

}  // namespace

void RunGuestSyscall(ThreadState* state) {
  // Keep delivery pending through the SVC so both the interpreter and generated code publish the
  // result in x0 and advance the PC before the handler sees the guest frame. The handler then runs
  // in the dispatcher and not on top of this function, which it may never return to. What may block
  // is an InterruptibleSyscall, so that the thread gets there at once.
  std::optional<ScopedPendingSignalsDisabler> disabler;
  const auto nr = state->cpu.x[8];
  if (nr == GUEST_NR_rt_sigreturn) {
    // It replaces the whole guest state, and the caller will still set the PC.
    state->thread->RequestSigreturn();
    return;
  }
  if (ArePendingSignalsPresent(*state)) {
    // It has arrived before the system call. The handler runs before it, too: the guest may be
    // about to block the signal, or to change its action.
    state->thread->RequestSyscallRestart();
    return;
  }
  if (NeedsSignalsDelivered(nr)) {
    disabler.emplace(state->thread);
  }
  ScopedErrno scoped_errno;
  FencePendingStlr(state);
  // As the ERET of the kernel does.
  state->cpu.reservation_address = 0;

  // ARM64 Linux takes arguments in x0-x5 and syscall number in x8.
  long guest_nr = state->cpu.x[8];

  if (kInstrumentSyscalls) {
    OnSyscall(state, guest_nr);
  }

  // vDSO fast path for the hottest time syscalls.
  // RunGuestSyscallImpl forwards via glibc syscall(), which always traps into
  // the kernel; the libc clock_gettime()/gettimeofday() wrappers instead read
  // the host vDSO and avoid kernel entry (measured ~365ns -> ~70ns per call, a
  // 5x win on a clock_gettime-bound loop). We call the wrapper into a host-local
  // buffer (so the vDSO never dereferences a guest pointer) and then copy the
  // result into guest memory. The arm64 and x86_64 timespec
  // and timeval layouts are identical under LP64. A null/absent guest pointer falls
  // through to the normal kernel path, which returns EFAULT rather than crashing.
  if (guest_nr == kGuestNrClockGettime && state->cpu.x[1] != 0) {
    struct timespec ts;
    int r = clock_gettime(static_cast<clockid_t>(state->cpu.x[0]), &ts);
    if (r == 0) {
      static_assert(sizeof(ts) == 16 && sizeof(ts.tv_sec) == 8 && sizeof(ts.tv_nsec) == 8);
      state->cpu.x[0] = berberis_StorePairToGuest(
                            ToHostAddr<void>(state->cpu.x[1]), ts.tv_sec, ts.tv_nsec)
                            ? 0
                            : -EFAULT;
    } else {
      state->cpu.x[0] = -errno;
    }
    if (kInstrumentSyscalls) {
      OnSyscallReturn(state, guest_nr);
    }
    return;
  }
  if (guest_nr == kGuestNrGettimeofday && state->cpu.x[0] != 0) {
    struct timeval tv;
    struct timezone tz;
    int r = gettimeofday(&tv, &tz);
    if (r == 0) {
      static_assert(sizeof(tv) == 16 && sizeof(tv.tv_sec) == 8 && sizeof(tv.tv_usec) == 8);
      static_assert(sizeof(tz) == 8);
      const bool stored =
          berberis_StorePairToGuest(
              ToHostAddr<void>(state->cpu.x[0]), tv.tv_sec, tv.tv_usec) &&
          (state->cpu.x[1] == 0 || berberis_StoreWordToGuest(ToHostAddr<void>(state->cpu.x[1]),
                                                             std::bit_cast<uint64_t>(tz)));
      state->cpu.x[0] = stored ? 0 : -EFAULT;
    } else {
      state->cpu.x[0] = -errno;
    }
    if (kInstrumentSyscalls) {
      OnSyscallReturn(state, guest_nr);
    }
    return;
  }

  // uname: present an arm64 machine to the guest.
  // The host kernel reports machine="x86_64" (and the host kernel release), which
  // is incorrect for a guest that believes it is running on arm64 - cpuinfo is
  // already redirected to an arm64 description, so uname must agree. Anti-emulator
  // / anti-translation native code (e.g. obfuscated device-id SDKs) treats a
  // "x86_64" machine string from an arm64 process as a translation signal. The
  // other utsname fields describe the shared kernel accurately and pass through.
  // utsname is char[]-only and laid out identically for arm64/x86_64 under LP64.
  if (guest_nr == kGuestNrUname && state->cpu.x[0] != 0) {
    struct utsname uts;
    int r = uname(&uts);
    if (r == 0) {
      strncpy(uts.machine, "aarch64", sizeof(uts.machine) - 1);
      uts.machine[sizeof(uts.machine) - 1] = '\0';
      const bool copied = CopyToUser(ToHostAddr<void>(state->cpu.x[0]), &uts, sizeof(uts));
      state->cpu.x[0] = copied ? 0 : -errno;
    } else {
      state->cpu.x[0] = -errno;
    }
    if (kInstrumentSyscalls) {
      OnSyscallReturn(state, guest_nr);
    }
    return;
  }

  // seccomp filter neutering
  // Guests that harden themselves with their own seccomp policy (Chromium and
  // Gecko install one in every renderer/GPU process) call seccomp() with a
  // seccomp-bpf program built for the GUEST ABI: its architecture gate compares
  // seccomp_data.arch against AUDIT_ARCH_AARCH64 and its per-syscall checks use
  // AArch64 syscall numbers. Under translation the process actually executes as
  // x86_64 and Berberis issues HOST x86_64 syscalls, so the filter never matches
  // the running architecture -- the first post-install syscall trips
  // SECCOMP_RET_TRAP/KILL and the kernel raises SIGSYS, killing the process. That
  // is exactly what kills every Chromium renderer at launch (Chromium reports
  // termination status 6 / LAUNCH_FAILED), leaving the browser UI process alive
  // but unable to render any page. A guest filter also cannot meaningfully
  // confine the host under translation, because it would govern the translator's
  // own host syscalls (the b/110423578 caveat the prctl path already notes). So
  // do NOT install a guest seccomp filter: report success to the guest while
  // leaving the process unfiltered. The host zygote's native x86_64 seccomp
  // policy still confines the app, so the OS sandbox is unchanged; only the
  // guest's redundant, non-functional extra layer is dropped.
  //
  // SECCOMP_SET_MODE_STRICT (which permits only read/write/exit/sigreturn) would
  // likewise instantly SIGSYS the translator, so it is neutered too. The query
  // operations (SECCOMP_GET_ACTION_AVAIL / SECCOMP_GET_NOTIF_SIZES) install
  // nothing and fall through to the host.
  if (guest_nr == kGuestNrSeccomp) {
    unsigned int operation = static_cast<unsigned int>(state->cpu.x[0]);
    if (operation == SECCOMP_SET_MODE_FILTER || operation == SECCOMP_SET_MODE_STRICT) {
      TRACE(
          "ignoring guest seccomp(operation=%u) under translation: a guest BPF "
          "filter targets the AArch64 ABI and would SIGSYS the x86_64 host",
          operation);
      state->cpu.x[0] = 0;
      if (kInstrumentSyscalls) {
        OnSyscallReturn(state, guest_nr);
      }
      return;
    }
  }

  // ARM64 swaps O_DIRECT and O_DIRECTORY. Translate both directions so
  // pipe2 still rejects O_DIRECTORY, and leave unknown bits for the kernel.
  long arg2 = state->cpu.x[1];
  if (guest_nr == kGuestNrPipe2) {
    arg2 = ToHostOpenFlags(static_cast<int>(arg2));
  }
  GuestSyscallTable table{InterruptibleSyscall(state)};
  long result = table.RunGuestSyscallImpl(guest_nr,
                                          state->cpu.x[0],
                                          arg2,
                                          state->cpu.x[2],
                                          state->cpu.x[3],
                                          state->cpu.x[4],
                                          state->cpu.x[5]);
  if (result == -1 && errno == EAGAIN && guest_nr == kGuestNrFutex) {
    result = RetryFutexWait(table, state);
  }
  if (table.syscall.needs_restart()) {
    state->thread->RequestSyscallRestart();
    return;
  }
  if (result == -1) {
    state->cpu.x[0] = -errno;
  } else {
    state->cpu.x[0] = result;
  }

  if (kInstrumentSyscalls) {
    OnSyscallReturn(state, guest_nr);
  }
}

}  // namespace berberis
