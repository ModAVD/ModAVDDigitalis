// SPDX-License-Identifier: Apache-2.0

#ifndef BERBERIS_INTERPRETER_ARM64_HALF_COMPARE_H_
#define BERBERIS_INTERPRETER_ARM64_HALF_COMPARE_H_

#include <cstdint>

namespace berberis::half_compare {

constexpr uint32_t kFz16 = 1u << 19;

constexpr uint16_t FlushInput(uint16_t bits, uint32_t fpcr) {
  // Flushing a half input preserves its sign and does not set FPSR.IDC.
  return (fpcr & kFz16) && (bits & 0x7fff) < 0x0400 ? bits & 0x8000 : bits;
}

enum class Result { kLess, kEqual, kGreater, kUnordered };

constexpr Result Compare(uint16_t lhs,
                         uint16_t rhs,
                         bool signal_nans,
                         uint32_t fpcr,
                         uint32_t& fpsr) {
  const bool nan_l = (lhs & 0x7fff) > 0x7c00;
  const bool nan_r = (rhs & 0x7fff) > 0x7c00;
  if (nan_l || nan_r) {
    if (signal_nans || (nan_l && !(lhs & 0x0200)) || (nan_r && !(rhs & 0x0200))) {
      fpsr |= 1u;  // IOC
    }
    return Result::kUnordered;
  }

  // Half magnitudes are ordered like unsigned integers. Negate the magnitude
  // of negative values so both signs of zero compare equal.
  auto key = [fpcr](uint16_t bits) {
    const int magnitude = FlushInput(bits, fpcr) & 0x7fff;
    return (bits & 0x8000) ? -magnitude : magnitude;
  };
  const int a = key(lhs);
  const int b = key(rhs);
  if (a == b) return Result::kEqual;
  return a < b ? Result::kLess : Result::kGreater;
}

}  // namespace berberis::half_compare

#endif  // BERBERIS_INTERPRETER_ARM64_HALF_COMPARE_H_
