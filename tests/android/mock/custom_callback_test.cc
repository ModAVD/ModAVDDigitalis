// SPDX-License-Identifier: Apache-2.0
// Test-only ordinary libandroid callback transport through the actual wrapper.
// Opaque handles here are local stand-ins; no platform services are invoked.
#include <bit>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <sstream>
#include <vector>
#include <sys/mman.h>
#include "gtest/gtest.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_params.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/kernel_api/sys_mman_emulation.h"
#include "berberis/test_utils/guest_exec_region.h"
#include "berberis/test_utils/translation_test.h"

namespace berberis {
namespace {
static_assert(sizeof(long) == 8);
struct AChoreographer {};
struct ALooper {};
struct AInputQueue {};
struct ASensorManager {};
struct ASensorEventQueue {};
struct AStorageManager {};
using AChoreographer_frameCallback = void (*)(long, void*);
using AStorageManager_obbCallbackFunc = void (*)(const char*, int, void*);

// Exact public argument types (independently checked from api_arm64.json).
// The original helper declares ALooper_callbackFunc in this namespace.
// @LOOPER_HELPER@

uint64_t Word(const void* ptr) { return reinterpret_cast<uintptr_t>(ptr); }
uint64_t Word(int32_t value) { return static_cast<uint32_t>(value); }
uint64_t SignedCallbackWord(int32_t value) { return static_cast<uint64_t>(static_cast<int64_t>(value)); }
constexpr int32_t kNegativeLooperArgument = -0x61234567;
constexpr int32_t kNegativeStorageStatus = -0x71234567;
std::string Hex(const std::vector<uint64_t>& words) {
  std::ostringstream result;
  for (auto v : words) result << std::hex << v << ',';
  return result.str();
}
AChoreographer choreographer;
ALooper looper;
AInputQueue queue;
ASensorManager sensor;
ASensorEventQueue sensor_queue;
AStorageManager storage;
const char filename[] = "fixture-volume.obb";
const char key_text[] = "fixture-key";
const char callback_name[] = "fixture-volume-ready";
uint64_t* expected_cookie = nullptr;
int variant = 0;
uint64_t calls = 0, callback_return = 0, strings_match = 1;
std::vector<uint64_t> host_args;

void Record(std::initializer_list<uint64_t> args) {
  ++calls;
  host_args.assign(args);
  host_args.resize(6);
}
void DeliverFrame(AChoreographer_frameCallback callback, void* data) {
  if (callback != nullptr && data == expected_cookie) {
    callback(variant == 0 ? 1234567890123L : 2345678901234L, data);
  }
}
void DeliverLooper(ALooper_callbackFunc callback, void* data) {
  if (callback != nullptr && data == expected_cookie) {
    callback_return = Word(callback(variant == 0 ? 9 : kNegativeLooperArgument,
                                    variant == 0 ? 8 : kNegativeLooperArgument, data));
  }
}
void DeliverStorage(AStorageManager_obbCallbackFunc callback, void* data) {
  if (callback != nullptr && data == expected_cookie) {
    callback(callback_name, variant == 0 ? 1 : kNegativeStorageStatus, data);
  }
}

// Fake targets are declared before the extracted, unmodified wrappers.
void AChoreographer_postFrameCallback(AChoreographer* h, AChoreographer_frameCallback cb,
                                      void* data) {
  Record({Word(h), cb != nullptr, Word(data)});
  DeliverFrame(cb, data);
}
void AChoreographer_postFrameCallbackDelayed(AChoreographer* h, AChoreographer_frameCallback cb,
                                             void* data, long delay) {
  Record({Word(h), cb != nullptr, Word(data), static_cast<uint64_t>(delay)});
  DeliverFrame(cb, data);
}
int ALooper_addFd(ALooper* h, int fd, int ident, int events, ALooper_callbackFunc cb, void* data) {
  Record({Word(h), Word(fd), Word(ident), Word(events), cb != nullptr, Word(data)});
  DeliverLooper(cb, data);
  return variant == 1 ? -1 : 1;
}
void AInputQueue_attachLooper(AInputQueue* q, ALooper* h, int ident, ALooper_callbackFunc cb,
                              void* data) {
  Record({Word(q), Word(h), Word(ident), cb != nullptr, Word(data)});
  DeliverLooper(cb, data);
}
ASensorEventQueue* ASensorManager_createEventQueue(ASensorManager* mgr, ALooper* h, int ident,
                                                   ALooper_callbackFunc cb, void* data) {
  Record({Word(mgr), Word(h), Word(ident), cb != nullptr, Word(data)});
  DeliverLooper(cb, data);
  return variant == 1 ? nullptr : &sensor_queue;
}
void AStorageManager_mountObb(AStorageManager* h, const char* name, const char* key,
                              AStorageManager_obbCallbackFunc cb, void* data) {
  Record({Word(h), Word(name), Word(key), cb != nullptr, Word(data)});
  strings_match = name == filename && key == key_text &&
                  std::strcmp(name, "fixture-volume.obb") == 0 &&
                  std::strcmp(key, "fixture-key") == 0;
  DeliverStorage(cb, data);
}
void AStorageManager_unmountObb(AStorageManager* h, const char* name, int force,
                                AStorageManager_obbCallbackFunc cb, void* data) {
  Record({Word(h), Word(name), Word(force), cb != nullptr, Word(data)});
  strings_match = name == filename && std::strcmp(name, "fixture-volume.obb") == 0;
  DeliverStorage(cb, data);
}

// @CALLBACK_WRAPPERS@

enum class Case { Frame, Delayed, Looper, Input, Sensor, Mount, Unmount };

class DISABLED_DigitalisCallbackForward : public TranslationTest {
 protected:
  void Check(Case type, const char* entry) {
    const bool frame = type == Case::Frame || type == Case::Delayed;
    const bool storage_case = type == Case::Mount || type == Case::Unmount;
    const int vectors = frame || storage_case ? 2 : 3;

    // Ordinary tiny ARM64 recorder callbacks, following the upstream
    // guest_function_wrapper_test and camera callback test fixture. Each
    // callback stores its arguments only into the allocated test cookie and
    // makes one invocation count; looper returns fd-events (1 then 0).
    // No target other than the fixture's own memory is accessed.
    GuestAddr recorder = frame ? MakeGuestExecRegion<uint32_t>({
        0xf9000020, // str x0, [x1]
        0xf9000821, // str x1, [x1,#16]
        0xf9400c23, // ldr x3, [x1,#24]
        0x91000463, // add x3,x3,#1
        0xf9000c23, // str x3, [x1,#24]
        0xd65f03c0, // ret
    }) : storage_case ? MakeGuestExecRegion<uint32_t>({
        0xf9000040, // str x0, [x2]
        0x93407c23, // sxtw x3, w1
        0xf9000443, // str x3, [x2,#8]
        0xf9000842, // str x2, [x2,#16]
        0xf9400c43, // ldr x3, [x2,#24]
        0x91000463, // add x3,x3,#1
        0xf9000c43, // str x3, [x2,#24]
        0xd65f03c0, // ret
    }) : MakeGuestExecRegion<uint32_t>({
        0x93407c03, // sxtw x3, w0
        0xf9000043, // str x3, [x2]
        0x93407c23, // sxtw x3, w1
        0xf9000443, // str x3, [x2,#8]
        0xf9000842, // str x2, [x2,#16]
        0xf9400c43, // ldr x3, [x2,#24]
        0x91000463, // add x3,x3,#1
        0xf9000c43, // str x3, [x2,#24]
        0x4b010000, // sub w0,w0,w1
        0xd65f03c0, // ret
    });
    auto* records = static_cast<uint64_t*>(MmapForGuest(nullptr, 12 * sizeof(uint64_t),
        PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    ASSERT_NE(records, MAP_FAILED);
    ASSERT_NE(records, nullptr);
    for (variant = 0; variant < vectors; ++variant) {
      auto* cookie = records + 4 * variant;
      for (int i = 0; i < 4; ++i) cookie[i] = 0;
      expected_cookie = cookie;
      const uint64_t data = ToGuestAddr(cookie);
      const uint64_t callback = variant == 2 ? 0 : recorder;
      const uint64_t present = callback != 0;
      const int ident = 37 + variant;
      const int fd = 41 + variant, events = 3 + variant;
      const long delay = 1234567L + variant * 10000000000L;
      const int force = variant;
      ProcessState state{};
      std::vector<uint64_t> args, expected_host;
      std::vector<size_t> narrow_indices;
      uint64_t expected_outer_return = 0;
      calls = 0;
      callback_return = 0;
      strings_match = 1;
      host_args.clear();
      switch (type) {
        case Case::Frame:
          args = {ToGuestAddr(&choreographer), callback, data};
          expected_host = {Word(&choreographer), present, Word(cookie)};
          break;
        case Case::Delayed:
          args = {ToGuestAddr(&choreographer), callback, data, static_cast<uint64_t>(delay)};
          expected_host = {Word(&choreographer), present, Word(cookie), static_cast<uint64_t>(delay)};
          break;
        case Case::Looper:
          args = {ToGuestAddr(&looper), Word(fd), Word(ident), Word(events), callback, data};
          expected_host = {Word(&looper), Word(fd), Word(ident), Word(events), present, Word(cookie)};
          narrow_indices = {1, 2, 3};
          expected_outer_return = variant == 1 ? 0xffffffffULL : 1;
          break;
        case Case::Input:
          args = {ToGuestAddr(&queue), ToGuestAddr(&looper), Word(ident), callback, data};
          expected_host = {Word(&queue), Word(&looper), Word(ident), present, Word(cookie)};
          narrow_indices = {2};
          break;
        case Case::Sensor:
          args = {ToGuestAddr(&sensor), ToGuestAddr(&looper), Word(ident), callback, data};
          expected_host = {Word(&sensor), Word(&looper), Word(ident), present, Word(cookie)};
          narrow_indices = {2};
          expected_outer_return = variant == 1 ? 0 : ToGuestAddr(&sensor_queue);
          break;
        case Case::Mount:
          args = {ToGuestAddr(&storage), ToGuestAddr(filename), ToGuestAddr(key_text), callback, data};
          expected_host = {Word(&storage), Word(filename), Word(key_text), present, Word(cookie)};
          break;
        case Case::Unmount:
          args = {ToGuestAddr(&storage), ToGuestAddr(filename), Word(force), callback, data};
          expected_host = {Word(&storage), Word(filename), Word(force), present, Word(cookie)};
          narrow_indices = {2};
          break;
      }
      for (size_t i = 0; i < args.size(); ++i) state.cpu.x[i] = args[i];
      // The public 32-bit parameters may arrive with arbitrary upper words.
      // Poison only those declared narrow integer slots, never an address,
      // callback pointer, or the long delay parameter.
      for (size_t i : narrow_indices) state.cpu.x[i] |= 0xddaabbcc00000000ULL;
      switch (type) {
        case Case::Frame: DoCustomTrampoline_AChoreographer_postFrameCallback(nullptr, &state); break;
        case Case::Delayed: DoCustomTrampoline_AChoreographer_postFrameCallbackDelayed(nullptr, &state); break;
        case Case::Looper: DoCustomTrampoline_ALooper_addFd(nullptr, &state); break;
        case Case::Input: DoCustomTrampoline_AInputQueue_attachLooper(nullptr, &state); break;
        case Case::Sensor: DoCustomTrampoline_ASensorManager_createEventQueue(nullptr, &state); break;
        case Case::Mount: DoCustomTrampoline_AStorageManager_mountObb(nullptr, &state); break;
        case Case::Unmount: DoCustomTrampoline_AStorageManager_unmountObb(nullptr, &state); break;
      }
      const bool has_result = type == Case::Looper || type == Case::Sensor;
      expected_host.resize(6);
      std::vector<uint64_t> expected{1};
      expected.insert(expected.end(), expected_host.begin(), expected_host.end());
      expected.push_back(!frame && !storage_case && variant == 0 ? 1 : 0);
      expected.push_back(1);
      if (!present) {
        expected.insert(expected.end(), {0, 0, 0, 0});
      } else if (frame) {
        expected.insert(expected.end(), {variant == 0 ? 1234567890123ULL : 2345678901234ULL,
                                        0, Word(cookie), 1});
      } else if (storage_case) {
        expected.insert(expected.end(), {Word(callback_name),
                                        SignedCallbackWord(variant == 0 ? 1 : kNegativeStorageStatus),
                                        Word(cookie), 1});
      } else {
        expected.insert(expected.end(), {SignedCallbackWord(variant == 0 ? 9 : kNegativeLooperArgument),
                                        SignedCallbackWord(variant == 0 ? 8 : kNegativeLooperArgument),
                                        Word(cookie), 1});
      }
      expected.push_back(expected_outer_return);
      std::vector<uint64_t> actual{calls};
      actual.insert(actual.end(), host_args.begin(), host_args.end());
      actual.insert(actual.end(), {callback_return, strings_match, cookie[0], cookie[1],
                                  cookie[2], cookie[3], has_result ? state.cpu.x[0] : 0});
      std::printf("C_CUSTOM\t%s\t%d\t%s\t%s\n", entry, variant,
                  Hex(expected).c_str(), Hex(actual).c_str());
      EXPECT_EQ(expected, actual);
    }
    // Like upstream wrapper tests, the process owns these test-only guest
    // regions until exit; no stale callbacks are invoked or reused.
  }
};

TEST_F(DISABLED_DigitalisCallbackForward, AChoreographer_postFrameCallback) {
  Check(Case::Frame, "forward:libandroid:AChoreographer_postFrameCallback");
}
TEST_F(DISABLED_DigitalisCallbackForward, AChoreographer_postFrameCallbackDelayed) {
  Check(Case::Delayed, "forward:libandroid:AChoreographer_postFrameCallbackDelayed");
}
TEST_F(DISABLED_DigitalisCallbackForward, ALooper_addFd) {
  Check(Case::Looper, "forward:libandroid:ALooper_addFd");
}
TEST_F(DISABLED_DigitalisCallbackForward, AInputQueue_attachLooper) {
  Check(Case::Input, "forward:libandroid:AInputQueue_attachLooper");
}
TEST_F(DISABLED_DigitalisCallbackForward, ASensorManager_createEventQueue) {
  Check(Case::Sensor, "forward:libandroid:ASensorManager_createEventQueue");
}
TEST_F(DISABLED_DigitalisCallbackForward, AStorageManager_mountObb) {
  Check(Case::Mount, "forward:libandroid:AStorageManager_mountObb");
}
TEST_F(DISABLED_DigitalisCallbackForward, AStorageManager_unmountObb) {
  Check(Case::Unmount, "forward:libandroid:AStorageManager_unmountObb");
}
}  // namespace
}  // namespace berberis
