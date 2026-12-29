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

#ifndef BERBERIS_VULKAN_BORROW_DESCRIPTOR_ARRAY_H_
#define BERBERIS_VULKAN_BORROW_DESCRIPTOR_ARRAY_H_

#include "vulkan_borrow_submit_array.h"

namespace berberis {

enum class DescriptorPayloadKind { Image, Buffer, Texel, Unsupported };

template <typename E>
constexpr bool VulkanBorrowRangeValid(GuestAddr address, size_t count, GuestAddr limit) {
  return count != 0 && address != kNullGuestAddr && address % alignof(E) == 0 &&
         address < limit && count <= (limit - address) / sizeof(E);
}

template <typename H, typename G>
constexpr bool VulkanBorrowStructLayoutMatches() {
  return std::endian::native == std::endian::little && sizeof(void*) == 8 &&
         sizeof(GuestAddr) == 8 && std::is_same_v<H, typename G::Type> &&
         std::is_standard_layout_v<H> && std::is_standard_layout_v<G> &&
         std::is_trivially_copyable_v<H> && std::is_trivially_copyable_v<G> &&
         sizeof(H) == sizeof(G) && alignof(H) == alignof(G);
}

template <typename P>
using VulkanBorrowElement = std::remove_cv_t<std::remove_pointer_t<P>>;

#define BERBERIS_DESCRIPTOR_FIELD_MATCHES(member) \
  (offsetof(H, member) == offsetof(G, member) && \
   SubmitMemberLayoutMatches<decltype(std::declval<H>().member), \
                             decltype(std::declval<G>().member)>())

template <typename H, typename G, typename GImage, typename GBuffer, typename GTexel>
constexpr bool WriteDescriptorArrayLayoutMatches() {
  return VulkanBorrowStructLayoutMatches<H, G>() &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(sType) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(pNext) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(dstSet) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(dstBinding) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(dstArrayElement) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(descriptorCount) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(descriptorType) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(pImageInfo) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(pBufferInfo) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(pTexelBufferView) &&
         SubmitMemberLayoutMatches<VulkanBorrowElement<decltype(std::declval<H>().pImageInfo)>, GImage>() &&
         SubmitMemberLayoutMatches<VulkanBorrowElement<decltype(std::declval<H>().pBufferInfo)>, GBuffer>() &&
         SubmitMemberLayoutMatches<VulkanBorrowElement<decltype(std::declval<H>().pTexelBufferView)>, GTexel>();
}

template <typename H, typename G>
constexpr bool CopyDescriptorArrayLayoutMatches() {
  return VulkanBorrowStructLayoutMatches<H, G>() &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(sType) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(pNext) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(srcSet) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(srcBinding) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(srcArrayElement) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(dstSet) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(dstBinding) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(dstArrayElement) &&
         BERBERIS_DESCRIPTOR_FIELD_MATCHES(descriptorCount);
}
#undef BERBERIS_DESCRIPTOR_FIELD_MATCHES

// The original generated array conversion passes all three descriptor payload
// pointers through identically. For an ordinary known descriptor type and
// pNext==null, borrow only after verifying the relevant payload's entire
// guest-address range; do not read it or validate opaque handles. Vulkan
// explicitly ignores the other two pointers, so leave their values unchanged.
// All extension, unknown type, unsupported layout and suspect range/count
// cases retain the original conversion without attempting the fast path.
template <typename H, typename G, typename GImage, typename GBuffer, typename GTexel,
          typename SType, typename Classify>
const H* TryBorrowVulkanWriteDescriptorArray(GuestAddr addr, size_t count, GuestAddr limit,
                                             SType expected, Classify classify) {
  if constexpr (!WriteDescriptorArrayLayoutMatches<H, G, GImage, GBuffer, GTexel>()) {
    return nullptr;
  } else {
    if (count > 4 || !VulkanBorrowRangeValid<G>(addr, count, limit)) {
      return nullptr;
    }
    using Image = VulkanBorrowElement<decltype(std::declval<H>().pImageInfo)>;
    using Buffer = VulkanBorrowElement<decltype(std::declval<H>().pBufferInfo)>;
    using Texel = VulkanBorrowElement<decltype(std::declval<H>().pTexelBufferView)>;
    using DescType = typename decltype(std::declval<G>().descriptorType)::Type;
    const G* entries = ToHostAddr<const G>(addr);
    for (size_t i = 0; i < count; ++i) {
      const G& x = entries[i];
      if (static_cast<SType>(x.sType) != expected ||
          ToGuestAddr(x.pNext) != kNullGuestAddr) {
        return nullptr;
      }
      size_t n = static_cast<size_t>(x.descriptorCount);
      bool valid = false;
      switch (classify(static_cast<DescType>(x.descriptorType))) {
        case DescriptorPayloadKind::Image:
          valid = VulkanBorrowRangeValid<Image>(ToGuestAddr(x.pImageInfo), n, limit);
          break;
        case DescriptorPayloadKind::Buffer:
          valid = VulkanBorrowRangeValid<Buffer>(ToGuestAddr(x.pBufferInfo), n, limit);
          break;
        case DescriptorPayloadKind::Texel:
          valid = VulkanBorrowRangeValid<Texel>(ToGuestAddr(x.pTexelBufferView), n, limit);
          break;
        default:
          return nullptr;
      }
      if (!valid) {
        return nullptr;
      }
    }
    return ToHostAddr<const H>(addr);
  }
}

template <typename H, typename G, typename SType>
const H* TryBorrowVulkanCopyDescriptorArray(GuestAddr addr, size_t count, GuestAddr limit,
                                            SType expected) {
  if constexpr (!CopyDescriptorArrayLayoutMatches<H, G>()) {
    return nullptr;
  } else {
    if (count > 4 || !VulkanBorrowRangeValid<G>(addr, count, limit)) {
      return nullptr;
    }
    const G* entries = ToHostAddr<const G>(addr);
    for (size_t i = 0; i < count; ++i) {
      if (static_cast<SType>(entries[i].sType) != expected ||
          ToGuestAddr(entries[i].pNext) != kNullGuestAddr ||
          static_cast<uint32_t>(entries[i].descriptorCount) == 0) {
        return nullptr;
      }
    }
    return ToHostAddr<const H>(addr);
  }
}

}  // namespace berberis

#endif  // BERBERIS_VULKAN_BORROW_DESCRIPTOR_ARRAY_H_
