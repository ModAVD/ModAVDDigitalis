// SPDX-License-Identifier: Apache-2.0
// Prepared original Vulkan declarations, generated map and ordinary wrappers.
// @UPSTREAM_VULKAN@
#include "digitalis_ci_dynamic_common.h"

namespace berberis {
namespace {
constexpr uint32_t kArrayMax = 5;
std::array<uint64_t, 128> dynamic_handles{};
uint32_t dynamic_version;
std::array<uint64_t, 4> dynamic_input{};
std::array<std::array<uint64_t, 3>, kArrayMax> dynamic_nested_input{};

template <typename T>
T LocalHandle(size_t index) {
  return reinterpret_cast<T>(&dynamic_handles[index]);
}
template <typename T>
bool ValidOrdinaryArray(uint32_t count, const T* data) {
  if (count > kArrayMax || (count && !data)) {
    ADD_FAILURE() << "Wrong count or absent ordinary array";
    return false;
  }
  return true;
}
template <typename T>
void RecordSubmit(DynamicWords& words, const T& s) {
  // These compatible handle/stage arrays are forwarded in place even when
  // the containing extended VkSubmitInfo array requires a host holder.
  words.insert(words.end(), {DynamicWord(s.sType), DynamicWord(s.pNext), s.waitSemaphoreCount,
                            DynamicWord(s.pWaitSemaphores), DynamicWord(s.pWaitDstStageMask),
                            DynamicWord(s.pCommandBuffers), DynamicWord(s.pSignalSemaphores)});
  if (!ValidOrdinaryArray(s.waitSemaphoreCount, s.pWaitSemaphores) ||
      !ValidOrdinaryArray(s.waitSemaphoreCount, s.pWaitDstStageMask)) return;
  for (uint32_t j = 0; j < s.waitSemaphoreCount; ++j) {
    words.insert(words.end(), {DynamicWord(s.pWaitSemaphores[j]),
                              DynamicWord(s.pWaitDstStageMask[j])});
  }
  DynamicArray(words, s.commandBufferCount, s.pCommandBuffers);
  DynamicArray(words, s.signalSemaphoreCount, s.pSignalSemaphores);
}
template <typename T>
void RecordSemaphoreSubmit(DynamicWords& words, const T& s) {
  words.insert(words.end(), {DynamicWord(s.sType), DynamicWord(s.pNext), DynamicWord(s.semaphore),
                            s.value, DynamicWord(s.stageMask), s.deviceIndex});
}
template <typename T>
void RecordSubmit2(DynamicWords& words, const T& s) {
  words.insert(words.end(), {DynamicWord(s.sType), DynamicWord(s.pNext), DynamicWord(s.flags),
                            s.waitSemaphoreInfoCount});
  if (!ValidOrdinaryArray(s.waitSemaphoreInfoCount, s.pWaitSemaphoreInfos) ||
      !ValidOrdinaryArray(s.commandBufferInfoCount, s.pCommandBufferInfos) ||
      !ValidOrdinaryArray(s.signalSemaphoreInfoCount, s.pSignalSemaphoreInfos)) return;
  for (uint32_t j = 0; j < s.waitSemaphoreInfoCount; ++j)
    RecordSemaphoreSubmit(words, s.pWaitSemaphoreInfos[j]);
  words.push_back(s.commandBufferInfoCount);
  for (uint32_t j = 0; j < s.commandBufferInfoCount; ++j) {
    const auto& c = s.pCommandBufferInfos[j];
    words.insert(words.end(), {DynamicWord(c.sType), DynamicWord(c.pNext),
                              DynamicWord(c.commandBuffer), c.deviceMask});
  }
  words.push_back(s.signalSemaphoreInfoCount);
  for (uint32_t j = 0; j < s.signalSemaphoreInfoCount; ++j)
    RecordSemaphoreSubmit(words, s.pSignalSemaphoreInfos[j]);
}
template <typename T>
void RecordMemory(DynamicWords& words, const T& s) {
  words.insert(words.end(), {DynamicWord(s.sType), DynamicWord(s.pNext),
                            DynamicWord(s.srcAccessMask), DynamicWord(s.dstAccessMask)});
}
template <typename T>
void RecordMemory2(DynamicWords& words, const T& s) {
  RecordMemory(words, s);
  words.insert(words.end(), {DynamicWord(s.srcStageMask), DynamicWord(s.dstStageMask)});
}
template <typename T>
void RecordBufferTail(DynamicWords& words, const T& s) {
  words.insert(words.end(), {s.srcQueueFamilyIndex, s.dstQueueFamilyIndex, DynamicWord(s.buffer),
                            s.offset, s.size});
}
template <typename T>
void RecordImageTail(DynamicWords& words, const T& s) {
  auto r = s.subresourceRange;
  words.insert(words.end(), {DynamicWord(s.oldLayout), DynamicWord(s.newLayout),
                            s.srcQueueFamilyIndex, s.dstQueueFamilyIndex, DynamicWord(s.image),
                            DynamicWord(r.aspectMask), r.baseMipLevel, r.levelCount,
                            r.baseArrayLayer, r.layerCount});
}
template <typename M, typename B, typename I>
void RecordBarriers(DynamicWords& words, uint32_t mc, const M* m, uint32_t bc, const B* b,
                    uint32_t ic, const I* i) {
  if (!ValidOrdinaryArray(mc, m) || !ValidOrdinaryArray(bc, b) ||
      !ValidOrdinaryArray(ic, i)) return;
  words.push_back(mc);
  for (uint32_t j = 0; j < mc; ++j) RecordMemory(words, m[j]);
  words.push_back(bc);
  for (uint32_t j = 0; j < bc; ++j) {
    RecordMemory(words, b[j]);
    RecordBufferTail(words, b[j]);
  }
  words.push_back(ic);
  for (uint32_t j = 0; j < ic; ++j) {
    RecordMemory(words, i[j]);
    RecordImageTail(words, i[j]);
  }
}
template <typename T>
void RecordDependency(DynamicWords& words, const T& d) {
  words.insert(words.end(), {DynamicWord(d.sType), DynamicWord(d.pNext), DynamicWord(d.dependencyFlags),
                            d.memoryBarrierCount});
  if (!ValidOrdinaryArray(d.memoryBarrierCount, d.pMemoryBarriers) ||
      !ValidOrdinaryArray(d.bufferMemoryBarrierCount, d.pBufferMemoryBarriers) ||
      !ValidOrdinaryArray(d.imageMemoryBarrierCount, d.pImageMemoryBarriers)) return;
  for (uint32_t j = 0; j < d.memoryBarrierCount; ++j) RecordMemory2(words, d.pMemoryBarriers[j]);
  words.push_back(d.bufferMemoryBarrierCount);
  for (uint32_t j = 0; j < d.bufferMemoryBarrierCount; ++j) {
    RecordMemory2(words, d.pBufferMemoryBarriers[j]);
    RecordBufferTail(words, d.pBufferMemoryBarriers[j]);
  }
  words.push_back(d.imageMemoryBarrierCount);
  for (uint32_t j = 0; j < d.imageMemoryBarrierCount; ++j) {
    RecordMemory2(words, d.pImageMemoryBarriers[j]);
    RecordImageTail(words, d.pImageMemoryBarriers[j]);
  }
}
template <typename T>
void RecordWrite(DynamicWords& words, const T& s) {
  words.insert(words.end(), {DynamicWord(s.sType), DynamicWord(s.pNext), DynamicWord(s.dstSet),
                            s.dstBinding, s.dstArrayElement, s.descriptorCount,
                            DynamicWord(s.descriptorType)});
  // Valid public descriptor categories, each with its own local payload.
  if (s.descriptorCount != 1) {
    ADD_FAILURE() << "Wrong ordinary descriptor count";
    return;
  }
  for (uint32_t k = 0; k < s.descriptorCount; ++k) {
    switch (DynamicWord(s.descriptorType)) {
      case VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:
        if (!s.pImageInfo) { ADD_FAILURE() << "Absent image payload"; return; }
        words.insert(words.end(), {DynamicWord(s.pImageInfo), DynamicWord(s.pImageInfo[k].sampler),
                                  DynamicWord(s.pImageInfo[k].imageView),
                                  DynamicWord(s.pImageInfo[k].imageLayout)});
        break;
      case VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:
        if (!s.pBufferInfo) { ADD_FAILURE() << "Absent buffer payload"; return; }
        words.insert(words.end(), {DynamicWord(s.pBufferInfo), DynamicWord(s.pBufferInfo[k].buffer),
                                  s.pBufferInfo[k].offset, s.pBufferInfo[k].range});
        break;
      case VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:
        if (!s.pTexelBufferView) { ADD_FAILURE() << "Absent texel payload"; return; }
        words.insert(words.end(), {DynamicWord(s.pTexelBufferView), DynamicWord(s.pTexelBufferView[k])});
        break;
      default:
        words.push_back(0);
    }
  }
}
template <typename T>
void RecordCopy(DynamicWords& words, const T& s) {
  words.insert(words.end(), {DynamicWord(s.sType), DynamicWord(s.pNext),
                            DynamicWord(s.srcSet), s.srcBinding, s.srcArrayElement,
                            DynamicWord(s.dstSet), s.dstBinding, s.dstArrayElement, s.descriptorCount});
}
VkResult FakeDeviceIdle(VkDevice device) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(device)};
  return static_cast<VkResult>(0);
}
VkResult FakeEnumerateVersion(uint32_t* version) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(version)};
  *version = dynamic_variant ? VK_MAKE_API_VERSION(0, 1, 3, 7) : VK_MAKE_API_VERSION(0, 1, 1, 2);
  return static_cast<VkResult>(0);
}
void FakeDraw(VkCommandBuffer command, uint32_t vertices, uint32_t instances,
              uint32_t first_vertex, uint32_t first_instance) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(command), vertices, instances, first_vertex, first_instance};
}
VkResult FakeWaitFences(VkDevice device, uint32_t count, const VkFence* fences,
                        VkBool32 all, uint64_t timeout) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(device), all, timeout, DynamicWord(fences)};
  DynamicArray(dynamic_observed, count, fences);
  return static_cast<VkResult>(dynamic_variant ? 2 : 0);
}
VkResult FakeResetFences(VkDevice device, uint32_t count, const VkFence* fences) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(device), DynamicWord(fences)};
  DynamicArray(dynamic_observed, count, fences);
  return static_cast<VkResult>(0);
}
void FakeBindSets(VkCommandBuffer command, VkPipelineBindPoint bind, VkPipelineLayout layout,
                  uint32_t first, uint32_t count, const VkDescriptorSet* sets,
                  uint32_t offsets, const uint32_t* values) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(command), DynamicWord(bind), DynamicWord(layout), first,
                      DynamicWord(sets), DynamicWord(values)};
  DynamicArray(dynamic_observed, count, sets);
  DynamicArray(dynamic_observed, offsets, values);
}
VkResult FakeQueueSubmit(VkQueue queue, uint32_t count, const VkSubmitInfo* submit, VkFence fence) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(queue), count, DynamicWord(fence),
                       DynamicWord(submit) == dynamic_input[0]};
  if (!ValidOrdinaryArray(count, submit)) return static_cast<VkResult>(0);
  for (uint32_t j = 0; j < count; ++j) RecordSubmit(dynamic_observed, submit[j]);
  return static_cast<VkResult>(0);
}
VkResult FakeQueueSubmit2(VkQueue queue, uint32_t count, const VkSubmitInfo2* submit, VkFence fence) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(queue), count, DynamicWord(fence),
                       DynamicWord(submit) == dynamic_input[0]};
  if (!ValidOrdinaryArray(count, submit)) return static_cast<VkResult>(0);
  for (uint32_t j = 0; j < count; ++j) {
    const auto& s = submit[j];
    const auto& original = dynamic_nested_input[j];
    dynamic_observed.insert(dynamic_observed.end(), {
        DynamicWord(s.pWaitSemaphoreInfos) == original[0],
        DynamicWord(s.pCommandBufferInfos) == original[1],
        DynamicWord(s.pSignalSemaphoreInfos) == original[2]});
    RecordSubmit2(dynamic_observed, s);
  }
  return static_cast<VkResult>(0);
}
void FakePipelineBarrier(VkCommandBuffer command, VkPipelineStageFlags src, VkPipelineStageFlags dst,
                         VkDependencyFlags dependency, uint32_t mc, const VkMemoryBarrier* m,
                         uint32_t bc, const VkBufferMemoryBarrier* b,
                         uint32_t ic, const VkImageMemoryBarrier* i) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(command), src, dst, dependency,
                      DynamicWord(m) == dynamic_input[0], DynamicWord(b) == dynamic_input[1],
                      DynamicWord(i) == dynamic_input[2]};
  RecordBarriers(dynamic_observed, mc, m, bc, b, ic, i);
}
void FakePipelineBarrier2(VkCommandBuffer command, const VkDependencyInfo* d) {
  ++dynamic_target_count;
  if (!d) { ADD_FAILURE() << "Absent ordinary dependency"; return; }
  dynamic_observed = {DynamicWord(command), DynamicWord(d) == dynamic_input[3],
                       DynamicWord(d->pMemoryBarriers) == dynamic_input[0],
                       DynamicWord(d->pBufferMemoryBarriers) == dynamic_input[1],
                       DynamicWord(d->pImageMemoryBarriers) == dynamic_input[2]};
  RecordDependency(dynamic_observed, *d);
}
void FakeUpdateDescriptors(VkDevice device, uint32_t wc, const VkWriteDescriptorSet* w,
                            uint32_t cc, const VkCopyDescriptorSet* c) {
  ++dynamic_target_count;
  dynamic_observed = {DynamicWord(device), wc, cc, DynamicWord(w) == dynamic_input[0],
                       DynamicWord(c) == dynamic_input[1]};
  if (!ValidOrdinaryArray(wc, w) || !ValidOrdinaryArray(cc, c)) return;
  for (uint32_t j = 0; j < wc; ++j) RecordWrite(dynamic_observed, w[j]);
  for (uint32_t j = 0; j < cc; ++j) RecordCopy(dynamic_observed, c[j]);
}

static_assert(std::is_same_v<decltype(&FakeDeviceIdle), PFN_vkDeviceWaitIdle>);
static_assert(std::is_same_v<decltype(&FakeEnumerateVersion), PFN_vkEnumerateInstanceVersion>);
static_assert(std::is_same_v<decltype(&FakeDraw), PFN_vkCmdDraw>);
static_assert(std::is_same_v<decltype(&FakeWaitFences), PFN_vkWaitForFences>);
static_assert(std::is_same_v<decltype(&FakeResetFences), PFN_vkResetFences>);
static_assert(std::is_same_v<decltype(&FakeBindSets), PFN_vkCmdBindDescriptorSets>);
static_assert(std::is_same_v<decltype(&FakeQueueSubmit), PFN_vkQueueSubmit>);
static_assert(std::is_same_v<decltype(&FakeQueueSubmit2), PFN_vkQueueSubmit2>);
static_assert(std::is_same_v<decltype(&FakePipelineBarrier), PFN_vkCmdPipelineBarrier>);
static_assert(std::is_same_v<decltype(&FakePipelineBarrier2), PFN_vkCmdPipelineBarrier2>);
static_assert(std::is_same_v<decltype(&FakeUpdateDescriptors), PFN_vkUpdateDescriptorSets>);

PFN_vkVoidFunction FakeVkLookup(const char* name) {
  ++dynamic_lookup_count;
  dynamic_lookup_name = name;
#define LOCAL_PROC(symbol, target) \
  if (!std::strcmp(name, #symbol)) return reinterpret_cast<PFN_vkVoidFunction>(&target)
  LOCAL_PROC(vkDeviceWaitIdle, FakeDeviceIdle);
  LOCAL_PROC(vkEnumerateInstanceVersion, FakeEnumerateVersion);
  LOCAL_PROC(vkCmdDraw, FakeDraw);
  LOCAL_PROC(vkWaitForFences, FakeWaitFences);
  LOCAL_PROC(vkResetFences, FakeResetFences);
  LOCAL_PROC(vkCmdBindDescriptorSets, FakeBindSets);
  LOCAL_PROC(vkQueueSubmit, FakeQueueSubmit);
  LOCAL_PROC(vkQueueSubmit2, FakeQueueSubmit2);
  LOCAL_PROC(vkQueueSubmit2KHR, FakeQueueSubmit2);
  LOCAL_PROC(vkCmdPipelineBarrier, FakePipelineBarrier);
  LOCAL_PROC(vkCmdPipelineBarrier2, FakePipelineBarrier2);
  LOCAL_PROC(vkCmdPipelineBarrier2KHR, FakePipelineBarrier2);
  LOCAL_PROC(vkUpdateDescriptorSets, FakeUpdateDescriptors);
#undef LOCAL_PROC
  return nullptr;
}
PFN_vkVoidFunction FakeDeviceProc(VkDevice device, const char* name) {
  dynamic_lookup_handle = DynamicWord(device);
  return FakeVkLookup(name);
}
PFN_vkVoidFunction FakeInstanceProc(VkInstance instance, const char* name) {
  dynamic_lookup_handle = DynamicWord(instance);
  return FakeVkLookup(name);
}
static_assert(std::is_same_v<decltype(&FakeDeviceProc), PFN_vkGetDeviceProcAddr>);
static_assert(std::is_same_v<decltype(&FakeInstanceProc), PFN_vkGetInstanceProcAddr>);


// The public LP64 Vulkan header is the independent input layout oracle. The
// guest types used by the actual generated wrapper must agree field-for-field.
#define CHECK_LAYOUT(T) \
  static_assert(sizeof(::T) == sizeof(GuestType<T>)); \
  static_assert(alignof(::T) == alignof(GuestType<T>))
#define CHECK_MEMBER(T, f) \
  static_assert(offsetof(::T, f) == offsetof(GuestType<T>, f))
CHECK_LAYOUT(VkSubmitInfo);
CHECK_MEMBER(VkSubmitInfo, sType); CHECK_MEMBER(VkSubmitInfo, pNext);
CHECK_MEMBER(VkSubmitInfo, waitSemaphoreCount); CHECK_MEMBER(VkSubmitInfo, pWaitSemaphores);
CHECK_MEMBER(VkSubmitInfo, pWaitDstStageMask); CHECK_MEMBER(VkSubmitInfo, commandBufferCount);
CHECK_MEMBER(VkSubmitInfo, pCommandBuffers); CHECK_MEMBER(VkSubmitInfo, signalSemaphoreCount);
CHECK_MEMBER(VkSubmitInfo, pSignalSemaphores);
CHECK_LAYOUT(VkSubmitInfo2); CHECK_LAYOUT(VkSemaphoreSubmitInfo); CHECK_LAYOUT(VkCommandBufferSubmitInfo);
CHECK_MEMBER(VkSubmitInfo2, sType); CHECK_MEMBER(VkSubmitInfo2, pNext); CHECK_MEMBER(VkSubmitInfo2, flags);
CHECK_MEMBER(VkSubmitInfo2, waitSemaphoreInfoCount); CHECK_MEMBER(VkSubmitInfo2, pWaitSemaphoreInfos);
CHECK_MEMBER(VkSubmitInfo2, commandBufferInfoCount); CHECK_MEMBER(VkSubmitInfo2, pCommandBufferInfos);
CHECK_MEMBER(VkSubmitInfo2, signalSemaphoreInfoCount); CHECK_MEMBER(VkSubmitInfo2, pSignalSemaphoreInfos);
CHECK_MEMBER(VkSemaphoreSubmitInfo, semaphore); CHECK_MEMBER(VkSemaphoreSubmitInfo, value);
CHECK_MEMBER(VkSemaphoreSubmitInfo, stageMask); CHECK_MEMBER(VkSemaphoreSubmitInfo, deviceIndex);
CHECK_MEMBER(VkCommandBufferSubmitInfo, commandBuffer); CHECK_MEMBER(VkCommandBufferSubmitInfo, deviceMask);
CHECK_LAYOUT(VkMemoryBarrier); CHECK_LAYOUT(VkBufferMemoryBarrier); CHECK_LAYOUT(VkImageMemoryBarrier);
CHECK_LAYOUT(VkMemoryBarrier2); CHECK_LAYOUT(VkBufferMemoryBarrier2); CHECK_LAYOUT(VkImageMemoryBarrier2);
#define CHECK_BARRIER(T) CHECK_MEMBER(T, sType); CHECK_MEMBER(T, pNext); \
  CHECK_MEMBER(T, srcAccessMask); CHECK_MEMBER(T, dstAccessMask)
#define CHECK_BARRIER2(T) CHECK_BARRIER(T); CHECK_MEMBER(T, srcStageMask); CHECK_MEMBER(T, dstStageMask)
#define CHECK_BUFFER(T) CHECK_MEMBER(T, srcQueueFamilyIndex); CHECK_MEMBER(T, dstQueueFamilyIndex); \
  CHECK_MEMBER(T, buffer); CHECK_MEMBER(T, offset); CHECK_MEMBER(T, size)
#define CHECK_IMAGE(T) CHECK_MEMBER(T, oldLayout); CHECK_MEMBER(T, newLayout); \
  CHECK_MEMBER(T, srcQueueFamilyIndex); CHECK_MEMBER(T, dstQueueFamilyIndex); \
  CHECK_MEMBER(T, image); CHECK_MEMBER(T, subresourceRange)
CHECK_BARRIER(VkMemoryBarrier); CHECK_BARRIER(VkBufferMemoryBarrier); CHECK_BARRIER(VkImageMemoryBarrier);
CHECK_BARRIER2(VkMemoryBarrier2); CHECK_BARRIER2(VkBufferMemoryBarrier2); CHECK_BARRIER2(VkImageMemoryBarrier2);
CHECK_BUFFER(VkBufferMemoryBarrier); CHECK_BUFFER(VkBufferMemoryBarrier2);
CHECK_IMAGE(VkImageMemoryBarrier); CHECK_IMAGE(VkImageMemoryBarrier2);
CHECK_LAYOUT(VkDependencyInfo); CHECK_MEMBER(VkDependencyInfo, dependencyFlags);
CHECK_MEMBER(VkDependencyInfo, memoryBarrierCount); CHECK_MEMBER(VkDependencyInfo, pMemoryBarriers);
CHECK_MEMBER(VkDependencyInfo, bufferMemoryBarrierCount); CHECK_MEMBER(VkDependencyInfo, pBufferMemoryBarriers);
CHECK_MEMBER(VkDependencyInfo, imageMemoryBarrierCount); CHECK_MEMBER(VkDependencyInfo, pImageMemoryBarriers);
CHECK_LAYOUT(VkWriteDescriptorSet); CHECK_LAYOUT(VkCopyDescriptorSet);
CHECK_LAYOUT(VkDescriptorImageInfo); CHECK_LAYOUT(VkDescriptorBufferInfo);
CHECK_MEMBER(VkWriteDescriptorSet, dstSet); CHECK_MEMBER(VkWriteDescriptorSet, dstBinding);
CHECK_MEMBER(VkWriteDescriptorSet, dstArrayElement); CHECK_MEMBER(VkWriteDescriptorSet, descriptorType);
CHECK_MEMBER(VkWriteDescriptorSet, descriptorCount); CHECK_MEMBER(VkWriteDescriptorSet, pImageInfo);
CHECK_MEMBER(VkWriteDescriptorSet, pBufferInfo); CHECK_MEMBER(VkWriteDescriptorSet, pTexelBufferView);
CHECK_MEMBER(VkCopyDescriptorSet, srcSet); CHECK_MEMBER(VkCopyDescriptorSet, srcBinding);
CHECK_MEMBER(VkCopyDescriptorSet, srcArrayElement); CHECK_MEMBER(VkCopyDescriptorSet, dstSet);
CHECK_MEMBER(VkCopyDescriptorSet, dstBinding); CHECK_MEMBER(VkCopyDescriptorSet, dstArrayElement);
CHECK_MEMBER(VkCopyDescriptorSet, descriptorCount);
// The two non-extensible payload structs use the generic GuestType<T>,
// whose private value_ stores the entire compatible host struct. The public
// layout oracle is therefore the underlying T plus wrapper size/alignment,
// not nonexistent members on GuestType<T>.
#define CHECK_COMPAT_MEMBER(T, f) \
  static_assert(std::is_same_v<typename GuestType<T>::Type, T>); \
  static_assert(offsetof(::T, f) == offsetof(T, f))
CHECK_COMPAT_MEMBER(VkDescriptorImageInfo, sampler); CHECK_COMPAT_MEMBER(VkDescriptorImageInfo, imageView);
CHECK_COMPAT_MEMBER(VkDescriptorImageInfo, imageLayout);
CHECK_COMPAT_MEMBER(VkDescriptorBufferInfo, buffer); CHECK_COMPAT_MEMBER(VkDescriptorBufferInfo, offset);
CHECK_COMPAT_MEMBER(VkDescriptorBufferInfo, range);
#undef CHECK_COMPAT_MEMBER
#undef CHECK_IMAGE
#undef CHECK_BUFFER
#undef CHECK_BARRIER2
#undef CHECK_BARRIER
#undef CHECK_MEMBER
#undef CHECK_LAYOUT

struct OrdinaryVkInputs {
  std::array<::VkFence, kArrayMax> fences{};
  std::array<::VkDescriptorSet, kArrayMax> sets{};
  std::array<uint32_t, kArrayMax> offsets{};
  std::array<::VkSemaphore, kArrayMax> wait{}, signal{};
  std::array<::VkPipelineStageFlags, kArrayMax> stages{};
  std::array<::VkCommandBuffer, kArrayMax> commands{};
  std::array<::VkSubmitInfo, kArrayMax> submits{};
  std::array<::VkSemaphoreSubmitInfo, kArrayMax> waits2{}, signals2{};
  std::array<::VkCommandBufferSubmitInfo, kArrayMax> commands2{};
  std::array<::VkSubmitInfo2, kArrayMax> submits2{};
  std::array<::VkMemoryBarrier, kArrayMax> memory{};
  std::array<::VkBufferMemoryBarrier, kArrayMax> buffers{};
  std::array<::VkImageMemoryBarrier, kArrayMax> images{};
  std::array<::VkMemoryBarrier2, kArrayMax> memory2{};
  std::array<::VkBufferMemoryBarrier2, kArrayMax> buffers2{};
  std::array<::VkImageMemoryBarrier2, kArrayMax> images2{};
  ::VkDependencyInfo dependency{};
  std::array<::VkDescriptorImageInfo, kArrayMax> desc_images{};
  std::array<::VkDescriptorBufferInfo, kArrayMax> desc_buffers{};
  std::array<::VkBufferView, kArrayMax> desc_views{};
  std::array<::VkWriteDescriptorSet, kArrayMax> writes{};
  std::array<::VkCopyDescriptorSet, kArrayMax> copies{};

  OrdinaryVkInputs(uint32_t count, int v) {
    for (uint32_t j = 0; j < count; ++j) {
      size_t n = j + (v ? 16 : 0);
      fences[j] = LocalHandle<::VkFence>(n);
      sets[j] = LocalHandle<::VkDescriptorSet>(32 + n);
      offsets[j] = 256 * (j + 1);
      wait[j] = LocalHandle<::VkSemaphore>(n);
      signal[j] = LocalHandle<::VkSemaphore>(32 + n);
      stages[j] = VK_PIPELINE_STAGE_TRANSFER_BIT;
      commands[j] = LocalHandle<::VkCommandBuffer>(64 + n);
      submits[j] = {VK_STRUCTURE_TYPE_SUBMIT_INFO, nullptr, 1, &wait[j], &stages[j],
                    1, &commands[j], 1, &signal[j]};
      // The large, converted vector uses distinct legal values for a local
      // four-device group, so dropping flags or device fields is detectable.
      waits2[j] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, wait[j], 40 + n,
                   VK_PIPELINE_STAGE_2_TRANSFER_BIT, v ? 2u : 0u};
      signals2[j] = {VK_STRUCTURE_TYPE_SEMAPHORE_SUBMIT_INFO, nullptr, signal[j], 100 + n,
                     VK_PIPELINE_STAGE_2_TRANSFER_BIT, v ? 3u : 0u};
      commands2[j] = {VK_STRUCTURE_TYPE_COMMAND_BUFFER_SUBMIT_INFO, nullptr, commands[j], v ? 0xcu : 1u};
      submits2[j] = {VK_STRUCTURE_TYPE_SUBMIT_INFO_2, nullptr,
                     v ? static_cast<::VkSubmitFlags>(VK_SUBMIT_PROTECTED_BIT) : 0u,
                     1, &waits2[j], 1, &commands2[j], 1, &signals2[j]};

      constexpr uint32_t family = VK_QUEUE_FAMILY_IGNORED;
      constexpr ::VkAccessFlags src_access = VK_ACCESS_TRANSFER_WRITE_BIT;
      constexpr ::VkAccessFlags dst_access = VK_ACCESS_SHADER_READ_BIT;
      auto buffer = LocalHandle<::VkBuffer>(32 + n);
      auto image = LocalHandle<::VkImage>(64 + n);
      ::VkImageSubresourceRange range{VK_IMAGE_ASPECT_COLOR_BIT, j, 1, 0, 1};
      memory[j] = {VK_STRUCTURE_TYPE_MEMORY_BARRIER, nullptr, src_access, dst_access};
      buffers[j] = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER, nullptr, src_access, dst_access,
                    family, family, buffer, 256ULL * j, 256};
      images[j] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER, nullptr, src_access, dst_access,
                    VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL, VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL,
                    family, family, image, range};

      constexpr ::VkPipelineStageFlags2 transfer = VK_PIPELINE_STAGE_2_TRANSFER_BIT;
      constexpr ::VkPipelineStageFlags2 shader = VK_PIPELINE_STAGE_2_FRAGMENT_SHADER_BIT;
      memory2[j] = {VK_STRUCTURE_TYPE_MEMORY_BARRIER_2, nullptr, transfer, src_access,
                    shader, dst_access};
      buffers2[j] = {VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER_2, nullptr, transfer, src_access,
                     shader, dst_access, family, family, buffer, 512ULL * j, 512};
      images2[j] = {VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER_2, nullptr, transfer, src_access,
                     shader, dst_access, VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL,
                     VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL, family, family, image, range};

      desc_images[j] = {LocalHandle<::VkSampler>(n), LocalHandle<::VkImageView>(64 + n),
                        VK_IMAGE_LAYOUT_SHADER_READ_ONLY_OPTIMAL};
      desc_buffers[j] = {buffer, 256ULL * j, 256};
      desc_views[j] = LocalHandle<::VkBufferView>(64 + n);
      auto& w = writes[j];
      w.sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;
      w.dstSet = sets[j];
      w.dstBinding = v ? 16 + j : j;
      w.dstArrayElement = v ? 24 + j : 0;
      w.descriptorCount = 1;
      switch (j % 3) {
        case 0:
          w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
          w.pImageInfo = &desc_images[j];
          break;
        case 1:
          w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
          w.pBufferInfo = &desc_buffers[j];
          break;
        case 2:
          w.descriptorType = VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;
          w.pTexelBufferView = &desc_views[j];
          break;
      }
      copies[j] = {VK_STRUCTURE_TYPE_COPY_DESCRIPTOR_SET, nullptr, sets[j],
                   v ? 32 + j : 0, v ? 40 + j : 0,
                   LocalHandle<::VkDescriptorSet>(96 + j),
                   v ? 48 + j : 1, v ? 56 + j : 0, 1};
    }
    dependency = {VK_STRUCTURE_TYPE_DEPENDENCY_INFO, nullptr,
                  v ? static_cast<::VkDependencyFlags>(VK_DEPENDENCY_DEVICE_GROUP_BIT) : 0u,
                  count, memory2.data(), count, buffers2.data(), count, images2.data()};
  }
};

enum class DynamicVk { OuterDevice, OuterInstance, Idle, Version, Draw, Wait, Reset, Bind,
                       Submit, Submit2, Submit2Khr, Barrier, Barrier2, Barrier2Khr, Descriptor };
void RunVk(const char* key, DynamicVk selected) {
  InitBerberis();
  for (int v = 0; v < 2; ++v) {
    ResetDynamic(v);
    dynamic_input = {};
    dynamic_nested_input = {};
    dynamic_version = 0;
    const auto kind = selected == DynamicVk::OuterDevice ? DynamicVk::Idle
                     : selected == DynamicVk::OuterInstance ? DynamicVk::Version : selected;
    const uint32_t count = v ? 5 : kind == DynamicVk::Descriptor ? 3 : 2;
    OrdinaryVkInputs in(count, v);
    const uint64_t device = DynamicWord(LocalHandle<::VkDevice>(100));
    const uint64_t queue = DynamicWord(LocalHandle<::VkQueue>(101));
    const uint64_t cmd = DynamicWord(LocalHandle<::VkCommandBuffer>(102));
    const uint64_t fence = DynamicWord(LocalHandle<::VkFence>(103));
    const uint64_t layout = DynamicWord(LocalHandle<::VkPipelineLayout>(104));
    const bool instance = kind == DynamicVk::Version;
    const uint64_t lookup_handle = instance ? 0 : device;
    const uint64_t borrowed = v == 0;
    bool result32 = false;
    uint64_t result = 0;
    uint64_t output = 0;
    const char* name = nullptr;
    PFN_vkVoidFunction fn = nullptr;
    DynamicWords args, values;
#define PICK(symbol, target) name = #symbol; fn = reinterpret_cast<PFN_vkVoidFunction>(&target)
    switch (kind) {
      case DynamicVk::Idle:
        PICK(vkDeviceWaitIdle, FakeDeviceIdle);
        result32 = true;
        args = {device};
        values = args;
        break;
      case DynamicVk::Version:
        PICK(vkEnumerateInstanceVersion, FakeEnumerateVersion);
        result32 = true;
        output = v ? VK_MAKE_API_VERSION(0, 1, 3, 7) : VK_MAKE_API_VERSION(0, 1, 1, 2);
        args = {DynamicWord(&dynamic_version)};
        values = args;
        break;
      case DynamicVk::Draw:
        PICK(vkCmdDraw, FakeDraw);
        args = {cmd, v ? 21ULL : 9ULL, v ? 2ULL : 1ULL, 4, 3};
        values = args;
        break;
      case DynamicVk::Wait:
        PICK(vkWaitForFences, FakeWaitFences);
        result32 = true;
        result = v ? 2 : 0;
        args = {device, count, DynamicWord(in.fences.data()), 1, v ? 500000ULL : 100000ULL};
        values = {device, args[3], args[4], args[2]};
        DynamicArray(values, count, in.fences.data());
        break;
      case DynamicVk::Reset:
        PICK(vkResetFences, FakeResetFences);
        result32 = true;
        args = {device, count, DynamicWord(in.fences.data())};
        values = {device, args[2]};
        DynamicArray(values, count, in.fences.data());
        break;
      case DynamicVk::Bind:
        PICK(vkCmdBindDescriptorSets, FakeBindSets);
        args = {cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout, 1, count, DynamicWord(in.sets.data()),
                count, DynamicWord(in.offsets.data())};
        values = {cmd, args[1], layout, args[3], args[5], args[7]};
        DynamicArray(values, count, in.sets.data());
        DynamicArray(values, count, in.offsets.data());
        break;
      case DynamicVk::Submit:
        PICK(vkQueueSubmit, FakeQueueSubmit);
        result32 = true;
        dynamic_input[0] = DynamicWord(in.submits.data());
        args = {queue, count, dynamic_input[0], fence};
        values = {queue, count, fence, borrowed};
        for (uint32_t j = 0; j < count; ++j) RecordSubmit(values, in.submits[j]);
        break;
      case DynamicVk::Submit2:
      case DynamicVk::Submit2Khr:
        name = kind == DynamicVk::Submit2 ? "vkQueueSubmit2" : "vkQueueSubmit2KHR";
        fn = reinterpret_cast<PFN_vkVoidFunction>(&FakeQueueSubmit2);
        result32 = true;
        dynamic_input[0] = DynamicWord(in.submits2.data());
        args = {queue, count, dynamic_input[0], fence};
        values = {queue, count, fence, borrowed};
        for (uint32_t j = 0; j < count; ++j) {
          const auto& s = in.submits2[j];
          dynamic_nested_input[j] = {DynamicWord(s.pWaitSemaphoreInfos),
                                     DynamicWord(s.pCommandBufferInfos),
                                     DynamicWord(s.pSignalSemaphoreInfos)};
          // The small plain outer array borrows all three nested arrays.
          // The large outer array takes the generated holder path: its
          // extensible nested structs also have independent host holders.
          values.insert(values.end(), {borrowed, borrowed, borrowed});
          RecordSubmit2(values, s);
        }
        break;
      case DynamicVk::Barrier:
        PICK(vkCmdPipelineBarrier, FakePipelineBarrier);
        dynamic_input = {DynamicWord(in.memory.data()), DynamicWord(in.buffers.data()),
                         DynamicWord(in.images.data())};
        args = {cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                v ? static_cast<uint64_t>(VK_DEPENDENCY_BY_REGION_BIT) : 0ULL,
                count, dynamic_input[0], count, dynamic_input[1], count, dynamic_input[2]};
        values = {cmd, args[1], args[2], args[3], borrowed, borrowed, borrowed};
        RecordBarriers(values, count, in.memory.data(), count, in.buffers.data(), count, in.images.data());
        break;
      case DynamicVk::Barrier2:
      case DynamicVk::Barrier2Khr:
        name = kind == DynamicVk::Barrier2 ? "vkCmdPipelineBarrier2" : "vkCmdPipelineBarrier2KHR";
        fn = reinterpret_cast<PFN_vkVoidFunction>(&FakePipelineBarrier2);
        dynamic_input = {DynamicWord(in.memory2.data()), DynamicWord(in.buffers2.data()),
                         DynamicWord(in.images2.data()), DynamicWord(&in.dependency)};
        args = {cmd, dynamic_input[3]};
        // DependencyInfo itself always has a single-structure HostHolder;
        // the three nested barrier arrays borrow only in the small vector.
        values = {cmd, 0, borrowed, borrowed, borrowed};
        RecordDependency(values, in.dependency);
        break;
      case DynamicVk::Descriptor:
        PICK(vkUpdateDescriptorSets, FakeUpdateDescriptors);
        dynamic_input = {DynamicWord(in.writes.data()), DynamicWord(in.copies.data()), 0};
        args = {device, count, dynamic_input[0], count, dynamic_input[1]};
        values = {device, count, count, borrowed, borrowed};
        for (uint32_t j = 0; j < count; ++j) RecordWrite(values, in.writes[j]);
        for (uint32_t j = 0; j < count; ++j) RecordCopy(values, in.copies[j]);
        break;
      default:
        FAIL() << "Unresolved ordinary Vulkan scenario";
    }
#undef PICK
    // Original generated table and original custom proc-address wrapper,
    // called with a valid local fake host lookup, never a real Vulkan driver.
    DynamicFrame lookup({lookup_handle, DynamicWord(name)});
    if (instance) DoCustomTrampolineWithThunk_vkGetInstanceProcAddr(AsHostCode(FakeInstanceProc), &lookup.state);
    else DoCustomTrampolineWithThunk_vkGetDeviceProcAddr(AsHostCode(FakeDeviceProc), &lookup.state);
    const GuestAddr returned = lookup.state.cpu.x[0];
    const uint64_t expected_addr = DynamicWord(fn);
    DynamicFrame invoke(args);
    const bool invoked = returned == expected_addr && invoke.Invoke(returned);
    DynamicWords expected{1, 1, lookup_handle, expected_addr, 1, 1, result, output};
    expected.insert(expected.end(), values.begin(), values.end());
    DynamicWords actual{dynamic_lookup_count, dynamic_lookup_name == name, dynamic_lookup_handle,
                        returned, dynamic_target_count, invoked,
                        result32 ? invoke.state.cpu.x[0] : 0, dynamic_version};
    actual.insert(actual.end(), dynamic_observed.begin(), dynamic_observed.end());
    invoke.AddInvokeEvidence(key, v, expected, actual);
    DynamicReceipt(key, v, expected, actual);
  }
}
#define VK_CASE(name, key, scenario) \
  TEST(DISABLED_DigitalisDynamicVk, name) { RunVk(key, DynamicVk::scenario); }
VK_CASE(outer_device, "forward:libvulkan:vkGetDeviceProcAddr", OuterDevice)
VK_CASE(outer_instance, "forward:libvulkan:vkGetInstanceProcAddr", OuterInstance)
VK_CASE(vkDeviceWaitIdle, "proc:vulkan:vkDeviceWaitIdle", Idle)
VK_CASE(vkEnumerateInstanceVersion, "proc:vulkan:vkEnumerateInstanceVersion", Version)
VK_CASE(vkCmdDraw, "proc:vulkan:vkCmdDraw", Draw)
VK_CASE(vkWaitForFences, "proc:vulkan:vkWaitForFences", Wait)
VK_CASE(vkResetFences, "proc:vulkan:vkResetFences", Reset)
VK_CASE(vkCmdBindDescriptorSets, "proc:vulkan:vkCmdBindDescriptorSets", Bind)
VK_CASE(vkQueueSubmit, "proc:vulkan:vkQueueSubmit", Submit)
VK_CASE(vkQueueSubmit2, "proc:vulkan:vkQueueSubmit2", Submit2)
VK_CASE(vkQueueSubmit2KHR, "proc:vulkan:vkQueueSubmit2KHR", Submit2Khr)
VK_CASE(vkCmdPipelineBarrier, "proc:vulkan:vkCmdPipelineBarrier", Barrier)
VK_CASE(vkCmdPipelineBarrier2, "proc:vulkan:vkCmdPipelineBarrier2", Barrier2)
VK_CASE(vkCmdPipelineBarrier2KHR, "proc:vulkan:vkCmdPipelineBarrier2KHR", Barrier2Khr)
VK_CASE(vkUpdateDescriptorSets, "proc:vulkan:vkUpdateDescriptorSets", Descriptor)
#undef VK_CASE
}  // namespace
}  // namespace berberis
