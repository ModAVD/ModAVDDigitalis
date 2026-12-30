// SPDX-License-Identifier: Apache-2.0
// Local conventional Vulkan allocator callbacks. No driver or GPU allocator.
#include "digitalis_ci_c10_common.h"
#include "digitalis_ci_remaining_callback_common.h"
namespace berberis::c10 {
namespace {
using AF=::PFN_vkAllocationFunction;
using RF=::PFN_vkReallocationFunction;
using FF=::PFN_vkFreeFunction;
using IF=::PFN_vkInternalAllocationNotification;
// The public internal-allocation and internal-free signatures agree.
static_assert(std::is_same_v<IF,::PFN_vkInternalFreeNotification>);
alignas(128) std::array<std::array<unsigned char,256>,12> storage{};
CallbackRecord* cookie;
Words host;
unsigned seed,iteration;
bool swap_allocator_args=false;
unsigned host_calls;
::VkAllocationCallbacks allocator;
void InitAllocator() {
  allocator={
    cookie,
    reinterpret_cast<AF>(MakeOrdinaryRecorder<0,void*,void*,size_t,size_t,::VkSystemAllocationScope>(0x301)),
    reinterpret_cast<RF>(MakeOrdinaryRecorder<0,void*,void*,void*,size_t,size_t,::VkSystemAllocationScope>(0x302)),
    reinterpret_cast<FF>(MakeOrdinaryRecorder<0,void,void*,void*>(0x303)),
    reinterpret_cast<IF>(MakeOrdinaryRecorder<0,void,void*,size_t,::VkInternalAllocationType,::VkSystemAllocationScope>(0x304)),
    reinterpret_cast<IF>(MakeOrdinaryRecorder<0,void,void*,size_t,::VkInternalAllocationType,::VkSystemAllocationScope>(0x305))};
}
size_t AllocSize(){return seed?128u:64u;}
size_t AllocAlign(){return seed?16u:8u;}
::VkSystemAllocationScope Scope(){return seed?::VK_SYSTEM_ALLOCATION_SCOPE_OBJECT : ::VK_SYSTEM_ALLOCATION_SCOPE_COMMAND;}
void FixRecord(uintptr_t result){*cookie={};cookie->result=result;}
void ActualRecord(Words& w,uintptr_t result) {
  w.insert(w.end(),std::begin(cookie->args),std::end(cookie->args));
  w.insert(w.end(),{cookie->calls,result,cookie->function_id});
}
void ExpectedRecord(Words& w,std::initializer_list<uint64_t> args,uintptr_t result,uint16_t id) {
  const size_t start=w.size();
  w.insert(w.end(),args);
  w.resize(start+8,0);
  w.insert(w.end(),{1,result,id});
}
void AppendExpectedAllocator(Words& w) {
  const uintptr_t p=Bits(cookie),ret0=Bits(storage[0].data()),ret1=Bits(storage[1].data());
  w.insert(w.end(),{1,p,1,1,1,1,1});
  ExpectedRecord(w,{p,AllocSize(),AllocAlign(),Bits(Scope())},ret0,0x301);
  ExpectedRecord(w,{p,Bits(storage[2].data()),AllocSize()+16,AllocAlign(),Bits(Scope())},ret1,0x302);
  ExpectedRecord(w,{p,Bits(storage[3].data())},0,0x303);
  ExpectedRecord(w,{p,AllocSize(),Bits(::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE),Bits(Scope())},0,0x304);
  ExpectedRecord(w,{p,AllocSize()+16,Bits(::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE),Bits(Scope())},0,0x305);
}
void FireAllocator(const ::VkAllocationCallbacks* cb) {
  host.push_back(cb!=nullptr);
  if(!cb)return;
  host.insert(host.end(),{Bits(cb->pUserData),cb->pfnAllocation!=nullptr,
    cb->pfnReallocation!=nullptr,cb->pfnFree!=nullptr,cb->pfnInternalAllocation!=nullptr,
    cb->pfnInternalFree!=nullptr});
  if(cb->pUserData!=cookie || !cb->pfnAllocation || !cb->pfnReallocation ||
     !cb->pfnFree || !cb->pfnInternalAllocation || !cb->pfnInternalFree)return;
  // Only owned small buffers/ordinary valid size and alignment values.
  // The actual negative exchanges these two valid arguments at invocation.
  FixRecord(Bits(storage[0].data()));
  auto r0=cb->pfnAllocation(cookie,swap_allocator_args?AllocAlign():AllocSize(),
                            swap_allocator_args?AllocSize():AllocAlign(),Scope());
  ActualRecord(host,Bits(r0));
  FixRecord(Bits(storage[1].data()));
  auto r1=cb->pfnReallocation(cookie,storage[2].data(),AllocSize()+16,AllocAlign(),Scope());
  ActualRecord(host,Bits(r1));
  FixRecord(0);cb->pfnFree(cookie,storage[3].data());ActualRecord(host,0);
  FixRecord(0);cb->pfnInternalAllocation(cookie,AllocSize(),::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE,Scope());
  ActualRecord(host,0);
  FixRecord(0);cb->pfnInternalFree(cookie,AllocSize()+16,::VK_INTERNAL_ALLOCATION_TYPE_EXECUTABLE,Scope());
  ActualRecord(host,0);
}
template<class Info> constexpr ::VkStructureType CreateType();
template<> constexpr ::VkStructureType CreateType<::VkFenceCreateInfo>() {return ::VK_STRUCTURE_TYPE_FENCE_CREATE_INFO;}
template<> constexpr ::VkStructureType CreateType<::VkEventCreateInfo>() {return ::VK_STRUCTURE_TYPE_EVENT_CREATE_INFO;}
template<> constexpr ::VkStructureType CreateType<::VkSemaphoreCreateInfo>() {return ::VK_STRUCTURE_TYPE_SEMAPHORE_CREATE_INFO;}
template<class Info> uint32_t Flags() {
  if constexpr(std::is_same_v<Info,::VkFenceCreateInfo>)return seed?::VK_FENCE_CREATE_SIGNALED_BIT:0;
  // These create flags are reserved in the core path.
  else return 0;
}
template<class H> H OutputHandle(){return reinterpret_cast<H>(storage[6+iteration].data());}
template<class I,class H> ::VkResult FakeCreate(::VkDevice device,const I* info,
    const ::VkAllocationCallbacks* cb,H* out) {
  ++host_calls;host={host_calls,Bits(device),info!=nullptr};
  if(info)host.insert(host.end(),{Bits(info->sType),info->pNext!=nullptr,Bits(info->flags)});
  FireAllocator(cb);
  host.push_back(out!=nullptr);
  if(out)*out=OutputHandle<H>();
  return ::VK_SUCCESS;
}
template<class H> void FakeDestroy(::VkDevice device,H handle,const ::VkAllocationCallbacks* cb) {
  ++host_calls;host={host_calls,Bits(device),Bits(handle)};
  FireAllocator(cb);
}
template<class I,class H,bool Create>
void Check(const char* key,const char* name,bool direct,bool bad=false) {
  InitBerberis();
  ResetOrdinaryCallbacks(0);
  cookie=NewCallbackRecord<void>(0);
  ASSERT_NE(cookie,nullptr);
  InitAllocator();
  swap_allocator_args=bad;
  // Two independent sets, each passing the same live owned callbacks twice
  // (not a stale function or a real allocation). No pointer outlives the test.
  const unsigned repetitions=bad?2:3;
  for(seed=0;seed<2;++seed)for(unsigned repeat=0;repeat<repetitions;++repeat) {
    const bool present=repeat<2;
    iteration=repetitions*seed+repeat;host.clear();host_calls=0;
    auto device=reinterpret_cast<::VkDevice>(storage[seed+4].data());
    Block<I> info{};
    info.data[0].sType=CreateType<I>();
    info.data[0].flags=Flags<I>();
    Block<H> out{};
    Frame frame;
    uintptr_t target;
    Words expected_host{1,Bits(device)};
    frame.Put(device);
    if constexpr(Create) {
      target=Bits(&FakeCreate<I,H>);
      frame.Put(&info.data[0]);frame.Put(present?&allocator:nullptr);frame.Put(&out.data[0]);
      expected_host.insert(expected_host.end(),{1,Bits(CreateType<I>()),0,Flags<I>()});
    } else {
      target=Bits(&FakeDestroy<H>);
      frame.Put(OutputHandle<H>());frame.Put(present?&allocator:nullptr);
      expected_host.push_back(Bits(OutputHandle<H>()));
    }
    if(present)AppendExpectedAllocator(expected_host);else expected_host.push_back(0);
    if constexpr(Create)expected_host.push_back(1);
    const uintptr_t handle=direct?0:Bits(device);
    auto lookup=Lookup(name,target,Route::Device,handle,direct);
    bool invoked=lookup.pc==target && frame.Invoke(lookup.pc);
    Words e{direct?0ULL:1ULL,1,handle,target,1};Append(e,Frame::ExpectedEntry());
    e.push_back(0);e.push_back(expected_host.size());Append(e,expected_host);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked};
    Append(a,frame.entry);a.push_back(Create?frame.Result<::VkResult>():0);
    a.push_back(host.size());Append(a,host);
    if constexpr(Create) {
      e.push_back(Bits(OutputHandle<H>()));a.push_back(Bits(out.data[0]));
      Block<I> expected_info{};Block<H> expected_out{};
      expected_info.Guard(e);expected_out.Guard(e);info.Guard(a);out.Guard(a);
      e.insert(e.end(),{Bits(CreateType<I>()),0,Flags<I>(),0,0});
      a.insert(a.end(),{Bits(info.data[0].sType),info.data[0].pNext!=nullptr,
                        Bits(info.data[0].flags),Bits(out.data[1]),Bits(out.data[2])});
    }
    Receipt(key,repetitions*seed+repeat,e,a);
  }
  swap_allocator_args=false;
}
}
class DISABLED_DigitalisC10vkcb:public TranslationTest {};
#define C10_ALLOC_CASE(SUFFIX, INFO, HANDLE, OP, CREATE, DIRECT, KEY) \
 TEST_F(DISABLED_DigitalisC10vkcb,SUFFIX) { Check<::INFO,::HANDLE,CREATE>(KEY,#OP,DIRECT); }
C10_ALLOC_CASE(fwd_create_fence,VkFenceCreateInfo,VkFence,vkCreateFence,true,true,"forward:libvulkan:vkCreateFence")
C10_ALLOC_CASE(proc_create_fence,VkFenceCreateInfo,VkFence,vkCreateFence,true,false,"proc:vulkan:vkCreateFence")
C10_ALLOC_CASE(fwd_destroy_fence,VkFenceCreateInfo,VkFence,vkDestroyFence,false,true,"forward:libvulkan:vkDestroyFence")
C10_ALLOC_CASE(proc_destroy_fence,VkFenceCreateInfo,VkFence,vkDestroyFence,false,false,"proc:vulkan:vkDestroyFence")
C10_ALLOC_CASE(fwd_create_event,VkEventCreateInfo,VkEvent,vkCreateEvent,true,true,"forward:libvulkan:vkCreateEvent")
C10_ALLOC_CASE(proc_create_event,VkEventCreateInfo,VkEvent,vkCreateEvent,true,false,"proc:vulkan:vkCreateEvent")
C10_ALLOC_CASE(fwd_destroy_event,VkEventCreateInfo,VkEvent,vkDestroyEvent,false,true,"forward:libvulkan:vkDestroyEvent")
C10_ALLOC_CASE(proc_destroy_event,VkEventCreateInfo,VkEvent,vkDestroyEvent,false,false,"proc:vulkan:vkDestroyEvent")
C10_ALLOC_CASE(fwd_create_semaphore,VkSemaphoreCreateInfo,VkSemaphore,vkCreateSemaphore,true,true,"forward:libvulkan:vkCreateSemaphore")
C10_ALLOC_CASE(proc_create_semaphore,VkSemaphoreCreateInfo,VkSemaphore,vkCreateSemaphore,true,false,"proc:vulkan:vkCreateSemaphore")
C10_ALLOC_CASE(fwd_destroy_semaphore,VkSemaphoreCreateInfo,VkSemaphore,vkDestroySemaphore,false,true,"forward:libvulkan:vkDestroySemaphore")
C10_ALLOC_CASE(proc_destroy_semaphore,VkSemaphoreCreateInfo,VkSemaphore,vkDestroySemaphore,false,false,"proc:vulkan:vkDestroySemaphore")
#undef C10_ALLOC_CASE
TEST_F(DISABLED_DigitalisC10vkcb,negative_allocator_swap) {
  Check<::VkFenceCreateInfo,::VkFence,true>("negative:c10_allocator_swap","vkCreateFence",true,true);
}
} // namespace berberis::c10
