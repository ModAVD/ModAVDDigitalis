// Fault recovery of lite-translated memory accesses: a faulting load or store
// must exit to its own guest instruction with every guest register modified
// before it flushed to ThreadState, and the recovery stubs must sit out of line
// so the fault-free path never jumps over them.

#include "gtest/gtest.h"

#include <ucontext.h>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iterator>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/mmap.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/lite_translator/lite_translate_region.h"
#include "berberis/runtime_primitives/code_pool.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/test_utils/testing_run_generated_code.h"

namespace berberis {

namespace {

constexpr uint32_t kAddX1X1Imm1 = 0x91000421;  // add x1, x1, #1
constexpr uint32_t kAddX5X5Imm1 = 0x910004a5;  // add x5, x5, #1
constexpr uint32_t kLdrX2X0 = 0xf9400002;      // ldr x2, [x0]
constexpr uint32_t kLdrX4X3 = 0xf9400064;      // ldr x4, [x3]
constexpr uint32_t kStrX2X3 = 0xf9000062;      // str x2, [x3]

// Never mapped: the first page.
constexpr uint64_t kFaultingAddr = 0x10;

uintptr_t g_fault_rip;
uintptr_t g_recovery_rip;

// Does what the runtime's guest signal handler does for a fault inside
// generated code: continue at the access's recovery code.
void RecoverySegvHandler(int, siginfo_t*, void* raw_context) {
  auto* context = static_cast<ucontext_t*>(raw_context);
  g_fault_rip = context->uc_mcontext.gregs[REG_RIP];
  g_recovery_rip = GetDefaultCodePoolInstance()->FindRecoveryCode(g_fault_rip);
  if (g_recovery_rip == 0) {
    signal(SIGSEGV, SIG_DFL);
    return;
  }
  context->uc_mcontext.gregs[REG_RIP] = g_recovery_rip;
}

class Arm64LiteRecoveryTest : public ::testing::Test {
 protected:
  void SetUp() override {
    struct sigaction sa = {};
    sa.sa_sigaction = RecoverySegvHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    ASSERT_EQ(sigaction(SIGSEGV, &sa, &old_sa_), 0);
  }

  void TearDown() override { sigaction(SIGSEGV, &old_sa_, nullptr); }

  template <size_t N>
  HostCode Translate(const uint32_t (&code)[N]) {
    GuestAddr start = ToGuestAddr(code);
    MachineCode machine_code;
    auto [success, stop_pc] = TryLiteTranslateRegion(
        start, &machine_code, LiteTranslateParams{.end_pc = start + N * 4, .allow_dispatch = false});
    EXPECT_TRUE(success);
    EXPECT_EQ(stop_pc, start + N * 4);
    return AsHostCode(GetDefaultCodePoolInstance()->Add(&machine_code));
  }

  void RunUntil(HostCode host_code, GuestAddr stop_pc) {
    g_fault_rip = 0;
    g_recovery_rip = 0;
    TestingRunGeneratedCode(&state_, host_code, stop_pc);
    EXPECT_EQ(state_.cpu.insn_addr, stop_pc);
  }

  ThreadState state_{};
  struct sigaction old_sa_ = {};
};

TEST_F(Arm64LiteRecoveryTest, FaultSeesFoldedConstants) {
  static const uint32_t code[] = {
      0xd2800028,  // mov x8, #1
      0x90000009,  // adrp x9, .
      0xf2a00068,  // movk x8, #3, lsl #16
      0x91048d29,  // add x9, x9, #0x123
      kLdrX2X0,
      0xf2e000a8,  // movk x8, #5, lsl #48
      0xd1000529,  // sub x9, x9, #1
  };
  HostCode host_code = Translate(code);
  state_.cpu.x[0] = kFaultingAddr;
  state_.cpu.x[2] = 2;
  RunUntil(host_code, ToGuestAddr(&code[4]));
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_EQ(state_.cpu.x[2], 2u);
  EXPECT_EQ(state_.cpu.x[8], 0x30001u);
  EXPECT_EQ(state_.cpu.x[9], (ToGuestAddr(&code[1]) & ~GuestAddr{0xfff}) + 0x123);
}

TEST_F(Arm64LiteRecoveryTest, FaultAfterRepeatedPcRelativePoolBase) {
  // The redundant ADRP cannot delete or replace any memory operation.
  // On the next LDR fault, the earlier load and identical X8 value are
  // visible while X2 still has its original contents.
  alignas(4096) static const uint32_t code[] = {
      0x90000008,  // adrp x8, .
      0xf9400061,  // ldr x1, [x3]
      0x90000008,  // same page base in x8
      kLdrX2X0,
  };
  HostCode host = Translate(code);
  alignas(8) static const uint64_t cell = 0x1122'3344'5566'7788;
  state_.cpu.x[0] = kFaultingAddr;
  state_.cpu.x[2] = 123;
  state_.cpu.x[3] = ToGuestAddr(&cell);
  state_.cpu.flags = CPUState::kFlagCarry;
  RunUntil(host, ToGuestAddr(&code[3]));
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_EQ(state_.cpu.x[1], cell);
  EXPECT_EQ(state_.cpu.x[2], 123u);
  EXPECT_EQ(state_.cpu.x[8], ToGuestAddr(code) & ~GuestAddr{0xfff});
  EXPECT_EQ(state_.cpu.flags & kFlagsNZCVMask, CPUState::kFlagCarry);
}

TEST_F(Arm64LiteRecoveryTest, FaultingLoadsExitWithModifiedRegistersFlushed) {
  static const uint32_t code[] = {kAddX1X1Imm1, kLdrX2X0, kAddX5X5Imm1, kLdrX4X3};
  HostCode host_code = Translate(code);
  alignas(8) static uint64_t cell = 0x1234'5678'9abc'def0ULL;

  // The first load faults: only x1 was modified before it.
  state_.cpu.x[0] = kFaultingAddr;
  state_.cpu.x[1] = 41;
  state_.cpu.x[2] = 2;
  state_.cpu.x[3] = ToGuestAddr(&cell);
  state_.cpu.x[5] = 5;
  RunUntil(host_code, ToGuestAddr(&code[1]));
  uintptr_t first_fault_rip = g_fault_rip;
  uintptr_t first_recovery_rip = g_recovery_rip;
  ASSERT_NE(first_recovery_rip, 0u);
  EXPECT_EQ(state_.cpu.x[1], 42u);
  EXPECT_EQ(state_.cpu.x[2], 2u);
  EXPECT_EQ(state_.cpu.x[5], 5u);

  // The second load faults: x1, x2 and x5 were modified before it.
  state_.cpu.x[0] = ToGuestAddr(&cell);
  state_.cpu.x[1] = 41;
  state_.cpu.x[3] = kFaultingAddr;
  state_.cpu.x[4] = 4;
  RunUntil(host_code, ToGuestAddr(&code[3]));
  uintptr_t second_fault_rip = g_fault_rip;
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_EQ(state_.cpu.x[1], 42u);
  EXPECT_EQ(state_.cpu.x[2], cell);
  EXPECT_EQ(state_.cpu.x[4], 4u);
  EXPECT_EQ(state_.cpu.x[5], 6u);

  // Out of line: the first load's stub comes after the second load, so the
  // fault-free path runs from one access to the next without a jump.
  EXPECT_LT(first_fault_rip, second_fault_rip);
  EXPECT_GT(first_recovery_rip, second_fault_rip);
}

TEST_F(Arm64LiteRecoveryTest, RenamedAddressDerivedFromTaggedStackPointer) {
  alignas(16) uint64_t words[] = {123, 456};
  static const uint32_t code[] = {
      0x9100001f,  // mov sp, x0
      0xf94003e2,  // ldr x2, [sp]
      0x910023e1,  // add x1, sp, #8
      0xf9400023,  // ldr x3, [x1]
  };
  state_.cpu.x[0] = ToGuestAddr(words) | (0xabULL << 56);
  RunUntil(Translate(code), ToGuestAddr(code) + sizeof(code));
  ASSERT_EQ(g_recovery_rip, 0u);
  EXPECT_EQ(state_.cpu.sp, state_.cpu.x[0]);
  EXPECT_EQ(state_.cpu.x[1], state_.cpu.x[0] + 8);
  EXPECT_EQ(state_.cpu.x[2], 123u);
  EXPECT_EQ(state_.cpu.x[3], 456u);
}

TEST_F(Arm64LiteRecoveryTest, FaultingExclusivePairPreservesRenamedState) {
  static const uint32_t code[] = {
      0xd2800164,  // mov x4, #11
      0xd28002c5,  // mov x5, #22
      0xc87f0801,  // ldxp x1, x2, [x0]
  };
  HostCode host_code = Translate(code);
  state_.cpu.x[0] = kFaultingAddr;
  state_.cpu.x[1] = 101;
  state_.cpu.x[2] = 102;
  RunUntil(host_code, ToGuestAddr(&code[2]));
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_EQ(state_.cpu.x[1], 101u);
  EXPECT_EQ(state_.cpu.x[2], 102u);
  EXPECT_EQ(state_.cpu.x[4], 11u);
  EXPECT_EQ(state_.cpu.x[5], 22u);
}

TEST_F(Arm64LiteRecoveryTest, FaultBeforeSecondWriteUsesEarlierRegisterHome) {
  static const uint32_t code[] = {kAddX1X1Imm1, kLdrX2X0, kAddX1X1Imm1};
  HostCode host_code = Translate(code);
  state_.cpu.x[0] = kFaultingAddr;
  state_.cpu.x[1] = 41;
  RunUntil(host_code, ToGuestAddr(&code[1]));
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_EQ(state_.cpu.x[1], 42u);
}

TEST_F(Arm64LiteRecoveryTest, FaultingStoreExitsWithModifiedRegistersFlushed) {
  static const uint32_t code[] = {kAddX1X1Imm1, kStrX2X3};
  HostCode host_code = Translate(code);

  state_.cpu.x[1] = 41;
  state_.cpu.x[2] = 2;
  state_.cpu.x[3] = kFaultingAddr;
  RunUntil(host_code, ToGuestAddr(&code[1]));
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_GT(g_recovery_rip, g_fault_rip);
  EXPECT_EQ(state_.cpu.x[1], 42u);
  EXPECT_EQ(state_.cpu.x[2], 2u);
}

TEST_F(Arm64LiteRecoveryTest, AdjacentQPairForwardingKeepsPartialStoreAndLoadFault) {
  static const uint32_t code[] = {
      0xad401c26,  // ldp q6,q7,[x1]
      0xad001c06,  // stp q6,q7,[x0]
  };
  HostCode host = Translate(code);
  alignas(16) static uint8_t source[32];
  for (size_t i = 0; i < sizeof(source); ++i) source[i] = static_cast<uint8_t>(i * 17 + 5);
  ScopedMmap pages(2 * kPageSize);
  auto* guard = static_cast<uint8_t*>(pages.data()) + kPageSize;
  MprotectOrDie(guard, kPageSize, PROT_NONE);
  // The original LDP commits both V registers; the first STP element must
  // become visible even when the second store faults at the guard page.
  state_.cpu.x[0] = ToGuestAddr(guard - 16);
  state_.cpu.x[1] = ToGuestAddr(source);
  state_.cpu.flags = CPUState::kFlagCarry;
  RunUntil(host, ToGuestAddr(&code[1]));
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_EQ(memcmp(guard - 16, source, 16), 0);
  EXPECT_EQ(memcmp(&state_.cpu.v[6], source, 16), 0);
  EXPECT_EQ(memcmp(&state_.cpu.v[7], source + 16, 16), 0);
  EXPECT_EQ(state_.cpu.flags & kFlagsNZCVMask, CPUState::kFlagCarry);
  EXPECT_EQ(state_.cpu.x[0], ToGuestAddr(guard - 16));
  EXPECT_EQ(state_.cpu.x[1], ToGuestAddr(source));

  // Conversely, a fault during the second LDP element must not commit
  // either V register or execute any store.
  alignas(16) uint8_t target[32];
  memset(target, 0xa5, sizeof(target));
  state_.cpu.x[0] = ToGuestAddr(target);
  state_.cpu.x[1] = ToGuestAddr(guard - 16);
  state_.cpu.v[6] = 123;
  state_.cpu.v[7] = 456;
  RunUntil(host, ToGuestAddr(&code[0]));
  ASSERT_NE(g_recovery_rip, 0u);
  EXPECT_TRUE(state_.cpu.v[6] == 123);
  EXPECT_TRUE(state_.cpu.v[7] == 456);
  uint8_t untouched[32];
  memset(untouched, 0xa5, sizeof(untouched));
  EXPECT_EQ(memcmp(target, untouched, sizeof(target)), 0);
}

TEST_F(Arm64LiteRecoveryTest, TaggedPairFaultsAtEitherAccessBeforeWriteback) {
  ScopedMmap pages(2 * kPageSize);
  auto* guard = static_cast<uint8_t*>(pages.data()) + kPageSize;
  MprotectOrDie(guard, kPageSize, PROT_NONE);
  const uint64_t tagged_guard = ToGuestAddr(guard) | 0xab00'0000'0000'0000ULL;
  static constexpr uint32_t kLdpPost = 0xa8c10c02;  // ldp x2, x3, [x0], #16
  static constexpr uint32_t kStpPost = 0xa8810c02;  // stp x2, x3, [x0], #16
  static constexpr uint32_t pairs[][2] = {{kAddX1X1Imm1, kLdpPost}, {kAddX1X1Imm1, kStpPost}};
  for (const auto& code : pairs) {
    SCOPED_TRACE(code[1]);
    HostCode host_code = Translate(code);
    state_.cpu.x[0] = tagged_guard;
    state_.cpu.x[1] = 41;
    state_.cpu.x[2] = 2;
    state_.cpu.x[3] = 3;
    RunUntil(host_code, ToGuestAddr(&code[1]));
    ASSERT_NE(g_recovery_rip, 0u);
    const uintptr_t first_fault = g_fault_rip;
    EXPECT_EQ(state_.cpu.x[0], tagged_guard);
    EXPECT_EQ(state_.cpu.x[1], 42u);
    EXPECT_EQ(state_.cpu.x[2], 2u);
    EXPECT_EQ(state_.cpu.x[3], 3u);

    // Only the second access faults. The first store stands, but neither
    // load destination nor the post-index update may have been committed.
    uint64_t cell = 99;
    std::memcpy(guard - sizeof(cell), &cell, sizeof(cell));
    state_.cpu.x[0] = tagged_guard - sizeof(cell);
    RunUntil(host_code, ToGuestAddr(&code[1]));
    ASSERT_NE(g_recovery_rip, 0u);
    EXPECT_EQ(state_.cpu.x[0], tagged_guard - sizeof(cell));
    EXPECT_EQ(state_.cpu.x[1], 43u);
    EXPECT_EQ(state_.cpu.x[2], 2u);
    EXPECT_EQ(state_.cpu.x[3], 3u);
    std::memcpy(&cell, guard - sizeof(cell), sizeof(cell));
    EXPECT_EQ(cell, code[1] == kStpPost ? 2u : 99u);

    // The two fault sites are adjacent: one MOV r64, [base] or its reverse
    // (REX, opcode, ModRM, optional SIB or disp8), no second TBI sequence.
    EXPECT_GT(g_fault_rip, first_fault);
    EXPECT_LE(g_fault_rip - first_fault, 4u);
  }
}

// Every SIMD and FP load and store form. A fault exits at the instruction with
// the base not written back, and a load of one element or a pair leaves its
// destinations alone.
TEST_F(Arm64LiteRecoveryTest, SimdAccessFaultsAtEitherEnd) {
  struct Access {
    uint32_t insn;
    uint8_t bytes;
    bool keeps_v;  // LD1-LD4 may have loaded some registers before the fault.
  };
  static constexpr Access kAccesses[] = {
      {0x3d400002, 1, true},   // ldr b2, [x0]
      {0x7d400002, 2, true},   // ldr h2, [x0]
      {0xbd400002, 4, true},   // ldr s2, [x0]
      {0xfd400002, 8, true},   // ldr d2, [x0]
      {0x3dc00002, 16, true},  // ldr q2, [x0]
      {0x3d000002, 1, true},   // str b2, [x0]
      {0x7d000002, 2, true},   // str h2, [x0]
      {0xbd000002, 4, true},   // str s2, [x0]
      {0xfd000002, 8, true},   // str d2, [x0]
      {0x3d800002, 16, true},  // str q2, [x0]
      {0x3cc00c02, 16, true},  // ldr q2, [x0, #0]!
      {0x3c810402, 16, true},  // str q2, [x0], #16
      {0x3c656802, 1, true},   // ldr b2, [x0, x5]
      {0x7c656802, 2, true},   // ldr h2, [x0, x5]
      {0xbc656802, 4, true},   // ldr s2, [x0, x5]
      {0xfc656802, 8, true},   // ldr d2, [x0, x5]
      {0x3ce56802, 16, true},  // ldr q2, [x0, x5]
      {0x3c256802, 1, true},   // str b2, [x0, x5]
      {0x7c256802, 2, true},   // str h2, [x0, x5]
      {0xbc256802, 4, true},   // str s2, [x0, x5]
      {0xfc256802, 8, true},   // str d2, [x0, x5]
      {0x3ca56802, 16, true},  // str q2, [x0, x5]
      {0x2cc10c02, 8, true},   // ldp s2, s3, [x0], #8
      {0x6cc10c02, 16, true},  // ldp d2, d3, [x0], #16
      {0xacc10c02, 32, true},  // ldp q2, q3, [x0], #32
      {0x2c810c02, 8, true},   // stp s2, s3, [x0], #8
      {0x6c810c02, 16, true},  // stp d2, d3, [x0], #16
      {0xac810c02, 32, true},  // stp q2, q3, [x0], #32
      {0x0cdf7002, 8, true},   // ld1 {v2.8b}, [x0], #8
      {0x4cdfa002, 32, false},  // ld1 {v2.16b-v3.16b}, [x0], #32
      {0x4cdf6002, 48, false},  // ld1 {v2.16b-v4.16b}, [x0], #48
      {0x4cdf2002, 64, false},  // ld1 {v2.16b-v5.16b}, [x0], #64
      {0x0c9f7002, 8, true},   // st1 {v2.8b}, [x0], #8
      {0x4c9fa002, 32, true},  // st1 {v2.16b-v3.16b}, [x0], #32
      {0x4c9f6002, 48, true},  // st1 {v2.16b-v4.16b}, [x0], #48
      {0x4c9f2002, 64, true},  // st1 {v2.16b-v5.16b}, [x0], #64
      {0x4cdf8002, 32, false},  // ld2 {v2.16b-v3.16b}, [x0], #32
      {0x4cdf4402, 48, false},  // ld3 {v2.8h-v4.8h}, [x0], #48
      {0x4cdf0802, 64, false},  // ld4 {v2.4s-v5.4s}, [x0], #64
      {0x4cdf8c02, 32, false},  // ld2 {v2.2d-v3.2d}, [x0], #32
      {0x4c9f8002, 32, true},  // st2 {v2.16b-v3.16b}, [x0], #32
      {0x4c9f4402, 48, true},  // st3 {v2.8h-v4.8h}, [x0], #48
      {0x4c9f0802, 64, true},  // st4 {v2.4s-v5.4s}, [x0], #64
      {0x4c9f8c02, 32, true},  // st2 {v2.2d-v3.2d}, [x0], #32
      {0x0ddf9002, 4, true},   // ld1 {v2.s}[1], [x0], #4
      {0x4d9f8402, 8, true},   // st1 {v2.d}[1], [x0], #8
      {0x4ddfc802, 4, true},   // ld1r {v2.4s}, [x0], #4
      {0x4dffe802, 16, false},  // ld4r {v2.4s-v5.4s}, [x0], #16
  };
  ScopedMmap pages(2 * kPageSize);
  auto* guard = static_cast<uint8_t*>(pages.data()) + kPageSize;
  MprotectOrDie(guard, kPageSize, PROT_NONE);
  const uint64_t tagged_guard = ToGuestAddr(guard) | 0xab00'0000'0000'0000ULL;
  static uint32_t code[std::size(kAccesses)][2];
  for (size_t i = 0; i < std::size(kAccesses); i++) {
    const Access& access = kAccesses[i];
    SCOPED_TRACE(testing::Message() << std::hex << "0x" << access.insn);
    code[i][0] = kAddX1X1Imm1;
    code[i][1] = access.insn;
    HostCode host_code = Translate(code[i]);
    // The first byte faults, then only the last one.
    for (uint64_t x0 : {tagged_guard, tagged_guard - access.bytes + 1}) {
      state_.cpu.x[0] = x0;
      state_.cpu.x[1] = 41;
      state_.cpu.x[5] = 0;
      for (int v = 0; v < 32; v++) state_.cpu.v[v] = ~static_cast<__uint128_t>(v);
      RunUntil(host_code, ToGuestAddr(&code[i][1]));
      EXPECT_NE(g_recovery_rip, 0u);
      EXPECT_EQ(state_.cpu.x[0], x0);
      EXPECT_EQ(state_.cpu.x[1], 42u);
      if (access.keeps_v) {
        for (int v = 0; v < 32; v++) {
          EXPECT_TRUE(state_.cpu.v[v] == ~static_cast<__uint128_t>(v)) << "v" << v;
        }
      }
    }
  }
}

}  // namespace

}  // namespace berberis
