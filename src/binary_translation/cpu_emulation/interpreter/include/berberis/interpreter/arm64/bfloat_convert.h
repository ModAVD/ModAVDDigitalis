// SPDX-License-Identifier: Apache-2.0

#ifndef BERBERIS_INTERPRETER_ARM64_BFLOAT_CONVERT_H_
#define BERBERIS_INTERPRETER_ARM64_BFLOAT_CONVERT_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/guest_state/guest_state.h"

namespace berberis {

// BFCVT narrows binary32 directly. Unlike BFDOT, conversion obeys
// FPCR.RMode, FZ and DN and accumulates exceptions in FPSR.
inline uint16_t NarrowBfloat(uint32_t bits, uint32_t fpcr, uint32_t& fpsr) {
  constexpr uint32_t kInf = 0x7f800000u;
  const uint32_t magnitude = bits & 0x7fffffffu;
  uint16_t result = bits >> 16;
  if (magnitude > kInf) {
    if (!(bits & 0x00400000u)) fpsr |= 1u;  // IOC
    return (fpcr & (1u << 25)) ? 0x7fc0u : result | 0x40u;
  }
  const bool tiny = magnitude < 0x00800000u;
  if (tiny && (fpcr & (1u << 24))) {
    if (magnitude) fpsr |= 1u << 7;  // IDC
    return result & 0x8000u;
  }

  const uint16_t tail = bits;
  if (!tail) return result;
  fpsr |= 1u << 4;  // IXC
  if (tiny) fpsr |= 1u << 3;  // UFC, including a carry into the smallest normal.
  const unsigned mode = (fpcr >> 22) & 3;
  const bool increment = mode == 0 ? (tail > 0x8000u || (tail == 0x8000u && (result & 1)))
                                   : mode == ((bits >> 31) ? 2u : 1u);
  if (increment) ++result;
  if ((result & 0x7fffu) == 0x7f80u) fpsr |= 1u << 2;  // OFC
  return result;
}

enum class BfcvtForm : uint32_t { kScalar, kLow, kHigh };

constexpr uint32_t PackBfcvtArgs(unsigned rd, unsigned rn, BfcvtForm form) {
  return rd | (rn << 5) | (static_cast<uint32_t>(form) << 10);
}

using BfcvtVector = float __attribute__((vector_size(16)));

inline BfcvtVector ConvertBfloat(ThreadState* state, uint32_t args, BfcvtVector d, BfcvtVector n) {
  const auto form = static_cast<BfcvtForm>(args >> 10);
  const auto src = std::bit_cast<std::array<uint32_t, 4>>(n);
  using Lanes = std::array<uint16_t, 8>;
  Lanes result = form == BfcvtForm::kHigh ? std::bit_cast<Lanes>(d) : Lanes{};
  const unsigned first = form == BfcvtForm::kHigh ? 4 : 0;
  const unsigned count = form == BfcvtForm::kScalar ? 1 : 4;
  for (unsigned i = 0; i < count; ++i) {
    result[first + i] = NarrowBfloat(src[i], state->cpu.cached_fpcr, state->cpu.emulated_fpsr);
  }
  return std::bit_cast<BfcvtVector>(result);
}

inline void RunBfcvt(ThreadState* state, uint32_t args) {
  auto& d = state->cpu.v[args & 31];
  const auto n = std::bit_cast<BfcvtVector>(state->cpu.v[(args >> 5) & 31]);
  d = std::bit_cast<__uint128_t>(ConvertBfloat(state, args, std::bit_cast<BfcvtVector>(d), n));
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_BFLOAT_CONVERT_H_
