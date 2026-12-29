// Copyright (C) 2026 The Android Open Source Project
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//     http://www.apache.org/licenses/LICENSE-2.0
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef BERBERIS_VULKAN_BORROW_SUBMIT_ARRAY_H_
#define BERBERIS_VULKAN_BORROW_SUBMIT_ARRAY_H_

#include <bit>
#include <cstddef>
#include <type_traits>
#include <utility>

#include "berberis/guest_state/guest_addr.h"

namespace berberis {

// The generated ordinary path already passes the semaphore, stage and
// command-buffer arrays through unchanged. Prove each element's representation
// as well as every field's representation and offset in VkSubmitInfo itself.
template <typename H, typename G>
constexpr bool SubmitMemberLayoutMatches() {
  return std::is_same_v<H, typename G::Type> &&
         sizeof(H) == sizeof(G) && alignof(H) == alignof(G) &&
         std::is_trivially_copyable_v<H> && std::is_trivially_copyable_v<G> &&
         std::is_standard_layout_v<G>;
}

template <typename H, typename G, typename GSemaphore, typename GStage, typename GCommand>
constexpr bool SubmitArrayLayoutMatches() {
  if constexpr (std::endian::native != std::endian::little ||
                sizeof(void*) != 8 || sizeof(GuestAddr) != 8 ||
                !std::is_standard_layout_v<H> || !std::is_standard_layout_v<G> ||
                !std::is_trivially_copyable_v<H> || !std::is_trivially_copyable_v<G> ||
                sizeof(H) != sizeof(G) || alignof(H) != alignof(G)) {
    return false;
  } else {
#define BERBERIS_SUBMIT_FIELD_MATCHES(member) \
    (offsetof(H, member) == offsetof(G, member) && \
     SubmitMemberLayoutMatches<decltype(std::declval<H>().member), \
                               decltype(std::declval<G>().member)>())
    using Semaphore = std::remove_cv_t<std::remove_pointer_t<decltype(std::declval<H>().pWaitSemaphores)>>;
    using Stage = std::remove_cv_t<std::remove_pointer_t<decltype(std::declval<H>().pWaitDstStageMask)>>;
    using Command = std::remove_cv_t<std::remove_pointer_t<decltype(std::declval<H>().pCommandBuffers)>>;
    return BERBERIS_SUBMIT_FIELD_MATCHES(sType) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(pNext) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(waitSemaphoreCount) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(pWaitSemaphores) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(pWaitDstStageMask) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(commandBufferCount) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(pCommandBuffers) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(signalSemaphoreCount) &&
           BERBERIS_SUBMIT_FIELD_MATCHES(pSignalSemaphores) &&
           std::is_same_v<decltype(std::declval<H>().pWaitSemaphores),
                          decltype(std::declval<H>().pSignalSemaphores)> &&
           SubmitMemberLayoutMatches<Semaphore, GSemaphore>() &&
           SubmitMemberLayoutMatches<Stage, GStage>() &&
           SubmitMemberLayoutMatches<Command, GCommand>();
#undef BERBERIS_SUBMIT_FIELD_MATCHES
  }
}

// Vulkan input memory is required to remain valid and unmodified during a
// call. This optimization relies on that API contract, exactly like the
// existing pass-through of compatible Vulkan arrays. An unsynchronized guest
// modifying pNext after the check violates that contract; zero-copy cannot
// provide a snapshot against such invalid concurrent mutation.
template <typename H, typename G, typename GSemaphore, typename GStage, typename GCommand,
          typename SType>
const H* TryBorrowVulkanSubmitArray(GuestAddr address, size_t count, GuestAddr limit,
                                    SType expected_type) {
  if constexpr (!SubmitArrayLayoutMatches<H, G, GSemaphore, GStage, GCommand>()) {
    return nullptr;
  } else {
    // Bound the scan; use the original allocator/converter for any larger
    // array or unexpected element. Check the whole top-level range before any
    // reads, without probing unrelated guest memory.
    if (count == 0 || count > 4 || address == kNullGuestAddr ||
        address % alignof(G) != 0 || address >= limit ||
        count > (limit - address) / sizeof(G)) {
      return nullptr;
    }
    const G* entries = ToHostAddr<const G>(address);
    for (size_t i = 0; i < count; ++i) {
      if (static_cast<SType>(entries[i].sType) != expected_type ||
          ToGuestAddr(entries[i].pNext) != kNullGuestAddr) {
        return nullptr;
      }
    }
    return ToHostAddr<const H>(address);
  }
}

}  // namespace berberis

#endif  // BERBERIS_VULKAN_BORROW_SUBMIT_ARRAY_H_
