// SPDX-License-Identifier: Apache-2.0
// What the upstream program tests need besides themselves, and one control.
#include <errno.h>
#include <gtest/gtest.h>
#include <linux/futex.h>
#include <stdlib.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

// futex_test.cc declares these two. bionic has them on 32-bit ARM only.
extern "C" int __futex_wait(volatile void* word, int value, const struct timespec* timeout) {
  return syscall(SYS_futex, word, FUTEX_WAIT, value, timeout, nullptr, 0) == -1 ? -errno : 0;
}
extern "C" int __futex_wake(volatile void* word, int count) {
  const long woken = syscall(SYS_futex, word, FUTEX_WAKE, count, nullptr, nullptr, 0);
  return woken == -1 ? -errno : static_cast<int>(woken);
}

// The control: the byte really changes, and the harness wants exactly this failure.
TEST(ProgramsControl, ChangedByte) {
  auto* bytes = static_cast<volatile unsigned char*>(malloc(4));
  ASSERT_NE(bytes, nullptr);
  bytes[1] = 0x57;
  bytes[1] = bytes[1] ^ 1;
  const int got = bytes[1];
  free(const_cast<unsigned char*>(bytes));
  EXPECT_EQ(got, 0x57);
}