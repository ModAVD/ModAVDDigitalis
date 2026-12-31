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

#include "berberis/runtime_library/runtime_library.h"

#include <sys/mman.h>
#include <sys/syscall.h>

#include <cerrno>

#include "berberis/base/bit_util.h"
#include "berberis/base/checks.h"
#include "berberis/base/page_size.h"
#include "berberis/base/scoped_errno.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
#include "berberis/guest_os_primitives/guest_signal.h"
#endif
// endregion
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state_opaque.h"
#include "berberis/runtime_primitives/translation_cache.h"

namespace berberis {

// region digitalis
namespace {
HandleNoExecHook g_handle_no_exec_hook = nullptr;

// The kernel reports SEGV_MAPERR for an address without a mapping, and SEGV_ACCERR for a mapping
// that is not executable.
bool IsMapped(GuestAddr addr) {
  ScopedErrno scoped_errno;
  unsigned char resident;
  return mincore(ToHostAddr<void>(AlignDown(addr, kPageSize)), 1, &resident) == 0 ||
         errno != ENOMEM;
}
}  // namespace

void SetHandleNoExecHook(HandleNoExecHook hook) {
  g_handle_no_exec_hook = hook;
}
// endregion

// ATTENTION: this symbol gets called directly, without PLT. To keep text
// sharable we should prevent preemption of this symbol, so do not export it!
// TODO(b/232598137): may be set default visibility to protected instead?
extern "C" __attribute__((used, __visibility__("hidden"))) void berberis_HandleNoExec(
    ThreadState* state) {
  CHECK(state);
  // LR register is usually useful even if we came here via jump instead of
  // call because compilers rarely use LR for general-purpose calculations.
  CPUState& cpu = GetCPUState(*state);
  TRACE("Trying to execute non-executable code at %p called from %p",
        ToHostAddr<void>(GetInsnAddr(cpu)),
        ToHostAddr<void>(GetLinkRegister(cpu)));
  // region digitalis
  // Give a registered handler a chance to service this fault (e.g. redirect a
  // guest call that landed in a host system library to the guest's own
  // translatable copy) and resume instead of crashing the guest.
  // The hook holds a mutex, so guest signal handlers stay pending in it. They still run in guest
  // code that the hook itself calls to resolve a symbol for the first time.
  if (g_handle_no_exec_hook != nullptr && g_handle_no_exec_hook(state)) {
    return;
  }
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // The guest may have made the code executable since then, maybe in its handler of this signal.
  const GuestAddr pc = GetInsnAddr(cpu);
  if (GuestMapShadow::GetInstance()->IsExecutable(pc, 1)) {
    TranslationCache::GetInstance()->InvalidateGuestRange(pc, pc + 1);
    return;
  }
#endif
  // endregion
  siginfo_t info{};
  info.si_signo = SIGSEGV;
  // region digitalis
  info.si_code = IsMapped(GetInsnAddr(cpu)) ? SEGV_ACCERR : SEGV_MAPERR;
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // Arm checks the alignment of the PC before it looks for the page. See do_sp_pc_abort in Linux.
  if (pc % 4 != 0) {
    info.si_signo = SIGBUS;
    info.si_code = BUS_ADRALN;
  }
#endif
  // endregion
  info.si_addr = ToHostAddr<void>(GetInsnAddr(cpu));
  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  // The dispatcher has called this. So a handler of the guest need not run within it, and leaves
  // nothing on the host stack if it jumps away.
  if (DeliverNoExecFault(GetGuestThread(*state), info)) {
    return;
  }
#endif
  // endregion
  // We are about to raise SIGSEGV (or SIGBUS). Let guest handler (if any) run immediately.
  // It's safe since guest state is synchronized here. More context at b/143786256.
  ScopedPendingSignalsDisabler disable_pending_signals(GetGuestThread(*state));
  // region digitalis
  // syscall(SYS_rt_tgsigqueueinfo, GetpidSyscall(), GettidSyscall(), SIGSEGV, &info);
  syscall(SYS_rt_tgsigqueueinfo, GetpidSyscall(), GettidSyscall(), info.si_signo, &info);
  // endregion
}

// Invalidate regions overlapping with the range. Could be pretty slow.
void InvalidateGuestRange(GuestAddr start, GuestAddr end) {
  TranslationCache* cache = TranslationCache::GetInstance();
  // region digitalis
  // Only flush the guest code cache if an already-translated region was
  // actually invalidated. FlushGuestCodeCache forces EVERY guest thread to the
  // dispatcher (its own comment: "really, really, REALLY bad for performance"),
  // so calling it for a range with nothing translated -- e.g. every 64-byte line
  // of a large IC IVAU flush over freshly-decrypted, not-yet-translated code
  // (mihoyo anti-tamper) -- repeatedly stalls all threads into an ANR. A range
  // with no executable entry cannot leave any thread running stale code, so
  // skipping the flush there is correct.
  if (cache->InvalidateGuestRange(start, end)) {
    // endregion
    // TODO(b/28081995): Specify region to avoid flushing too much.
    FlushGuestCodeCache();
    // region digitalis
  }
  // endregion
}

}  // namespace berberis
