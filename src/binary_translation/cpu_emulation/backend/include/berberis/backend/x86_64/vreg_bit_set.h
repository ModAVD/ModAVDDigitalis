/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef BERBERIS_BACKEND_X86_64_VREG_BIT_SET_H_
#define BERBERIS_BACKEND_X86_64_VREG_BIT_SET_H_

#include <bit>
#include <cstddef>
#include <cstdint>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/base/checks.h"

namespace berberis::x86_64 {

// Bit set of virtual registers, with a size known at run time.
class VRegBitSet {
 public:
  VRegBitSet(size_t size, Arena* arena)
      : size_(size),
        num_words_((size + kWordBits - 1) / kWordBits),
        words_(NewArrayInArena<uint64_t>(arena, num_words_)) {
    ResetAll();
  }

  VRegBitSet(VRegBitSet&&) = default;

  void Set(MachineReg reg) { words_[reg.GetVRegIndex() / kWordBits] |= Mask(reg); }
  void Reset(MachineReg reg) { words_[reg.GetVRegIndex() / kWordBits] &= ~Mask(reg); }
  void ResetAll() {
    for (size_t i = 0; i < num_words_; i++) {
      words_[i] = 0;
    }
  }
  size_t Size() const { return size_; }

  bool operator[](MachineReg reg) const {
    return words_[reg.GetVRegIndex() / kWordBits] & Mask(reg);
  }

  size_t Count() const {
    size_t count = 0;
    for (size_t i = 0; i < num_words_; i++) {
      count += std::popcount(words_[i]);
    }
    return count;
  }

  // Index of the first register in the set with an index of at least 'index',
  // or Size() if there is none.
  size_t FindFrom(size_t index) const {
    if (index >= size_) {
      return size_;
    }
    size_t i = index / kWordBits;
    uint64_t word = words_[i] & (~uint64_t{0} << (index % kWordBits));
    while (word == 0) {
      if (++i == num_words_) {
        return size_;
      }
      word = words_[i];
    }
    return i * kWordBits + std::countr_zero(word);
  }

  VRegBitSet& operator|=(const VRegBitSet& other) {
    CHECK_EQ(size_, other.size_);
    for (size_t i = 0; i < num_words_; i++) {
      words_[i] |= other.words_[i];
    }
    return *this;
  }

  // Adds the registers that are in 'other', but not in 'except'. Returns whether any is new.
  bool AddAllExcept(const VRegBitSet& other, const VRegBitSet& except) {
    CHECK_EQ(size_, other.size_);
    CHECK_EQ(size_, except.size_);
    uint64_t added = 0;
    for (size_t i = 0; i < num_words_; i++) {
      uint64_t word = other.words_[i] & ~except.words_[i];
      added |= word & ~words_[i];
      words_[i] |= word;
    }
    return added != 0;
  }

 private:
  static constexpr size_t kWordBits = 64;

  static uint64_t Mask(MachineReg reg) {
    return uint64_t{1} << (reg.GetVRegIndex() % kWordBits);
  }

  size_t size_;
  size_t num_words_;
  uint64_t* words_;
};

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_VREG_BIT_SET_H_
