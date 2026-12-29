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

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_FIXED_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_FIXED_H_

#include <bit>
#include <cstdint>

#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/interpreter/arm64/half_convert.h"

namespace berberis::half_convert {

// Scalar SIMD fixed-point conversions read and write just a halfword.
inline uint32_t ConvertFixed(ThreadState* state, uint32_t raw, uint32_t packed) {
  const auto args = std::bit_cast<HalfFixedArgs>(packed);
  const uint16_t bits = raw;
  if (!args.to_integer) {
    const int32_t value = args.is_unsigned ? bits : static_cast<int16_t>(bits);
    return FromInteger(state, value, IntegerOptions(false, args.is_unsigned, args.fbits));
  }

  // FCVTZS/U round toward zero regardless of FPCR.RMode. Scale the
  // significand by adjusting its exponent, without rounding to half first.
  const unsigned exp = (bits >> 10) & 31;
  const unsigned frac = bits & 1023;
  const bool negative = bits & kSign;
  auto& flags = state->cpu.emulated_fpsr;
  if (exp == 31 && frac) {
    flags |= kInvalid;
    return 0;
  }
  if (!exp && (state->cpu.cached_fpcr & (1u << 19))) return 0;
  const uint32_t significand = exp ? 1024 + frac : frac;
  const int shift = (exp ? static_cast<int>(exp) : 1) - 25 + args.fbits;
  const uint32_t limit = args.is_unsigned ? (negative ? 0 : 65535) : (negative ? 32768 : 32767);
  // Finite shifts are in [-23, 21], so the scaled magnitude fits in 32 bits.
  if (exp == 31) {
    flags |= kInvalid;
    return static_cast<uint16_t>(negative ? -limit : limit);
  }
  const uint32_t magnitude = shift < 0 ? significand >> -shift : significand << shift;
  if (magnitude > limit) {
    flags |= kInvalid;
    return static_cast<uint16_t>(negative ? -limit : limit);
  }
  if (shift < 0 && (magnitude << -shift) != significand) flags |= kInexact;
  return static_cast<uint16_t>(negative ? -magnitude : magnitude);
}

inline void RunFixed(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<HalfFixedArgs>(packed);
  state->cpu.v[args.rd] = ConvertFixed(state, static_cast<uint16_t>(state->cpu.v[args.rn]), packed);
}

}  // namespace berberis::half_convert

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_FIXED_H_
