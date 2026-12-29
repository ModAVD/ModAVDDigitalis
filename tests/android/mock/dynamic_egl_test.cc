// SPDX-License-Identifier: Apache-2.0
// Actual prepared ordinary EGL wrapper and actual Digitalis ANGLE chain.
// @UPSTREAM_EGL@
// @EXTRA_EGL@
#include "digitalis_ci_dynamic_common.h"

namespace berberis {
namespace {
int32_t dynamic_gl_out;
uint32_t FakeGlGetError() {
  ++dynamic_target_count;
  return dynamic_variant ? 0x0501u : 0u;
}
void FakeGlBindTexture(uint32_t target, uint32_t texture) {
  ++dynamic_target_count;
  dynamic_observed = {target, texture};
}
void FakeGlClearColor(float r, float g, float b, float a) {
  ++dynamic_target_count;
  dynamic_observed = {std::bit_cast<uint32_t>(r), std::bit_cast<uint32_t>(g),
                      std::bit_cast<uint32_t>(b), std::bit_cast<uint32_t>(a)};
}
void FakeGlGetIntegerv(uint32_t pname, void* out) {
  ++dynamic_target_count;
  dynamic_observed = {pname, DynamicWord(out)};
  *static_cast<int32_t*>(out) = dynamic_variant ? 4096 : 2048;
}
void FakeGlRequestExtension(const char* name) {
  ++dynamic_target_count;
  dynamic_observed = {std::strcmp(name, dynamic_variant ? "GL_ANGLE_multi_draw" :
                                                        "GL_ANGLE_polygon_mode") == 0};
}
EglGenericFn FakeEglLookup(const char* name) {
  ++dynamic_lookup_count;
  dynamic_lookup_name = name;
  if (!std::strcmp(name, "glGetError")) return reinterpret_cast<EglGenericFn>(FakeGlGetError);
  if (!std::strcmp(name, "glBindTexture")) return reinterpret_cast<EglGenericFn>(FakeGlBindTexture);
  if (!std::strcmp(name, "glClearColor")) return reinterpret_cast<EglGenericFn>(FakeGlClearColor);
  if (!std::strcmp(name, "glGetIntegerv")) return reinterpret_cast<EglGenericFn>(FakeGlGetIntegerv);
  if (!std::strcmp(name, "glRequestExtensionANGLE"))
    return reinterpret_cast<EglGenericFn>(FakeGlRequestExtension);
  return nullptr;
}

enum class DynamicEgl { Outer, Error, Bind, Color, GetInteger, Angle };
void RunEgl(const char* key, DynamicEgl selected) {
  InitBerberis();
  const auto& override_entry = kDigitalisLibEGLOverrides[0];
  ASSERT_STREQ(override_entry.name, "eglGetProcAddress");
  ASSERT_EQ(override_entry.marshal_and_call, DoDigitalisEglGetProcAddress);
  ASSERT_EQ(override_entry.thunk, nullptr);
  const ChainedTrampoline chain{DoCustomTrampolineWithThunk_eglGetProcAddress,
                                std::bit_cast<void*>(&FakeEglLookup)};
  for (int v = 0; v < 2; ++v) {
    ResetDynamic(v);
    DynamicEgl kind = selected == DynamicEgl::Outer
                          ? (v ? DynamicEgl::Angle : DynamicEgl::Bind) : selected;
    const char* name = nullptr;
    EglGenericFn fake = nullptr;
    DynamicWords args, fp, expected_values;
    uint64_t expected_result = 0;
    bool has_result = false, output = false;
    dynamic_gl_out = 0;
    switch (kind) {
      case DynamicEgl::Error:
        name = "glGetError";
        fake = reinterpret_cast<EglGenericFn>(FakeGlGetError);
        has_result = true;
        expected_result = v ? 0x0501 : 0;
        break;
      case DynamicEgl::Bind:
        name = "glBindTexture";
        fake = reinterpret_cast<EglGenericFn>(FakeGlBindTexture);
        args = {0x0de1, v ? 73ULL : 19ULL};
        expected_values = args;
        break;
      case DynamicEgl::Color:
        name = "glClearColor";
        fake = reinterpret_cast<EglGenericFn>(FakeGlClearColor);
        fp = v ? DynamicWords{0x3f800000, 0x3f000000, 0x3e800000, 0x3f800000}
               : DynamicWords{0x3e000000, 0x3ec00000, 0x3f400000, 0x3f000000};
        expected_values = fp;
        break;
      case DynamicEgl::GetInteger:
        name = "glGetIntegerv";
        fake = reinterpret_cast<EglGenericFn>(FakeGlGetIntegerv);
        args = {v ? 0x0d33ULL : 0x851cULL, DynamicWord(&dynamic_gl_out)};
        expected_values = args;
        output = true;
        break;
      case DynamicEgl::Angle:
        name = "glRequestExtensionANGLE";
        fake = reinterpret_cast<EglGenericFn>(FakeGlRequestExtension);
        args = {DynamicWord(v ? "GL_ANGLE_multi_draw" : "GL_ANGLE_polygon_mode")};
        expected_values = {1};
        break;
      case DynamicEgl::Outer:
        FAIL() << "Unresolved ordinary EGL scenario";
    }
    DynamicFrame lookup({DynamicWord(name)});
    override_entry.marshal_and_call(static_cast<HostCode>(&chain), &lookup.state);
    GuestAddr returned = lookup.state.cpu.x[0];
    const uint64_t expected_addr = DynamicWord(fake);
    DynamicFrame invoke(args, fp);
    const bool invoked = returned == expected_addr && invoke.Invoke(returned);
    DynamicWords expected{kind == DynamicEgl::Angle ? 2ULL : 1ULL, 1, expected_addr,
                          1, 1, expected_result, output ? (v ? 4096ULL : 2048ULL) : 0ULL};
    expected.insert(expected.end(), expected_values.begin(), expected_values.end());
    DynamicWords actual{dynamic_lookup_count, dynamic_lookup_name == name, returned,
                        dynamic_target_count, invoked, has_result ? invoke.state.cpu.x[0] : 0,
                        output ? static_cast<uint64_t>(dynamic_gl_out) : 0};
    actual.insert(actual.end(), dynamic_observed.begin(), dynamic_observed.end());
    invoke.AddInvokeEvidence(key, v, expected, actual);
    DynamicReceipt(key, v, expected, actual);
  }
}
#define EGL_CASE(name, key, scenario) \
  TEST(DISABLED_DigitalisDynamicEgl, name) { RunEgl(key, DynamicEgl::scenario); }
EGL_CASE(outer, "forward:libEGL:eglGetProcAddress", Outer)
EGL_CASE(glGetError, "proc:egl:glGetError", Error)
EGL_CASE(glBindTexture, "proc:egl:glBindTexture", Bind)
EGL_CASE(glClearColor, "proc:egl:glClearColor", Color)
EGL_CASE(glGetIntegerv, "proc:egl:glGetIntegerv", GetInteger)
EGL_CASE(glRequestExtensionANGLE, "proc:egl:glRequestExtensionANGLE", Angle)
#undef EGL_CASE
}  // namespace
}  // namespace berberis
