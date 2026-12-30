# SPDX-License-Identifier: Apache-2.0
"""A benign ARM64 float-argument callback compiled from ordinary C on hosted CI."""
import re
import struct
import subprocess as sp
import tempfile
from pathlib import Path
from coverage import TABLE, array, cpp_text
from custom_forwarding import one
HERE=Path(__file__).resolve().parent
SRC="digitalis_ci_d12_thermal.cc"
NAMES=("AThermal_registerThermalHeadroomListener","AThermal_unregisterThermalHeadroomListener")
KEYS={"forward:libandroid:"+n for n in NAMES}
def source(api,top):
    tool=top/"prebuilts/clang/host/linux-x86/clang-r584948b/bin"
    with tempfile.TemporaryDirectory() as work:
        o=Path(work)/"row.o"; txt=Path(work)/"row.text"
        sp.run([str(tool/"clang"),"--target=aarch64-linux-gnu","-O2","-ffreestanding",
                "-fno-stack-protector","-fno-vectorize","-fno-slp-vectorize",
                "-c",str(HERE/"d12-thermal.c"),"-o",str(o)],check=True)
        sections=sp.check_output([str(tool/"llvm-readelf"),"-r",str(o)],text=True)
        if re.search(r"\.rela?\.text\b",sections): raise ValueError("Thermal recorder has external code references")
        sp.run([str(tool/"llvm-objcopy"),"-O","binary","--only-section=.text",str(o),str(txt)],check=True)
        raw=txt.read_bytes()
    if not raw or len(raw)>1024 or len(raw)%4: raise ValueError("Invalid compiled ARM64 record-only callback")
    return fixture(api,struct.unpack("<"+"I"*(len(raw)//4),raw))


def fixture(api, words):
    out=['#include "digitalis_ci_remaining_callback_common.h"',"namespace berberis { namespace {",
         "constexpr uint32_t thermal_code[]={"+",".join(hex(x) for x in words)+"};",r"""
using CB=void(*)(void*,float,float,int32_t,void*,uint64_t);
CB expected_thermal; bool null_mode; unsigned h;
int32_t ThermalHost(void* manager,CB cb,void* context) {
 ++h; cb_outer_observed={CallbackWord(manager),CallbackWord(context)};
 EXPECT_EQ(cb,expected_thermal);
 if(cb!=expected_thermal || context!=cb_records[0]) {ADD_FAILURE(); return -12;}
 if(null_mode){ EXPECT_EQ(cb,nullptr); return 0; }
 if(!cb){ ADD_FAILURE();return -12; }
 const float a=cb_vector?0.25f:1.0f,b=cb_vector?0.75f:0.5f;
 cb(context,a,b,cb_vector?7:3,cb_objects[3],2u);
 return 0;
}"""]
    expression="GetTrampolineFunc<auto(void*, auto(*)(void*, float, float, int32_t, void*, uint64_t) -> void, void*) -> int32_t>()"
    table=array(cpp_text(api/"libandroid"/TABLE),"KnownTrampoline","kKnownTrampolines")
    for n in NAMES:
        one(r'\{"'+n+r'",\s*'+re.escape(expression)+r',\s*reinterpret_cast<void\*>\(NULL\)\}',table,n)
        out.append(f"""
TEST_F(DISABLED_DigitalisOrdinaryCallback,{n}) {{
 for(int v=0;v<2;++v){{
  ResetOrdinaryCallbacks(v); ASSERT_NE(NewCallbackRecord<void>(0),nullptr);
  auto fn=MakeGuestExecRegion(thermal_code); expected_thermal=WrapGuestFunction(GuestType(reinterpret_cast<CB>(fn)),"thermal-record");
  ASSERT_NE(expected_thermal,nullptr); h=0; null_mode=false;
  auto call=[&](GuestAddr callback){{ThreadState state{{}}; state.cpu.x[0]=ToGuestAddr(cb_objects[0]);
   state.cpu.x[1]=callback; state.cpu.x[2]=ToGuestAddr(cb_records[0]); auto binding={expression};
   binding.func(AsHostCode(ThermalHost),&state); return state.cpu.x[0]; }};
  uint64_t rc=call(fn); CallbackWords e{{1,ToGuestAddr(cb_objects[0]),ToGuestAddr(cb_records[0]),ToGuestAddr(cb_records[0]),
      std::bit_cast<uint32_t>(v?0.25f:1.0f),std::bit_cast<uint32_t>(v?0.75f:0.5f),unsigned(v?7:3),
      ToGuestAddr(cb_objects[3]),2,0,0,1,0,0x5d12,0}};
  CallbackWords a{{h}}; a.insert(a.end(),cb_outer_observed.begin(),cb_outer_observed.end()); AppendActualCallback(a,0); a.push_back(rc);
  OrdinaryReceipt("forward:libandroid:{n}",e,a);
  null_mode=true;expected_thermal=nullptr; EXPECT_EQ(call(0),0u); ASSERT_EQ(h,2u);
  if(v==1) std::puts("D12_NULL {n} 1");
 }}
}}""")
    return "\n".join(out+["} }",""])
