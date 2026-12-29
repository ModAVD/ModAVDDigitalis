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

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_FRINT_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_FRINT_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/interpreter/arm64/half_arithmetic.h"

namespace berberis::half_arithmetic {

// ROUNDPS immediates used by the two translators. I and X follow FPCR,
// and only X signals inexact.
constexpr int8_t kMinus = 0x09;
constexpr int8_t kPlus = 0x0a;
constexpr int8_t kExact = 0x04;
constexpr int8_t kCurrent = 0x0c;
constexpr uint32_t kFrintControl = kFz16 | half_convert::kDn;

inline Half Integral(ThreadState* state, Half input, int8_t op) {
  const Half x = Flush(state, input);
  if (IsNaN(x)) return NaNs(state, {x});
  const unsigned mag = x & 0x7fff;
  if (mag == 0 || mag >= 0x6400) return x;  // Infinity or already integral (>= 1024).
  const Half sign = x & kSign;
  const unsigned mode = op == kPlus ? 1 : op == kMinus ? 2 : (state->cpu.cached_fpcr >> 22) & 3;
  const bool away = mode == (sign ? 2u : 1u);
  if (mag < 0x3c00) {
    if (op == kExact) state->cpu.emulated_fpsr |= half_convert::kInexact;
    return sign | ((away || (mode == 0 && mag > 0x3800)) ? 0x3c00 : 0);
  }

  // At magnitude [1, 1024), exactly 1..10 low bits are fractional.
  // Adding one unit also handles a carry into the next binade.
  const unsigned unit = 1u << (25 - (mag >> 10));
  const unsigned rem = mag & (unit - 1);
  if (!rem) return x;
  if (op == kExact) state->cpu.emulated_fpsr |= half_convert::kInexact;
  const bool nearest = rem * 2 > unit || (rem * 2 == unit && (mag & unit));
  return sign | ((mag - rem) + ((away || (mode == 0 && nearest)) ? unit : 0));
}

using FrintLanes = std::array<Half, 8>;

inline FrintLanes ApplyFrint(ThreadState* state, uint32_t args, FrintLanes src) {
  FrintLanes out{};
  for (unsigned i = 0; i < (args & 15); ++i) out[i] = Integral(state, src[i], args >> 4);
  return out;
}

inline void RunFrint(ThreadState* state, uint32_t args) {
  const auto src = std::bit_cast<FrintLanes>(state->cpu.v[(args >> 5) & 31]);
  state->cpu.v[args & 31] = std::bit_cast<__uint128_t>(ApplyFrint(state, args >> 10, src));
}

}  // namespace berberis::half_arithmetic

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_FRINT_H_
