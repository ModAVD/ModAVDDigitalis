// SPDX-License-Identifier: Apache-2.0
// @GLES_SOURCE@
#include "digitalis_ci_c10_common.h"
#include "digitalis_ci_remaining_callback_common.h"
namespace berberis::c10::gles_special {
namespace {
CallbackRecord* cookie;
GLDEBUGPROCKHR active=nullptr;
const void* active_user=nullptr;
Words registrations,queries;
unsigned calls=0,query_calls=0,deliveries=0,seed=0;
const char text[]="ordinary KHR debug";
constexpr uint32_t kId0=17,kId1=23;
void Dispatch() {
  if(!active||active_user!=cookie)return;
  ++deliveries;
  *cookie={};
  active(GL_DEBUG_SOURCE_APPLICATION_KHR,GL_DEBUG_TYPE_OTHER_KHR,seed?kId1:kId0,
         GL_DEBUG_SEVERITY_LOW_KHR,seed?5:3,text,cookie);
  registrations.insert(registrations.end(),std::begin(cookie->args),std::end(cookie->args));
  registrations.insert(registrations.end(),{cookie->calls,0,cookie->function_id});
}
void ExpectedDelivery(Words& w) {
  w.insert(w.end(),{GL_DEBUG_SOURCE_APPLICATION_KHR,GL_DEBUG_TYPE_OTHER_KHR,
      seed?kId1:kId0,GL_DEBUG_SEVERITY_LOW_KHR,seed?5u:3u,Bits(text),
      Bits(cookie),0,1,0,0x601});
}
}
// Only the externally declared real driver functions are supplied by this
// local fake. The original custom trampoline source remains intact.
void HostRegister(GLDEBUGPROCKHR cb,const void* context) {
  ++calls;active=cb;active_user=context;
  registrations.insert(registrations.end(),{calls,cb!=nullptr,Bits(context)});
  Dispatch();
  registrations.insert(registrations.end(),{deliveries,active!=nullptr});
}
void HostQuery(GLenum pname,void** value) {
  ++query_calls;queries.insert(queries.end(),{query_calls,pname,value!=nullptr});
  if(!value)return;
  if(pname==GL_DEBUG_CALLBACK_FUNCTION_KHR)*value=reinterpret_cast<void*>(active);
  else if(pname==GL_DEBUG_CALLBACK_USER_PARAM_KHR)*value=const_cast<void*>(active_user);
  else *value=nullptr;
}
}  // namespace berberis::c10::gles_special

extern "C" void GL_APIENTRY glDebugMessageCallbackKHR(GLDEBUGPROCKHR cb,const void* context) {
  berberis::c10::gles_special::HostRegister(cb,context);
}
extern "C" void GL_APIENTRY glGetPointervKHR(GLenum pname,void** value) {
  berberis::c10::gles_special::HostQuery(pname,value);
}

namespace berberis::c10::gles_special {
namespace {
GuestAddr BindRegister() {
  auto target=Bits(&glDebugMessageCallbackKHR);
  WrapHostFunctionImpl(reinterpret_cast<void*>(target),DoCustomTrampoline_glDebugMessageCallbackKHR,
                       "glDebugMessageCallbackKHR");
  return static_cast<GuestAddr>(target);
}
GuestAddr BindQuery() {
  auto target=Bits(&glGetPointervKHR);
  WrapHostFunctionImpl(reinterpret_cast<void*>(target),DoCustomTrampoline_glGetPointervKHR,"glGetPointervKHR");
  return static_cast<GuestAddr>(target);
}
void Check(bool pointer_query,const char* key) {
  InitBerberis();ResetOrdinaryCallbacks(0);
  cookie=NewCallbackRecord<void>(0);ASSERT_NE(cookie,nullptr);
  auto callback=MakeOrdinaryRecorder<6,void,uint32_t,uint32_t,uint32_t,uint32_t,int32_t,
                                     const char*,const void*>(0x601);
  ASSERT_NE(callback,kNullGuestAddr);
  const auto reg=BindRegister(),query=BindQuery();
  for(seed=0;seed<2;++seed) {
    calls=query_calls=deliveries=0;active=nullptr;active_user=nullptr;
    registrations.clear();queries.clear();*cookie={};
    Words expected_host,expected_entries,actual_entries,expected_after,actual_after,first;
    bool invoked=true;
    for(unsigned n=0;n<3;++n) {
      const bool live=n<2;
      Frame rf;rf.Put(live?callback:kNullGuestAddr);rf.Put(live?cookie:nullptr);
      invoked=rf.Invoke(reg)&&invoked;Append(actual_entries,rf.entry);Append(expected_entries,Frame::ExpectedEntry());
      if(!pointer_query&&n==0)first=rf.entry;
      if(!pointer_query) {
        expected_host.insert(expected_host.end(),{n+1,live,live?Bits(cookie):0});
        if(live)ExpectedDelivery(expected_host);
        expected_host.insert(expected_host.end(),{live?n+1:2u,live});
      }
      if(pointer_query) {
        for(auto pname:{GL_DEBUG_CALLBACK_FUNCTION_KHR,GL_DEBUG_CALLBACK_USER_PARAM_KHR}) {
          Block<void*> out{};
          Frame q;q.Put(static_cast<uint32_t>(pname));q.Put(&out.data[0]);
          invoked=q.Invoke(query)&&invoked;
          if(n==0&&pname==GL_DEBUG_CALLBACK_FUNCTION_KHR)first=q.entry;
          Append(actual_entries,q.entry);Append(expected_entries,Frame::ExpectedEntry());
          const uint64_t expected_value=!live?0:pname==GL_DEBUG_CALLBACK_FUNCTION_KHR?callback:Bits(cookie);
          const unsigned ordinal=2*n+(pname==GL_DEBUG_CALLBACK_FUNCTION_KHR?1:2);
          expected_host.insert(expected_host.end(),{ordinal,static_cast<uint32_t>(pname),1});
          expected_after.push_back(expected_value);actual_after.push_back(Bits(out.data[0]));
          Block<void*> guard{};guard.Guard(expected_after);out.Guard(actual_after);
          expected_after.insert(expected_after.end(),{0,0});actual_after.insert(actual_after.end(),{Bits(out.data[1]),Bits(out.data[2])});
        }
      }
    }
    // Normal post-removal opportunity; no stale callback invocation.
    Dispatch();
    expected_after.insert(expected_after.end(),{2,0});actual_after.insert(actual_after.end(),{deliveries,active!=nullptr});
    const auto target=pointer_query?query:reg;
    const auto& host=pointer_query?queries:registrations;
    Words e{0,1,0,target,1};Append(e,Frame::ExpectedEntry());e.push_back(0);
    e.push_back(expected_host.size());Append(e,expected_host);Append(e,expected_entries);Append(e,expected_after);
    Words a{0,1,0,target,invoked};Append(a,first);a.push_back(0);
    a.push_back(host.size());Append(a,host);Append(a,actual_entries);Append(a,actual_after);
    Receipt(key,seed,e,a);
  }
}
}
class DISABLED_DigitalisC10@GROUP@:public TranslationTest {};
TEST_F(DISABLED_DigitalisC10@GROUP@,register_debug) {
  Check(false,"forward:@LIB@:glDebugMessageCallbackKHR");
}
TEST_F(DISABLED_DigitalisC10@GROUP@,query_debug) {
  Check(true,"forward:@LIB@:glGetPointervKHR");
}
} // namespace berberis::c10::gles_special
