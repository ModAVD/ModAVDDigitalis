/*
 * Copyright (C) 2026 utzcoz
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#ifndef BERBERIS_TEST_UTILS_ARM64_WIDE_CONSTANTS_H_
#define BERBERIS_TEST_UTILS_ARM64_WIDE_CONSTANTS_H_

#include <cstdint>
#include <vector>

namespace berberis {

// Code that computes in W registers, or with extended ones, from constants the translator knows
// and that have bits above 31: the upper half must not get into any result. X2 and X3 hold the
// constants, X4-X9 the results. rnd() returns random numbers of at least 31 bits.
template <typename Rnd>
std::vector<uint32_t> GenWideConstantRegion(Rnd rnd) {
  std::vector<uint32_t> code;
  auto bits = [&](int n) { return static_cast<uint32_t>(rnd() & ((uint64_t{1} << n) - 1)); };
  auto pick = [&](auto... options) {
    const uint32_t values[] = {static_cast<uint32_t>(options)...};
    return values[rnd() % sizeof...(options)];
  };
  for (uint32_t rd : {2, 3}) {
    switch (rnd() % 4) {
      case 0:  // ADR, ADRP
        code.push_back(pick(0x10000000, 0x90000000) | bits(2) << 29 | bits(18) << 5 | rd);
        break;
      case 1:  // MOVN
        code.push_back(0x92800000 | bits(2) << 21 | bits(16) << 5 | rd);
        break;
      default:  // MOVZ, MOVK
        code.push_back(0xD2800000 | bits(2) << 21 | bits(16) << 5 | rd);
        for (uint32_t i = 1 + rnd() % 3; i > 0; i--) {
          code.push_back(0xF2800000 | bits(2) << 21 | bits(16) << 5 | rd);
        }
        break;
    }
  }
  for (uint32_t i = 1 + rnd() % 5; i > 0; i--) {
    const uint32_t rd = 4 + rnd() % 6;
    // Mostly the constants, or a result, which can be a known constant as well.
    const uint32_t rn = pick(2, 2, 3, rd, 4 + rnd() % 6) << 5;
    const uint32_t rm = pick(2, 3, 3, 4 + rnd() % 6) << 16;
    const uint32_t rdnm = rd | rn | rm;
    const uint32_t amount = bits(5) << 10;
    switch (rnd() % 16) {
      case 0:  // ADD, ADDS, SUB, SUBS (shifted register)
        code.push_back(0x0B000000 | bits(2) << 29 | pick(0, 1, 2) << 22 | amount | rdnm);
        break;
      case 1:  // AND, BIC, ORR, ORN, EOR, EON, ANDS, BICS (shifted register)
        code.push_back(0x0A000000 | bits(2) << 29 | bits(3) << 21 | amount | rdnm);
        break;
      case 2:  // ADD, ADDS, SUB, SUBS (extended register), W and X
        code.push_back(0x0B200000 | bits(3) << 29 | bits(3) << 13 | pick(0, 1, 2, 3, 4) << 10 |
                       rdnm);
        break;
      case 3:  // ADD, ADDS, SUB, SUBS (immediate)
        code.push_back(0x11000000 | bits(2) << 29 | bits(13) << 10 | rd | rn);
        break;
      case 4:  // AND, ORR, EOR, ANDS (immediate)
        code.push_back(0x12000000 | bits(2) << 29 | bits(5) << 16 | rnd() % 31 << 10 | rd | rn);
        break;
      case 5:
      case 6:  // SBFM, BFM, UBFM: the shifts, extensions and field moves
        code.push_back(pick(0x13000000, 0x33000000, 0x53000000) | bits(5) << 16 | amount | rd |
                       rn);
        break;
      case 7:  // SXTB, SXTH, SXTW, SBFIZ, UBFIZ and the like of a W field into X
        code.push_back(pick(0x93400000, 0xD3400000) | bits(6) << 16 | amount | rd | rn);
        break;
      case 8:  // EXTR, ROR
        code.push_back(0x13800000 | amount | rdnm);
        break;
      case 9:  // UDIV, SDIV, LSLV, LSRV, ASRV, RORV
        code.push_back(0x1AC00000 | pick(2, 3, 8, 9, 10, 11) << 10 | rdnm);
        break;
      case 10:  // RBIT, REV16, REV, CLZ, CLS
        code.push_back(0x5AC00000 | pick(0, 1, 2, 4, 5) << 10 | rd | rn);
        break;
      case 11:  // MADD, MSUB
        code.push_back(0x1B000000 | bits(1) << 15 | pick(2, 3, 31) << 10 | rdnm);
        break;
      case 12:  // SMADDL, SMSUBL, UMADDL, UMSUBL
        code.push_back(pick(0x9B200000, 0x9BA00000) | bits(1) << 15 | pick(2, 3, 31) << 10 | rdnm);
        break;
      case 13:  // CSEL, CSINC, CSINV, CSNEG
        code.push_back(0x1A800000 | bits(1) << 30 | bits(4) << 12 | bits(1) << 10 | rdnm);
        break;
      case 14:  // CCMN, CCMP (register, immediate)
        code.push_back(pick(0x3A400000, 0x7A400000) | rm | bits(5) << 11 | rn | bits(4));
        break;
      case 15:  // ADC, ADCS, SBC, SBCS
        code.push_back(0x1A000000 | bits(2) << 29 | rdnm);
        break;
    }
  }
  return code;
}

}  // namespace berberis

#endif  // BERBERIS_TEST_UTILS_ARM64_WIDE_CONSTANTS_H_
