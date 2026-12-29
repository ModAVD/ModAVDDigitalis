/*
 * Copyright (C) 2019 The Android Open Source Project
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

#include <bit>
#include <cerrno>
#include <cstdint>

#if defined(__i386__)
#include "berberis/assembler/x86_32.h"
#elif defined(__x86_64__)
#include "berberis/assembler/x86_64.h"
#endif

#include "berberis/assembler/machine_code.h"
#include "berberis/code_gen_lib/gen_adaptor.h"
#include "berberis/code_gen_lib/gen_wrapper.h"
#include "berberis/guest_abi/guest_arguments.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/scoped_exec_region.h"
#include "berberis/test_utils/testing_run_generated_code.h"

namespace berberis {

namespace {

bool g_called;
uint32_t g_arg;
ThreadState g_state{};
uint32_t g_insn;
uint32_t g_ret_insn;
#if defined(__x86_64__)
// Ensure instrument_data has a nonzero low byte, making an over-wide
// residence store visible. The pointer is opaque and never dereferenced.
alignas(256) uint8_t g_instrumentation_dummy[2];
#endif

void TestTrampoline(void* arg, ThreadState* state) {
  g_called = true;
  ASSERT_EQ(&g_arg, arg);
  ASSERT_EQ(&g_state, state);
  ASSERT_EQ(g_state.cpu.insn_addr, ToGuestAddr(&g_insn));
  ASSERT_EQ(GetLinkRegister(g_state.cpu), ToGuestAddr(&g_ret_insn));
}

TEST(CodeGenLib, GenTrampolineAdaptor) {
  MachineCode machine_code;

  GenTrampolineAdaptor(
      &machine_code, ToGuestAddr(&g_insn), AsHostCode(TestTrampoline), &g_arg, "TestTrampoline");

  ScopedExecRegion exec(&machine_code);

  g_called = false;
  g_state.cpu.insn_addr = 0;
  SetLinkRegister(g_state.cpu, ToGuestAddr(&g_ret_insn));

  TestingRunGeneratedCode(&g_state, exec.get(), ToGuestAddr(&g_ret_insn));

  ASSERT_TRUE(g_called);
  ASSERT_EQ(g_state.cpu.insn_addr, ToGuestAddr(&g_ret_insn));
}

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64) && defined(__x86_64__)
void CheckDirectVoidArgs(void* a, int32_t b, uint64_t c, uint32_t d, void* e, int32_t f) {
  EXPECT_EQ(&g_arg, a);
  EXPECT_EQ(-17, b);
  EXPECT_EQ(0x1234'5678'9abc'def0ULL, c);
  EXPECT_EQ(0xffff'ff11u, d);
  EXPECT_EQ(&g_insn, e);
  EXPECT_EQ(-257, f);
  EXPECT_EQ(ToGuestAddr(&g_insn), g_state.cpu.insn_addr);
  EXPECT_EQ(kOutsideGeneratedCode, g_state.residence);
  EXPECT_EQ(g_state.instrument_data, &g_instrumentation_dummy[1]);
  g_called = true;
}

TEST(CodeGenLib, GenDirectVoidTrampolineAdaptor) {
  MachineCode machine_code;
  GenDirectVoidTrampolineAdaptor(&machine_code,
                                  ToGuestAddr(&g_insn),
                                  AsHostCode(CheckDirectVoidArgs),
                                  "CheckDirectVoidArgs",
                                  DirectVoidCallSpec{6, 0b010101});
  ScopedExecRegion exec(&machine_code);
  g_called = false;
  g_state.cpu.insn_addr = 0;
  g_state.cpu.x[0] = ToGuestAddr(&g_arg);
  g_state.cpu.x[1] = 0xdead'beef'ffff'ffefULL;
  g_state.cpu.x[2] = 0x1234'5678'9abc'def0ULL;
  g_state.cpu.x[3] = 0xcafe'cafe'ffff'ff11ULL;
  g_state.cpu.x[4] = ToGuestAddr(&g_insn);
  g_state.cpu.x[5] = 0xfeed'face'ffff'feffULL;
  SetLinkRegister(g_state.cpu, ToGuestAddr(&g_ret_insn));
  void* saved_data = g_state.instrument_data;
  g_state.instrument_data = &g_instrumentation_dummy[1];
  TestingRunGeneratedCode(&g_state, exec.get(), ToGuestAddr(&g_ret_insn));
  EXPECT_EQ(g_state.instrument_data, &g_instrumentation_dummy[1]);
  g_state.instrument_data = saved_data;
  EXPECT_TRUE(g_called);
  EXPECT_EQ(ToGuestAddr(&g_ret_insn), g_state.cpu.insn_addr);
  EXPECT_EQ(ToGuestAddr(&g_arg), g_state.cpu.x[0]);
  EXPECT_EQ(0xdead'beef'ffff'ffefULL, g_state.cpu.x[1]);
}

void CheckDirectVoidStack7(void* a, int32_t b, uint64_t c, uint32_t d, void* e, uint32_t f,
                           int32_t g) {
  CheckDirectVoidArgs(a, b, c, d, e, static_cast<int32_t>(f));
  EXPECT_EQ(INT32_MIN, g);
  EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) & 15u);
}

void CheckDirectVoidStack8(void* a, int32_t b, uint64_t c, uint32_t d, void* e, int32_t f,
                           uint32_t g, uint64_t h) {
  CheckDirectVoidArgs(a, b, c, d, e, f);
  EXPECT_EQ(0x8000'0000u, g);
  EXPECT_EQ(0x1234'5678'cafe'beefULL, h);
  EXPECT_EQ(0u, reinterpret_cast<uintptr_t>(__builtin_frame_address(0)) & 15u);
}

TEST(CodeGenLib, DirectVoidStackArgumentsSevenAndEight) {
  const HostCode targets[] = {AsHostCode(CheckDirectVoidStack7), AsHostCode(CheckDirectVoidStack8)};
  const DirectVoidCallSpec specs[] = {{7, 0b00010101}, {8, 0b10010101}};
  for (unsigned i = 0; i < 2; ++i) {
    MachineCode machine_code;
    GenDirectVoidTrampolineAdaptor(&machine_code, ToGuestAddr(&g_insn), targets[i],
                                    "CheckDirectVoidStack", specs[i]);
    ScopedExecRegion exec(&machine_code);
    g_called = false;
    g_state.cpu.insn_addr = 0;
    g_state.cpu.x[0] = ToGuestAddr(&g_arg);
    g_state.cpu.x[1] = 0xdead'beef'ffff'ffefULL;
    g_state.cpu.x[2] = 0x1234'5678'9abc'def0ULL;
    g_state.cpu.x[3] = 0xcafe'cafe'ffff'ff11ULL;
    g_state.cpu.x[4] = ToGuestAddr(&g_insn);
    g_state.cpu.x[5] = 0xfeed'face'ffff'feffULL;
    g_state.cpu.x[6] = 0xa5a5'face'8000'0000ULL;
    g_state.cpu.x[7] = 0x1234'5678'cafe'beefULL;
    SetLinkRegister(g_state.cpu, ToGuestAddr(&g_ret_insn));
    void* saved_data = g_state.instrument_data;
    g_state.instrument_data = &g_instrumentation_dummy[1];
    TestingRunGeneratedCode(&g_state, exec.get(), ToGuestAddr(&g_ret_insn));
    EXPECT_EQ(g_state.instrument_data, &g_instrumentation_dummy[1]);
    g_state.instrument_data = saved_data;
    EXPECT_TRUE(g_called);
    EXPECT_EQ(ToGuestAddr(&g_ret_insn), g_state.cpu.insn_addr);
    EXPECT_EQ(0xa5a5'face'8000'0000ULL, g_state.cpu.x[6]);
    EXPECT_EQ(0x1234'5678'cafe'beefULL, g_state.cpu.x[7]);
  }
}

// Two ordinary Vulkan-shaped result calls, including the last two SysV
// stack slots. Raw 64-bit witnesses deliberately dirty the high return bits.
uint64_t DirectReturn32FenceWitness(void* a, uint32_t n, const void* p,
                                   uint32_t wait_all, uint64_t timeout) {
  EXPECT_EQ(&g_arg, a);
  EXPECT_EQ(0xfffffff1U, n);
  EXPECT_EQ(&g_insn, p);
  EXPECT_EQ(1U, wait_all);
  EXPECT_EQ(0x1234'5678'9abc'def0ULL, timeout);
  EXPECT_EQ(kOutsideGeneratedCode, g_state.residence);
  EXPECT_EQ(ToGuestAddr(&g_insn), g_state.cpu.insn_addr);
  errno = EDOM;
  g_called = true;
  return 0xdecafbad'fffffff9ULL;
}

uint64_t DirectReturn32QueryWitness(void* a, void* p, uint32_t first, uint32_t count,
                                   uint64_t size, void* data, uint64_t stride, int32_t flags) {
  EXPECT_EQ(&g_arg, a);
  EXPECT_EQ(&g_insn, p);
  EXPECT_EQ(0xfffffff1U, first);
  EXPECT_EQ(1U, count);
  EXPECT_EQ(0x1234'5678'9abc'def0ULL, size);
  EXPECT_EQ(&g_ret_insn, data);
  EXPECT_EQ(0x1'0000'0057ULL, stride);
  EXPECT_EQ(-7, flags);
  EXPECT_EQ(kOutsideGeneratedCode, g_state.residence);
  EXPECT_EQ(ToGuestAddr(&g_insn), g_state.cpu.insn_addr);
  errno = EDOM;
  g_called = true;
  return 0xdeadbeef'80000000ULL;
}

TEST(CodeGenLib, GenDirectReturn32VulkanShapes) {
  struct Case {
    HostCode callee;
    DirectReturn32CallSpec spec;
    uint64_t args[8];
    uint64_t expected;
  };
  const Case cases[] = {
      {AsHostCode(DirectReturn32FenceWitness), {5, 0x15},
       {ToGuestAddr(&g_arg), 0xdeadbeef'fffffff1ULL, ToGuestAddr(&g_insn),
        0xbeefbeef'00000001ULL, 0x12345678'9abcdef0ULL, 0x55, 0x66, 0x77},
       0xfffffff9ULL},
      {AsHostCode(DirectReturn32QueryWitness), {8, 0x73},
       {ToGuestAddr(&g_arg), ToGuestAddr(&g_insn), 0xdeadbeef'fffffff1ULL,
        0xbeefbeef'00000001ULL, 0x12345678'9abcdef0ULL, ToGuestAddr(&g_ret_insn),
        0x1'0000'0057ULL, 0xfeedface'fffffff9ULL}, 0x80000000ULL},
  };
  for (const auto& c : cases) {
    MachineCode mc;
    GenDirectReturn32TrampolineAdaptor(
        &mc, ToGuestAddr(&g_insn), c.callee, "direct_return32_witness", c.spec);
    ScopedExecRegion exec(&mc);
    g_called = false;
    g_state.cpu.insn_addr = 0;
    for (unsigned i = 0; i < 8; ++i) {
      g_state.cpu.x[i] = c.args[i];
    }
    SetLinkRegister(g_state.cpu, ToGuestAddr(&g_ret_insn));
    errno = ECHILD;
    TestingRunGeneratedCode(&g_state, exec.get(), ToGuestAddr(&g_ret_insn));
    int observed_errno = errno;
    EXPECT_TRUE(g_called);
    EXPECT_EQ(EDOM, observed_errno);
    EXPECT_EQ(c.expected, g_state.cpu.x[0]);
    for (unsigned i = 1; i < 8; ++i) {
      EXPECT_EQ(c.args[i], g_state.cpu.x[i]);
    }
    EXPECT_EQ(ToGuestAddr(&g_ret_insn), g_state.cpu.insn_addr);
    EXPECT_EQ(ToGuestAddr(&g_ret_insn), GetLinkRegister(g_state.cpu));
  }
}

// Raw ABI witness intentionally puts unrelated bits above the int result.
// The direct memcmp adaptor must materialize only its low 32 bits in x0.
uint64_t DirectMemcmpWitness(const void* a, const void* b, size_t n) {
  EXPECT_EQ(&g_arg, a);
  EXPECT_EQ(&g_insn, b);
  EXPECT_EQ(0x100000057ULL, n);
  EXPECT_EQ(kOutsideGeneratedCode, g_state.residence);
  EXPECT_EQ(ToGuestAddr(&g_insn), g_state.cpu.insn_addr);
  g_called = true;
  errno = EDOM;
  return 0xdecafbad'fffffff9ULL;
}

void* DirectMemchrWitness(const void* a, int value, size_t n) {
  EXPECT_EQ(&g_arg, a);
  EXPECT_EQ(-17, value);
  EXPECT_EQ(0x100000057ULL, n);
  EXPECT_EQ(kOutsideGeneratedCode, g_state.residence);
  EXPECT_EQ(ToGuestAddr(&g_insn), g_state.cpu.insn_addr);
  g_called = true;
  errno = EDOM;
  return &g_ret_insn;
}

size_t DirectStrlenWitness(const char* a) {
  EXPECT_EQ(ToGuestAddr(&g_arg), ToGuestAddr(a));
  EXPECT_EQ(kOutsideGeneratedCode, g_state.residence);
  EXPECT_EQ(ToGuestAddr(&g_insn), g_state.cpu.insn_addr);
  g_called = true;
  errno = EDOM;
  return 0x100000057ULL;
}

TEST(CodeGenLib, GenDirectLibcTrampolineAdaptorExactWidthAndReturn) {
  struct Case {
    DirectLibcCallKind kind;
    HostCode callee;
    uint64_t arg1;
    uint64_t expected;
  };
  const Case cases[] = {
      {DirectLibcCallKind::kMemcmp,
       AsHostCode(DirectMemcmpWitness),
       ToGuestAddr(&g_insn),
       0xfffffff9ULL},
      {DirectLibcCallKind::kMemchr,
       AsHostCode(DirectMemchrWitness),
       0xdeadbeef'ffffffefULL,
       ToGuestAddr(&g_ret_insn)},
      {DirectLibcCallKind::kStrlen,
       AsHostCode(DirectStrlenWitness),
       0x12345678'9abcdef0ULL,
       0x100000057ULL},
  };
  for (const auto& c : cases) {
    MachineCode mc;
    GenDirectLibcTrampolineAdaptor(
        &mc, ToGuestAddr(&g_insn), c.callee, "direct_libc_witness", c.kind);
    ScopedExecRegion exec(&mc);
    g_called = false;
    g_state.cpu.insn_addr = 0;
    g_state.cpu.x[0] = ToGuestAddr(&g_arg);
    g_state.cpu.x[1] = c.arg1;
    g_state.cpu.x[2] = 0x100000057ULL;
    g_state.cpu.x[3] = 0xfeedface'abcdef12ULL;
    SetLinkRegister(g_state.cpu, ToGuestAddr(&g_ret_insn));
    errno = ECHILD;
    TestingRunGeneratedCode(&g_state, exec.get(), ToGuestAddr(&g_ret_insn));
    int observed_errno = errno;
    EXPECT_TRUE(g_called);
    EXPECT_EQ(EDOM, observed_errno);
    EXPECT_EQ(c.expected, g_state.cpu.x[0]);
    EXPECT_EQ(c.arg1, g_state.cpu.x[1]);
    EXPECT_EQ(0x100000057ULL, g_state.cpu.x[2]);
    EXPECT_EQ(0xfeedface'abcdef12ULL, g_state.cpu.x[3]);
    EXPECT_EQ(ToGuestAddr(&g_ret_insn), g_state.cpu.insn_addr);
    EXPECT_EQ(ToGuestAddr(&g_ret_insn), GetLinkRegister(g_state.cpu));
  }
}
#endif

#if defined(__i386__)

void GenMoveResidenceToReg(MachineCode* machine_code) {
  x86_32::Assembler as(machine_code);
  // Perform r0 = ThreadState::residence.
  as.Movl(as.edx, {.base = as.ebp, .disp = offsetof(ThreadState, residence)});
  as.Movl({.base = as.ebp, .disp = offsetof(ThreadState, cpu.r[0])}, as.edx);
  as.Jmp(kEntryExitGeneratedCode);
}

uint32_t GetResidenceReg(const ThreadState& state) {
  return state.cpu.r[0];
}

#elif defined(__x86_64__)

void GenMoveResidenceToReg(MachineCode* machine_code) {
  x86_64::Assembler as(machine_code);
  // Perform x0 = ThreadState::residence.
  as.Movzxbq(as.rdx, {.base = as.rbp, .disp = offsetof(ThreadState, residence)});
  as.Movq({.base = as.rbp, .disp = offsetof(ThreadState, cpu.x[0])}, as.rdx);
  as.Jmp(kEntryExitGeneratedCode);
}

uint64_t GetResidenceReg(const ThreadState& state) {
  return state.cpu.x[0];
}

#endif

void CheckResidenceTrampoline(void*, ThreadState* state) {
  EXPECT_EQ(state->residence, kOutsideGeneratedCode);
#if defined(__x86_64__)
  EXPECT_EQ(state->instrument_data, &g_instrumentation_dummy[1]);
#endif
}

void AddToTranslationCache(GuestAddr guest_addr, HostCodePiece host_code_piece) {
  auto* tc = TranslationCache::GetInstance();
  GuestCodeEntry* entry = tc->AddAndLockForTranslation(guest_addr, 0);
  ASSERT_NE(entry, nullptr);
  tc->SetTranslatedAndUnlock(
      guest_addr, entry, 1, GuestCodeEntry::Kind::kSpecialHandler, host_code_piece);
}

TEST(CodeGenLib, GenTrampolineAdaptorResidence) {
  MachineCode trampoline_adaptor;
  GenTrampolineAdaptor(&trampoline_adaptor,
                       ToGuestAddr(&g_insn),
                       AsHostCode(CheckResidenceTrampoline),
                       nullptr,
                       nullptr);
  ScopedExecRegion trampoline_exec(&trampoline_adaptor);

  // Trampoline returns to generated code, so we generate some.
  MachineCode generated_code;
  GenMoveResidenceToReg(&generated_code);
  ScopedExecRegion generated_code_exec(&generated_code);

  AddToTranslationCache(ToGuestAddr(&g_ret_insn),
                        {generated_code_exec.GetHostCodeAddr(), generated_code.install_size()});

  g_state.cpu.insn_addr = 0;
  SetLinkRegister(g_state.cpu, ToGuestAddr(&g_ret_insn));
  EXPECT_EQ(g_state.residence, kOutsideGeneratedCode);
#if defined(__x86_64__)
  void* saved_data = g_state.instrument_data;
  g_state.instrument_data = &g_instrumentation_dummy[1];
#endif

  berberis_RunGeneratedCode(&g_state, trampoline_exec.get());
#if defined(__x86_64__)
  EXPECT_EQ(g_state.instrument_data, &g_instrumentation_dummy[1]);
  g_state.instrument_data = saved_data;
#endif

  EXPECT_EQ(g_state.residence, kOutsideGeneratedCode);
  EXPECT_EQ(g_state.cpu.insn_addr, ToGuestAddr(&g_ret_insn));
  EXPECT_EQ(GetResidenceReg(g_state), kInsideGeneratedCode);

  TranslationCache::GetInstance()->InvalidateGuestRange(ToGuestAddr(&g_ret_insn),
                                                        ToGuestAddr(&g_ret_insn) + 1);
}

void TestRunner2(GuestAddr pc, GuestArgumentBuffer* buf) {
  g_called = true;
  ASSERT_EQ(pc, ToGuestAddr(&g_insn));
  ASSERT_NE(nullptr, buf);
  ASSERT_EQ(1, buf->argc);
  ASSERT_EQ(0, buf->resc);
  ASSERT_EQ(1234u, buf->argv[0]);
}

TEST(CodeGenLib, GenWrapGuestFunction) {
  MachineCode machine_code;

  GenWrapGuestFunction(
      &machine_code, ToGuestAddr(&g_insn), "vi", AsHostCode(TestRunner2), "TestRunner2");

  ScopedExecRegion exec(&machine_code);

  g_called = false;
  exec.get<void(int)>()(1234);

  ASSERT_TRUE(g_called);
}

void Run10Int8(GuestAddr pc, GuestArgumentBuffer* buf) {
  ASSERT_EQ(ToGuestAddr(&g_insn), pc);
  ASSERT_NE(buf, nullptr);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM)
  ASSERT_EQ(buf->argc, 10);
  ASSERT_EQ(buf->resc, 1);
  // For 8-bit parameters, only least-significant bits are defined!
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[0]), 0U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[1]), 0xffU);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[2]), 2U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[3]), 3U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[4]), 4U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[5]), 5U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[6]), 6U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[7]), 0xf9U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[8]), 0xf8U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[9]), 9U);
  buf->argv[0] = 0xf6;
#elif defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  ASSERT_EQ(buf->argc, 8);
  ASSERT_EQ(buf->stack_argc, 16);
  ASSERT_EQ(buf->resc, 1);
  // For 8-bit parameters, only least-significant bits are defined!
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[0]), 0U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[1]), 0xffU);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[2]), 2U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[3]), 3U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[4]), 4U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[5]), 5U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[6]), 6U);
  ASSERT_EQ(static_cast<uint8_t>(buf->argv[7]), 0xf9U);
  ASSERT_EQ(static_cast<uint8_t>(buf->stack_argv[0]), 0xf8U);
  ASSERT_EQ(static_cast<uint8_t>(buf->stack_argv[1]), 9U);
  buf->argv[0] = 0xf6;
#else
#error "Unknown guest arch"
#endif
}

TEST(CodeGenLib, GenWrapGuestFunction_Run10Int8) {
  MachineCode machine_code;

  GenWrapGuestFunction(
      &machine_code, ToGuestAddr(&g_insn), "bbbbbbbbbbb", AsHostCode(Run10Int8), "Run10Int8");

  ScopedExecRegion exec(&machine_code);

  using Func =
      int8_t(int8_t, int8_t, int8_t, int8_t, int8_t, int8_t, int8_t, int8_t, int8_t, int8_t);
  int8_t res = exec.get<Func>()(0, -1, 2, 3, 4, 5, 6, -7, -8, 9);
  ASSERT_EQ(res, -10);
}

void Run10Int(GuestAddr pc, GuestArgumentBuffer* buf) {
  ASSERT_EQ(pc, ToGuestAddr(&g_insn));
  ASSERT_NE(nullptr, buf);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM)
  ASSERT_EQ(10, buf->argc);
  ASSERT_EQ(1, buf->resc);
  ASSERT_EQ(0u, buf->argv[0]);
  ASSERT_EQ(1u, buf->argv[1]);
  ASSERT_EQ(2u, buf->argv[2]);
  ASSERT_EQ(3u, buf->argv[3]);
  ASSERT_EQ(4u, buf->argv[4]);
  ASSERT_EQ(5u, buf->argv[5]);
  ASSERT_EQ(6u, buf->argv[6]);
  ASSERT_EQ(7u, buf->argv[7]);
  ASSERT_EQ(8u, buf->argv[8]);
  ASSERT_EQ(9u, buf->argv[9]);
  buf->argv[0] = 45;
#elif defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  ASSERT_EQ(8, buf->argc);
  ASSERT_EQ(16, buf->stack_argc);
  ASSERT_EQ(1, buf->resc);
  // For 32-bit parameters, only least-significant bits are defined!
  ASSERT_EQ(0u, static_cast<uint32_t>(buf->argv[0]));
  ASSERT_EQ(1u, static_cast<uint32_t>(buf->argv[1]));
  ASSERT_EQ(2u, static_cast<uint32_t>(buf->argv[2]));
  ASSERT_EQ(3u, static_cast<uint32_t>(buf->argv[3]));
  ASSERT_EQ(4u, static_cast<uint32_t>(buf->argv[4]));
  ASSERT_EQ(5u, static_cast<uint32_t>(buf->argv[5]));
  ASSERT_EQ(6u, static_cast<uint32_t>(buf->argv[6]));
  ASSERT_EQ(7u, static_cast<uint32_t>(buf->argv[7]));
  ASSERT_EQ(8u, static_cast<uint32_t>(buf->stack_argv[0]));
  ASSERT_EQ(9u, static_cast<uint32_t>(buf->stack_argv[1]));
  buf->argv[0] = 45;
#else
#error "Unknown guest arch"
#endif
}

TEST(CodeGenLib, GenWrapGuestFunction_Run10Int) {
  MachineCode machine_code;

  GenWrapGuestFunction(
      &machine_code, ToGuestAddr(&g_insn), "iiiiiiiiiii", AsHostCode(Run10Int), "Run10Int");

  ScopedExecRegion exec(&machine_code);

  using Func = int(int, int, int, int, int, int, int, int, int, int);
  int res = exec.get<Func>()(0, 1, 2, 3, 4, 5, 6, 7, 8, 9);
  ASSERT_EQ(45, res);
}

void Run10Fp(GuestAddr pc, GuestArgumentBuffer* buf) {
  static_assert(sizeof(float) == sizeof(uint32_t));
  ASSERT_EQ(pc, ToGuestAddr(&g_insn));
  ASSERT_NE(nullptr, buf);
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM)
  ASSERT_EQ(10, buf->argc);
  ASSERT_EQ(1, buf->resc);
  ASSERT_FLOAT_EQ(0.0f, std::bit_cast<float>(buf->argv[0]));
  ASSERT_FLOAT_EQ(1.1f, std::bit_cast<float>(buf->argv[1]));
  ASSERT_FLOAT_EQ(2.2f, std::bit_cast<float>(buf->argv[2]));
  ASSERT_FLOAT_EQ(3.3f, std::bit_cast<float>(buf->argv[3]));
  ASSERT_FLOAT_EQ(4.4f, std::bit_cast<float>(buf->argv[4]));
  ASSERT_FLOAT_EQ(5.5f, std::bit_cast<float>(buf->argv[5]));
  ASSERT_FLOAT_EQ(6.6f, std::bit_cast<float>(buf->argv[6]));
  ASSERT_FLOAT_EQ(7.7f, std::bit_cast<float>(buf->argv[7]));
  ASSERT_FLOAT_EQ(8.8f, std::bit_cast<float>(buf->argv[8]));
  ASSERT_FLOAT_EQ(9.9f, std::bit_cast<float>(buf->argv[9]));
  buf->argv[0] = std::bit_cast<uint32_t>(45.45f);
#elif defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  ASSERT_EQ(0, buf->argc);
  ASSERT_EQ(8, buf->simd_argc);
  ASSERT_EQ(16, buf->stack_argc);
  ASSERT_EQ(0, buf->resc);
  ASSERT_EQ(1, buf->simd_resc);
  // For 32-bit parameters, only least-significant bits are defined!
  ASSERT_FLOAT_EQ(0.0f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[0])));
  ASSERT_FLOAT_EQ(1.1f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[1])));
  ASSERT_FLOAT_EQ(2.2f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[2])));
  ASSERT_FLOAT_EQ(3.3f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[3])));
  ASSERT_FLOAT_EQ(4.4f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[4])));
  ASSERT_FLOAT_EQ(5.5f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[5])));
  ASSERT_FLOAT_EQ(6.6f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[6])));
  ASSERT_FLOAT_EQ(7.7f, std::bit_cast<float>(static_cast<uint32_t>(buf->simd_argv[7])));
  ASSERT_FLOAT_EQ(8.8f, std::bit_cast<float>(static_cast<uint32_t>(buf->stack_argv[0])));
  ASSERT_FLOAT_EQ(9.9f, std::bit_cast<float>(static_cast<uint32_t>(buf->stack_argv[1])));
  buf->simd_argv[0] = std::bit_cast<uint32_t>(45.45f);
#else
#error "Unknown guest arch"
#endif
}

TEST(CodeGenLib, GenWrapGuestFunction_Run10Fp) {
  MachineCode machine_code;

  GenWrapGuestFunction(
      &machine_code, ToGuestAddr(&g_insn), "fffffffffff", AsHostCode(Run10Fp), "Run10Fp");

  ScopedExecRegion exec(&machine_code);

  using Func = float(float, float, float, float, float, float, float, float, float, float);
  float res = exec.get<Func>()(0.0f, 1.1f, 2.2f, 3.3f, 4.4f, 5.5f, 6.6f, 7.7f, 8.8f, 9.9f);
  ASSERT_FLOAT_EQ(45.45f, res);
}

}  // namespace

}  // namespace berberis