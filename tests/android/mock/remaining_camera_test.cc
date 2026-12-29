// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_remaining_callback_common.h"
namespace berberis {
namespace {
struct ACameraManager {};
using camera_status_t = uint32_t;
using ACameraManager_AvailabilityCallback = void (*)(void*, const char*);
struct ACameraManager_AvailabilityCallbacks {
  void* context;
  ACameraManager_AvailabilityCallback onCameraAvailable;
  ACameraManager_AvailabilityCallback onCameraUnavailable;
};
static_assert(sizeof(ACameraManager_AvailabilityCallbacks) == 24);
static_assert(offsetof(ACameraManager_AvailabilityCallbacks, onCameraUnavailable) == 16);
ACameraManager_AvailabilityCallbacks saved_callbacks{};
ACameraManager* saved_manager;
CallbackWords camera_snapshots;
uint64_t camera_removed;
enum class CameraDispatch { Normal, Swap, Duplicate };
CameraDispatch camera_dispatch = CameraDispatch::Normal;
camera_status_t ACameraManager_registerAvailabilityCallback(
    ACameraManager* manager, const ACameraManager_AvailabilityCallbacks* cb) {
  ++cb_outer_calls;
  if (!cb || cb->context != cb_records[0]) {
    ADD_FAILURE() << "Missing ordinary camera context";
    return 0;
  }
  saved_manager = manager;
  saved_callbacks = *cb;
  cb_outer_observed = {CallbackWord(manager), CallbackWord(cb->context),
                       cb->onCameraAvailable != nullptr, cb->onCameraUnavailable != nullptr};
  // Negative controls alter only the fake host delivery order, not the
  // extracted product wrapper or the slot-specific expected receipt.
  const auto available = camera_dispatch == CameraDispatch::Swap
                             ? cb->onCameraUnavailable : cb->onCameraAvailable;
  const auto unavailable = camera_dispatch == CameraDispatch::Normal
                               ? cb->onCameraUnavailable : cb->onCameraAvailable;
  *cb_records[0] = {};
  FireOrdinaryCallback<0>(available, 0, cb->context);
  AppendActualCallback(camera_snapshots, 0);
  *cb_records[1] = {};
  FireOrdinaryCallback<0>(unavailable, 1, cb->context);
  AppendActualCallback(camera_snapshots, 1);
  return CallbackResult<camera_status_t>(6);
}
camera_status_t ACameraManager_unregisterAvailabilityCallback(
    ACameraManager* manager, const ACameraManager_AvailabilityCallbacks* cb) {
  ++camera_removed;
  if (!cb) {
    ADD_FAILURE() << "Missing ordinary availability callback";
    return 0;
  }
  camera_snapshots.insert(camera_snapshots.end(), {
      CallbackWord(manager), CallbackWord(cb->context),
      manager == saved_manager,
      cb->context == saved_callbacks.context,
      cb->onCameraAvailable == saved_callbacks.onCameraAvailable,
      cb->onCameraUnavailable == saved_callbacks.onCameraUnavailable});
  return CallbackResult<camera_status_t>(7);
}

// @CAMERA_WRAPPERS@

void CheckCameraAvailability(const char* key, bool remove, CameraDispatch dispatch = CameraDispatch::Normal) {
  camera_dispatch = dispatch;
  const auto available = MakeOrdinaryRecorder<0, void, void*, const char*>(0x201);
  const auto unavailable = MakeOrdinaryRecorder<0, void, void*, const char*>(0x202);
  for (int v = 0; v < 2; ++v) {
    ResetOrdinaryCallbacks(v);
    camera_snapshots.clear();
    camera_removed = 0;
    saved_callbacks = {};
    saved_manager = nullptr;
    ASSERT_NE(NewCallbackRecord<void>(0), nullptr);
    cb_records[1] = cb_records[0];
    ACameraManager_AvailabilityCallbacks guest{
        cb_records[0], reinterpret_cast<ACameraManager_AvailabilityCallback>(available),
        reinterpret_cast<ACameraManager_AvailabilityCallback>(unavailable)};
    auto* manager = CallbackValue<ACameraManager*>(0);
    CallbackWords expected{1, CallbackWord(manager), CallbackWord(guest.context), 1, 1};
    AppendExpectedCallback<0, void, void*, const char*>(expected, 0, 0x201);
    AppendExpectedCallback<0, void, void*, const char*>(expected, 1, 0x202);
    if (remove) {
      expected.insert(expected.end(), {CallbackWord(manager), CallbackWord(guest.context), 1, 1, 1, 1});
    }
    expected.push_back(CallbackWord(CallbackResult<camera_status_t>(6)));
    expected.push_back(remove ? 1 : 0);
    expected.push_back(remove ? CallbackWord(CallbackResult<camera_status_t>(7)) : 0);
    ThreadState state{};
    state.cpu.x[0] = CallbackWord(manager);
    state.cpu.x[1] = ToGuestAddr(&guest);
    // Exact normal typed primary binding of the explicit source thunk.
    const auto reg = /* @CAMERA_REGISTER_PRIMARY@ */;
    reg.func(AsHostCode(DoThunk_ACameraManager_registerAvailabilityCallback), &state);
    ThreadState unreg_state{};
    if (remove) {
      unreg_state.cpu.x[0] = CallbackWord(manager);
      unreg_state.cpu.x[1] = ToGuestAddr(&guest);
      const auto binding = /* @CAMERA_UNREGISTER_PRIMARY@ */;
      binding.func(AsHostCode(DoThunk_ACameraManager_unregisterAvailabilityCallback), &unreg_state);
    }
    CallbackWords actual{cb_outer_calls};
    actual.insert(actual.end(), cb_outer_observed.begin(), cb_outer_observed.end());
    actual.insert(actual.end(), camera_snapshots.begin(), camera_snapshots.end());
    actual.insert(actual.end(), {state.cpu.x[0], camera_removed, remove ? unreg_state.cpu.x[0] : 0});
    OrdinaryReceipt(key, expected, actual);
  }
}
TEST_F(DISABLED_DigitalisOrdinaryCallback, ACameraManager_registerAvailabilityCallback) {
  CheckCameraAvailability("forward:libcamera2ndk:ACameraManager_registerAvailabilityCallback", false);
}
TEST_F(DISABLED_DigitalisOrdinaryCallback, ACameraManager_unregisterAvailabilityCallback) {
  CheckCameraAvailability("forward:libcamera2ndk:ACameraManager_unregisterAvailabilityCallback", true);
}
// These two separate invocations must fail the exact value check. They
// deliberately deliver ordinary same-signature local callbacks to the wrong
// fake slots, retaining every other input and expected value.
TEST_F(DISABLED_DigitalisOrdinaryCallback, CameraIdentitySwapNegative) {
  CheckCameraAvailability("forward:libcamera2ndk:ACameraManager_registerAvailabilityCallback",
                          false, CameraDispatch::Swap);
}
TEST_F(DISABLED_DigitalisOrdinaryCallback, CameraIdentityDuplicateNegative) {
  CheckCameraAvailability("forward:libcamera2ndk:ACameraManager_registerAvailabilityCallback",
                          false, CameraDispatch::Duplicate);
}
} }  // namespace berberis
