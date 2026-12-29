// SPDX-License-Identifier: Apache-2.0
// Test-only local ordinary graphics procedures. No device or service is called.
#pragma once
#include <array>
#include <cstddef>
#include <initializer_list>
#include <type_traits>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

#include "gtest/gtest.h"
#include "berberis/runtime/berberis.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/testing_run_generated_code.h"

namespace berberis {
namespace {
using DynamicWords = std::vector<uint64_t>;

template <typename T>
uint64_t DynamicWord(T value) {
  if constexpr (std::is_pointer_v<T>) {
    return reinterpret_cast<uintptr_t>(value);
  } else {
    return static_cast<uint64_t>(value);
  }
}
template <typename T>
void DynamicAppend(DynamicWords& words, T value) {
  words.push_back(DynamicWord(value));
}
template <typename T>
void DynamicArray(DynamicWords& words, uint32_t count, const T* data) {
  DynamicAppend(words, count);
  if (count > 5 || (count && !data)) {
    ADD_FAILURE() << "Unexpected ordinary array count or absent data";
    return;
  }
  for (uint32_t i = 0; i < count; ++i) {
    DynamicAppend(words, data[i]);
  }
}
std::string DynamicHex(const DynamicWords& words) {
  std::ostringstream stream;
  for (uint64_t word : words) stream << std::hex << word << ',';
  return stream.str();
}
constexpr size_t kDynamicReceiptWords = 257;
void DynamicReceipt(const char* key, int vector, DynamicWords expected, DynamicWords actual) {
  // Include actual length; padding never hides an omitted argument or element.
  expected.insert(expected.begin(), expected.size());
  actual.insert(actual.begin(), actual.size());
  ASSERT_LE(expected.size(), kDynamicReceiptWords);
  ASSERT_LE(actual.size(), kDynamicReceiptWords);
  expected.resize(kDynamicReceiptWords);
  actual.resize(kDynamicReceiptWords);
  std::printf("C_DYNAMIC\t%s\t%d\t%s\t%s\n", key, vector,
              DynamicHex(expected).c_str(), DynamicHex(actual).c_str());
  EXPECT_EQ(expected, actual);
}

struct DynamicFrame {
  ThreadState state{};
  alignas(16) uint64_t stack[8]{};
  uint32_t return_pc = 0;
  explicit DynamicFrame(const DynamicWords& args, const DynamicWords& fp = {}) {
    for (size_t i = 0; i < args.size(); ++i) {
      if (i < 8) state.cpu.x[i] = args[i];
      else stack[i - 8] = args[i];
    }
    for (size_t i = 0; i < fp.size(); ++i) state.cpu.v[i] = fp[i];
    state.cpu.sp = ToGuestAddr(stack);
    SetLinkRegister(state.cpu, ToGuestAddr(&return_pc));
  }
  bool Invoke(GuestAddr pc) {
    auto* entry = TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(pc);
    if (!entry || entry->kind != GuestCodeEntry::Kind::kGuestWrapped || !entry->host_code) return false;
    HostCode code = AsHostCode(entry->host_code->load());
    if (!code) return false;
    TestingRunGeneratedCode(&state, code, ToGuestAddr(&return_pc));
    return state.cpu.insn_addr == ToGuestAddr(&return_pc);
  }
};

uint64_t dynamic_lookup_count;
uint64_t dynamic_target_count;
uint64_t dynamic_lookup_handle;
std::string dynamic_lookup_name;
DynamicWords dynamic_observed;
int dynamic_variant;
void ResetDynamic(int vector) {
  dynamic_variant = vector;
  dynamic_lookup_count = dynamic_target_count = dynamic_lookup_handle = 0;
  dynamic_lookup_name.clear();
  dynamic_observed.clear();
}
}  // namespace
}  // namespace berberis
