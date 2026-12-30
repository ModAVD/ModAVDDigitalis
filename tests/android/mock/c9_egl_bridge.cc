// SPDX-License-Identifier: Apache-2.0
// @UPSTREAM_EGL@
// @EXTRA_EGL@
#include "digitalis_ci_c9_proc_common.h"
namespace berberis::c9::proc {
namespace {
const char* wanted;
uintptr_t selected;
LookupResult observed;
EglGenericFn FakeLookup(const char* name) {
  ++observed.count;
  const bool same=name && std::strcmp(name,wanted)==0;
  observed.name_ok=observed.name_ok && same;
  return same?reinterpret_cast<EglGenericFn>(selected):nullptr;
}
}
LookupResult LookupProcedure(const char* name,uintptr_t target,Route route,uintptr_t handle) {
  EXPECT_TRUE(route==Route::EglCore || route==Route::EglAngle);
  EXPECT_EQ(handle,0u);
  wanted=name; selected=target; observed={};
  observed.name_ok=true;
  const auto& entry=kDigitalisLibEGLOverrides[0];
  EXPECT_STREQ(entry.name,"eglGetProcAddress");
  EXPECT_EQ(entry.marshal_and_call,DoDigitalisEglGetProcAddress);
  const ChainedTrampoline chain{DoCustomTrampolineWithThunk_eglGetProcAddress,
                                std::bit_cast<void*>(&FakeLookup)};
  Frame frame; frame.Put(name);
  entry.marshal_and_call(static_cast<HostCode>(&chain),&frame.state);
  observed.pc=frame.state.cpu.x[0];
  return observed;
}
}
