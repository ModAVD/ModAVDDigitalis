// Copyright (C) 2026 ModAVD contributors
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//     http://www.apache.org/licenses/LICENSE-2.0
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef BERBERIS_VULKAN_BORROW_BARRIER_ARRAY_H_
#define BERBERIS_VULKAN_BORROW_BARRIER_ARRAY_H_

#include "vulkan_borrow_submit_array.h"

namespace berberis {

enum class BarrierArrayKind { Memory, Buffer, Image, Memory2, Buffer2, Image2 };

// Restricted to the three original and three Synchronization2 barrier types. Their generated
// marshaller's only semantic conversion is pNext; GuestType of a scalar,
// handle or inline compatible structure converts identically. Prove every
// field and the whole array stride at compile time, including the inline
// subresourceRange wrapper (whose Type is exactly the host struct).
template <BarrierArrayKind Kind, typename H, typename G>
constexpr bool BarrierArrayLayoutMatches() {
  if constexpr (std::endian::native != std::endian::little ||
                sizeof(void*) != 8 || sizeof(GuestAddr) != 8 ||
                !std::is_same_v<H, typename G::Type> ||
                !std::is_standard_layout_v<H> || !std::is_standard_layout_v<G> ||
                !std::is_trivially_copyable_v<H> || !std::is_trivially_copyable_v<G> ||
                sizeof(H) != sizeof(G) || alignof(H) != alignof(G)) {
    return false;
  } else {
#define BERBERIS_BARRIER_FIELD_MATCHES(member) \
    (offsetof(H, member) == offsetof(G, member) && \
     SubmitMemberLayoutMatches<decltype(std::declval<H>().member), \
                               decltype(std::declval<G>().member)>())
    constexpr bool common = BERBERIS_BARRIER_FIELD_MATCHES(sType) &&
                            BERBERIS_BARRIER_FIELD_MATCHES(pNext) &&
                            BERBERIS_BARRIER_FIELD_MATCHES(srcAccessMask) &&
                            BERBERIS_BARRIER_FIELD_MATCHES(dstAccessMask);
    constexpr bool stage_layout = [] {
      if constexpr (Kind == BarrierArrayKind::Memory2 || Kind == BarrierArrayKind::Buffer2 ||
                    Kind == BarrierArrayKind::Image2) {
        return BERBERIS_BARRIER_FIELD_MATCHES(srcStageMask) &&
               BERBERIS_BARRIER_FIELD_MATCHES(dstStageMask);
      } else {
        return true;
      }
    }();
    if constexpr (Kind == BarrierArrayKind::Memory || Kind == BarrierArrayKind::Memory2) {
      return common && stage_layout;
    } else if constexpr (Kind == BarrierArrayKind::Buffer || Kind == BarrierArrayKind::Buffer2) {
      return common && stage_layout &&
             BERBERIS_BARRIER_FIELD_MATCHES(srcQueueFamilyIndex) &&
             BERBERIS_BARRIER_FIELD_MATCHES(dstQueueFamilyIndex) &&
             BERBERIS_BARRIER_FIELD_MATCHES(buffer) &&
             BERBERIS_BARRIER_FIELD_MATCHES(offset) &&
             BERBERIS_BARRIER_FIELD_MATCHES(size);
    } else if constexpr (Kind == BarrierArrayKind::Image || Kind == BarrierArrayKind::Image2) {
      return common && stage_layout &&
             BERBERIS_BARRIER_FIELD_MATCHES(oldLayout) &&
             BERBERIS_BARRIER_FIELD_MATCHES(newLayout) &&
             BERBERIS_BARRIER_FIELD_MATCHES(srcQueueFamilyIndex) &&
             BERBERIS_BARRIER_FIELD_MATCHES(dstQueueFamilyIndex) &&
             BERBERIS_BARRIER_FIELD_MATCHES(image) &&
             BERBERIS_BARRIER_FIELD_MATCHES(subresourceRange);
    } else {
      return false;
    }
#undef BERBERIS_BARRIER_FIELD_MATCHES
  }
}

// Vulkan input objects must remain valid and unchanged in this synchronous
// call. An extension-bearing or otherwise unproven array ALWAYS uses the
// original allocator and field/extension conversion.
template <BarrierArrayKind Kind, typename H, typename G, typename SType>
const H* TryBorrowVulkanBarrierArray(GuestAddr address, size_t count, GuestAddr limit,
                                     SType expected_type) {
  if constexpr (!BarrierArrayLayoutMatches<Kind, H, G>()) {
    return nullptr;
  } else {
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

#endif  // BERBERIS_VULKAN_BORROW_BARRIER_ARRAY_H_
