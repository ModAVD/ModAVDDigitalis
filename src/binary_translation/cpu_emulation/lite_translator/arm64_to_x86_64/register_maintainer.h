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

#ifndef BERBERIS_LITE_TRANSLATOR_ARM64_TO_X86_64_REGISTER_MAINTAINER_H_
#define BERBERIS_LITE_TRANSLATOR_ARM64_TO_X86_64_REGISTER_MAINTAINER_H_

#include <cstdint>
#include <optional>

#include "berberis/base/checks.h"

namespace berberis {

// Which host register holds each guest register, and which of them have to be stored.
template <typename RegType, unsigned size>
class RegisterFileMaintainer {
 public:
  RegType GetMapped(unsigned i) const {
    CHECK(IsMapped(i));
    return *arr_[i];
  }

  void Map(unsigned i, RegType reg) {
    CHECK_LT(i, size);
    arr_[i] = reg;
    mapped_ |= uint32_t{1} << i;
  }

  bool IsMapped(unsigned i) const {
    CHECK_LT(i, size);
    return (mapped_ >> i) & 1;
  }

  void NoticeModified(unsigned i) {
    CHECK_LT(i, size);
    modified_ |= uint32_t{1} << i;
  }

  // One bit per guest register.
  uint32_t mapped() const { return mapped_; }
  uint32_t modified() const { return modified_; }

 private:
  static_assert(size <= 32);

  std::optional<RegType> arr_[size];
  uint32_t mapped_ = 0;
  uint32_t modified_ = 0;
};

}  // namespace berberis

#endif  // BERBERIS_LITE_TRANSLATOR_ARM64_TO_X86_64_REGISTER_MAINTAINER_H_
