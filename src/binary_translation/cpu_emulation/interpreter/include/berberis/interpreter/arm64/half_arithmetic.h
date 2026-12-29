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

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_ARITHMETIC_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_ARITHMETIC_H_

#include <cstdint>
#include <initializer_list>

#include "berberis/interpreter/arm64/half_convert.h"

namespace berberis::half_arithmetic {

using Half = uint16_t;
using half_convert::kSign;
constexpr Half kInf = 0x7c00;
constexpr Half kQuiet = 0x0200;
constexpr Half kDefaultNaN = kInf | kQuiet;
constexpr uint32_t kFz16 = 1u << 19;

constexpr bool IsZero(Half x) { return (x & 0x7fff) == 0; }
constexpr bool IsInf(Half x) { return (x & 0x7fff) == kInf; }
constexpr bool IsNaN(Half x) { return (x & 0x7fff) > kInf; }
constexpr bool IsSignaling(Half x) { return IsNaN(x) && !(x & kQuiet); }

inline Half Flush(ThreadState* state, Half x) {
  // FZ16 preserves the sign of the input and does not raise IDC.
  return (state->cpu.cached_fpcr & kFz16) && (x & 0x7fff) < 0x0400 ? x & kSign : x;
}

inline Half Invalid(ThreadState* state) {
  state->cpu.emulated_fpsr |= half_convert::kInvalid;
  return kDefaultNaN;
}

// Pass the operands in architectural order. A signaling NaN wins over
// every quiet NaN, even if DN replaces the payload.
inline Half NaNs(ThreadState* state, std::initializer_list<Half> operands) {
  Half result = 0;
  for (Half x : operands) {
    if (IsSignaling(x)) {
      state->cpu.emulated_fpsr |= half_convert::kInvalid;
      result = x | kQuiet;
      break;
    }
    if (!result && IsNaN(x)) result = x;
  }
  return state->cpu.cached_fpcr & half_convert::kDn ? kDefaultNaN : result;
}

// Every finite half is an integer multiple of 2^-24, with |units| < 2^40.
constexpr int64_t Units(Half x) {
  const unsigned exp = (x >> 10) & 31;
  const int64_t frac = x & 0x03ff;
  const int64_t units = exp ? (0x0400 | frac) << (exp - 1) : frac;
  return x & kSign ? -units : units;
}

inline Half SumZeroSign(ThreadState* state, Half a, Half b) {
  if (!((a ^ b) & kSign)) return a & kSign;
  return ((state->cpu.cached_fpcr >> 22) & 3) == 2 ? kSign : 0;
}

inline Half Round(ThreadState* state, __int128 value, int scale, Half zero_sign) {
  if (!value) return zero_sign;
  __uint128_t magnitude = value < 0 ? -value : value;
  // A fused product plus an addend fits in 80 bits at scale -48
  // (-49 for FRSQRTS). Keep a sticky bit below the last rounding bit.
  if (magnitude >> 64) {
    magnitude = (magnitude >> 16) | ((magnitude & 0xffff) != 0);
    scale += 16;
  }
  return half_convert::Round(state,
                             value < 0 ? kSign : 0,
                             static_cast<uint64_t>(magnitude),
                             scale,
                             /*alternative=*/false,
                             state->cpu.cached_fpcr & kFz16);
}

// Compute a*b+c, with any instruction-specific negations already applied.
// FRSQRTS halves the exact sum before rounding.
inline Half Fma(ThreadState* state, Half a, Half b, Half c, bool halve = false) {
  a = Flush(state, a);
  b = Flush(state, b);
  c = Flush(state, c);
  if ((IsInf(a) && IsZero(b)) || (IsZero(a) && IsInf(b))) {
    if (IsSignaling(c)) return NaNs(state, {c});
    return Invalid(state);
  }
  if (IsNaN(a) || IsNaN(b) || IsNaN(c)) return NaNs(state, {c, a, b});
  const Half sign = (a ^ b) & kSign;
  if (IsInf(a) || IsInf(b)) {
    if (IsInf(c) && ((c ^ sign) & kSign)) return Invalid(state);
    return sign | kInf;
  }
  if (IsInf(c)) return c;
  const __int128 product = static_cast<__int128>(Units(a)) * Units(b);
  const __int128 sum = product + static_cast<__int128>(Units(c)) * (1 << 24);
  return Round(state, sum, halve ? -49 : -48, SumZeroSign(state, sign, c));
}

}  // namespace berberis::half_arithmetic

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_ARITHMETIC_H_
