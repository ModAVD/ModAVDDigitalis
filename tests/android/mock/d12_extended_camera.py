# SPDX-License-Identifier: Apache-2.0
"""The two extended camera availability registrations.

The structure has five callbacks. Three go through the real thunks and are
delivered like every other camera callback. For the two physical camera fields
the product's own conversion fills a structure whose bytes are known, and the
test only copies those fields as memory: each must be the wrapper of the
guest's callback, or empty when the guest has none. They are never called, and
never read from the structure that the thunk leaves on its stack.
"""
import json
import re
from coverage import TABLE, array, cpp_text
from custom_forwarding import one

LIB = "libcamera2ndk"
SRC = "digitalis_ci_d12_extended_camera.cc"
NAMES = ("ACameraManager_registerExtendedAvailabilityCallback",
         "ACameraManager_unregisterExtendedAvailabilityCallback")
KEYS = {f"forward:{LIB}:{name}" for name in NAMES}
LISTENER = "struct ACameraManager_AvailabilityListener"
EXTENDED = "struct ACameraManager_ExtendedAvailabilityListener"

COMMON = r"""
using camera_status_t = uint32_t;
struct ACameraManager;
using Available = void (*)(void*, const char*);
using Priorities = void (*)(void*);
using Physical = void (*)(void*, const char*, const char*);
struct ACameraManager_AvailabilityCallbacks {
  void* context;
  Available onCameraAvailable;
  Available onCameraUnavailable;
};
struct ACameraManager_ExtendedAvailabilityCallbacks {
  ACameraManager_AvailabilityCallbacks availabilityCallbacks;
  Priorities onCameraAccessPrioritiesChanged;
  Physical onPhysicalCameraAvailable;
  Physical onPhysicalCameraUnavailable;
  void* reserved[4];
};
using Extended = ACameraManager_ExtendedAvailabilityCallbacks;
static_assert(sizeof(Extended) == 80);
static_assert(offsetof(Extended, onCameraAccessPrioritiesChanged) == 24);
static_assert(offsetof(Extended, onPhysicalCameraAvailable) == 32);
static_assert(offsetof(Extended, onPhysicalCameraUnavailable) == 40);
static_assert(offsetof(Extended, reserved) == 48);

Extended guest_callbacks{};
bool without_callbacks;
CallbackWords delivered_expected, delivered_actual;

template <typename... A>
void Deliver(void (*actual)(A...), void (*guest)(A...), const void* context, uint16_t id) {
  if (!actual || actual != WrapGuestFunction(GuestType(guest), "d12-extended-camera") ||
      context != cb_records[0]) {
    ADD_FAILURE() << "Wrong availability callback or context";
    return;
  }
  *cb_records[0] = {};
  FireOrdinaryCallback<0>(actual, 0, context);
  CallbackWords want, seen;
  AppendExpectedCallback<0, void, A...>(want, 0, id);
  AppendActualCallback(seen, 0);
  EXPECT_EQ(want, seen);
  delivered_expected.push_back(want.back());
  delivered_actual.push_back(seen.back());
}

camera_status_t FakeCameraService(ACameraManager* manager, const Extended* cb, uint16_t id) {
  ++cb_outer_calls;
  cb_outer_observed = {CallbackWord(manager), cb != nullptr};
  if (!cb) return 73;
  const auto& base = cb->availabilityCallbacks;
  if (base.context != cb_records[0]) {
    ADD_FAILURE() << "Wrong availability context";
    return 0;
  }
  for (int i = 0; i < 4; ++i) EXPECT_EQ(cb->reserved[i], nullptr);
  if (without_callbacks) {
    EXPECT_EQ(base.onCameraAvailable, nullptr);
    EXPECT_EQ(base.onCameraUnavailable, nullptr);
    EXPECT_EQ(cb->onCameraAccessPrioritiesChanged, nullptr);
    return 73;
  }
  Deliver(base.onCameraAvailable, guest_callbacks.availabilityCallbacks.onCameraAvailable,
          base.context, id);
  Deliver(base.onCameraUnavailable, guest_callbacks.availabilityCallbacks.onCameraUnavailable,
          base.context, static_cast<uint16_t>(id + 1));
  Deliver(cb->onCameraAccessPrioritiesChanged, guest_callbacks.onCameraAccessPrioritiesChanged,
          base.context, static_cast<uint16_t>(id + 2));
  return 73;
}

// 1 for a field that wraps the guest's callback, or is empty when the guest has
// none, otherwise the field's own bits. The bits are only compared, never called.
uint64_t PhysicalField(const Extended& host, size_t offset, Physical guest) {
  uint64_t bits = 0;
  std::memcpy(&bits, reinterpret_cast<const char*>(&host) + offset, sizeof(bits));
  const uint64_t wrapped = CallbackWord(WrapGuestFunction(GuestType(guest), "d12-physical-camera"));
  return bits == wrapped ? 1 : bits;
}
"""

TEST = r"""
camera_status_t @NAME@(ACameraManager* manager, const Extended* cb) {
  return FakeCameraService(manager, cb, @ID@);
}
@THUNK@
TEST_F(DISABLED_DigitalisOrdinaryCallback, @NAME@) {
  for (int v = 0; v < 2; ++v) {
    ResetOrdinaryCallbacks(v);
    delivered_expected.clear();
    delivered_actual.clear();
    without_callbacks = false;
    ASSERT_NE(NewCallbackRecord<void>(0), nullptr);
    guest_callbacks = {};
    guest_callbacks.availabilityCallbacks.context = cb_records[0];
    guest_callbacks.availabilityCallbacks.onCameraAvailable =
        reinterpret_cast<Available>(MakeOrdinaryRecorder<0, void, void*, const char*>(@ID@));
    guest_callbacks.availabilityCallbacks.onCameraUnavailable =
        reinterpret_cast<Available>(MakeOrdinaryRecorder<0, void, void*, const char*>(@ID@ + 1));
    guest_callbacks.onCameraAccessPrioritiesChanged =
        reinterpret_cast<Priorities>(MakeOrdinaryRecorder<0, void, void*>(@ID@ + 2));
    guest_callbacks.onPhysicalCameraAvailable = reinterpret_cast<Physical>(
        MakeOrdinaryRecorder<0, void, void*, const char*, const char*>(@ID@ + 3));
    guest_callbacks.onPhysicalCameraUnavailable = reinterpret_cast<Physical>(
        MakeOrdinaryRecorder<0, void, void*, const char*, const char*>(@ID@ + 4));
    const auto binding = @BINDING@;
    auto* manager = CallbackValue<ACameraManager*>(0);
    auto call = [&](const Extended* cb) {
      ThreadState state{};
      state.cpu.x[0] = CallbackWord(manager);
      state.cpu.x[1] = ToGuestAddr(cb);
      binding.func(AsHostCode(DoThunk_@NAME@), &state);
      return state.cpu.x[0];
    };
    const uint64_t result = call(&guest_callbacks);
    CallbackWords expected{1, CallbackWord(manager), 1};
    CallbackWords actual{cb_outer_calls};
    actual.insert(actual.end(), cb_outer_observed.begin(), cb_outer_observed.end());
    ASSERT_EQ(delivered_expected.size(), 3u);
    expected.insert(expected.end(), delivered_expected.begin(), delivered_expected.end());
    actual.insert(actual.end(), delivered_actual.begin(), delivered_actual.end());
    expected.push_back(73);
    actual.push_back(result);
    Extended without{};
    without.availabilityCallbacks.context = cb_records[0];
    const Extended* inputs[] = {&guest_callbacks, &without};
    for (const Extended* input : inputs) {
      Extended host;
      std::memset(&host, v ? 0xa5 : 0x5a, sizeof(host));
      ASSERT_EQ(ToHostACameraManager_ExtendedAvailabilityCallbacks(input, &host), &host);
      expected.push_back(1);
      actual.push_back(PhysicalField(host, offsetof(Extended, onPhysicalCameraAvailable),
                                     input->onPhysicalCameraAvailable));
      expected.push_back(1);
      actual.push_back(PhysicalField(host, offsetof(Extended, onPhysicalCameraUnavailable),
                                     input->onPhysicalCameraUnavailable));
    }
    OrdinaryReceipt("@KEY@", expected, actual);
    without_callbacks = true;
    EXPECT_EQ(call(&without), 73u);
    EXPECT_EQ(call(nullptr), 73u);
    ASSERT_EQ(cb_outer_calls, 3u);
    EXPECT_EQ(cb_outer_observed[1], 0u);
    if (v == 1) std::puts("D12_NULL @NAME@ 1");
  }
}
"""


def verify_layout(abi):
    def fields(name, size):
        decl = abi["types"][name]
        if decl["kind"] != "struct" or decl["size"] != size:
            raise ValueError(f"Unexpected camera ABI: {name}")
        return [(f["name"], f["offset"], f["type"]) for f in decl["fields"]]

    def callback(name, extra):
        pointer = abi["types"][name]
        sig = abi["types"][pointer["pointee_type"]]
        if (pointer["kind"] != "pointer" or pointer["size"] != 64 or sig["kind"] != "function"
                or sig["return_type"] != "void" or sig["params"][0] != "void*"
                or len(sig["params"]) != 1 + extra
                or any(abi["types"][p]["kind"] != "pointer" for p in sig["params"][1:])):
            raise ValueError(f"Unexpected camera callback: {name}")

    base = fields(LISTENER, 192)
    if [f[:2] for f in base] != [("context", 0), ("onCameraAvailable", 64), ("onCameraUnavailable", 128)]:
        raise ValueError("Unexpected camera availability fields")
    callback(base[1][2], 1)
    callback(base[2][2], 1)
    extended = fields(EXTENDED, 640)
    if [f[:2] for f in extended] != [
            ("availabilityCallbacks", 0), ("onCameraAccessPrioritiesChanged", 192),
            ("onPhysicalCameraAvailable", 256), ("onPhysicalCameraUnavailable", 320), ("reserved", 384)]:
        raise ValueError("Unexpected extended camera availability fields")
    if extended[0][2] != LISTENER:
        raise ValueError("Unexpected extended camera base structure")
    callback(extended[1][2], 0)
    callback(extended[2][2], 2)
    callback(extended[3][2], 2)


def source(api, overrides):
    proxy = api / LIB / "proxy"
    verify_layout(json.loads((proxy / "api_arm64.json").read_text()))
    text = (proxy / "android_camera_trampolines.cc").read_text()
    table = array(cpp_text(api / LIB / TABLE), "KnownTrampoline", "kKnownTrampolines")
    out = ['#include "digitalis_ci_remaining_callback_common.h"', '#include "berberis/base/checks.h"',
           "namespace berberis { namespace {", COMMON]
    for struct in ("ACameraManager_AvailabilityCallbacks", "ACameraManager_ExtendedAvailabilityCallbacks"):
        out.append(one(rf"^{struct}\* ToHost{struct}\([^{{}}]*\)\s*\{{.*?^\}}", text, struct + " conversion"))
    for i, name in enumerate(NAMES):
        if name in overrides.get(LIB, set()):
            raise ValueError(f"Unexpected camera binding override: {name}")
        thunk = one(rf"^camera_status_t DoThunk_{name}\([^{{}}]*\)\s*\{{.*?^\}}", text, name + " thunk")
        binding = one(rf'^\s*\{{"{name}",\s*(GetTrampolineFunc<.*>\(\)),\s*'
                      rf'reinterpret_cast<void\*>\(DoThunk_{name}\)\}},', table, name + " registration", re.M)
        case = TEST
        for mark, value in (("@THUNK@", thunk), ("@BINDING@", binding), ("@NAME@", name),
                            ("@KEY@", f"forward:{LIB}:{name}"), ("@ID@", hex(0x3500 + i * 16))):
            case = case.replace(mark, value)
        out.append(case)
    return "\n".join(out + ["} }  // namespace berberis", ""])
