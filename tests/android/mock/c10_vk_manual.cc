// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_c10_common.h"
namespace berberis::c10 {
namespace {
unsigned seed=0,calls=0,dispatch_calls=0;
Words host,dispatch;
alignas(16) std::array<std::array<unsigned char,64>,12> objects{};
::VkDevice Device(){return reinterpret_cast<::VkDevice>(objects[0].data());}
::VkInstance Instance(){return reinterpret_cast<::VkInstance>(objects[1].data());}
::VkPhysicalDevice Physical(){return reinterpret_cast<::VkPhysicalDevice>(objects[2+seed].data());}
::VkCommandBuffer Command(){return reinterpret_cast<::VkCommandBuffer>(objects[4+seed].data());}
::VkCommandPool Pool(){return reinterpret_cast<::VkCommandPool>(objects[6].data());}
void FakeDispatch(::VkCommandBuffer buffer,uint32_t x,uint32_t y,uint32_t z) {
  ++dispatch_calls;dispatch={dispatch_calls,Bits(buffer),x,y,z};
}
void FakeFormat(::VkPhysicalDevice device,::VkFormat format,::VkFormatProperties* out) {
  ++dispatch_calls;dispatch={dispatch_calls,Bits(device),Bits(format),out!=nullptr};
  if(out)*out={::VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,::VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
               seed?::VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT : ::VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT};
}
::PFN_vkVoidFunction FakeDeviceProc(::VkDevice device,const char* name) {
  ++calls;host={calls,Bits(device),name&&std::strcmp(name,"vkCmdDispatch")==0};
  return host.back()?reinterpret_cast<::PFN_vkVoidFunction>(&FakeDispatch):nullptr;
}
::PFN_vkVoidFunction FakeInstanceProc(::VkInstance instance,const char* name) {
  ++calls;host={calls,Bits(instance),name&&std::strcmp(name,"vkGetPhysicalDeviceFormatProperties")==0};
  return host.back()?reinterpret_cast<::PFN_vkVoidFunction>(&FakeFormat):nullptr;
}
void CheckProc(bool device,const char* key) {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    calls=dispatch_calls=0;host.clear();dispatch.clear();
    auto target=device?Bits(&FakeDeviceProc):Bits(&FakeInstanceProc);
    auto callee=device?Bits(&FakeDispatch):Bits(&FakeFormat);
    auto handle=device?Bits(Device()):Bits(Instance());
    auto lookup=Lookup(device?"vkGetDeviceProcAddr":"vkGetInstanceProcAddr",target,
                       device?Route::Device:Route::Instance,handle,false);
    Frame get;get.Put(reinterpret_cast<void*>(handle));
    get.Put(device?"vkCmdDispatch":"vkGetPhysicalDeviceFormatProperties");
    bool entered=lookup.pc==target&&get.Invoke(lookup.pc);
    auto got=get.Result<void*>();
    Frame fn;Block<::VkFormatProperties> out{};
    ::VkFormat format=seed?::VK_FORMAT_B8G8R8A8_UNORM : ::VK_FORMAT_R8G8B8A8_UNORM;
    if(device){fn.Put(Command());fn.Put(seed?3u:2u);fn.Put(4u);fn.Put(5u);}
    else {fn.Put(Physical());fn.Put(format);fn.Put(&out.data[0]);}
    bool called=got==callee&&fn.Invoke(got);
    Words want{1,handle,1};Words all=host;Append(all,dispatch);
    if(device)want.insert(want.end(),{1,Bits(Command()),seed?3u:2u,4,5});
    else want.insert(want.end(),{1,Bits(Physical()),Bits(format),1});
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(callee);e.push_back(want.size());Append(e,want);
    Append(e,Frame::ExpectedEntry());e.push_back(1);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,get.entry);a.push_back(got);
    a.push_back(all.size());Append(a,all);Append(a,fn.entry);a.push_back(called);
    if(!device){
      e.insert(e.end(),{::VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT,::VK_FORMAT_FEATURE_STORAGE_IMAGE_BIT,
                        seed?::VK_FORMAT_FEATURE_VERTEX_BUFFER_BIT : ::VK_FORMAT_FEATURE_UNIFORM_TEXEL_BUFFER_BIT});
      a.insert(a.end(),{Bits(out.data[0].linearTilingFeatures),Bits(out.data[0].optimalTilingFeatures),Bits(out.data[0].bufferFeatures)});
      Block<::VkFormatProperties> guard{};guard.Guard(e);out.Guard(a);
    }
    Receipt(key,seed,e,a);
  }
}
const char* Layer(){return seed?"VK_LAYER_KHRONOS_validation":nullptr;}
const char* ExtName(bool device,unsigned n) {
  if(device)return n?"VK_KHR_maintenance1":"VK_KHR_swapchain";
  return n?"VK_KHR_get_physical_device_properties2":"VK_KHR_surface";
}
::VkResult Enumerate(bool device,::VkPhysicalDevice physical,const char* layer,uint32_t* count,
                     ::VkExtensionProperties* out) {
  ++calls;host.insert(host.end(),{calls,Bits(physical),Bits(layer),count!=nullptr,out!=nullptr});
  if(!count)return ::VK_ERROR_INITIALIZATION_FAILED;
  // The actual wrapper's first count cell is uninitialized output.
  if(!out){*count=2;return ::VK_SUCCESS;}
  host.push_back(*count);
  if(*count<2)return ::VK_INCOMPLETE;
  for(unsigned i=0;i<2;++i){
    out[i]={};std::snprintf(out[i].extensionName,sizeof(out[i].extensionName),"%s",ExtName(device,i));
    out[i].specVersion=1;
  }
  *count=2;return ::VK_SUCCESS;
}
::VkResult FakeEnumDevice(::VkPhysicalDevice d,const char* l,uint32_t* c,::VkExtensionProperties* p) {
  return Enumerate(true,d,l,c,p);
}
::VkResult FakeEnumInstance(const char* l,uint32_t* c,::VkExtensionProperties* p) {
  return Enumerate(false,nullptr,l,c,p);
}
void CheckEnumeration(bool device,const char* key) {
  InitBerberis();
  for(seed=0;seed<2;++seed)for(unsigned v=0;v<3;++v) {
    calls=0;host.clear();
    const unsigned cap=v==2?3:v;
    auto target=device?Bits(&FakeEnumDevice):Bits(&FakeEnumInstance);
    auto handle=device?Bits(Instance()):0;
    auto lookup=Lookup(device?"vkEnumerateDeviceExtensionProperties":"vkEnumerateInstanceExtensionProperties",
                       target,device?Route::Instance:Route::Global,handle,false);
    Block<uint32_t> count{};count.data[0]=cap;
    Block<::VkExtensionProperties> out{};
    Frame frame;if(device)frame.Put(Physical());frame.Put(Layer());frame.Put(&count.data[0]);
    frame.Put(cap?out.data.data():nullptr);
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    const auto physical=device?Bits(Physical()):0;
    Words want{1,physical,Bits(Layer()),1,0,2,physical,Bits(Layer()),1,1,2};
    Words e{1,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(cap==1?::VK_INCOMPLETE : ::VK_SUCCESS);
    e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(frame.Result<::VkResult>());
    a.push_back(host.size());Append(a,host);
    e.push_back(cap==1?1u:2u);a.push_back(count.data[0]);
    Block<uint32_t> cg{};Block<::VkExtensionProperties> og{};
    cg.Guard(e);og.Guard(e);count.Guard(a);out.Guard(a);
    for(unsigned i=0;i<3;++i) {
      ::VkExtensionProperties expected{};
      if(cap&&i<std::min(cap,2u)){
        std::snprintf(expected.extensionName,sizeof(expected.extensionName),"%s",ExtName(device,i));expected.specVersion=1;
      }
      for(auto c:expected.extensionName)e.push_back(Bits(c));e.push_back(expected.specVersion);
      for(auto c:out.data[i].extensionName)a.push_back(Bits(c));a.push_back(out.data[i].specVersion);
    }
    Receipt(key,3*seed+v,e,a);
  }
}
Words auxiliary;
::VkResult FakeAlloc(::VkDevice d,const ::VkCommandBufferAllocateInfo* info,::VkCommandBuffer* out) {
  auxiliary={1,Bits(d),info!=nullptr,out!=nullptr};
  if(info)auxiliary.insert(auxiliary.end(),{Bits(info->sType),info->pNext!=nullptr,Bits(info->commandPool),
                                          Bits(info->level),info->commandBufferCount});
  if(out)*out=Command();
  return ::VK_SUCCESS;
}
::VkResult FakeBegin(::VkCommandBuffer buffer,const ::VkCommandBufferBeginInfo* info) {
  ++calls;host={calls,Bits(buffer),info!=nullptr};
  if(info) {
    host.insert(host.end(),{Bits(info->sType),info->pNext!=nullptr,Bits(info->flags),info->pInheritanceInfo!=nullptr});
    if(info->pInheritanceInfo) {
      const auto& x=*info->pInheritanceInfo;
      host.insert(host.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.renderPass),x.subpass,
        Bits(x.framebuffer),Bits(x.occlusionQueryEnable),Bits(x.queryFlags),Bits(x.pipelineStatistics)});
    }
  }
  return ::VK_SUCCESS;
}
Words freed;
void FakeFree(::VkDevice d,::VkCommandPool pool,uint32_t count,const ::VkCommandBuffer* buffers) {
  freed={1,Bits(d),Bits(pool),count,buffers!=nullptr};
  if(buffers&&count==1)freed.push_back(Bits(buffers[0]));
}
void CheckBegin(bool direct,const char* key) {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    host.clear();auxiliary.clear();freed.clear();calls=0;
    ::VkCommandBufferAllocateInfo ai{};
    ai.sType=::VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO;ai.commandPool=Pool();
    ai.level=seed?::VK_COMMAND_BUFFER_LEVEL_SECONDARY : ::VK_COMMAND_BUFFER_LEVEL_PRIMARY;ai.commandBufferCount=1;
    Block<::VkCommandBuffer> cb{};
    auto ap=Lookup("vkAllocateCommandBuffers",Bits(&FakeAlloc),Route::Device,0,true);
    Frame allocate;allocate.Put(Device());allocate.Put(&ai);allocate.Put(&cb.data[0]);
    bool allocated=ap.pc==Bits(&FakeAlloc)&&allocate.Invoke(ap.pc);
    ::VkCommandBufferInheritanceInfo inherit{};inherit.sType=::VK_STRUCTURE_TYPE_COMMAND_BUFFER_INHERITANCE_INFO;
    inherit.renderPass=reinterpret_cast<::VkRenderPass>(objects[7].data());
    inherit.framebuffer=reinterpret_cast<::VkFramebuffer>(objects[8].data());
    ::VkCommandBufferBeginInfo bi{};bi.sType=::VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO;
    bi.flags=seed?::VK_COMMAND_BUFFER_USAGE_RENDER_PASS_CONTINUE_BIT : ::VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT;
    bi.pInheritanceInfo=seed?&inherit:nullptr;
    auto bp=Lookup("vkBeginCommandBuffer",Bits(&FakeBegin),Route::Device,direct?0:Bits(Device()),direct);
    Frame begin;begin.Put(cb.data[0]);begin.Put(&bi);
    bool entered=allocated&&cb.data[0]==Command()&&bp.pc==Bits(&FakeBegin)&&begin.Invoke(bp.pc);
    // Normal matching free through the actual public dynamic path.
    auto fp=Lookup("vkFreeCommandBuffers",Bits(&FakeFree),Route::Device,Bits(Device()),false);
    Frame free;free.Put(Device());free.Put(Pool());free.Put(1u);free.Put(&cb.data[0]);
    bool released=allocated&&fp.pc==Bits(&FakeFree)&&free.Invoke(fp.pc);
    Words want{1,Bits(Command()),1,Bits(bi.sType),0,Bits(bi.flags),seed!=0};
    if(seed)want.insert(want.end(),{Bits(inherit.sType),0,Bits(inherit.renderPass),0,Bits(inherit.framebuffer),0,0,0});
    const auto target=Bits(&FakeBegin),handle=direct?0:Bits(Device());
    Words e{direct?0ULL:1ULL,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    e.push_back(want.size());Append(e,want);
    Words a{bp.count,bp.name_ok,bp.handle,bp.pc,entered};Append(a,begin.entry);a.push_back(begin.Result<::VkResult>());
    a.push_back(host.size());Append(a,host);
    e.insert(e.end(),{1,Bits(Device()),1,1,Bits(ai.sType),0,Bits(Pool()),Bits(ai.level),1});
    Append(a,auxiliary);Append(e,Frame::ExpectedEntry());Append(a,allocate.entry);
    e.insert(e.end(),{1,0,Bits(Command())});a.insert(a.end(),{allocated,allocate.Result<::VkResult>(),Bits(cb.data[0])});
    e.insert(e.end(),{1,Bits(Device()),Bits(Pool()),1,1,Bits(Command())});Append(a,freed);
    Append(e,Frame::ExpectedEntry());Append(a,free.entry);e.push_back(1);a.push_back(released);
    Block<::VkCommandBuffer> guard{};guard.Guard(e);cb.Guard(a);
    Receipt(key,seed,e,a);
  }
}
}
TEST(DISABLED_DigitalisC10vkm,device_proc){CheckProc(true,"proc:vulkan:vkGetDeviceProcAddr");}
TEST(DISABLED_DigitalisC10vkm,instance_proc){CheckProc(false,"proc:vulkan:vkGetInstanceProcAddr");}
TEST(DISABLED_DigitalisC10vkm,device_enum){CheckEnumeration(true,"proc:vulkan:vkEnumerateDeviceExtensionProperties");}
TEST(DISABLED_DigitalisC10vkm,instance_enum){CheckEnumeration(false,"proc:vulkan:vkEnumerateInstanceExtensionProperties");}
TEST(DISABLED_DigitalisC10vkm,begin_direct){CheckBegin(true,"forward:libvulkan:vkBeginCommandBuffer");}
TEST(DISABLED_DigitalisC10vkm,begin_proc){CheckBegin(false,"proc:vulkan:vkBeginCommandBuffer");}
} // namespace berberis::c10
