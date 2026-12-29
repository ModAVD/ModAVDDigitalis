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

#ifndef BERBERIS_INTERPRETER_ARM64_FJCVTZS_H_
#define BERBERIS_INTERPRETER_ARM64_FJCVTZS_H_

#include <cstdint>

#include "berberis/guest_state/guest_state.h"

namespace berberis {

// FJCVTZS truncates and takes the low 32 bits, even on signed overflow.
// Z requires exact conversion, including the sign of zero.
inline void RunFjcvtzs(ThreadState* state, uint32_t args) {
  auto& cpu = state->cpu;
  const unsigned rd = args & 31;
  const uint64_t bits = cpu.v[args >> 5];
  const bool negative = bits >> 63;
  const int power = static_cast<int>((bits >> 52) & 0x7ff) - 1023;
  const uint64_t one = uint64_t{1} << 52;
  const uint64_t fraction = bits & (one - 1);
  uint32_t result = 0;
  cpu.flags = 0;
  if (power == -1023 && !fraction) {
    if (!negative) cpu.flags = CPUState::kFlagZero;
  } else if (power == -1023 && (cpu.cached_fpcr & (1u << 24))) {
    cpu.emulated_fpsr |= 1u << 7;  // IDC. A flushed input is not exact.
  } else if (power < 0) {
    cpu.emulated_fpsr |= 1u << 4;  // Nonzero magnitude below one.
  } else if (power >= 52) {
    // At 2^84 and above all finite doubles are multiples of 2^32.
    // Infinity and NaN also produce zero and signal invalid.
    if (power < 84) result = static_cast<uint32_t>(fraction) << (power - 52);
    cpu.emulated_fpsr |= 1u;
  } else {
    const int shift = 52 - power;
    const uint64_t magnitude = (one | fraction) >> shift;
    result = static_cast<uint32_t>(magnitude);
    if (magnitude > (negative ? 0x80000000u : 0x7fffffffu)) {
      cpu.emulated_fpsr |= 1u;  // IOC takes precedence over IXC.
    } else if (fraction & ((uint64_t{1} << shift) - 1)) {
      cpu.emulated_fpsr |= 1u << 4;
    } else {
      cpu.flags = CPUState::kFlagZero;
    }
  }
  if (rd != 31) cpu.x[rd] = negative ? -result : result;
}

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_FJCVTZS_H_
