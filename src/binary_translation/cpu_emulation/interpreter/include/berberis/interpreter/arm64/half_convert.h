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

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_CONVERT_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_CONVERT_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/guest_state/guest_state.h"

namespace berberis::half_convert {

constexpr uint32_t kFz = 1u << 24;
constexpr uint32_t kDn = 1u << 25;
constexpr uint32_t kAhp = 1u << 26;
constexpr uint32_t kInvalid = 1u;
constexpr uint32_t kOverflow = 1u << 2;
constexpr uint32_t kUnderflow = 1u << 3;
constexpr uint32_t kInexact = 1u << 4;
constexpr uint16_t kSign = 0x8000;

// Vector constants shared by the two x86 widening paths. Each dword
// contains two half encodings before conversion and one single after it.
struct alignas(16) WidenMasks {
  uint32_t exponent[4] = {0x7c007c00, 0x7c007c00, 0x7c007c00, 0x7c007c00};
  uint32_t step[4] = {0x04000400, 0x04000400, 0x04000400, 0x04000400};
  uint32_t nan[4] = {0x7fc00000, 0x7fc00000, 0x7fc00000, 0x7fc00000};
};

inline constexpr WidenMasks kWidenMasks{};

// Round magnitude * 2^scale once. Arm detects tininess before rounding,
// even when the rounded result is the smallest normal half.
inline uint16_t Round(ThreadState* state,
                      uint16_t sign,
                      uint64_t magnitude,
                      int scale,
                      bool alternative,
                      bool flush = false) {
  if (!magnitude) return sign;
  auto& fpsr = state->cpu.emulated_fpsr;
  const unsigned mode = (state->cpu.cached_fpcr >> 22) & 3;
  const bool away = mode == (sign ? 2u : 1u);
  const int exponent = 63 - std::countl_zero(magnitude) + scale;
  const bool tiny = exponent < -14;
  if (tiny && flush) {
    fpsr |= kUnderflow;  // FZ16 flushes before rounding, without IXC.
    return sign;
  }
  const int shift = (tiny ? -14 : exponent) - 10 - scale;
  uint64_t rounded;
  bool inexact = false;
  if (shift <= 0) {
    rounded = magnitude << -shift;
  } else {
    rounded = shift < 64 ? magnitude >> shift : 0;
    const uint64_t tail = shift <= 64 ? magnitude << (64 - shift) : 1;
    inexact = tail != 0;
    constexpr uint64_t kHalf = uint64_t{1} << 63;
    if ((away && inexact) || (mode == 0 && (tail > kHalf || (tail == kHalf && (rounded & 1))))) {
      ++rounded;
    }
  }
  // The hidden bit and a carry from rounding both contribute to the exponent.
  const uint32_t bits = (tiny ? 0 : (exponent + 14) << 10) + rounded;
  if (bits >= (alternative ? 0x8000u : 0x7c00u)) {
    if (alternative) {
      fpsr |= kInvalid;
      return sign | 0x7fff;
    }
    fpsr |= kOverflow | kInexact;
    return sign | (mode == 0 || away ? 0x7c00 : 0x7bff);
  }
  if (inexact) fpsr |= kInexact | (tiny ? kUnderflow : 0);
  return sign | bits;
}

// FCVT and FCVTN apply FZ to the source, ignore FZ16 at the destination,
// and support the alternative half format. Other FP16 operations differ.
template <typename Bits>
inline uint16_t FromFloat(ThreadState* state, Bits bits) {
  constexpr int kFrac = sizeof(Bits) == 4 ? 23 : 52;
  constexpr int kBias = sizeof(Bits) == 4 ? 127 : 1023;
  constexpr uint64_t kOne = uint64_t{1} << kFrac;
  const uint16_t sign = bits >> (sizeof(Bits) * 8 - 1) ? kSign : 0;
  const int exp = (bits >> kFrac) & (2 * kBias + 1);
  const uint64_t frac = bits & (kOne - 1);
  const uint32_t fpcr = state->cpu.cached_fpcr;
  const bool alternative = fpcr & kAhp;
  if (exp == 2 * kBias + 1) {
    if (alternative) {
      state->cpu.emulated_fpsr |= kInvalid;
      return frac ? sign : sign | 0x7fff;
    }
    if (!frac) return sign | 0x7c00;
    if (!(frac & (kOne >> 1))) state->cpu.emulated_fpsr |= kInvalid;
    return fpcr & kDn ? 0x7e00 : sign | 0x7e00 | (frac >> (kFrac - 10));
  }
  if (!exp && (fpcr & kFz)) {
    if (frac) state->cpu.emulated_fpsr |= 1u << 7;  // IDC
    return sign;
  }
  return Round(state, sign, exp ? kOne | frac : frac, (exp ? exp : 1) - kBias - kFrac, alternative);
}

enum Kind : uint8_t { kSingle, kDouble, kVector, kVectorHigh };

// x86 may detect tininess after rounding. Guard the interval from the
// largest half subnormal up to (but not including) the smallest normal.
constexpr uint32_t kBoundary = 0x387fc000u >> 14;
constexpr uint32_t kSpecialControl = kAhp | kDn | kFz;

inline uint64_t Narrow(ThreadState* state, Kind kind, __uint128_t src) {
  if (kind == kDouble) return FromFloat(state, static_cast<uint64_t>(src));
  if (kind == kSingle) return FromFloat(state, static_cast<uint32_t>(src));
  const auto words = std::bit_cast<std::array<uint32_t, 4>>(src);
  uint64_t result = 0;
  for (unsigned i = 0; i < 4; ++i) {
    result |= uint64_t{FromFloat(state, words[i])} << (16 * i);
  }
  return result;
}

inline void Run(ThreadState* state, uint32_t args) {
  auto& dst = state->cpu.v[args & 31];
  const auto kind = static_cast<Kind>(args >> 10);
  const uint64_t result = Narrow(state, kind, state->cpu.v[(args >> 5) & 31]);
  dst = kind == kVectorHigh ? (__uint128_t{result} << 64) | static_cast<uint64_t>(dst) : result;
}

// Keep the entire integer and apply the fixed-point scale to its exponent.
// Even binary64 can lose the low bit that decides a half-way case.
constexpr uint32_t IntegerOptions(bool wide, bool is_unsigned, uint8_t fbits) {
  return (wide << 8) | (is_unsigned << 7) | fbits;
}

inline uint32_t FromInteger(ThreadState* state, uint64_t raw, uint32_t options) {
  const bool wide = options & 0x100;
  const bool is_unsigned = options & 0x80;
  const int fbits = options & 0x7f;
  if (!wide) raw = is_unsigned ? static_cast<uint32_t>(raw) : uint64_t(int64_t(int32_t(raw)));
  const bool negative = !is_unsigned && (raw >> 63);
  const uint64_t magnitude = negative ? 0 - raw : raw;
  return Round(state,
               negative ? kSign : 0,
               magnitude,
               -fbits,
               /*alternative=*/false,
               state->cpu.cached_fpcr & (1u << 19));
}

inline void RunInteger(ThreadState* state, uint32_t args) {
  const unsigned rn = (args >> 5) & 31;
  const uint64_t raw = rn == 31 ? 0 : state->cpu.x[rn];
  state->cpu.v[args & 31] = FromInteger(state, raw, args >> 10);
}

}  // namespace berberis::half_convert

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_CONVERT_H_
