// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_c10_complex_common.h"
namespace berberis::c10 {
namespace {
using complex::AllocatorFixture;
unsigned seed=0,mode=0,calls=0;
Words observed;
AllocatorFixture allocator;
alignas(64) std::array<std::array<unsigned char,128>,16> tokens{};
template<class H> H Token(unsigned i){return reinterpret_cast<H>(tokens.at(i).data());}
::VkDevice Device(){return Token<::VkDevice>(seed);}
::VkInstance Instance(){return Token<::VkInstance>(2+seed);}
::VkSurfaceKHR Surface(){return Token<::VkSurfaceKHR>(4+seed);}
::AHardwareBuffer* Buffer(){return Token<::AHardwareBuffer*>(6+seed);}
::ANativeWindow* Window(){return Token<::ANativeWindow*>(8+seed);}
::VkDeviceMemory Memory(){return Token<::VkDeviceMemory>(10+seed);}
template<class T> void Header(const T& t,Words& w){w.insert(w.end(),{Bits(t.sType),t.pNext!=nullptr});}
::VkDeviceSize AllocSize(){return seed?65536:4096;}
uint32_t TypeBits(){return seed?0x24:0x12;}
::VkResult FakeProperties(::VkDevice device,const ::AHardwareBuffer* buffer,::VkAndroidHardwareBufferPropertiesANDROID* out){
  ++calls;observed={calls,Bits(device),Bits(buffer),out!=nullptr};
  if(out){Header(*out,observed);out->allocationSize=AllocSize();out->memoryTypeBits=TypeBits();}
  return ::VK_SUCCESS;
}
::VkResult FakeMemory(::VkDevice device,const ::VkMemoryGetAndroidHardwareBufferInfoANDROID* in,::AHardwareBuffer** out){
  ++calls;observed={calls,Bits(device),in!=nullptr,out!=nullptr};
  if(in){Header(*in,observed);observed.push_back(Bits(in->memory));}
  if(out)*out=Buffer();
  return ::VK_SUCCESS;
}
::VkResult FakeSurface(::VkInstance instance,const ::VkAndroidSurfaceCreateInfoKHR* in,const ::VkAllocationCallbacks* alloc,::VkSurfaceKHR* out){
  ++calls;observed={calls,Bits(instance),in!=nullptr,out!=nullptr};
  if(in){Header(*in,observed);observed.insert(observed.end(),{in->flags,Bits(in->window)});}
  allocator.Fire(alloc,observed);
  if(out)*out=Surface();return ::VK_SUCCESS;
}
void CheckBuffer(bool properties,bool direct,const char* name,const char* key){
  InitBerberis();
  for(seed=0;seed<2;++seed){
    calls=0;observed.clear();
    Block<::VkAndroidHardwareBufferPropertiesANDROID> out{};
    out.data[0].sType=::VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID;
    ::VkMemoryGetAndroidHardwareBufferInfoANDROID in{};in.sType=::VK_STRUCTURE_TYPE_MEMORY_GET_ANDROID_HARDWARE_BUFFER_INFO_ANDROID;in.memory=Memory();
    Block<::AHardwareBuffer*> buffer{};
    const uintptr_t target=properties?Bits(&FakeProperties):Bits(&FakeMemory),handle=direct?0:Bits(Device());
    auto lookup=Lookup(name,target,Route::Device,handle,direct);
    Frame frame;frame.Put(Device());
    Words want{1,Bits(Device())};
    if(properties){
      frame.Put(Buffer());frame.Put(&out.data[0]);
      want.insert(want.end(),{Bits(Buffer()),1,Bits(out.data[0].sType),0});
    }else{
      frame.Put(&in);frame.Put(&buffer.data[0]);
      want.insert(want.end(),{1,1,Bits(in.sType),0,Bits(Memory())});
    }
    const bool entered=lookup.pc==target&&(direct?complex::InvokeNamed(frame,lookup.pc):frame.Invoke(lookup.pc));
    Words e{direct?0ULL:1ULL,1,handle,target,1};Append(e,direct?complex::ExpectedNamedEntry():Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(frame.Result<::VkResult>());a.push_back(observed.size());Append(a,observed);
    if(properties){
      e.insert(e.end(),{::VK_STRUCTURE_TYPE_ANDROID_HARDWARE_BUFFER_PROPERTIES_ANDROID,0,AllocSize(),TypeBits()});
      Header(out.data[0],a);a.insert(a.end(),{out.data[0].allocationSize,out.data[0].memoryTypeBits});
      Block<::VkAndroidHardwareBufferPropertiesANDROID> guard{};guard.Guard(e);out.Guard(a);
    }else{
      e.insert(e.end(),{::VK_STRUCTURE_TYPE_MEMORY_GET_ANDROID_HARDWARE_BUFFER_INFO_ANDROID,0,Bits(Memory()),Bits(Buffer())});
      Header(in,a);a.insert(a.end(),{Bits(in.memory),Bits(buffer.data[0])});
      Block<::AHardwareBuffer*> guard{};guard.Guard(e);buffer.Guard(a);
    }
    Receipt(key,seed,e,a);
  }
}
void CheckSurface(bool direct,const char* key){
  InitBerberis();ASSERT_TRUE(allocator.Init());
  for(seed=0;seed<2;++seed)for(mode=0;mode<2;++mode){
    allocator.Seed(seed);calls=0;observed.clear();
    ::VkAndroidSurfaceCreateInfoKHR in{};in.sType=::VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR;in.window=Window();
    Block<::VkSurfaceKHR> out{};
    auto target=Bits(&FakeSurface),handle=direct?0:Bits(Instance());
    auto lookup=Lookup("vkCreateAndroidSurfaceKHR",target,Route::Instance,handle,direct);
    Frame frame;frame.Put(Instance());frame.Put(&in);frame.Put(mode?&allocator.value:nullptr);frame.Put(&out.data[0]);
    Words want{1,Bits(Instance()),1,1,Bits(in.sType),0,0,Bits(Window())};
    if(mode)allocator.Expected(want);else want.push_back(0);
    bool entered=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words e{direct?0ULL:1ULL,1,handle,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,frame.entry);a.push_back(frame.Result<::VkResult>());a.push_back(observed.size());Append(a,observed);
    e.insert(e.end(),{::VK_STRUCTURE_TYPE_ANDROID_SURFACE_CREATE_INFO_KHR,0,0,Bits(Window()),Bits(Surface())});
    Header(in,a);a.insert(a.end(),{in.flags,Bits(in.window),Bits(out.data[0])});
    Block<::VkSurfaceKHR> guard{};guard.Guard(e);out.Guard(a);
    Receipt(key,2*seed+mode,e,a);
  }
}
}
TEST(DISABLED_DigitalisC10vkandroid,properties_direct){CheckBuffer(true,true,"vkGetAndroidHardwareBufferPropertiesANDROID","forward:libvulkan:vkGetAndroidHardwareBufferPropertiesANDROID");}
TEST(DISABLED_DigitalisC10vkandroid,properties_proc){CheckBuffer(true,false,"vkGetAndroidHardwareBufferPropertiesANDROID","proc:vulkan:vkGetAndroidHardwareBufferPropertiesANDROID");}
TEST(DISABLED_DigitalisC10vkandroid,memory_direct){CheckBuffer(false,true,"vkGetMemoryAndroidHardwareBufferANDROID","forward:libvulkan:vkGetMemoryAndroidHardwareBufferANDROID");}
TEST(DISABLED_DigitalisC10vkandroid,memory_proc){CheckBuffer(false,false,"vkGetMemoryAndroidHardwareBufferANDROID","proc:vulkan:vkGetMemoryAndroidHardwareBufferANDROID");}
TEST(DISABLED_DigitalisC10vkandroid,surface_direct){CheckSurface(true,"forward:libvulkan:vkCreateAndroidSurfaceKHR");}
TEST(DISABLED_DigitalisC10vkandroid,surface_proc){CheckSurface(false,"proc:vulkan:vkCreateAndroidSurfaceKHR");}
} // namespace berberis::c10

