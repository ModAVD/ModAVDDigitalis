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

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_MIN_MAX_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_MIN_MAX_H_

#include <array>
#include <bit>
#include <cstdint>

#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/guest_state/guest_state.h"

namespace berberis {

// FMAXNM / FMINNM must classify the original half bits. Widening through
// F16C would quiet a signalling NaN before we know which operand wins.
inline uint16_t HalfMinMaxNumberLane(uint16_t a,
                                     uint16_t b,
                                     bool is_min,
                                     uint32_t fpcr,
                                     uint32_t& fpsr) {
  constexpr uint16_t kInf = 0x7c00;
  constexpr uint16_t kQuiet = 0x0200;
  constexpr uint16_t kDefaultNaN = kInf | kQuiet;
  if (fpcr & (1u << 19)) {  // FZ16 preserves the sign and does not set IDC.
    if ((a & 0x7fff) < 0x0400) a &= 0x8000;
    if ((b & 0x7fff) < 0x0400) b &= 0x8000;
  }
  const bool nan_a = (a & 0x7fff) > kInf;
  const bool nan_b = (b & 0x7fff) > kInf;
  const bool signal_a = nan_a && !(a & kQuiet);
  const bool signal_b = nan_b && !(b & kQuiet);
  if (signal_a || signal_b || (nan_a && nan_b)) {
    if (signal_a || signal_b) fpsr |= 1u;       // IOC
    if (fpcr & (1u << 25)) return kDefaultNaN;  // DN
    return ((signal_b && !signal_a) ? b : a) | kQuiet;
  }
  if (nan_a) return b;
  if (nan_b) return a;

  // Reverse the magnitude ordering of negatives and put -0 just below +0.
  auto key = [](uint16_t x) { return x ^ ((x & 0x8000) ? 0xffff : 0x8000); };
  return ((key(a) < key(b)) == is_min) ? a : b;
}

using HalfLanes = std::array<uint16_t, 8>;

inline HalfLanes HalfMinMaxNumberResult(ThreadState* state,
                                        HalfMinMaxArgs args,
                                        HalfLanes n,
                                        HalfLanes m) {
  auto combine = [&](uint16_t a, uint16_t b) {
    return HalfMinMaxNumberLane(
        a, b, args.is_min, state->cpu.cached_fpcr, state->cpu.emulated_fpsr);
  };
  HalfLanes result{};
  const unsigned lanes = args.lanes;
  switch (args.form) {
    case HalfMinMaxArgs::kElementwise:
      for (unsigned i = 0; i < lanes; ++i) result[i] = combine(n[i], m[i]);
      break;
    case HalfMinMaxArgs::kPairwise:
      for (unsigned i = 0; i < lanes / 2; ++i) {
        result[i] = combine(n[2 * i], n[2 * i + 1]);
        result[lanes / 2 + i] = combine(m[2 * i], m[2 * i + 1]);
      }
      break;
    case HalfMinMaxArgs::kReduce:
      // Arm reduces adjacent pairs in a tree. A quieted signalling NaN
      // can lose to a number in the next round, so order matters.
      for (unsigned count = lanes; count > 1; count /= 2) {
        for (unsigned i = 0; i < count / 2; ++i) n[i] = combine(n[2 * i], n[2 * i + 1]);
      }
      result[0] = n[0];
      break;
  }
  return result;
}

inline void RunHalfMinMaxNumber(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<HalfMinMaxArgs>(packed);
  const auto n = std::bit_cast<HalfLanes>(state->cpu.v[args.rn]);
  const auto m = std::bit_cast<HalfLanes>(state->cpu.v[args.rm]);
  state->cpu.v[args.rd] = std::bit_cast<__uint128_t>(HalfMinMaxNumberResult(state, args, n, m));
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_MIN_MAX_H_
