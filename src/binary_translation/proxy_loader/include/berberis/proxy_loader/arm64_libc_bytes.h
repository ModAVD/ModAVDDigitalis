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

#ifndef BERBERIS_PROXY_LOADER_ARM64_LIBC_BYTES_H_
#define BERBERIS_PROXY_LOADER_ARM64_LIBC_BYTES_H_

#include <cstddef>
#include <cstdint>

#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime_primitives/host_code.h"

namespace berberis {

// An already-registered bionic memcpy, not a generic guest call-target hook.
// A single 128-bit copy is valid at any alignment. Leave transfers crossing
// a 4 KiB subpage to the original callee, preserving its faulting behavior
// at mapping boundaries. Copy exactly the 16 bytes (other lengths use the original
// function). No load widening, atomics, game fingerprints or changes to
// memmove's overlapping-copy semantics.
inline void Arm64LibcMemcpy(HostCode callee, ThreadState* state) {
  auto& cpu = state->cpu;
  void* dst = ToHostAddr<void>(cpu.x[0]);
  const void* src = ToHostAddr<const void>(cpu.x[1]);
  const size_t n = static_cast<size_t>(cpu.x[2]);
  // Every supported host page is at least 4 KiB; this conservative check also
  // works unchanged on hosts with larger pages. No device-specific page size.
  constexpr uintptr_t kSubpageMask = 4095;
  constexpr uintptr_t kLastStart = kSubpageMask + 1 - 16;
  if (n == 16 && (cpu.x[0] & kSubpageMask) <= kLastStart &&
      (cpu.x[1] & kSubpageMask) <= kLastStart) {
    __builtin_memcpy(dst, src, 16);
    return;  // x0 already contains dst, the specified result of memcpy.
  }
  const auto host_memcpy = AsFuncPtr<void* (*)(void*, const void*, size_t)>(callee);
  // The canonical memcpy cannot call guest code and always returns dst. x0
  // already holds that exact pointer. Do not spill state across this call merely
  // to write it back to itself: the compiler can tail-call the host function.
  host_memcpy(dst, src, n);
}

// Keep the established host-registered stub and exact host target for normal
// lengths. Specialize one 16-byte fill when it stays inside a 4 KiB subpage.
// As for memcpy, the canonical memset always returns x0 unchanged, so the
// fallback also needs no register spill merely to copy back the result.
inline void Arm64LibcMemset(HostCode callee, ThreadState* state) {
  auto& cpu = state->cpu;
  void* dst = ToHostAddr<void>(cpu.x[0]);
  const int value = static_cast<int32_t>(cpu.x[1]);
  const size_t n = static_cast<size_t>(cpu.x[2]);
  if (n == 16 && (cpu.x[0] & 4095) <= 4080) {
    __builtin_memset(dst, value, 16);
    return;
  }
  AsFuncPtr<void* (*)(void*, int, size_t)>(callee)(dst, value, n);
}

// bionic int memcmp(const void*, const void*, size_t), ARM64 -> x86_64 LP64.
// The upstream generated primary marshaller narrows x2 to unsigned int. Keep
// its resolved host target and its usual entry, signal and return machinery;
// only correct argument width. AAPCS64 returns the int in w0.
inline void Arm64LibcMemcmp(HostCode callee, ThreadState* state) {
  static_assert(sizeof(size_t) == sizeof(uint64_t));
  const auto host_memcmp = AsFuncPtr<int (*)(const void*, const void*, size_t)>(callee);
  auto& cpu = state->cpu;
  const int result = host_memcmp(ToHostAddr<const void>(cpu.x[0]),
                                 ToHostAddr<const void>(cpu.x[1]),
                                 static_cast<size_t>(cpu.x[2]));
  cpu.x[0] = static_cast<uint32_t>(result);
}

}  // namespace berberis

#endif  // BERBERIS_PROXY_LOADER_ARM64_LIBC_BYTES_H_
