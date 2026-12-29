// SPDX-License-Identifier: Apache-2.0
// Test-only ordinary host targets. No real platform services or library effects.
#include <cstdint>
#include <cstring>

namespace {
uint64_t values[4]{};
void Record(uint64_t id, uint64_t a, uint64_t b) {
  ++values[0];
  values[1] = id;
  values[2] = a;
  values[3] = b;
}
}  // namespace

#define CI_EXPORT extern "C" __attribute__((visibility("default")))
CI_EXPORT void digitalis_ci_builder_reset() {
  std::memset(values, 0, sizeof(values));
}
CI_EXPORT void digitalis_ci_builder_read(uint64_t* out) {
  std::memcpy(out, values, sizeof(values));
}
CI_EXPORT void digitalis_ci_builder_shared_a(uint32_t a, uint64_t b) {
  Record(1, a, b);
}
CI_EXPORT void digitalis_ci_builder_shared_b(uint32_t a, uint64_t b) {
  Record(2, a, b);
}
CI_EXPORT void digitalis_ci_builder_signed_peer(int32_t a, uint64_t b) {
  Record(3, static_cast<uint32_t>(a), b);
}
CI_EXPORT void digitalis_ci_builder_unique(uint32_t a) {
  Record(4, a, 0);
}
CI_EXPORT void digitalis_ci_builder_explicit(uint32_t a, uint64_t b) {
  Record(5, a, b);
}
CI_EXPORT void digitalis_ci_builder_float_arg(float a) {
  uint32_t bits;
  static_assert(sizeof(a) == sizeof(bits));
  std::memcpy(&bits, &a, sizeof(bits));
  Record(6, bits, 0);
}
CI_EXPORT void digitalis_ci_builder_float_peer(float a) {
  uint32_t bits;
  static_assert(sizeof(a) == sizeof(bits));
  std::memcpy(&bits, &a, sizeof(bits));
  Record(9, bits, 0);
}
CI_EXPORT uint64_t digitalis_ci_builder_nonvoid_a(uint32_t a, uint64_t b) {
  Record(10, a, b);
  return 0x1234abcd00000000ULL | a;
}
CI_EXPORT uint64_t digitalis_ci_builder_nonvoid_b(uint32_t a, uint64_t b) {
  Record(11, a, b);
  return b + 0x200000001ULL;
}
CI_EXPORT void digitalis_ci_builder_override(uint32_t a, uint64_t b) {
  Record(7, a, b);
}
CI_EXPORT void digitalis_ci_builder_singleton(uint32_t a, uint64_t b) {
  Record(8, a, b);
}
CI_EXPORT uint32_t digitalis_ci_builder_result32(uint32_t a, uint64_t b) {
  Record(12, a, b);
  return a ? 0x80000013u : 0x12345678u;
}
// digitalis_ci_builder_missing deliberately has no definition. Its ordinary
// missing-symbol route is observed without invoking the nonreturning stub.
#undef CI_EXPORT

