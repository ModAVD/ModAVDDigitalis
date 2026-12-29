/*
 * Copyright (C) 2026 The Digitalis Project
 * SPDX-License-Identifier: Apache-2.0
 */
#ifndef BERBERIS_RUNTIME_PRIMITIVES_INDIRECT_CALL_PROFILE_H_
#define BERBERIS_RUNTIME_PRIMITIVES_INDIRECT_CALL_PROFILE_H_

#include <atomic>
#include <cstdint>
#include <utility>

#include "berberis/guest_state/guest_addr.h"

namespace berberis {

// The translation cache owns only a pointer. Observation words live in a
// bounded process-lifetime pool because old generated regions may execute
// briefly after promotion or invalidation.
struct IndirectCallProfile {
  GuestAddr branch_pc = 0;
  std::atomic<uint64_t> first{0};
  std::atomic<uint64_t> second{0};
  std::atomic<uint8_t> first_confirmed{0};
  std::atomic<uint8_t> second_confirmed{0};
  std::atomic<uint8_t> overflow{0};  // three or more distinct targets observed

  [[nodiscard]] std::pair<GuestAddr, GuestAddr> PredictionsAt(GuestAddr pc) const {
    // A single repeated target can use the same guarded slot lookup as RET.
    // Once a second target appears, wait for both to be confirmed.
    if (pc != branch_pc || !first_confirmed.load(std::memory_order_acquire)) {
      return {};
    }
    uint64_t a = first.load(std::memory_order_acquire);
    uint64_t b = second.load(std::memory_order_acquire);
    // Do not canonicalize a guest target. Specialize only already-canonical,
    // nonzero A64 PCs; malformed/tagged targets retain their generic path.
    if (!a || a == b || (a >> 48) || (b >> 48) || (a & 3) || (b & 3) ||
        (b && !second_confirmed.load(std::memory_order_acquire)) ||
        overflow.load(std::memory_order_acquire)) {
      return {};
    }
    return {static_cast<GuestAddr>(a), static_cast<GuestAddr>(b)};
  }
};

}  // namespace berberis
#endif  // BERBERIS_RUNTIME_PRIMITIVES_INDIRECT_CALL_PROFILE_H_
