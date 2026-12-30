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

// Calls between native code and guest code by the plain address of the function, without a wrapper.
//
// On a device both are ARM64, so a library may put the address of one of its functions into the GOT
// of a system library, and have that function call the one it replaced. Here the system library is
// x86_64 code. RedirectNativeCallToGuest gets its call to berberis_entry_NativeCallsGuest, and
// CallNativeFunction is the way back.
//
// Nobody knows the type of the function, so all registers and part of the stack are passed on:
//
//   x86_64 (System V)              ARM64 (AAPCS64)
//   rdi rsi rdx rcx r8 r9          x0 - x5
//   stack words 0 and 1            x6 x7
//   stack words from 2             stack words from 0
//   xmm0 - xmm7                    v0 - v7
//   rax rdx xmm0 xmm1 (results)    x0 x1 v0 v1
//
// This is exact for up to 8 floating point arguments and any number of integers and pointers, also
// for a variable number of arguments, which Linux passes like named ones on ARM64. For those x86_64
// has the number of vector registers in al: it is not needed one way and the maximum the other way.
// What the two ABIs do too differently for this are more than 8 floating point arguments, long
// double, va_list, structs that are passed by value or returned in memory, and those structs in
// registers for which the two do not take the same ones: {float, float} is all in xmm0, but in v0
// and v1, and {int64_t, double} in rax and xmm0, but in x0 and x1. Even these arrive unchanged if
// the guest function only passes on what it got: then both mappings cancel out.

#include "berberis/runtime_library/runtime_library.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>

#include <unistd.h>

#include "berberis/base/bit_util.h"
#include "berberis/base/host_signal.h"
#include "berberis/base/logging.h"
#include "berberis/base/mmap.h"
#include "berberis/base/scoped_errno.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_os_primitives/guest_thread.h"
#include "berberis/guest_os_primitives/guest_thread_manager.h"
#include "berberis/guest_os_primitives/scoped_pending_signals.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime_primitives/virtual_guest_call_frame.h"

namespace berberis {

namespace {

constexpr size_t kNumRegisterArgs = 6;
constexpr size_t kNumSimdArgs = 8;
// Stack words of an x86_64 call. The first two are in registers on ARM64.
constexpr size_t kNumStackArgs = 32;
constexpr size_t kNumStackArgsInGuestRegisters = 2;

struct NativeCallRegisters {
  uint64_t general[kNumRegisterArgs];  // Afterwards the first two are results.
  __uint128_t simd[kNumSimdArgs];      // Same here.
};

static_assert(offsetof(NativeCallRegisters, general) == 0);
static_assert(offsetof(NativeCallRegisters, simd) % 16 == 0);

// These are most likely more words than there are arguments. So near the end of a stack they may
// not all be mapped. The others are 0.
void ReadStackArgs(uint64_t* args, uintptr_t stack, size_t num_args) {
  auto* to = reinterpret_cast<char*>(args);
  size_t size = num_args * sizeof(uint64_t);
  memset(to, 0, size);
  while (size > 0) {
    if (!IsReadable(reinterpret_cast<void*>(AlignDown(stack, kPageSize)))) {
      return;
    }
    const size_t chunk = std::min(size, kPageSize - stack % kPageSize);
    memcpy(to, reinterpret_cast<void*>(stack), chunk);
    to += chunk;
    stack += chunk;
    size -= chunk;
  }
}

// One line per process, as a sign that an app depends on this.
void LogFirstCall(GuestAddr pc, uintptr_t return_address) {
  static std::atomic<bool> logged = false;
  if (!logged.exchange(true, std::memory_order_relaxed)) {
    TRACE_AND_ALOGI("Native code at %p calls guest function %p by its address",
                    reinterpret_cast<void*>(return_address),
                    ToHostAddr<void>(pc));
  }
}

}  // namespace

extern "C" {

// stack points to the return address, with the stack arguments behind it.
__attribute__((used, __visibility__("hidden"))) void berberis_RunNativeCallToGuest(
    GuestAddr pc,
    NativeCallRegisters* registers,
    const uintptr_t* stack) {
  // The guest shares errno with native code. Neither attaching the thread nor anything else here
  // may change what the caller left there, or what the guest function leaves there.
  const int caller_errno = errno;
  uint64_t stack_args[kNumStackArgs];
  ReadStackArgs(stack_args, reinterpret_cast<uintptr_t>(stack + 1), kNumStackArgs);

  int guest_errno;
  {
    ScopedNativeCallGuestThread scoped_thread;
    GuestThread* thread = scoped_thread.get();
    ThreadState* state = thread->state();
    CPUState& cpu = state->cpu;
    ScopedPendingSignalsEnabler scoped_pending_signals_enabler(thread);
    // Only now guest signal handlers have to wait. One that runs while this holds a lock of liblog
    // or libc++ could need the same.
    LogFirstCall(pc, *stack);
    ScopedVirtualGuestCallFrame virtual_guest_call_frame(&cpu, pc);

    constexpr size_t kInRegisters = kNumStackArgsInGuestRegisters * sizeof(uint64_t);
    memcpy(cpu.x, registers->general, sizeof(registers->general));
    memcpy(cpu.x + kNumRegisterArgs, stack_args, kInRegisters);
    memcpy(cpu.v, registers->simd, sizeof(registers->simd));
    cpu.sp = AlignDown(cpu.sp - (sizeof(stack_args) - kInRegisters), 16);
    memcpy(ToHostAddr<void>(cpu.sp),
           stack_args + kNumStackArgsInGuestRegisters,
           sizeof(stack_args) - kInRegisters);

    errno = caller_errno;
    ExecuteGuestCall(state, /* called_by_address= */ true);
    guest_errno = errno;
    FencePendingStlr(state);

    memcpy(registers->general, cpu.x, 2 * sizeof(cpu.x[0]));
    memcpy(registers->simd, cpu.v, 2 * sizeof(cpu.v[0]));
  }
  errno = guest_errno;
}

// The return address of the native caller is on top of the stack. r11 has no meaning in a call, so
// here it is the address of the guest function.
[[gnu::naked]] [[gnu::noinline]] void berberis_entry_NativeCallsGuest() {
  // clang-format off
  asm(
    "push %%rbp\n"
    "mov %%rsp, %%rbp\n"
    "sub %[Size], %%rsp\n"
    "and $-16, %%rsp\n"

    "mov %%rdi, 0(%%rsp)\n"
    "mov %%rsi, 8(%%rsp)\n"
    "mov %%rdx, 16(%%rsp)\n"
    "mov %%rcx, 24(%%rsp)\n"
    "mov %%r8, 32(%%rsp)\n"
    "mov %%r9, 40(%%rsp)\n"
    "movaps %%xmm0, 0+%c[Simd](%%rsp)\n"
    "movaps %%xmm1, 16+%c[Simd](%%rsp)\n"
    "movaps %%xmm2, 32+%c[Simd](%%rsp)\n"
    "movaps %%xmm3, 48+%c[Simd](%%rsp)\n"
    "movaps %%xmm4, 64+%c[Simd](%%rsp)\n"
    "movaps %%xmm5, 80+%c[Simd](%%rsp)\n"
    "movaps %%xmm6, 96+%c[Simd](%%rsp)\n"
    "movaps %%xmm7, 112+%c[Simd](%%rsp)\n"

    "mov %%r11, %%rdi\n"
    "mov %%rsp, %%rsi\n"
    "lea 8(%%rbp), %%rdx\n"
    "call berberis_RunNativeCallToGuest\n"

    "mov 0(%%rsp), %%rax\n"
    "mov 8(%%rsp), %%rdx\n"
    "movaps 0+%c[Simd](%%rsp), %%xmm0\n"
    "movaps 16+%c[Simd](%%rsp), %%xmm1\n"

    "leave\n"
    "ret\n"
    ::[Size] "i"(sizeof(NativeCallRegisters)),
    [Simd] "i"(offsetof(NativeCallRegisters, simd)));
  // clang-format on
}

// Calls function with these registers and copies kNumStackArgs words to its stack.
[[gnu::naked]] [[gnu::noinline]] static void berberis_CallNativeFunction(
    void* /* function: rdi */,
    NativeCallRegisters* /* registers: rsi */,
    const uint64_t* /* stack_args: rdx */) {
  // clang-format off
  asm(
    "push %%rbp\n"
    "mov %%rsp, %%rbp\n"
    "push %%rbx\n"
    "sub $8, %%rsp\n"
    "mov %%rsi, %%rbx\n"
    "mov %%rdi, %%r11\n"

    // The stack is aligned on 16 now, and has to be so at the call.
    "sub %[StackSize], %%rsp\n"
    "mov %%rdx, %%rsi\n"
    "mov %%rsp, %%rdi\n"
    "mov %[StackWords], %%ecx\n"
    "rep movsq\n"

    "mov 0(%%rbx), %%rdi\n"
    "mov 8(%%rbx), %%rsi\n"
    "mov 16(%%rbx), %%rdx\n"
    "mov 24(%%rbx), %%rcx\n"
    "mov 32(%%rbx), %%r8\n"
    "mov 40(%%rbx), %%r9\n"
    "movaps 0+%c[Simd](%%rbx), %%xmm0\n"
    "movaps 16+%c[Simd](%%rbx), %%xmm1\n"
    "movaps 32+%c[Simd](%%rbx), %%xmm2\n"
    "movaps 48+%c[Simd](%%rbx), %%xmm3\n"
    "movaps 64+%c[Simd](%%rbx), %%xmm4\n"
    "movaps 80+%c[Simd](%%rbx), %%xmm5\n"
    "movaps 96+%c[Simd](%%rbx), %%xmm6\n"
    "movaps 112+%c[Simd](%%rbx), %%xmm7\n"
    "mov %[SimdArgs], %%eax\n"
    "call *%%r11\n"

    "mov %%rax, 0(%%rbx)\n"
    "mov %%rdx, 8(%%rbx)\n"
    "movaps %%xmm0, 0+%c[Simd](%%rbx)\n"
    "movaps %%xmm1, 16+%c[Simd](%%rbx)\n"

    "mov -8(%%rbp), %%rbx\n"
    "leave\n"
    "ret\n"
    ::[StackSize] "i"(kNumStackArgs * sizeof(uint64_t)),
    [StackWords] "i"(kNumStackArgs),
    [SimdArgs] "i"(kNumSimdArgs),
    [Simd] "i"(offsetof(NativeCallRegisters, simd)));
  // clang-format on
}

}  // extern "C"

static_assert(kNumStackArgs % 2 == 0, "berberis_CallNativeFunction would not align the stack");

void CallNativeFunction(ThreadState* state) {
  CPUState& cpu = state->cpu;
  alignas(16) NativeCallRegisters registers;
  memcpy(registers.general, cpu.x, sizeof(registers.general));
  memcpy(registers.simd, cpu.v, sizeof(registers.simd));

  uint64_t stack_args[kNumStackArgs];
  std::copy_n(cpu.x + kNumRegisterArgs, kNumStackArgsInGuestRegisters, stack_args);
  const int guest_errno = errno;
  ReadStackArgs(stack_args + kNumStackArgsInGuestRegisters,
                cpu.sp,
                kNumStackArgs - kNumStackArgsInGuestRegisters);
  FencePendingStlr(state);

  void* function = ToHostAddr<void>(cpu.insn_addr);
  // The child would return from here and call other functions, before the parent does the same on
  // the stack they share. It may as well be the child of a fork().
  if (function == reinterpret_cast<void*>(&vfork)) {
    function = reinterpret_cast<void*>(&fork);
  }
  errno = guest_errno;
  berberis_CallNativeFunction(function, &registers, stack_args);
  {
    ScopedErrno scoped_errno;
    KeepGuestThreadAfterNativeCall(GetGuestThread(*state));
  }

  memcpy(cpu.x, registers.general, 2 * sizeof(cpu.x[0]));
  memcpy(cpu.v, registers.simd, 2 * sizeof(cpu.v[0]));
  cpu.insn_addr = cpu.x[30];
}

}  // namespace berberis
