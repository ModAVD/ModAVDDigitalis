// SPDX-License-Identifier: Apache-2.0
// Compare guest file lookups with the host for the same temporary tree.

#include "gtest/gtest.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/ptrace.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/time.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/utsname.h>
#include <time.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>

#include "berberis/base/config_globals.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_os_primitives/store_to_guest.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/kernel_api/run_guest_syscall.h"
#include "berberis/runtime/berberis.h"
#include "guest_types.h"

namespace berberis {
namespace {

constexpr uint64_t kGuestOpenat = 56;
constexpr uint64_t kGuestNewfstatat = 79;

class Arm64FileLookupTest : public ::testing::Test {
 protected:
  void SetUp() override {
    thread_.reset(GuestThread::CreateForTest(&state_));
    ASSERT_NE(thread_.get(), nullptr);
    state_.thread = thread_.get();
    std::string pattern = ::testing::TempDir() + "/guest-lookup-XXXXXX";
    ASSERT_NE(mkdtemp(pattern.data()), nullptr);
    root_ = pattern;
    regular_ = root_ + "/file";
    link_ = root_ + "/link";
    directory_ = open(root_.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC);
    ASSERT_GE(directory_, 0);
    int file = open(regular_.c_str(), O_RDWR | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    ASSERT_GE(file, 0);
    ASSERT_EQ(close(file), 0);
    ASSERT_EQ(symlink("file", link_.c_str()), 0);
  }

  void TearDown() override {
    *GetMainExecutableRealPathPointer() = saved_;
    if (directory_ >= 0) {
      close(directory_);
    }
    if (!root_.empty()) {
      unlink(link_.c_str());
      if (unlink(regular_.c_str()) != 0 && errno == EISDIR) {
        rmdir(regular_.c_str());
      }
      rmdir(root_.c_str());
    }
  }

  long Invoke(uint64_t nr, int dirfd, const char* path, uint64_t arg, int flags) {
    state_.cpu.x[8] = nr;
    state_.cpu.x[0] = dirfd;
    state_.cpu.x[1] = reinterpret_cast<uint64_t>(path);
    state_.cpu.x[2] = arg;
    state_.cpu.x[3] = flags;
    state_.cpu.x[4] = 0;
    state_.cpu.x[5] = 0;
    RunGuestSyscall(&state_);
    return static_cast<int64_t>(state_.cpu.x[0]);
  }

  void CheckStat(int dirfd, const std::string& name, int flags, const char* reference = nullptr) {
    struct stat expected = {};
    int rc = fstatat(dirfd, reference ? reference : name.c_str(), &expected, flags);
    int err = errno;
    Guest_stat observed{};
    observed.st_size = -77;
    long result =
        Invoke(kGuestNewfstatat, dirfd, name.c_str(), reinterpret_cast<uint64_t>(&observed), flags);
    ASSERT_EQ(result, rc ? -err : 0) << name;
    if (rc != 0) {
      EXPECT_EQ(observed.st_size, -77);
      return;
    }
    EXPECT_EQ(observed.st_dev, expected.st_dev);
    EXPECT_EQ(observed.st_ino, expected.st_ino);
    EXPECT_EQ(observed.st_mode, expected.st_mode);
    EXPECT_EQ(observed.st_size, expected.st_size);
  }

  void CheckOpen(int dirfd, const std::string& name, const char* reference = nullptr) {
    int expected = openat(dirfd, reference ? reference : name.c_str(), O_RDONLY);
    int err = errno;
    long actual = Invoke(kGuestOpenat, dirfd, name.c_str(), O_RDONLY, 0);
    if (expected < 0) {
      EXPECT_EQ(actual, -err);
      if (actual >= 0) {
        close(actual);
      }
      return;
    }
    struct stat a = {}, b = {};
    EXPECT_EQ(fstat(expected, &a), 0);
    close(expected);
    ASSERT_GE(actual, 0);
    EXPECT_EQ(fstat(actual, &b), 0);
    close(actual);
    EXPECT_EQ(a.st_dev, b.st_dev);
    EXPECT_EQ(a.st_ino, b.st_ino);
  }

  const char* saved_ = GetMainExecutableRealPath();
  int directory_ = -1;
  std::string root_, regular_, link_;
  ThreadState state_{};
  std::unique_ptr<GuestThread, decltype(&GuestThread::Destroy)> thread_{nullptr,
                                                                        GuestThread::Destroy};
};

// Whether libc++.so is a linker script must not be asked of a FIFO: that waits for a writer.
TEST_F(Arm64FileLookupTest, FifoNamedLikeLibcxx) {
  const std::string fifo = root_ + "/libc++.so";
  ASSERT_EQ(mkfifo(fifo.c_str(), 0600), 0);
  auto run = [&] {
    signal(SIGALRM, SIG_DFL);  // InitBerberis ignores it.
    alarm(30);
    const long fd = Invoke(kGuestOpenat, AT_FDCWD, fifo.c_str(), O_RDONLY | O_NONBLOCK, 0);
    struct stat opened = {};
    _exit(fd >= 0 && fstat(fd, &opened) == 0 && S_ISFIFO(opened.st_mode) ? 0 : 1);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
  EXPECT_EQ(unlink(fifo.c_str()), 0);
}

TEST_F(Arm64FileLookupTest, GuestBuffersAtPageBoundary) {
  // As in Arm64BadPointerTest, for the stat buffers.
  InitBerberis();
  ASSERT_NE(GetCurrentGuestThread(), nullptr);
  ASSERT_TRUE(GuestFaultsAreRecoverable());
  const size_t page = getpagesize();
  void* mapping = mmap(nullptr, page * 2, PROT_READ | PROT_WRITE,
                       MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(mapping, MAP_FAILED);
  auto* end = static_cast<char*>(mapping) + page;
  ASSERT_EQ(mprotect(end, page, PROT_NONE), 0);

  // Reading names must stop at NUL and never fault in a host string helper.
  end[-2] = '.';
  end[-1] = '\0';
  long fd = Invoke(kGuestOpenat, directory_, end - 2, O_RDONLY, 0);
  EXPECT_GE(fd, 0);
  if (fd >= 0) EXPECT_EQ(close(fd), 0);
  end[-1] = '.';
  EXPECT_EQ(Invoke(kGuestOpenat, directory_, end - 2, O_RDONLY, 0), -EFAULT);
  EXPECT_EQ(Invoke(kGuestOpenat, directory_, end, O_RDONLY, 0), -EFAULT);

  constexpr uint64_t kGuestFstat = 80;
  char* complete = end - sizeof(Guest_stat);
  EXPECT_EQ(Invoke(kGuestFstat, directory_, complete, 0, 0), 0);
  EXPECT_TRUE(S_ISDIR(reinterpret_cast<Guest_stat*>(complete)->st_mode));
  EXPECT_EQ(Invoke(kGuestFstat, directory_, complete + 1, 0, 0), -EFAULT);
  EXPECT_EQ(Invoke(kGuestFstat, -1, end, 0, 0), -EBADF);
  EXPECT_EQ(Invoke(kGuestNewfstatat, directory_, "file",
                   reinterpret_cast<uint64_t>(complete + 1), 0), -EFAULT);
  EXPECT_EQ(Invoke(kGuestNewfstatat, directory_, "absent",
                   reinterpret_cast<uint64_t>(end), 0), -ENOENT);

  // ADD needs the entire event. DEL ignores it, so an invalid descriptor wins.
  auto epoll_ctl_guest = [&](int op, void* event) {
    state_.cpu.x[8] = 21;
    state_.cpu.x[0] = -1;
    state_.cpu.x[1] = op;
    state_.cpu.x[2] = directory_;
    state_.cpu.x[3] = reinterpret_cast<uint64_t>(event);
    RunGuestSyscall(&state_);
    return static_cast<int64_t>(state_.cpu.x[0]);
  };
  EXPECT_EQ(epoll_ctl_guest(EPOLL_CTL_ADD, end - sizeof(Guest_epoll_event)), -EBADF);
  EXPECT_EQ(epoll_ctl_guest(EPOLL_CTL_ADD, end - 8), -EFAULT);
  EXPECT_EQ(epoll_ctl_guest(EPOLL_CTL_MOD, end), -EFAULT);
  EXPECT_EQ(epoll_ctl_guest(EPOLL_CTL_DEL, end), -EBADF);
  EXPECT_EQ(munmap(mapping, page * 2), 0);
}

// For system calls that the translator does itself. Nothing from end() on can be accessed.
class Arm64BadPointerTest : public ::testing::Test {
 protected:
  void SetUp() override {
    // Some results are stored directly, and HandleHostSignal finds out that the guest cannot have
    // them.
    InitBerberis();
    // Some calls copy directly only on a thread that is already attached.
    ASSERT_NE(GetCurrentGuestThread(), nullptr);
    thread_.reset(GuestThread::CreateForTest(&state_));
    ASSERT_NE(thread_.get(), nullptr);
    state_.thread = thread_.get();
    void* mapping =
        mmap(nullptr, 2 * page_, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    ASSERT_NE(mapping, MAP_FAILED);
    mapping_ = static_cast<char*>(mapping);
    ASSERT_EQ(mprotect(end(), page_, PROT_NONE), 0);
  }

  void TearDown() override {
    if (mapping_ != nullptr) {
      munmap(mapping_, 2 * page_);
    }
  }

  char* end() const { return mapping_ + page_; }

  template <typename... Args>
  int64_t Call(uint64_t nr, Args... args) {
    const uint64_t values[6] = {ToRegister(args)...};
    for (int i = 0; i < 6; i++) {
      state_.cpu.x[i] = values[i];
    }
    state_.cpu.x[8] = nr;
    RunGuestSyscall(&state_);
    return static_cast<int64_t>(state_.cpu.x[0]);
  }

 private:
  static uint64_t ToRegister(const void* pointer) { return reinterpret_cast<uint64_t>(pointer); }
  static uint64_t ToRegister(int64_t value) { return static_cast<uint64_t>(value); }

  const size_t page_ = getpagesize();
  char* mapping_ = nullptr;
  ThreadState state_{};
  std::unique_ptr<GuestThread, decltype(&GuestThread::Destroy)> thread_{nullptr,
                                                                        GuestThread::Destroy};
};

TEST_F(Arm64BadPointerTest, Gettimeofday) {
  constexpr uint64_t kGuestGettimeofday = 169;
  struct timeval before, now, after;
  struct timezone host_zone, zone;
  char* const last_time = end() - sizeof(now);
  char* const last_zone = end() - sizeof(zone);
  ASSERT_EQ(gettimeofday(&before, &host_zone), 0);
  ASSERT_EQ(Call(kGuestGettimeofday, last_time, nullptr), 0);
  ASSERT_EQ(gettimeofday(&after, nullptr), 0);
  memcpy(&now, last_time, sizeof(now));
  EXPECT_FALSE(timercmp(&now, &before, <));
  EXPECT_FALSE(timercmp(&now, &after, >));

  memset(last_zone, 0x55, sizeof(zone));
  EXPECT_EQ(Call(kGuestGettimeofday, &now, last_zone), 0);
  memcpy(&zone, last_zone, sizeof(zone));
  EXPECT_EQ(zone.tz_minuteswest, host_zone.tz_minuteswest);
  EXPECT_EQ(zone.tz_dsttime, host_zone.tz_dsttime);

  for (char* bad : {last_time + 1, last_time + 8, end(), reinterpret_cast<char*>(1)}) {
    EXPECT_EQ(Call(kGuestGettimeofday, bad, nullptr), -EFAULT);
    EXPECT_EQ(Call(kGuestGettimeofday, bad, &zone), -EFAULT);
  }
  for (char* bad : {last_zone + 1, end(), reinterpret_cast<char*>(1)}) {
    EXPECT_EQ(Call(kGuestGettimeofday, &now, bad), -EFAULT);
    // The kernel does this one.
    EXPECT_EQ(Call(kGuestGettimeofday, nullptr, bad), -EFAULT);
  }
}

TEST_F(Arm64BadPointerTest, Uname) {
  constexpr uint64_t kGuestUname = 160;
  struct utsname host, guest;
  char* const last = end() - sizeof(guest);
  ASSERT_EQ(uname(&host), 0);
  EXPECT_EQ(Call(kGuestUname, last), 0);
  memcpy(&guest, last, sizeof(guest));
  EXPECT_STREQ(guest.sysname, host.sysname);
  EXPECT_STREQ(guest.release, host.release);
  EXPECT_STREQ(guest.machine, "aarch64");
  for (char* bad : {last + 1, end(), static_cast<char*>(nullptr)}) {
    EXPECT_EQ(Call(kGuestUname, bad), -EFAULT);
  }
}

TEST_F(Arm64BadPointerTest, TimerCreate) {
  constexpr uint64_t kGuestTimerCreate = 107;
  struct sigevent event = {};
  event.sigev_notify = SIGEV_NONE;
  char* const last = end() - sizeof(event);
  memcpy(last, &event, sizeof(event));
  int timer = -1;
  // Without an event the timer has the default one.
  for (char* good : {last, static_cast<char*>(nullptr)}) {
    ASSERT_EQ(Call(kGuestTimerCreate, CLOCK_MONOTONIC, good, &timer), 0);
    EXPECT_EQ(syscall(SYS_timer_delete, timer), 0);
  }
  for (char* bad : {last + 1, end() - 16, end(), reinterpret_cast<char*>(1)}) {
    EXPECT_EQ(Call(kGuestTimerCreate, CLOCK_MONOTONIC, bad, &timer), -EFAULT);
  }
  EXPECT_EQ(Call(kGuestTimerCreate, CLOCK_MONOTONIC, last, end()), -EFAULT);
}

TEST_F(Arm64BadPointerTest, Sigaction) {
  constexpr uint64_t kGuestSigaction = 134;
  // handler, flags, restorer, mask
  using Action = uint64_t[4];
  constexpr uint64_t kIgnore = 1;
  Action saved, now;
  const Action ignore = {kIgnore, 0, 0, 0};
  const Action reset = {0, 0, 0, 0};
  char* const last = end() - sizeof(Action);
  auto handler = [&]() -> uint64_t {
    EXPECT_EQ(Call(kGuestSigaction, SIGUSR2, nullptr, &now, 8), 0);
    return now[0];
  };
  ASSERT_TRUE(GuestFaultsAreRecoverable());
  ASSERT_EQ(Call(kGuestSigaction, SIGUSR2, &reset, &saved, 8), 0);

  memcpy(last, ignore, sizeof(ignore));
  ASSERT_EQ(Call(kGuestSigaction, SIGUSR2, last, nullptr, 8), 0);
  EXPECT_EQ(handler(), kIgnore);
  memset(last, 0x55, sizeof(Action));
  ASSERT_EQ(Call(kGuestSigaction, SIGUSR2, &reset, last, 8), 0);
  EXPECT_EQ(memcmp(last, ignore, sizeof(uint64_t)), 0);

  // Only the handler and the flags can be read: nothing is set.
  memcpy(end() - 16, ignore, 16);
  for (char* bad : {end() - 16, last + 1, end(), reinterpret_cast<char*>(1)}) {
    EXPECT_EQ(Call(kGuestSigaction, SIGUSR2, bad, nullptr, 8), -EFAULT);
    EXPECT_EQ(handler(), 0u);
  }

  // The new action stays if the old one cannot be written.
  for (char* bad : {end() - 16, last + 1, end(), reinterpret_cast<char*>(1)}) {
    EXPECT_EQ(Call(kGuestSigaction, SIGUSR2, &ignore, bad, 8), -EFAULT);
    EXPECT_EQ(handler(), kIgnore);
    EXPECT_EQ(Call(kGuestSigaction, SIGUSR2, &reset, bad, 8), -EFAULT);
    EXPECT_EQ(handler(), 0u);
  }
  EXPECT_EQ(Call(kGuestSigaction, SIGUSR2, &saved, nullptr, 8), 0);
}

TEST_F(Arm64BadPointerTest, Fstat) {
  constexpr uint64_t kGuestFstat = 80;
  const int fd = open("/dev/null", O_RDONLY | O_CLOEXEC);
  ASSERT_GE(fd, 0);
  ASSERT_TRUE(GuestFaultsAreRecoverable());
  char* const last = end() - sizeof(Guest_stat);
  ASSERT_EQ(Call(kGuestFstat, fd, last), 0);
  EXPECT_TRUE(S_ISCHR(reinterpret_cast<Guest_stat*>(last)->st_mode));
  for (char* bad : {last + 1, end() - 8, end(), reinterpret_cast<char*>(1)}) {
    EXPECT_EQ(Call(kGuestFstat, fd, bad), -EFAULT);
  }

  char* const read_only = end() - getpagesize();
  ASSERT_EQ(mprotect(read_only, getpagesize(), PROT_READ), 0);
  Guest_stat before;
  memcpy(&before, last, sizeof(before));
  EXPECT_EQ(Call(kGuestFstat, fd, last), -EFAULT);
  EXPECT_EQ(memcmp(last, &before, sizeof(before)), 0);
  EXPECT_EQ(close(fd), 0);
}

// The kernel ends the process on a fault if the guest does not leave SIGSEGV or SIGBUS to the
// translator, so bad pointers must not be accessed directly then. Blocked signals are not covered.
TEST_F(Arm64BadPointerTest, FaultSignalsNotForTheTranslator) {
  constexpr uint64_t kGuestFstat = 80;
  constexpr uint64_t kGuestSigaction = 134;
  using Action = uint64_t[4];
  for (int fault_signal : {SIGSEGV, SIGBUS}) {
    // SIG_DFL and SIG_IGN
    for (uint64_t handler : {0, 1}) {
      const Action action = {handler, 0, 0, 0};
      Action saved;
      ASSERT_TRUE(GuestFaultsAreRecoverable());
      ASSERT_EQ(Call(kGuestSigaction, fault_signal, &action, &saved, 8), 0);
      EXPECT_FALSE(GuestFaultsAreRecoverable());
      EXPECT_EQ(Call(kGuestFstat, STDERR_FILENO, end()), -EFAULT);
      EXPECT_EQ(Call(kGuestSigaction, SIGUSR2, end(), nullptr, 8), -EFAULT);
      EXPECT_EQ(Call(kGuestSigaction, SIGUSR2, nullptr, end(), 8), -EFAULT);
      ASSERT_EQ(Call(kGuestSigaction, fault_signal, &saved, nullptr, 8), 0);
      EXPECT_TRUE(GuestFaultsAreRecoverable());
    }
  }
}

// No call here makes a process: the only arguments that can be read have an unknown flag.
TEST_F(Arm64BadPointerTest, Clone3) {
  constexpr uint64_t kGuestClone3 = 435;
  constexpr size_t kArgsSize = 88;
  constexpr uint64_t kUnknownFlag = uint64_t{1} << 40;
  char* const last = end() - kArgsSize;
  memcpy(last, &kUnknownFlag, sizeof(kUnknownFlag));
  EXPECT_EQ(Call(kGuestClone3, last, kArgsSize), -EINVAL);
  EXPECT_EQ(Call(kGuestClone3, last + 1, kArgsSize), -EFAULT);
  EXPECT_EQ(Call(kGuestClone3, end(), kArgsSize), -EFAULT);
  EXPECT_EQ(Call(kGuestClone3, nullptr, kArgsSize), -EFAULT);
  EXPECT_EQ(Call(kGuestClone3, reinterpret_cast<char*>(1), kArgsSize), -EFAULT);

  // The first version of the arguments had 64 bytes, and the size is checked before the address.
  EXPECT_EQ(Call(kGuestClone3, last, 64), -EINVAL);
  EXPECT_EQ(Call(kGuestClone3, end(), 64), -EFAULT);
  EXPECT_EQ(Call(kGuestClone3, end(), 63), -EINVAL);
  EXPECT_EQ(Call(kGuestClone3, end(), 0), -EINVAL);

  // What a later version has added has to be zero, and there is at most a page of it.
  EXPECT_EQ(Call(kGuestClone3, last, kArgsSize + 8), -EFAULT);
  memcpy(last - 8, &kUnknownFlag, sizeof(kUnknownFlag));
  EXPECT_EQ(Call(kGuestClone3, last - 8, kArgsSize + 8), -EINVAL);
  end()[-1] = 1;
  EXPECT_EQ(Call(kGuestClone3, last - 8, kArgsSize + 8), -E2BIG);
  EXPECT_EQ(Call(kGuestClone3, last, 4097), -E2BIG);
}

TEST_F(Arm64BadPointerTest, ReadlinkatOfOwnExecutable) {
  constexpr uint64_t kGuestReadlinkat = 78;
  const char* const saved = GetMainExecutableRealPath();
  constexpr char kPath[] = "/main/executable";
  constexpr int64_t kLength = sizeof(kPath) - 1;
  *GetMainExecutableRealPathPointer() = kPath;
  auto read_link = [&](char* buffer, size_t size) {
    return Call(kGuestReadlinkat, AT_FDCWD, "/proc/self/exe", buffer, size);
  };
  // The kernel only needs the room for the path, however long the guest says the buffer is.
  char* const last = end() - kLength;
  EXPECT_EQ(read_link(last, 4096), kLength);
  EXPECT_EQ(memcmp(last, kPath, kLength), 0);
  memset(last, 0, kLength);
  EXPECT_EQ(read_link(end() - 5, 5), 5);
  EXPECT_EQ(memcmp(end() - 5, kPath, 5), 0);
  for (char* bad : {last + 1, end(), static_cast<char*>(nullptr)}) {
    EXPECT_EQ(read_link(bad, 4096), -EFAULT);
    EXPECT_EQ(read_link(bad, 0), -EINVAL);
  }
  *GetMainExecutableRealPathPointer() = saved;
}

// It is not supported, but says so only if it can.
TEST_F(Arm64BadPointerTest, PtraceGetregset) {
  constexpr uint64_t kGuestPtrace = 117;
  constexpr int kNtPrstatus = 1;
  struct iovec registers = {nullptr, 77};
  EXPECT_EQ(Call(kGuestPtrace, int{PTRACE_GETREGSET}, getpid(), kNtPrstatus, &registers), -EINVAL);
  EXPECT_EQ(registers.iov_len, 77u);
  for (char* bad : {end() - 8, end(), static_cast<char*>(nullptr)}) {
    EXPECT_EQ(Call(kGuestPtrace, int{PTRACE_GETREGSET}, getpid(), kNtPrstatus, bad), -EFAULT);
  }
}

// The kernel stores 12 bytes for each event here, and the guest gets 16.
TEST_F(Arm64BadPointerTest, EpollPwait) {
  constexpr uint64_t kGuestEpollPwait = 22;
  static_assert(sizeof(epoll_event) == 12 && sizeof(Guest_epoll_event) == 16);
  constexpr uint64_t kData[] = {0x1122334455667788, 0x99aabbccddeeff00};
  const int epoll = epoll_create1(EPOLL_CLOEXEC);
  ASSERT_GE(epoll, 0);
  int ready[2];
  for (int i = 0; i < 2; i++) {
    ready[i] = eventfd(1, EFD_CLOEXEC);
    ASSERT_GE(ready[i], 0);
    epoll_event event = {};
    event.events = EPOLLIN;
    event.data.u64 = kData[i];
    ASSERT_EQ(epoll_ctl(epoll, EPOLL_CTL_ADD, ready[i], &event), 0);
  }
  auto wait = [&](char* events) { return Call(kGuestEpollPwait, epoll, events, 2, 0, nullptr, 8); };
  auto check = [&](const char* events, int count) {
    uint64_t seen = 0;
    for (int i = 0; i < count; i++) {
      Guest_epoll_event event;
      memcpy(&event, events + i * sizeof(event), sizeof(event));
      EXPECT_EQ(event.events, uint32_t{EPOLLIN});
      EXPECT_TRUE(event.data == kData[0] || event.data == kData[1]);
      EXPECT_NE(event.data, seen);
      seen = event.data;
    }
  };
  char* const last = end() - 2 * sizeof(Guest_epoll_event);
  ASSERT_EQ(wait(last), 2);
  check(last, 2);
  // There is room for both events of the kernel, but only for one of the guest.
  char* const short_of_one = end() - 2 * sizeof(epoll_event);
  ASSERT_EQ(wait(short_of_one), 1);
  check(short_of_one, 1);
  // The kernel has room for one, and the guest for none.
  EXPECT_EQ(wait(end() - sizeof(epoll_event)), -EFAULT);
  EXPECT_EQ(wait(end()), -EFAULT);
  EXPECT_EQ(wait(nullptr), -EFAULT);
  close(ready[0]);
  close(ready[1]);
  close(epoll);
}

TEST_F(Arm64FileLookupTest, PathAndDirectoryFdLookupsStayFresh) {
  for (bool emulate : {false, true}) {
    *GetMainExecutableRealPathPointer() = emulate ? regular_.c_str() : nullptr;
    CheckStat(AT_FDCWD, regular_, 0);
    CheckStat(AT_FDCWD, root_ + "/missing", 0);
    CheckStat(AT_FDCWD, regular_ + "/child", 0);
    CheckStat(AT_FDCWD, link_, 0);
    CheckStat(AT_FDCWD, link_, AT_SYMLINK_NOFOLLOW);
    CheckStat(directory_, "file", 0);
    CheckStat(directory_, "link", AT_SYMLINK_NOFOLLOW);
    CheckStat(directory_, "", AT_EMPTY_PATH);
    CheckOpen(AT_FDCWD, regular_);
    CheckOpen(AT_FDCWD, link_);
    CheckOpen(directory_, "file");
    CheckOpen(directory_, "link");
    ASSERT_EQ(truncate(regular_.c_str(), emulate ? 3 : 7), 0);
    CheckStat(AT_FDCWD, regular_, 0);
    CheckStat(AT_FDCWD, link_, 0);
  }
}

TEST_F(Arm64FileLookupTest, LookupAfterTypeChangeAndInvalidFlags) {
  *GetMainExecutableRealPathPointer() = regular_.c_str();
  CheckStat(AT_FDCWD, regular_, 0);
  CheckStat(AT_FDCWD, regular_, 0x08000000);  // Unsupported flag.
  CheckStat(AT_FDCWD, regular_ + "/", 0);
  ASSERT_EQ(unlink(regular_.c_str()), 0);
  CheckStat(AT_FDCWD, regular_, 0);
  ASSERT_EQ(mkdir(regular_.c_str(), 0700), 0);
  CheckStat(AT_FDCWD, regular_, 0);
  CheckStat(AT_FDCWD, link_, 0);
  CheckStat(AT_FDCWD, link_, AT_SYMLINK_NOFOLLOW);
  ASSERT_EQ(rmdir(regular_.c_str()), 0);
}

TEST_F(Arm64FileLookupTest, DanglingAndReplacedSymlink) {
  *GetMainExecutableRealPathPointer() = regular_.c_str();
  ASSERT_EQ(unlink(regular_.c_str()), 0);
  CheckStat(AT_FDCWD, link_, 0);
  CheckStat(AT_FDCWD, link_, AT_SYMLINK_NOFOLLOW);
  CheckOpen(AT_FDCWD, link_);
  ASSERT_EQ(unlink(link_.c_str()), 0);
  ASSERT_EQ(symlink("link", link_.c_str()), 0);
  CheckStat(AT_FDCWD, link_, 0);
  CheckOpen(AT_FDCWD, link_);
}

TEST_F(Arm64FileLookupTest, MainExecutableRetainsItsLinkIdentity) {
  *GetMainExecutableRealPathPointer() = regular_.c_str();
  const std::string self = "/proc/self/exe";
  const std::string pid_path = "/proc/" + std::to_string(getpid()) + "/exe";
  CheckStat(AT_FDCWD, self, 0, regular_.c_str());
  CheckStat(AT_FDCWD, pid_path, 0, regular_.c_str());
  CheckStat(AT_FDCWD, self, AT_SYMLINK_NOFOLLOW);
  CheckOpen(AT_FDCWD, self, regular_.c_str());
  CheckOpen(AT_FDCWD, pid_path, regular_.c_str());
}

constexpr int kOpenNofollow = 0100000;
constexpr int kOpenPath = 010000000;

TEST_F(Arm64FileLookupTest, OpenOwnExecutableAndMapsWithLinkFlags) {
  *GetMainExecutableRealPathPointer() = regular_.c_str();
  struct stat expected = {};
  ASSERT_EQ(stat(regular_.c_str(), &expected), 0);
  for (const std::string& self :
       {std::string("/proc/self/exe"), "/proc/" + std::to_string(getpid()) + "/exe"}) {
    EXPECT_EQ(Invoke(kGuestOpenat, AT_FDCWD, self.c_str(), O_RDONLY | kOpenNofollow, 0), -ELOOP);
    for (int flags : {O_RDONLY | O_NOCTTY, O_RDONLY | kOpenPath}) {
      const long fd = Invoke(kGuestOpenat, AT_FDCWD, self.c_str(), flags, 0);
      ASSERT_GE(fd, 0);
      struct stat observed = {};
      EXPECT_EQ(fstat(fd, &observed), 0);
      EXPECT_EQ(observed.st_ino, expected.st_ino);
      EXPECT_EQ(observed.st_dev, expected.st_dev);
      close(fd);
    }
    const long link =
        Invoke(kGuestOpenat, AT_FDCWD, self.c_str(), O_RDONLY | kOpenPath | kOpenNofollow, 0);
    ASSERT_GE(link, 0);
    struct stat observed = {};
    EXPECT_EQ(fstat(link, &observed), 0);
    EXPECT_TRUE(S_ISLNK(observed.st_mode));
    // An empty name is the link itself, which must not show the translator either.
    char target[4096];
    const long length =
        Invoke(78, link, "", reinterpret_cast<uint64_t>(target), sizeof(target));  // readlinkat
    ASSERT_EQ(length, static_cast<long>(regular_.size()));
    EXPECT_EQ(std::string(target, length), regular_);
    close(link);
  }

  // The emulated list of mappings is a memfd, and a descriptor of a place cannot be read.
  ASSERT_EQ(unlink(link_.c_str()), 0);
  ASSERT_EQ(symlink("/proc/self/maps", link_.c_str()), 0);
  char byte;
  EXPECT_EQ(Invoke(kGuestOpenat, AT_FDCWD, link_.c_str(), O_RDONLY | kOpenNofollow, 0), -ELOOP);
  for (const char* name : {"/proc/self/maps", link_.c_str()}) {
    const long fd = Invoke(kGuestOpenat, AT_FDCWD, name, O_RDONLY | O_NOCTTY, 0);
    ASSERT_GE(fd, 0);
    EXPECT_GT(lseek(fd, 0, SEEK_END), 0);  // A file of proc has no end to seek to.
    close(fd);
    const long place = Invoke(kGuestOpenat, AT_FDCWD, name, O_RDONLY | kOpenPath, 0);
    ASSERT_GE(place, 0);
    const ssize_t count = read(place, &byte, 1);
    const int error = errno;
    EXPECT_EQ(count, -1);
    EXPECT_EQ(error, EBADF);
    close(place);
  }
}

TEST_F(Arm64FileLookupTest, SpecialNamesAreRelativeToTheDirectoryDescriptor) {
  *GetMainExecutableRealPathPointer() = regular_.c_str();
  int self = open("/proc/self", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  ASSERT_GE(self, 0);
  CheckOpen(self, "exe", regular_.c_str());
  CheckStat(self, "exe", 0, regular_.c_str());
  char target[4096];
  state_.cpu.x[8] = 78;  // ARM64 readlinkat
  state_.cpu.x[0] = self;
  state_.cpu.x[1] = reinterpret_cast<uint64_t>("exe");
  state_.cpu.x[2] = reinterpret_cast<uint64_t>(target);
  state_.cpu.x[3] = sizeof(target);
  RunGuestSyscall(&state_);
  ASSERT_EQ(state_.cpu.x[0], regular_.size());
  EXPECT_EQ(std::string(target, regular_.size()), regular_);

  // The same name in the working directory is another file.
  ASSERT_EQ(symlinkat("file", directory_, "exe"), 0);
  int working = open(".", O_DIRECTORY | O_RDONLY | O_CLOEXEC);
  ASSERT_GE(working, 0);
  ASSERT_EQ(fchdir(self), 0);
  *GetMainExecutableRealPathPointer() = "/dev/null";
  CheckOpen(directory_, "exe");
  CheckStat(directory_, "exe", 0);
  EXPECT_EQ(fchdir(working), 0);
  EXPECT_EQ(unlinkat(directory_, "exe", 0), 0);
  close(working);
  close(self);
}

TEST_F(Arm64FileLookupTest, LinkerScriptIsReplacedOnlyForReading) {
  const std::string script = root_ + "/libc++.so";
  int file = open(script.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
  ASSERT_GE(file, 0);
  EXPECT_EQ(write(file, "INPUT(-lc++_shared)", 19), 19);
  struct stat expected = {};
  EXPECT_EQ(fstat(file, &expected), 0);
  close(file);
  auto is_script = [&](int flags) {
    const long fd = Invoke(kGuestOpenat, AT_FDCWD, script.c_str(), flags, 0600);
    struct stat observed = {};
    const bool same = fd >= 0 && fstat(fd, &observed) == 0 && observed.st_ino == expected.st_ino &&
                      observed.st_dev == expected.st_dev;
    if (fd >= 0) close(fd);
    return same;
  };
  EXPECT_FALSE(is_script(O_RDONLY));  // The system's library, which a Linux host does not have.
  EXPECT_TRUE(is_script(O_RDWR));
  EXPECT_TRUE(is_script(O_RDONLY | O_CREAT));
  EXPECT_TRUE(is_script(O_WRONLY | O_CREAT | O_TRUNC));
  EXPECT_EQ(unlink(script.c_str()), 0);
}

TEST_F(Arm64FileLookupTest, ShortFileOrDirectoryIsNoLinkerScript) {
  const std::string name = root_ + "/libc++.so";
  auto check_own = [&] {
    struct stat expected = {}, observed = {};
    ASSERT_EQ(stat(name.c_str(), &expected), 0);
    const long fd = Invoke(kGuestOpenat, AT_FDCWD, name.c_str(), O_RDONLY, 0);
    ASSERT_GE(fd, 0);
    EXPECT_EQ(fstat(fd, &observed), 0);
    EXPECT_EQ(observed.st_dev, expected.st_dev);
    EXPECT_EQ(observed.st_ino, expected.st_ino);
    close(fd);
  };
  for (const char* content : {"", "abc"}) {
    const int file = open(name.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC, 0600);
    ASSERT_GE(file, 0);
    const ssize_t size = strlen(content);
    EXPECT_EQ(write(file, content, size), size);
    close(file);
    check_own();
    EXPECT_EQ(unlink(name.c_str()), 0);
  }
  ASSERT_EQ(mkdir(name.c_str(), 0700), 0);
  check_own();
  EXPECT_EQ(rmdir(name.c_str()), 0);
}

TEST_F(Arm64FileLookupTest, OpeningALinkItselfKeepsItsAccessTime) {
  const struct timespec times[2] = {{.tv_sec = 1000000000, .tv_nsec = 123456789},
                                    {.tv_sec = 1000000001, .tv_nsec = 987654321}};
  ASSERT_EQ(utimensat(AT_FDCWD, link_.c_str(), times, AT_SYMLINK_NOFOLLOW), 0);
  const long fd =
      Invoke(kGuestOpenat, AT_FDCWD, link_.c_str(), O_RDONLY | kOpenPath | kOpenNofollow, 0);
  ASSERT_GE(fd, 0);
  struct stat observed = {};
  EXPECT_EQ(fstat(fd, &observed), 0);
  EXPECT_EQ(observed.st_atim.tv_sec, times[0].tv_sec);
  EXPECT_EQ(observed.st_atim.tv_nsec, times[0].tv_nsec);
  close(fd);
}

TEST_F(Arm64FileLookupTest, Pipe2PacketModeAndInvalidFlags) {
  constexpr int kGuestDirect = 0200000;
  constexpr int kGuestDirectory = 040000;
  int fds[2];
  auto pipe = [&](int flags) {
    state_.cpu.x[8] = 59;  // ARM64 pipe2
    state_.cpu.x[0] = reinterpret_cast<uint64_t>(fds);
    state_.cpu.x[1] = flags;
    RunGuestSyscall(&state_);
    return static_cast<int64_t>(state_.cpu.x[0]);
  };
  for (int flags : {kGuestDirectory, kGuestDirectory | kGuestDirect, kGuestDirect | 1}) {
    ASSERT_EQ(pipe(flags), -EINVAL);
  }
  ASSERT_EQ(pipe(kGuestDirect | O_CLOEXEC | O_NONBLOCK), 0);
  for (int fd : fds) {
    EXPECT_EQ(fcntl(fd, F_GETFD), FD_CLOEXEC);
    EXPECT_NE(fcntl(fd, F_GETFL) & O_NONBLOCK, 0);
  }
  // A short packet read discards the rest of that packet.
  EXPECT_EQ(write(fds[1], "ab", 2), 2);
  EXPECT_EQ(write(fds[1], "c", 1), 1);
  char value = 0;
  EXPECT_EQ(read(fds[0], &value, 1), 1);
  EXPECT_EQ(value, 'a');
  EXPECT_EQ(read(fds[0], &value, 1), 1);
  EXPECT_EQ(value, 'c');
  close(fds[0]);
  close(fds[1]);
}

TEST_F(Arm64FileLookupTest, Openat2FlagsPointersAndSizes) {
  constexpr uint64_t kGuestDirectory = 040000;
  constexpr uint64_t kGuestNofollow = 0100000;
  struct {
    uint64_t flags, mode, resolve, tail;
  } how = {};
  auto open2 = [&](const char* name, uint64_t flags, const void* pointer, size_t size) {
    how.flags = flags;
    state_.cpu.x[8] = 437;  // ARM64 openat2
    state_.cpu.x[0] = directory_;
    state_.cpu.x[1] = reinterpret_cast<uint64_t>(name);
    state_.cpu.x[2] = reinterpret_cast<uint64_t>(pointer);
    state_.cpu.x[3] = size;
    RunGuestSyscall(&state_);
    const long result = static_cast<int64_t>(state_.cpu.x[0]);
    if (result >= 0) {
      EXPECT_EQ(close(result), 0);
      return 0L;
    }
    return result;
  };
  if (open2("file", O_RDONLY, &how, 24) == -ENOSYS) {
    GTEST_SKIP() << "The kernel has no openat2";
  }
  EXPECT_EQ(open2("file", O_RDONLY, &how, 24), 0);
  EXPECT_EQ(open2("link", O_RDONLY, &how, 24), 0);
  EXPECT_EQ(open2(".", O_RDONLY | kGuestDirectory, &how, 24), 0);
  EXPECT_EQ(open2("file", O_RDONLY | kGuestDirectory, &how, 24), -ENOTDIR);
  EXPECT_EQ(open2("link", O_RDONLY | kGuestNofollow, &how, 24), -ELOOP);
  EXPECT_EQ(how.flags, O_RDONLY | kGuestNofollow);  // The guest's copy stays.
  EXPECT_EQ(open2("file", uint64_t{1} << 40, &how, 24), -EINVAL);

  EXPECT_EQ(open2("file", O_RDONLY, &how, 23), -EINVAL);
  EXPECT_EQ(open2("file", O_RDONLY, &how, size_t{1} << 20), -E2BIG);
  EXPECT_EQ(open2("file", O_RDONLY, nullptr, 24), -EFAULT);
  EXPECT_EQ(open2("file", O_RDONLY, reinterpret_cast<const void*>(1), 24), -EFAULT);
  EXPECT_EQ(open2("file", O_RDONLY, &how, 32), 0);
  how.tail = 1;
  EXPECT_EQ(open2("file", O_RDONLY, &how, 32), -E2BIG);
}

TEST_F(Arm64FileLookupTest, OpenFileDescriptionLocks) {
  auto lock = [&](int fd, int cmd, struct flock* range) {
    state_.cpu.x[8] = 25;  // ARM64 fcntl
    state_.cpu.x[0] = fd;
    state_.cpu.x[1] = cmd;
    state_.cpu.x[2] = reinterpret_cast<uint64_t>(range);
    RunGuestSyscall(&state_);
    return static_cast<int64_t>(state_.cpu.x[0]);
  };
  int owner = open(regular_.c_str(), O_RDWR | O_CLOEXEC);
  ASSERT_GE(owner, 0);
  int other = open(regular_.c_str(), O_RDWR | O_CLOEXEC);
  ASSERT_GE(other, 0);
  struct flock range = {};
  range.l_type = F_WRLCK;
  range.l_whence = SEEK_SET;
  range.l_start = 1LL << 33;
  range.l_len = 7;
  EXPECT_EQ(lock(owner, F_OFD_GETLK, nullptr), -EFAULT);
  EXPECT_EQ(lock(owner, F_OFD_SETLK, &range), 0);
  struct flock query = range;
  EXPECT_EQ(lock(other, F_OFD_GETLK, &query), 0);
  EXPECT_EQ(query.l_type, F_WRLCK);
  EXPECT_EQ(query.l_pid, -1);
  EXPECT_EQ(query.l_start, range.l_start);
  EXPECT_EQ(query.l_len, range.l_len);
  range.l_type = F_UNLCK;
  EXPECT_EQ(lock(owner, F_OFD_SETLKW, &range), 0);
  query.l_pid = 0;
  EXPECT_EQ(lock(other, F_OFD_GETLK, &query), 0);
  EXPECT_EQ(query.l_type, F_UNLCK);
  close(other);
  close(owner);
}

}  // namespace
}  // namespace berberis
