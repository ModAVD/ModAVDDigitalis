/*
 * Copyright (C) 2026 The Android Open Source Project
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

#ifndef BERBERIS_DECODER_ARM64_EXCLUSIVE_SEQUENCE_H_
#define BERBERIS_DECODER_ARM64_EXCLUSIVE_SEQUENCE_H_

#include <cstdint>
#include <optional>

namespace berberis {

// Whether the instruction accesses no memory and no system register, and continues with the next
// one unless it is a conditional branch that is taken.
constexpr bool UsesOnlyRegisters(uint32_t insn) {
  return (insn & 0x1c000000) == 0x10000000 ||  // data processing with an immediate
         (insn & 0x0e000000) == 0x0a000000 ||  // data processing with registers
         ((insn & 0xff000010) == 0x54000000 && (insn & 0xe) != 0xe) ||  // B.cond, but not B.AL
         (insn & 0x7c000000) == 0x34000000 ||                           // CBZ, CBNZ, TBZ, TBNZ
         insn == 0xd503201f;                                            // NOP
}

// LDXR, LDAXR and STXR, STLXR of any size, but not of pairs.
constexpr bool IsLoadExclusive(uint32_t insn) {
  return (insn & 0x3fff7c00) == 0x085f7c00;
}
constexpr bool IsStoreExclusive(uint32_t insn) {
  return (insn & 0x3fe07c00) == 0x08007c00;
}

// For a load-exclusive or a store-exclusive, how many instructions away its counterpart is, if
// there are only instructions between them that use nothing but registers. Otherwise 0.
// get_insn(n) returns the instruction n further on (or back, for a store-exclusive), or nullopt.
template <typename GetInsn>
constexpr unsigned FindExclusiveCounterpart(uint32_t insn, GetInsn get_insn) {
  constexpr unsigned kMaxDistance = 16;
  const bool is_load = IsLoadExclusive(insn);
  if (!is_load && !IsStoreExclusive(insn)) return 0;
  for (unsigned distance = 1; distance <= kMaxDistance; distance++) {
    const std::optional<uint32_t> other = get_insn(distance);
    if (!other) return 0;
    if (is_load ? IsStoreExclusive(*other) : IsLoadExclusive(*other)) {
      return insn >> 30 == *other >> 30 ? distance : 0;  // the same size
    }
    if (!UsesOnlyRegisters(*other)) return 0;
  }
  return 0;
}

}  // namespace berberis

#endif  // BERBERIS_DECODER_ARM64_EXCLUSIVE_SEQUENCE_H_
