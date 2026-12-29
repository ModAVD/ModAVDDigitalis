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

#ifndef BERBERIS_PROXY_LOADER_SYMBOL_SEARCH_H_
#define BERBERIS_PROXY_LOADER_SYMBOL_SEARCH_H_

#include <cstddef>
#include <cstring>

namespace berberis::proxy_lookup {

// Only useful for tables large enough to amortize the one-time ordering check.
template <typename Entry>
bool CanNarrowSearch(const Entry* entries, std::size_t count) {
  if (count < 16 || entries == nullptr) {
    return false;
  }
  for (std::size_t i = 1; i < count; ++i) {
    if (entries[i - 1].name == nullptr || entries[i].name == nullptr ||
        std::strcmp(entries[i - 1].name, entries[i].name) > 0) {
      return false;
    }
  }
  return true;
}

struct Range {
  std::size_t begin;
  std::size_t end;
};

// The caller still performs its normal equality check. For a sorted table the
// lower bound is its only possible first match, even when names are duplicated.
// Unsorted and small tables retain the original first-match linear scan.
template <typename Entry>
Range Candidates(const Entry* entries, std::size_t count, bool sorted, const char* name) {
  if (!sorted) {
    return {0, count};
  }
  std::size_t lo = 0;
  std::size_t hi = count;
  while (lo < hi) {
    const std::size_t mid = lo + (hi - lo) / 2;
    if (std::strcmp(entries[mid].name, name) < 0) {
      lo = mid + 1;
    } else {
      hi = mid;
    }
  }
  return {lo, lo < count ? lo + 1 : lo};
}

}  // namespace berberis::proxy_lookup

#endif  // BERBERIS_PROXY_LOADER_SYMBOL_SEARCH_H_
