/*
 * Copyright (C) 2026 The Android Open Source Project
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#include "gtest/gtest.h"

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)

#include <signal.h>
#include <unistd.h>

#include <cstdint>
#include <cstring>

#include "berberis/guest_abi/guest_call.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime/berberis.h"
#include "berberis/runtime_library/runtime_library.h"

#include "digitalis_host_native_bridge.h"

namespace berberis {
namespace {

// Stand-ins for the host's libnativebridge.
bool g_had_error;
bool HostError() { return g_had_error; }
uint32_t HostVersion() { return 8; }
bool HostNeeds(const char* instruction_set) { return std::strcmp(instruction_set, "arm64") == 0; }
void* HostTrampoline(void*, const char*, const char*, uint32_t) { return nullptr; }

int g_traps;

const char* SymbolOf(void* pc) {
  return pc == reinterpret_cast<void*>(HostError)     ? "NativeBridgeError"
         : pc == reinterpret_cast<void*>(HostVersion) ? "NativeBridgeGetVersion"
         : pc == reinterpret_cast<void*>(HostNeeds)   ? "NeedsNativeBridge"
                                                      : "NativeBridgeGetTrampoline";
}

template <typename Func>
GuestAddr Addr(Func* func) {
  return ToGuestAddr(reinterpret_cast<void*>(func));
}

// Hardened libraries look the function up in the ELF file themselves and branch to it.
TEST(DigitalisHostNativeBridge, GuestGetsTheHostAnswer) {
  auto run = [] {
    InitBerberis();
    SetHandleNoExecHook([](ThreadState* state) {
      ++g_traps;
      void* pc = ToHostAddr<void>(GetInsnAddr(GetCPUState(*state)));
      return WrapHostNativeBridgeQuery("libnativebridge.so", SymbolOf(pc), pc);
    });
    signal(SIGALRM, SIG_DFL);
    alarm(10);  // Must not trap again and again.
    if ((GuestCall().RunResInt32(Addr(HostError)) & 0xff) != 0) {
      _exit(1);
    }
    g_had_error = true;
    if ((GuestCall().RunResInt32(Addr(HostError)) & 0xff) != 1) {
      _exit(2);
    }
    if (GuestCall().RunResInt32(Addr(HostVersion)) != 8) {
      _exit(3);
    }
    for (const char* isa : {"arm64", "x86_64"}) {
      GuestCall call;
      call.AddArgGuestAddr(ToGuestAddr(isa));
      if ((call.RunResInt32(Addr(HostNeeds)) & 0xff) != (isa[0] == 'a' ? 1 : 0)) {
        _exit(4);
      }
    }
    // Once per function: afterwards the guest calls it without a trap.
    _exit(g_traps == 3 ? 0 : 5);
  };
  EXPECT_EXIT(run(), ::testing::ExitedWithCode(0), "");
}

TEST(DigitalisHostNativeBridge, LeavesTheRestAlone) {
  // Hands out code, which means something else to the guest.
  EXPECT_FALSE(WrapHostNativeBridgeQuery("libnativebridge.so",
                                         "NativeBridgeGetTrampoline",
                                         reinterpret_cast<void*>(HostTrampoline)));
  EXPECT_FALSE(WrapHostNativeBridgeQuery(
      "libother.so", "NativeBridgeError", reinterpret_cast<void*>(HostError)));
}

}  // namespace
}  // namespace berberis

#endif  // defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
