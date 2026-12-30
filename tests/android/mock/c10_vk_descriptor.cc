// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_c10_complex_common.h"
namespace berberis::c10 {
namespace {
using complex::Storage;
unsigned seed=0,variant=0,calls=0;
Words host,created,removed;
alignas(64) std::array<std::array<unsigned char,128>,16> tokens{};
template<class H> H Token(unsigned i){return reinterpret_cast<H>(tokens.at(i).data());}
::VkDevice Device(){return Token<::VkDevice>(seed);}
::VkCommandBuffer Command(){return Token<::VkCommandBuffer>(2+seed);}
::VkPipelineLayout Layout(){return Token<::VkPipelineLayout>(4+seed);}
::VkDescriptorUpdateTemplate Template(){return Token<::VkDescriptorUpdateTemplate>(6+seed);}
::VkDescriptorBufferInfo BufferInfo(){return {Token<::VkBuffer>(8+seed),seed?64u:32u,seed?128u:96u};}
bool template_live=false;
void ReadEntry(const ::VkDescriptorUpdateTemplateEntry& x,Words& w) {
  w.insert(w.end(),{x.dstBinding,x.dstArrayElement,x.descriptorCount,Bits(x.descriptorType),
                   x.offset,x.stride});
}
void ReadTemplateCreate(const ::VkDescriptorUpdateTemplateCreateInfo& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.flags),x.descriptorUpdateEntryCount,
    x.pDescriptorUpdateEntries!=nullptr,Bits(x.templateType),Bits(x.descriptorSetLayout),
    Bits(x.pipelineBindPoint),Bits(x.pipelineLayout),x.set});
  if(x.pDescriptorUpdateEntries&&x.descriptorUpdateEntryCount==1)ReadEntry(x.pDescriptorUpdateEntries[0],w);
}
::VkResult FakeCreateTemplate(::VkDevice device,const ::VkDescriptorUpdateTemplateCreateInfo* info,
    const ::VkAllocationCallbacks* allocator,::VkDescriptorUpdateTemplate* out) {
  created={1,Bits(device),info!=nullptr,allocator!=nullptr,out!=nullptr};
  if(info)ReadTemplateCreate(*info,created);
  template_live=info&&out&&info->descriptorUpdateEntryCount==1;
  if(template_live)*out=Template();
  return ::VK_SUCCESS;
}
void ReadPush(const ::VkPushDescriptorSetWithTemplateInfo& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.descriptorUpdateTemplate),
                    Bits(x.layout),x.set,x.pData!=nullptr});
  // The actual ordinary template has one uniform-buffer descriptor at
  // offset zero with this public typed payload. Never infer an opaque size
  // from an arbitrary template or follow an unknown object.
  if(template_live&&x.descriptorUpdateTemplate==Template()&&x.pData) {
    const auto& d=*static_cast<const ::VkDescriptorBufferInfo*>(x.pData);
    w.insert(w.end(),{Bits(d.buffer),d.offset,d.range});
  }
}
void FakePush(::VkCommandBuffer cmd,const ::VkPushDescriptorSetWithTemplateInfo* info) {
  ++calls;host={calls,Bits(cmd),info!=nullptr};
  if(info)ReadPush(*info,host);
}
void FakeDestroyTemplate(::VkDevice d,::VkDescriptorUpdateTemplate t,const ::VkAllocationCallbacks* a) {
  removed={1,Bits(d),Bits(t),a!=nullptr,template_live};
  if(t==Template())template_live=false;
}
void CheckPush(bool direct,const char* name,const char* key) {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    host.clear();created.clear();removed.clear();calls=0;template_live=false;
    ::VkDescriptorUpdateTemplateEntry entry{};
    entry.dstBinding=seed?2:1;entry.descriptorCount=1;entry.descriptorType=::VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;
    entry.offset=0;entry.stride=sizeof(::VkDescriptorBufferInfo);
    ::VkDescriptorUpdateTemplateCreateInfo ci{};ci.sType=::VK_STRUCTURE_TYPE_DESCRIPTOR_UPDATE_TEMPLATE_CREATE_INFO;
    ci.descriptorUpdateEntryCount=1;ci.pDescriptorUpdateEntries=&entry;
    ci.templateType=::VK_DESCRIPTOR_UPDATE_TEMPLATE_TYPE_PUSH_DESCRIPTORS_KHR;
    ci.pipelineBindPoint=seed?::VK_PIPELINE_BIND_POINT_COMPUTE : ::VK_PIPELINE_BIND_POINT_GRAPHICS;
    ci.pipelineLayout=Layout();ci.set=seed;
    Block<::VkDescriptorUpdateTemplate> t{};
    auto create=Lookup("vkCreateDescriptorUpdateTemplate",Bits(&FakeCreateTemplate),Route::Device,Bits(Device()),false);
    Frame cf;cf.Put(Device());cf.Put(&ci);cf.Put(static_cast<const ::VkAllocationCallbacks*>(nullptr));cf.Put(&t.data[0]);
    bool ready=create.pc==Bits(&FakeCreateTemplate)&&cf.Invoke(create.pc)&&t.data[0]==Template();
    Block<::VkDescriptorBufferInfo> payload{};payload.data[0]=BufferInfo();
    ::VkPushDescriptorSetWithTemplateInfo pi{};
    pi.sType=::VK_STRUCTURE_TYPE_PUSH_DESCRIPTOR_SET_WITH_TEMPLATE_INFO;pi.descriptorUpdateTemplate=t.data[0];
    pi.layout=Layout();pi.set=seed;pi.pData=&payload.data[0];
    auto lookup=Lookup(name,Bits(&FakePush),Route::Device,direct?0:Bits(Device()),direct);
    Frame frame;frame.Put(Command());frame.Put(&pi);
    Words want{1,Bits(Command()),1};
    // Expected is the independently described normal template payload.
    want.insert(want.end(),{Bits(pi.sType),0,Bits(Template()),Bits(Layout()),seed,1,
                           Bits(BufferInfo().buffer),BufferInfo().offset,BufferInfo().range});
    bool entered=ready&&lookup.pc==Bits(&FakePush)&&frame.Invoke(lookup.pc);
    auto destroy=Lookup("vkDestroyDescriptorUpdateTemplate",Bits(&FakeDestroyTemplate),Route::Device,Bits(Device()),false);
    Frame df;df.Put(Device());df.Put(t.data[0]);df.Put(static_cast<const ::VkAllocationCallbacks*>(nullptr));
    bool cleaned=ready&&destroy.pc==Bits(&FakeDestroyTemplate)&&df.Invoke(destroy.pc)&&!template_live;
    const auto handle=direct?0:Bits(Device()),target=Bits(&FakePush);
    Words e{direct?0ULL:1ULL,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(0);
    a.push_back(host.size());Append(a,host);
    e.insert(e.end(),{1,Bits(Device()),1,0,1});ReadTemplateCreate(ci,e);Append(a,created);
    Append(e,Frame::ExpectedEntry());Append(a,cf.entry);
    e.insert(e.end(),{1,0,Bits(Template())});a.insert(a.end(),{ready,cf.Result<::VkResult>(),Bits(t.data[0])});
    e.insert(e.end(),{Bits(BufferInfo().buffer),BufferInfo().offset,BufferInfo().range});a.insert(a.end(),{Bits(payload.data[0].buffer),payload.data[0].offset,payload.data[0].range});
    Block<::VkDescriptorBufferInfo> pg{};Block<::VkDescriptorUpdateTemplate> tg{};
    pg.Guard(e);tg.Guard(e);payload.Guard(a);t.Guard(a);
    e.insert(e.end(),{1,Bits(Device()),Bits(Template()),0,1});Append(a,removed);
    Append(e,Frame::ExpectedEntry());Append(a,df.entry);e.push_back(1);a.push_back(cleaned);
    Receipt(key,seed,e,a);
  }
}
struct DescriptorInput {
  ::VkDescriptorGetInfoEXT info{};
  ::VkSampler sampler{};
  ::VkDescriptorImageInfo image{};
  ::VkDescriptorAddressInfoEXT address{};
  void Init() {
    info.sType=::VK_STRUCTURE_TYPE_DESCRIPTOR_GET_INFO_EXT;
    sampler=Token<::VkSampler>(4+seed);
    image={sampler,Token<::VkImageView>(6+seed),::VK_IMAGE_LAYOUT_GENERAL};
    address.sType=::VK_STRUCTURE_TYPE_DESCRIPTOR_ADDRESS_INFO_EXT;
    address.address=Bits(tokens[8+seed].data());address.range=seed?128:64;
    address.format=::VK_FORMAT_R32_SFLOAT;
    switch(variant) {
      case 0:info.type=::VK_DESCRIPTOR_TYPE_SAMPLER;info.data.pSampler=&sampler;break;
      case 1:info.type=::VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;info.data.pCombinedImageSampler=&image;break;
      case 2:info.type=::VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT;info.data.pInputAttachmentImage=&image;break;
      case 3:info.type=::VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE;info.data.pSampledImage=&image;break;
      case 4:info.type=::VK_DESCRIPTOR_TYPE_STORAGE_IMAGE;info.data.pStorageImage=&image;break;
      case 5:info.type=::VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER;info.data.pUniformTexelBuffer=&address;break;
      case 6:info.type=::VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER;info.data.pStorageTexelBuffer=&address;break;
      case 7:info.type=::VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;address.format=::VK_FORMAT_UNDEFINED;info.data.pUniformBuffer=&address;break;
      case 8:info.type=::VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;address.format=::VK_FORMAT_UNDEFINED;info.data.pStorageBuffer=&address;break;
      case 9:info.type=::VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR;info.data.accelerationStructure=Bits(tokens[10+seed].data());break;
    }
  }
};
void ReadImage(const ::VkDescriptorImageInfo* x,Words& w) {
  w.push_back(x!=nullptr);if(x)w.insert(w.end(),{Bits(x->sampler),Bits(x->imageView),Bits(x->imageLayout)});
}
void ReadAddress(const ::VkDescriptorAddressInfoEXT* x,Words& w) {
  w.push_back(x!=nullptr);if(x)w.insert(w.end(),{Bits(x->sType),x->pNext!=nullptr,x->address,x->range,Bits(x->format)});
}
void ReadDescriptor(const ::VkDescriptorGetInfoEXT& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.type)});
  switch(x.type) {
    case ::VK_DESCRIPTOR_TYPE_SAMPLER:w.push_back(x.data.pSampler!=nullptr);if(x.data.pSampler)w.push_back(Bits(*x.data.pSampler));break;
    case ::VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER:ReadImage(x.data.pCombinedImageSampler,w);break;
    case ::VK_DESCRIPTOR_TYPE_INPUT_ATTACHMENT:ReadImage(x.data.pInputAttachmentImage,w);break;
    case ::VK_DESCRIPTOR_TYPE_SAMPLED_IMAGE:ReadImage(x.data.pSampledImage,w);break;
    case ::VK_DESCRIPTOR_TYPE_STORAGE_IMAGE:ReadImage(x.data.pStorageImage,w);break;
    case ::VK_DESCRIPTOR_TYPE_UNIFORM_TEXEL_BUFFER:ReadAddress(x.data.pUniformTexelBuffer,w);break;
    case ::VK_DESCRIPTOR_TYPE_STORAGE_TEXEL_BUFFER:ReadAddress(x.data.pStorageTexelBuffer,w);break;
    case ::VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER:ReadAddress(x.data.pUniformBuffer,w);break;
    case ::VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:ReadAddress(x.data.pStorageBuffer,w);break;
    case ::VK_DESCRIPTOR_TYPE_ACCELERATION_STRUCTURE_KHR:w.push_back(x.data.accelerationStructure);break;
    default:break;
  }
}
size_t DescriptorSize(){return seed?48:32;} // local mock's ordinary descriptor size
void WriteDescriptor(void* p,size_t size) {
  if(!p||size!=DescriptorSize())return;
  auto* bytes=static_cast<uint8_t*>(p);for(size_t i=0;i<size;++i)bytes[i]=static_cast<uint8_t>(variant*7+seed*3+i);
}
void FakeDescriptor(::VkDevice device,const ::VkDescriptorGetInfoEXT* info,size_t size,void* out) {
  ++calls;host={calls,Bits(device),info!=nullptr,size,out!=nullptr};if(info)ReadDescriptor(*info,host);
  WriteDescriptor(out,size);
}
void CheckDescriptor() {
  InitBerberis();
  for(seed=0;seed<2;++seed)for(variant=0;variant<10;++variant) {
    calls=0;host.clear();DescriptorInput input;input.Init();
    Storage<uint8_t,64> out{},expected{};WriteDescriptor(expected.data.data(),DescriptorSize());
    auto target=Bits(&FakeDescriptor),handle=Bits(Device());
    auto lookup=Lookup("vkGetDescriptorEXT",target,Route::Device,handle,false);
    Frame frame;frame.Put(Device());frame.Put(&input.info);frame.Put(DescriptorSize());frame.Put(out.data.data());
    Words want{1,handle,1,DescriptorSize(),1};ReadDescriptor(input.info,want);
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(0);a.push_back(host.size());Append(a,host);
    for(auto byte:expected.data)e.push_back(byte);for(auto byte:out.data)a.push_back(byte);
    expected.Guard(e);out.Guard(a);
    Receipt("proc:vulkan:vkGetDescriptorEXT",seed*10+variant,e,a);
  }
}
::VkResult FakePipelineProps(::VkDevice device,const ::VkPipelineInfoEXT* info,::VkBaseOutStructure* out) {
  ++calls;host={calls,Bits(device),info!=nullptr,out!=nullptr};
  if(info)host.insert(host.end(),{Bits(info->sType),info->pNext!=nullptr,Bits(info->pipeline)});
  if(out)host.insert(host.end(),{Bits(out->sType),out->pNext!=nullptr});
  // This is the explicitly public validstructs alternative for this API.
  if(out&&out->sType==::VK_STRUCTURE_TYPE_PIPELINE_PROPERTIES_IDENTIFIER_EXT) {
    auto* p=reinterpret_cast<::VkPipelinePropertiesIdentifierEXT*>(out);
    for(size_t i=0;i<std::size(p->pipelineIdentifier);++i)p->pipelineIdentifier[i]=static_cast<uint8_t>(seed*11+i+1);
  }
  return ::VK_SUCCESS;
}
void CheckPipelineProps() {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    calls=0;host.clear();::VkPipelineInfoEXT in{};in.sType=::VK_STRUCTURE_TYPE_PIPELINE_INFO_EXT;in.pipeline=Token<::VkPipeline>(4+seed);
    Block<::VkPipelinePropertiesIdentifierEXT> out{};out.data[0].sType=::VK_STRUCTURE_TYPE_PIPELINE_PROPERTIES_IDENTIFIER_EXT;
    auto target=Bits(&FakePipelineProps),handle=Bits(Device());
    auto lookup=Lookup("vkGetPipelinePropertiesEXT",target,Route::Device,handle,false);
    Frame frame;frame.Put(Device());frame.Put(&in);frame.Put(reinterpret_cast<::VkBaseOutStructure*>(&out.data[0]));
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words want{1,handle,1,1,Bits(in.sType),0,Bits(in.pipeline),::VK_STRUCTURE_TYPE_PIPELINE_PROPERTIES_IDENTIFIER_EXT,0};
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(frame.Result<::VkResult>());a.push_back(host.size());Append(a,host);
    e.insert(e.end(),{::VK_STRUCTURE_TYPE_PIPELINE_PROPERTIES_IDENTIFIER_EXT,0});a.insert(a.end(),{Bits(out.data[0].sType),out.data[0].pNext!=nullptr});
    for(size_t i=0;i<std::size(out.data[0].pipelineIdentifier);++i){e.push_back(seed*11+i+1);a.push_back(out.data[0].pipelineIdentifier[i]);}
    Block<::VkPipelinePropertiesIdentifierEXT> g{};g.Guard(e);out.Guard(a);
    Receipt("proc:vulkan:vkGetPipelinePropertiesEXT",seed,e,a);
  }
}
} // namespace
TEST(DISABLED_DigitalisC10vkd,push_direct){CheckPush(true,"vkCmdPushDescriptorSetWithTemplate2","forward:libvulkan:vkCmdPushDescriptorSetWithTemplate2");}
TEST(DISABLED_DigitalisC10vkd,push_proc){CheckPush(false,"vkCmdPushDescriptorSetWithTemplate2","proc:vulkan:vkCmdPushDescriptorSetWithTemplate2");}
TEST(DISABLED_DigitalisC10vkd,push_khr){CheckPush(false,"vkCmdPushDescriptorSetWithTemplate2KHR","proc:vulkan:vkCmdPushDescriptorSetWithTemplate2KHR");}
TEST(DISABLED_DigitalisC10vkd,descriptor){CheckDescriptor();}
TEST(DISABLED_DigitalisC10vkd,pipeline_properties){CheckPipelineProps();}
} // namespace berberis::c10


namespace berberis::c10 {
namespace {
// Synthetic ordinary diagnostic receipt only. No fault is triggered, no
// actual device state/address or vendor binary is collected.
unsigned AddressCount(){return seed?2u:1u;}
unsigned VendorCount(){return seed?1u:2u;}
size_t VendorSize(){return seed?12u:8u;}
void PopulateFault(::VkDeviceFaultInfoEXT& info) {
  std::memset(info.description,0,sizeof(info.description));
  std::snprintf(info.description,sizeof(info.description),"ordinary fixture %u",seed);
  for(unsigned i=0;i<AddressCount();++i) {
    info.pAddressInfos[i]={::VK_DEVICE_FAULT_ADDRESS_TYPE_READ_INVALID_EXT,
      static_cast<::VkDeviceAddress>(0x1000u+seed*0x1000u+i*64u),64};
  }
  for(unsigned i=0;i<VendorCount();++i) {
    auto& x=info.pVendorInfos[i];x={};
    std::snprintf(x.description,sizeof(x.description),"mock vendor %u",i);
    x.vendorFaultCode=0x100000000ULL+seed*16+i;x.vendorFaultData=0x200000000ULL+seed*32+i;
  }
  auto* bytes=static_cast<uint8_t*>(info.pVendorBinaryData);
  for(size_t i=0;i<VendorSize();++i)bytes[i]=static_cast<uint8_t>(0x31+seed*7+i);
}
::VkResult FakeFault(::VkDevice device,::VkDeviceFaultCountsEXT* counts,::VkDeviceFaultInfoEXT* info) {
  ++calls;host.insert(host.end(),{calls,Bits(device),counts!=nullptr,info!=nullptr});
  if(!counts)return ::VK_ERROR_INITIALIZATION_FAILED;
  host.insert(host.end(),{Bits(counts->sType),counts->pNext!=nullptr});
  if(!info){counts->addressInfoCount=AddressCount();counts->vendorInfoCount=VendorCount();counts->vendorBinarySize=VendorSize();return ::VK_SUCCESS;}
  host.insert(host.end(),{counts->addressInfoCount,counts->vendorInfoCount,counts->vendorBinarySize,
     Bits(info->sType),info->pNext!=nullptr,info->pAddressInfos!=nullptr,info->pVendorInfos!=nullptr,info->pVendorBinaryData!=nullptr});
  if(counts->addressInfoCount!=AddressCount()||counts->vendorInfoCount!=VendorCount()||
     counts->vendorBinarySize!=VendorSize()||!info->pAddressInfos||!info->pVendorInfos||!info->pVendorBinaryData)return ::VK_INCOMPLETE;
  PopulateFault(*info);return ::VK_SUCCESS;
}
void ReadFault(const ::VkDeviceFaultInfoEXT& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,x.pAddressInfos!=nullptr,x.pVendorInfos!=nullptr,x.pVendorBinaryData!=nullptr});
  for(auto c:x.description)w.push_back(Bits(c));
  for(unsigned i=0;i<AddressCount();++i)w.insert(w.end(),{Bits(x.pAddressInfos[i].addressType),x.pAddressInfos[i].reportedAddress,x.pAddressInfos[i].addressPrecision});
  for(unsigned i=0;i<VendorCount();++i){
    for(auto c:x.pVendorInfos[i].description)w.push_back(Bits(c));
    w.insert(w.end(),{x.pVendorInfos[i].vendorFaultCode,x.pVendorInfos[i].vendorFaultData});
  }
  auto* bytes=static_cast<const uint8_t*>(x.pVendorBinaryData);
  for(size_t i=0;i<VendorSize();++i)w.push_back(bytes[i]);
}
void CheckFault() {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    calls=0;host.clear();
    Block<::VkDeviceFaultCountsEXT> counts{};counts.data[0].sType=::VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT;
    Block<::VkDeviceFaultInfoEXT> info{},expected{};
    Storage<::VkDeviceFaultAddressInfoEXT> addresses{},exp_addresses{};
    Storage<::VkDeviceFaultVendorInfoEXT> vendors{},exp_vendors{};
    Storage<uint8_t,32> bytes{},exp_bytes{};
    info.data[0].sType=expected.data[0].sType=::VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT;
    info.data[0].pAddressInfos=addresses.data.data();info.data[0].pVendorInfos=vendors.data.data();info.data[0].pVendorBinaryData=bytes.data.data();
    expected.data[0].pAddressInfos=exp_addresses.data.data();expected.data[0].pVendorInfos=exp_vendors.data.data();expected.data[0].pVendorBinaryData=exp_bytes.data.data();
    PopulateFault(expected.data[0]);
    auto target=Bits(&FakeFault),handle=Bits(Device());
    auto lookup=Lookup("vkGetDeviceFaultInfoEXT",target,Route::Device,handle,false);
    Frame query;query.Put(Device());query.Put(&counts.data[0]);query.Put(static_cast<::VkDeviceFaultInfoEXT*>(nullptr));
    bool first=lookup.pc==target&&query.Invoke(lookup.pc);
    const bool ready=first&&counts.data[0].addressInfoCount==AddressCount()&&counts.data[0].vendorInfoCount==VendorCount()&&counts.data[0].vendorBinarySize==VendorSize();
    Frame frame;frame.Put(Device());frame.Put(&counts.data[0]);frame.Put(&info.data[0]);
    bool entered=ready&&frame.Invoke(lookup.pc);
    Words want{1,handle,1,0,::VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT,0,
               2,handle,1,1,::VK_STRUCTURE_TYPE_DEVICE_FAULT_COUNTS_EXT,0,
               AddressCount(),VendorCount(),VendorSize(),::VK_STRUCTURE_TYPE_DEVICE_FAULT_INFO_EXT,0,1,1,1};
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(frame.Result<::VkResult>());a.push_back(host.size());Append(a,host);
    Append(e,Frame::ExpectedEntry());Append(a,query.entry);e.insert(e.end(),{1,0});a.insert(a.end(),{first,query.Result<::VkResult>()});
    e.insert(e.end(),{AddressCount(),VendorCount(),VendorSize()});a.insert(a.end(),{counts.data[0].addressInfoCount,counts.data[0].vendorInfoCount,counts.data[0].vendorBinarySize});
    e.push_back(1);ReadFault(expected.data[0],e);
    const bool own_outputs=info.data[0].pAddressInfos==addresses.data.data()&&
      info.data[0].pVendorInfos==vendors.data.data()&&info.data[0].pVendorBinaryData==bytes.data.data();
    a.push_back(own_outputs);
    if(own_outputs)ReadFault(info.data[0],a);
    Block<::VkDeviceFaultCountsEXT> cg{};cg.Guard(e);counts.Guard(a);
    expected.Guard(e);info.Guard(a);exp_addresses.Guard(e);addresses.Guard(a);exp_vendors.Guard(e);vendors.Guard(a);exp_bytes.Guard(e);bytes.Guard(a);
    Receipt("proc:vulkan:vkGetDeviceFaultInfoEXT",seed,e,a);
  }
}
}
TEST(DISABLED_DigitalisC10vkd,device_fault){CheckFault();}
} // namespace berberis::c10
