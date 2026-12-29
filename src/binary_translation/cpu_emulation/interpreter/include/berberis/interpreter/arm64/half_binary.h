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

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_BINARY_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_BINARY_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/interpreter/arm64/half_arithmetic.h"

namespace berberis::half_arithmetic {

inline Half Divide(ThreadState* state, Half a, Half b, Half sign) {
  if ((IsInf(a) && IsInf(b)) || (IsZero(a) && IsZero(b))) return Invalid(state);
  if (IsInf(a)) return sign | kInf;
  if (IsZero(b)) {
    state->cpu.emulated_fpsr |= 1u << 1;  // DZC
    return sign | kInf;
  }
  if (IsInf(b) || IsZero(a)) return sign;

  // The significands have at most 11 bits. Even with a subnormal numerator
  // the quotient has at least 30 bits. Preserve the remainder as a sticky bit.
  auto significand = [](Half x) { return (x & 1023) | ((x & 0x7c00) ? 1024 : 0); };
  auto exponent = [](Half x) { return (x & 0x7c00) ? (x & 0x7c00) >> 10 : 1; };
  const uint64_t n = uint64_t(significand(a)) << 40;
  const uint64_t d = significand(b);
  return half_convert::Round(state,
                             sign,
                             (n / d) | ((n % d) != 0),
                             exponent(a) - exponent(b) - 40,
                             /*alternative=*/false,
                             state->cpu.cached_fpcr & kFz16);
}

inline Half Binary(ThreadState* state, HalfBinaryArgs::Op op, Half a, Half b) {
  using B = HalfBinaryArgs;
  if (IsNaN(a) || IsNaN(b)) return NaNs(state, {a, b});
  a = Flush(state, a);
  b = Flush(state, b);
  if (op == B::kAdd || op == B::kPairAdd || op == B::kSub || op == B::kAbsDiff) {
    if (op == B::kSub || op == B::kAbsDiff) b ^= kSign;
    if (IsInf(a) && IsInf(b) && a != b) return Invalid(state);
    if (IsInf(a)) return a;
    if (IsInf(b)) return b;
    return Round(state, Units(a) + Units(b), -24, SumZeroSign(state, a, b));
  }
  const Half sign = (a ^ b) & kSign;
  if (op == B::kDiv) return Divide(state, a, b, sign);
  if ((IsInf(a) && IsZero(b)) || (IsZero(a) && IsInf(b))) {
    return op == B::kMulX ? sign | 0x4000 : Invalid(state);
  }
  if (IsInf(a) || IsInf(b)) return sign | kInf;
  return Round(state, static_cast<__int128>(Units(a)) * Units(b), -48, sign);
}

using BinaryLanes = std::array<Half, 8>;

inline BinaryLanes ApplyBinary(ThreadState* state, HalfBinaryArgs args, BinaryLanes n, BinaryLanes m) {
  // FCADD changes the sign of the rotated component before NaN selection.
  if (args.rot) {
    for (unsigned i = 0; i < args.lanes; i += 2) {
      const Half real = m[i];
      m[i] = m[i + 1] ^ (args.rot == 1 ? kSign : 0);
      m[i + 1] = real ^ (args.rot == 3 ? kSign : 0);
    }
  }
  BinaryLanes result{};
  for (unsigned i = 0; i < args.lanes; ++i) {
    if (args.op == HalfBinaryArgs::kPairAdd) {
      const auto& src = 2 * i < args.lanes ? n : m;
      const unsigned j = 2 * i % args.lanes;
      result[i] = Binary(state, args.op, src[j], src[j + 1]);
    } else {
      result[i] = Binary(state, args.op, n[i], m[args.index ? args.index - 1 : i]);
      // Both operations change the sign *after* arithmetic and rounding.
      if (args.op == HalfBinaryArgs::kAbsDiff) result[i] &= 0x7fff;
      if (args.op == HalfBinaryArgs::kNegMul) result[i] ^= kSign;
    }
  }
  return result;
}

inline void RunBinary(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<HalfBinaryArgs>(packed);
  const auto n = std::bit_cast<BinaryLanes>(state->cpu.v[args.rn]);
  const auto m = std::bit_cast<BinaryLanes>(state->cpu.v[args.rm]);
  state->cpu.v[args.rd] = std::bit_cast<__uint128_t>(ApplyBinary(state, args, n, m));
}

}  // namespace berberis::half_arithmetic

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_BINARY_H_
