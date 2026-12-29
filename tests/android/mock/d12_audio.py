# SPDX-License-Identifier: Apache-2.0
"""Generate ordinary deterministic fake-table cases from the *current* product
trampolines and the pinned Wilhelm SLES/OMXAL interface headers."""
import re
from custom_forwarding import one
from coverage import TABLE, array, cpp_text
from pathlib import Path

HERE=Path(__file__).resolve().parent
SOURCES=("digitalis_ci_d12_sl.cc","digitalis_ci_d12_xa.cc")
REG={
    "SLAndroidSimpleBufferQueueItf": ("SLAndroidSimpleBufferQueueItf", "RegisterCallback", 1),
    "SLBufferQueueItf": ("SLBufferQueueItf", "RegisterCallback", 1),
    "SLObjectItf": ("SLObjectItf", "RegisterCallback", 1),
    "SLPlayItf": ("SLPlayItf", "RegisterCallback", 1),
    "SLPrefetchStatusItf": ("SLPrefetchStatusItf", "RegisterCallback", 1),
    "SLRecordItf": ("SLRecordItf", "RegisterCallback", 1),
    "XABufferQueue": ("XAAndroidBufferQueueItf", "RegisterCallback", 1),
    "XAObject": ("XAObjectItf", "RegisterCallback", 1),
    "XAPlay": ("XAPlayItf", "RegisterCallback", 1),
    "XAStreamInformation": ("XAStreamInformationItf", "RegisterStreamChangeCallback", 4),
}
PLAY_GET=("GetCallbackEventsMask","GetDuration","GetMarkerPosition","GetPlayState","GetPosition","GetPositionUpdatePeriod")
PLAY_SET=("SetCallbackEventsMask","SetMarkerPosition","SetPlayState","SetPositionUpdatePeriod")
PLAY=PLAY_GET+PLAY_SET+("ClearMarkerPosition",)
def lib(prefix):
    return "libOpenSLES" if prefix.startswith("SL") else "libOpenMAXAL"
def itf(prefix,method):
    return "itf:"+lib(prefix)+":"+prefix+"::"+method
CB={itf(p,m):p+"_"+m for p,(_,m,_) in REG.items()}
GET={itf(p,"GetInterface"):p+"_GetInterface" for p in ("SLObjectItf","XAObject")}
CREATE={"forward:libOpenSLES:slCreateEngine":"slCreateEngine",
        "forward:libOpenMAXAL:xaCreateEngine":"xaCreateEngine"}
ORD={itf(p,m):p+"_"+m for p in ("SLPlay","XAPlay") for m in PLAY}
ALL=CB|GET|CREATE|ORD
def verify_reg(text, p, m, custom=True):
    macro="REGISTER_CUSTOM_TRAMPOLINE" if custom else "REGISTER_TRAMPOLINE"
    one(rf"\b{macro}\(\s*{p},\s*{m}\s*\)\s*;", text, p+"::"+m)
def body(text,name,prefix="void"):
    return one(rf"^{prefix}\s+{name}\s*\([^{{}}]*\)\s*\{{.*?^\}}",text,name)
def callbacks(text,kind):
    out=[]
    for i,(p,(iface,m,k)) in enumerate(REG.items()):
        if lib(p)!=kind: continue
        verify_reg(text,p,m)
        name=p+"_"+m
        wrap="DoCustomTrampoline_"+name
        out.append(body(text,wrap))
        key=itf(p,m)
        out.append(f"""
TEST_F(DISABLED_DigitalisOrdinaryCallback, {name}) {{
  using F=decltype(std::declval<{iface}_>().{m});
  using T=D12Reg<{k},{0x4100+i},F>;
  for (int v=0;v<2;++v) {{
    D12Interface<{iface}> obj;
    obj.table.{m}=&T::Invoke; T::self=obj.self();
    ResetOrdinaryCallbacks(v); ASSERT_TRUE(T::CB::NewRecord());
    auto rec=T::CB::Recorder(); ASSERT_NE(rec,kNullGuestAddr);
    using C=decltype(T::expected_cb);
    T::expected_cb=WrapGuestFunction(GuestType(reinterpret_cast<C>(rec)),"owned-d12-register");
    ASSERT_NE(T::expected_cb,nullptr); T::hits=0; T::want_null=false; T::ex.clear(); T::got.clear();
    auto call=[&](GuestAddr fn) {{
      ThreadState state{{}}; state.cpu.x[0]=ToGuestAddr(obj.self()); state.cpu.x[1]=fn;
      state.cpu.x[2]=ToGuestAddr(cb_records[0]); {wrap}(AsHostCode(obj.table.{m}),&state);
      return state.cpu.x[0]; }};
    auto rc=call(rec);
    ASSERT_EQ(T::hits,1u); ASSERT_EQ(T::ex.size(),11u); ASSERT_EQ(T::got.size(),11u);
    T::ex.push_back(0); T::got.push_back(rc);
    OrdinaryReceipt("{key}",T::ex,T::got);
    T::want_null=true; T::expected_cb=nullptr; EXPECT_EQ(call(0),0u); ASSERT_EQ(T::hits,2u);
    if (v==1) std::puts("D12_NULL {name} 1");
  }}
}}""")
    return out

def ordinary(text,kind):
    p="SLPlay" if kind=="libOpenSLES" else "XAPlay"
    out=[]
    for i,m in enumerate(PLAY):
        verify_reg(text,p,m,False)
        key=itf(p,m); iface=p+"Itf"; name=p+"_"+m
        get=m in PLAY_GET; put=m in PLAY_SET
        # Both selected set vectors are valid enum states (paused, playing) or
        # valid individual mask bits for marker/head events. No time-based oracle.
        args=(f"{p[:2]}uint32* result" if get else f"{p[:2]}uint32 value" if put else "")
        sig=iface+" self"+(", "+args if args else "")
        h=f"{p[:2]}result D12_{name}({sig}) {{ ++cb_outer_calls; cb_outer_observed={{CallbackWord(self)}};"
        if get: h+=' cb_outer_observed.push_back(CallbackWord(result)); *result=uint32_t(2+cb_vector);'
        if p=='SLPlay' and m=='GetDuration': h+=' if(std::getenv("DIGITALIS_D12_BAD_DURATION")) ++*result;'
        if put: h+=' cb_outer_observed.push_back(value);'
        out.append(h+" return 0; }")
        out.append(f"""
TEST_F(DISABLED_DigitalisOrdinaryCallback,{name}) {{
 for (int v=0; v<2; ++v) {{
  ResetOrdinaryCallbacks(v); D12Interface<{iface}> obj; obj.table.{m}=&D12_{name};
  ThreadState state{{}}; state.cpu.x[0]=ToGuestAddr(obj.self()); CallbackWords e{{1,state.cpu.x[0]}};
""")
        if get: out.append("  uint32_t dest=~0u; state.cpu.x[1]=ToGuestAddr(&dest); e.push_back(state.cpu.x[1]);")
        if put: out.append("  state.cpu.x[1]=2u+v; e.push_back(state.cpu.x[1]);")
        out.append(f"  auto bind=GetTrampolineFunc<decltype(obj.table.{m})>(); bind.func(AsHostCode(obj.table.{m}),&state);")
        out.append("  CallbackWords a{cb_outer_calls}; a.insert(a.end(),cb_outer_observed.begin(),cb_outer_observed.end());")
        if get: out.append("  a.push_back(dest); e.push_back(2u+v);")
        out.append(f'  a.push_back(state.cpu.x[0]); e.push_back(0); OrdinaryReceipt("{key}",e,a);\n }}\n}}')
    return out

def entrypoints(t, table, kind):
    sl=kind=="libOpenSLES"
    p="SL" if sl else "XA"
    o=p+"ObjectItf" if sl else "XAObject"
    wrap="DoCustomTrampoline_"+o+"_GetInterface"
    get=body(t,wrap)
    verify_reg(t,o,"GetInterface")
    make=p.lower()+"CreateEngine"
    key="forward:"+kind+":"+make
    if sl:
        one(r'\{"slCreateEngine", DoCustomTrampoline_slCreateEngine, reinterpret_cast<void\*>\(DoBadThunk\)\}',table,make)
        create=body(t,"DoCustomTrampoline_slCreateEngine")
    else:
        bind=one(r'\{"xaCreateEngine", (GetTrampolineFunc<.*>\(\)), reinterpret_cast<void\*>\(DoThunk_xaCreateEngine\)\}',table,make,re.M)
        create=body(t,"DoThunk_xaCreateEngine","uint32_t")
    out=[f"""
D12Interface<{p}ObjectItf> myObject;
D12Interface<{p}EngineItf> myEngine;
D12Interface<{p}PlayItf> myPlay;
unsigned d12_method_calls, d12_selected;
bool d12_fail;
uintptr_t d12_table_seen;
using IdRecord=std::remove_cv_t<std::remove_pointer_t<{p}InterfaceID>>;
IdRecord d12_ids[128]{{}};
"""]
    if not sl:
        # Keep the entire published selector, including unselected branches.
        # Unique per-selector owned interface IDs avoid linkage to libOpenMAXAL.
        selectors=sorted(set(re.findall(r"\bXA_IID_[A-Z0-9_]+\b",get)))
        if not {"XA_IID_ENGINE","XA_IID_PLAY"} <= set(selectors) or len(selectors)>=128:
            raise ValueError("Unexpected XA selector inventory")
        for i,k in enumerate(selectors):
            out.append(f'#define {k} (&d12_ids[{i+3}])')
        aliases=sorted(set(re.findall(r"\bGuest_(XA\w+)\b", get+" "+create)))
        for k in aliases: out.append(f"using Guest_{k}={k};")
        for it in sorted(set(re.findall(r"Register(XA\w+Itf)Methods\(\s*\*static_cast<",get))):
            token=1 if it=="XAEngineItf" else 2 if it=="XAPlayItf" else 3
            out.append(f"void Register{it}Methods({it} value) {{ ++d12_method_calls; d12_table_seen=CallbackWord(value); d12_selected={token}; }}")
    else:
        out.append("""#define SL_IID_ENGINE (&d12_ids[1])
#define SL_IID_PLAY (&d12_ids[2])
void RegisterMethodsById(SLInterfaceID iid, void* dest) {
 ++d12_method_calls;
 if (iid==SL_IID_ENGINE) {d12_selected=1; d12_table_seen=CallbackWord(*static_cast<SLEngineItf*>(dest));}
 else if (iid==SL_IID_PLAY) {d12_selected=2; d12_table_seen=CallbackWord(*static_cast<SLPlayItf*>(dest));}
 else ADD_FAILURE();
}""")
    out.append(f"""void Register{p}ObjectItfMethods({p}ObjectItf value) {{
 ++d12_method_calls; d12_table_seen=CallbackWord(value); d12_selected=4;
}}
{p}result CollectGet({p}ObjectItf self, {p}InterfaceID iid, void* dest) {{
 ++cb_outer_calls; cb_outer_observed={{CallbackWord(self),CallbackWord(iid),CallbackWord(dest)}};
 if (!dest || self!=myObject.self()) {{ ADD_FAILURE(); return 2; }}
 if (d12_fail) {{ *static_cast<void**>(dest)=nullptr; return 12; }}
 if (iid=={p}_IID_ENGINE) *static_cast<{p}EngineItf*>(dest)=myEngine.self();
 else if (iid=={p}_IID_PLAY) *static_cast<{p}PlayItf*>(dest)=myPlay.self();
 else {{ ADD_FAILURE(); return 2; }}
 return 0;
}}""")
    out.append(get)
    out.append(f"""
TEST_F(DISABLED_DigitalisOrdinaryCallback,{o}_GetInterface) {{
 for (int v=0; v<2; ++v) {{
  ResetOrdinaryCallbacks(v); d12_method_calls=0; d12_selected=0; d12_table_seen=0;
  myObject.table.GetInterface=&CollectGet; {p}EngineItf engine=nullptr; {p}PlayItf play=nullptr;
  {p}InterfaceID iid=v?{p}_IID_PLAY:{p}_IID_ENGINE;
  void* dest=v?static_cast<void*>(&play):static_cast<void*>(&engine);
  ThreadState state{{}}; state.cpu.x[0]=ToGuestAddr(myObject.self()); state.cpu.x[1]=ToGuestAddr(iid); state.cpu.x[2]=ToGuestAddr(dest);
  auto target=v?CallbackWord(myPlay.self()):CallbackWord(myEngine.self());
  CallbackWords e{{1,state.cpu.x[0],state.cpu.x[1],state.cpu.x[2],0,target,1,unsigned(v+1),target}};
  {wrap}(AsHostCode(myObject.table.GetInterface),&state);
  CallbackWords a{{cb_outer_calls}}; a.insert(a.end(),cb_outer_observed.begin(),cb_outer_observed.end());
  a.insert(a.end(),{{state.cpu.x[0],v?CallbackWord(play):CallbackWord(engine),d12_method_calls,d12_selected,d12_table_seen}});
  OrdinaryReceipt("{itf(o,'GetInterface')}",e,a);
  // The host clears the output when it fails. There is nothing to register then.
  d12_fail=true; state.cpu.x[0]=ToGuestAddr(myObject.self());
  {wrap}(AsHostCode(myObject.table.GetInterface),&state);
  d12_fail=false; EXPECT_EQ(state.cpu.x[0],12u); EXPECT_EQ(d12_method_calls,1u);
 }}
}}""")
    out.append(f"""{p}result D12_make({p}ObjectItf* dst,{p}uint32 nopt,const {p}EngineOption* opts,
                                      {p}uint32 nids,const {p}InterfaceID* ids,const {p}boolean* required) {{
 ++cb_outer_calls;
 cb_outer_observed={{CallbackWord(dst),nopt,CallbackWord(opts),nids,CallbackWord(ids),CallbackWord(required)}};
 if (!dst || nopt!=1 || !opts || nids!=1 || !ids || !required) {{ ADD_FAILURE(); return 2; }}
 if (d12_fail) {{ *dst=nullptr; return 12; }}
 cb_outer_observed.insert(cb_outer_observed.end(),{{opts[0].feature,opts[0].data,CallbackWord(ids[0]),required[0]}});
 *dst=myObject.self(); return 0;
}}
static_assert(std::is_same_v<decltype(D12_make), decltype(::{make})>);
#define {make} D12_make
{create}
#undef {make}
TEST_F(DISABLED_DigitalisOrdinaryCallback,{make}) {{
 for (int v=0;v<2;++v) {{
  ResetOrdinaryCallbacks(v); d12_method_calls=0; d12_selected=0; d12_table_seen=0;
  {p}ObjectItf created=nullptr; {p}EngineOption opt{{{p}_ENGINEOPTION_THREADSAFE,unsigned(v)}};
  {p}InterfaceID requested=v?{p}_IID_PLAY:{p}_IID_ENGINE; {p}boolean required=unsigned(v);
  ThreadState state{{}};
  state.cpu.x[0]=ToGuestAddr(&created); state.cpu.x[1]=1; state.cpu.x[2]=ToGuestAddr(&opt);
  state.cpu.x[3]=1; state.cpu.x[4]=ToGuestAddr(&requested); state.cpu.x[5]=ToGuestAddr(&required);
  CallbackWords e{{1,state.cpu.x[0],1,state.cpu.x[2],1,state.cpu.x[4],state.cpu.x[5],
    opt.feature,opt.data,CallbackWord(requested),required,0,CallbackWord(myObject.self()),1,4,CallbackWord(myObject.self())}};
""")
    if sl: call="DoCustomTrampoline_slCreateEngine(AsHostCode(&D12_make),&state);"
    else:
        out.append(f"  auto binding={bind};")
        call="binding.func(AsHostCode(DoThunk_xaCreateEngine),&state);"
    out.append("  "+call)
    out.append(f"""  CallbackWords a{{cb_outer_calls}}; a.insert(a.end(),cb_outer_observed.begin(),cb_outer_observed.end());
  a.insert(a.end(),{{state.cpu.x[0],CallbackWord(created),d12_method_calls,d12_selected,d12_table_seen}});
  OrdinaryReceipt("{key}",e,a);
  // The host clears the output when it fails. There is nothing to register then.
  d12_fail=true; state.cpu.x[0]=ToGuestAddr(&created);
  {call}
  d12_fail=false; EXPECT_EQ(state.cpu.x[0],12u); EXPECT_EQ(d12_method_calls,1u);
 }}
}}""")
    return out

def sources(api):
    result={}
    for sl,name in zip((True,False),SOURCES):
        p="SL" if sl else "XA"
        kind=lib(p)
        root=api/kind/"proxy"
        t=(root/("sles_trampolines.cc" if sl else "maxal_translation.cc")).read_text()
        table=array(cpp_text(api/kind/TABLE),"KnownTrampoline","kKnownTrampolines")
        dirname="SLES" if sl else "OMXAL"
        hdr="OpenSLES" if sl else "OpenMAXAL"
        result[name]="\n".join(['#include "digitalis_ci_remaining_callback_common.h"',
            '#include "berberis/base/logging.h"', f'#include <{dirname}/{hdr}.h>',
            f'#include <{dirname}/{hdr}_Android.h>',"namespace berberis { namespace {",
            (HERE/"d12_audio_common.inc").read_text(),*callbacks(t,kind),*ordinary(t,kind),
            *entrypoints(t,table,kind),"} }",""])
    return result
