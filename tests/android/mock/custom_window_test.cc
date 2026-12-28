// SPDX-License-Identifier: Apache-2.0
// Test-only original ANativeWindow_lock chain, with local typed fake targets.
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <mutex>
#include <sstream>
#include <vector>
#include "gtest/gtest.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_abi/guest_params.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/proxy_loader/proxy_library_builder.h"

namespace berberis {
namespace {
void* FixtureLookup(void*, const char*);
// The original source uses dlsym for the allocator API. Only the copied
// test translation unit uses our typed stand-ins; no system symbol is changed.
#define dlsym FixtureLookup
// @WINDOW_SOURCE@
#undef dlsym

static_assert(sizeof(ANativeWindowBuffer) == 48);
static_assert(offsetof(ANativeWindowBuffer, width) == 0);
static_assert(offsetof(ANativeWindowBuffer, height) == 4);
static_assert(offsetof(ANativeWindowBuffer, stride) == 8);
static_assert(offsetof(ANativeWindowBuffer, format) == 12);
static_assert(offsetof(ANativeWindowBuffer, bits) == 16);
static_assert(offsetof(ANativeWindowBuffer, reserved) == 24);
static_assert(sizeof(AHardwareBufferDesc) == 40);
static_assert(sizeof(AHardwareBufferPlane) == 16);
static_assert(sizeof(AHardwareBufferPlanes) == 72);

struct Rect { int32_t left, top, right, bottom; };
static_assert(sizeof(Rect) == 16);
struct Window { int id; };
struct Scenario {
  int32_t format, width, height, initial_stride, row_bytes, described_stride;
  int32_t primary_return, allocate_return, lock_return, expected_stride;
  int window_index;
  // Expected host query, allocation, lockPlanes, unlock, describe, release counts.
  uint64_t q, a, l, u, d, r;
};

// Format constants and expected pixels are separate literal oracle values;
// the test never calls LumaBytesPerPixel or SpecLumaStride to get expectations.
constexpr Scenario cases[] = {
    {1,          18, 12, 0, 0, 0, 0,  0,  0,  0, 0,  0,0,0,0,0,0}, // packed RGB
    {0x32315659, 18, 12,64, 0, 0, 0,  0,  0, 64, 1,  0,0,0,0,0,0}, // already populated
    {0x32315659, 18, 12, 0,48, 0, 0,  0,  0, 48, 2,  1,1,1,1,0,1}, // YV12 actual plane
    {0x20363159, 32, 12, 0,80, 0, 0,  0,  0, 40, 3,  1,1,1,1,0,1}, // Y16 byte to pixel
    {0x20203859, 19, 12, 0, 0,33, 0,  0,  0, 33, 4,  1,1,1,1,1,1}, // Y8 describe fallback
    {0x32315659, 18, 12, 0, 0, 0, 0,-12,  0, 32, 5,  1,1,0,0,0,0}, // allocation rejected
    {0x11,       18, 12, 0, 0, 0, 0,  0,-22, 18, 6,  1,1,1,0,1,1}, // semiplanar spec fallback
    {0x32315659, 18, 12, 0, 0, 0,-22, 0,  0,  0, 7,  0,0,0,0,0,0}, // primary error unchanged
    {0x32315659, 18, 12, 0,48, 0, 0,  0,  0, 48, 2,  0,0,0,0,0,0}, // same window/shape cache
};

uint64_t Word(const void* ptr) { return reinterpret_cast<uintptr_t>(ptr); }
uint64_t Word(int32_t value) { return static_cast<uint32_t>(value); }
std::string Hex(const std::vector<uint64_t>& words) {
  std::ostringstream result;
  for (auto v : words) result << std::hex << v << ',';
  return result.str();
}

const Scenario* active = nullptr;
Window* expected_window = nullptr;
ANativeWindowBuffer* expected_output = nullptr;
Rect* expected_rect = nullptr;
uint64_t primary_calls, query_calls, alloc_calls, planes_calls, unlock_calls, describe_calls, release_calls;
uint64_t window_arg, output_arg, rect_arg, query_what, lock_usage, lock_fence, lock_rect;
uint64_t query_window_matches, handle_matches;
Rect seen_rect{};
AHardwareBufferDesc seen_desc{};
uint8_t pixel_storage[4096]{};
struct Scratch { int id; } scratch{19};

int32_t Primary(void* window, void* output, void* rect) {
  ++primary_calls;
  window_arg = Word(window); output_arg = Word(output); rect_arg = Word(rect);
  // Only the known local typed objects can be dereferenced.
  if (rect == expected_rect) seen_rect = *static_cast<Rect*>(rect);
  if (output != expected_output) return -22;
  auto* dst = static_cast<ANativeWindowBuffer*>(output);
  dst->width = active->width;
  dst->height = active->height;
  dst->stride = active->initial_stride;
  dst->format = active->format;
  dst->bits = pixel_storage;
  for (uint32_t i = 0; i < 6; ++i) dst->reserved[i] = 90 + i;
  return active->primary_return;
}
int Query(const void* window, int what, int* value) {
  ++query_calls; query_what = Word(what);
  query_window_matches = window == expected_window;
  *value = 0x100;
  return 0;
}
int Allocate(const AHardwareBufferDesc* requested, void** buffer) {
  ++alloc_calls; seen_desc = *requested;
  *buffer = active->allocate_return == 0 ? &scratch : nullptr;
  return active->allocate_return;
}
int LockPlanes(void* buffer, uint64_t usage, int32_t fence, const void* rect,
               AHardwareBufferPlanes* out) {
  ++planes_calls;
  handle_matches &= buffer == &scratch;
  lock_usage = usage;
  lock_fence = Word(fence);
  lock_rect = Word(rect);
  if (active->lock_return != 0) return active->lock_return;
  *out = {};
  out->plane_count = 1;
  out->planes[0].data = pixel_storage;
  out->planes[0].pixel_stride = 1;
  out->planes[0].row_stride = static_cast<uint32_t>(active->row_bytes);
  return 0;
}
int Unlock(void* buffer, int* fence) {
  ++unlock_calls;
  handle_matches &= buffer == &scratch && fence == nullptr;
  return 0;
}
void Describe(const void* buffer, AHardwareBufferDesc* out) {
  ++describe_calls;
  handle_matches &= buffer == &scratch;
  *out = {};
  out->stride = static_cast<uint32_t>(active->described_stride);
}
void Release(void* buffer) {
  ++release_calls;
  handle_matches &= buffer == &scratch;
}

void* FixtureLookup(void* handle, const char* name) {
  EXPECT_EQ(handle, RTLD_DEFAULT);
  if (std::strcmp(name, "ANativeWindow_query") == 0) return std::bit_cast<void*>(&Query);
  if (std::strcmp(name, "AHardwareBuffer_allocate") == 0) return std::bit_cast<void*>(&Allocate);
  if (std::strcmp(name, "AHardwareBuffer_lockPlanes") == 0) return std::bit_cast<void*>(&LockPlanes);
  if (std::strcmp(name, "AHardwareBuffer_unlock") == 0) return std::bit_cast<void*>(&Unlock);
  if (std::strcmp(name, "AHardwareBuffer_describe") == 0) return std::bit_cast<void*>(&Describe);
  if (std::strcmp(name, "AHardwareBuffer_release") == 0) return std::bit_cast<void*>(&Release);
  ADD_FAILURE() << "Unexpected allocator API in ordinary chain fixture: " << name;
  return nullptr;
}

void CheckWindow(const KnownTrampoline& override_entry, TrampolineFunc primary, const char* key) {
  ASSERT_STREQ(override_entry.name, "ANativeWindow_lock");
  ASSERT_EQ(override_entry.marshal_and_call, DoDigitalisANativeWindowLock);
  ASSERT_EQ(override_entry.thunk, nullptr);
  Window windows[8]{};
  const ChainedTrampoline chain{primary, std::bit_cast<void*>(&Primary)};
  for (unsigned i = 0; i < sizeof(cases)/sizeof(cases[0]); ++i) {
    active = &cases[i];
    auto* window = &windows[active->window_index];
    ANativeWindowBuffer out{};
    Rect rect{3, 4, 13, 11};
    expected_window = window; expected_output = &out; expected_rect = &rect;
    primary_calls = query_calls = alloc_calls = planes_calls = unlock_calls = describe_calls = release_calls = 0;
    window_arg = output_arg = rect_arg = query_what = lock_usage = lock_fence = lock_rect = 0;
    query_window_matches = 0; handle_matches = 1;
    seen_rect = {}; seen_desc = {};
    ThreadState state{};
    state.cpu.x[0] = ToGuestAddr(window);
    state.cpu.x[1] = ToGuestAddr(&out);
    state.cpu.x[2] = ToGuestAddr(&rect);
    override_entry.marshal_and_call(&chain, &state);
    const auto& c = *active;
    std::vector<uint64_t> expected{1, Word(window), Word(&out), Word(&rect),
        3,4,13,11, Word(c.primary_return),
        Word(c.width), Word(c.height), Word(c.expected_stride), Word(c.format),
        Word(pixel_storage), 90,91,92,93,94,95,
        c.q,c.a,c.l,c.u,c.d,c.r,
        c.a ? Word(c.width) : 0, c.a ? Word(c.height) : 0, c.a ? 1ULL : 0ULL,
        c.a ? Word(c.format) : 0, c.a ? 0x133ULL : 0ULL,
        c.q ? 10ULL : 0ULL, c.l ? 0x133ULL : 0ULL, c.l ? 0xffffffffULL : 0ULL, 0,
        c.q ? 1ULL : 0ULL, 0,0,0,1};
    std::vector<uint64_t> actual{primary_calls,window_arg,output_arg,rect_arg,
        Word(seen_rect.left),Word(seen_rect.top),Word(seen_rect.right),Word(seen_rect.bottom),
        state.cpu.x[0],Word(out.width),Word(out.height),Word(out.stride),Word(out.format),
        Word(out.bits),out.reserved[0],out.reserved[1],out.reserved[2],out.reserved[3],
        out.reserved[4],out.reserved[5],query_calls,alloc_calls,planes_calls,unlock_calls,
        describe_calls,release_calls,seen_desc.width,seen_desc.height,seen_desc.layers,
        seen_desc.format,seen_desc.usage,query_what,lock_usage,lock_fence,lock_rect,
        query_window_matches,seen_desc.stride,seen_desc.rfu0,seen_desc.rfu1,handle_matches};
    std::printf("C_CUSTOM\t%s\t%u\t%s\t%s\n", key, i,
                Hex(expected).c_str(), Hex(actual).c_str());
    EXPECT_EQ(expected, actual);
  }
}

TEST(DISABLED_DigitalisWindowForward, libandroid) {
  CheckWindow(kDigitalisANativeWindowLockOverrideForLibandroid[0],
              /* @LIBANDROID_PRIMARY@ */, "forward:libandroid:ANativeWindow_lock");
}
TEST(DISABLED_DigitalisWindowForward, libnativewindow) {
  CheckWindow(kDigitalisANativeWindowLockOverride[0],
              /* @LIBNATIVEWINDOW_PRIMARY@ */, "forward:libnativewindow:ANativeWindow_lock");
}
}  // namespace
}  // namespace berberis

