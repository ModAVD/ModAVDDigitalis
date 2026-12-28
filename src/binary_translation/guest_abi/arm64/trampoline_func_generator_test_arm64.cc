/*
 * Copyright (C) 2025 The Android Open Source Project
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

#include "gtest/gtest.h"

#include <bit>
#include <cstddef>

#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime_primitives/host_function_wrapper_impl.h"

namespace berberis {

namespace {

constexpr size_t kLargeNumber{0x0007'ffff'fff0};
constexpr size_t kMask32Bit{0xffff'ffff};

static_assert((kLargeNumber & kMask32Bit) != kLargeNumber);

TEST(TrampolineFuncGenerator64, OutputIsTruncated) {
  struct Callee {
    static size_t foo() { return kLargeNumber; }
  };

  TrampolineFunc func = GetTrampolineFunc<int(void)>();

  ProcessState state{};

  func(std::bit_cast<void*>(&Callee::foo), &state);

  EXPECT_EQ(kLargeNumber & kMask32Bit, state.cpu.x[0]);
}

TEST(TrampolineFuncGenerator64, InputIsTruncated) {
  struct Callee {
    static void foo(size_t x) { EXPECT_EQ(kLargeNumber & kMask32Bit, x); }
  };

  TrampolineFunc func = GetTrampolineFunc<void(int)>();

  ProcessState state{};

  state.cpu.x[0] = kLargeNumber;

  EXPECT_NO_FATAL_FAILURE(func(std::bit_cast<void*>(&Callee::foo), &state));
}

// region digitalis
// The shape of a proxied `jboolean JNIEnv::ExceptionCheck(JNIEnv*)`: x0 carries the env
// pointer in and the result out. A host `false` must reach the guest as w0 == 0, or a
// caller that tests the whole register (rustc: `cbz w0`) sees a pending exception.
#if defined(__x86_64__)
TEST(TrampolineFuncGenerator64, DirectReturn32SignatureProof) {
  using detail::GetDirectReturn32CallSpec;
#if defined(__clang__)
#if __has_feature(cfi_icall) || __has_feature(kcfi) || __has_feature(undefined_behavior_sanitizer)
  EXPECT_FALSE((GetDirectReturn32CallSpec<uint32_t, void*>()).enabled());
  return;
#endif
#endif
  enum Result : int32_t { kFailure = -7 };
  EXPECT_EQ((DirectReturn32CallSpec{1, 1}),
            (GetDirectReturn32CallSpec<Result, void*>()));
  EXPECT_EQ((DirectReturn32CallSpec{5, 0x15}),
            (GetDirectReturn32CallSpec<Result, void*, uint32_t, ::VkFence_T* const*,
                                       uint32_t, uint64_t>()));
  EXPECT_EQ((DirectReturn32CallSpec{8, 0x73}),
            (GetDirectReturn32CallSpec<uint32_t, void*, void*, uint32_t, uint32_t,
                                       uint64_t, void*, uint64_t, uint32_t>()));
  EXPECT_FALSE((GetDirectReturn32CallSpec<uint64_t, void*>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<void*, void*>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<float, void*>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<void, void*>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<bool, void*>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, void**>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, ::VkFence_T**>()).enabled());
  EXPECT_EQ((DirectReturn32CallSpec{4, 0x0b}),
            (GetDirectReturn32CallSpec<Result, void*, void*, uint32_t,
                                       ::VkDescriptorSet_T* const*>()));
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, ::VkDescriptorSet_T**>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, ::VkBuffer_T* const*>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, void(*)()>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, JNIEnv*>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, float>()).enabled());
  EXPECT_FALSE((GetDirectReturn32CallSpec<Result, uint64_t, uint64_t, uint64_t,
                                        uint64_t, uint64_t, uint64_t, uint64_t,
                                        uint64_t, uint64_t>()).enabled());
  const auto typed = GetTrampolineFunc<Result(void*)>();
  EXPECT_EQ((DirectReturn32CallSpec{1, 1}), typed.direct_return32);
  EXPECT_FALSE(typed.direct.enabled());
  TrampolineFunc original = typed;
  TypedTrampolineBinding custom{original};
  EXPECT_FALSE(custom.direct_return32.enabled());
  NamedTrampolineFunc named{"vkTestResult", typed};
  EXPECT_EQ(typed.direct_return32, named.trampoline.direct_return32);
  NamedTrampolineFunc custom_named{"vkTestResult", original};
  EXPECT_FALSE(custom_named.trampoline.direct_return32.enabled());
}

TEST(TrampolineFuncGenerator64, DirectVoidSignatureProof) {
  using detail::GetDirectVoidCallSpec;
#if defined(__clang__)
#if __has_feature(cfi_icall) || __has_feature(kcfi) || __has_feature(undefined_behavior_sanitizer)
  EXPECT_FALSE((GetDirectVoidCallSpec<void>()).enabled());
  return;
#endif
#endif
  EXPECT_EQ((DirectVoidCallSpec{0, 0}), (GetDirectVoidCallSpec<void>()));
  EXPECT_EQ((DirectVoidCallSpec{6, 0b010101}),
            (GetDirectVoidCallSpec<void, void*, uint32_t, uint64_t, int32_t, const void*, int32_t>()));
  EXPECT_FALSE((GetDirectVoidCallSpec<int, uint32_t>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, float>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, bool>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, uint16_t>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, JNIEnv*>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, void**>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, void(*)()>()).enabled());
  EXPECT_EQ((DirectVoidCallSpec{7, 0x7f}),
            (GetDirectVoidCallSpec<void, uint64_t, uint64_t, uint64_t,
                                   uint64_t, uint64_t, uint64_t, uint64_t>()));
  EXPECT_EQ((DirectVoidCallSpec{8, 0xA5}),
            (GetDirectVoidCallSpec<void, void*, uint32_t, void*, uint32_t, uint32_t,
                                   ::VkDescriptorSet_T* const*, uint32_t, const uint32_t*>()));
  EXPECT_EQ((DirectVoidCallSpec{7, 0x79}),
            (GetDirectVoidCallSpec<void, void*, uint32_t, uint32_t, ::VkBuffer_T* const*,
                                   const uint64_t*, const uint64_t*, const uint64_t*>()));
  EXPECT_FALSE((GetDirectVoidCallSpec<void, void*, uint32_t, uint32_t, ::VkBuffer_T* const*,
                                        const uint64_t*>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, uint64_t, uint64_t, uint64_t,
                                        uint64_t, uint64_t, uint64_t, void**>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, uint64_t, uint64_t, uint64_t,
                                        uint64_t, uint64_t, uint64_t, ::VkBuffer_T**>()).enabled());
  EXPECT_FALSE((GetDirectVoidCallSpec<void, uint64_t, uint64_t, uint64_t,
                                        uint64_t, uint64_t, uint64_t, uint64_t, uint64_t,
                                        uint64_t>()).enabled());
  const auto typed = GetTrampolineFunc<void(void*, uint32_t)>();
  EXPECT_EQ((DirectVoidCallSpec{2, 1}), typed.direct);
  TrampolineFunc original = typed;
  EXPECT_NE(nullptr, original);
  TypedTrampolineBinding custom{original};
  EXPECT_FALSE(custom.direct.enabled());
  NamedTrampolineFunc named{"typed", typed};
  EXPECT_EQ(typed.direct, named.trampoline.direct);
  NamedTrampolineFunc custom_named{"custom", original};
  EXPECT_FALSE(custom_named.trampoline.direct.enabled());
}
#endif

TEST(TrampolineFuncGenerator64, NarrowResultClearsIncomingArgument) {
  struct Callee {
    static unsigned char NoException(void*) { return 0; }
    static unsigned char Exception(void*) { return 1; }
  };

  TrampolineFunc func = GetTrampolineFunc<unsigned char(void*)>();

  ProcessState state{};

  state.cpu.x[0] = 0x0000'7755'228a'd050;
  func(std::bit_cast<void*>(&Callee::NoException), &state);
  EXPECT_EQ(0u, state.cpu.x[0]);

  state.cpu.x[0] = 0x0000'7755'228a'd050;
  func(std::bit_cast<void*>(&Callee::Exception), &state);
  EXPECT_EQ(1u, state.cpu.x[0]);
}
// endregion

}  // namespace

}  // namespace berberis
