/*
 * Copyright (C) 2014 The Android Open Source Project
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

#include <setjmp.h>
#include <signal.h>
#include <sys/syscall.h>
#include <sys/ucontext.h>
#include <unistd.h>

#include <cstdint>
#include <cstdio>
#include <initializer_list>

#include "berberis/ndk_program_tests/scoped_sigaction.h"

namespace {

volatile sig_atomic_t g_sent;
volatile sig_atomic_t g_signo;
volatile sig_atomic_t g_code;
volatile sig_atomic_t g_address_matches_pc;
volatile sig_atomic_t g_sender;

void CaptureInstructionSignal(int sig, siginfo_t* info, void* raw) {
  g_signo = info->si_signo == sig ? sig : 0;
  g_code = info->si_code;
  if (g_sent) {
    g_sender = info->si_pid;
    return;
  }
  auto& pc = static_cast<ucontext_t*>(raw)->uc_mcontext.pc;
  g_address_matches_pc = reinterpret_cast<uintptr_t>(info->si_addr) == pc;
  pc += 4;
}

TEST(Signal, Arm64InstructionTrapsAndTgkill) {
  struct sigaction sa{};
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sa.sa_sigaction = CaptureInstructionSignal;
  ScopedSigaction ill(SIGILL, &sa);
  ScopedSigaction trap(SIGTRAP, &sa);

  g_sent = 0;
  asm volatile(".inst 0x00000001");  // udf #1
  EXPECT_EQ(g_signo, SIGILL);
  EXPECT_EQ(g_code, ILL_ILLOPC);
  EXPECT_EQ(g_address_matches_pc, 1);
  g_signo = 0;
  asm volatile("hlt #0");
  EXPECT_EQ(g_signo, SIGILL);
  EXPECT_EQ(g_code, ILL_ILLOPC);
  EXPECT_EQ(g_address_matches_pc, 1);
  g_signo = 0;
  asm volatile(".inst 0xd4200004");  // reserved, not BRK
  EXPECT_EQ(g_signo, SIGILL);
  EXPECT_EQ(g_code, ILL_ILLOPC);
  EXPECT_EQ(g_address_matches_pc, 1);
  asm volatile("brk #1");
  EXPECT_EQ(g_signo, SIGTRAP);
  EXPECT_EQ(g_code, TRAP_BRKPT);
  EXPECT_EQ(g_address_matches_pc, 1);

  g_sent = 1;
  for (int sig : {SIGILL, SIGTRAP}) {
    g_signo = 0;
    ASSERT_EQ(syscall(SYS_tgkill, getpid(), syscall(SYS_gettid), sig), 0);
    EXPECT_EQ(g_signo, sig);
    EXPECT_EQ(g_code, SI_TKILL);
    EXPECT_EQ(g_sender, getpid());
  }
}

sigjmp_buf g_recover_arm64;

extern "C" char illegal_instruction_arm64;

void SigillSignalHandlerArm64(int /* sig */, siginfo_t* /* info */, void* ctx) {
  fprintf(stderr, "SIGILL caught\n");
  // Warning: do not use ASSERT, so that we recover with longjump unconditionally.
  // Otherwise we'll be looping executing illegal instruction.
  EXPECT_EQ(static_cast<ucontext*>(ctx)->uc_mcontext.pc,
            reinterpret_cast<unsigned long>(&illegal_instruction_arm64));
  longjmp(g_recover_arm64, 1);
}

TEST(Signal, SigillArm64) {
  struct sigaction sa;
  sa.sa_flags = SA_SIGINFO;
  sigemptyset(&sa.sa_mask);
  sa.sa_sigaction = SigillSignalHandlerArm64;
  ScopedSigaction scoped_sa(SIGILL, &sa);

  if (setjmp(g_recover_arm64) == 0) {
    fprintf(stderr, "Executing invalid ARM instruction\n");
    asm volatile(
        ".align 8\n"
        ".globl illegal_instruction_arm64\n"
        "illegal_instruction_arm64:\n"
        ".4byte 0x0\n");
    fprintf(stderr, "Bug, recover from SIGILL shall come as longjump()\n");
    EXPECT_TRUE(0);
  } else {
    fprintf(stderr, "Recovered, test passed\n");
  }
}

}  // namespace
