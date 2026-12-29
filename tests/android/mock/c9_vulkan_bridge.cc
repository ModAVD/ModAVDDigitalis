// SPDX-License-Identifier: Apache-2.0
// @UPSTREAM_VULKAN@
#include "digitalis_ci_c9_proc_common.h"
namespace berberis::c9::proc {
namespace {
const char* wanted;
uintptr_t selected;
LookupResult observed;
PFN_vkVoidFunction Lookup(uint64_t handle,const char* name) {
  ++observed.count;
  const bool same=name && std::strcmp(name,wanted)==0;
  observed.name_ok=observed.name_ok && same;
  observed.handle=handle;
  return same?reinterpret_cast<PFN_vkVoidFunction>(selected):nullptr;
}
PFN_vkVoidFunction FakeDevice(::VkDevice device,const char* name) {return Lookup(Bits(device),name);}
PFN_vkVoidFunction FakeInstance(::VkInstance instance,const char* name) {return Lookup(Bits(instance),name);}
}
LookupResult LookupProcedure(const char* name,uintptr_t target,Route route,uintptr_t handle) {
  EXPECT_TRUE(route==Route::Device || route==Route::Instance || route==Route::Global);
  wanted=name;selected=target;observed={};observed.name_ok=true;
  Frame frame;frame.Put(reinterpret_cast<void*>(handle));frame.Put(name);
  if(route==Route::Device)
    DoCustomTrampolineWithThunk_vkGetDeviceProcAddr(AsHostCode(FakeDevice),&frame.state);
  else DoCustomTrampolineWithThunk_vkGetInstanceProcAddr(AsHostCode(FakeInstance),&frame.state);
  observed.pc=frame.state.cpu.x[0];
  return observed;
}
}
