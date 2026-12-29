/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "digitalis_host_native_bridge.h"

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)

#include <cstdint>
#include <cstring>

#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

namespace {

template <typename Func>
void Wrap(void* func, const char* symbol) {
  WrapHostFunction(reinterpret_cast<Func*>(func), symbol);
}

// system/core/libnativebridge/include/nativebridge/native_bridge.h. Only functions that take
// nothing or a string and return a plain value: nothing in them differs between guest and host.
constexpr struct {
  const char* symbol;
  void (*wrap)(void* func, const char* symbol);
} kQueries[] = {
    {"NativeBridgeAvailable", Wrap<bool()>},
    {"NativeBridgeError", Wrap<bool()>},
    {"NativeBridgeGetVersion", Wrap<uint32_t()>},
    {"NativeBridgeInitialized", Wrap<bool()>},
    {"NativeBridgeNameAcceptable", Wrap<bool(const char*)>},
    {"NeedsNativeBridge", Wrap<bool(const char*)>},
};

}  // namespace

bool WrapHostNativeBridgeQuery(const char* soname, const char* symbol, void* func) {
  if (std::strcmp(soname, "libnativebridge.so") != 0) {
    return false;
  }
  for (const auto& query : kQueries) {
    if (std::strcmp(symbol, query.symbol) == 0) {
      // The address is cached as not executable, and only an unknown one can be wrapped.
      const GuestAddr pc = ToGuestAddr(func);
      TranslationCache::GetInstance()->InvalidateGuestRange(pc, pc + 1);
      query.wrap(func, query.symbol);
      return true;
    }
  }
  return false;
}

}  // namespace berberis

#endif  // defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
