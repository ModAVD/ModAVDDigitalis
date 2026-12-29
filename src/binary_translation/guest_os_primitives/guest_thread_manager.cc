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

// region digitalis
#include <limits.h>  // PTHREAD_DESTRUCTOR_ITERATIONS
// endregion
#include <pthread.h>
#include <sys/types.h>  // pid_t
// region digitalis
#include <atomic>
// endregion
#include <cstddef>  // size_t

#include "berberis/base/checks.h"
#include "berberis/base/host_signal.h"
#include "berberis/base/macros.h"  // UNUSED
#include "berberis/base/scoped_errno.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
// region digitalis
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
// endregion
#include "berberis/instrument/guest_thread.h"
#include "berberis/runtime_primitives/code_pool.h"  // ResetAllExecRegions
// region digitalis
#include "berberis/runtime_primitives/optimizer_thread.h"
// endregion
#include "guest_thread_manager_impl.h"
#include "guest_thread_map.h"
#include "scoped_signal_blocker.h"

namespace berberis {

// Manages thread local storage (TLS) for the current thread's GuestThread instance.
pthread_key_t g_guest_thread_key;

namespace {

GuestThreadExitListenerFn g_guest_thread_exit_listener = nullptr;

// region digitalis
// The current thread's entry of the thread table, so that calls into guest code need neither a
// syscall nor the table's lock to find it. nullptr: look in the table.
thread_local GuestThread* g_current_thread = nullptr;

// How many raw CLONE_VM clones may be running on this host TLS block besides its owner (see
// BeginHostTlsSharing). While there are any, thread-locals do not tell which thread is running.
thread_local std::atomic<int> g_host_tls_sharers = 0;

void SetCurrentThread(GuestThread* thread) {
  g_current_thread = g_host_tls_sharers.load(std::memory_order_relaxed) == 0 ? thread : nullptr;
}

// A host fork() copies the parent's thread-locals, but the child has a new tid and so attaches
// anew. (Forks by the guest go through ResetCurrentGuestThreadAfterFork.)
void ForgetCurrentThread() {
  g_host_tls_sharers.store(0, std::memory_order_relaxed);
  g_current_thread = nullptr;
  OptimizerThread::GetInstance()->ResetAfterFork();
}

// The guest libc proxy calls host fork() instead of the guest clone syscall.
// Serialize the saved mask with the fork locks: raw clones can share host TLS.
ForkFileLocks g_fork_files;
HostSigset g_fork_mask;

void BeforeHostFork() {
  ScopedErrno scoped_errno;
  HostSigset mask, old_mask{};
  HostSigfillset(&mask);
  RTSigprocmaskSyscallOrDie(SIG_BLOCK, &mask, &old_mask);
  LockGuestRuntimeForFork(g_fork_files);
  g_fork_mask = old_mask;
}

void AfterHostFork(bool in_child) {
  ScopedErrno scoped_errno;
  HostSigset old_mask = g_fork_mask;
  UnlockGuestRuntimeAfterFork(g_fork_files, in_child);
  if (in_child) {
    ForgetCurrentThread();
  }
  RTSigprocmaskSyscallOrDie(SIG_SETMASK, &old_mask, nullptr);
}

void GuestThreadDtor(void* arg) {
// endregion
  // TLS cache was cleared by pthread_exit.
  // region digitalis
  // b/280671643: postpone detach to the last pthread destructor iteration. Guest key destructors
  // of keys created after g_guest_thread_key run after this one in the same round, and they need
  // this guest thread: its static TLS and, on glibc hosts, its pthread_t (Boehm GC in Unity's
  // libil2cpp unregisters the thread under its pthread_self()). On previous iterations, simply
  // restore TLS cache and return; the host libc calls us again while a key has a value, up to
  // PTHREAD_DESTRUCTOR_ITERATIONS times (bionic and glibc: 4).
  auto* thread = static_cast<GuestThread*>(arg);
  if (thread->CountPthreadKeyDtorRound() < PTHREAD_DESTRUCTOR_ITERATIONS) {
    CHECK_EQ(0, pthread_setspecific(g_guest_thread_key, thread));
    return;
  }
  // endregion
  DetachCurrentThread();
}

}  // namespace

GuestThreadExitListenerFn RegisterGuestThreadExitListener(GuestThreadExitListenerFn new_listener) {
  CHECK(new_listener != nullptr);
  auto old_listener = g_guest_thread_exit_listener;
  g_guest_thread_exit_listener = new_listener;
  return old_listener;
}

// Not thread safe, not async signals safe!
void InitGuestThreadManager(ForkFileLocks files) {
  // Here we don't need pthread_once, which is not reentrant due to spinlocks.
  CHECK_EQ(0, pthread_key_create(&g_guest_thread_key, GuestThreadDtor));
  // region digitalis
  // Creates the instance: the child of a vfork must not do it.
  UNUSED(OptimizerThread::GetInstance());
  g_fork_files = files;
  CHECK_EQ(0,
           pthread_atfork(
               BeforeHostFork,
               [] { AfterHostFork(/* in_child= */ false); },
               [] { AfterHostFork(/* in_child= */ true); }));
  // endregion
}

// region digitalis
void BeginHostTlsSharing() {
  g_host_tls_sharers.fetch_add(1, std::memory_order_relaxed);
  g_current_thread = nullptr;
}

void EndHostTlsSharing() {
  g_host_tls_sharers.fetch_sub(1, std::memory_order_relaxed);
}

ScopedGuestSignalsDeferrer::ScopedGuestSignalsDeferrer() {
  if (g_current_thread) {
    pending_signals_enabler_.emplace(g_current_thread);
  } else {
    HostSigset mask;
    HostSigfillset(&mask);
    RTSigprocmaskSyscallOrDie(SIG_BLOCK, &mask, &old_mask_);
  }
}

ScopedGuestSignalsDeferrer::~ScopedGuestSignalsDeferrer() {
  if (!pending_signals_enabler_) {
    RTSigprocmaskSyscallOrDie(SIG_SETMASK, &old_mask_, nullptr);
  }
}
// endregion

GuestThread* GetCurrentGuestThread() {
  // region digitalis
  if (GuestThread* thread = g_current_thread) {
    return thread;
  }
  // endregion
  bool attached;
  return AttachCurrentThread(true, &attached);
}

// region digitalis
GuestThread* FindCurrentThread() {
  if (GuestThread* thread = g_current_thread) {
    return thread;
  }
  ScopedSignalBlocker signal_blocker;
  return GuestThreadMap::GetInstance()->FindThread(GettidSyscall());
}
// endregion

void ResetCurrentGuestThreadAfterFork(GuestThread* thread) {
  // The libc proxy gets here after the host atfork handlers have returned.
  // A signal would look up the current thread in the table we are resetting.
  ScopedSignalBlocker signal_blocker;
  GuestThreadMap::GetInstance()->ResetThreadTable(GettidSyscall(), thread);
  // region digitalis
  // The child has its own copy of the host TLS.
  g_host_tls_sharers.store(0, std::memory_order_relaxed);
  g_current_thread = thread;
  // endregion
#if defined(__BIONIC__)
  // Force (host) bionic to update cached tid if necessary
  // 1. Bionic `clone` implementation resets cached `tid` before syscall
  //    so that it does not get accidentally propagate to the child.
  // 2. pthread_lock/unlock implementations do not call `gettid()` they
  //    instead access cached value directly from TLS. Which leads to
  //    a situation where cached `tid` is updated in the middle of
  //    `dlopen` and it fails to unlock the mutex because the
  //    ownership check fails. Subsequent `dlsym` (or any other
  //    dl* call) stops on locked mutex.
  //
  // By calling `gettid()` here we force bionic to set the cached
  // value to the correct one.
  CHECK_NE(gettid(), -1);
#endif
  ResetAllExecRegions();
  // region digitalis
  // Another thread of the parent may have held a lock of the C library, for example the one bionic
  // takes for tracing when a thread waits for a mutex. pthread_create would wait for it forever.
  OptimizerThread::GetInstance()->ResetAfterFork();
  OptimizerThread::GetInstance()->Disable();
  // endregion
}

bool GetGuestThreadAttr(pid_t tid,
                        GuestAddr* stack_base,
                        size_t* stack_size,
                        size_t* guard_size,
                        int* error) {
  GuestThread* thread = GuestThreadMap::GetInstance()->FindThread(tid);
  if (thread) {
    thread->GetAttr(stack_base, stack_size, guard_size);
    return true;
  }
  *error = ESRCH;
  return false;
}

void ExitCurrentThread(int status) {
  pid_t tid = GettidSyscall();

  // The following code is not reentrant!
  ScopedSignalBlocker signal_blocker;

  // Remove thread from global table.
  GuestThread* thread = GuestThreadMap::GetInstance()->RemoveThread(tid);
  // region digitalis
  SetCurrentThread(nullptr);
  // endregion
  if (kInstrumentGuestThread) {
    OnRemoveGuestThread(tid, thread);
  }

  if (g_guest_thread_exit_listener != nullptr) {
    g_guest_thread_exit_listener(tid);
  }

  TRACE("guest thread exited %d", tid);
  GuestThread::Exit(thread, status);
}

// We assume translation cache is already modified. If any thread still runs
// a region that is already obsolete, we should force the thread to dispatcher
// to re-read from translation cache. We should also wait for that thread to
// acknowledge the dispatch, so code that called cache invalidation can be sure
// that obsolete code is never run after this point.
void FlushGuestCodeCache() {
  // TODO(b/28081995): at the moment we don't know what range was flushed, so
  // we have to force ALL guest threads to dispatcher. This is really, really,
  // REALLY bad for performance.
  // TODO(b/28081995): at the moment we don't wait for acknowledgment. This
  // might cause subtle guest logic failures.
  pid_t current_tid = GettidSyscall();
  // region digitalis
  // HandleHostSignal may need the thread table to find the current thread.
  ScopedGuestSignalsDeferrer signals_deferrer;
  // endregion
  GuestThreadMap::GetInstance()->ForEachThread([current_tid](pid_t tid, GuestThread* thread) {
    // ATTENTION: we probably don't want to force current thread to dispatcher
    // and to wait for it to acknowledge :) Assume caller of this function
    // (syscall emulation or trampoline) will force re-read from translation
    // cache before continuing to guest code.
    if (tid != current_tid) {
      // Set thread's pending signals to present to force it to dispatcher.
      // ATTENTION! this is the only place we access pending_signals_status
      // from other thread!
      uint8_t old_status = kPendingSignalsEnabled;
      GetPendingSignalsStatusAtomic(*thread->state())
          .compare_exchange_strong(old_status, kPendingSignalsPresent, std::memory_order_acq_rel);
    }
  });
}

// Common guest thread function attaches GuestThread lazily on first call and detaches in pthread
// key destructor (register_dtor = true).
//
// Guest signal handlers and guest pthread key destructors are special as they might be called when
// GuestThread is not yet attached or is already detached. Moreover, they cannot determine between
// latter cases. Thus, signal handlers and key destructors reuse GuestThread if it is attached,
// otherwise they attach AND detach themselves, so GuestThread attach state is preserved and
// GuestThread is never leaked (register_dtor = false).
//
// ATTENTION: When signal handler or key destructor attach GuestThread themselves, they might get
// GuestThread stack different from one used in thread function. It might confuse several
// (ill-formed?) apks, so we issue a warning.
//
// ATTENTION: Can be interrupted!
GuestThread* AttachCurrentThread(bool register_dtor, bool* attached) {
  // region digitalis
  if (GuestThread* thread = g_current_thread) {
    *attached = false;
    return thread;
  }
  // endregion
  // The following code is not reentrant!
  ScopedSignalBlocker signal_blocker;

  pid_t tid = GettidSyscall();
  GuestThread* thread = GuestThreadMap::GetInstance()->FindThread(tid);
  if (thread) {
    // Thread was already attached.
    // region digitalis
    SetCurrentThread(thread);
    // endregion
    *attached = false;
    return thread;
  }

  // Copy host stack size attributes.
  size_t stack_size;
  size_t guard_size;
  pthread_attr_t attr;
  CHECK_EQ(0, pthread_getattr_np(pthread_self(), &attr));
  CHECK_EQ(0, pthread_attr_getstacksize(&attr, &stack_size));
  CHECK_EQ(0, pthread_attr_getguardsize(&attr, &guard_size));
  // region digitalis
  // glibc's pthread_getattr_np allocates (the affinity cpuset); bionic's does not.
  pthread_attr_destroy(&attr);
  // endregion
  thread = GuestThread::CreatePthread(nullptr, stack_size, guard_size);
  CHECK(thread);

  InsertCurrentThread(thread, register_dtor);
  thread->InitStaticTls();

  // If thread is attached in HandleHostSignal we must run guest handler
  // immediately because we detach guest thread before exit from HandleHostSignal.
  // All non-reentrant code in runtime must be protected with ScopedPendingSignalsEnabler.
  GetPendingSignalsStatusAtomic(*thread->state()) = kPendingSignalsDisabled;
  // AttachCurrentThread is never called from generated code.
  SetResidence(*thread->state(), kOutsideGeneratedCode);

  *attached = true;
  return thread;
}

void InsertCurrentThread(GuestThread* thread, bool register_dtor) {
  pid_t tid = GettidSyscall();

  // The following code is not reentrant!
  ScopedSignalBlocker signal_blocker;

  // Thread should not be already in the table!
  // If signal came after we checked tls cache or table but before we blocked signals, it should
  // have attached AND detached the thread!
  GuestThreadMap::GetInstance()->InsertThread(tid, thread);
  // region digitalis
  SetCurrentThread(thread);
  // endregion
  if (register_dtor) {
    CHECK_EQ(0, pthread_setspecific(g_guest_thread_key, thread));
  }
  if (kInstrumentGuestThread) {
    OnInsertGuestThread(tid, thread);
  }
  if (IsConfigFlagSet(kDeterministicTracing)) {
    TRACE("guest thread attached");
  } else {
    TRACE("guest thread attached %d", tid);
  }
}

// ATTENTION: Can be interrupted!
void DetachCurrentThread() {
  pid_t tid = GettidSyscall();

  // The following code is not reentrant!
  ScopedSignalBlocker signal_blocker;

  // Remove thread from global table.
  GuestThread* thread = GuestThreadMap::GetInstance()->RemoveThread(tid);
  // region digitalis
  SetCurrentThread(nullptr);
  // endregion
  if (kInstrumentGuestThread) {
    OnRemoveGuestThread(tid, thread);
  }

  TRACE("guest thread detached %d", tid);
  GuestThread::Destroy(thread);
}

}  // namespace berberis
