// SPDX-License-Identifier: Apache-2.0
// Android hardware-buffer structures with the default allocator. The direct
// create/allocate entries then hand the guest's own chain to the host.
// Handles are opaque tokens: there is no real memory, image, device or
// AHardwareBuffer behind them.
#include "digitalis_ci_c10_complex_common.h"
namespace berberis::c10 {
namespace {
unsigned seed=0,variant=0,calls=0;
Words host;
alignas(64) std::array<std::array<unsigned char,128>,10> tokens{};
template<class H> H Token(unsigned i){return reinterpret_cast<H>(tokens.at(i).data());}
::VkDevice Device(){return Token<::VkDevice>(seed);}
::VkResult Returned(){return seed?::VK_INCOMPLETE : ::VK_SUCCESS;}

// Records type, address and fields of the nodes in the order the host sees
// them and ends with 0.
void ReadChain(const void* next,Words& w) {
  for(unsigned n=0;n<4&&next;++n) {
    const auto type=static_cast<const ::VkBaseInStructure*>(next)->sType;
    w.insert(w.end(),{Bits(type),Bits(next)});
    switch(type) {
      case ::VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO: {
        const auto& x=*static_cast<const ::VkMemoryDedicatedAllocateInfo*>(next);
        w.insert(w.end(),{Bits(x.image),Bits(x.buffer)});
        break;
      }
      case ::VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO: {
        const auto& x=*static_cast<const ::VkMemoryAllocateFlagsInfo*>(next);
        w.insert(w.end(),{x.flags,x.deviceMask});
        break;
      }
      case ::VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID:
        w.push_back(Bits(static_cast<const ::VkImportAndroidHardwareBufferInfoANDROID*>(next)->buffer));
        break;
      case ::VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID:
        w.push_back(static_cast<const ::VkExternalFormatANDROID*>(next)->externalFormat);
        break;
      case ::VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO:
        w.push_back(static_cast<const ::VkExternalMemoryImageCreateInfo*>(next)->handleTypes);
        break;
      case ::VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO:
        w.push_back(static_cast<const ::VkImageStencilUsageCreateInfo*>(next)->stencilUsage);
        break;
      case ::VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_YCBCR_DEGAMMA_CREATE_INFO_QCOM: {
        const auto& x=*static_cast<const ::VkSamplerYcbcrConversionYcbcrDegammaCreateInfoQCOM*>(next);
        w.insert(w.end(),{x.enableYDegamma,x.enableCbCrDegamma});
        break;
      }
      default:return;  // Not one of ours: its type is recorded, nothing else is read.
    }
    next=static_cast<const ::VkBaseInStructure*>(next)->pNext;
  }
  w.push_back(Bits(next));
}

struct AndroidNodes {
  Block<::VkMemoryDedicatedAllocateInfo> dedicated{};
  Block<::VkImportAndroidHardwareBufferInfoANDROID> imported{};
  Block<::VkMemoryAllocateFlagsInfo> flags{};
  Block<::VkExternalMemoryImageCreateInfo> external{};
  Block<::VkExternalFormatANDROID> format{};
  Block<::VkImageStencilUsageCreateInfo> stencil{};
  Block<::VkSamplerYcbcrConversionYcbcrDegammaCreateInfoQCOM> degamma{};
  AndroidNodes() {
    dedicated.data[0].sType=::VK_STRUCTURE_TYPE_MEMORY_DEDICATED_ALLOCATE_INFO;
    dedicated.data[0].image=Token<::VkImage>(4+seed);
    imported.data[0].sType=::VK_STRUCTURE_TYPE_IMPORT_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;
    imported.data[0].buffer=Token<::AHardwareBuffer*>(6+seed);
    flags.data[0].sType=::VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_FLAGS_INFO;
    flags.data[0].flags=::VK_MEMORY_ALLOCATE_DEVICE_ADDRESS_BIT;flags.data[0].deviceMask=1+seed;
    external.data[0].sType=::VK_STRUCTURE_TYPE_EXTERNAL_MEMORY_IMAGE_CREATE_INFO;
    external.data[0].handleTypes=::VK_EXTERNAL_MEMORY_HANDLE_TYPE_ANDROID_HARDWARE_BUFFER_BIT_ANDROID;
    format.data[0].sType=::VK_STRUCTURE_TYPE_EXTERNAL_FORMAT_ANDROID;
    format.data[0].externalFormat=0x100000023ULL+seed*0x10;
    stencil.data[0].sType=::VK_STRUCTURE_TYPE_IMAGE_STENCIL_USAGE_CREATE_INFO;
    stencil.data[0].stencilUsage=seed?::VK_IMAGE_USAGE_SAMPLED_BIT : ::VK_IMAGE_USAGE_TRANSFER_DST_BIT;
    degamma.data[0].sType=::VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_YCBCR_DEGAMMA_CREATE_INFO_QCOM;
    degamma.data[0].enableYDegamma=1-seed;degamma.data[0].enableCbCrDegamma=seed;
  }
  void Guard(Words& w)const {
    dedicated.Guard(w);imported.Guard(w);flags.Guard(w);external.Guard(w);
    format.Guard(w);stencil.Guard(w);degamma.Guard(w);
  }
};
// One node of the expected chain: type, address, then its own fields.
template<class T> void Node(Words& w,const Block<T>& node,std::initializer_list<uint64_t> fields) {
  w.insert(w.end(),{Bits(node.data[0].sType),Bits(&node.data[0])});
  w.insert(w.end(),fields);
}
void Link(::VkMemoryAllocateInfo& x,AndroidNodes& n,Words& want) {
  if(variant)Node(want,n.dedicated,{Bits(n.dedicated.data[0].image),0});
  Node(want,n.imported,{Bits(n.imported.data[0].buffer)});
  if(variant)Node(want,n.flags,{n.flags.data[0].flags,n.flags.data[0].deviceMask});
  x.pNext=&n.imported.data[0];
  if(variant) {
    x.pNext=&n.dedicated.data[0];n.dedicated.data[0].pNext=&n.imported.data[0];
    n.imported.data[0].pNext=&n.flags.data[0];
  }
}
void Link(::VkImageCreateInfo& x,AndroidNodes& n,Words& want) {
  if(variant)Node(want,n.external,{n.external.data[0].handleTypes});
  Node(want,n.format,{n.format.data[0].externalFormat});
  if(variant)Node(want,n.stencil,{n.stencil.data[0].stencilUsage});
  x.pNext=&n.format.data[0];
  if(variant) {
    x.pNext=&n.external.data[0];n.external.data[0].pNext=&n.format.data[0];
    n.format.data[0].pNext=&n.stencil.data[0];
  }
}
void Link(::VkSamplerYcbcrConversionCreateInfo& x,AndroidNodes& n,Words& want) {
  if(variant)Node(want,n.degamma,{n.degamma.data[0].enableYDegamma,n.degamma.data[0].enableCbCrDegamma});
  Node(want,n.format,{n.format.data[0].externalFormat});
  x.pNext=&n.format.data[0];
  if(variant){x.pNext=&n.degamma.data[0];n.degamma.data[0].pNext=&n.format.data[0];}
}
void Init(::VkMemoryAllocateInfo& x) {
  x.sType=::VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO;x.allocationSize=seed?65536:4096;x.memoryTypeIndex=2+seed;
}
void Init(::VkImageCreateInfo& x) {
  x.sType=::VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;x.imageType=::VK_IMAGE_TYPE_2D;
  x.format=::VK_FORMAT_UNDEFINED;x.extent={seed?64u:32u,seed?48u:16u,1};x.mipLevels=1;x.arrayLayers=1+seed;
  x.samples=::VK_SAMPLE_COUNT_1_BIT;x.tiling=::VK_IMAGE_TILING_OPTIMAL;x.usage=::VK_IMAGE_USAGE_SAMPLED_BIT;
  x.sharingMode=::VK_SHARING_MODE_EXCLUSIVE;x.initialLayout=::VK_IMAGE_LAYOUT_UNDEFINED;
}
void Init(::VkSamplerYcbcrConversionCreateInfo& x) {
  x.sType=::VK_STRUCTURE_TYPE_SAMPLER_YCBCR_CONVERSION_CREATE_INFO;x.format=::VK_FORMAT_UNDEFINED;
  x.ycbcrModel=seed?::VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_709 : ::VK_SAMPLER_YCBCR_MODEL_CONVERSION_YCBCR_601;
  x.ycbcrRange=::VK_SAMPLER_YCBCR_RANGE_ITU_NARROW;x.components.g=::VK_COMPONENT_SWIZZLE_G;
  x.xChromaOffset=::VK_CHROMA_LOCATION_MIDPOINT;x.chromaFilter=seed?::VK_FILTER_LINEAR : ::VK_FILTER_NEAREST;
  x.forceExplicitReconstruction=seed;
}
void Root(const ::VkMemoryAllocateInfo& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.allocationSize,x.memoryTypeIndex});
}
void Root(const ::VkImageCreateInfo& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.flags,Bits(x.imageType),Bits(x.format),x.extent.width,x.extent.height,
                    x.extent.depth,x.mipLevels,x.arrayLayers,Bits(x.samples),Bits(x.tiling),x.usage,
                    Bits(x.sharingMode),x.queueFamilyIndexCount,Bits(x.pQueueFamilyIndices),Bits(x.initialLayout)});
}
void Root(const ::VkSamplerYcbcrConversionCreateInfo& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),Bits(x.format),Bits(x.ycbcrModel),Bits(x.ycbcrRange),
                    Bits(x.components.r),Bits(x.components.g),Bits(x.components.b),Bits(x.components.a),
                    Bits(x.xChromaOffset),Bits(x.yChromaOffset),Bits(x.chromaFilter),x.forceExplicitReconstruction});
}
template<class Info,class H>
::VkResult FakeCreate(::VkDevice device,const Info* info,const ::VkAllocationCallbacks* allocation,H* out) {
  // The address of the root tells this branch, which leaves it alone, from
  // the generated conversion, which copies it.
  ++calls;host={calls,Bits(device),Bits(info),allocation!=nullptr,out!=nullptr};
  if(info){Root(*info,host);ReadChain(info->pNext,host);}
  if(out)*out=Token<H>(2+seed);
  return Returned();
}
template<class Info,class H>
void CheckAndroidChain(const char* name,const char* key,bool other_buffer=false) {
  InitBerberis();
  for(seed=0;seed<2;++seed)for(variant=0;variant<2;++variant) {
    calls=0;host.clear();
    AndroidNodes nodes;
    Block<Info> info{};Init(info.data[0]);
    Words chain;Link(info.data[0],nodes,chain);
    Block<H> out{},guard{};
    const auto target=Bits(&FakeCreate<Info,H>);
    const auto lookup=Lookup(name,target,Route::Device,0,true);
    Frame frame;frame.Put(Device());frame.Put(&info.data[0]);
    frame.Put(static_cast<const ::VkAllocationCallbacks*>(nullptr));frame.Put(&out.data[0]);
    Words want{1,Bits(Device()),Bits(&info.data[0]),0,1};
    Root(info.data[0],want);Append(want,chain);want.push_back(0);
    Words e{0,1,0,target,1};Append(e,complex::ExpectedNamedEntry());e.push_back(Bits(Returned()));
    e.push_back(want.size());Append(e,want);e.push_back(Bits(Token<H>(2+seed)));
    // What the guest still sees afterwards: the same chain and values.
    Append(e,chain);e.push_back(0);nodes.Guard(e);info.Guard(e);guard.Guard(e);
    // The control hands over a different buffer than the expectation names.
    if(other_buffer)nodes.imported.data[0].buffer=Token<::AHardwareBuffer*>(8+seed);
    const bool entered=lookup.pc==target&&complex::InvokeNamed(frame,lookup.pc);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);
    a.push_back(frame.Result<::VkResult>());a.push_back(host.size());Append(a,host);a.push_back(Bits(out.data[0]));
    ReadChain(info.data[0].pNext,a);nodes.Guard(a);info.Guard(a);out.Guard(a);
    Receipt(key,2*seed+variant,e,a);
  }
}
}  // namespace
TEST(DISABLED_DigitalisC10vkahb,memory) {
  CheckAndroidChain<::VkMemoryAllocateInfo,::VkDeviceMemory>("vkAllocateMemory","forward:libvulkan:vkAllocateMemory#android-chain");
}
TEST(DISABLED_DigitalisC10vkahb,image) {
  CheckAndroidChain<::VkImageCreateInfo,::VkImage>("vkCreateImage","forward:libvulkan:vkCreateImage#android-chain");
}
TEST(DISABLED_DigitalisC10vkahb,conversion) {
  CheckAndroidChain<::VkSamplerYcbcrConversionCreateInfo,::VkSamplerYcbcrConversion>(
      "vkCreateSamplerYcbcrConversion","forward:libvulkan:vkCreateSamplerYcbcrConversion#android-chain");
}
TEST(DISABLED_DigitalisC10vkahb,negative_buffer) {
  CheckAndroidChain<::VkMemoryAllocateInfo,::VkDeviceMemory>("vkAllocateMemory","negative:c10_android_buffer",true);
}
}  // namespace berberis::c10
