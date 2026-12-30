// SPDX-License-Identifier: Apache-2.0
// Normal synchronous GL debug callback registration/dispatch with owned data.
#include "digitalis_ci_c10_common.h"
#include "digitalis_ci_remaining_callback_common.h"
namespace berberis::c10 {
namespace {
using Debug=void(*)(uint32_t,uint32_t,uint32_t,uint32_t,int32_t,const char*,const void*);
CallbackRecord* cookie;
Debug active=nullptr;
const void* active_cookie=nullptr;
unsigned calls=0,dispatches=0,seed=0;
Words host;
bool swap_values=false;
constexpr uint32_t kSourceApplication=0x824a;
constexpr uint32_t kTypeOther=0x8251;
constexpr uint32_t kSeverityLow=0x9148;
const char message[]="ordinary fixture text";
uint32_t DebugId(){return seed?8:7;}
int32_t DebugLength(){return seed?4:3;}
void DispatchIfRegistered() {
  if(!active || active_cookie!=cookie)return;
  ++dispatches;*cookie={};
  // Both independent id/length combinations are valid for the owned
  // message. This negative changes the actual call, not the receipt.
  active(kSourceApplication,kTypeOther,swap_values?static_cast<uint32_t>(DebugLength()):DebugId(),
         kSeverityLow,swap_values?static_cast<int32_t>(DebugId()):DebugLength(),message,cookie);
  host.insert(host.end(),std::begin(cookie->args),std::end(cookie->args));
  host.insert(host.end(),{cookie->calls,0,cookie->function_id});
}
void FakeRegister(Debug cb,const void* user) {
  ++calls;
  active=cb;active_cookie=user;
  host.insert(host.end(),{calls,cb!=nullptr,Bits(user)});
  DispatchIfRegistered();
  host.push_back(dispatches);
  host.push_back(active!=nullptr);
}
void Check(const char* key,const char* name,bool direct,bool bad=false) {
  InitBerberis();
  ResetOrdinaryCallbacks(0);
  cookie=NewCallbackRecord<void>(0);ASSERT_NE(cookie,nullptr);
  auto pc=MakeOrdinaryRecorder<6,void,uint32_t,uint32_t,uint32_t,uint32_t,int32_t,
                                const char*,const void*>(0x401);
  auto cb=reinterpret_cast<Debug>(pc);
  ASSERT_NE(cb,nullptr);
  swap_values=bad;
  for(seed=0;seed<2;++seed) {
    calls=0;dispatches=0;active=nullptr;active_cookie=nullptr;host.clear();*cookie={};
    const auto target=Bits(&FakeRegister);
    auto lookup=Lookup(name,target,Route::EglCore,0,direct);
    // Register the same callback and owned context twice. Both real
    // normal deliveries must be recorded before the valid unregister.
    Words expected_host;
    bool invoked=true;
    Words actual_entries,expected_entries,first_entry;
    for(unsigned n=0;n<3;++n) {
      Frame frame;
      const bool registered=n<2;
      frame.Put(registered?cb:nullptr);frame.Put(registered?cookie:nullptr);
      invoked=(lookup.pc==target && frame.Invoke(lookup.pc)) && invoked;
      if(n==0)first_entry=frame.entry;Append(actual_entries,frame.entry);Append(expected_entries,Frame::ExpectedEntry());
      expected_host.insert(expected_host.end(),{n+1,registered,registered?Bits(cookie):0});
      if(registered) {
        expected_host.insert(expected_host.end(),{kSourceApplication,kTypeOther,DebugId(),kSeverityLow,
            static_cast<uint64_t>(DebugLength()),Bits(message),Bits(cookie),0,1,0,0x401});
      }
      expected_host.insert(expected_host.end(),{registered?n+1:2u,registered});
    }
    // A dispatch opportunity after normal unregister must do nothing.
    // Never call a previously removed callback or a stale address.
    DispatchIfRegistered();
    expected_host.insert(expected_host.end(),{2,0});
    host.insert(host.end(),{dispatches,active!=nullptr});
    Words e{direct?0ULL:1ULL,1,0,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    // Dynamic core lookup is one call; the verified direct row has no lookup call.
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked};
    Append(a,first_entry);a.push_back(0);
    e.push_back(expected_host.size());Append(e,expected_host);Append(e,expected_entries);
    a.push_back(host.size());Append(a,host);Append(a,actual_entries);
    Receipt(key,seed,e,a);
  }
  swap_values=false;
}

// GLDEBUGPROCAMD has no source argument: id, category, severity, length, message and
// user pointer. The product table describes this callback like the ordinary one, with
// seven arguments. The six that exist must still arrive in their places.
using DebugAmd=void(*)(uint32_t,uint32_t,uint32_t,int32_t,const char*,void*);
constexpr uint32_t kCategoryOtherAmd=0x9150;
DebugAmd active_amd=nullptr;
void DispatchAmdIfRegistered() {
  if(!active_amd || active_cookie!=cookie)return;
  ++dispatches;*cookie={};
  active_amd(DebugId(),kCategoryOtherAmd,kSeverityLow,DebugLength(),message,cookie);
  host.insert(host.end(),std::begin(cookie->args),std::end(cookie->args));
  host.insert(host.end(),{cookie->calls,cookie->function_id});
}
void FakeRegisterAmd(DebugAmd cb,void* user) {
  ++calls;
  active_amd=cb;active_cookie=user;
  host.insert(host.end(),{calls,cb!=nullptr,Bits(user)});
  DispatchAmdIfRegistered();
  host.insert(host.end(),{dispatches,active_amd!=nullptr});
}
void CheckAmd(const char* key,const char* name) {
  InitBerberis();
  ResetOrdinaryCallbacks(0);
  cookie=NewCallbackRecord<void>(0);ASSERT_NE(cookie,nullptr);
  auto cb=reinterpret_cast<DebugAmd>(
      MakeOrdinaryRecorder<5,void,uint32_t,uint32_t,uint32_t,int32_t,const char*,void*>(0x402));
  for(seed=0;seed<2;++seed) {
    calls=0;dispatches=0;active_amd=nullptr;active_cookie=nullptr;host.clear();*cookie={};
    const auto target=Bits(&FakeRegisterAmd);
    auto lookup=Lookup(name,target,Route::EglCore,0,false);
    Words expected_host,entries;
    bool invoked=lookup.pc==target;
    for(unsigned n=0;n<2;++n) {  // register, then remove
      Frame frame;
      frame.Put(n?nullptr:cb);frame.Put(n?nullptr:cookie);
      invoked=invoked && frame.Invoke(lookup.pc);
      Append(entries,frame.entry);
      expected_host.insert(expected_host.end(),{n+1,n==0,n?0:Bits(cookie)});
      if(n==0) {
        expected_host.insert(expected_host.end(),{DebugId(),kCategoryOtherAmd,kSeverityLow,
            static_cast<uint64_t>(DebugLength()),Bits(message),Bits(cookie),0,0,1,0x402});
      }
      expected_host.insert(expected_host.end(),{1,n==0});
    }
    DispatchAmdIfRegistered();
    expected_host.insert(expected_host.end(),{1,0});
    host.insert(host.end(),{dispatches,active_amd!=nullptr});
    Words e{1,1,0,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    Words a{lookup.count,lookup.name_ok,lookup.handle,lookup.pc,invoked};
    Append(a,Words(entries.begin(),entries.begin()+std::min<size_t>(entries.size(),4)));a.push_back(0);
    e.push_back(expected_host.size());Append(e,expected_host);
    Append(e,Frame::ExpectedEntry());Append(e,Frame::ExpectedEntry());
    a.push_back(host.size());Append(a,host);Append(a,entries);
    Receipt(key,seed,e,a);
  }
}
}
class DISABLED_DigitalisC10glcb:public TranslationTest {};
TEST_F(DISABLED_DigitalisC10glcb,gles2_debug) {Check("forward:libGLESv2:glDebugMessageCallback","glDebugMessageCallback",true);}
TEST_F(DISABLED_DigitalisC10glcb,gles3_debug) {Check("forward:libGLESv3:glDebugMessageCallback","glDebugMessageCallback",true);}
TEST_F(DISABLED_DigitalisC10glcb,proc_debug) {Check("proc:egl:glDebugMessageCallback","glDebugMessageCallback",false);}
TEST_F(DISABLED_DigitalisC10glcb,proc_debug_arb) {Check("proc:egl:glDebugMessageCallbackARB","glDebugMessageCallbackARB",false);}
TEST_F(DISABLED_DigitalisC10glcb,proc_debug_khr) {Check("proc:egl:glDebugMessageCallbackKHR","glDebugMessageCallbackKHR",false);}
TEST_F(DISABLED_DigitalisC10glcb,proc_debug_amd) {CheckAmd("proc:egl:glDebugMessageCallbackAMD","glDebugMessageCallbackAMD");}
TEST_F(DISABLED_DigitalisC10glcb,negative_debug_swap) {Check("negative:c10_debug_swap","glDebugMessageCallback",true,true);}
} // namespace berberis::c10
