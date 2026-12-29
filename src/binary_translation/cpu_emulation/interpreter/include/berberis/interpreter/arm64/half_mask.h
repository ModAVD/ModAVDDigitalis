// SPDX-License-Identifier: Apache-2.0

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_MASK_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_MASK_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/interpreter/arm64/half_compare.h"

namespace berberis {

using HalfMaskVector = float __attribute__((vector_size(16)));

inline HalfMaskVector CompareHalfLanes(ThreadState* state,
                                       uint32_t packed,
                                       HalfMaskVector n,
                                       HalfMaskVector m) {
  using half_compare::Result;
  using Lanes = std::array<uint16_t, 8>;
  const auto args = std::bit_cast<HalfMaskArgs>(packed);
  const auto lhs = std::bit_cast<Lanes>(n);
  const auto rhs = std::bit_cast<Lanes>(m);
  // FACGE and FACGT compare magnitudes. Clear only the sign bits,
  // leaving signaling NaNs and FZ16 handling to the same comparison.
  const bool absolute =
      args.predicate == HalfMaskArgs::kAbsGe || args.predicate == HalfMaskArgs::kAbsGt;
  const uint16_t mask = absolute ? 0x7fff : 0xffff;
  Lanes result{};
  for (unsigned i = 0; i < args.lanes; ++i) {
    // FCMEQ raises IOC only for signaling NaNs. Ordered comparisons
    // raise it for either kind, even if the result mask is already zero.
    const Result order = half_compare::Compare(lhs[i] & mask,
                                                args.zero ? 0 : (rhs[i] & mask),
                                                args.predicate != HalfMaskArgs::kEq,
                                                state->cpu.cached_fpcr,
                                                state->cpu.emulated_fpsr);
    bool match = false;
    switch (args.predicate) {
      case HalfMaskArgs::kEq: match = order == Result::kEqual; break;
      case HalfMaskArgs::kAbsGe:
      case HalfMaskArgs::kGe: match = order == Result::kGreater || order == Result::kEqual; break;
      case HalfMaskArgs::kAbsGt:
      case HalfMaskArgs::kGt: match = order == Result::kGreater; break;
      case HalfMaskArgs::kLe: match = order == Result::kLess || order == Result::kEqual; break;
      case HalfMaskArgs::kLt: match = order == Result::kLess; break;
    }
    result[i] = match ? 0xffff : 0;
  }
  return std::bit_cast<HalfMaskVector>(result);
}

inline void RunHalfCompareMask(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<HalfMaskArgs>(packed);
  const auto n = std::bit_cast<HalfMaskVector>(state->cpu.v[args.rn]);
  const auto m = std::bit_cast<HalfMaskVector>(state->cpu.v[args.rm]);
  state->cpu.v[args.rd] = std::bit_cast<__uint128_t>(CompareHalfLanes(state, packed, n, m));
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_MASK_H_
