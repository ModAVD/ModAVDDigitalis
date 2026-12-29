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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_HOST_FUNCTION_WRAPPER_IMPL_H_
#define BERBERIS_RUNTIME_PRIMITIVES_HOST_FUNCTION_WRAPPER_IMPL_H_

#include <cstdint>

#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state_opaque.h"
#include "berberis/runtime_primitives/host_code.h"

namespace berberis {

// When guest branches to 'pc', call the host function 'func' via trampoline 'trampoline_func'.
// Trampoline is a helper function invoked as 'trampoline_func(func, process_state)'.
// It extracts guest parameters, applies necessary conversions and calls 'func', then converts
// the return value and writes it back to the guest state.
// 'name' is used for debugging.
using TrampolineFunc = void (*)(HostCode, ThreadState*);

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
// Compile-time proof of a void AAPCS64 signature with at most eight integer-
// class register arguments. SysV's last two arguments use stack slots.
// Each wide bit selects a full 64-bit argument;
// unset bits select the low 32 bits. All other signatures use the old marshaller.
struct DirectVoidCallSpec {
  uint8_t argc = 0xff;
  uint8_t wide_mask = 0;

  constexpr bool enabled() const { return argc <= 8 && (wide_mask >> argc) == 0; }
  constexpr bool operator==(const DirectVoidCallSpec&) const = default;
};

// Separate proof for ordinary integer-class signatures returning a full
// 32-bit scalar (e.g. VkResult). This is not a generic 64-bit, function
// pointer, floating-point, narrow or aggregate return path.
struct DirectReturn32CallSpec {
  uint8_t argc = 0xff;
  uint8_t wide_mask = 0;

  constexpr bool enabled() const { return argc > 0 && argc <= 8 && (wide_mask >> argc) == 0; }
  constexpr bool operator==(const DirectReturn32CallSpec&) const = default;
};

// Preserve the normal callable function pointer for callers that do not carry
// the typed binding (including custom trampolines and override chains).
struct TypedTrampolineBinding {
  TrampolineFunc func = nullptr;
  DirectVoidCallSpec direct{};
  DirectReturn32CallSpec direct_return32{};

  constexpr TypedTrampolineBinding() = default;
  constexpr TypedTrampolineBinding(TrampolineFunc f,
                                   DirectVoidCallSpec d = {},
                                   DirectReturn32CallSpec r = {})
      : func(f), direct(d), direct_return32(r) {}
  constexpr operator TrampolineFunc() const { return func; }
};

// Both the symbol table and vkGet*ProcAddr must retain a compile-time
// ABI proof. A short command starts with a full-width VkCommandBuffer.
// In particular, a custom trampoline with the same name cannot opt in.
constexpr bool IsShortVulkanCommand(const char* name, DirectVoidCallSpec spec) {
  return spec.enabled() && spec.argc >= 1 && spec.argc <= 4 && (spec.wide_mask & 1) &&
         name && name[0] == 'v' && name[1] == 'k' && name[2] == 'C' && name[3] == 'm' &&
         name[4] == 'd' && name[5] != '\0';
}

// Only the generated named procedure map (e.g. vkGet*ProcAddr) carries this
// distinct binding. A direct call cannot be selected by an untyped name.
struct DynamicTypedTrampolineBinding : TypedTrampolineBinding {
  constexpr DynamicTypedTrampolineBinding() = default;
  constexpr DynamicTypedTrampolineBinding(TrampolineFunc f) : TypedTrampolineBinding(f) {}
  constexpr DynamicTypedTrampolineBinding(TypedTrampolineBinding b) : TypedTrampolineBinding(b) {}
};

void MakeDirectVoidTrampolineCallable(GuestAddr pc,
                                      bool is_host_func,
                                      HostCode func,
                                      const char* name,
                                      DirectVoidCallSpec spec);

void MakeDirectReturn32TrampolineCallable(GuestAddr pc,
                                          bool is_host_func,
                                          HostCode func,
                                          const char* name,
                                          DirectReturn32CallSpec spec);

// Existing system libc stubs with exact integer-class LP64 signatures. No
// guest IFUNC discovery, callback or floating-point/aggregate ABI is involved.
enum class DirectLibcCallKind : uint8_t { kMemcmp, kMemchr, kStrlen };

void MakeDirectLibcTrampolineCallable(GuestAddr pc,
                                      bool is_host_func,
                                      HostCode func,
                                      const char* name,
                                      DirectLibcCallKind kind);
#endif

struct NamedTrampolineFunc {
  const char* name;
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
  DynamicTypedTrampolineBinding trampoline;
#else
  TrampolineFunc trampoline;
#endif
};

void MakeTrampolineCallable(GuestAddr pc,
                            bool is_host_func,
                            TrampolineFunc trampoline_func,
                            HostCode func,
                            const char* name);

// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
// Digitalis named-trampoline override seam: replaces an upstream trampoline
// registered under `name` (typically a proxied vtable method) with a Digitalis
// implementation, recording the upstream one as the delegable "original". See
// berberis/digitalis_extra_proxy/named_trampoline_override.h for the registry.
// Weak: the definition lives in libberberis_digitalis_extra_proxy_arm64
// (whole-linked into libberberis_arm64.so, so proxy libraries resolve it
// dynamically); binaries that inline this header without linking that library
// (e.g. host-test slices) resolve the symbol to null and skip the lookup.
__attribute__((weak)) TrampolineFunc FindDigitalisNamedTrampolineOverride(const char* name,
                                                                          TrampolineFunc original);
#endif
// endregion

inline void WrapHostFunctionImpl(HostCode func, TrampolineFunc trampoline_func, const char* name) {
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  if (&FindDigitalisNamedTrampolineOverride != nullptr) {
    if (TrampolineFunc replacement = FindDigitalisNamedTrampolineOverride(name, trampoline_func)) {
      trampoline_func = replacement;
    }
  }
#endif
  // endregion
  MakeTrampolineCallable(ToGuestAddr(func), true, trampoline_func, func, name);
}

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
// Other typed callers (signal handlers, vtables, JNI and custom maps) retain
// the original WrapHostFunction semantics and named-override lookup.
inline void WrapHostFunctionImpl(HostCode func, TypedTrampolineBinding binding, const char* name) {
  WrapHostFunctionImpl(func, binding.func, name);
}

inline void WrapHostFunctionImpl(HostCode func,
                                 DynamicTypedTrampolineBinding binding,
                                 const char* name) {
  // A procedure address may point at a device-specific entry rather than
  // the load-time symbol. Install the adaptor for the actual returned target.
  // The return-valued route is deliberately limited to the generated Vulkan
  // procedure table. It carries a compile-time ABI proof, never a name-only
  // signature guess. Unlike void tail calls, even one-argument scalar result
  // marshallers pay an extra call/return and save a ThreadState register.
  const bool direct_return32 = binding.direct_return32.enabled() &&
                               name && name[0] == 'v' && name[1] == 'k';
  const bool direct_void = (binding.direct.enabled() && binding.direct.argc >= 5) ||
                           IsShortVulkanCommand(name, binding.direct);
  if (!func || (!direct_return32 && !direct_void)) {
    WrapHostFunctionImpl(func, binding.func, name);
    return;
  }
  if (&FindDigitalisNamedTrampolineOverride != nullptr) {
    if (TrampolineFunc replacement = FindDigitalisNamedTrampolineOverride(name, binding.func)) {
      MakeTrampolineCallable(ToGuestAddr(func), true, replacement, func, name);
      return;
    }
  }
  if (direct_return32) {
    MakeDirectReturn32TrampolineCallable(ToGuestAddr(func), true, func, name,
                                          binding.direct_return32);
  } else {
    MakeDirectVoidTrampolineCallable(ToGuestAddr(func), true, func, name, binding.direct);
  }
}
#endif

void* UnwrapHostFunction(GuestAddr pc);

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_HOST_FUNCTION_WRAPPER_IMPL_H_
