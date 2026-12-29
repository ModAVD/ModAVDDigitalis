// SPDX-License-Identifier: Apache-2.0

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_COMPLEX_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_COMPLEX_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/interpreter/arm64/half_fma.h"

namespace berberis {

// Rotate entire complex pairs as raw bits. This preserves signaling NaNs
// until the operation that consumes them, and never evaluates unused lanes.
using HalfPairs = uint16_t __attribute__((vector_size(16)));

inline HalfPairs RotateHalfPairs(HalfPairs m, unsigned rot) {
  if (rot & 1) m = __builtin_shufflevector(m, m, 1, 0, 3, 2, 5, 4, 7, 6);
  constexpr uint16_t s = half_arithmetic::kSign;
  switch (rot) {
    case 1: return m ^ HalfPairs{s, 0, s, 0, s, 0, s, 0};
    case 2: return m ^ HalfPairs{s, s, s, s, s, s, s, s};
    case 3: return m ^ HalfPairs{0, s, 0, s, 0, s, 0, s};
    default: return m;
  }
}

inline std::array<HalfFmaVector, 2> HalfComplexInputs(HalfComplexArgs args,
                                                     HalfFmaVector n,
                                                     HalfFmaVector m) {
  auto rhs = std::bit_cast<HalfPairs>(m);
  if (args.index) {
    using Pairs = std::array<uint32_t, 4>;
    Pairs broadcast;
    broadcast.fill(std::bit_cast<Pairs>(rhs)[args.index - 1]);
    rhs = std::bit_cast<HalfPairs>(broadcast);
  }
  rhs = RotateHalfPairs(rhs, args.rot);
  // Odd rotations select the imaginary component of Vn, even ones the real.
  const auto src = std::bit_cast<HalfPairs>(n);
  const auto lhs = (args.rot & 1) ? __builtin_shufflevector(src, src, 1, 1, 3, 3, 5, 5, 7, 7)
                                  : __builtin_shufflevector(src, src, 0, 0, 2, 2, 4, 4, 6, 6);
  return {std::bit_cast<HalfFmaVector>(lhs), std::bit_cast<HalfFmaVector>(rhs)};
}

inline HalfFmaVector HalfComplexExact(ThreadState* state,
                                      unsigned lanes,
                                      HalfFmaVector lhs,
                                      HalfFmaVector rhs,
                                      HalfFmaVector d) {
  using Lanes = std::array<uint16_t, 8>;
  const auto x = std::bit_cast<Lanes>(lhs);
  const auto y = std::bit_cast<Lanes>(rhs);
  const auto z = std::bit_cast<Lanes>(d);
  Lanes result{};
  for (unsigned i = 0; i < lanes; ++i) {
    result[i] = half_arithmetic::Fma(state, x[i], y[i], z[i]);
  }
  return std::bit_cast<HalfFmaVector>(result);
}

#if defined(__x86_64__)
// Keep the pair selection and guarded FMA in one call. The fixed width
// lets the compiler drop the inactive-lane mask for 8H.
template <unsigned kLanes>
__attribute__((target("avx2,f16c,fma")))
inline HalfFmaVector HalfComplexFast(ThreadState* state,
                                     HalfComplexArgs args,
                                     HalfFmaVector n,
                                     HalfFmaVector m,
                                     HalfFmaVector d) {
  const auto [lhs, rhs] = HalfComplexInputs(args, n, m);
  HalfFmaVector output;
  if (TryHalfFma(lhs, rhs, d, kLanes, /*halve=*/false, &output)) return output;
  return HalfComplexExact(state, kLanes, lhs, rhs, d);
}
#endif

inline HalfFmaVector HalfComplexLanes(ThreadState* state,
                                      uint32_t packed,
                                      HalfFmaVector n,
                                      HalfFmaVector m,
                                      HalfFmaVector d) {
  const auto args = std::bit_cast<HalfComplexArgs>(packed);
#if defined(__x86_64__)
  if (CanUseHalfFma(state)) {
    return args.lanes == 8 ? HalfComplexFast<8>(state, args, n, m, d)
                           : HalfComplexFast<4>(state, args, n, m, d);
  }
#endif
  const auto [lhs, rhs] = HalfComplexInputs(args, n, m);
  return HalfComplexExact(state, args.lanes, lhs, rhs, d);
}

inline void RunHalfComplex(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<HalfComplexArgs>(packed);
  auto load = [state](unsigned r) { return std::bit_cast<HalfFmaVector>(state->cpu.v[r]); };
  state->cpu.v[args.rd] = std::bit_cast<__uint128_t>(
      HalfComplexLanes(state, packed, load(args.rn), load(args.rm), load(args.rd)));
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_COMPLEX_H_
