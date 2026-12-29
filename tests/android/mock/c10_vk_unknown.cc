// SPDX-License-Identifier: Apache-2.0
// A pNext chain with a structure type the product has no declaration for,
// between two known ones. Vulkan lets an application add structures of newer
// extensions; a layer that does not know one must still pass it on.
// Every node is owned by the fixture and every handle is an opaque token.
#include "digitalis_ci_c10_common.h"
namespace berberis::c10 {
namespace {
unsigned seed=0,calls=0;
Words host;
alignas(64) std::array<std::array<unsigned char,128>,10> tokens{};
template<class H> H Token(unsigned i){return reinterpret_cast<H>(tokens.at(i).data());}
::VkDevice Device(){return Token<::VkDevice>(seed);}
::VkCommandBuffer Command(){return Token<::VkCommandBuffer>(2+seed);}
::VkResult Returned(){return seed?::VK_INCOMPLETE : ::VK_SUCCESS;}

// Extension numbers grow from 1 and this value belongs to number 1000, far
// above any registered one, so no public structure uses it.
constexpr auto kUnregistered=static_cast<::VkStructureType>(1000999999);
struct UnknownNode {
  ::VkStructureType sType;
  const void* pNext;
  uint64_t payload[2];
};
static_assert(offsetof(UnknownNode,sType)==offsetof(::VkBaseInStructure,sType));
static_assert(offsetof(UnknownNode,pNext)==offsetof(::VkBaseInStructure,pNext));
const UnknownNode* owned_unknown=nullptr;

// Records the nodes in the order the host sees them and ends with 0. A known
// node gives its type and field, the unknown one its type, its address and
// its successor.
void ReadChain(const void* next,Words& w) {
  for(unsigned n=0;n<4&&next;++n) {
    const auto type=static_cast<const ::VkBaseInStructure*>(next)->sType;
    w.push_back(Bits(type));
    if(type==kUnregistered) {
      w.push_back(Bits(next));
      if(next!=owned_unknown)return;
      w.push_back(Bits(owned_unknown->pNext));
      next=owned_unknown->pNext;
      continue;
    }
    switch(type) {
      case ::VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO:
        w.push_back(static_cast<const ::VkExternalMemoryBufferCreateInfo*>(next)->handleTypes);
        break;
      case ::VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO:
        w.push_back(static_cast<const ::VkBufferOpaqueCaptureAddressCreateInfo*>(next)->opaqueCaptureAddress);
        break;
      case ::VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO:
        w.push_back(static_cast<const ::VkBufferUsageFlags2CreateInfo*>(next)->usage);
        break;
      case ::VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_PUSH_DESCRIPTOR_BUFFER_HANDLE_EXT:
        w.push_back(Bits(static_cast<const ::VkDescriptorBufferBindingPushDescriptorBufferHandleEXT*>(next)->buffer));
        break;
      default:return;  // Not one of ours: its type is recorded, nothing else is read.
    }
    next=static_cast<const ::VkBaseInStructure*>(next)->pNext;
  }
  w.push_back(Bits(next));
}

struct UnknownChain {
  Block<::VkExternalMemoryBufferCreateInfo> memory{};
  Block<::VkBufferOpaqueCaptureAddressCreateInfo> capture{};
  Block<::VkBufferUsageFlags2CreateInfo> usage{};
  Block<::VkDescriptorBufferBindingPushDescriptorBufferHandleEXT> push{};
  Block<UnknownNode> unknown{};
  UnknownChain() {
    memory.data[0].sType=::VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_BUFFER_CREATE_INFO;
    memory.data[0].handleTypes=seed?::VK_EXTERNAL_MEMORY_HANDLE_TYPE_DMA_BUF_BIT_EXT : ::VK_EXTERNAL_MEMORY_HANDLE_TYPE_OPAQUE_FD_BIT;
    capture.data[0].sType=::VK_STRUCTURE_TYPE_BUFFER_OPAQUE_CAPTURE_ADDRESS_CREATE_INFO;
    capture.data[0].opaqueCaptureAddress=0x100000040ULL+seed*0x100;
    usage.data[0].sType=::VK_STRUCTURE_TYPE_BUFFER_USAGE_FLAGS_2_CREATE_INFO;
    usage.data[0].usage=seed?::VK_BUFFER_USAGE_2_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT : ::VK_BUFFER_USAGE_2_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT;
    push.data[0].sType=::VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_PUSH_DESCRIPTOR_BUFFER_HANDLE_EXT;
    push.data[0].buffer=Token<::VkBuffer>(6+seed);
    unknown.data[0]={kUnregistered,nullptr,{0x1122334455667788ULL+seed,0x99aabbccddeeff00ULL+seed}};
    owned_unknown=&unknown.data[0];
  }
  void Read(Words& w)const {
    w.insert(w.end(),{Bits(memory.data[0].pNext),memory.data[0].handleTypes,
                      Bits(capture.data[0].pNext),capture.data[0].opaqueCaptureAddress,
                      Bits(usage.data[0].pNext),usage.data[0].usage,
                      Bits(push.data[0].pNext),Bits(push.data[0].buffer),
                      Bits(unknown.data[0].sType),Bits(unknown.data[0].pNext),
                      unknown.data[0].payload[0],unknown.data[0].payload[1]});
    memory.Guard(w);capture.Guard(w);usage.Guard(w);push.Guard(w);unknown.Guard(w);
  }
};
::VkResult FakeCreateBuffer(::VkDevice device,const ::VkBufferCreateInfo* info,
                            const ::VkAllocationCallbacks* allocation,::VkBuffer* out) {
  ++calls;host={calls,Bits(device),info!=nullptr,allocation!=nullptr,out!=nullptr};
  if(info) {
    host.insert(host.end(),{Bits(info->sType),info->flags,info->size,info->usage,Bits(info->sharingMode)});
    ReadChain(info->pNext,host);
  }
  if(out)*out=Token<::VkBuffer>(4+seed);
  return Returned();
}
// The product rebuilds VkBufferCreateInfo for the host.
void CheckUnknownCreate(const char* key) {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    calls=0;host.clear();
    UnknownChain chain;
    chain.memory.data[0].pNext=&chain.unknown.data[0];
    chain.unknown.data[0].pNext=&chain.capture.data[0];
    Block<::VkBufferCreateInfo> info{};
    auto& in=info.data[0];
    in.sType=::VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO;in.pNext=&chain.memory.data[0];
    in.size=seed?8192:4096;in.usage=seed?::VK_BUFFER_USAGE_STORAGE_BUFFER_BIT : ::VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
    in.sharingMode=::VK_SHARING_MODE_EXCLUSIVE;
    Block<::VkBuffer> out{},guard{};
    const auto target=Bits(&FakeCreateBuffer),handle=Bits(Device());
    const auto lookup=Lookup("vkCreateBuffer",target,Route::Device,handle,false);
    Frame frame;frame.Put(Device());frame.Put(&in);
    frame.Put(static_cast<const ::VkAllocationCallbacks*>(nullptr));frame.Put(&out.data[0]);
    const Words want{1,handle,1,0,1,Bits(in.sType),0,in.size,in.usage,Bits(in.sharingMode),
                     Bits(chain.memory.data[0].sType),chain.memory.data[0].handleTypes,
                     Bits(kUnregistered),Bits(&chain.unknown.data[0]),Bits(&chain.capture.data[0]),
                     Bits(chain.capture.data[0].sType),chain.capture.data[0].opaqueCaptureAddress,0};
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(Bits(Returned()));
    e.push_back(want.size());Append(e,want);
    e.insert(e.end(),{Bits(Token<::VkBuffer>(4+seed)),Bits(in.pNext)});chain.Read(e);info.Guard(e);guard.Guard(e);
    const bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);
    a.push_back(frame.Result<::VkResult>());a.push_back(host.size());Append(a,host);
    a.insert(a.end(),{Bits(out.data[0]),Bits(in.pNext)});chain.Read(a);info.Guard(a);out.Guard(a);
    Receipt(key,seed,e,a);
  }
}
void FakeBindBuffers(::VkCommandBuffer command,uint32_t count,const ::VkDescriptorBufferBindingInfoEXT* infos) {
  ++calls;host={calls,Bits(command),count,infos!=nullptr};
  if(infos&&count==1) {
    host.insert(host.end(),{Bits(infos->sType),infos->address,infos->usage});
    ReadChain(infos->pNext,host);
  }
}
// The product forwards VkDescriptorBufferBindingInfoEXT without a conversion.
void CheckUnknownBind(const char* key,bool drop_node=false) {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    calls=0;host.clear();
    UnknownChain chain;
    chain.usage.data[0].pNext=&chain.unknown.data[0];
    chain.unknown.data[0].pNext=&chain.push.data[0];
    Block<::VkDescriptorBufferBindingInfoEXT> info{};
    auto& in=info.data[0];
    in.sType=::VK_STRUCTURE_TYPE_DESCRIPTOR_BUFFER_BINDING_INFO_EXT;in.pNext=&chain.usage.data[0];
    in.address=Bits(tokens[8+seed].data());
    in.usage=seed?::VK_BUFFER_USAGE_SAMPLER_DESCRIPTOR_BUFFER_BIT_EXT : ::VK_BUFFER_USAGE_RESOURCE_DESCRIPTOR_BUFFER_BIT_EXT;
    const auto target=Bits(&FakeBindBuffers),handle=Bits(Device());
    const auto lookup=Lookup("vkCmdBindDescriptorBuffersEXT",target,Route::Device,handle,false);
    Frame frame;frame.Put(Command());frame.Put(uint32_t{1});frame.Put(&in);
    const Words want{1,Bits(Command()),1,1,Bits(in.sType),in.address,in.usage,
                     Bits(chain.usage.data[0].sType),chain.usage.data[0].usage,
                     Bits(kUnregistered),Bits(&chain.unknown.data[0]),Bits(&chain.push.data[0]),
                     Bits(chain.push.data[0].sType),Bits(chain.push.data[0].buffer),0};
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    e.push_back(want.size());Append(e,want);e.push_back(Bits(in.pNext));chain.Read(e);info.Guard(e);
    // The control takes the unknown node out of the guest's own chain, as a
    // product that skips it would.
    if(drop_node)chain.usage.data[0].pNext=&chain.push.data[0];
    const bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(0);
    a.push_back(host.size());Append(a,host);a.push_back(Bits(in.pNext));chain.Read(a);info.Guard(a);
    Receipt(key,seed,e,a);
  }
}
}  // namespace
TEST(DISABLED_DigitalisC10vkunknown,create) {
  CheckUnknownCreate("proc:vulkan:vkCreateBuffer#unknown-node");
}
TEST(DISABLED_DigitalisC10vkunknown,bind) {
  CheckUnknownBind("proc:vulkan:vkCmdBindDescriptorBuffersEXT#unknown-node");
}
TEST(DISABLED_DigitalisC10vkunknown,negative_dropped) {
  CheckUnknownBind("negative:c10_unknown_dropped",true);
}
}  // namespace berberis::c10
