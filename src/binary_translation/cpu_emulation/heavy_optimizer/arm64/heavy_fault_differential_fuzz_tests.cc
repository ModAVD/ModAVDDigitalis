/*
 * Copyright (C) 2026 utzcoz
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

// HEAVY-optimizer-vs-interpreter differential fuzzer for FAULTING regions.
//
// Loads, stores and flag users are mixed with branches and a loop, and some of
// the accesses hit an inaccessible page. The heavy tier removes and moves guest
// register and NZCV writes around memory accesses, so its recovery exits must
// rebuild the state. Two things are compared:
//
//   * the state at the recovery exit with the interpreter's state right before
//     the faulting instruction;
//   * the end state after the page became accessible and the interpreter
//     continued from the recovery exit, as a guest signal handler would.
//
// NZCV may be stale at the exit if a loop leads to the access and the code
// behind overwrites NZCV before reading it. The second comparison proves that it
// is not read.

#include "gtest/gtest.h"

#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/mmap.h"
#include "berberis/base/page_size.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/heavy_optimizer/arm64/heavy_optimize_region.h"
#include "berberis/interpreter/arm64/interpreter.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/scoped_exec_region.h"
#include "berberis/test_utils/testing_run_generated_code.h"

namespace berberis {

namespace {

int FuzzScale() {
  const char* e = getenv("BERBERIS_DIFFERENTIAL_FUZZ_EXHAUSTIVE");
  return e != nullptr && e[0] != '\0' && strcmp(e, "0") != 0 ? 25 : 1;
}

const RecoveryMap* g_recovery_map = nullptr;
int g_num_faults = 0;

// Does what the runtime's guest signal handler does for a fault inside
// generated code: continue at the access's recovery code.
void RecoverySegvHandler(int, siginfo_t*, void* raw_context) {
  auto* context = static_cast<ucontext_t*>(raw_context);
  auto& rip = context->uc_mcontext.gregs[REG_RIP];
  if (g_recovery_map) {
    auto it = g_recovery_map->find(rip);
    if (it != g_recovery_map->end()) {
      g_num_faults++;
      rip = it->second;
      return;
    }
  }
  signal(SIGSEGV, SIG_DFL);
}

// Registers of the generated code. All others hold data.
constexpr uint32_t kCounter = 9;
constexpr uint32_t kGoodBase = 10;
constexpr uint32_t kWalkingBase = 11;  // post- and pre-indexed towards the guard page
constexpr uint32_t kGuardBase = 12;
constexpr uint32_t kIndex = 13;

class Arm64HeavyFaultDifferentialFuzz : public ::testing::Test {
 protected:
  struct State {
    uint64_t x[31];
    uint64_t sp;
    uint64_t pc;
    uint16_t flags;
    __uint128_t v[32];
  };

  void SetUp() override {
    pages_.Init(2 * kPageSize);
    data_ = static_cast<uint8_t*>(pages_.data());
    guard_ = data_ + kPageSize;
    seed_mem_.resize(2 * kPageSize);
    struct sigaction sa = {};
    sa.sa_sigaction = RecoverySegvHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    ASSERT_EQ(sigaction(SIGSEGV, &sa, &old_sa_), 0);
  }

  void TearDown() override { sigaction(SIGSEGV, &old_sa_, nullptr); }

  uint32_t Rnd() {
    seed_ = seed_ * 6364136223846793005ULL + 1442695040888963407ULL;
    return seed_ >> 33;
  }
  uint64_t Rnd64() { return (static_cast<uint64_t>(Rnd()) << 33) ^ Rnd(); }
  // A data register. Few of them make dead writes and equal operands likely,
  // many of them force the allocator to spill.
  uint32_t Data() {
    const uint32_t reg = Rnd() % num_data_regs_;
    return reg < kCounter ? reg : reg + (kIndex - kCounter + 1);
  }

  void Restore(const State& in) {
    for (int i = 0; i < 31; i++) state_.cpu.x[i] = in.x[i];
    state_.cpu.sp = in.sp;
    state_.cpu.insn_addr = in.pc;
    state_.cpu.flags = in.flags;
    state_.cpu.emulated_fpsr = 0;
    memcpy(state_.cpu.v, in.v, sizeof(in.v));
  }

  State Capture() {
    State s;
    for (int i = 0; i < 31; i++) s.x[i] = state_.cpu.x[i];
    s.sp = state_.cpu.sp;
    s.pc = state_.cpu.insn_addr;
    s.flags = state_.cpu.flags & kFlagsNZCVMask;
    memcpy(s.v, state_.cpu.v, sizeof(s.v));
    return s;
  }

  // A small pool of values keeps equal operands, zeros and sign changes common.
  uint64_t RandomValue() {
    static constexpr uint64_t kValues[] = {
        0, 1, 2, 0x7fffffff, 0x80000000, 0xffffffff, 0x7fffffffffffffff, 0x8000000000000000, ~0ULL};
    return Rnd() % 2 ? Rnd64() : kValues[Rnd() % std::size(kValues)];
  }

  State RandomState(const uint32_t* code) {
    State in = {};
    for (auto& x : in.x) x = RandomValue();
    for (auto& v : in.v) v = (static_cast<__uint128_t>(Rnd64()) << 64) | Rnd64();
    in.sp = Rnd64() & ~uint64_t{15};
    in.pc = ToGuestAddr(code);
    in.flags = Rnd() & kFlagsNZCVMask;
    const uint64_t tag = Rnd() % 4 ? 0 : static_cast<uint64_t>(Rnd() & 0xff) << 56;
    in.x[kCounter] = 1 + Rnd() % 5;
    in.x[kGoodBase] = ToGuestAddr(data_ + kPageSize / 2) | tag;
    in.x[kWalkingBase] = ToGuestAddr(guard_ - 16 * (1 + Rnd() % 8)) | tag;
    in.x[kGuardBase] = ToGuestAddr(guard_ + 512) | tag;
    in.x[kIndex] = Rnd() % 16;
    return in;
  }

  // The address and size of the memory access of the instruction at the current
  // pc, if it is one GenAccess makes.
  bool GetAccess(uint64_t* addr, uint64_t* size) {
    const uint32_t insn = *ToHostAddr<const uint32_t>(state_.cpu.insn_addr);
    const uint64_t base = state_.cpu.x[(insn >> 5) & 31];
    if ((insn & 0x3fa07c00) == 0x08a07c00 || (insn & 0x3f200c00) == 0x38200000) {
      *addr = base;
      *size = uint64_t{1} << (insn >> 30);
    } else if ((insn & 0x3a000000) == 0x28000000) {  // LDP, STP
      const bool simd = insn & (1 << 26);
      const uint32_t opc = insn >> 30;
      const uint64_t scale = simd ? 4 << opc : (opc == 2 ? 8 : 4);
      const int64_t offset = (static_cast<int32_t>(insn << 10) >> 25) * static_cast<int64_t>(scale);
      const uint32_t mode = (insn >> 23) & 3;
      *addr = mode == 1 ? base : base + offset;
      *size = 2 * scale;
    } else if ((insn & 0x3a000000) == 0x38000000) {
      const bool simd = insn & (1 << 26);
      const uint32_t size_log2 = (insn >> 30) + (simd && (insn & (1 << 23)) ? 4 : 0);
      *size = uint64_t{1} << size_log2;
      if (insn & (1 << 24)) {  // unsigned offset
        *addr = base + ((insn >> 10) & 0xfff) * *size;
      } else if (insn & (1 << 21)) {  // register offset, LSL only
        *addr = base + (state_.cpu.x[(insn >> 16) & 31] << (insn & (1 << 12) ? size_log2 : 0));
      } else {
        const int64_t offset = static_cast<int32_t>(insn << 11) >> 23;
        *addr = ((insn >> 10) & 3) == 1 ? base : base + offset;
      }
    } else {
      return false;
    }
    *addr &= ~uint64_t{0} >> 8;
    return true;
  }

  // Interprets up to `end`, or to an access to the guard page.
  bool InterpretUntil(GuestAddr start, GuestAddr end, bool stop_at_guard) {
    for (int i = 0; i < 1024 && state_.cpu.insn_addr >= start && state_.cpu.insn_addr < end; i++) {
      uint64_t addr, size;
      if (stop_at_guard && GetAccess(&addr, &size) && addr < ToGuestAddr(guard_) + kPageSize &&
          addr + size > ToGuestAddr(guard_)) {
        return true;
      }
      InterpretInsn(&state_);
    }
    return false;
  }

  void ResetMemory() { memcpy(data_, seed_mem_.data(), seed_mem_.size()); }

  uint32_t GenAccess() {
    const uint32_t kind = Rnd() % 10;
    const uint32_t base = kind < 6 ? kGoodBase : kind < 9 ? kWalkingBase : kGuardBase;
    const bool writeback = base == kWalkingBase && Rnd() % 2;
    const uint32_t load = Rnd() % 3 ? 1 : 0;
    const uint32_t rn = base << 5;
    const uint32_t rt = Data();
    const uint32_t simd = Rnd() % 4 == 0;
    // Post-index or pre-index by 16 or 32 bytes, or a signed offset.
    const uint32_t post = Rnd() % 2;
    if (!writeback && Rnd() % 4 == 0) {
      const uint32_t size = Rnd() % 4 << 30, rs = Data() << 16;
      switch (Rnd() % 3) {
        case 0: return size | 0x08a07c00 | rs | rn | rt;  // cas
        case 1: return size | 0x38208000 | rs | rn | rt;  // swp
        default: return size | 0x38200000 | (Rnd() % 8 << 12) | rs | rn | rt;  // ldadd ... ldumin
      }
    }
    if (Rnd() % 3 == 0) {
      const uint32_t other = Data();
      const uint32_t rt2 = other != rt ? other : rt == 0 ? 1 : 0;
      const uint32_t opc = simd ? Rnd() % 3 : (load && Rnd() % 4 == 0 ? 1 : (Rnd() % 2) * 2);
      const uint32_t scale = simd ? 4 << opc : (opc == 2 ? 8 : 4);
      const uint32_t mode = writeback ? (post ? 1 : 3) : 2;
      const uint32_t imm = writeback ? 16 / scale : (Rnd() % 8 - 4);
      return (opc << 30) | 0x28000000 | (simd << 26) | (mode << 23) | (load << 22) |
             ((imm & 0x7f) << 15) | (rt2 << 10) | rn | rt;
    }
    const uint32_t size = Rnd() % 4;
    const bool is_q = simd && Rnd() % 2;
    // Sign extension to 64 or 32 bits for the narrower integer loads.
    const uint32_t opc = is_q                         ? 2 + load
                         : simd || size == 3 || !load ? load
                                                      : 1 + Rnd() % (size == 2 ? 2 : 3);
    const uint32_t top = ((is_q ? 0 : size) << 30) | 0x38000000 | (simd << 26) | (opc << 22);
    if (writeback) {
      return top | (16 << 12) | (post ? 1 << 10 : 3 << 10) | rn | rt;
    }
    switch (Rnd() % 3) {
      case 0:  // LDUR, STUR
        return top | (((Rnd() % 64 - 32) & 0x1ff) << 12) | rn | rt;
      case 1:  // register offset, UXTW, LSL, SXTW or SXTX
        return top | (1 << 21) | (kIndex << 16) | ((Rnd() % 2) << 15) | (1 << 14) |
               ((Rnd() % 2) << 13) | ((Rnd() % 2) << 12) | (2 << 10) | rn | rt;
      default:
        return top | (1 << 24) | ((Rnd() % 4) << 10) | rn | rt;
    }
  }

  uint32_t GenInt() {
    const uint32_t rd = Data(), rn = Data() << 5, rm = Data() << 16;
    const uint32_t sf = (Rnd() % 2) << 31;
    const uint32_t cond = (Rnd() % 14) << 12;
    switch (Rnd() % 22) {
      case 0:
        return sf | 0x71000000 | ((Rnd() % 8) << 10) | rn | rd;  // subs imm
      case 1:
        return sf | 0x31000000 | ((Rnd() % 8) << 10) | rn | rd;  // adds imm
      case 2:
        return sf | 0x7100001f | ((Rnd() % 8) << 10) | rn;  // cmp imm
      case 3:
        return sf | 0x3100001f | ((Rnd() % 8) << 10) | rn;  // cmn imm
      case 4:
        return sf | 0x6b000000 | rm | rn | rd;  // subs
      case 5:
        return sf | 0x2b000000 | rm | rn | rd;  // adds
      case 6:
        return sf | 0x6b00001f | rm | rn;  // cmp
      case 7:
        return sf | 0x6a00001f | rm | rn;  // tst
      case 8:
        return sf | 0x6a000000 | rm | rn | rd;  // ands
      case 9:
        return sf | 0x6b00001f | rm | ((Rnd() % 32) << 10) | rn;  // cmp, lsl
      case 10:
        return sf | 0x7a400000 | rm | cond | rn | (Rnd() % 16);  // ccmp
      case 11:
        return sf | 0x7a400800 | rm | cond | rn | (Rnd() % 16);  // ccmp imm
      case 12:
        return sf | 0x1a800000 | rm | cond | rn | rd;  // csel
      case 13:
        return sf | 0x1a800400 | rm | cond | rn | rd;  // csinc
      case 14:
        return sf | 0x5a800000 | rm | cond | rn | rd;  // csinv
      case 15:
        return sf | 0x3a000000 | rm | rn | rd;  // adcs
      case 16:
        return sf | 0x1ac02000 | ((Rnd() % 3) << 10) | rm | rn | rd;  // lslv, lsrv, asrv
      case 17:
        return sf | 0x5ac00000 | ((sf ? 3 : 2) << 10) | rn | rd;  // rev
      case 18:
        return sf | 0x5ac01000 | rn | rd;  // clz
      case 19:
        return sf | 0x2a0003e0 | rm | rd;  // mov
      case 20:
        return sf | 0x1b000000 | rm | (Data() << 10) | rn | rd;  // madd
      default:
        return sf | 0x0b000000 | rm | ((Rnd() % 4) << 10) | rn | rd;  // add, lsl
    }
  }

  uint32_t GenVector() {
    const uint32_t vd = Data(), vn = Data() << 5, vm = Data() << 16;
    switch (Rnd() % 3) {
      case 0:
        return 0x4ea08400 | vm | vn | vd;  // add v.4s
      case 1:
        return 0x4ea01c00 | vm | vn | vd;  // orr v.16b
      default:
        return 0x6e201c00 | vm | vn | vd;  // eor v.16b
    }
  }

  static std::string Describe(const uint32_t* code, int n) {
    std::string d = " region:";
    for (int j = 0; j < n; j++) {
      char b[16];
      snprintf(b, sizeof(b), " %08x", code[j]);
      d += b;
    }
    return d;
  }

  static std::string Difference(const State& heavy, const State& interpreted, bool compare_flags) {
    char buf[160];
    for (int i = 0; i < 31; i++) {
      if (heavy.x[i] != interpreted.x[i]) {
        snprintf(buf,
                 sizeof(buf),
                 "x%d heavy=%llx interpreter=%llx",
                 i,
                 static_cast<unsigned long long>(heavy.x[i]),
                 static_cast<unsigned long long>(interpreted.x[i]));
        return buf;
      }
    }
    if (heavy.sp != interpreted.sp) return "sp";
    if (compare_flags && heavy.flags != interpreted.flags) {
      snprintf(buf, sizeof(buf), "NZCV heavy=%x interpreter=%x", heavy.flags, interpreted.flags);
      return buf;
    }
    for (int i = 0; i < 32; i++) {
      if (heavy.v[i] != interpreted.v[i]) return "v" + std::to_string(i);
    }
    return "";
  }

  // Compares one random region. Returns whether the heavy tier translated it.
  bool RunOne(const uint32_t* code, int n, bool has_loop, bool* faulted) {
    const GuestAddr start = ToGuestAddr(code);
    const GuestAddr end = start + n * 4;
    MachineCode machine_code;
    HeavyOptimizeParams params{.end_pc = end};
    if (Rnd() % 2) {
      params.get_failed_tag_checks = [](GuestAddr) { return uint32_t{0}; };
    }
    auto [stop, ok, num] = HeavyOptimizeRegion(start, &machine_code, params);
    if (!ok || stop != end || num != static_cast<size_t>(n)) {
      return false;
    }
    TranslationCache::GetInstance()->InvalidateGuestRange(start, end + 4);
    ScopedExecRegion exec(&machine_code);

    const State in = RandomState(code);
    for (auto& byte : seed_mem_) byte = Rnd();
    ResetMemory();
    MprotectOrDie(guard_, kPageSize, PROT_NONE);
    Restore(in);
    g_recovery_map = &exec.recovery_map();
    g_num_faults = 0;
    TestingRunGeneratedCode(&state_, exec.get(), end);
    g_recovery_map = nullptr;
    *faulted = g_num_faults != 0;
    EXPECT_LE(g_num_faults, 1);
    // The region may exit before the fault, e.g. at a branch into a fused pair.
    const bool heavy_stopped_at_guard = *faulted || InterpretUntil(start, end, true);
    const State heavy = Capture();
    MprotectOrDie(guard_, kPageSize, PROT_READ | PROT_WRITE);
    InterpretUntil(start, end, false);
    const State heavy_end = Capture();
    heavy_mem_.assign(data_, data_ + 2 * kPageSize);

    ResetMemory();
    Restore(in);
    const bool stopped_at_guard = InterpretUntil(start, end, true);
    const State interpreted = Capture();
    InterpretUntil(start, end, false);
    const State interpreted_end = Capture();

    EXPECT_EQ(heavy_stopped_at_guard, stopped_at_guard) << Describe(code, n);
    EXPECT_EQ(heavy.pc, interpreted.pc) << Describe(code, n);
    // LDCLR ... LDUMIN are loops of their own.
    for (int j = 0; j < n; j++) {
      has_loop |= (code[j] & 0x3f208c00) == 0x38200000 && (code[j] & 0x7000) != 0;
    }
    EXPECT_EQ(Difference(heavy, interpreted, !has_loop || !*faulted), "")
        << "at " << (heavy.pc - start) / 4 << (*faulted ? " (fault)" : "") << Describe(code, n);
    EXPECT_EQ(heavy_end.pc, interpreted_end.pc) << Describe(code, n);
    EXPECT_EQ(Difference(heavy_end, interpreted_end, true), "")
        << "at the end" << Describe(code, n);
    EXPECT_EQ(memcmp(heavy_mem_.data(), data_, heavy_mem_.size()), 0)
        << "memory" << Describe(code, n);
    return true;
  }

  ScopedMmap pages_;
  uint8_t* data_;
  uint8_t* guard_;
  std::vector<uint8_t> seed_mem_;
  std::vector<uint8_t> heavy_mem_;
  ThreadState state_{};
  struct sigaction old_sa_ = {};
  uint64_t seed_ = 0;
  uint32_t num_data_regs_;
};

TEST_F(Arm64HeavyFaultDifferentialFuzz, AtomicStoreAliasPreciseWriteFault) {
  for (uint32_t size = 0; size < 4; ++size) {
    for (uint32_t op = 0; op < 4; ++op) {
      // A zero operand is still a write and must fault on read-only memory.
      const uint32_t code[] = {
          0x383f'005fu | (size << 30) | (op << 12),
          0xd2800088u,  // MOVZ X8, #4 (must not execute)
      };
      SCOPED_TRACE(code[0]);
      const GuestAddr start = ToGuestAddr(code);
      const GuestAddr end = start + sizeof(code);
      MachineCode mc;
      auto [stop, ok, num] = HeavyOptimizeRegion(start, &mc, {.end_pc = end});
      ASSERT_TRUE(ok);
      ASSERT_EQ(stop, end);
      ASSERT_EQ(num, 2u);
      TranslationCache::GetInstance()->InvalidateGuestRange(start, end + 4);
      ScopedExecRegion exec(&mc);
      ASSERT_EQ(exec.recovery_map().size(), 1u);
      const uint64_t base = ToGuestAddr(guard_) | 0xab00'0000'0000'0000ULL;
      state_.cpu.x[2] = base;
      state_.cpu.x[8] = 0xdead;
      state_.cpu.flags = CPUState::kFlagCarry | CPUState::kFlagOverflow;
      state_.cpu.insn_addr = start;
      state_.is_stlr_fence_pending = true;
      g_recovery_map = &exec.recovery_map();
      g_num_faults = 0;
      MprotectOrDie(guard_, kPageSize, PROT_READ);
      TestingRunGeneratedCode(&state_, exec.get(), start);
      MprotectOrDie(guard_, kPageSize, PROT_READ | PROT_WRITE);
      g_recovery_map = nullptr;
      ASSERT_EQ(g_num_faults, 1);
      EXPECT_EQ(state_.cpu.insn_addr, start);
      EXPECT_EQ(state_.cpu.x[2], base);
      EXPECT_EQ(state_.cpu.x[8], 0xdeadu);
      EXPECT_EQ(state_.cpu.flags, CPUState::kFlagCarry | CPUState::kFlagOverflow);
      EXPECT_TRUE(state_.is_stlr_fence_pending);
    }
  }
}

// Test both halves independently. A second-half load fault must expose
// neither loaded register; a second-half store fault keeps the first store.
// Pre/post-index base cannot be committed before a fault.
TEST_F(Arm64HeavyFaultDifferentialFuzz, SharedPairTbiPreciseFaults) {
  for (uint32_t opc : {0u, 1u, 2u}) {
    const uint32_t scale = opc == 2 ? 8 : 4;
    for (uint32_t load : {0u, 1u}) {
      if (opc == 1 && !load) continue;
      for (uint32_t mode : {1u, 2u, 3u}) {
        for (bool second_half : {false, true}) {
          for (uint64_t tag : {0ULL, 0xAB00000000000000ULL}) {
            // Pair x0/x1 (or w0/w1), base x10; offset +2 elements.
            const uint32_t code[] = {
                (opc << 30) | 0x28000000u | (mode << 23) | (load << 22) |
                    (2u << 15) | (1u << 10) | (10u << 5),
                0xd2800088u,  // MOVZ X8, #4 (must not execute)
            };
            const GuestAddr start = ToGuestAddr(code);
            const GuestAddr end = start + sizeof(code);
            MachineCode mc;
            auto [stop, ok, num] = HeavyOptimizeRegion(start, &mc, {.end_pc = end});
            ASSERT_TRUE(ok);
            ASSERT_EQ(stop, end);
            ASSERT_EQ(num, 2u);
            TranslationCache::GetInstance()->InvalidateGuestRange(start, end + 4);
            ScopedExecRegion exec(&mc);
            ASSERT_EQ(exec.recovery_map().size(), 2u);

            const uint64_t first = ToGuestAddr(guard_) - (second_half ? scale : 0);
            const uint64_t base = (first - (mode == 1 ? 0 : 2 * scale)) | tag;
            constexpr uint64_t kOld0 = 0x1122334455667788ULL;
            constexpr uint64_t kOld1 = 0x99aabbccddeeff00ULL;
            std::memset(guard_ - 8, 0x5a, 8);
            state_.cpu.x[0] = kOld0;
            state_.cpu.x[1] = kOld1;
            state_.cpu.x[10] = base;
            state_.cpu.x[8] = 0xdead;
            state_.cpu.flags = CPUState::kFlagCarry | CPUState::kFlagOverflow;
            state_.cpu.insn_addr = start;
            g_recovery_map = &exec.recovery_map();
            g_num_faults = 0;
            MprotectOrDie(guard_, kPageSize, PROT_NONE);
            TestingRunGeneratedCode(&state_, exec.get(), start);
            MprotectOrDie(guard_, kPageSize, PROT_READ | PROT_WRITE);
            g_recovery_map = nullptr;
            ASSERT_EQ(g_num_faults, 1);
            EXPECT_EQ(state_.cpu.insn_addr, start);
            EXPECT_EQ(state_.cpu.x[0], kOld0);
            EXPECT_EQ(state_.cpu.x[1], kOld1);
            EXPECT_EQ(state_.cpu.x[10], base);
            EXPECT_EQ(state_.cpu.x[8], 0xdeadu);
            EXPECT_EQ(state_.cpu.flags & kFlagsNZCVMask,
                      CPUState::kFlagCarry | CPUState::kFlagOverflow);
            uint64_t end_of_data = 0;
            std::memcpy(&end_of_data, guard_ - scale, scale);
            const uint64_t mask = scale == 8 ? ~uint64_t{0} : 0xffffffffu;
            EXPECT_EQ(end_of_data,
                      ((!load && second_half) ? kOld0 : 0x5a5a5a5a5a5a5a5aULL) & mask);
          }
        }
      }
    }
  }
}

// NZCV must be exact at every fault, also behind the paths a CCMP joins.
TEST_F(Arm64HeavyFaultDifferentialFuzz, StraightLine) {
  seed_ = 0x5EED'0001;
  int compared = 0, faults = 0;
  for (int i = 0; i < 4000 * FuzzScale() && !HasFailure(); i++) {
    uint32_t code[40];
    const int n = 4 + Rnd() % 32;
    num_data_regs_ = 4 + Rnd() % 17;
    for (int j = 0; j < n; j++) {
      const uint32_t kind = Rnd() % 16;
      if (kind == 0) {
        code[j] = 0x54000000 | ((n - j) << 5) | (Rnd() % 14);  // b.cond to the end
      } else {
        code[j] = kind < 6 ? GenAccess() : kind < 7 ? GenVector() : GenInt();
      }
    }
    bool faulted = false;
    compared += RunOne(code, n, /*has_loop=*/false, &faulted);
    faults += faulted;
  }
  EXPECT_GT(compared, 1000);
  EXPECT_GT(faults, 200);
}

TEST_F(Arm64HeavyFaultDifferentialFuzz, BranchesAndLoops) {
  seed_ = 0x5EED'0002;
  int compared = 0, faults = 0;
  for (int i = 0; i < 6000 * FuzzScale() && !HasFailure(); i++) {
    uint32_t code[40];
    const int n = 6 + Rnd() % 28;
    num_data_regs_ = 4 + Rnd() % 17;
    // The loop ends in SUBS x9, B.NE, possibly with an access between them.
    // Nothing else writes x9 and no branch skips the SUBS, so it terminates.
    const bool in_loop = Rnd() % 3 != 0;
    const bool has_gap = Rnd() % 2;
    const int body = in_loop ? n - 2 - has_gap : n;
    for (int j = 0; j < body; j++) {
      const uint32_t kind = Rnd() % 16;
      if (kind < 3 && j + 1 < body) {
        const uint32_t distance = 1 + Rnd() % (body - j);
        const uint32_t rt = Data();
        code[j] = kind == 0   ? 0x34000000 | ((Rnd() % 2) << 31) | ((Rnd() % 2) << 24) |
                                    (distance << 5) | rt  // cbz, cbnz
                  : kind == 1 ? 0x36000000 | ((Rnd() % 2) << 31) | ((Rnd() % 2) << 24) |
                                    ((Rnd() % 32) << 19) | (distance << 5) | rt  // tbz, tbnz
                              : 0x54000000 | (distance << 5) | (Rnd() % 14);
      } else {
        code[j] = kind < 8 ? GenAccess() : kind < 9 ? GenVector() : GenInt();
      }
    }
    if (in_loop) {
      const int head = Rnd() % body;
      code[body] = 0xf1000400 | (kCounter << 5) | kCounter;  // subs x9, x9, #1
      if (has_gap) code[body + 1] = GenAccess();
      code[n - 1] = 0x54000001 | (((head - (n - 1)) & 0x7ffff) << 5);  // b.ne head
    }
    bool faulted = false;
    compared += RunOne(code, n, in_loop, &faulted);
    faults += faulted;
  }
  EXPECT_GT(compared, 2000);
  EXPECT_GT(faults, 500);
}

}  // namespace

}  // namespace berberis
