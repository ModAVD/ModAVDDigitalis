// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_remaining_callback_common.h"

#include <functional>

namespace berberis {
namespace {
struct AImageReader {};
struct AHardwareBuffer {};
struct AMediaCodec {};
struct AMediaFormat {};
struct AMediaDataSource {};
using media_status_t = uint32_t;
using AImageReader_ImageCallback = void (*)(void*, AImageReader*);
using AImageReader_BufferRemovedCallback = void (*)(void*, AImageReader*, AHardwareBuffer*);
struct AImageReader_ImageListener {
  void* context;
  AImageReader_ImageCallback onImageAvailable;
};
struct AImageReader_BufferRemovedListener {
  void* context;
  AImageReader_BufferRemovedCallback onBufferRemoved;
};
struct AMediaCodecBufferInfo {
  int32_t offset;
  int32_t size;
  int64_t presentationTimeUs;
  uint32_t flags;
};
using AMediaCodecOnAsyncInputAvailable = void (*)(AMediaCodec*, void*, int32_t);
using AMediaCodecOnAsyncOutputAvailable = void (*)(AMediaCodec*, void*, int32_t, AMediaCodecBufferInfo*);
using AMediaCodecOnAsyncFormatChanged = void (*)(AMediaCodec*, void*, AMediaFormat*);
using AMediaCodecOnAsyncError = void (*)(AMediaCodec*, void*, media_status_t, int32_t, const char*);
struct AMediaCodecOnAsyncNotifyCallback {
  AMediaCodecOnAsyncInputAvailable onAsyncInputAvailable;
  AMediaCodecOnAsyncOutputAvailable onAsyncOutputAvailable;
  AMediaCodecOnAsyncFormatChanged onAsyncFormatChanged;
  AMediaCodecOnAsyncError onAsyncError;
};
using AMediaDataSourceClose = void (*)(void*);
using AMediaDataSourceGetSize = int64_t (*)(void*);
using AMediaDataSourceReadAt = int64_t (*)(void*, int64_t, void*, uint64_t);
static_assert(sizeof(AImageReader_ImageListener) == 16);
static_assert(sizeof(AImageReader_BufferRemovedListener) == 16);
static_assert(sizeof(AMediaCodecOnAsyncNotifyCallback) == 32);
static_assert(sizeof(AMediaCodecBufferInfo) == 24);
static_assert(offsetof(AMediaCodecBufferInfo, presentationTimeUs) == 8);
static_assert(offsetof(AMediaCodecBufferInfo, flags) == 16);

CallbackWords media_snapshots;
// Another thread may set the listener of a second reader while the host has not
// read the first one yet. The fake host makes that call itself, so the order is
// fixed, and then keeps the context it finds in the first listener.
std::function<void()> media_overlap;
bool media_in_overlap;
const void* media_overlap_context;
template <typename Listener>
bool MediaOverlap(const Listener* listener) {
  if (media_in_overlap) return true;
  if (!media_overlap) return false;
  media_in_overlap = true;
  media_overlap();
  media_in_overlap = false;
  media_overlap = nullptr;
  media_overlap_context = listener ? listener->context : nullptr;
  return true;
}
media_status_t AImageReader_setImageListener(AImageReader* reader, AImageReader_ImageListener* listener) {
  if (MediaOverlap(listener)) return 0;
  ++cb_outer_calls;
  if (!listener) {
    ADD_FAILURE() << "Missing ordinary image listener";
    return 0;
  }
  cb_outer_observed = {CallbackWord(reader), CallbackWord(listener->context), listener->onImageAvailable != nullptr};
  FireOrdinaryCallback<0>(listener->onImageAvailable, 0, listener->context);
  return CallbackResult<media_status_t>(6);
}
media_status_t AImageReader_setBufferRemovedListener(AImageReader* reader,
                                                     AImageReader_BufferRemovedListener* listener) {
  if (MediaOverlap(listener)) return 0;
  ++cb_outer_calls;
  if (!listener) {
    ADD_FAILURE() << "Missing ordinary buffer listener";
    return 0;
  }
  cb_outer_observed = {CallbackWord(reader), CallbackWord(listener->context), listener->onBufferRemoved != nullptr};
  FireOrdinaryCallback<0>(listener->onBufferRemoved, 0, listener->context);
  return CallbackResult<media_status_t>(6);
}
template <typename Callback>
void MediaFire(Callback cb, unsigned slot, void* context) {
  if (!cb_records[slot] || cb_records[slot] != context) {
    ADD_FAILURE() << "Wrong actual media userdata";
    return;
  }
  *cb_records[slot] = {};
  FireOrdinaryCallback<1>(cb, slot, context);
  AppendActualCallback(media_snapshots, slot);
}
media_status_t AMediaCodec_setAsyncNotifyCallback(AMediaCodec* codec,
                                                 AMediaCodecOnAsyncNotifyCallback cb, void* data) {
  ++cb_outer_calls;
  cb_outer_observed = {CallbackWord(codec), CallbackWord(data),
                       cb.onAsyncInputAvailable != nullptr, cb.onAsyncOutputAvailable != nullptr,
                       cb.onAsyncFormatChanged != nullptr, cb.onAsyncError != nullptr};
  MediaFire(cb.onAsyncInputAvailable, 0, data);
  MediaFire(cb.onAsyncOutputAvailable, 1, data);
  MediaFire(cb.onAsyncFormatChanged, 2, data);
  MediaFire(cb.onAsyncError, 3, data);
  return CallbackResult<media_status_t>(6);
}
void AMediaDataSource_setClose(AMediaDataSource* source, AMediaDataSourceClose cb) {
  ++cb_outer_calls;
  cb_outer_observed = {CallbackWord(source), cb != nullptr};
  FireOrdinaryCallback<0>(cb, 0, cb_records[0]);
}
void AMediaDataSource_setGetSize(AMediaDataSource* source, AMediaDataSourceGetSize cb) {
  ++cb_outer_calls;
  cb_outer_observed = {CallbackWord(source), cb != nullptr};
  FireOrdinaryCallback<0>(cb, 0, cb_records[0]);
}
void AMediaDataSource_setReadAt(AMediaDataSource* source, AMediaDataSourceReadAt cb) {
  ++cb_outer_calls;
  cb_outer_observed = {CallbackWord(source), cb != nullptr};
  FireOrdinaryCallback<0>(cb, 0, cb_records[0]);
}

// @MEDIA_WRAPPERS@

template <typename Listener>
void CheckMediaOverlap(void (*wrapper)(HostCode, ProcessState*), Listener first) {
  Listener second = first;
  second.context = CallbackValue<void*>(1);
  auto call = [wrapper](Listener* listener) {
    ThreadState state{};
    state.cpu.x[0] = CallbackWord(CallbackValue<void*>(0));
    state.cpu.x[1] = ToGuestAddr(listener);
    wrapper(nullptr, &state);
  };
  media_overlap_context = nullptr;
  media_overlap = [&call, &second] { call(&second); };
  call(&first);
  EXPECT_EQ(media_overlap_context, first.context);
}

enum class MediaCase { Image, Buffer, Async, Close, Size, Read };
void CheckMedia(const char* key, MediaCase kind) {
  const auto image = MakeOrdinaryRecorder<0, void, void*, AImageReader*>(0x101);
  const auto buffer = MakeOrdinaryRecorder<0, void, void*, AImageReader*, AHardwareBuffer*>(0x102);
  const auto input = MakeOrdinaryRecorder<1, void, AMediaCodec*, void*, int32_t>(0x103);
  const auto output = MakeOrdinaryRecorder<1, void, AMediaCodec*, void*, int32_t, AMediaCodecBufferInfo*>(0x104);
  const auto format = MakeOrdinaryRecorder<1, void, AMediaCodec*, void*, AMediaFormat*>(0x105);
  const auto err = MakeOrdinaryRecorder<1, void, AMediaCodec*, void*, media_status_t, int32_t, const char*>(0x106);
  const auto close = MakeOrdinaryRecorder<0, void, void*>(0x107);
  const auto size = MakeOrdinaryRecorder<0, int64_t, void*>(0x108);
  const auto read = MakeOrdinaryRecorder<0, int64_t, void*, int64_t, void*, uint64_t>(0x109);
  for (int v = 0; v < 2; ++v) {
    ResetOrdinaryCallbacks(v);
    media_snapshots.clear();
    ThreadState state{};
    const auto handle = CallbackValue<void*>(0);
    state.cpu.x[0] = CallbackWord(handle);
    if (kind == MediaCase::Size || kind == MediaCase::Read) {
      ASSERT_NE(NewCallbackRecord<int64_t>(0), nullptr);
    } else {
      ASSERT_NE(NewCallbackRecord<void>(0), nullptr);
    }
    const auto context = cb_records[0];
    const uint64_t ctx = CallbackWord(context);
    AImageReader_ImageListener image_listener{context, reinterpret_cast<AImageReader_ImageCallback>(image)};
    AImageReader_BufferRemovedListener buffer_listener{
        context, reinterpret_cast<AImageReader_BufferRemovedCallback>(buffer)};
    AMediaCodecOnAsyncNotifyCallback async{
        reinterpret_cast<AMediaCodecOnAsyncInputAvailable>(input),
        reinterpret_cast<AMediaCodecOnAsyncOutputAvailable>(output),
        reinterpret_cast<AMediaCodecOnAsyncFormatChanged>(format),
        reinterpret_cast<AMediaCodecOnAsyncError>(err)};
    CallbackWords expected{1, CallbackWord(handle)};
    bool result32 = false;
    switch (kind) {
      case MediaCase::Image:
        state.cpu.x[1] = ToGuestAddr(&image_listener);
        expected.insert(expected.end(), {ctx, 1});
        AppendExpectedCallback<0, void, void*, AImageReader*>(expected, 0, 0x101);
        DoCustomTrampoline_AImageReader_setImageListener(nullptr, &state);
        result32 = true;
        break;
      case MediaCase::Buffer:
        state.cpu.x[1] = ToGuestAddr(&buffer_listener);
        expected.insert(expected.end(), {ctx, 1});
        AppendExpectedCallback<0, void, void*, AImageReader*, AHardwareBuffer*>(expected, 0, 0x102);
        DoCustomTrampoline_AImageReader_setBufferRemovedListener(nullptr, &state);
        result32 = true;
        break;
      case MediaCase::Async:
        // AAPCS64 passes this 32-byte value by reference; its independent
        // four-pointer layout is also checked against the public metadata.
        state.cpu.x[1] = ToGuestAddr(&async);
        state.cpu.x[2] = ctx;
        expected.insert(expected.end(), {ctx, 1, 1, 1, 1});
        for (unsigned j = 1; j < 4; ++j) cb_records[j] = context;
        AppendExpectedCallback<1, void, AMediaCodec*, void*, int32_t>(expected, 0, 0x103);
        AppendExpectedCallback<1, void, AMediaCodec*, void*, int32_t, AMediaCodecBufferInfo*>(expected, 1, 0x104);
        AppendExpectedCallback<1, void, AMediaCodec*, void*, AMediaFormat*>(expected, 2, 0x105);
        AppendExpectedCallback<1, void, AMediaCodec*, void*, media_status_t, int32_t, const char*>(expected, 3, 0x106);
        DoCustomTrampoline_AMediaCodec_setAsyncNotifyCallback(nullptr, &state);
        result32 = true;
        break;
      case MediaCase::Close:
        state.cpu.x[1] = close;
        expected.push_back(1);
        AppendExpectedCallback<0, void, void*>(expected, 0, 0x107);
        DoCustomTrampoline_AMediaDataSource_setClose(nullptr, &state);
        break;
      case MediaCase::Size:
        state.cpu.x[1] = size;
        expected.push_back(1);
        AppendExpectedCallback<0, int64_t, void*>(expected, 0, 0x108);
        DoCustomTrampoline_AMediaDataSource_setGetSize(nullptr, &state);
        break;
      case MediaCase::Read:
        state.cpu.x[1] = read;
        expected.push_back(1);
        AppendExpectedCallback<0, int64_t, void*, int64_t, void*, uint64_t>(expected, 0, 0x109);
        DoCustomTrampoline_AMediaDataSource_setReadAt(nullptr, &state);
        break;
    }
    expected.push_back(result32 ? CallbackWord(CallbackResult<media_status_t>(6)) : 0);
    CallbackWords actual{cb_outer_calls};
    actual.insert(actual.end(), cb_outer_observed.begin(), cb_outer_observed.end());
    if (kind == MediaCase::Async)
      actual.insert(actual.end(), media_snapshots.begin(), media_snapshots.end());
    else
      AppendActualCallback(actual, 0);
    actual.push_back(result32 ? state.cpu.x[0] : 0);
    OrdinaryReceipt(key, expected, actual);
    if (kind == MediaCase::Image)
      CheckMediaOverlap(DoCustomTrampoline_AImageReader_setImageListener, image_listener);
    if (kind == MediaCase::Buffer)
      CheckMediaOverlap(DoCustomTrampoline_AImageReader_setBufferRemovedListener, buffer_listener);
  }
}
#define MEDIA_CASE(name, kind) \
  TEST_F(DISABLED_DigitalisOrdinaryCallback, name) { CheckMedia("forward:libmediandk:" #name, MediaCase::kind); }
MEDIA_CASE(AImageReader_setImageListener, Image)
MEDIA_CASE(AImageReader_setBufferRemovedListener, Buffer)
MEDIA_CASE(AMediaCodec_setAsyncNotifyCallback, Async)
MEDIA_CASE(AMediaDataSource_setClose, Close)
MEDIA_CASE(AMediaDataSource_setGetSize, Size)
MEDIA_CASE(AMediaDataSource_setReadAt, Read)
#undef MEDIA_CASE
} }  // namespace berberis
