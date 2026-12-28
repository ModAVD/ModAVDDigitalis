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

#ifndef BERBERIS_VULKAN_BORROW_SUBMIT2_ARRAY_H_
#define BERBERIS_VULKAN_BORROW_SUBMIT2_ARRAY_H_

#include "vulkan_borrow_descriptor_array.h"

namespace berberis {

#define BERBERIS_SUBMIT2_FIELD_MATCHES(member) \
  (offsetof(H, member) == offsetof(G, member) && \
   SubmitMemberLayoutMatches<decltype(std::declval<H>().member), \
                             decltype(std::declval<G>().member)>())

template <typename H, typename G>
constexpr bool SemaphoreSubmitInfoLayoutMatches() {
  return VulkanBorrowStructLayoutMatches<H, G>() &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(sType) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(pNext) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(semaphore) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(value) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(stageMask) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(deviceIndex);
}

template <typename H, typename G>
constexpr bool CommandBufferSubmitInfoLayoutMatches() {
  return VulkanBorrowStructLayoutMatches<H, G>() &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(sType) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(pNext) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(commandBuffer) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(deviceMask);
}

template <typename H, typename G, typename Semaphore, typename GSemaphore,
          typename Command, typename GCommand>
constexpr bool Submit2ArrayLayoutMatches() {
  return VulkanBorrowStructLayoutMatches<H, G>() &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(sType) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(pNext) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(flags) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(waitSemaphoreInfoCount) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(pWaitSemaphoreInfos) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(commandBufferInfoCount) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(pCommandBufferInfos) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(signalSemaphoreInfoCount) &&
         BERBERIS_SUBMIT2_FIELD_MATCHES(pSignalSemaphoreInfos) &&
         std::is_same_v<VulkanBorrowElement<decltype(std::declval<H>().pWaitSemaphoreInfos)>, Semaphore> &&
         std::is_same_v<VulkanBorrowElement<decltype(std::declval<H>().pSignalSemaphoreInfos)>, Semaphore> &&
         std::is_same_v<VulkanBorrowElement<decltype(std::declval<H>().pCommandBufferInfos)>, Command> &&
         SemaphoreSubmitInfoLayoutMatches<Semaphore, GSemaphore>() &&
         CommandBufferSubmitInfoLayoutMatches<Command, GCommand>();
}
#undef BERBERIS_SUBMIT2_FIELD_MATCHES

// The ordinary converter canonicalizes a zero-sized nested array to nullptr.
// Preserve that behavior by rejecting a zero count with a nonnull pointer.
// Bound the scan and prove every nested element before borrowing the top-level
// structure; no extension conversion or holder allocation is skipped unless
// the input is exactly compatible and every pNext is null.
template <typename G, typename SType>
bool IsPlainSubmit2Array(GuestAddr addr, size_t count, GuestAddr limit, SType expected) {
  if (count == 0) return addr == kNullGuestAddr;
  if (count > 4 || !VulkanBorrowRangeValid<G>(addr, count, limit)) return false;
  const G* a = ToHostAddr<const G>(addr);
  for (size_t i = 0; i < count; ++i) {
    if (static_cast<SType>(a[i].sType) != expected ||
        ToGuestAddr(a[i].pNext) != kNullGuestAddr) return false;
  }
  return true;
}

template <typename H, typename G, typename Semaphore, typename GSemaphore,
          typename Command, typename GCommand, typename SType>
const H* TryBorrowVulkanSubmit2Array(GuestAddr addr, size_t count, GuestAddr limit,
                                     SType submitType, SType semaphoreType,
                                     SType commandType) {
  if constexpr (!Submit2ArrayLayoutMatches<H, G, Semaphore, GSemaphore, Command, GCommand>()) {
    return nullptr;
  } else {
    if (count > 4 || !VulkanBorrowRangeValid<G>(addr, count, limit)) return nullptr;
    const G* entries = ToHostAddr<const G>(addr);
    // Reject any top-level extension or count overflow before scanning
    // nested arrays. Extension-heavy batches keep their original converter.
    for (size_t i = 0; i < count; ++i) {
      const G& s = entries[i];
      if (static_cast<SType>(s.sType) != submitType ||
          ToGuestAddr(s.pNext) != kNullGuestAddr ||
          static_cast<size_t>(s.waitSemaphoreInfoCount) > 4 ||
          static_cast<size_t>(s.commandBufferInfoCount) > 4 ||
          static_cast<size_t>(s.signalSemaphoreInfoCount) > 4) return nullptr;
    }
    for (size_t i = 0; i < count; ++i) {
      const G& s = entries[i];
      if (!IsPlainSubmit2Array<GSemaphore>(ToGuestAddr(s.pWaitSemaphoreInfos),
             static_cast<size_t>(s.waitSemaphoreInfoCount), limit, semaphoreType) ||
          !IsPlainSubmit2Array<GCommand>(ToGuestAddr(s.pCommandBufferInfos),
             static_cast<size_t>(s.commandBufferInfoCount), limit, commandType) ||
          !IsPlainSubmit2Array<GSemaphore>(ToGuestAddr(s.pSignalSemaphoreInfos),
             static_cast<size_t>(s.signalSemaphoreInfoCount), limit, semaphoreType)) return nullptr;
    }
    return ToHostAddr<const H>(addr);
  }
}

}  // namespace berberis
#endif  // BERBERIS_VULKAN_BORROW_SUBMIT2_ARRAY_H_
