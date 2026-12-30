# SPDX-License-Identifier: Apache-2.0
"""ABI-only stand-ins for process-global malloc controls. Never suspend the real
host allocator while GTest / guest translation / diagnostics are allocating."""
import re
from custom_forwarding import one
from coverage import TABLE,array,cpp_text
SRC="digitalis_ci_d12_heap.cc"
NAMES=("native_bridge_malloc_disable","native_bridge_malloc_enable","native_bridge_malloc_iterate")
CASES={"forward:libc:"+n:n for n in NAMES}
def source(api):
    root=api/"libc"/"proxy"; table=array(cpp_text(api/"libc"/TABLE),"KnownTrampoline","kKnownTrampolines")
    text=(root/"malloc_translation.cc").read_text()
    out=['#include "digitalis_ci_remaining_callback_common.h"',"namespace berberis { namespace {",
         "unsigned disable_calls,enable_calls; bool fake_paused;",
         "void D12Disable() { ++disable_calls; fake_paused=true; } void D12Enable() { ++enable_calls; fake_paused=false; }"]
    for i,n in enumerate(NAMES[:2]):
        sym=n.removeprefix("native_bridge_")
        expr=one(r'\{"'+n+r'",\s*(GetTrampolineFunc<auto\(void\) -> void>\(\)),\s*reinterpret_cast<void\*>\('+sym+r'\)\}',table,n)
        out.append(f"""TEST_F(DISABLED_DigitalisOrdinaryCallback,{n}) {{
 for(int v=0;v<2;++v){{
  ResetOrdinaryCallbacks(v); fake_paused={int(i)}; disable_calls=0; enable_calls=0;
  auto binding={expr}; ThreadState s{{}};
  for(int j=0;j<=v;++j) binding.func(AsHostCode({"D12Enable" if i else "D12Disable"}),&s);
  OrdinaryReceipt("forward:libc:{n}",{{unsigned({0 if i else 1})*(1u+v),unsigned({1 if i else 0})*(1u+v),{0 if i else 1}}},
                  {{disable_calls,enable_calls,fake_paused}});
 }}
}}""")
    name=NAMES[2]
    regex=r'\{"'+name+r'", (DoCustomTrampoline_native_bridge_malloc_iterate), reinterpret_cast<void\*>\(DoBadThunk\)\}'
    f=one(regex,table,name)
    body=one(rf"^void {f}\([^{{}}]*\)\s*\{{.*?^\}}",text,f)
    out+=[r"""
using Visit=void(*)(uintptr_t,size_t,void*);
alignas(64) unsigned char fixture_arena[128];
int malloc_iterate(uintptr_t base,size_t count,Visit visit,void* cookie){
 ++cb_outer_calls;
 cb_outer_observed={base,count,CallbackWord(cookie)};
 if(base!=reinterpret_cast<uintptr_t>(fixture_arena) || count!=sizeof(fixture_arena) || !visit || cookie!=cb_records[0]){
   ADD_FAILURE();return -1;
 }
 visit(base+16,static_cast<size_t>(cb_vector?24:32),cookie);
 return 0;
}
""",body,r"""
TEST_F(DISABLED_DigitalisOrdinaryCallback,native_bridge_malloc_iterate) {
 for(int v=0;v<2;++v){
  ResetOrdinaryCallbacks(v); ASSERT_NE(NewCallbackRecord<void>(0),nullptr);
  GuestAddr fn=MakeOrdinaryRecorder<2,void,uintptr_t,size_t,void*>(0x4618);
  ThreadState s{}; s.cpu.x[0]=ToGuestAddr(fixture_arena); s.cpu.x[1]=sizeof(fixture_arena);
  s.cpu.x[2]=fn; s.cpu.x[3]=ToGuestAddr(cb_records[0]);
  DoCustomTrampoline_native_bridge_malloc_iterate(nullptr,&s);
  CallbackWords e{1,ToGuestAddr(fixture_arena),sizeof(fixture_arena),ToGuestAddr(cb_records[0]),
      ToGuestAddr(fixture_arena)+16,unsigned(v?24:32),ToGuestAddr(cb_records[0]),0,0,0,0,0,1,0,0x4618,0};
  CallbackWords a{cb_outer_calls}; a.insert(a.end(),cb_outer_observed.begin(),cb_outer_observed.end());
  AppendActualCallback(a,0);a.push_back(s.cpu.x[0]); OrdinaryReceipt("forward:libc:native_bridge_malloc_iterate",e,a);
 }
}"""]
    return "\n".join(out+["} }",""])
