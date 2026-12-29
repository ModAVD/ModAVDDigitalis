// SPDX-License-Identifier: Apache-2.0
// Test-only ARM64 public scalar ABI oracle. All targets and objects are local.
#pragma once
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <sstream>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>
#include "gtest/gtest.h"
#include "berberis/runtime/berberis.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/testing_run_generated_code.h"

namespace berberis::c9 {
using Words = std::vector<uint64_t>;
template <typename T> uint64_t Bits(T value) {
  if constexpr (std::is_pointer_v<T>) return reinterpret_cast<uintptr_t>(value);
  else if constexpr (std::is_same_v<T, float>) return std::bit_cast<uint32_t>(value);
  else if constexpr (std::is_same_v<T, double>) return std::bit_cast<uint64_t>(value);
  else if constexpr (std::is_enum_v<T>) return Bits(static_cast<std::underlying_type_t<T>>(value));
  else if constexpr (std::is_same_v<T, bool>) return value;
  else return static_cast<std::make_unsigned_t<T>>(value);
}
template <typename T> uint64_t Semantic(T value) {
  if constexpr (std::is_integral_v<T> && std::is_signed_v<T>)
    return static_cast<uint64_t>(static_cast<int64_t>(value));
  else return Bits(value);
}
template <typename T> uint64_t Low(uint64_t value) {
  if constexpr (sizeof(T) < 8) return value & ((uint64_t{1} << (8 * sizeof(T))) - 1);
  else return value;
}
// Independent public AAPCS64 allocation: integer and FP register pools,
// then 8-byte stack slots in original argument order.
struct Frame {
  ThreadState state{};
  alignas(16) std::array<uint64_t, 64> stack{};
  uint32_t resume = 0;
  size_t gp = 0, fp = 0, spilled = 0;
  Words entry;
  Frame() {
    state.cpu.sp = ToGuestAddr(stack.data());
    SetLinkRegister(state.cpu, ToGuestAddr(&resume));
  }
  void PutWord(uint64_t word, bool floating) {
    if (floating && fp < 8) state.cpu.v[fp++] = word;
    else if (!floating && gp < 8) state.cpu.x[gp++] = word;
    else {
      ASSERT_LT(spilled, stack.size());
      stack[spilled++] = word;
    }
  }
  template <typename T> void Put(T value) {
    constexpr bool floating = std::is_floating_point_v<T>;
    uint64_t word = Bits(value);
    // Upper, unspecified bits of narrow integer registers must not change
    // the public typed argument. The expected receipt uses declared width.
    if constexpr (!floating && sizeof(T) < 8)
      word |= 0xddaabbccdd000000ULL & ~Low<T>(~uint64_t{0});
    PutWord(word, floating);
  }
  bool Invoke(GuestAddr pc) {
    auto* cached = TranslationCache::GetInstance()->LookupGuestCodeEntryUnsafeForTesting(pc);
    bool present = cached != nullptr;
    auto kind = present ? static_cast<uint64_t>(cached->kind) : ~uint64_t{0};
    bool slot = present && cached->host_code != nullptr;
    HostCode code = slot ? AsHostCode(cached->host_code->load()) : nullptr;
    const auto required = static_cast<uint64_t>(GuestCodeEntry::Kind::kHostWrapped);
    entry = {present, kind, slot, code != nullptr};
    if (!present || kind != required || !code) return false;
    TestingRunGeneratedCode(&state, code, ToGuestAddr(&resume));
    return state.cpu.insn_addr == ToGuestAddr(&resume);
  }
  static Words ExpectedEntry() {
    return {1, static_cast<uint64_t>(GuestCodeEntry::Kind::kHostWrapped), 1, 1};
  }
  template <typename R> uint64_t Result() const {
    if constexpr (std::is_void_v<R>) return 0;
    else if constexpr (std::is_floating_point_v<R>) {
      return Low<R>(static_cast<uint64_t>(state.cpu.v[0]));
    } else return Low<R>(state.cpu.x[0]);
  }
};
// Owned local storage with varying distinct addresses and ordinary values.
struct Values {
  int vector = 0;
  alignas(16) std::array<std::array<char, 256>, 64> owned{};
  void Reset(int v) {
    vector = v;
    for (size_t i = 0; i < owned.size(); ++i) {
      owned[i].fill(0);
      std::snprintf(owned[i].data(), owned[i].size(), "c9/Fixture%d_%zu", v, i);
    }
  }
  template <typename T> T Get(unsigned i) {
    if constexpr (std::is_pointer_v<T>) {
      return reinterpret_cast<T>(owned.at(i + (vector ? 24 : 0)).data());
    } else if constexpr (std::is_same_v<T, bool>) return vector != 0;
    else if constexpr (std::is_same_v<T, float>) return vector ? -1.25f - i : 0.125f + i;
    else if constexpr (std::is_same_v<T, double>) return vector ? -3.25 - i : 2.125 + i;
    else if constexpr (std::is_enum_v<T>) return static_cast<T>(i + (vector ? 2 : 1));
    else if constexpr (std::is_signed_v<T> && sizeof(T) == 1) return static_cast<T>(vector ? -0x51 + i : 0x21 + i);
    else if constexpr (std::is_signed_v<T> && sizeof(T) == 2) return static_cast<T>(vector ? -0x6123 + i : 0x1234 + i);
    else if constexpr (std::is_signed_v<T> && sizeof(T) == 4) return static_cast<T>(vector ? -0x61234567LL + i : 0x1234 + i);
    else if constexpr (sizeof(T) == 8) return static_cast<T>((vector ? 0x8123456789abcdefULL : 0x123456789012345ULL) + i);
    else if constexpr (sizeof(T) == 4) return static_cast<T>((vector ? 0x81234567u : 0x12345u) + i);
    else if constexpr (sizeof(T) == 2) return static_cast<T>((vector ? 0x8123u : 0x1234u) + i);
    else return static_cast<T>((vector ? 0x81u : 0x21u) + i);
  }
};
inline std::string Hex(const Words& values) {
  std::ostringstream stream;
  stream << std::hex;
  for (auto v : values) stream << v << ',';
  return stream.str();
}
inline void Append(Words& words, const Words& more) { words.insert(words.end(), more.begin(), more.end()); }
inline void Receipt(const char* key, int vector, Words expected, Words actual) {
  expected.insert(expected.begin(), expected.size());
  actual.insert(actual.begin(), actual.size());
  std::printf("C9\t%s\t%d\t%s\t%s\n", key, vector, Hex(expected).c_str(), Hex(actual).c_str());
  std::fflush(stdout);
  EXPECT_EQ(expected, actual);
}
}  // namespace berberis::c9
