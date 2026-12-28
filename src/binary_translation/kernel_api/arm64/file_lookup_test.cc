// SPDX-License-Identifier: Apache-2.0
// Compare guest file lookups with the host for the same temporary tree.

#include "gtest/gtest.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>

#include "berberis/base/config_globals.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/kernel_api/run_guest_syscall.h"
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

}  // namespace
}  // namespace berberis
