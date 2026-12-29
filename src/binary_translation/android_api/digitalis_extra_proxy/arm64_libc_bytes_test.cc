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

#include "gtest/gtest.h"

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
#include <sys/mman.h>
#include <unistd.h>

#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <limits>

#include "berberis/proxy_loader/arm64_libc_bytes.h"

namespace berberis {
namespace {

// A witness callee lets us test the complete 64-bit ABI without an 8 GiB
// allocation (or reading outside the two small valid buffers).
size_t observed_count;
const void* observed_a;
const void* observed_b;
int Witness(const void* a, const void* b, size_t n) {
  observed_a = a;
  observed_b = b;
  observed_count = n;
  return -7;
}

TEST(Arm64LibcMemcmp, ForwardsFullWidthAndDoesNotClobberOtherRegisters) {
  const char a = 'a', b = 'b';
  ThreadState state{};
  auto& cpu = state.cpu;
  for (uint64_t n : std::array<uint64_t, 5>{0, 31, UINT32_MAX, UINT64_C(1) << 32,
                                            std::numeric_limits<uint64_t>::max()}) {
    cpu.x[0] = ToGuestAddr(&a);
    cpu.x[1] = ToGuestAddr(&b);
    cpu.x[2] = n;
    cpu.x[30] = 0x1234;
    Arm64LibcMemcmp(AsHostCode(&Witness), &state);
    EXPECT_EQ(observed_a, &a);
    EXPECT_EQ(observed_b, &b);
    EXPECT_EQ(observed_count, n);
    EXPECT_EQ(cpu.x[0], static_cast<uint32_t>(-7));
    EXPECT_EQ(cpu.x[1], ToGuestAddr(&b));
    EXPECT_EQ(cpu.x[2], n);
    EXPECT_EQ(cpu.x[30], 0x1234u);
  }
}

TEST(Arm64LibcMemcmp, UsesResolvedCalleeAndPreservesByteOrderAndErrno) {
  const unsigned char a[] = {0, 0x80, 0x10}, b[] = {0, 0x7f, 0x10};
  ThreadState state{};
  auto& cpu = state.cpu;
  for (const auto* first : {a, b}) {
    const auto* second = first == a ? b : a;
    for (size_t n = 0; n <= sizeof(a); ++n) {
      cpu.x[0] = ToGuestAddr(first);
      cpu.x[1] = ToGuestAddr(second);
      cpu.x[2] = n;
      const int expected = std::memcmp(first, second, n);
      errno = EAGAIN;
      Arm64LibcMemcmp(AsHostCode(&std::memcmp), &state);
      const int saved_errno = errno;
      EXPECT_EQ(saved_errno, EAGAIN);
      const auto actual = static_cast<int32_t>(cpu.x[0]);
      EXPECT_EQ((actual > 0) - (actual < 0), (expected > 0) - (expected < 0));
    }
  }
}

size_t copy_calls;
void* CopyWitness(void* dst, const void* src, size_t size) {
  ++copy_calls;
  return std::memcpy(dst, src, size);
}

TEST(Arm64LibcMemcpy, DistinguishesExactFastCaseFromFallback) {
  alignas(256) std::array<uint8_t, 128> a{}, b{}, expected{};
  for (size_t i = 0; i < a.size(); ++i) a[i] = static_cast<uint8_t>(131 * i + 7);
  ThreadState state{};
  for (size_t n : std::array<size_t, 10>{0, 1, 4, 8, 15, 16, 17, 32, 64, 96}) {
    for (unsigned src_off = 0; src_off < 16; ++src_off) {
      for (unsigned dst_off = 0; dst_off < 16; ++dst_off) {
        b.fill(0xef);
        expected = b;
        std::memcpy(expected.data() + dst_off, a.data() + src_off, n);
        auto& cpu = state.cpu;
        cpu.x[0] = ToGuestAddr(b.data() + dst_off);
        cpu.x[1] = ToGuestAddr(a.data() + src_off);
        cpu.x[2] = n;
        cpu.x[30] = 0x123456;
        copy_calls = 0;
        errno = ECHILD;
        Arm64LibcMemcpy(AsHostCode(&CopyWitness), &state);
        const int saved_errno = errno;
        ASSERT_EQ(saved_errno, ECHILD);
        ASSERT_EQ(b, expected);
        ASSERT_EQ(cpu.x[0], ToGuestAddr(b.data() + dst_off));
        ASSERT_EQ(cpu.x[1], ToGuestAddr(a.data() + src_off));
        ASSERT_EQ(cpu.x[2], n);
        ASSERT_EQ(cpu.x[30], 0x123456u);
        ASSERT_EQ(copy_calls, n == 16 ? 0u : 1u);
      }
    }
  }
}

TEST(Arm64LibcMemcpy, NeverReadsOrWritesAfterTheLastSixteenBytesOfAPage) {
  const auto page = static_cast<size_t>(getpagesize());
  void* m = mmap(nullptr, 4 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(m, MAP_FAILED);
  auto* front = static_cast<uint8_t*>(m);
  ASSERT_EQ(mprotect(front, page, PROT_READ | PROT_WRITE), 0);
  ASSERT_EQ(mprotect(front + 2 * page, page, PROT_READ | PROT_WRITE), 0);
  auto* src = front + page - 16;
  auto* dst = front + 3 * page - 16;
  std::memset(src, 0x52, 16);
  ThreadState state{};
  state.cpu.x[0] = ToGuestAddr(dst);
  state.cpu.x[1] = ToGuestAddr(src);
  state.cpu.x[2] = 16;
  copy_calls = 0;
  Arm64LibcMemcpy(AsHostCode(&CopyWitness), &state);
  EXPECT_EQ(copy_calls, 0u);
  EXPECT_EQ(std::memcmp(dst, src, 16), 0);
  EXPECT_EQ(state.cpu.x[0], ToGuestAddr(dst));
  // Make the adjacent pages accessible, then deliberately cross each boundary.
  // Even on a larger-page machine the end of a page is a 4 KiB boundary.
  ASSERT_EQ(mprotect(front + page, page, PROT_READ | PROT_WRITE), 0);
  ASSERT_EQ(mprotect(front + 3 * page, page, PROT_READ | PROT_WRITE), 0);
  for (unsigned src_shift : {0u, 1u}) {
    for (unsigned dst_shift : {0u, 1u}) {
      state.cpu.x[0] = ToGuestAddr(dst + dst_shift);
      state.cpu.x[1] = ToGuestAddr(src + src_shift);
      copy_calls = 0;
      Arm64LibcMemcpy(AsHostCode(&CopyWitness), &state);
      EXPECT_EQ(copy_calls, (src_shift || dst_shift) ? 1u : 0u);
      EXPECT_EQ(std::memcmp(dst + dst_shift, src + src_shift, 16), 0);
    }
  }
  EXPECT_EQ(munmap(m, 4 * page), 0);
}


size_t fill_calls;
void* FillWitness(void* dst, int value, size_t n) {
  ++fill_calls;
  return std::memset(dst, value, n);
}
TEST(Arm64LibcMemset, FillsExactRangeAndPreservesReturnAndOtherRegs) {
  alignas(256) std::array<uint8_t, 128> real{}, expected{};
  ThreadState state{};
  for (size_t n : std::array<size_t, 8>{0, 1, 4, 8, 15, 16, 17, 64}) {
    for (unsigned off = 0; off < 16; ++off) {
      for (int value : {0, 1, 127, 128, 255, -1, 0x1234, -1025}) {
        real.fill(0xbc);
        expected = real;
        std::memset(expected.data() + off + 1, value, n);
        state.cpu.x[0] = ToGuestAddr(real.data() + off + 1);
        state.cpu.x[1] = (UINT64_C(0x12345678) << 32) | static_cast<uint32_t>(value);
        state.cpu.x[2] = n;
        state.cpu.x[30] = 0xabcd;
        errno = EAGAIN;
        fill_calls = 0;
        Arm64LibcMemset(AsHostCode(&FillWitness), &state);
        ASSERT_EQ(errno, EAGAIN);
        ASSERT_EQ(real, expected);
        ASSERT_EQ(state.cpu.x[0], ToGuestAddr(real.data() + off + 1));
        ASSERT_EQ(state.cpu.x[1], (UINT64_C(0x12345678) << 32) | static_cast<uint32_t>(value));
        ASSERT_EQ(state.cpu.x[2], n);
        ASSERT_EQ(state.cpu.x[30], 0xabcdu);
        ASSERT_EQ(fill_calls, n == 16 ? 0u : 1u);
      }
    }
  }
}

TEST(Arm64LibcMemset, KeepExactPageEndAndOriginalCrossPageBehavior) {
  const auto page = static_cast<size_t>(getpagesize());
  void* m = mmap(nullptr, 2 * page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  ASSERT_NE(m, MAP_FAILED);
  auto* front = static_cast<uint8_t*>(m);
  ASSERT_EQ(mprotect(front, page, PROT_READ | PROT_WRITE), 0);
  auto* end = front + page - 16;
  ThreadState state{};
  const auto fill = [&](uint8_t* dst, int value) {
    state.cpu.x[0] = ToGuestAddr(dst);
    state.cpu.x[1] = static_cast<uint32_t>(value);
    state.cpu.x[2] = 16;
    fill_calls = 0;
    Arm64LibcMemset(AsHostCode(&FillWitness), &state);
    EXPECT_EQ(state.cpu.x[0], ToGuestAddr(dst));
    EXPECT_EQ(fill_calls, dst == end ? 0u : 1u);
  };
  fill(end, 0x5a);
  EXPECT_EQ(end[15], 0x5au);
  ASSERT_EQ(mprotect(front + page, page, PROT_READ | PROT_WRITE), 0);
  fill(end + 1, -1);
  EXPECT_EQ(end[0], 0x5au);
  EXPECT_EQ(end[16], 0xffu);
  EXPECT_EQ(munmap(m, 2 * page), 0);
}

}  // namespace
}  // namespace berberis
#endif
