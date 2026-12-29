// SPDX-License-Identifier: Apache-2.0

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_STEP_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_STEP_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/interpreter/arm64/half_arithmetic.h"
#include "berberis/interpreter/arm64/half_fma.h"

namespace berberis {

inline HalfFmaVector HalfStepLanes(ThreadState* state,
                                    uint32_t packed,
                                    HalfFmaVector n,
                                    HalfFmaVector m) {
  using namespace half_arithmetic;
  using Lanes = std::array<Half, 8>;
  const auto args = std::bit_cast<HalfStepArgs>(packed);
  const auto lhs = std::bit_cast<Lanes>(n);
  const auto rhs = std::bit_cast<Lanes>(m);
  const Half constant = args.rsqrt ? 0x4200 : 0x4000;  // 3 or 2.
  if (CanUseHalfFma(state)) {
    Lanes negated = lhs;
    for (auto& lane : negated) lane ^= kSign;
    Lanes addend;
    addend.fill(constant);
    HalfFmaVector output;
    if (TryHalfFma(std::bit_cast<HalfFmaVector>(negated),
                   m,
                   std::bit_cast<HalfFmaVector>(addend),
                   args.lanes,
                   args.rsqrt,
                   &output)) {
      return output;
    }
  }
  Lanes result{};
  for (unsigned i = 0; i < args.lanes; ++i) {
    const Half a = Flush(state, lhs[i]);
    const Half b = Flush(state, rhs[i]);
    // A zero times an infinity is a prescribed positive constant, without IOC.
    if ((IsZero(a) && IsInf(b)) || (IsInf(a) && IsZero(b))) {
      result[i] = args.rsqrt ? 0x3e00 : 0x4000;  // 1.5 or 2.
      continue;
    }
    // Negate the first operand before NaN processing. Round (3 - a*b)/2
    // or 2 - a*b directly to half, even when the product exceeds half range.
    result[i] = Fma(state, a ^ kSign, b, constant, args.rsqrt);
  }
  return std::bit_cast<HalfFmaVector>(result);
}

inline void RunHalfStep(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<HalfStepArgs>(packed);
  const auto n = std::bit_cast<HalfFmaVector>(state->cpu.v[args.rn]);
  const auto m = std::bit_cast<HalfFmaVector>(state->cpu.v[args.rm]);
  state->cpu.v[args.rd] = std::bit_cast<__uint128_t>(HalfStepLanes(state, packed, n, m));
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_STEP_H_
