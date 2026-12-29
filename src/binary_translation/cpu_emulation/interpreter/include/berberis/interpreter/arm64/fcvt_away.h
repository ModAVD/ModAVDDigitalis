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

// FCVTAS and FCVTAU round the magnitude before applying signed or unsigned
// saturation. Avoid dependence on FPCR.RMode and spurious IXC on integral
// or invalid inputs.
inline uint64_t FcvtAway(ThreadState* state, uint32_t args, uint64_t bits) {
  const unsigned type = args & 3;
  const bool wide = args & 4;
  const bool is_unsigned = args & 8;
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

  const uint64_t mask = wide ? UINT64_MAX : UINT32_MAX;
  const uint64_t bound = is_unsigned ? (negative ? 0 : mask) : (mask >> 1) + negative;
  const int power = static_cast<int>(biased) - static_cast<int>(exp_mask >> 1);
  uint64_t magnitude = 0;
  bool inexact = false;
  if (biased != exp_mask && power < 64) {
    const uint64_t significand = one | mantissa;
    if (power < -1) {
      inexact = true;
    } else if (power < static_cast<int>(fraction)) {
      // The highest discarded bit alone decides ties away from zero.
      const unsigned shift = static_cast<int>(fraction) - power;
      magnitude = (significand >> shift) + ((significand >> (shift - 1)) & 1);
      inexact = (significand & ((uint64_t{1} << shift) - 1)) != 0;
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
