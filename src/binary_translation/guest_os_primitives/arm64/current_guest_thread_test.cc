// GetCurrentGuestThread() remembers its answer in host TLS. It must do so on ordinary threads, and
// must not hand out another thread's GuestThread where host TLS is shared (raw CLONE_VM clones) or
// copied (fork).

#include "gtest/gtest.h"

#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstdint>
#include <functional>

#include "berberis/base/gettid.h"
#include "berberis/guest_abi/function_wrappers.h"
#include "berberis/guest_os_primitives/guest_map_shadow.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime/berberis.h"

#include "guest_thread_manager_impl.h"
#include "guest_thread_map.h"

namespace berberis {

namespace {

// Each test marks or replaces the TLS of the thread it runs on.
void RunOnNewThread(std::function<void()> body) {
  pthread_t thread;
  ASSERT_EQ(0,
            pthread_create(
                &thread,
                nullptr,
                [](void* arg) -> void* {
                  InitBerberis();
                  (*static_cast<std::function<void()>*>(arg))();
                  return nullptr;
                },
                &body));
  ASSERT_EQ(0, pthread_join(thread, nullptr));
}

// Whether the current thread is found without the thread table.
bool IsRememberedInTls() {
  GuestThreadMap* map = GuestThreadMap::GetInstance();
  GuestThread* thread = GetCurrentGuestThread();
  map->RemoveThread(GettidSyscall());
  bool attached = false;
  GuestThread* found = AttachCurrentThread(false, &attached);
  if (attached) {
    DetachCurrentThread();
  }
  map->InsertThread(GettidSyscall(), thread);
  return found == thread;
}

struct CloneResult {
  std::atomic<pid_t> tid = 0;
  std::atomic<uint32_t> release = 1;
  GuestThread* thread = nullptr;
  GuestThread* thread_in_table = nullptr;
};

void RecordClone(CloneResult* result) {
  result->thread = GetCurrentGuestThread();
  result->thread_in_table = GuestThreadMap::GetInstance()->FindThread(GettidSyscall());
  result->tid = GettidSyscall();
  while (result->release == 0) {
    sched_yield();
  }
}

pid_t Clone(int flags, CloneResult* result, std::atomic<pid_t>* child_tid) {
  static const uint32_t code[] = {
      0xd4000001,  // svc #0 (the clone, skipped)
      0xaa0103e0,  // mov x0, x1
      0xd63f0040,  // blr x2
      0xd2800000,  // mov x0, #0
      0xd2800ba8,  // mov x8, #93 (__NR_exit)
      0xd4000001,  // svc #0
  };
  alignas(16) static uint8_t stack[64 * 1024];
  GuestMapShadow::GetInstance()->SetExecutable(ToGuestAddr(code), sizeof(code));
  WrapHostFunction(RecordClone, "RecordClone");
  GuestThread* parent = GetCurrentGuestThread();
  auto& cpu = parent->state()->cpu;
  cpu.insn_addr = ToGuestAddr(code);
  cpu.x[1] = ToGuestAddr(result);
  cpu.x[2] = ToGuestAddr(RecordClone);
  return CloneGuestThread(
      parent, flags, ToGuestAddr(stack + sizeof(stack)), 0, 0, ToGuestAddr(child_tid));
}

TEST(CurrentGuestThread, IsRememberedInTls) {
  RunOnNewThread([] {
    GuestThread* thread = GetCurrentGuestThread();
    EXPECT_EQ(thread, GuestThreadMap::GetInstance()->FindThread(GettidSyscall()));
    EXPECT_TRUE(IsRememberedInTls());
    bool attached = true;
    EXPECT_EQ(thread, AttachCurrentThread(false, &attached));
    EXPECT_FALSE(attached);
  });
}

TEST(CurrentGuestThread, IsForgottenOnDetach) {
  RunOnNewThread([] {
    for (int i = 0; i < 2; i++) {
      bool attached = false;
      GuestThread* thread = AttachCurrentThread(false, &attached);
      EXPECT_TRUE(attached);
      EXPECT_EQ(thread, GetCurrentGuestThread());
      DetachCurrentThread();
    }
  });
}

TEST(CurrentGuestThread, RawCloneIsNotMistakenForItsParent) {
  RunOnNewThread([] {
    GuestThread* parent = GetCurrentGuestThread();
    CloneResult result;
    result.release = 0;
    std::atomic<pid_t> child_tid = 1;
    pid_t tid = Clone(CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD |
                          CLONE_SYSVSEM | CLONE_CHILD_CLEARTID,
                      &result,
                      &child_tid);
    ASSERT_GT(tid, 0);
    while (result.tid == 0) {
      sched_yield();
    }
    // Both are running.
    EXPECT_EQ(parent, GetCurrentGuestThread());
    result.release = 1;
    while (pid_t value = child_tid) {
      syscall(SYS_futex, &child_tid, FUTEX_WAIT, value, nullptr, nullptr, 0);
    }
    EXPECT_EQ(tid, result.tid);
    EXPECT_NE(nullptr, result.thread);
    EXPECT_NE(parent, result.thread);
    EXPECT_EQ(result.thread_in_table, result.thread);
    EXPECT_EQ(parent, GetCurrentGuestThread());
  });
}

TEST(CurrentGuestThread, VforkChildIsNotMistakenForItsParent) {
  RunOnNewThread([] {
    GuestThread* parent = GetCurrentGuestThread();
    CloneResult result;
    pid_t pid = Clone(CLONE_VM | CLONE_VFORK | SIGCHLD, &result, nullptr);
    ASSERT_GT(pid, 0);
    ASSERT_EQ(pid, waitpid(pid, nullptr, 0));
    EXPECT_EQ(pid, result.tid);
    EXPECT_NE(nullptr, result.thread);
    EXPECT_NE(parent, result.thread);
    EXPECT_EQ(result.thread_in_table, result.thread);
    EXPECT_EQ(parent, GetCurrentGuestThread());
    // The child is gone, so host TLS tells the thread again.
    EXPECT_TRUE(IsRememberedInTls());
  });
}

// Runs check in the child of make_child.
void ExpectInChild(const std::function<pid_t()>& make_child, const std::function<bool()>& check) {
  pid_t pid = make_child();
  if (pid == 0) {
    _exit(check() ? 0 : 1);
  }
  ASSERT_GT(pid, 0);
  int status = -1;
  ASSERT_EQ(pid, waitpid(pid, &status, 0));
  EXPECT_TRUE(WIFEXITED(status) && WEXITSTATUS(status) == 0) << status;
}

TEST(CurrentGuestThread, HostForkAttachesAnew) {
  RunOnNewThread([] {
    GuestThread* parent = GetCurrentGuestThread();
    ExpectInChild(fork, [parent] {
      GuestThread* thread = GetCurrentGuestThread();
      return thread != parent &&
             thread == GuestThreadMap::GetInstance()->FindThread(GettidSyscall());
    });
    EXPECT_EQ(parent, GetCurrentGuestThread());
  });
}

TEST(CurrentGuestThread, GuestForkKeepsGuestThread) {
  RunOnNewThread([] {
    GuestThread* parent = GetCurrentGuestThread();
    ExpectInChild([parent] { return CloneGuestThread(parent, SIGCHLD, 0, 0, 0, 0); },
                  [parent] { return GetCurrentGuestThread() == parent && IsRememberedInTls(); });
    EXPECT_EQ(parent, GetCurrentGuestThread());
  });
}

}  // namespace

}  // namespace berberis
