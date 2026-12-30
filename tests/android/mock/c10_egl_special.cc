// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_c10_common.h"
#include "digitalis_ci_remaining_callback_common.h"
namespace berberis::c10 {
namespace {
using DebugProc=void(*)(uint32_t,const char*,int32_t,void*,void*,const char*);
using SetProc=void(*)(const void*,intptr_t,const void*,intptr_t,const void*);
using GetProc=intptr_t(*)(const void*,intptr_t,void*,intptr_t,const void*);
unsigned seed=0,calls=0,deliveries=0;
CallbackRecord* cookie;
Words host;
DebugProc debug=nullptr;
SetProc set_blob=nullptr;
GetProc get_blob=nullptr;
const void* blob_user=nullptr;
bool blob_swap=false;
alignas(16) std::array<std::array<unsigned char,64>,8> objects{};
const char command[]="eglFixture",message[]="ordinary EGL debug";
constexpr int32_t kEglSuccess=0x3000;
constexpr uint32_t kEglError=0x3004;
constexpr intptr_t kNone=0x3038;
constexpr intptr_t kDebugError=0x33ba;
constexpr int32_t kMessageError=0x33ba;
constexpr uint32_t kEglTrue=1;
void RecordExpected(Words& w,std::initializer_list<uint64_t> args,uintptr_t result,unsigned id) {
  const size_t start=w.size();w.insert(w.end(),args);w.resize(start+8,0);w.insert(w.end(),{1,result,id});
}
void RecordActual(Words& w,uintptr_t result) {
  w.insert(w.end(),std::begin(cookie->args),std::end(cookie->args));w.insert(w.end(),{cookie->calls,result,cookie->function_id});
}
void FireDebug() {
  if(!debug)return;
  ++deliveries;*cookie={};
  debug(kEglError,command,kMessageError,cookie,objects[seed].data(),message);
  RecordActual(host,0);
}
int32_t FakeDebug(DebugProc cb,const intptr_t* attributes) {
  ++calls;debug=cb;
  host.insert(host.end(),{calls,cb!=nullptr,attributes!=nullptr});
  if(attributes) {
    for(unsigned i=0;i<3;++i){host.push_back(Bits(attributes[i]));if(attributes[i]==kNone)break;}
  }
  FireDebug();
  host.insert(host.end(),{deliveries,debug!=nullptr});
  return kEglSuccess;
}
intptr_t KeySize(){return seed?5:3;}
intptr_t ValueSize(){return seed?7:4;}
void FireBlob() {
  if(!set_blob||!get_blob||blob_user!=cookie)return;
  ++deliveries;
  *cookie={};
  set_blob(objects[0].data(),blob_swap?ValueSize():KeySize(),
           objects[1].data(),blob_swap?KeySize():ValueSize(),cookie);
  RecordActual(host,0);
  // A normal null-buffer size query has no output data to write. Return
  // the required byte count from the actual guest callback.
  *cookie={};cookie->result=static_cast<uint64_t>(ValueSize());
  auto ret=get_blob(objects[0].data(),KeySize(),nullptr,0,cookie);
  RecordActual(host,Bits(ret));
}
void FakeBlob(SetProc set,GetProc get,const void* user) {
  ++calls;set_blob=set;get_blob=get;blob_user=user;
  host.insert(host.end(),{calls,set!=nullptr,get!=nullptr,Bits(user)});
  FireBlob();
  host.insert(host.end(),{deliveries,set_blob!=nullptr,get_blob!=nullptr});
}
void CheckCallbacks(bool blob,const char* key,bool bad=false) {
  InitBerberis();ResetOrdinaryCallbacks(0);
  cookie=NewCallbackRecord<void>(0);ASSERT_NE(cookie,nullptr);
  auto dbg=MakeOrdinaryRecorder<3,void,uint32_t,const char*,int32_t,void*,void*,const char*>(0x701);
  auto gs=MakeOrdinaryRecorder<4,void,const void*,intptr_t,const void*,intptr_t,const void*>(0x702);
  auto gg=MakeOrdinaryRecorder<4,intptr_t,const void*,intptr_t,void*,intptr_t,const void*>(0x703);
  blob_swap=bad;
  for(seed=0;seed<2;++seed) {
    calls=deliveries=0;debug=nullptr;set_blob=nullptr;get_blob=nullptr;blob_user=nullptr;host.clear();*cookie={};
    const auto target=blob?Bits(&FakeBlob):Bits(&FakeDebug);
    auto lookup=Lookup(blob?"glBlobCacheCallbacksANGLE":"eglDebugMessageControlKHR",target,Route::EglAngle,0,false);
    Words expected_host,entries,expected_entries,returns,expected_returns,first;
    bool invoked=true;
    for(unsigned n=0;n<3;++n) {
      bool live=n<2;
      Frame frame;
      const intptr_t attrs[3]{kDebugError,static_cast<intptr_t>(seed?1:0),kNone};
      if(blob) {
        frame.Put(live?gs:kNullGuestAddr);frame.Put(live?gg:kNullGuestAddr);frame.Put(live?cookie:nullptr);
        expected_host.insert(expected_host.end(),{n+1,live,live,live?Bits(cookie):0});
        if(live) {
          RecordExpected(expected_host,{Bits(objects[0].data()),Bits(KeySize()),Bits(objects[1].data()),Bits(ValueSize()),Bits(cookie)},0,0x702);
          RecordExpected(expected_host,{Bits(objects[0].data()),Bits(KeySize()),0,0,Bits(cookie)},Bits(ValueSize()),0x703);
        }
        expected_host.insert(expected_host.end(),{live?n+1:2u,live,live});
      } else {
        frame.Put(live?dbg:kNullGuestAddr);frame.Put(attrs);
        expected_host.insert(expected_host.end(),{n+1,live,1,Bits(attrs[0]),Bits(attrs[1]),Bits(attrs[2])});
        if(live)RecordExpected(expected_host,{kEglError,Bits(command),Bits(kMessageError),Bits(cookie),Bits(objects[seed].data()),Bits(message)},0,0x701);
        expected_host.insert(expected_host.end(),{live?n+1:2u,live});
      }
      invoked=(lookup.pc==target&&frame.Invoke(lookup.pc))&&invoked;
      if(n==0)first=frame.entry;
      Append(entries,frame.entry);Append(expected_entries,Frame::ExpectedEntry());
      returns.push_back(blob?0:frame.Result<int32_t>());expected_returns.push_back(blob?0:kEglSuccess);
    }
    // Normal post-unregister dispatch opportunity, with no stale call.
    if(blob)FireBlob();else FireDebug();
    Words e{2,1,0,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    e.push_back(expected_host.size());Append(e,expected_host);Append(e,expected_entries);Append(e,expected_returns);
    e.insert(e.end(),{2,0});
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked};Append(a,first);a.push_back(0);
    a.push_back(host.size());Append(a,host);Append(a,entries);Append(a,returns);
    a.insert(a.end(),{deliveries,blob?(set_blob||get_blob):debug!=nullptr});
    Receipt(key,seed,e,a);
  }
  blob_swap=false;
}
::VkImage ImageHandle(){return reinterpret_cast<::VkImage>(objects[3+seed].data());}
void FillImage(::VkImageCreateInfo& x) {
  x={};x.sType=::VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO;x.imageType=::VK_IMAGE_TYPE_2D;
  x.format=seed?::VK_FORMAT_B8G8R8A8_UNORM : ::VK_FORMAT_R8G8B8A8_UNORM;
  x.extent={seed?8u:4u,seed?6u:3u,1};x.mipLevels=1;x.arrayLayers=1;
  x.samples=::VK_SAMPLE_COUNT_1_BIT;x.tiling=::VK_IMAGE_TILING_OPTIMAL;
  x.usage=::VK_IMAGE_USAGE_SAMPLED_BIT;x.sharingMode=::VK_SHARING_MODE_EXCLUSIVE;
  x.initialLayout=::VK_IMAGE_LAYOUT_UNDEFINED;
}
void ReadImage(const ::VkImageCreateInfo& x,Words& w) {
  w.insert(w.end(),{Bits(x.sType),x.pNext!=nullptr,Bits(x.flags),Bits(x.imageType),Bits(x.format),
    Bits(x.extent.width),Bits(x.extent.height),Bits(x.extent.depth),Bits(x.mipLevels),Bits(x.arrayLayers),
    Bits(x.samples),Bits(x.tiling),Bits(x.usage),Bits(x.sharingMode),Bits(x.queueFamilyIndexCount),
    x.pQueueFamilyIndices!=nullptr,Bits(x.initialLayout)});
}
uint32_t FakeExport(void* display,void* image,::VkImage* out,::VkImageCreateInfo* info) {
  ++calls;host={calls,Bits(display),Bits(image),out!=nullptr,info!=nullptr};
  if(out)*out=ImageHandle();if(info)FillImage(*info);
  return kEglTrue;
}
void* FakeNative(void* buffer) {
  ++calls;host={calls,Bits(buffer)};
  return objects[3+seed].data();
}
void CheckExportOrNative(bool native,const char* key) {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    host.clear();calls=0;
    void* a0=objects[seed].data(),*a1=objects[2].data();
    Block<::VkImage> out{};Block<::VkImageCreateInfo> info{};
    Frame frame;frame.Put(a0);
    if(!native){frame.Put(a1);frame.Put(&out.data[0]);frame.Put(&info.data[0]);}
    const auto target=native?Bits(&FakeNative):Bits(&FakeExport);
    auto lookup=Lookup(native?"eglGetNativeClientBufferANDROID":"eglExportVkImageANGLE",
                       target,native?Route::EglCore:Route::EglAngle,0,false);
    bool invoked=lookup.pc==target&&frame.Invoke(lookup.pc);
    Words want{1,Bits(a0)};if(!native)want.insert(want.end(),{Bits(a1),1,1});
    Words e{native?1u:2u,1,0,target,1};Append(e,Frame::ExpectedEntry());
    e.push_back(native?Bits(objects[3+seed].data()):kEglTrue);e.push_back(want.size());Append(e,want);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked};Append(a,frame.entry);
    a.push_back(native?frame.Result<void*>():frame.Result<uint32_t>());a.push_back(host.size());Append(a,host);
    if(!native) {
      ::VkImageCreateInfo expected{};FillImage(expected);
      e.push_back(Bits(ImageHandle()));a.push_back(Bits(out.data[0]));ReadImage(expected,e);ReadImage(info.data[0],a);
      Block<::VkImage> g0{};Block<::VkImageCreateInfo> g1{};
      g0.Guard(e);g1.Guard(e);out.Guard(a);info.Guard(a);
    }
    Receipt(key,seed,e,a);
  }
}
using GenericFn=void(*)();
uint32_t bind_calls=0;
Words binds;
void FakeBind(uint32_t target,uint32_t name){++bind_calls;binds={bind_calls,target,name};}
GenericFn FakeGetProc(const char* name) {
  ++calls;host={calls,name&&std::strcmp(name,"glBindTexture")==0};
  return host.back()?reinterpret_cast<GenericFn>(&FakeBind):nullptr;
}
void CheckProcLookup() {
  InitBerberis();
  for(seed=0;seed<2;++seed) {
    calls=bind_calls=0;host.clear();binds.clear();
    auto target=Bits(&FakeGetProc),callee=Bits(&FakeBind);
    auto lookup=Lookup("eglGetProcAddress",target,Route::EglCore,0,false);
    Frame get;get.Put("glBindTexture");bool entered=lookup.pc==target&&get.Invoke(lookup.pc);
    auto got=get.Result<void*>();
    Frame fn;fn.Put(0x0de1u);fn.Put(seed?17u:11u);
    bool called=got==callee&&fn.Invoke(got);
    Words want{1,1};Words all=host;Append(all,binds);want.insert(want.end(),{1,0x0de1,seed?17u:11u});
    Words e{1,1,0,target,1};Append(e,Frame::ExpectedEntry());e.push_back(callee);e.push_back(want.size());Append(e,want);
    Append(e,Frame::ExpectedEntry());e.push_back(1);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,entered};Append(a,get.entry);a.push_back(got);
    a.push_back(all.size());Append(a,all);Append(a,fn.entry);a.push_back(called);
    Receipt("proc:egl:eglGetProcAddress",seed,e,a);
  }
}
}
class DISABLED_DigitalisC10eglx:public TranslationTest {};
TEST_F(DISABLED_DigitalisC10eglx,debug_control){CheckCallbacks(false,"proc:egl:eglDebugMessageControlKHR");}
TEST_F(DISABLED_DigitalisC10eglx,blob_cache){CheckCallbacks(true,"proc:egl:glBlobCacheCallbacksANGLE");}
TEST_F(DISABLED_DigitalisC10eglx,negative_blob_swap){CheckCallbacks(true,"negative:c10_blob_swap",true);}
TEST_F(DISABLED_DigitalisC10eglx,export_image){CheckExportOrNative(false,"proc:egl:eglExportVkImageANGLE");}
TEST_F(DISABLED_DigitalisC10eglx,native_buffer){CheckExportOrNative(true,"proc:egl:eglGetNativeClientBufferANDROID");}
TEST_F(DISABLED_DigitalisC10eglx,proc_address){CheckProcLookup();}
} // namespace berberis::c10
