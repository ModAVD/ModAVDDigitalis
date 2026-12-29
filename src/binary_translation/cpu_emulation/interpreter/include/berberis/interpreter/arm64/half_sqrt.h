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

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_SQRT_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_SQRT_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/interpreter/arm64/half_arithmetic.h"

namespace berberis::half_arithmetic {

inline Half Sqrt(ThreadState* state, Half x) {
  x = Flush(state, x);
  if (IsNaN(x)) return NaNs(state, {x});
  if (IsZero(x)) return x;
  if (x & kSign) return Invalid(state);
  if (IsInf(x)) return x;

  // sqrt(Units(x) * 2^-24) = sqrt(Units(x) << 24) * 2^-24.
  // Extract one root bit per pair of radicand bits, retaining the remainder.
  uint64_t remainder = static_cast<uint64_t>(Units(x)) << 24;
  uint64_t root = 0;
  for (uint64_t bit = uint64_t{1} << 62; bit; bit >>= 2) {
    const uint64_t trial = root + bit;
    root >>= 1;
    if (remainder >= trial) {
      remainder -= trial;
      root += bit;
    }
  }
  // The smallest nonzero root is 2^-12, so bit -24 is always below
  // the rounding bit. Jam any nonzero remainder into that sticky bit.
  return half_convert::Round(state, 0, root | (remainder != 0), -24, /*alternative=*/false);
}

using SqrtLanes = std::array<Half, 8>;

inline SqrtLanes ApplySqrt(ThreadState* state, unsigned lanes, SqrtLanes src) {
  SqrtLanes out{};
  for (unsigned i = 0; i < lanes; ++i) out[i] = Sqrt(state, src[i]);
  return out;
}

inline void RunSqrt(ThreadState* state, uint32_t args) {
  const auto src = std::bit_cast<SqrtLanes>(state->cpu.v[(args >> 5) & 31]);
  state->cpu.v[args & 31] = std::bit_cast<__uint128_t>(ApplySqrt(state, args >> 10, src));
}

constexpr uint32_t kSqrtControl = kFz16 | half_convert::kDn;

}  // namespace berberis::half_arithmetic

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_SQRT_H_
