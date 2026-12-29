// SPDX-License-Identifier: Apache-2.0
#include "digitalis_ci_remaining_callback_common.h"
namespace berberis {
namespace {
// The public ARM64 bionic structure has ten unsigned 64-bit fields, not
// glibc's legacy int-sized mallinfo. Verified against the pinned API JSON.
struct BionicMallinfo {
  uint64_t arena, ordblks, smblks, hblks, hblkhd, usmblks, fsmblks, uordblks, fordblks, keepcost;
};
static_assert(sizeof(BionicMallinfo) == 80);
BionicMallinfo mallinfo() {
  ++cb_outer_calls;
  const uint64_t b = cb_vector ? 0x1122334400000000ULL : 0x56789abc00000000ULL;
  return {b + 1, b + 2, b + 3, b + 4, b + 5, b + 6, b + 7, b + 8, b + 9, b + 10};
}
// @AGGREGATE_WRAPPER@
TEST_F(DISABLED_DigitalisOrdinaryCallback, native_bridge_mallinfo) {
  for (int v = 0; v < 2; ++v) {
    ResetOrdinaryCallbacks(v);
    alignas(16) BionicMallinfo output{};
    ThreadState state{};
    // ARM64 indirect aggregate result register. The buffer belongs to this
    // test; no actual allocator inspection or resource operation is done.
    state.cpu.x[8] = ToGuestAddr(&output);
    const auto expected_addr = state.cpu.x[8];
    DoCustomTrampoline_native_bridge_mallinfo(nullptr, &state);
    const uint64_t b = v ? 0x1122334400000000ULL : 0x56789abc00000000ULL;
    CallbackWords expected{1, expected_addr, b + 1, b + 2, b + 3, b + 4, b + 5,
                           b + 6, b + 7, b + 8, b + 9, b + 10};
    CallbackWords actual{cb_outer_calls, state.cpu.x[8], output.arena, output.ordblks, output.smblks,
                         output.hblks, output.hblkhd, output.usmblks, output.fsmblks,
                         output.uordblks, output.fordblks, output.keepcost};
    OrdinaryReceipt("forward:libc:native_bridge_mallinfo", expected, actual);
  }
}
} }  // namespace berberis
