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

#ifndef BERBERIS_INTERPRETER_ARM64_FCVTXN_H_
#define BERBERIS_INTERPRETER_ARM64_FCVTXN_H_

#include <cstdint>

#include "berberis/guest_state/guest_state.h"

namespace berberis::fcvtxn {

enum Form : uint8_t { kScalar, kLow, kHigh };

// The hardware fast path uses a normal binary32 conversion to raise IXC.
// Keep even the largest normal exponent here: depending on RC the host
// may round it to infinity, but round-to-odd need not overflow there.
constexpr int kFirst = 1023 - 126;
constexpr int kLast = 1023 + 126;

inline uint32_t Narrow(ThreadState* state, uint64_t bits) {
  auto& fpsr = state->cpu.emulated_fpsr;
  const uint32_t fpcr = state->cpu.cached_fpcr;
  const uint32_t sign = (bits >> 32) & 0x80000000u;
  const int exponent = (bits >> 52) & 0x7ff;
  constexpr uint64_t kOne = uint64_t{1} << 52;
  const uint64_t frac = bits & (kOne - 1);
  if (exponent == 0x7ff) {
    if (!frac) return sign | 0x7f800000u;
    if (!(frac & (kOne >> 1))) fpsr |= 1u;  // IOC
    return fpcr & (1u << 25) ? 0x7fc00000u : sign | 0x7fc00000u | (frac >> 29);
  }
  if (!exponent && !frac) return sign;
  if (exponent >= 1023 + 128) {
    fpsr |= (1u << 2) | (1u << 4);  // OFC and IXC.
    return sign | 0x7f7fffffu;
  }
  const bool tiny = exponent < kFirst;
  if (tiny && (fpcr & (1u << 24))) {
    // A flushed double input raises IDC. Flushing the single result
    // instead raises UFC without IXC, even for an exact subnormal.
    fpsr |= exponent ? (1u << 3) : (1u << 7);
    return sign;
  }
  const int shift = 29 + (tiny ? kFirst - exponent : 0);
  const uint64_t magnitude = exponent ? kOne | frac : frac;
  const uint32_t kept = shift >= 64 ? 0 : magnitude >> shift;
  const bool lost = shift >= 64 || (uint64_t{kept} << shift) != magnitude;
  if (lost) fpsr |= (1u << 4) | (tiny ? 1u << 3 : 0u);
  // The hidden bit supplies one unit of the biased exponent.
  return sign | ((tiny ? 0 : (exponent - kFirst) << 23) + kept) | lost;
}

inline uint64_t Apply(ThreadState* state, Form form, __uint128_t src) {
  uint64_t result = Narrow(state, static_cast<uint64_t>(src));
  if (form != kScalar) result |= uint64_t{Narrow(state, src >> 64)} << 32;
  return result;
}

inline void Run(ThreadState* state, uint32_t args) {
  auto& dst = state->cpu.v[args & 31];
  const auto form = static_cast<Form>(args >> 10);
  const uint64_t value = Apply(state, form, state->cpu.v[(args >> 5) & 31]);
  dst = form == kHigh ? (__uint128_t{value} << 64) | static_cast<uint64_t>(dst) : value;
}

}  // namespace berberis::fcvtxn

#endif  // BERBERIS_INTERPRETER_ARM64_FCVTXN_H_
