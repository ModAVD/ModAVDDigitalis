// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//      http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef BERBERIS_INTERPRETER_ARM64_FCVT_AWAY_H_
#define BERBERIS_INTERPRETER_ARM64_FCVT_AWAY_H_

#include <cstdint>

#include "berberis/guest_state/guest_state.h"

namespace berberis {

template <typename Args>
constexpr uint32_t PackFcvtAwayArgs(const Args& args) {
  return args.ftype | (args.sf << 2) | ((args.op & 1) << 3) | (args.rn << 4) | (args.rd << 9);
}

// SIMD scalar S and D use the same width for the input and the result.
template <typename Args>
constexpr uint32_t PackSimdFcvtAwayArgs(const Args& args) {
  using O = decltype(args.opcode);
  return args.size | (args.size << 2) | ((args.opcode == O::kFcvtau) << 3) |
         (args.rn << 4) | (args.rd << 9);
}

// JITs convert ordinary S and D inputs inline, as trunc(2 * x) - trunc(x) in
// 64-bit integers. Doubling a normal x is exact in every rounding mode. The
// truncated double is 2 * trunc(x), plus one away from zero from the midpoint
// on. Truncating x raises IXC unless x is an integer, as Arm does. The other
// steps raise no other flag.
//
// This needs a normal x with |x| < 2^62, and a rounded value in the range of
// the destination. Compare the upper word of a D, or an S, as an unsigned
// number: without its sign for a signed destination, and with it for an
// unsigned one, where every negative input is out of range.
struct FcvtAwayRange {
  int32_t first;  // the smallest normal number
  int32_t size;
};
constexpr FcvtAwayRange GetFcvtAwayRange(bool is_double, bool wide, bool is_unsigned) {
  const int32_t first = is_double ? 0x00100000 : 0x00800000;
  const int32_t end = wide          ? (is_double ? 0x43d00000 : 0x5e800000)   // 2^62
                      : is_unsigned ? (is_double ? 0x41efffff : 0x4f800000)   // 2^32 - 2048, 2^32
                                    : (is_double ? 0x41dfffff : 0x4f000000);  // 2^31 - 1024, 2^31
  return {first, end - first};
}

// Round the magnitude before saturation, independently of FPCR.RMode.
// FCVTN selects ties to even and FCVTA selects ties away from zero.
inline uint64_t FcvtNearest(ThreadState* state,
                            unsigned type,
                            unsigned width,
                            bool is_unsigned,
                            bool ties_away,
                            uint64_t bits) {
  const unsigned fraction = type == 3 ? 10 : type == 0 ? 23 : 52;
  const unsigned exponent = type == 3 ? 5 : type == 0 ? 8 : 11;
  const unsigned exp_mask = (1u << exponent) - 1;
  const bool negative = (bits >> (fraction + exponent)) & 1;
  const unsigned biased = (bits >> fraction) & exp_mask;
  const uint64_t one = uint64_t{1} << fraction;
  const uint64_t mantissa = bits & (one - 1);
  auto& fpsr = state->cpu.emulated_fpsr;
  if (biased == 0) {
    if (mantissa) {
      const bool flush = state->cpu.cached_fpcr & (1u << (type == 3 ? 19 : 24));
      // A flushed half subnormal does not signal IDC.
      if (!flush) fpsr |= 1u << 4;
      else if (type != 3) fpsr |= 1u << 7;
    }
    return 0;
  }

  const uint64_t mask = UINT64_MAX >> (64 - width);
  const uint64_t bound = is_unsigned ? (negative ? 0 : mask) : (mask >> 1) + negative;
  const int power = static_cast<int>(biased) - static_cast<int>(exp_mask >> 1);
  uint64_t magnitude = 0;
  bool inexact = false;
  if (biased != exp_mask && power < 64) {
    const uint64_t significand = one | mantissa;
    if (power < -1) {
      inexact = true;
    } else if (power < static_cast<int>(fraction)) {
      // The shift is 1..53. At an exact midpoint only a retained
      // odd low bit is incremented for round-to-even.
      const unsigned shift = static_cast<int>(fraction) - power;
      const uint64_t half = uint64_t{1} << (shift - 1);
      const uint64_t remainder = significand & (2 * half - 1);
      magnitude = significand >> shift;
      if (remainder > half || (remainder == half && (ties_away || (magnitude & 1)))) ++magnitude;
      inexact = remainder != 0;
    } else {
      magnitude = significand << (power - fraction);
    }
    if (magnitude <= bound) {
      if (inexact) fpsr |= 1u << 4;
      return (negative ? -magnitude : magnitude) & mask;
    }
  }

  fpsr |= 1u;  // IOC replaces IXC for this conversion.
  if (biased == exp_mask && mantissa) return 0;
  return (negative ? -bound : bound) & mask;
}

inline uint64_t FcvtAway(ThreadState* state, uint32_t args, uint64_t bits) {
  return FcvtNearest(state, args & 3, (args & 4) ? 64 : 32, args & 8, true, bits);
}

inline void RunFcvtAway(ThreadState* state, uint32_t args) {
  const unsigned rd = args >> 9;
  const unsigned rn = (args >> 4) & 31;
  const uint64_t result = FcvtAway(state, args, static_cast<uint64_t>(state->cpu.v[rn]));
  if (rd != 31) state->cpu.x[rd] = result;
}

inline void RunSimdFcvtAway(ThreadState* state, uint32_t args) {
  // V31 is an ordinary vector register. Read before writing for Vd == Vn.
  const unsigned rn = (args >> 4) & 31;
  state->cpu.v[args >> 9] = FcvtAway(state, args, static_cast<uint64_t>(state->cpu.v[rn]));
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_FCVT_AWAY_H_
