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

#include <linux/futex.h>
#include <linux/unistd.h>
#include <sched.h>
#include <semaphore.h>
#include <sys/mman.h>
// region digitalis
#if defined(__GLIBC__)
#include <pthread.h>
#endif
#include <sys/syscall.h>
#include <unistd.h>
// endregion

#include <atomic>
#include <cstring>  // strerror

#include "berberis/base/checks.h"
// region digitalis
#include "berberis/base/copy_user.h"
// endregion
#include "berberis/base/scoped_errno.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_os_primitives/guest_signal.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"  // ResetCurrentGuestThreadAfterFork
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state_opaque.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/code_pool.h"
// region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
#include "berberis/runtime_primitives/exclusive_monitor.h"
#endif
#include "berberis/runtime_primitives/guest_function_wrapper_impl.h"
#include "berberis/runtime_primitives/optimizer_thread.h"
// endregion
#include "berberis/runtime_primitives/translation_cache.h"

#include "guest_signal_action.h"
#include "guest_thread_manager_impl.h"
#include "guest_thread_map.h"
#include "scoped_signal_blocker.h"

namespace berberis {

namespace {

long CloneSyscall(long flags, long child_stack, long parent_tid, long new_tls, long child_tid) {
#if defined(__x86_64__)  // sys_clone's last two arguments are flipped on x86-64.
  return syscall(__NR_clone, flags, child_stack, parent_tid, child_tid, new_tls);
#else
  return syscall(__NR_clone, flags, child_stack, parent_tid, new_tls, child_tid);
#endif
}

struct GuestThreadCloneInfo {
  GuestThread* thread;
  HostSigset mask;
  sem_t sem;
  // region digitalis
  bool clear_signal_handlers;
#if defined(__GLIBC__)
  int flags;
  GuestAddr parent_tid;
  GuestAddr child_tid;
  pid_t tid;
#endif
  // endregion
};

void SemPostOrDie(sem_t* sem) {
  int error = sem_post(sem);
  // sem_post works in two stages: it increments semaphore's value, and then calls FUTEX_WAKE.
  // If FUTEX_WAIT sporadically returns inside sem_wait between sem_post stages then sem_wait
  // may observe the updated value and successfully finish. If semaphore is destroyed upon
  // sem_wait return (like in CloneGuestThread), sem_post's call to FUTEX_WAKE will fail with
  // EINVAL.
  // Note that sem_destroy itself may do nothing (bionic and glibc are like that), the actual
  // destruction happens because we free up memory (e.g. stack frame) where sem_t is stored.
  // More details at https://sourceware.org/bugzilla/show_bug.cgi?id=12674
#if defined(__GLIBC__)

#if (__GLIBC__ < 2) || ((__GLIBC__ == 2) && (__GLIBC_MINOR__ < 21))
  // GLibc before 2.21 may return EINVAL in the above situation. We ignore it since we cannot do
  // anything about it, and it doesn't really break anything: we just acknowledge the fact that the
  // semaphore can be destoyed already.
  LOG_ALWAYS_FATAL_IF(error != 0 && errno != EINVAL, "sem_post returned error=%s", strerror(errno));
#else
  // Recent GLibc ignores the error code returned from FUTEX_WAKE. So, it never returns EINVAL.
  LOG_ALWAYS_FATAL_IF(error != 0,
                      "sem_post returned error=%s GLIBC=%d GLIBC_MINOR=%d",
                      strerror(errno),
                      __GLIBC__,
                      __GLIBC_MINOR__);
#endif

#else
  // Bionic ignores the error code returned from FUTEX_WAKE. So, it never returns EINVAL.
  LOG_ALWAYS_FATAL_IF(error != 0, "sem_post returned error=%s", strerror(errno));
#endif  // defined(__GLIBC__)
}

}  // namespace

void LockGuestRuntimeForFork(ForkFileLocks files) {
  files.lock();
  OptimizerThread::GetInstance()->PauseForFork();
  GuestMapShadow::GetInstance()->LockForFork();
  LockSignalActionsForFork();
  TranslationCache::GetInstance()->LockForFork();
  // Insert installs code while holding the wrapper cache lock.
  GuestFunctionWrapperMutexForFork().lock();
  LockAllCodePoolsForFork();
  // A signal can look up its thread while any of the other locks is held.
  GuestThreadMap::GetInstance()->LockForFork();
}

void UnlockGuestRuntimeAfterFork(ForkFileLocks files, bool in_child) {
  GuestThreadMap::GetInstance()->UnlockAfterFork();
  UnlockAllCodePoolsAfterFork();
  GuestFunctionWrapperMutexForFork().unlock();
  TranslationCache::GetInstance()->UnlockAfterFork(in_child);
  UnlockSignalActionsAfterFork();
  GuestMapShadow::GetInstance()->UnlockAfterFork();
  if (!in_child) {
    OptimizerThread::GetInstance()->ResumeAfterFork();
  }
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  if (in_child) {
    UnlockExclusiveMonitorAfterFork();
  }
#endif
  files.unlock();
}

namespace {

// CLONE_VFORK suspends the caller until exec or exit, but the child can depend
// on other threads of the parent making progress. Have a helper hold the locks
// just until the kernel has copied the address space. Keep the actual clone on
// the calling thread, with all the guest's flags and tid pointers intact.
long CloneWithVfork(int flags, GuestAddr parent_tid, GuestAddr child_tid, ForkFileLocks files) {
  // This can itself be a raw fork child. pthread_create may wait forever
  // for a libc lock inherited from a thread that no longer exists. The helper
  // inherits our blocked signals and never runs guest code on the shared TLS.
  constexpr size_t kStackSize = 64 * 1024;
  size_t size = 2 * getpagesize() + kStackSize;
  auto* base = static_cast<char*>(
      mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0));
  if (base == MAP_FAILED) {
    return -1;
  }
  if (mprotect(base + getpagesize(), getpagesize(), PROT_NONE) != 0) {
    ScopedErrno scoped_errno;
    munmap(base, size);
    return -1;
  }
  auto* copied = reinterpret_cast<sem_t*>(base);
  struct Handshake {
    ForkFileLocks files;
    sem_t* copied;
    sem_t locked;
  } sync{files, copied, {}};
  CHECK_EQ(0, sem_init(copied, /* pshared= */ 1, 0));
  CHECK_EQ(0, sem_init(&sync.locked, 0, 0));
  int tid = 0;
  BeginHostTlsSharing();
  int helper = clone(
      [](void* arg) {
        auto& sync = *static_cast<Handshake*>(arg);
        LockGuestRuntimeForFork(sync.files);
        SemPostOrDie(&sync.locked);
        CHECK_EQ(0, sem_wait(sync.copied));
        UnlockGuestRuntimeAfterFork(sync.files, /* in_child= */ false);
        return 0;
      },
      base + size,
      CLONE_VM | CLONE_THREAD | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_SYSVSEM |
          CLONE_PARENT_SETTID | CLONE_CHILD_CLEARTID,
      &sync,
      &tid,
      nullptr,
      &tid);
  int error = errno;
  long pid = -1;
  if (helper != -1) {
    CHECK_EQ(0, sem_wait(&sync.locked));
    pid = CloneSyscall(flags, 0, parent_tid, 0, child_tid);
    error = errno;
    // The parent also posts on failure or if the child died before it could post.
    SemPostOrDie(copied);
    if (pid == 0) {
      UnlockGuestRuntimeAfterFork(files, /* in_child= */ true);
    } else {
      // Only the kernel's exit notification makes it safe to unmap the stack.
      while (int value = std::atomic_ref(tid).load()) {
        syscall(SYS_futex, &tid, FUTEX_WAIT, value, nullptr, nullptr, 0);
      }
    }
  }
  EndHostTlsSharing();
  if (pid != 0) {
    sem_destroy(copied);
    sem_destroy(&sync.locked);
  }
  munmap(base, size);
  errno = error;
  return pid;
}

int RunClonedGuestThread(void* arg) {
  GuestThreadCloneInfo* info = static_cast<GuestThreadCloneInfo*>(arg);
  GuestThread* thread = info->thread;

  // Cannot use host pthread_key!
  // TODO(b/280551726): Clear guest thread in exit syscall.
  InsertCurrentThread(thread, false);

  // ExecuteGuest requires pending signals enabled.
  ScopedPendingSignalsEnabler scoped_pending_signals_enabler(thread);

  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  if (info->clear_signal_handlers) {
    ClearGuestSignalHandlers(thread);
  }
#endif
  // endregion

  // Host signals are blocked in parent before the clone,
  // and remain blocked in child until this point.
  RTSigprocmaskSyscallOrDie(SIG_SETMASK, &info->mask, nullptr);

  // Notify parent that child is ready. Now parent can:
  // - search for child in thread table
  // - send child a signal
  // - dispose info
  SemPostOrDie(&info->sem);
  // TODO(b/77574158): Ensure caller has a chance to handle the notification.
  sched_yield();

  // region digitalis
  // ExecuteGuest(thread->state());
  // A signal handler of this thread may call setjmp. That needs a guest call to jump back into.
  ExecuteGuestCall(thread->state());
  // endregion

  LOG_ALWAYS_FATAL("cloned thread didn't exit");
  return 0;
}

// region digitalis
#if defined(__GLIBC__)
// glibc keeps per-thread state (errno, the malloc tcache, lock owners) behind the thread pointer,
// so a thread made by a raw clone(), which keeps its parent's thread pointer, shares all of it
// with the parent. Start the host thread with pthread_create instead and do what the guest's tid
// clone flags ask for here.
void* RunClonedGuestThreadOnPthread(void* arg) {
  GuestThreadCloneInfo* info = static_cast<GuestThreadCloneInfo*>(arg);
  pid_t tid = GettidSyscall();
  info->tid = tid;
  // The kernel does not mind if it cannot store them (put_user in kernel_clone and schedule_tail).
  if (info->flags & CLONE_PARENT_SETTID) {
    CopyToUser(ToHostAddr<void>(info->parent_tid), &tid, sizeof(tid));
  }
  if (info->flags & CLONE_CHILD_SETTID) {
    CopyToUser(ToHostAddr<void>(info->child_tid), &tid, sizeof(tid));
  }
  if (info->flags & CLONE_CHILD_CLEARTID) {
    // The kernel clears and futex-wakes the guest's word at thread exit. glibc then never sees
    // its own tid cleared, so this thread's pthread stack is not reused.
    syscall(SYS_set_tid_address, ToHostAddr<pid_t>(info->child_tid));
  }
  RunClonedGuestThread(info);
  return nullptr;
}
#endif
// endregion

}  // namespace

// go/berberis-guest-threads
pid_t CloneGuestThread(GuestThread* thread,
                       int flags,
                       GuestAddr guest_stack_top,
                       GuestAddr parent_tid,
                       GuestAddr new_tls,
                       GuestAddr child_tid,
                       ForkFileLocks files,
                       [[maybe_unused]] bool clear_signal_handlers) {
  ThreadState& thread_state = *thread->state();
  if (!(flags & CLONE_VM)) {
    // Memory is *not* shared with the child.
    // Run the child on the same host stack as the parent. Thus, can use host local variables.
    // The child gets a copy of guest thread object.
    // ATTENTION: Do not set new tls for the host - tls might be incompatible.
    // TODO(b/280551726): Consider forcing new host tls to 0.
    // region digitalis
    // Guest signal handlers run right away here. They must not wait for the locks below, and not
    // run in the child before it has its own thread table and code pools.
    ScopedSignalBlocker signal_blocker;
    long pid;
    if (flags & CLONE_VFORK) {
      pid = CloneWithVfork(flags & ~CLONE_SETTLS, parent_tid, child_tid, files);
    } else {
      LockGuestRuntimeForFork(files);
      pid = CloneSyscall(flags & ~CLONE_SETTLS, 0, parent_tid, 0, child_tid);
      ScopedErrno scoped_errno;
      UnlockGuestRuntimeAfterFork(files, /* in_child= */ pid == 0);
    }
    // endregion
    if (pid == 0) {
      // Child, reset thread table.
      ResetCurrentGuestThreadAfterFork(thread);
      // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
      if (clear_signal_handlers) {
        ClearGuestSignalHandlers(thread);
      }
#endif
      // endregion
      if (guest_stack_top) {
        SetStackRegister(GetCPUState(thread_state), guest_stack_top);
        // TODO(b/280551726): Reset stack attributes?
      }
      if ((flags & CLONE_SETTLS)) {
        SetTlsAddr(thread_state, new_tls);
      }
    }
    return pid;
  }

  // Memory is shared with the child.
  // The child needs a distinct stack, both host and guest! Because of the distinct host stack,
  // cannot use host local variables. For now, use clone function to pass parameters to the child.
  // The child needs new instance of guest thread object.

  // region digitalis
  // Not all threads below are made by the kernel's clone with these flags.
  if ((flags & CLONE_THREAD) && !(flags & CLONE_SIGHAND)) {
    errno = EINVAL;
    return -1;
  }
  if (guest_stack_top == kNullGuestAddr && !(flags & CLONE_VFORK)) {
    // Linux lets both run on one stack.
    TRACE("CLONE_VM with NULL guest stack and not in CLONE_VFORK mode, returning EINVAL");
    errno = EINVAL;
    return -1;
  }
  // endregion

  GuestThreadCloneInfo info;

  info.thread = GuestThread::CreateClone(thread, (flags & CLONE_SIGHAND) != 0);
  if (info.thread == nullptr) {
    // region digitalis
    // return EAGAIN;
    errno = EAGAIN;
    return -1;
    // endregion
  }
  // region digitalis
  info.clear_signal_handlers = clear_signal_handlers;
  // endregion

  ThreadState& clone_thread_state = *info.thread->state();

  if ((flags & CLONE_SETTLS)) {
    SetTlsAddr(clone_thread_state, new_tls);
  }

  // Current insn addr is on SVC instruction, move to the next.
  // TODO(b/280551726): Not needed if we can use raw syscall and continue current execution.
  CPUState& clone_cpu = GetCPUState(clone_thread_state);
  AdvanceInsnAddrBeyondSyscall(clone_cpu);
  SetReturnValueRegister(clone_cpu, 0);  // Syscall return value

  if (guest_stack_top != kNullGuestAddr) {
    SetStackRegister(GetCPUState(clone_thread_state), guest_stack_top);
    // region digitalis
    // Linux changes only the stack pointer, the return value and the TLS (copy_thread).
    // SetLinkRegister(clone_cpu, kNullGuestAddr);
    // endregion
  } else {
    // region digitalis
    // if (!(flags & CLONE_VFORK)) {
    //   TRACE("CLONE_VM with NULL guest stack and not in CLONE_VFORK mode, returning EINVAL");
    //   return EINVAL;
    // }
    // endregion
    // See b/323981318 and b/156400255.
    TRACE("CLONE_VFORK with CLONE_VM and NULL guest stack, will share guest stack with parent");
    // GuestThread::CreateClone has already copied stack and link pointers to new thread.
  }

  // Thread must start with pending signals while it's executing runtime code.
  SetPendingSignalsStatusAtomic(clone_thread_state, kPendingSignalsEnabled);
  SetResidence(clone_thread_state, kOutsideGeneratedCode);

  int error = sem_init(&info.sem, 0, 0);
  LOG_ALWAYS_FATAL_IF(error != 0, "sem_init returned error=%s", strerror(errno));

  // ATTENTION: Don't set new tls for the host - tls might be incompatible.
  // TODO(b/280551726): Consider forcing new host tls to 0.
  long pid;
  {
    ScopedSignalBlocker signal_blocker;
    info.mask = *signal_blocker.old_mask();
    // region digitalis
#if defined(__GLIBC__)
    // Only real threads: a CLONE_VM child without CLONE_THREAD (vfork, posix_spawn) is a separate
    // process the guest waits for, and keeps the raw clone.
    const bool on_pthread = (flags & CLONE_THREAD) != 0;
    if (on_pthread) {
      info.flags = flags;
      info.parent_tid = parent_tid;
      info.child_tid = child_tid;
      pthread_attr_t attr;
      pthread_attr_init(&attr);
      pthread_attr_setdetachstate(&attr, PTHREAD_CREATE_DETACHED);
      pthread_attr_setstacksize(&attr, 8 << 20);
      pthread_t host_thread;
      error = pthread_create(&host_thread, &attr, RunClonedGuestThreadOnPthread, &info);
      pthread_attr_destroy(&attr);
      if (error != 0) {
        errno = error;
      }
      pid = error == 0 ? 0 : -1;
    } else
#endif
    {
      // A separate process sharing this address space can outlive the owner
      // of the optimizer. Even with vfork, another thread can exit_group.
      const bool separate_process = !(flags & CLONE_THREAD);
      auto* optimizer = OptimizerThread::GetInstance();
      if (separate_process) {
        optimizer->BeginSharedClone();
      }
      BeginHostTlsSharing();
      pid = clone(RunClonedGuestThread,
                  info.thread->GetHostStackTop(),
                  flags & ~CLONE_SETTLS,
                  &info,
                  parent_tid,
                  nullptr,
                  child_tid);
      // With CLONE_VFORK the kernel resumes the parent once the child has exited or called exec.
      if (pid == -1 || (flags & CLONE_VFORK)) {
        EndHostTlsSharing();
      }
      if (separate_process) {
        ScopedErrno scoped_errno;
        optimizer->EndSharedClone(/* still_shared= */ pid != -1 && !(flags & CLONE_VFORK));
      }
    }
    // endregion
    if (pid != -1) {
      CHECK_EQ(0, sem_wait(&info.sem));  // Wait with blocked signals to avoid EINTR.
    }
    // region digitalis
#if defined(__GLIBC__)
    if (on_pthread && pid != -1) {
      pid = info.tid;
    }
#endif
    // endregion
  }

  if (pid == -1) {
    GuestThread::Destroy(info.thread);
  }

  sem_destroy(&info.sem);
  return pid;
}

}  // namespace berberis
