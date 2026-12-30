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

#ifndef BERBERIS_GUEST_OS_PRIMITIVES_GUEST_THREAD_MANAGER_H_
#define BERBERIS_GUEST_OS_PRIMITIVES_GUEST_THREAD_MANAGER_H_

// region digitalis
#include <pthread.h>  // pthread_t
// endregion

#include "berberis/guest_os_primitives/guest_thread.h"

namespace berberis {

void InitGuestThreadManager(ForkFileLocks files);

GuestThread* GetCurrentGuestThread();

void ResetCurrentGuestThreadAfterFork(GuestThread* thread);

bool GetGuestThreadAttr(pid_t tid,
                        GuestAddr* stack_base,
                        size_t* stack_size,
                        size_t* guard_size,
                        int* error);

void ExitCurrentThread(int status);

// Ensure guest threads don't run obsolete code.
void FlushGuestCodeCache();

// region digitalis
// With glibc-host-thread-id-handoff: the host pthread_t of a guest pthread_t (the thread's record,
// see GuestThread::GetGlibcHostPthreadRecord). Other values come back unchanged.
pthread_t ToHostPthread(pthread_t guest_thread);
// The host has joined or detached guest_thread: its record may go once the thread has exited.
void ReleaseGuestPthread(pthread_t guest_thread);

// The guest thread for a call that native code makes, which nobody has told us about. That code may
// be the child of a vfork(): it runs on the memory and the TLS of the thread that has made it. This
// one goes on with both once the child has called _exit or execve, without having left the call. So
// such a child gets a guest thread of its own, for as long as the call takes, and leaves nothing
// behind that the parent could take for its own. All others get GetCurrentGuestThread().
class ScopedNativeCallGuestThread {
 public:
  ScopedNativeCallGuestThread();
  ~ScopedNativeCallGuestThread();
  ScopedNativeCallGuestThread(const ScopedNativeCallGuestThread&) = delete;
  ScopedNativeCallGuestThread& operator=(const ScopedNativeCallGuestThread&) = delete;

  [[nodiscard]] GuestThread* get() const { return thread_; }

 private:
  GuestThread* thread_;
  bool is_temporary_ = false;
};

// Call with the current guest thread when a native function returns that may have called fork(): if
// this is the child now, it stays the same guest thread.
void KeepGuestThreadAfterNativeCall(GuestThread* thread);
// endregion

}  // namespace berberis

#endif  // BERBERIS_GUEST_OS_PRIMITIVES_GUEST_THREAD_MANAGER_H_
