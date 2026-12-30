// SPDX-License-Identifier: Apache-2.0
// Test-only ordinary callback transport; every pointer refers to owned state.
#pragma once
#include <array>
#include <cstddef>
#include <iterator>
#include <utility>
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <sstream>
#include <string>
#include <tuple>
#include <type_traits>
#include <vector>
#include <sys/mman.h>
#include "gtest/gtest.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_params.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/kernel_api/sys_mman_emulation.h"
#include "berberis/test_utils/guest_exec_region.h"
#include "berberis/test_utils/translation_test.h"

namespace berberis {
namespace {
using CallbackWords = std::vector<uint64_t>;
struct CallbackRecord {
  uint64_t args[8];
  uint64_t calls;
  uint64_t result;
  uint64_t function_id;
};
static_assert(sizeof(CallbackRecord) == 88);
static_assert(offsetof(CallbackRecord, calls) == 64);
static_assert(offsetof(CallbackRecord, result) == 72);
static_assert(offsetof(CallbackRecord, function_id) == 80);
constexpr size_t kCallbackReceiptWords = 65;
int cb_vector;
uint64_t cb_outer_calls;
CallbackWords cb_outer_observed;
std::array<CallbackRecord*, 8> cb_records{};
std::array<uint64_t, 8> cb_returns{};
alignas(16) char cb_objects[64][128]{};

template <typename T>
uint64_t CallbackWord(T value) {
  if constexpr (std::is_pointer_v<T>) return reinterpret_cast<uintptr_t>(value);
  else if constexpr (std::is_same_v<T, bool>) return value;
  else if constexpr (std::is_enum_v<T>) return static_cast<std::make_unsigned_t<std::underlying_type_t<T>>>(value);
  else return static_cast<std::make_unsigned_t<T>>(value);
}
template <typename T>
T CallbackValue(unsigned slot) {
  if constexpr (std::is_pointer_v<T>) {
    return reinterpret_cast<T>(cb_objects[slot]);
  } else if constexpr (sizeof(T) == 1) {
    return static_cast<T>(cb_vector ? 1 : 0);
  } else if constexpr (sizeof(T) == 4 && std::is_signed_v<T>) {
    return cb_vector ? static_cast<T>(-0x71234567 + static_cast<int32_t>(slot))
                     : static_cast<T>(3 + slot);
  } else if constexpr (sizeof(T) == 4) {
    return static_cast<T>(cb_vector ? 0x81234567u + slot : 3 + slot);
  } else if constexpr (sizeof(T) == 8 && std::is_signed_v<T>) {
    return static_cast<T>((cb_vector ? 0x1234567890LL : 0x2345678901LL) + slot);
  } else {
    return static_cast<T>((cb_vector ? 8 : 3) + slot);
  }
}
template <typename T>
T CallbackResult(unsigned slot) {
  if constexpr (std::is_pointer_v<T>) return reinterpret_cast<T>(cb_objects[32 + slot]);
  else if constexpr (sizeof(T) == 8) return static_cast<T>((cb_vector ? 0x100000007LL : 0x200000009LL) + slot);
  else return static_cast<T>(cb_vector ? 1 : 0);
}

void ResetOrdinaryCallbacks(int vector) {
  cb_vector = vector;
  cb_outer_calls = 0;
  cb_outer_observed.clear();
  cb_records.fill(nullptr);
  cb_returns.fill(0);
  for (auto& obj : cb_objects) {
    std::memset(obj, 0, sizeof(obj));
    std::memcpy(obj, "ordinary-fixture", sizeof("ordinary-fixture"));
  }
}
template <typename R>
CallbackRecord* NewCallbackRecord(unsigned slot) {
  auto* p = static_cast<CallbackRecord*>(MmapForGuest(nullptr, sizeof(CallbackRecord),
      PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
  if (!p || p == MAP_FAILED) {
    ADD_FAILURE() << "Cannot allocate owned callback record";
    return nullptr;
  }
  *p = {};
  if constexpr (!std::is_void_v<R>) p->result = CallbackWord(CallbackResult<R>(slot));
  cb_records[slot] = p;
  return p;
}

// As a guest using an int32_t argument would do, record its sign-extended
// value; unsigned/narrow inputs and pointers keep their declared bit shape.
template <typename T>
uint64_t CallbackArgumentWord(T value) {
  if constexpr (std::is_integral_v<T> && std::is_signed_v<T> && sizeof(T) == 4)
    return static_cast<uint64_t>(static_cast<int64_t>(value));
  else
    return CallbackWord(value);
}

// Ordinary fixture recorder, same store/return pattern as upstream's
// guest_function_wrapper and camera callback tests. It records only the
// arguments into its explicit owned cookie, counts the call, and returns
// the pre-set local scalar/pointer result. No other operations are emitted.
template <size_t Cookie, typename R, typename... A>
GuestAddr MakeOrdinaryRecorder(uint16_t function_id) {
  constexpr size_t n = sizeof...(A);
  static_assert(n > 0 && n <= 8 && Cookie < n);
  static_assert(std::is_pointer_v<std::tuple_element_t<Cookie, std::tuple<A...>>>);
  static_assert(((std::is_integral_v<A> || std::is_enum_v<A> || std::is_pointer_v<A>) && ...));
  constexpr std::array<unsigned, n> widths{sizeof(A)...};
  constexpr std::array<bool, n> signed32{(std::is_integral_v<A> && std::is_signed_v<A> && sizeof(A) == 4)...};
  if (!function_id) {
    ADD_FAILURE() << "Missing ordinary recorder identity";
    return kNullGuestAddr;
  }
  uint32_t code[2 * n + 7]{};
  for (size_t i = 0; i < n; ++i) {
    const uint32_t reg = static_cast<uint32_t>(i);
    // Signed Wn is interpreted by the guest and stored as a signed 64-bit
    // value. Other arguments use their declared width in the zeroed record.
    if (signed32[i]) {
      code[2 * i] = 0x93407c09u | (reg << 5);  // sxtw x9, wN
      code[2 * i + 1] = 0xf9000009u | (reg << 10) | (Cookie << 5);
    } else {
      const uint32_t base = widths[i] == 8 ? 0xf9000000u :
                            widths[i] == 4 ? 0xb9000000u :
                            widths[i] == 2 ? 0x79000000u : 0x39000000u;
      code[2 * i] = 0xd503201fu;  // nop
      code[2 * i + 1] = base | (static_cast<uint32_t>(i * 8 / widths[i]) << 10) |
                        (static_cast<uint32_t>(Cookie) << 5) | reg;
    }
  }
  constexpr size_t tail = 2 * n;
  code[tail] = 0xf9400009u | (8u << 10) | (Cookie << 5);  // ldr x9, [cookie,#64]
  code[tail + 1] = 0x91000529u;  // add x9, x9, #1
  code[tail + 2] = 0xf9000009u | (8u << 10) | (Cookie << 5);  // str x9, [cookie,#64]
  // Each emitted guest function carries its own constant, not an identity
  // taken from the host's current slot or from the shared userdata.
  code[tail + 3] = 0xd2800009u | (static_cast<uint32_t>(function_id) << 5);  // movz x9, #id
  code[tail + 4] = 0xf9000009u | (10u << 10) | (Cookie << 5);  // str x9, [cookie,#80]
  if constexpr (!std::is_void_v<R>) {
    code[tail + 5] = 0xf9400000u | (9u << 10) | (Cookie << 5);  // ldr x0, [cookie,#72]
  } else {
    code[tail + 5] = 0xd503201fu;  // nop
  }
  code[tail + 6] = 0xd65f03c0u;  // ret
  return MakeGuestExecRegion<uint32_t>(code);
}
template <size_t Cookie, typename T, size_t I>
T OwnedCallbackArg(unsigned slot) {
  if constexpr (I == Cookie) return reinterpret_cast<T>(cb_records[slot]);
  else return CallbackValue<T>(8 + slot * 8 + I);
}
template <size_t Cookie, typename... A, size_t... I>
auto GetOrdinaryArgs(unsigned slot, std::index_sequence<I...>) {
  return std::tuple<A...>{OwnedCallbackArg<Cookie, A, I>(slot)...};
}
template <size_t Cookie, typename R, typename... A>
void AppendExpectedCallback(CallbackWords& values, unsigned slot, uint16_t expected_function_id) {
  auto args = GetOrdinaryArgs<Cookie, A...>(slot, std::index_sequence_for<A...>{});
  size_t start = values.size();
  std::apply([&](auto... a) { (values.push_back(CallbackArgumentWord(a)), ...); }, args);
  values.resize(start + 8, 0);
  values.push_back(1);
  if constexpr (!std::is_void_v<R>) values.push_back(CallbackWord(CallbackResult<R>(slot)));
  else values.push_back(0);
  values.push_back(expected_function_id);
}
template <size_t Cookie, typename R, typename... A>
void FireOrdinaryCallback(R (*cb)(A...), unsigned slot, const void* context) {
  if (!cb || !cb_records[slot] || context != cb_records[slot]) {
    ADD_FAILURE() << "Ordinary callback or owned context missing";
    return;
  }
  auto args = GetOrdinaryArgs<Cookie, A...>(slot, std::index_sequence_for<A...>{});
  if constexpr (std::is_void_v<R>) std::apply(cb, args);
  else cb_returns[slot] = CallbackWord(std::apply(cb, args));
}
[[maybe_unused]] void AppendActualCallback(CallbackWords& values, unsigned slot) {
  if (!cb_records[slot]) {
    ADD_FAILURE() << "Missing ordinary callback record";
    return;
  }
  values.insert(values.end(), std::begin(cb_records[slot]->args), std::end(cb_records[slot]->args));
  values.push_back(cb_records[slot]->calls);
  values.push_back(cb_returns[slot]);
  values.push_back(cb_records[slot]->function_id);
}

std::string HexOrdinary(const CallbackWords& values) {
  std::ostringstream stream;
  for (auto v : values) stream << std::hex << v << ',';
  return stream.str();
}
void OrdinaryReceipt(const char* key, CallbackWords expected, CallbackWords actual) {
  expected.insert(expected.begin(), expected.size());
  actual.insert(actual.begin(), actual.size());
  ASSERT_LE(expected.size(), kCallbackReceiptWords);
  ASSERT_LE(actual.size(), kCallbackReceiptWords);
  expected.resize(kCallbackReceiptWords);
  actual.resize(kCallbackReceiptWords);
  std::printf("C_REMAIN\t%s\t%d\t%s\t%s\n", key, cb_vector,
              HexOrdinary(expected).c_str(), HexOrdinary(actual).c_str());
  std::fflush(stdout);  // Keep the vectors that were complete before a fault.
  EXPECT_EQ(expected, actual);
}
}  // namespace
class DISABLED_DigitalisOrdinaryCallback : public TranslationTest {};
}  // namespace berberis
