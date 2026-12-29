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

#ifndef BERBERIS_TEST_UTILS_ARM64_RANDOM_INSNS_H_
#define BERBERIS_TEST_UTILS_ARM64_RANDOM_INSNS_H_

#include <cstdint>

namespace berberis {

// Random instructions for the differential tests of both translators. rnd() returns random numbers
// of at least 31 bits. There are few registers, so that results often overwrite sources.

// [SU][Q][R]SHL, vector and sometimes scalar, of V0-V3 by the counts in V4-V7.
template <typename Rnd>
uint32_t GenShiftByRegister(Rnd rnd) {
  const uint32_t op = rnd() % 4;  // bit 0: saturating, bit 1: rounding
  const uint32_t rd = rnd() % 8, rn = rnd() % 4, rm = rnd() % 8 == 0 ? rn : 4 + rnd() % 4;
  uint32_t size = rnd() % 4;
  uint32_t code = 0x0E204400 | rnd() % 2 << 29 | op << 11 | rm << 16 | rn << 5 | rd;
  if (rnd() % 8 == 0) {
    if ((op & 1) == 0) size = 3;
    code |= 0x50000000;
  } else if (size == 3 || rnd() % 2 == 0) {
    code |= 0x40000000;
  }
  return code | size << 22;
}

// SQADD, UQADD, SQSUB, UQSUB, vector and sometimes scalar, of V0-V3.
template <typename Rnd>
uint32_t GenSaturatingAddSub(Rnd rnd, bool only_64bit) {
  const uint32_t size = only_64bit ? 3 : rnd() % 4, scalar = rnd() % 4 == 0 ? 0x50000000 : 0;
  const uint32_t q = size == 3 || rnd() % 2 == 0 ? 0x40000000 : 0;
  return 0x0E200C00 | rnd() % 2 << 29 | rnd() % 2 << 13 | scalar | q | size << 22 |
         rnd() % 4 << 16 | rnd() % 4 << 5 | rnd() % 4;
}

// Operands for them: numbers of any length, zeros among them, and in V4-V7 counts around every
// lane size.
template <typename Rnd>
void FillShiftOperands(Rnd rnd, unsigned __int128 (&v)[32]) {
  static constexpr int8_t kCounts[] = {0,  1,  3,  7,  8,   9,   15,  16,  17,  31, 32,
                                       33, 63, 64, 65, 127, -1,  -2,  -7,  -8,  -9, -15,
                                       -16, -17, -31, -32, -33, -63, -64, -65, -127, -128};
  for (int reg = 0; reg < 4; reg++) {
    const int bits = 8 << rnd() % 4;
    for (int pos = 0; pos < 128; pos += bits) {
      uint64_t lane = (static_cast<uint64_t>(rnd()) << 33 ^ rnd()) >> (64 - bits + rnd() % bits);
      if (rnd() % 2) lane = -lane;
      if (rnd() % 8 == 0) lane = 0;
      v[reg] = v[reg] << bits | (lane & ~uint64_t{0} >> (64 - bits));
    }
    for (int pos = 0; pos < 128; pos += 8) {
      v[4 + reg] = v[4 + reg] << 8 | static_cast<uint8_t>(kCounts[rnd() % sizeof(kCounts)]);
    }
  }
}

// EOR3, BCAX, RAX1, XAR, SHA512SU0 or SHA512SU1 of V0-V3.
template <typename Rnd>
uint32_t GenSha3OrSha512(Rnd rnd) {
  const uint32_t rd_rn = rnd() % 4 | rnd() % 4 << 5, rm = rnd() % 4 << 16, ra = rnd() % 4 << 10;
  switch (rnd() % 6) {
    case 0:
      return 0xCE000000 | rm | ra | rd_rn;
    case 1:
      return 0xCE200000 | rm | ra | rd_rn;
    case 2:
      return 0xCE608C00 | rm | rd_rn;
    case 3:
      return 0xCE800000 | rm | (rnd() % 4 == 0 ? 0 : rnd() % 64) << 10 | rd_rn;
    case 4:
      return 0xCEC08000 | rd_rn;
    default:
      return 0xCE608800 | rm | rd_rn;
  }
}

// MADD, MSUB and the widening ones, often without an accumulator, or SUBP or SUBPS, of X0-X3 and
// XZR or SP.
template <typename Rnd>
uint32_t GenMultiplyOrSubp(Rnd rnd) {
  auto reg = [&]() -> uint32_t { return rnd() % 8 == 0 ? 31 : rnd() % 4; };
  static constexpr uint32_t kCodes[] = {
      0x1B000000, 0x9B000000, 0x9B200000, 0x9BA00000, 0x9AC00000, 0xBAC00000};
  const uint32_t kind = rnd() % 6;
  uint32_t code = kCodes[kind] | reg() << 16 | reg() << 5 | reg();
  if (kind < 4) code |= rnd() % 2 << 15 | (rnd() % 2 ? 31 : reg()) << 10;
  return code;
}

}  // namespace berberis

#endif  // BERBERIS_TEST_UTILS_ARM64_RANDOM_INSNS_H_
