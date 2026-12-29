/*
 * Copyright (C) 2023 The Android Open Source Project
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

#include "berberis/runtime/execute_guest.h"

#include "berberis/base/checks.h"
#include "berberis/base/config.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state_opaque.h"
#include "berberis/runtime_library/runtime_library.h"
// region digitalis
#include "berberis/runtime_primitives/optimizer_thread.h"
// endregion
#include "berberis/runtime_primitives/translation_cache.h"
// region digitalis
#include "berberis/runtime_primitives/virtual_guest_call_frame.h"
// endregion

namespace berberis {

void ExecuteGuest(ThreadState* state) {
  CHECK(state);
  GuestThread* thread = GetGuestThread(*state);
  CHECK(thread);
  CHECK_EQ(state, thread->state());

  TranslationCache* cache = TranslationCache::GetInstance();

  for (;;) {
    auto pc = GetInsnAddr(GetCPUState(*state));

    if (ArePendingSignalsPresent(*state)) {
      thread->ProcessPendingSignals();
      // Signal handler can modify control flow, e.g. to recover from segfault.
      if (pc != GetInsnAddr(GetCPUState(*state))) {
        TRACE("PC modified by signal handler: old=%p new=%p",
              ToHostAddr<void>(pc),
              ToHostAddr<void>(GetInsnAddr(GetCPUState(*state))));
        pc = GetInsnAddr(GetCPUState(*state));
      }
    }

    auto code = cache->PeekHostCode(pc);
    if (code == kEntryExitGeneratedCode) {
      // Set by the cache for slots which depend on more than the slot's address.
      code = cache->GetHostCodeFromSharedSlot(pc);
    }
    // region digitalis
    if (code == kEntryInvalidating) {
      OptimizerThread::GetInstance()->AbandonInvalidated(pc);
      continue;
    }
    // endregion
    if (code == kEntryStop) {
      // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
      if (pc == ScopedVirtualGuestCallFrame::GetSignalReturnAddress()) {
        thread->ReturnFromSignalHandler();
        continue;
      }
#endif
      // endregion
      break;
    }

    if (config::kTraceGeneratedCode) {
      TRACE("RunGeneratedCode @ 0x%zx (code=0x%zx)", pc, static_cast<uintptr_t>(code));
    }

    // ATTENTION: this should be the only place to run translated code!
    berberis_RunGeneratedCode(state, AsHostCode(code));
  }
}

}  // namespace berberis
