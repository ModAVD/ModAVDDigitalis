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

#include <array>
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
// unsigned one, so that no negative input passes.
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

// The first four modes have the rmode encoding of FCVT[NPMZ][SU].
enum class FcvtRound { kNearest, kUp, kDown, kZero, kAway };

// The JITs use CVTT for truncation and ROUND with precision exceptions
// enabled for the other modes. ARM's +inf/-inf encodings are reversed.
constexpr int8_t FcvtRoundImm(FcvtRound mode) {
  return mode == FcvtRound::kNearest ? 0 : mode == FcvtRound::kUp ? 2 : 1;
}

template <typename Op>
constexpr FcvtRound FcvtVectorRound(Op op) {
  if (op == Op::kFcvtnsV || op == Op::kFcvtnuV) return FcvtRound::kNearest;
  if (op == Op::kFcvtpsV || op == Op::kFcvtpuV) return FcvtRound::kUp;
  if (op == Op::kFcvtmsV || op == Op::kFcvtmuV) return FcvtRound::kDown;
  return FcvtRound::kZero;
}

// First out-of-range input magnitude on each side, in the original
// binary32/64 format. Check these bits before MUL or ROUND: a lane that
// saturates must not raise a spurious overflow or inexact exception.
struct FcvtLimits {
  uint64_t positive;
  uint64_t negative;

  // Use the high word of a D conservatively. A smaller positive
  // magnitude also fits on the signed negative side. For unsigned X
  // tighten the upper exponent by one so a signed CVTT works directly.
  constexpr int32_t DirectEnd(bool is_double, bool unsigned_x) const {
    const int32_t end = static_cast<int32_t>(is_double ? positive >> 32 : positive);
    return end - (unsigned_x ? (is_double ? 0x00100000 : 0x00800000) : 0);
  }
};

constexpr FcvtLimits GetFcvtLimits(bool is_double,
                                   bool wide,
                                   bool is_unsigned,
                                   FcvtRound mode,
                                   unsigned fbits = 0) {
  const unsigned fraction = is_double ? 52 : 23;
  const unsigned bias = is_double ? 1023 : 127;
  const unsigned power = (wide ? 64 : 32) - !is_unsigned;
  uint64_t positive = uint64_t{bias + power - fbits} << fraction;
  uint64_t negative = positive + 1;
  if (is_unsigned) {
    // For unsigned results, -0.5 ties to zero. Ceil and truncation
    // also accept negative fractions strictly above -1.
    const uint64_t unit = uint64_t{bias - fbits} << fraction;
    negative = mode == FcvtRound::kDown ? 1
               : mode == FcvtRound::kNearest ? (uint64_t{bias - 1} << fraction) + 1
                                              : unit;
  }
  // Only D -> W can represent fractions at the upper limit. Immediately
  // below a power of two there are twice as many encodings per unit.
  if (is_double && !wide) {
    const uint64_t step = uint64_t{1} << (fraction - power);
    if (mode == FcvtRound::kNearest) positive -= step;
    if (mode == FcvtRound::kUp) positive -= 2 * step - 1;
    if (!is_unsigned) {
      if (mode == FcvtRound::kNearest) negative += step / 2;
      if (mode == FcvtRound::kZero || mode == FcvtRound::kUp) negative += step - 1;
    }
  }
  return {positive, negative};
}

// Four S lanes share a scale. Keep the constants next to each other so
// both JITs can load them from one base without GP -> SIMD broadcasts.
struct alignas(16) FcvtLaneFactors {
  using Lanes = std::array<uint32_t, 4>;
  static constexpr Lanes Splat(uint32_t v) { return {v, v, v, v}; }

  Lanes split;     // 2^(31 - fbits)
  Lanes upper;     // 2^(32 - fbits)
  Lanes opposite;  // -upper
  Lanes scale;     // 2^fbits
  Lanes lower;     // lower boundary for unsigned results
};

// Shift off the sign, then map unsigned (0, 2 * min_normal) to
// signed [INT_MIN + 1, 0x80ffffff). Both signed zeros map to INT_MAX.
struct alignas(16) FpSubnormalTest {
  FcvtLaneFactors::Lanes bias = FcvtLaneFactors::Splat(0x7fffffff);
  FcvtLaneFactors::Lanes end = FcvtLaneFactors::Splat(0x80ffffff);
  std::array<uint64_t, 2> bias64{0x7fffffffffffffff, 0x7fffffffffffffff};
  std::array<uint64_t, 2> end64{0x801fffffffffffff, 0x801fffffffffffff};
};

inline constexpr FpSubnormalTest kFpSubnormalTest{};

inline const FcvtLaneFactors& GetFcvtLaneFactors(unsigned fbits, FcvtRound mode) {
  // Only truncation has scaled forms. Nearest and floor use different
  // lower bounds (-0.5 and 0, both inclusive).
  static constexpr auto factors = [] {
    std::array<FcvtLaneFactors, 35> rows{};
    for (unsigned i = 0; i < rows.size(); ++i) {
      const unsigned n = i <= 32 ? i : 0;
      const uint32_t bound = (127 + 32 - n) << 23;
      const uint32_t lower = i == 33 ? 0xbf000000u
                             : i == 34 ? 0
                                       : 0x80000000u | ((127 - n) << 23);
      rows[i] = {FcvtLaneFactors::Splat((127 + 31 - n) << 23),
                 FcvtLaneFactors::Splat(bound),
                 FcvtLaneFactors::Splat(bound | 0x80000000u),
                 FcvtLaneFactors::Splat((127 + n) << 23),
                 FcvtLaneFactors::Splat(lower)};
    }
    return rows;
  }();
  return factors[mode == FcvtRound::kNearest ? 33 : mode == FcvtRound::kDown ? 34 : fbits];
}

// Scale the exponent before rounding. Converting via a floating product
// would raise OFC on large inputs. Invalid replaces inexact for this
// lane only, never an earlier lane's flags.
inline uint64_t FcvtInteger(ThreadState* state,
                            unsigned type,
                            unsigned width,
                            bool is_unsigned,
                            FcvtRound mode,
                            uint64_t bits,
                            int fbits = 0) {
  const unsigned fraction = type == 3 ? 10 : type == 0 ? 23 : 52;
  const unsigned exponent = type == 3 ? 5 : type == 0 ? 8 : 11;
  const unsigned exp_mask = (1u << exponent) - 1;
  const bool negative = (bits >> (fraction + exponent)) & 1;
  const unsigned biased = (bits >> fraction) & exp_mask;
  const uint64_t one = uint64_t{1} << fraction;
  const uint64_t mantissa = bits & (one - 1);
  auto& fpsr = state->cpu.emulated_fpsr;
  if (biased == 0) {
    if (!mantissa) return 0;
    if (state->cpu.cached_fpcr & (1u << (type == 3 ? 19 : 24))) {
      if (type != 3) fpsr |= 1u << 7;  // Flushing a half does not set IDC.
      return 0;
    }
  }

  const uint64_t mask = UINT64_MAX >> (64 - width);
  const uint64_t bound = is_unsigned ? (negative ? 0 : mask) : (mask >> 1) + negative;
  const int power = static_cast<int>(biased ? biased : 1) - static_cast<int>(exp_mask >> 1) + fbits;
  if (biased != exp_mask && power < 64) {
    const uint64_t significand = (biased ? one : 0) | mantissa;
    uint64_t magnitude = 0;
    bool inexact = false;
    if (power < -1) {
      inexact = true;
    } else if (power < static_cast<int>(fraction)) {
      const unsigned shift = static_cast<int>(fraction) - power;
      const uint64_t half = uint64_t{1} << (shift - 1);
      const uint64_t remainder = significand & (2 * half - 1);
      magnitude = significand >> shift;
      inexact = remainder != 0;
      if (mode == FcvtRound::kNearest || mode == FcvtRound::kAway) {
        if (remainder > half || (remainder == half && (mode == FcvtRound::kAway || (magnitude & 1)))) {
          ++magnitude;
        }
      }
    } else {
      magnitude = significand << (power - fraction);
    }
    if (inexact && mode == (negative ? FcvtRound::kDown : FcvtRound::kUp)) ++magnitude;
    if (magnitude <= bound) {
      if (inexact) fpsr |= 1u << 4;
      return (negative ? -magnitude : magnitude) & mask;
    }
  }

  fpsr |= 1u;
  if (biased == exp_mask && mantissa) return 0;
  return (negative ? -bound : bound) & mask;
}

inline uint64_t FcvtNearest(ThreadState* state,
                            unsigned type,
                            unsigned width,
                            bool is_unsigned,
                            bool ties_away,
                            uint64_t bits) {
  return FcvtInteger(state, type, width, is_unsigned,
                     ties_away ? FcvtRound::kAway : FcvtRound::kNearest, bits);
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
