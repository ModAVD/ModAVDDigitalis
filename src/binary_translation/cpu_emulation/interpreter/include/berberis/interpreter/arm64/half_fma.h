// SPDX-License-Identifier: Apache-2.0

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_FMA_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_FMA_H_

#if defined(__x86_64__)
#include <immintrin.h>
#endif

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/interpreter/arm64/half_arithmetic.h"
#include "berberis/runtime_primitives/platform.h"

namespace berberis {

using HalfFmaVector = float __attribute__((vector_size(16)));

inline bool CanUseHalfFma(const ThreadState* state) {
#if defined(__x86_64__)
  return host_platform::kHasAVX2 && host_platform::kHasF16C && host_platform::kHasFMA &&
         !(state->cpu.cached_fpcr & ((3u << 22) | half_arithmetic::kFz16));
#else
  return false;
#endif
}

#if defined(__x86_64__)
__attribute__((target("avx2,f16c,fma")))
inline bool TryHalfFma(HalfFmaVector n,
                       HalfFmaVector m,
                       HalfFmaVector a,
                       unsigned lanes,
                       bool halve,
                       HalfFmaVector* out) {
  // No inactive operand, especially a signaling NaN, may reach F16C.
  const __m128i active = _mm_cmpgt_epi16(_mm_set1_epi16(lanes),
                                        _mm_setr_epi16(0, 1, 2, 3, 4, 5, 6, 7));
  __m128i x = _mm_and_si128(active, _mm_castps_si128(n));
  __m128i y = _mm_and_si128(active, _mm_castps_si128(m));
  __m128i z = _mm_and_si128(active, _mm_castps_si128(a));
  const __m128i inf = _mm_set1_epi16(0x7c00);
  const auto special = [inf](__m128i v) {
    return _mm_cmpeq_epi16(_mm_and_si128(v, inf), inf);
  };
  if (_mm_movemask_epi8(_mm_or_si128(special(x), _mm_or_si128(special(y), special(z))))) {
    return false;
  }
  // Keep conversions below the checks: they set guest-visible MXCSR flags.
  asm volatile("" : "+x"(x), "+x"(y), "+x"(z));
  __m256 value = _mm256_fmadd_ps(_mm256_cvtph_ps(x), _mm256_cvtph_ps(y), _mm256_cvtph_ps(z));
  if (halve) value = _mm256_mul_ps(value, _mm256_set1_ps(0.5f));

  // An exact nonzero result is at least 2^-49. A float FMA cannot overflow
  // or underflow here, and any inexact result is also inexact at half
  // precision. A double rounding can change a nearest-even result only if
  // float landed on a half midpoint. Defer tiny results and the boundary
  // itself to the exact path for Arm's before-rounding underflow rule.
  const __m256i bits = _mm256_and_si256(_mm256_castps_si256(value), _mm256_set1_epi32(0x7fffffff));
  const __m256i tiny = _mm256_and_si256(_mm256_cmpgt_epi32(bits, _mm256_setzero_si256()),
                                        _mm256_cmpgt_epi32(_mm256_set1_epi32(0x38800001), bits));
  const __m256i halfway = _mm256_cmpeq_epi32(_mm256_and_si256(bits, _mm256_set1_epi32(0x1fff)),
                                             _mm256_set1_epi32(0x1000));
  if (_mm256_movemask_ps(_mm256_castsi256_ps(_mm256_or_si256(tiny, halfway)))) return false;
  asm volatile("" : "+x"(value));
  *out = _mm_castsi128_ps(_mm256_cvtps_ph(value, _MM_FROUND_TO_NEAREST_INT));
  return true;
}
#else
inline bool TryHalfFma(HalfFmaVector, HalfFmaVector, HalfFmaVector, unsigned, bool, HalfFmaVector*) {
  return false;
}
#endif

inline HalfFmaVector FusedHalfLanes(ThreadState* state,
                                    uint32_t packed,
                                    HalfFmaVector n,
                                    HalfFmaVector m,
                                    HalfFmaVector a) {
  using Lanes = std::array<uint16_t, 8>;
  const auto args = std::bit_cast<HalfFmaArgs>(packed);
  const auto lhs = std::bit_cast<Lanes>(n);
  const auto rhs = std::bit_cast<Lanes>(m);
  const auto acc = std::bit_cast<Lanes>(a);
  if (CanUseHalfFma(state)) {
    Lanes right = rhs;
    if (args.index != HalfFmaArgs::kByLane) right.fill(rhs[args.index]);
    Lanes left = lhs;
    Lanes addend = acc;
    if (args.negate_n) {
      for (auto& lane : left) lane ^= half_arithmetic::kSign;
    }
    if (args.negate_a) {
      for (auto& lane : addend) lane ^= half_arithmetic::kSign;
    }
    HalfFmaVector output;
    if (TryHalfFma(std::bit_cast<HalfFmaVector>(left),
                   std::bit_cast<HalfFmaVector>(right),
                   std::bit_cast<HalfFmaVector>(addend),
                   args.lanes,
                   /*halve=*/false,
                   &output)) {
      return output;
    }
  }
  Lanes result{};
  for (unsigned i = 0; i < args.lanes; ++i) {
    const unsigned j = args.index == HalfFmaArgs::kByLane ? i : args.index;
    // ARM negates operands before NaN selection and rounding, including
    // the addend of FNMADD/FNMSUB. Negating a rounded sum loses signed zero.
    const uint16_t op = lhs[i] ^ (args.negate_n ? half_arithmetic::kSign : 0);
    const uint16_t addend = acc[i] ^ (args.negate_a ? half_arithmetic::kSign : 0);
    result[i] = half_arithmetic::Fma(state, op, rhs[j], addend);
  }
  return std::bit_cast<HalfFmaVector>(result);
}

inline void RunHalfFma(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<HalfFmaArgs>(packed);
  const auto n = std::bit_cast<HalfFmaVector>(state->cpu.v[args.rn]);
  const auto m = std::bit_cast<HalfFmaVector>(state->cpu.v[args.rm]);
  const auto a = std::bit_cast<HalfFmaVector>(state->cpu.v[args.ra]);
  state->cpu.v[args.rd] = std::bit_cast<__uint128_t>(FusedHalfLanes(state, packed, n, m, a));
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_FMA_H_
