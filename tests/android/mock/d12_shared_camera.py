# SPDX-License-Identifier: Apache-2.0
"""Exercise the actual selected extra trampolines, not a HAL or a real camera."""
from custom_forwarding import one
from coverage import TABLE, array, cpp_text
from d12_camera import layout, CAP, LOGICAL
import json

SRC="digitalis_ci_d12_shared_camera.cc"
NAMES={"ACameraCaptureSessionShared_startStreaming": ("SharedStartStreamingSig",CAP+"V2"),
       "ACameraCaptureSessionShared_logicalCamera_startStreaming": ("SharedLogicalStartStreamingSig",LOGICAL+"V2")}
KEYS={"forward:libcamera2ndk:"+n for n in NAMES}
COMMON=r"""
template <int ID,typename F> struct D12Field;
template <int ID,typename... A> struct D12Field<ID,void(*)(A...)> {
 using Ptr=void(*)(A...);
 static Ptr Init(){ return reinterpret_cast<Ptr>(MakeOrdinaryRecorder<0,void,A...>(ID)); }
 static void Fire(Ptr actual,Ptr guest,void* context,CallbackWords& e,CallbackWords& a){
   auto want=WrapGuestFunction(GuestType(guest),"d12-shared-field");
   if(!want || actual!=want || context!=cb_records[0]) {ADD_FAILURE(); return;}
   *cb_records[0]={};
   FireOrdinaryCallback<0>(actual,0,context);
   CallbackWords ee,aa;
   AppendExpectedCallback<0,void,A...>(ee,0,ID); AppendActualCallback(aa,0);
   EXPECT_EQ(ee,aa);
   e.push_back(ee.back()); a.push_back(aa.back());
 }
};
int mode; unsigned nulls; CallbackWords ex,got;
"""
def source(api,bt):
    lib="libcamera2ndk"
    root=api/lib/"proxy"
    abi=json.loads((root/"api_arm64.json").read_text())
    text=(bt/"android_api/digitalis_extra_proxy/digitalis_extra_libcamera2ndk_trampolines.cc").read_text()
    table=array(cpp_text(api/lib/TABLE),"KnownTrampoline","kKnownTrampolines")
    extra=array(text,"KnownTrampoline","kDigitalisExtraLibcamera2ndkTrampolines")
    out=['#include "digitalis_ci_remaining_callback_common.h"',
         '#include "camera2ndk_shared_capture_callbacks.h"',"namespace berberis { namespace {",COMMON]
    for i,(name,(sig,group)) in enumerate(NAMES.items()):
        wrap="DoCustomTrampoline_"+name
        one(rf'\{{"{name}",\s*DoBadTrampoline,',table,name+" base")
        one(rf'\{{"{name}",\s*{wrap},\s*nullptr\}}',extra,name+" selected override")
        fields=layout(abi,group)
        out.append(one(rf"^using {sig}\s*=\s*int\([^;]+\);",text,sig))
        out.append(one(rf"^void {wrap}\([^{{}}]*\)\s*\{{.*?^\}}",text,wrap))
        out.append(f"{group} raw_{name}{{}};")
        out.append(f"""int F_{name}(ACameraCaptureSession* session, {group}* cb,int n,ANativeWindow** windows,int* sequence) {{
 ++cb_outer_calls; cb_outer_observed={{CallbackWord(session),unsigned(n),CallbackWord(windows),CallbackWord(sequence)}};
 if(!sequence || !windows || n!=1) {{ ADD_FAILURE(); return 17; }} *sequence=790+cb_vector;
 if(mode==2) {{ EXPECT_EQ(cb,nullptr); ++nulls; return 0; }}
 if(!cb || cb->context!=cb_records[0]) {{ ADD_FAILURE(); return 17; }}""")
        for j,k in enumerate(fields):
            out.append(f""" if(mode==1) EXPECT_EQ(cb->{k},nullptr);
 else D12Field<{0x4800+i*16+j},decltype(cb->{k})>::Fire(cb->{k},raw_{name}.{k},cb->context,ex,got);""")
        out.append(" if(mode==1) { ++nulls; } return 0; }")
        out.append(f"""TEST_F(DISABLED_DigitalisOrdinaryCallback,{name}) {{
 for(int v=0;v<2;++v) {{
  ResetOrdinaryCallbacks(v); ASSERT_NE(NewCallbackRecord<void>(0),nullptr); mode=0; nulls=0; ex.clear(); got.clear();
  {group} guest{{}}; guest.context=cb_records[0];""")
        for j,k in enumerate(fields):
            out.append(f"  guest.{k}=D12Field<{0x4800+i*16+j},decltype(guest.{k})>::Init();")
        out.append(f"""  raw_{name}=guest;
  auto* sess=CallbackValue<ACameraCaptureSession*>(0); auto* window=CallbackValue<ANativeWindow*>(1);
  int seq=-1;
  auto call=[&]({group}* cb) {{
   ThreadState s{{}}; s.cpu.x[0]=ToGuestAddr(sess); s.cpu.x[1]=ToGuestAddr(cb);
   s.cpu.x[2]=1; s.cpu.x[3]=ToGuestAddr(&window); s.cpu.x[4]=ToGuestAddr(&seq);
   {wrap}(AsHostCode(F_{name}),&s); return s.cpu.x[0]; }};
  auto rc=call(&guest); CallbackWords e{{1,CallbackWord(sess),1,CallbackWord(&window),CallbackWord(&seq),unsigned(790+v),0}};
  CallbackWords a{{cb_outer_calls}}; a.insert(a.end(),cb_outer_observed.begin(),cb_outer_observed.end());
  a.push_back(unsigned(seq)); a.push_back(rc); e.insert(e.end(),ex.begin(),ex.end()); a.insert(a.end(),got.begin(),got.end());
  ASSERT_EQ(ex.size(),{len(fields)}u); OrdinaryReceipt("forward:libcamera2ndk:{name}",e,a);
  mode=1; {group} empty{{}}; empty.context=cb_records[0]; EXPECT_EQ(call(&empty),0u); mode=2; EXPECT_EQ(call(nullptr),0u);
  ASSERT_EQ(nulls,2u); if(v==1) std::puts("D12_NULL {name} 1");
 }}
}}""")
    return "\n".join(out+["} }",""])
