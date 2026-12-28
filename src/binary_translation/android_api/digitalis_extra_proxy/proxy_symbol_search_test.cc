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

#include "berberis/proxy_loader/symbol_search.h"

#include <array>
#include <cstddef>
#include <cstring>

#include "gtest/gtest.h"

namespace berberis {
namespace {

struct Entry {
  const char* name;
};

constexpr std::array<Entry, 18> kTable =
    {{{"A"}, {"B"}, {"C"}, {"D"}, {"E"}, {"F"}, {"G"}, {"H"}, {"J"}, {"J"},
      {"J"}, {"K"}, {"L"}, {"M"}, {"N"}, {"P"}, {"Q"}, {"T"}}};

std::size_t Lookup(const Entry* entries, std::size_t n, bool sorted, const char* name) {
  const auto range = proxy_lookup::Candidates(entries, n, sorted, name);
  for (std::size_t i = range.begin; i < range.end; ++i) {
    if (std::strcmp(entries[i].name, name) == 0) {
      return i;
    }
  }
  return n;
}

TEST(ProxySymbolSearch, SortedKeepsFirstDuplicateAndMisses) {
  ASSERT_TRUE(proxy_lookup::CanNarrowSearch(kTable.data(), kTable.size()));
  for (const auto& e : kTable) {
    EXPECT_EQ(Lookup(kTable.data(), kTable.size(), true, e.name),
              Lookup(kTable.data(), kTable.size(), false, e.name));
  }
  EXPECT_EQ(Lookup(kTable.data(), kTable.size(), true, "J"), 8u);
  for (const char* unknown : {"", "I", "JA", "Z"}) {
    EXPECT_EQ(Lookup(kTable.data(), kTable.size(), true, unknown), kTable.size());
  }
}

TEST(ProxySymbolSearch, UnsortedAndSmallUseOriginalOrder) {
  auto unsorted = kTable;
  unsorted[0].name = "J";
  const bool narrow = proxy_lookup::CanNarrowSearch(unsorted.data(), unsorted.size());
  ASSERT_FALSE(narrow);
  EXPECT_EQ(Lookup(unsorted.data(), unsorted.size(), narrow, "J"), 0u);
  EXPECT_EQ(Lookup(unsorted.data(), unsorted.size(), narrow, "T"), 17u);
  auto with_sentinel = kTable;
  with_sentinel.back().name = nullptr;
  EXPECT_FALSE(proxy_lookup::CanNarrowSearch(with_sentinel.data(), with_sentinel.size()));
  EXPECT_EQ(Lookup(with_sentinel.data(), with_sentinel.size(), false, "A"), 0u);
  EXPECT_FALSE(proxy_lookup::CanNarrowSearch(kTable.data(), 2));
  EXPECT_FALSE(proxy_lookup::CanNarrowSearch(static_cast<const Entry*>(nullptr), 0));
  EXPECT_EQ(Lookup(nullptr, 0, false, "absent"), 0u);
}

}  // namespace
}  // namespace berberis
