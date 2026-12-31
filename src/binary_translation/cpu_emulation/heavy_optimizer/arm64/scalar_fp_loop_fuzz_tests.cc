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

// HEAVY-optimizer-vs-interpreter differential fuzzer for LOOPS of scalar FP code.
//
// In a loop the heavy tier keeps guest V registers in host registers, skips
// clearing upper halves that are already clear, and writes NZCV and the V slots
// only where the region can leave. So each case is a (possibly nested) loop of
// scalar FP, compares, selects, branches and guest memory accesses, and the
// complete state is compared at three kinds of exits:
//   * the end of the region;
//   * a guest memory access that faults, in any iteration;
//   * the first back-edge while a signal is pending.

#include "gtest/gtest.h"

#include <immintrin.h>
#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

#include "berberis/assembler/machine_code.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/heavy_optimizer/arm64/heavy_optimize_region.h"
#include "berberis/interpreter/arm64/interpreter.h"
#include "berberis/lite_translator/lite_translate_region.h"
#include "berberis/runtime_primitives/platform.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/scoped_exec_region.h"
#include "berberis/test_utils/testing_run_generated_code.h"

namespace berberis {

namespace {

int FuzzScale() {
  const char* e = getenv("BERBERIS_DIFFERENTIAL_FUZZ_EXHAUSTIVE");
  return e != nullptr && e[0] != '\0' && strcmp(e, "0") != 0 ? 25 : 1;
}

constexpr size_t kPage = 4096;
constexpr uint32_t kExceptionFlags = 0x3f;  // of MXCSR
constexpr uint32_t kFpsrIoc = 1;

const RecoveryMap* g_recovery_map;

void RecoverySegvHandler(int, siginfo_t*, void* raw_context) {
  auto* context = static_cast<ucontext_t*>(raw_context);
  auto it = g_recovery_map->find(context->uc_mcontext.gregs[REG_RIP]);
  if (it == g_recovery_map->end()) {
    signal(SIGSEGV, SIG_DFL);
    return;
  }
  context->uc_mcontext.gregs[REG_RIP] = it->second;
}

class Arm64HeavyScalarFpLoopFuzz : public ::testing::Test {
 protected:
  void SetUp() override {
    // One accessible page, then one that faults.
    memory_ = static_cast<uint8_t*>(
        mmap(nullptr, 2 * kPage, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0));
    ASSERT_NE(memory_, MAP_FAILED);
    ASSERT_EQ(mprotect(memory_ + kPage, kPage, PROT_NONE), 0);
    struct sigaction sa = {};
    sa.sa_sigaction = RecoverySegvHandler;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    ASSERT_EQ(sigaction(SIGSEGV, &sa, &old_sa_), 0);
  }

  void TearDown() override {
    sigaction(SIGSEGV, &old_sa_, nullptr);
    munmap(memory_, 2 * kPage);
  }

  uint64_t Rnd() {
    seed_ = seed_ * 6364136223846793005ULL + 1442695040888963407ULL;
    return seed_ >> 33;
  }
  uint32_t Rnd(uint32_t n) { return static_cast<uint32_t>(Rnd() % n); }

  // What the generated code may do with NaN: values come from arithmetic, or
  // from the inputs only (any NaN, infinity, zero or subnormal).
  enum class Corpus { kArithmetic, kSpecialValues };

  uint32_t RandomFloatBits(Corpus corpus) {
    static const uint32_t kSpecial[] = {
        0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0x7fc12345,
        0x7f800001, 0xffa00000, 0x00000001, 0x807fffff, 0x3f800000, 0xbf800000, 0x4f000000,
        0xcf000000, 0x4f800000, 0x5f000000, 0xdf000000, 0x5f800000, 0x7f7fffff, 0x3effffff,
        0x00800000, 0x7ff00000, 0xfff80000, 0x7ff80000, 0x41e00000, 0xc1e00000, 0x43e00000,
    };
    if (corpus == Corpus::kSpecialValues && Rnd(4) != 0) {
      return kSpecial[Rnd(std::size(kSpecial))];
    }
    // +-[2^-8, 2^8)
    return Rnd(2) << 31 | (119 + Rnd(16)) << 23 | static_cast<uint32_t>(Rnd() & 0x7fffff);
  }

  struct Program {
    std::vector<uint32_t> code;
    // Memory accessed by each instruction: base register (-1: none) and offset.
    std::vector<int> base;
    std::vector<uint32_t> offset;

    void Add(uint32_t insn, int base_reg = -1, uint32_t off = 0) {
      code.push_back(insn);
      base.push_back(base_reg);
      offset.push_back(off);
    }
  };

  // X0 and X1 address the memory, X2-X7 are data, X9 and X10 count loops.
  uint32_t X() { return 2 + Rnd(6); }
  uint32_t V() { return Rnd(num_v_); }

  void GenCompare(Program* p) {
    const uint32_t type = Rnd(2) << 22, rn = V() << 5, rm = V() << 16, cond = Rnd(16) << 12;
    switch (Rnd(8)) {
      case 0:  // fcmp #0.0
        return p->Add(0x1E202008 | type | rn | Rnd(2) << 4);
      case 1:  // fccmp
        return p->Add(0x1E200400 | type | rm | cond | rn | Rnd(2) << 4 | Rnd(16));
      case 2:  // subs xzr / wzr, register
        return p->Add(0x6B00001F | Rnd(2) << 31 | X() << 16 | X() << 5);
      default:  // fcmp
        return p->Add(0x1E202000 | type | rm | rn | Rnd(2) << 4);
    }
  }

  void GenSelect(Program* p) {
    const uint32_t cond = Rnd(16) << 12;
    switch (Rnd(6)) {
      case 0:  // csel, csinc, csinv, csneg
        return p->Add(0x9A800000 | Rnd(2) << 30 | Rnd(2) << 10 | X() << 16 | cond | X() << 5 | X());
      case 1:  // cset
        return p->Add(0x1A9F07E0 | cond | X());
      case 2:
        if (Rnd(3) == 0) {  // adc
          return p->Add(0x9A000000 | X() << 16 | X() << 5 | X());
        }
        // ccmp
        return p->Add(0xFA400800 | Rnd(32) << 16 | cond | X() << 5 | Rnd(16));
      default:  // fcsel
        return p->Add(0x1E200C00 | Rnd(2) << 22 | V() << 16 | cond | V() << 5 | V());
    }
  }

  void GenMemory(Program* p) {
    const int base = Rnd(2);
    const uint32_t rn = base << 5, load = Rnd(2);
    const uint32_t off = Rnd(8) * 16;
    if (Rnd(4) == 0) {  // ldp / stp of s, d or q, within 32 bytes
      const uint32_t size = Rnd(3);
      const uint32_t rt = V(), pair_off = off & ~31u;
      const uint32_t rt2 = (rt + 1) % num_v_;
      return p->Add(0x2D000000 | size << 30 | load << 22 | (pair_off >> (2 + size)) << 15 |
                        rt2 << 10 | rn | rt,
                    base, pair_off);
    }
    switch (Rnd(4)) {
      case 0:  // ldr / str q
        return p->Add(0x3D800000 | load << 22 | (off / 16) << 10 | rn | V(), base, off);
      case 1:  // ldr / str d
        return p->Add(0xFD000000 | load << 22 | (off / 8) << 10 | rn | V(), base, off);
      default:  // ldr / str s
        return p->Add(0xBD000000 | load << 22 | (off / 4) << 10 | rn | V(), base, off);
    }
  }

  void GenInsn(Program* p, Corpus corpus) {
    const uint32_t type = Rnd(2) << 22;
    const uint32_t rd = V(), rn = V() << 5, rm = V() << 16;
    switch (Rnd(corpus == Corpus::kArithmetic ? 20 : 13)) {
      case 0:
      case 1:
        return GenCompare(p);
      case 2:
      case 3:
        return GenSelect(p);
      case 4:
      case 5:
        return GenMemory(p);
      case 6:  // fmov, fabs, fneg
        return p->Add(0x1E204000 | type | Rnd(3) << 15 | rn | rd);
      case 7: {  // fcvtzs, fcvtzu, fcvtns, fcvtnu, fcvtas, fcvtau
        const uint32_t kind[] = {0x180000, 0x190000, 0x180000, 0x190000, 0x000000, 0x010000};
        return p->Add(0x1E200000 | Rnd(2) << 31 | type | kind[Rnd(6)] | rn | X());
      }
      case 8:  // fmov between general and FP registers
        switch (Rnd(4)) {
          case 0:
            return p->Add(0x1E260000 | rn | X());
          case 1:
            return p->Add(0x9E660000 | rn | X());
          case 2:
            return p->Add(0x1E270000 | X() << 5 | rd);
          default:
            return p->Add(0x9E670000 | X() << 5 | rd);
        }
      case 9:  // fmax, fmin, fmaxnm, fminnm
        if (!allow_interpret_exit_) {
          return GenCompare(p);
        }
        return p->Add(0x1E204800 | type | rm | Rnd(4) << 12 | rn | rd);
      case 10:
        switch (Rnd(5)) {
          case 0:  // eor .16b
            return p->Add(0x6E201C00 | rm | rn | rd);
          case 1:  // orr .16b
            return p->Add(0x4EA01C00 | rm | rn | rd);
          case 2:  // mov v.s[i], v.s[j]
            return p->Add(0x6E040400 | Rnd(4) << 19 | Rnd(4) << 13 | rn | rd);
          case 3:  // dup .4s
            return p->Add(0x4E040400 | Rnd(4) << 19 | rn | rd);
          default:  // mov s, v.s[i]
            return p->Add(0x5E040400 | Rnd(4) << 19 | rn | rd);
        }
      case 11:
        if (!allow_interpret_exit_ || Rnd(4) != 0) {
          return GenSelect(p);
        }
        if (Rnd(2)) {  // frecpe / frsqrte s
          return p->Add(0x5EA1D800 | Rnd(2) << 29 | rn | rd);
        } else {  // .2s, .4s
          return p->Add(0x0EA1D800 | Rnd(2) << 29 | Rnd(2) << 30 | rn | rd);
        }
      case 12:  // add x, x, #imm (keeps the flags)
        return p->Add(0x91000000 | Rnd(256) << 10 | X() << 5 | X());
      case 13:
      case 14:  // fmul, fdiv, fadd, fsub
        return p->Add(0x1E200800 | type | rm | Rnd(4) << 12 | rn | rd);
      case 15:
      case 16:  // fmadd, fmsub, fnmadd, fnmsub
        return p->Add(0x1F000000 | type | Rnd(2) << 21 | rm | Rnd(2) << 15 | V() << 10 | rn | rd);
      case 17:
        switch (Rnd(3)) {
          case 0:  // fsqrt
            return p->Add(0x1E21C000 | type | rn | rd);
          case 1:  // fcvt between s and d
            return p->Add((Rnd(2) ? 0x1E22C000 : 0x1E624000) | rn | rd);
          default: {  // frintn, p, m, z, a
            return p->Add(0x1E244000 | type | Rnd(5) << 15 | rn | rd);
          }
        }
      case 18:  // scvtf, ucvtf
        return p->Add(0x1E220000 | Rnd(2) << 31 | type | Rnd(2) << 16 | X() << 5 | rd);
      default:
        switch (Rnd(3)) {
          case 0:  // fmul .4s
            return p->Add(0x6E20DC00 | rm | rn | rd);
          case 1:  // fadd .4s
            return p->Add(0x4E20D400 | rm | rn | rd);
          default:  // fmla .4s
            return p->Add(0x4E20CC00 | rm | rn | rd);
        }
    }
  }

  void GenBody(Program* p, int insns, Corpus corpus) {
    // Forward branches to fix up: index of the branch and instructions to skip.
    std::vector<std::pair<size_t, size_t>> branches;
    for (int i = 0; i < insns; i++) {
      if (Rnd(8) == 0) {
        branches.push_back({p->code.size(), p->code.size() + 2 + Rnd(6)});
        p->Add(0x54000000 | Rnd(14));  // b.cond
      }
      GenInsn(p, corpus);
    }
    for (auto [at, target] : branches) {
      target = std::min(target, p->code.size());
      p->code[at] |= (target - at) << 5;
    }
  }

  void GenBackEdge(Program* p, uint32_t counter, size_t target) {
    // Either overwrites NZCV before the branch or carries it around the loop.
    const bool cbnz = Rnd(2);
    p->Add((cbnz ? 0xD1000400 : 0xF1000400) | counter << 5 | counter);
    const uint32_t imm19 = static_cast<uint32_t>(target - p->code.size()) & 0x7ffff;
    p->Add(cbnz ? 0xB5000000 | imm19 << 5 | counter : 0x54000001 | imm19 << 5);
  }

  Program GenProgram(Corpus corpus) {
    Program p;
    static const int kNumV[] = {3, 6, 12, 18, 32};
    num_v_ = kNumV[Rnd(std::size(kNumV))];
    const int insns = 4 + Rnd(num_v_ > 12 ? 40 : 20);
    GenBody(&p, Rnd(4), corpus);
    const size_t outer = p.code.size();
    GenBody(&p, insns, corpus);
    if (Rnd(3) == 0) {
      p.Add(0xD2800000 | (1 + Rnd(3)) << 5 | 10);  // mov x10, #n
      const size_t inner = p.code.size();
      GenBody(&p, insns / 2 + 1, corpus);
      GenBackEdge(&p, 10, inner);
      GenBody(&p, Rnd(4), corpus);
    }
    if (Rnd(2)) {
      p.Add(0x91010021);  // add x1, x1, #64
    }
    GenBackEdge(&p, 9, outer);
    GenBody(&p, Rnd(4), corpus);
    return p;
  }

  // Whether the next instruction is an FRECPE or FRSQRTE that the heavy tier
  // leaves to the interpreter: neither zero, infinity nor a normal result.
  bool IsEstimateForInterpreter(const Program& p) const {
    const uint32_t insn = p.code[(state_.cpu.insn_addr - ToGuestAddr(p.code.data())) / 4];
    const bool is_scalar = (insn & 0xDFFFFC00) == 0x5EA1D800;
    if (!is_scalar && (insn & 0x9FFFFC00) != 0x0EA1D800) {
      return false;
    }
    const bool is_rsqrt = insn & (1u << 29);
    uint32_t lanes[4];
    memcpy(lanes, &state_.cpu.v[(insn >> 5) & 31], sizeof(lanes));
    return std::any_of(lanes, lanes + (is_scalar ? 1 : insn & (1u << 30) ? 4 : 2), [&](uint32_t x) {
      const uint32_t magnitude = x & 0x7fffffff;
      if (magnitude == 0 || (is_rsqrt ? x : magnitude) == 0x7f800000) {
        return false;
      }
      return (is_rsqrt ? x : magnitude) < 0x00800000 ||
             (is_rsqrt ? x : magnitude) > (is_rsqrt ? 0x7f7fffff : (253u << 23) - 1);
    });
  }

  struct Snapshot {
    CPUState cpu;
    std::vector<uint8_t> memory;
  };

  void Start(GuestAddr pc) {
    state_.pending_signals_status = kPendingSignalsDisabled;
    state_.cpu = init_.cpu;
    state_.cpu.insn_addr = pc;
    memcpy(memory_, init_.memory.data(), kPage);
  }

  // What MRS FPSR would return: the host's flags are only added to it then.
  uint32_t GetFpsr() const {
    const uint32_t flags = _mm_getcsr();
    return state_.cpu.emulated_fpsr | (flags & 1) | ((flags >> 1) & 0x1e);
  }

  Snapshot Finish() {
    return {state_.cpu, std::vector<uint8_t>(memory_, memory_ + kPage)};
  }

  void RandomizeInit(Corpus corpus, bool may_fault) {
    init_.cpu = {};
    for (int i = 0; i < 31; i++) {
      init_.cpu.x[i] = Rnd(3) == 0 ? Rnd(16) : (Rnd() << 33 | Rnd() << 2 | Rnd(4));
    }
    init_.cpu.x[0] = ToGuestAddr(memory_ + 512);
    init_.cpu.x[1] =
        ToGuestAddr(may_fault ? memory_ + kPage - 64 * (1 + Rnd(3)) : memory_ + 1024);
    init_.cpu.x[9] = 1 + Rnd(4);
    init_.cpu.flags = static_cast<uint16_t>(Rnd() & kFlagsNZCVMask);
    for (auto& v : init_.cpu.v) {
      uint32_t lanes[4];
      std::generate(std::begin(lanes), std::end(lanes), [&] { return RandomFloatBits(corpus); });
      memcpy(&v, lanes, sizeof(v));
    }
    init_.memory.resize(kPage);
    for (size_t i = 0; i < kPage; i += 4) {
      uint32_t bits = RandomFloatBits(corpus);
      memcpy(&init_.memory[i], &bits, 4);
    }
  }

  bool HasNaN() const {
    for (const auto& v : state_.cpu.v) {
      float s[4];
      double d[2];
      memcpy(s, &v, sizeof(s));
      memcpy(d, &v, sizeof(d));
      if (std::any_of(std::begin(s), std::end(s), [](float x) { return std::isnan(x); }) ||
          std::isnan(d[0]) || std::isnan(d[1])) {
        return true;
      }
    }
    return false;
  }

  // Whether the next instruction accesses the page that faults.
  bool WillFault(const Program& p) const {
    const size_t i = (state_.cpu.insn_addr - ToGuestAddr(p.code.data())) / 4;
    return p.base[i] >= 0 &&
           state_.cpu.x[p.base[i]] + p.offset[i] >= ToGuestAddr(memory_ + kPage);
  }

  std::string Describe(const Program& p, const Snapshot& heavy, const Snapshot& interp) {
    char buf[160];
    const bool memory_differs = heavy.memory != interp.memory;
    std::string text;
    auto add = [&](const char* name, int i, uint64_t h, uint64_t l) {
      if (h != l) {
        snprintf(buf, sizeof(buf), "%s%d heavy %016llx interp %016llx\n", name, i,
                 static_cast<unsigned long long>(h), static_cast<unsigned long long>(l));
        text += buf;
      }
    };
    const GuestAddr start = ToGuestAddr(p.code.data());
    add("insn ", 0, (heavy.cpu.insn_addr - start) / 4, (interp.cpu.insn_addr - start) / 4);
    for (int i = 0; i < 31; i++) {
      add("x", i, heavy.cpu.x[i], interp.cpu.x[i]);
    }
    add("sp", 0, heavy.cpu.sp, interp.cpu.sp);
    add("nzcv", 0, heavy.cpu.flags & kFlagsNZCVMask, interp.cpu.flags & kFlagsNZCVMask);
    for (int i = 0; i < 32; i++) {
      add("v.lo ", i, static_cast<uint64_t>(heavy.cpu.v[i]), static_cast<uint64_t>(interp.cpu.v[i]));
      add("v.hi ", i, static_cast<uint64_t>(heavy.cpu.v[i] >> 64),
          static_cast<uint64_t>(interp.cpu.v[i] >> 64));
    }
    for (size_t i = 0; memory_differs && i < kPage; i++) {
      add("mem ", static_cast<int>(i), heavy.memory[i], interp.memory[i]);
    }
    if (!text.empty()) {
      for (uint32_t insn : p.code) {
        snprintf(buf, sizeof(buf), "%02x %02x %02x %02x ", insn & 0xff, (insn >> 8) & 0xff,
                 (insn >> 16) & 0xff, insn >> 24);
        text += buf;
      }
    }
    return text;
  }

  enum class Exit { kEnd, kFault, kPendingSignal };

  bool RunRandomCase(Corpus corpus, Exit exit) {
    // A NaN operand of FMAX or a special operand of FRECPE leaves the region for
    // the interpreter, which then runs past the exit under test. RunCase drops
    // the few such cases of arithmetic.
    allow_interpret_exit_ = corpus == Corpus::kArithmetic || exit == Exit::kEnd;
    const Program p = GenProgram(corpus);
    RandomizeInit(corpus, exit == Exit::kFault);
    return Translate(p) && RunCase(p, exit, corpus);
  }

  // Returns false if the heavy tier does not translate all of p.
  bool Translate(const Program& p) {
    const GuestAddr start = ToGuestAddr(p.code.data());
    const GuestAddr end = start + p.code.size() * 4;
    MachineCode machine_code;
    auto [stop, ok, num] =
        HeavyOptimizeRegion(start, &machine_code, HeavyOptimizeParams{.end_pc = end});
    if (!ok || stop != end) {
      declined_++;
      return false;
    }
    TranslationCache::GetInstance()->InvalidateGuestRange(start, end + 4);
    exec_ = std::make_unique<ScopedExecRegion>(&machine_code);
    g_recovery_map = &exec_->recovery_map();
    return true;
  }

  // Run a straight-line program with the same inputs and MXCSR mode as RunCase.
  bool RunLite(const Program& p) {
    const GuestAddr start = ToGuestAddr(p.code.data());
    const GuestAddr end = start + p.code.size() * 4;
    MachineCode machine_code;
    auto [ok, stop] = TryLiteTranslateRegion(
        start, &machine_code, LiteTranslateParams{.end_pc = end, .allow_dispatch = false});
    if (!ok || stop != end) return false;
    ScopedExecRegion lite(&machine_code);
    Start(start);
    const uint32_t mxcsr = _mm_getcsr();
    _mm_setcsr(mxcsr & ~kExceptionFlags);
    TestingRunGeneratedCode(&state_, lite.get(), end);
    lite_fpsr_ = GetFpsr();
    _mm_setcsr(mxcsr);
    return state_.cpu.insn_addr == end;
  }

  // Runs p, just translated, from init_ and compares. Returns false if there
  // was nothing to compare.
  bool RunCase(const Program& p, Exit exit, Corpus corpus) {
    const GuestAddr start = ToGuestAddr(p.code.data());
    const GuestAddr end = start + p.code.size() * 4;

    // The interpreter up to the exit under test.
    const uint32_t mxcsr = _mm_getcsr();
    _mm_setcsr(mxcsr & ~kExceptionFlags);
    Start(start);
    bool faulted = false, nan = false, runs_past_exit = false;
    for (int steps = 0; state_.cpu.insn_addr != end; steps++) {
      if (steps > 4096) {
        ADD_FAILURE() << "the generated loop does not end";
        return false;
      }
      if (WillFault(p)) {
        faulted = true;
        break;
      }
      runs_past_exit |= exit != Exit::kEnd && IsEstimateForInterpreter(p);
      const GuestAddr pc = state_.cpu.insn_addr;
      InterpretInsn(&state_);
      if (exit == Exit::kPendingSignal && state_.cpu.insn_addr <= pc) {
        break;
      }
      nan |= corpus == Corpus::kArithmetic && HasNaN();
    }
    // NaN payloads of arithmetic are not the subject here.
    if (nan || runs_past_exit || faulted != (exit == Exit::kFault)) {
      nan_ += nan;
      return false;
    }
    const Snapshot interp = Finish();
    interp_fpsr_ = GetFpsr();

    Start(start);
    if (exit == Exit::kPendingSignal) {
      state_.pending_signals_status = kPendingSignalsPresent;
    }
    _mm_setcsr(mxcsr & ~kExceptionFlags);
    TestingRunGeneratedCode(&state_, exec_->get(), end);
    heavy_fpsr_ = GetFpsr();
    exit_nzcv_ = state_.cpu.flags & kFlagsNZCVMask;
    _mm_setcsr(mxcsr);
    // An exit through the interpreter leaves an entry for the code behind it.
    TranslationCache::GetInstance()->InvalidateGuestRange(start, end + 4);
    // A jump into the instructions between a flag setter and its fused B.cond
    // leaves the region: interpret the rest, up to the same exit. The target of
    // such a jump can be a loop header, so look at the loop counters as well.
    bool done = exit == Exit::kPendingSignal && state_.cpu.insn_addr == interp.cpu.insn_addr &&
                state_.cpu.x[9] == interp.cpu.x[9] && state_.cpu.x[10] == interp.cpu.x[10];
    for (int steps = 0; !done && steps < 4096; steps++) {
      const GuestAddr pc = state_.cpu.insn_addr;
      if (pc == end || WillFault(p)) {
        break;
      }
      InterpretInsn(&state_);
      done = exit == Exit::kPendingSignal && state_.cpu.insn_addr <= pc;
    }
    Snapshot heavy = Finish();
    if (exit != Exit::kEnd && ((heavy.cpu.flags ^ interp.cpu.flags) & kFlagsNZCVMask) != 0) {
      // In a loop NZCV can be out of date if the code ahead overwrites it unread.
      // Then it makes no difference at the end.
      EXPECT_EQ(Describe(p, Resume(p, heavy), Resume(p, interp)), "");
      heavy.cpu.flags = interp.cpu.flags;
    }
    const std::string diff = Describe(p, heavy, interp);
    EXPECT_EQ(diff, "");
    return true;
  }

  // Compare all three tiers against an independent result, including the
  // sticky flags. RunCase also checks the interpreter's full register file.
  void CheckFpResult(const Program& p, __uint128_t expected, uint32_t flags, uint32_t mode) {
    const uint32_t saved = _mm_getcsr();
    _mm_setcsr(_MM_MASK_MASK | mode);
    const bool heavy = RunCase(p, Exit::kEnd, Corpus::kSpecialValues);
    const auto result = state_.cpu.v[0];
    const bool lite = RunLite(p);
    _mm_setcsr(saved);
    ASSERT_TRUE(heavy);
    ASSERT_TRUE(lite);
    EXPECT_EQ(result, expected);
    EXPECT_EQ(state_.cpu.v[0], expected);
    EXPECT_EQ(interp_fpsr_, flags);
    EXPECT_EQ(heavy_fpsr_, flags);
    EXPECT_EQ(lite_fpsr_, flags);
  }

  // Interprets p from an exit to its end, with no more faults.
  Snapshot Resume(const Program& p, const Snapshot& from) {
    Start(from.cpu.insn_addr);
    state_.cpu = from.cpu;
    state_.cpu.x[1] = ToGuestAddr(memory_ + 1024);
    memcpy(memory_, from.memory.data(), kPage);
    const GuestAddr end = ToGuestAddr(p.code.data()) + p.code.size() * 4;
    for (int steps = 0; state_.cpu.insn_addr != end && !WillFault(p); steps++) {
      if (steps > 4096) {
        ADD_FAILURE() << "the generated loop does not end";
        break;
      }
      InterpretInsn(&state_);
    }
    return Finish();
  }

  void Fuzz(uint64_t seed, Corpus corpus, Exit exit, int cases, int min_compared) {
    seed_ = seed;
    int compared = 0;
    for (int i = 0; i < cases * FuzzScale() && !HasFailure(); i++) {
      compared += RunRandomCase(corpus, exit);
    }
    // Without FMA the tier bails on FMADD and the like, so on most programs.
    if (host_platform::kHasFMA && !HasFailure()) {
      EXPECT_GE(compared, min_compared);
    }
    printf("%d compared, %d not translated, %d with a NaN\n", compared, declined_, nan_);
  }

  ThreadState state_{};
  std::unique_ptr<ScopedExecRegion> exec_;
  Snapshot init_;
  uint8_t* memory_ = nullptr;
  uint64_t seed_ = 0;
  uint32_t num_v_ = 0;
  // Cumulative exception flags of the last case.
  uint32_t interp_fpsr_ = 0;
  uint32_t lite_fpsr_ = 0;
  uint32_t heavy_fpsr_ = 0;
  uint16_t exit_nzcv_ = 0;  // Raw flags before any interpreter resume.
  bool allow_interpret_exit_ = false;
  int declined_ = 0;
  int nan_ = 0;
  struct sigaction old_sa_ = {};
};

// Every condition after every outcome of a comparison, for each kind of
// instruction that can take the result straight from the host comparison.
TEST_F(Arm64HeavyScalarFpLoopFuzz, EveryConditionAfterACompare) {
  const uint64_t kSingles[] = {0x00000000, 0x80000000, 0x3f800000, 0xbf800000, 0x7f800000,
                               0xff800000, 0x7fc00000, 0xffc12345, 0x7f800001, 0x00000001};
  const uint64_t kDoubles[] = {0x0000000000000000, 0x8000000000000000, 0x3ff0000000000000,
                               0xbff0000000000000, 0x7ff0000000000000, 0xfff0000000000000,
                               0x7ff8000000000000, 0xfff8000000012345, 0x7ff0000000000001,
                               0x0000000000000001};
  const uint32_t kCompares[] = {
      0x1E212000,  // fcmp s0, s1
      0x1E202008,  // fcmp s0, #0.0
      0x1E21A402,  // fccmp s0, s1, #2, ge
  };
  const uint32_t kReaders[] = {
      0x1E230C44,  // fcsel s4, s2, s3
      0x1E630C44,  // fcsel d4, d2, d3
      0x9A830044,  // csel x4, x2, x3
      0x9A9F07E4,  // csinc x4, xzr, xzr
      0x54000040,  // b.cond .+8, over the next instruction
  };
  init_.memory.assign(kPage, 0);
  int compared = 0;
  for (int is_double = 0; is_double < 2; is_double++) {
    for (uint32_t compare : kCompares) {
      for (uint32_t reader : kReaders) {
        for (uint32_t cond = 0; cond < 14; cond++) {
          const bool is_branch = reader >> 24 == 0x54;
          Program p;
          p.Add(compare | is_double << 22);
          p.Add(reader | (is_branch ? cond : cond << 12));
          p.Add(0x910004A5);  // add x5, x5, #1
          ASSERT_TRUE(Translate(p));
          for (size_t i = 0; i < 10; i++) {
            for (size_t j = 0; j < 10; j++) {
              init_.cpu = {};
              // Arbitrary bits above the scalars, and a true condition for FCCMP.
              const uint64_t high = is_double ? 0 : uint64_t{0x7f800001} << 32;
              const uint64_t n = is_double ? kDoubles[i] : kSingles[i];
              const uint64_t m = is_double ? kDoubles[j] : kSingles[j];
              for (int v = 0; v < 5; v++) {
                const uint64_t low = v == 0 ? n : v == 1 ? m : 0x1111111122222222 * v;
                init_.cpu.v[v] = static_cast<__uint128_t>(0x7ff0000000000001) << 64 | high | low;
              }
              for (int x = 2; x < 6; x++) {
                init_.cpu.x[x] = 0x123456789 * x;
              }
              compared += RunCase(p, Exit::kEnd, Corpus::kSpecialValues);
              ASSERT_FALSE(HasFailure());
              // The comparisons raise Invalid Operation for a signaling NaN only,
              // however often and in whichever form the host repeats them.
              const bool has_signaling_nan = i == 8 || (j == 8 && compare != kCompares[1]);
              ASSERT_EQ(heavy_fpsr_ & kFpsrIoc, has_signaling_nan ? kFpsrIoc : 0)
                  << std::hex << p.code[0] << " " << p.code[1] << " n " << n << " m " << m;
            }
          }
        }
      }
    }
  }
  EXPECT_EQ(compared, 2 * 3 * 5 * 14 * 100);
}

// A taken and a skipped FCCMP can feed the same predicate with entirely
// different NZCV. Exercise both paths and compare the live-out flags, the
// following branch, and the sticky Invalid Operation bit to the interpreter.
TEST_F(Arm64HeavyScalarFpLoopFuzz, FccmpFallbackEveryImmediateAndCondition) {
  struct Format {
    uint32_t type;
    uint64_t neg_zero, infinity, quiet, signaling;
  };
  constexpr Format kFormats[] = {
      {0, 0x80000000, 0x7f800000, 0x7fc00000, 0x7f800001},
      {1, 0x8000000000000000, 0x7ff0000000000000, 0x7ff8000000000000, 0x7ff0000000000001},
      {3, 0x8000, 0x7c00, 0x7e00, 0x7c01},
  };
  init_.memory.assign(kPage, 0);
  for (auto [type, neg_zero, infinity, quiet, signaling] : kFormats) {
    if (type == 3 && !host_platform::kHasF16C) continue;
    for (uint32_t cond = 0; cond < 16; ++cond) {
      for (uint32_t nzcv = 0; nzcv < 16; ++nzcv) {
        Program p;
        p.Add(0x1E210400 | type << 22 | nzcv);        // fccmp v0, v1, #nzcv, eq
        p.Add(0x1E230450 | type << 22 | cond << 12);  // fccmpe v2, v3, #0, cond
        p.Add(0x54000040 | ((cond + 5) % 14));        // b.cond .+8
        p.Add(0x910004A5);                            // add x5, x5, #1
        ASSERT_TRUE(Translate(p));
        for (auto value : {neg_zero, infinity, quiet, signaling, uint64_t{1}}) {
          for (bool take : {false, true}) {
            init_.cpu = {};
            init_.cpu.flags = take ? CPUState::kFlagZero : 0;
            init_.cpu.emulated_fpsr = 2;
            init_.cpu.v[0] = value;
            init_.cpu.v[2] = value;
            ASSERT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
            ASSERT_EQ(heavy_fpsr_, interp_fpsr_) << type << " " << cond << " " << nzcv;
          }
        }
      }
    }
  }
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, FccmpFallbackAcrossScalarArithmetic) {
  init_.memory.assign(kPage, 0);
  for (bool direct : {false, true}) {
    Program p;
    if (direct) p.Add(0xB4000066);  // cbz x6, .+12: jump straight to second FCCMP
    p.Add(0x1E210408);              // fccmp s0, s1, #8, eq
    p.Add(0x1E230842);              // fmul s2, s2, s3
    p.Add(0x1E244452);              // fccmpe s2, s4, #2, mi
    p.Add(0x54000048);              // b.hi .+8
    p.Add(0x910004A5);              // add x5, x5, #1
    ASSERT_TRUE(Translate(p));
    for (uint32_t mode : {_MM_ROUND_NEAREST, _MM_ROUND_DOWN, _MM_ROUND_UP, _MM_ROUND_TOWARD_ZERO}) {
      for (unsigned i = 0; i < 4; ++i) {
        init_.cpu = {};
        init_.cpu.flags = (i & 1) ? CPUState::kFlagZero : 0;
        init_.cpu.x[6] = i >> 1;
        init_.cpu.v[2] = 0x3f800001;
        init_.cpu.v[3] = 0x3f800001;
        init_.cpu.v[4] = 0x3f800002;
        const uint32_t saved = _mm_getcsr();
        _mm_setcsr(_MM_MASK_MASK | mode);
        const bool compared = RunCase(p, Exit::kEnd, Corpus::kArithmetic);
        _mm_setcsr(saved);
        ASSERT_TRUE(compared);
        EXPECT_EQ(heavy_fpsr_, interp_fpsr_);
      }
    }
  }
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, FccmpFallbackAtSignalAndFaultExits) {
  init_.memory.assign(kPage, 0);
  for (bool fault : {false, true}) {
    Program p;
    p.Add(0x1E210408);                   // fccmp s0, s1, #8, eq
    if (fault) p.Add(0xF9400027, 1, 0);  // ldr x7, [x1]: must not bypass
    p.Add(0x1E234452);                   // fccmpe s2, s3, #2, mi
    p.Add(0x54000048);                   // b.hi .+8
    p.Add(0x910004A5);                   // add x5, x5, #1
    p.Add(0xD1000529);                   // sub x9, x9, #1
    p.Add(0xB5000009 | ((-static_cast<uint32_t>(p.code.size()) & 0x7ffff) << 5));  // cbnz x9, loop
    ASSERT_TRUE(Translate(p));
    for (bool take : {false, true}) {
      init_.cpu = {};
      init_.cpu.flags = take ? CPUState::kFlagZero : 0;
      init_.cpu.x[1] = ToGuestAddr(memory_ + kPage);
      init_.cpu.x[9] = 3;
      init_.cpu.v[2] = 0x7fc00000;
      ASSERT_TRUE(RunCase(p, fault ? Exit::kFault : Exit::kPendingSignal, Corpus::kSpecialValues));
      EXPECT_EQ(heavy_fpsr_, interp_fpsr_);
      EXPECT_EQ(state_.cpu.x[9], fault ? 3u : 2u);
      const uint16_t expected = fault
                                    ? (take ? CPUState::kFlagZero | CPUState::kFlagCarry
                                            : CPUState::kFlagNegative)
                                    : (take ? CPUState::kFlagCarry
                                            : CPUState::kFlagCarry | CPUState::kFlagOverflow);
      EXPECT_EQ(exit_nzcv_, expected);
    }
  }
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, NaNExceptionsOfScalarCompares) {
  struct Format {
    uint32_t type;
    uint64_t quiet;
    uint64_t signaling;
  };
  constexpr Format kFormats[] = {
      {0, 0x7fc00000, 0x7f800001},
      {1, 0x7ff8000000000000, 0x7ff0000000000001},
      {3, 0x7e00, 0x7c01},
  };
  init_.memory.assign(kPage, 0);
  for (auto [type, quiet, signaling] : kFormats) {
    if (type == 3 && !host_platform::kHasF16C) continue;
    auto check = [&](uint32_t insn, uint64_t n, uint64_t m, bool eq, uint16_t nzcv, uint32_t ioc) {
      Program p;
      p.Add(insn | type << 22);
      SCOPED_TRACE(::testing::Message() << std::hex << p.code[0] << " " << n << " " << m);
      init_.cpu = {};
      init_.cpu.v[0] = n;
      init_.cpu.v[1] = m;
      init_.cpu.flags = eq ? CPUState::kFlagZero : 0;
      init_.cpu.emulated_fpsr = 2;  // Keep a previous divide-by-zero flag.
      ASSERT_TRUE(Translate(p));
      ASSERT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
      EXPECT_EQ(state_.cpu.flags & kFlagsNZCVMask, nzcv);
      EXPECT_EQ(interp_fpsr_, 2u | ioc);
      EXPECT_EQ(heavy_fpsr_, 2u | ioc);
      ASSERT_TRUE(RunLite(p));
      EXPECT_EQ(state_.cpu.flags & kFlagsNZCVMask, nzcv);
      EXPECT_EQ(lite_fpsr_, 2u | ioc);
    };
    check(0x1E212000, quiet, 0, false, kFlagsFpUnordered, 0);           // fcmp
    check(0x1E212000, quiet, signaling, false, kFlagsFpUnordered, 1);
    check(0x1E212010, quiet, 0, false, kFlagsFpUnordered, 1);           // fcmpe
    check(0x1E212010, 0, 0, false, kFlagsFpEqual, 0);
    check(0x1E202018, quiet, 0, false, kFlagsFpUnordered, 1);           // fcmpe #0.0
    check(0x1E210408, 0, quiet, true, kFlagsFpUnordered, 0);            // fccmp #8, eq
    check(0x1E210418, 0, quiet, true, kFlagsFpUnordered, 1);            // fccmpe #8, eq
    check(0x1E210418, quiet, signaling, false, CPUState::kFlagNegative, 0);
  }
}

// An EQ branch or SIMD select may repeat the comparison with a quiet
// instruction. The following CMP overwrites NZCV before the region exit.
TEST_F(Arm64HeavyScalarFpLoopFuzz, FusedCompareStillSignalsOnQuietNaN) {
  init_.memory.assign(kPage, 0);
  init_.cpu = {};
  init_.cpu.v[0] = 0x7fc00000;
  init_.cpu.v[3] = 0x3f800000;
  for (uint32_t reader : {0x54000040u, 0x9A830044u, 0x1E230C44u}) {  // b.eq .+8, csel, fcsel
    Program p;
    p.Add(0x1E202018);  // fcmpe s0, #0.0
    p.Add(reader);
    p.Add(0x910004A5);  // add x5, x5, #1
    p.Add(0xEB02003F);  // cmp x1, x2
    ASSERT_TRUE(Translate(p));
    ASSERT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
    EXPECT_EQ(heavy_fpsr_, kFpsrIoc);
  }
}

// A comparison raises Invalid Operation also on a path where nothing reads its result.
TEST_F(Arm64HeavyScalarFpLoopFuzz, InvalidOperationOfAnUnreadCompare) {
  Program unread;
  unread.Add(0x1E212000);  // fcmp s0, s1
  unread.Add(0xEB02003F);  // cmp x1, x2
  Program read_on_other_path;
  read_on_other_path.Add(0x1E202008);  // fcmp s0, #0.0
  read_on_other_path.Add(0xB5000042);  // cbnz x2, .+8
  read_on_other_path.Add(0x9A9F17E4);  // cset x4, eq
  read_on_other_path.Add(0xEB02003F);  // cmp x1, x2
  init_ = {};
  init_.memory.assign(kPage, 0);
  init_.cpu.v[0] = 0x7f800001;  // signaling NaN
  init_.cpu.x[2] = 1;
  for (const Program& p : {unread, read_on_other_path}) {
    ASSERT_TRUE(Translate(p));
    EXPECT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
    EXPECT_EQ(heavy_fpsr_ & kFpsrIoc, kFpsrIoc);
  }
}

// Exact products just below 1 or 2 after addition. Android 17 libm can
// return the power of two instead of its predecessor.
TEST_F(Arm64HeavyScalarFpLoopFuzz, DoubleFmaAtBinadeBoundary) {
  if (!host_platform::kHasFMA || !host_platform::kHasAVX) GTEST_SKIP();
  constexpr struct {
    uint64_t n, m, addend;
  } cases[] = {
      {0x40e4efa41f6e3378, 0xbb9c39f7288f311e, 0x3ff0000000000000},
      {0x4196ea17b35accec, 0xbaf9f26197f8c275, 0x4000000000000000},
      {0x3e2c5ded5b0adf66, 0xbe5ca4aebe57d358, 0x3ff0000000000000},
  };
  auto both = [](uint64_t x) { return (static_cast<__uint128_t>(x) << 64) | x; };
  init_ = {};
  init_.memory.assign(kPage, 0);
  // FMADD D0,D1,D2,D0, FMLA D0,D1,V2.D[0], FMLA V0.2D,V1.2D,V2.D[0],
  // FMLA V0.2D,V1.2D,V2.2D, FRECPS D0,D1,D2.
  for (uint32_t op : {0x1f420020, 0x5fc21020, 0x4fc21020, 0x4e62cc20, 0x5e62fc20}) {
    SCOPED_TRACE(op);
    Program p;
    p.Add(op);
    ASSERT_TRUE(Translate(p));
    const bool step = op == 0x5e62fc20;
    const bool vector = op == 0x4fc21020 || op == 0x4e62cc20;
    for (auto [n, m, a] : cases) {
      if (step && a != 0x4000000000000000) continue;
      init_.cpu.v[0] = both(a);
      init_.cpu.v[1] = both(n);
      init_.cpu.v[2] = both(step ? m ^ (uint64_t{1} << 63) : m);
      CheckFpResult(p, vector ? both(a - 1) : a - 1, 1u << 4, _MM_ROUND_NEAREST);
    }
  }
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, FrintResultsAndInexact) {
  // 2.5 in S1 or both lanes of V1.2S, signaling NaNs in every unused lane.
  constexpr struct {
    uint32_t scalar, vector, expected;
  } cases[] = {
      {0x1e244020, 0x0e218820, 0x40000000},  // FRINTN
      {0x1e24c020, 0x0ea18820, 0x40400000},  // FRINTP
      {0x1e254020, 0x0e219820, 0x40000000},  // FRINTM
      {0x1e25c020, 0x0ea19820, 0x40000000},  // FRINTZ
      {0x1e264020, 0x2e218820, 0x40400000},  // FRINTA
      {0x1e274020, 0x2e219820, 0x40400000},  // FRINTX with FPCR.RMode = RP
      {0x1e27c020, 0x2ea19820, 0x40400000},  // FRINTI with FPCR.RMode = RP
  };
  init_ = {};
  init_.memory.assign(kPage, 0);
  init_.cpu.cached_fpcr = 1u << 22;
  init_.cpu.emulated_fpsr = 2;
  for (auto [scalar, vector, expected] : cases) {
    for (uint32_t op : {scalar, vector}) {
      SCOPED_TRACE(op);
      Program p;
      p.Add(op);
      ASSERT_TRUE(Translate(p));
      init_.cpu.v[1] = (static_cast<__uint128_t>(0x7f8000017f800001) << 64) |
                       (op == scalar ? 0x7f80000140200000 : 0x4020000040200000);
      const uint64_t result = op == scalar ? expected : uint64_t{expected} * 0x100000001;
      CheckFpResult(p, result, scalar == 0x1e274020 ? 0x12 : 2, _MM_ROUND_UP);
    }
  }
}

// A dead destination does not make the cumulative exception flags dead.
TEST_F(Arm64HeavyScalarFpLoopFuzz, FrintFlagsSurviveOverwrittenResult) {
  init_ = {};
  init_.memory.assign(kPage, 0);
  init_.cpu.v[2] = 0x3f800000;
  for (uint32_t op : {0x1e274020, 0x1e264020, 0x2e219820, 0x2e218820}) {
    SCOPED_TRACE(op);
    Program p;
    p.Add(op);          // FRINTX or FRINTA, scalar S or vector .2S
    p.Add(0x1e204040);  // fmov s0, s2
    ASSERT_TRUE(Translate(p));
    const bool exact = op == 0x1e274020 || op == 0x2e219820;
    init_.cpu.v[1] = exact ? 0x40200000 : 0x7f800001;  // 2.5 or signaling NaN
    CheckFpResult(p, 0x3f800000, exact ? 1u << 4 : kFpsrIoc, _MM_ROUND_NEAREST);
  }
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, FusedStepFlagsSurviveOverwrittenResult) {
  if (!host_platform::kHasFMA) GTEST_SKIP() << "host lacks FMA";
  init_ = {};
  init_.memory.assign(kPage, 0);
  init_.cpu.v[2] = 0x3f800000;
  // FNMSUB S and D, FMLS .4S and by element, FRSQRTS S, D, .2S, .4S and .2D. V0 from V1, twice,
  // and V3 or V0.
  for (uint32_t op : {0x1f218c20,
                      0x1f618c20,
                      0x4ea1cc20,
                      0x4f815020,
                      0x5ea1fc20,
                      0x5ee1fc20,
                      0x0ea1fc20,
                      0x4ea1fc20,
                      0x4ee1fc20}) {
    const bool is_double = op == 0x1f618c20 || op == 0x5ee1fc20 || op == 0x4ee1fc20;
    for (bool overflow : {false, true}) {
      SCOPED_TRACE(::testing::Message() << std::hex << op << " overflow=" << overflow);
      Program p;
      p.Add(0x4e23d463);  // fadd v3.4s, v3.4s, v3.4s: 0, for all the tier knows with an upper part
      p.Add(op);
      p.Add(0x1e204040);  // fmov s0, s2
      ASSERT_TRUE(Translate(p));
      const uint64_t factor = is_double ? (overflow ? 0x7fefffffffffffff : 0x3ff199999999999a)
                                        : (overflow ? 0x7f7fffff7f7fffff : 0x3f8ccccd3f8ccccd);
      init_.cpu.v[1] = __uint128_t{factor} << 64 | factor;
      CheckFpResult(p, 0x3f800000, overflow ? 0x14 : 0x10, _MM_ROUND_NEAREST);
    }
  }
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, FrintaExactTiesAndSpecialValues) {
  constexpr struct {
    uint32_t op;
    uint64_t input, expected;
  } cases[] = {
      {0x1e264020, 0x40400000, 0x40400000},                  // 3
      {0x1e264020, 0x7fc12345, 0x7fc12345},                  // quiet NaN
      {0x1e264020, 0x3effffff, 0},                           // predecessor of 0.5
      {0x1e664020, 0xc004000000000000, 0xc008000000000000},  // -2.5
      {0x1e664020, 0xbfdfffffffffffff, 0x8000000000000000},  // above -0.5
      {0x1e664020, 0x7ff0000000000000, 0x7ff0000000000000},  // infinity
      {0x1e664020, 0xfff8000000001234, 0xfff8000000001234},  // quiet NaN
      {0x1ee64020, 0xc100, 0xc200},                          // half -2.5
      {0x6e798820, 0x4100c100b4004200, 0x4200c20080004200},  // .8H
      {0x6e618820, 0x4004000000000000, 0x4008000000000000},  // .2D
  };
  init_ = {};
  init_.memory.assign(kPage, 0);
  for (auto [op, input, expected] : cases) {
    if ((op == 0x1ee64020 || op == 0x6e798820) && !host_platform::kHasF16C) continue;
    SCOPED_TRACE(op);
    Program p;
    p.Add(op);
    ASSERT_TRUE(Translate(p));
    const bool vector = op == 0x6e798820 || op == 0x6e618820;
    init_.cpu.v[1] = input | (static_cast<__uint128_t>(vector ? input : 0) << 64);
    for (uint32_t mode : {_MM_ROUND_NEAREST, _MM_ROUND_UP, _MM_ROUND_DOWN, _MM_ROUND_TOWARD_ZERO}) {
      CheckFpResult(p, expected | (static_cast<__uint128_t>(vector ? expected : 0) << 64), 0, mode);
    }
  }
}

// FRINTX and FRINTI round in the mode of FPCR, which MSR FPCR copies to MXCSR.
TEST_F(Arm64HeavyScalarFpLoopFuzz, RoundingModeOfFrint) {
  const uint32_t kFrints[] = {
      0x1E274020, 0x1E27C020,  // frintx, frinti s0, s1
      0x1E674020, 0x1E67C020,  // frintx, frinti d0, d1
      0x1EE74020, 0x1EE7C020,  // frintx, frinti h0, h1
  };
  const uint32_t mxcsr = _mm_getcsr();
  for (uint32_t frint : kFrints) {
    const uint32_t type = frint >> 22 & 3;
    if (type == 3 && !host_platform::kHasF16C) continue;
    Program p;
    p.Add(frint);
    ASSERT_TRUE(Translate(p));
    for (uint32_t mode : {_MM_ROUND_NEAREST, _MM_ROUND_DOWN, _MM_ROUND_UP, _MM_ROUND_TOWARD_ZERO}) {
      for (uint64_t sign : {0, 1}) {
        init_ = {};
        init_.memory.assign(kPage, 0);
        // +-2.5
        init_.cpu.v[1] = type == 0 ? sign << 31 | 0x40200000
                                   : type == 1 ? sign << 63 | 0x4004000000000000
                                               : sign << 15 | 0x4100;
        _mm_setcsr((mxcsr & ~_MM_ROUND_MASK) | mode);
        EXPECT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
        _mm_setcsr(mxcsr);
      }
    }
  }
}

// The CSEL in the loop repeats the comparison instead of reading the flags. The
// exits of the loop still need them.
TEST_F(Arm64HeavyScalarFpLoopFuzz, FlagsOfACompareAheadOfALoop) {
  Program p;
  p.Add(0x1E212000);  // fcmp s0, s1
  p.Add(0x9A0700C5);  // adc x5, x6, x7: this one reads them
  p.Add(0xD280006A);  // mov x10, #3
  p.Add(0x9A83C044);  // csel x4, x2, x3, gt
  p.Add(0xD100054A);  // sub x10, x10, #1
  p.Add(0xB5FFFFCA);  // cbnz x10, .-8
  p.Add(0xF1000529);  // subs x9, x9, #1
  p.Add(0x54FFFF21);  // b.ne .-28
  init_ = {};
  init_.memory.assign(kPage, 0);
  init_.cpu.v[0] = 0x40000000;  // 2.0
  init_.cpu.v[1] = 0x3F800000;  // 1.0
  init_.cpu.x[2] = 1;
  init_.cpu.x[9] = 1;
  init_.cpu.flags = CPUState::kFlagNegative | CPUState::kFlagZero;
  ASSERT_TRUE(Translate(p));
  EXPECT_TRUE(RunCase(p, Exit::kPendingSignal, Corpus::kArithmetic));
  EXPECT_TRUE(RunCase(p, Exit::kEnd, Corpus::kArithmetic));
}

// The INS becomes a copy of a register to itself.
TEST_F(Arm64HeavyScalarFpLoopFuzz, LaneInsertedIntoItself) {
  Program block;
  block.Add(0x6E080400);  // mov v0.d[0], v0.d[0]
  block.Add(0x1E612800);  // fadd d0, d0, d1
  Program loop = block;
  loop.Add(0xF1000529);  // subs x9, x9, #1
  loop.Add(0x54FFFFC1);  // b.ne .-8
  init_ = {};
  init_.memory.assign(kPage, 0);
  init_.cpu.v[0] = __uint128_t{0x4000000000000000} << 64 | 0x3FF0000000000000;  // 2.0, 1.0
  init_.cpu.v[1] = 0x3FF8000000000000;                                         // 1.5
  init_.cpu.x[9] = 3;
  for (const Program& p : {block, loop}) {
    ASSERT_TRUE(Translate(p));
    EXPECT_TRUE(RunCase(p, Exit::kEnd, Corpus::kArithmetic));
  }
}

// (1 + 2^-30)^2 - (1 + 2^-29) is 0 if the product is rounded.
TEST_F(Arm64HeavyScalarFpLoopFuzz, FmlaOfADoubleByElementIsFused) {
  if (!host_platform::kHasFMA) {
    GTEST_SKIP() << "the heavy tier does not translate it";
  }
  const double kFactor = 1 + 0x1p-30, kSum = 1 + 0x1p-29;
  for (bool is_fmls : {false, true}) {
    Program p;
    p.Add(is_fmls ? 0x5FC25820 : 0x5FC21820);  // fmls, fmla d0, d1, v2.d[1]
    init_ = {};
    init_.memory.assign(kPage, 0);
    const double addend = is_fmls ? kSum : -kSum, expected = is_fmls ? -0x1p-60 : 0x1p-60;
    const double element[2] = {0, kFactor};
    memcpy(&init_.cpu.v[0], &addend, sizeof(addend));
    memcpy(&init_.cpu.v[1], &kFactor, sizeof(kFactor));
    memcpy(&init_.cpu.v[2], element, sizeof(element));
    ASSERT_TRUE(Translate(p));
    // Compares with the interpreter.
    EXPECT_TRUE(RunCase(p, Exit::kEnd, Corpus::kArithmetic));
    double result;
    memcpy(&result, &state_.cpu.v[0], sizeof(result));
    EXPECT_EQ(result, expected);
  }
}

// Operations with an out-of-line path for NaN, overflow or a large operand.
// The next instruction reads the result, the one after it an operand, and all
// bits above the result must be zero.
TEST_F(Arm64HeavyScalarFpLoopFuzz, EveryOperationOnSpecialValues) {
  const uint64_t kSingles[] = {
      0x00000000, 0x80000000, 0x00000001, 0x807fffff, 0x3f800000, 0xbf800000, 0x3effffff,
      0xbf000000, 0x4effffff, 0x4f000000, 0xcf000000, 0xcf000001, 0x4f7fffff, 0x4f800000,
      0x5effffff, 0x5f000000, 0xdf000000, 0xdf000001, 0x5f7fffff, 0x5f800000, 0x7f7fffff,
      0x7f800000, 0xff800000, 0x7fc00000, 0xffc00000, 0xffc12345, 0x7f800001, 0xffa00000};
  const uint64_t kDoubles[] = {
      0x0000000000000000, 0x8000000000000000, 0x0000000000000001, 0x3ff0000000000000,
      0xbff0000000000000, 0x3fdfffffffffffff, 0xbfe0000000000000, 0x41dfffffffffffff,
      0x41e0000000000000, 0xc1e0000000000000, 0xc1e0000000200000, 0x41efffffffe00000,
      0x41f0000000000000, 0x43dfffffffffffff, 0x43e0000000000000, 0xc3e0000000000000,
      0xc3e0000000000001, 0x43efffffffffffff, 0x43f0000000000000, 0x7fefffffffffffff,
      0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0xfff8000000000000,
      0xfff8000000012345, 0x7ff0000000000001, 0x36a0000000000000, 0x47efffffffffffff};
  const uint64_t kIntegers[] = {
      0, 1, ~uint64_t{0}, 0x7fffffff, 0x80000000, 0x80000081, 0xffffffff, 0x100000000,
      0x01000001, 0x7fffffffffffffff, 0x8000000000000000, 0x8000000000000401,
      0x8000008000000001, 0xfffffffffffffbff, 0xfffffffffffffc00, 0xffffff7fffffffff};
  static_assert(std::size(kSingles) == 28 && std::size(kDoubles) == 28);
  struct Operation {
    uint32_t insn;    // for S, with bit 22 set for D
    bool from_x;      // reads X1, else V1 and V2
    int num_sources;  // of FP values
    bool to_x;        // writes X0, else V0
  };
  std::vector<Operation> operations;
  for (uint32_t opcode : {1, 4, 5, 6, 7}) {  // fdiv, fmax, fmin, fmaxnm, fminnm
    operations.push_back({0x1E220820 | opcode << 12, false, 2, false});
  }
  operations.push_back({0x1E21C020, false, 1, false});  // fsqrt
  for (uint32_t opcode : {8, 9, 10, 11, 12}) {          // frintn, p, m, z, a
    operations.push_back({0x1E204020 | opcode << 15, false, 1, false});
  }
  for (uint32_t sf : {0u, 1u << 31}) {
    for (uint32_t rounding : {0x000000, 0x080000, 0x100000, 0x180000, 0x040000}) {
      for (uint32_t is_unsigned : {0, 0x010000}) {  // fcvt{n,p,m,z,a}{s,u}
        operations.push_back({0x1E200020 | sf | rounding | is_unsigned, false, 1, true});
      }
    }
    operations.push_back({0x1E220020 | sf, true, 0, false});  // scvtf
    operations.push_back({0x1E230020 | sf, true, 0, false});  // ucvtf
  }
  init_.memory.assign(kPage, 0);
  allow_interpret_exit_ = true;
  int compared = 0;
  auto is_quiet_nan = [](uint64_t bits, bool is_double) {
    return is_double ? (bits << 1) >= 0xfff0000000000000 : (bits & 0x7fffffff) >= 0x7fc00000;
  };
  auto is_signaling_nan = [&](uint64_t bits, bool is_double) {
    return !is_quiet_nan(bits, is_double) &&
           (is_double ? (bits << 1) > 0xffe0000000000000 : (bits & 0x7fffffff) > 0x7f800000);
  };
  auto run = [&](const Operation& op, bool is_double) {
    Program p;
    p.Add(op.insn | is_double << 22);
    p.Add(op.to_x ? 0xAA0003E3 : 0x4EA01C03);  // mov x3, x0 / mov v3.16b, v0.16b
    p.Add(0x4EA11C24);                         // mov v4.16b, v1.16b
    ASSERT_TRUE(Translate(p)) << std::hex << p.code[0];
    const int num_n = op.from_x ? std::size(kIntegers) : 28;
    for (int i = 0; i < num_n; i++) {
      for (int j = 0; j < (op.num_sources == 2 ? 28 : 1); j++) {
        init_.cpu = {};
        const uint64_t n = is_double ? kDoubles[i % 28] : kSingles[i % 28];
        const uint64_t m = is_double ? kDoubles[j] : kSingles[j];
        if (op.num_sources == 2 && is_quiet_nan(n, is_double) && is_signaling_nan(m, is_double)) {
          continue;  // Arm returns the signaling NaN, x86 the first one.
        }
        const uint64_t high = is_double ? 0 : uint64_t{0x7f800001} << 32;
        init_.cpu.v[0] = ~__uint128_t{0};
        init_.cpu.v[1] = static_cast<__uint128_t>(0x7ff0000000000001) << 64 | high | n;
        init_.cpu.v[2] = static_cast<__uint128_t>(0x7ff0000000000001) << 64 | high | m;
        init_.cpu.x[1] = op.from_x ? kIntegers[i] : 0;
        compared += RunCase(p, Exit::kEnd, Corpus::kSpecialValues);
        ASSERT_FALSE(HasFailure()) << std::hex << p.code[0] << " n " << n << " m " << m;
      }
    }
  };
  for (const Operation& op : operations) {
    run(op, false);
    run(op, true);
  }
  EXPECT_GE(compared, 2 * (5 * 25 * 28 + (1 + 5 + 20) * 28 + 4 * 16));
}

// FRECPE and FRSQRTE look only at the sign, the exponent and the upper 8 bits of
// the fraction, so this covers every operand but for the bits below. The flags
// must match too: Divide-by-Zero for zeros, Invalid Operation, Overflow.
TEST_F(Arm64HeavyScalarFpLoopFuzz, EstimatesOfAllOperands) {
  init_.memory.assign(kPage, 0);
  init_.cpu = {};
  const uint32_t kLowBits[] = {0x0000, 0x7fff, 0x1234};
  for (uint32_t is_rsqrt : {0u, 1u << 29}) {
    for (uint32_t insn : {0x4EA1D820u, 0x0EA1D820u, 0x5EA1D820u}) {  // v0.4s, v0.2s, s0
      Program p;
      p.Add(insn | is_rsqrt);
      p.Add(0x4EA11C22);  // mov v2.16b, v1.16b
      ASSERT_TRUE(Translate(p));
      const uint32_t lanes = insn == 0x4EA1D820 ? 4 : insn == 0x0EA1D820 ? 2 : 1;
      // One full sweep, and a coarser one for the forms with fewer lanes.
      const uint32_t step = lanes == 4 ? 1 : 7;
      for (uint32_t upper = 0; upper < 1u << 17; upper += lanes * step) {
        uint32_t operand[4];
        for (uint32_t i = 0; i < 4; i++) {
          // An inactive lane must not matter. Zero would raise a flag.
          operand[i] =
              i < lanes ? ((upper + i * step) % (1u << 17)) << 15 | kLowBits[(upper + i) % 3] : 0;
        }
        memcpy(&init_.cpu.v[1], operand, sizeof(operand));
        ASSERT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
        ASSERT_FALSE(HasFailure()) << std::hex << p.code[0] << " of " << operand[0];
        ASSERT_EQ(heavy_fpsr_, interp_fpsr_) << std::hex << p.code[0] << " of " << operand[0];
      }
      // Mixed lanes: a normal operand next to each special one.
      const uint32_t kSpecial[] = {0x00000000, 0x80000000, 0x7f800000, 0xff800000, 0x7fc00000,
                                   0x7f800001, 0x00000001, 0x00200000, 0x001fffff, 0x7e7fffff,
                                   0x7e800000, 0x7f7fffff, 0x00800000, 0xbf800000, 0x40490fdb};
      for (uint32_t a : kSpecial) {
        for (uint32_t b : kSpecial) {
          const uint32_t operand[] = {a, b, 0x40490fdb, a};
          memcpy(&init_.cpu.v[1], operand, sizeof(operand));
          ASSERT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
          ASSERT_FALSE(HasFailure()) << std::hex << p.code[0] << " of " << a << ", " << b;
          ASSERT_EQ(heavy_fpsr_, interp_fpsr_) << std::hex << p.code[0] << " of " << a << ", " << b;
        }
      }
    }
  }
}

// Conversions, roundings, pairwise minimum and maximum and lane moves of whole
// vectors, on lanes that take the hot path next to lanes that do not.
TEST_F(Arm64HeavyScalarFpLoopFuzz, VectorConversionsAndLaneMoves) {
  enum class Lanes { kSingle, kDouble, kHalf, kInteger };
  const uint32_t kSingles[] = {
      0x00000000, 0x80000000, 0x00000001, 0x3f000000, 0xbf000000, 0x3fc00000, 0xc0200000,
      0x4effffff, 0x4f000000, 0xcf000000, 0xcf000001, 0x4f7fffff, 0x4f800000, 0x7f7fffff,
      0x7f800000, 0xff800000, 0x7fc00000, 0xffc12345, 0x7f800001, 0x42f6e979, 0xc2f6e979,
      0x477fe000, 0x477ff000, 0x33000000, 0x33000001, 0x387fe000, 0x38800000};
  const uint64_t kDoubles[] = {
      0x0000000000000000, 0x8000000000000000, 0x3fe0000000000000, 0xbfe0000000000000,
      0x3ff8000000000000, 0xc004000000000000, 0x4330000000000001, 0x7fefffffffffffff,
      0x7ff0000000000000, 0xfff0000000000000, 0x7ff8000000000000, 0xfff8000000012345,
      0x0000000000000001, 0x405edd2f1a9fbe77};
  // No signaling NaN: the interpreter does not make it quiet, as FCVTL does.
  const uint16_t kHalves[] = {0x0000, 0x8000, 0x0001, 0x83ff, 0x0400, 0x3c00, 0xc500,
                              0x7bff, 0x7c00, 0xfc00, 0x7e00, 0xfe12, 0x3555};
  const uint32_t kIntegers[] = {0,          1,          0xffffffff, 0x7fffffff, 0x80000000,
                                0x80000081, 0x80000080, 0xffffff7f, 0xffffff80, 0x01000001,
                                0x00ffffff, 0xff000001, 0x0000ffff, 0xffff0000, 0x81234567};
  std::vector<std::pair<uint32_t, Lanes>> insns;
  auto add = [&](uint32_t insn, Lanes lanes) { insns.push_back({insn | 0x20, lanes}); };
  for (uint32_t q : {0u, 1u << 30}) {
    for (uint32_t u : {0u, 1u << 29}) {
      add(0x0EA1B800 | q | u, Lanes::kSingle);   // fcvtz{s,u} .2s, .4s
      add(0x0E21A800 | q | u, Lanes::kSingle);   // fcvtn{s,u}
      add(0x0EA1A800 | q | u, Lanes::kSingle);   // fcvtp{s,u}
      add(0x0E21B800 | q | u, Lanes::kSingle);   // fcvtm{s,u}
      add(0x0E21D800 | q | u, Lanes::kInteger);  // {s,u}cvtf
      for (uint32_t fbits : {1, 8, 31, 32}) {
        add(0x0F00FC00 | q | u | (64 - fbits) << 16, Lanes::kSingle);   // fcvtz{s,u} #fbits
        add(0x0F00E400 | q | u | (64 - fbits) << 16, Lanes::kInteger);  // {s,u}cvtf #fbits
      }
    }
    if (host_platform::kHasF16C) {
      add(0x0E217800 | q, Lanes::kHalf);    // fcvtl{,2} .4s
      add(0x0E216800 | q, Lanes::kSingle);  // fcvtn{,2} .4h, .8h
    }
    for (uint32_t opcode : {0x2E20F400, 0x2EA0F400, 0x2E20C400, 0x2EA0C400}) {
      add(opcode | q | 2 << 16, Lanes::kSingle);  // f{max,min}{,nm}p .2s, .4s
    }
  }
  for (uint32_t u : {0u, 1u << 29}) {
    add(0x5EA1B800 | u, Lanes::kSingle);                          // fcvtz{s,u} s
    add(0x5E21D800 | u, Lanes::kInteger);                         // {s,u}cvtf s
    add(0x5F00FC00 | u | (64 - 9) << 16, Lanes::kSingle);         // fcvtz{s,u} s, #9
    add(0x5F00E400 | u | (64 - 9) << 16, Lanes::kInteger);        // {s,u}cvtf s, #9
    add(0x4E61D800 | u, Lanes::kInteger);                         // {s,u}cvtf .2d
  }
  for (uint32_t opcode : {0x6E60F400, 0x6EE0F400, 0x6E60C400, 0x6EE0C400}) {
    add(opcode | 2 << 16, Lanes::kDouble);  // f{max,min}{,nm}p .2d
  }
  // frint{n,m,p,z,x,i} .2d
  for (uint32_t opcode : {0x4E618800, 0x4E619800, 0x4EE18800, 0x4EE19800, 0x6E619800, 0x6EE19800}) {
    add(opcode, Lanes::kDouble);
  }
  for (uint32_t i = 0; i < 4; i++) {
    for (uint32_t j = 0; j < 4; j++) {
      add(0x6E040400 | i << 19 | j << 13, Lanes::kInteger);  // mov v0.s[i], v1.s[j]
    }
    add(0x5E040400 | i << 19, Lanes::kInteger);  // mov s0, v1.s[i]
  }
  for (uint32_t i = 0; i < 2; i++) {
    for (uint32_t j = 0; j < 2; j++) {
      add(0x6E080400 | i << 20 | j << 14, Lanes::kInteger);  // mov v0.d[i], v1.d[j]
    }
    add(0x5E080400 | i << 20, Lanes::kInteger);  // mov d0, v1.d[i]
  }
  for (uint32_t q : {0u, 1u << 30}) {
    add(0x0E040C00 | q, Lanes::kInteger);  // dup v0.2s, .4s, w1
    add(0x0E020C00 | q, Lanes::kInteger);  // dup v0.4h, .8h, w1
  }

  init_.memory.assign(kPage, 0);
  allow_interpret_exit_ = true;
  seed_ = 7;
  int compared = 0;
  for (auto [insn, lanes] : insns) {
    Program p;
    p.Add(insn);
    p.Add(0x4EA01C03);  // mov v3.16b, v0.16b
    p.Add(0x4EA11C24);  // mov v4.16b, v1.16b
    ASSERT_TRUE(Translate(p)) << std::hex << insn;
    for (int i = 0; i < 300; i++) {
      init_.cpu = {};
      for (int v = 0; v < 3; v++) {
        uint8_t bytes[16];
        // Half of the vectors have ordinary values in all lanes but one.
        const bool is_special = Rnd(2);
        const uint32_t special = Rnd(8);
        for (uint32_t lane = 0; lane < 8; lane++) {
          const bool any = is_special || lane == special;
          if (lanes == Lanes::kHalf) {
            const uint16_t bits = any ? kHalves[Rnd(std::size(kHalves))] : 0x3c00 + Rnd(0x800);
            memcpy(bytes + lane * 2, &bits, 2);
          } else if (lanes == Lanes::kDouble && lane < 2) {
            const uint64_t bits = is_special || lane == special % 2
                                      ? kDoubles[Rnd(std::size(kDoubles))]
                                      : 0x3ff0000000000000 + (Rnd() << 24);
            memcpy(bytes + lane * 8, &bits, 8);
          } else if (lanes != Lanes::kDouble && lane < 4) {
            const uint32_t bits = !any ? (lanes == Lanes::kInteger ? Rnd(1000) : 0x3f800000 + Rnd(1 << 24))
                                  : lanes == Lanes::kInteger ? kIntegers[Rnd(std::size(kIntegers))]
                                                             : kSingles[Rnd(std::size(kSingles))];
            memcpy(bytes + lane * 4, &bits, 4);
          }
        }
        memcpy(&init_.cpu.v[v], bytes, sizeof(bytes));
      }
      init_.cpu.x[1] = Rnd() << 20 | Rnd(1 << 20);
      compared += RunCase(p, Exit::kEnd, Corpus::kSpecialValues);
      ASSERT_FALSE(HasFailure()) << std::hex << insn << " v1 "
                                 << static_cast<uint64_t>(init_.cpu.v[1] >> 64) << " "
                                 << static_cast<uint64_t>(init_.cpu.v[1]);
    }
  }
  EXPECT_EQ(compared, static_cast<int>(insns.size()) * 300);
}

// Heavy keeps the guest registers of this loop in host registers and leaves the
// conversions of special inputs to the interpreter. Let one do so in any iteration.
TEST_F(Arm64HeavyScalarFpLoopFuzz, ConversionsLeaveTheLoopInAnyIteration) {
  constexpr uint32_t kIterations = 16;
  const uint32_t kSpecial[] = {
      0x00000000, 0x80000000, 0x00000001, 0xbf000000, 0xc0200000, 0x387fc000,
      0x4f000000, 0x5e800000, 0xff800000, 0x7fc00000, 0x7f800001};
  Program p;
  p.Add(0xBC404401);  // ldr s1, [x0], #4
  p.Add(0x1E240022);  // fcvtas w2, s1
  p.Add(0x8B020063);  // add x3, x3, x2
  p.Add(0x9E250024);  // fcvtau x4, s1
  p.Add(0xCA0400A5);  // eor x5, x5, x4
  p.Add(0x5E21C824);  // fcvtas s4, s1
  p.Add(0x6E241C63);  // eor v3.16b, v3.16b, v4.16b
  if (host_platform::kHasF16C) {
    p.Add(0x1E23C022);  // fcvt h2, s1
    p.Add(0x6E221C63);  // eor v3.16b, v3.16b, v2.16b
  }
  GenBackEdge(&p, 9, 0);
  ASSERT_TRUE(Translate(p));

  seed_ = 8;
  init_.cpu = {};
  init_.cpu.x[0] = ToGuestAddr(memory_ + 512);
  init_.cpu.x[9] = kIterations;
  init_.memory.assign(kPage, 0);
  for (uint32_t special : kSpecial) {
    for (uint32_t at = 0; at < kIterations; at++) {
      for (uint32_t i = 0; i < kIterations; i++) {
        const uint32_t bits =
            i == at ? special : RandomFloatBits(Corpus::kArithmetic) & 0x7fffffff;
        memcpy(&init_.memory[512 + i * 4], &bits, sizeof(bits));
      }
      EXPECT_TRUE(RunCase(p, Exit::kEnd, Corpus::kSpecialValues));
      ASSERT_FALSE(HasFailure()) << std::hex << special << " at " << at;
    }
  }
}

// With FZ, FMLS .4S and FNMSUB leave the region behind themselves if a small nonzero
// input may make the result tiny. Let one do so in any iteration of a loop that keeps
// the guest registers in host registers.
TEST_F(Arm64HeavyScalarFpLoopFuzz, MultiplySubtractLeavesTheLoopInAnyIteration) {
  if (!host_platform::kHasFMA) {
    GTEST_SKIP() << "the heavy tier does not translate it";
  }
  constexpr uint32_t kIterations = 16;
  constexpr uint32_t kFz = 1u << 24;
  constexpr uint32_t kFactors = 512, kAddends = 1024;  // offsets in memory_
  struct Form {
    uint32_t insn;
    bool is_double;
    bool is_vector;
  };
  const Form kForms[] = {
      {0x4EA3CC22, false, true},   // fmls v2.4s, v1.4s, v3.4s
      {0x4F835022, false, true},   // fmls v2.4s, v1.4s, v3.s[0]
      {0x1F238822, false, false},  // fnmsub s2, s1, s3, s2
      {0x1F638822, true, false},   // fnmsub d2, d1, d3, d2
  };
  struct Special {
    bool is_addend;
    uint64_t single_bits;
    uint64_t double_bits;
  };
  const Special kSpecial[] = {
      {true, 1, 1},
      {true, 0x00800000, 0x0010000000000000},
      {true, 0x9fffffff, 0x87ffffffffffffff},
      {false, 0x80000001, 0x8000000000000001},
      {false, 0x00800000, 0x0010000000000000},
      {false, 0x2b7fffff, 0x233fffff80000000},
  };
  seed_ = 9;
  for (const Form& form : kForms) {
    Program p;
    p.Add(0x3CC10401);  // ldr q1, [x0], #16
    p.Add(0x3CC10422);  // ldr q2, [x1], #16
    p.Add(0x8B090063);  // add x3, x3, x9
    p.Add(form.insn);
    const GuestAddr behind_insn = 4 * p.code.size();
    p.Add(0x6E221C84);  // eor v4.16b, v4.16b, v2.16b
    p.Add(0x8B0300A5);  // add x5, x5, x3
    GenBackEdge(&p, 9, 0);
    ASSERT_TRUE(Translate(p)) << std::hex << form.insn;
    const GuestAddr start = ToGuestAddr(p.code.data());

    init_.cpu = {};
    init_.cpu.cached_fpcr = kFz;
    init_.cpu.x[0] = ToGuestAddr(memory_ + kFactors);
    init_.cpu.x[1] = ToGuestAddr(memory_ + kAddends);
    init_.cpu.x[9] = kIterations;
    const uint64_t factor = form.is_double ? 0x3FF8000000000000 : 0x3FC000003FC00000;  // 1.5
    init_.cpu.v[3] = static_cast<__uint128_t>(factor) << 64 | factor;
    init_.memory.assign(kPage, 0);
    const uint32_t size = form.is_double ? 8 : 4;
    auto random_bits = [&]() -> uint64_t {
      if (!form.is_double) return RandomFloatBits(Corpus::kArithmetic);
      return static_cast<uint64_t>(Rnd(2)) << 63 | static_cast<uint64_t>(1015 + Rnd(16)) << 52 |
             Rnd() << 20;
    };
    for (const Special& special : kSpecial) {
      for (uint32_t at = 0; at < kIterations; at++) {
        for (uint32_t i = 0; i < kIterations; i++) {
          for (uint32_t lane = 0; lane < 16 / size; lane++) {
            // A small factor only matters next to a small addend, here zero.
            uint64_t x = random_bits();
            uint64_t a = special.is_addend ? random_bits() : 0;
            if (i == at && lane == (form.is_vector ? at % 4 : 0)) {
              (special.is_addend ? a : x) =
                  form.is_double ? special.double_bits : special.single_bits;
            }
            memcpy(&init_.memory[kFactors + i * 16 + lane * size], &x, size);
            memcpy(&init_.memory[kAddends + i * 16 + lane * size], &a, size);
          }
        }
        const uint32_t saved = _mm_getcsr();
        _mm_setcsr(HostMxcsrWithGuestFpcr(_MM_MASK_MASK, kFz));
        // The region ends right behind the instruction, in this iteration.
        Start(start);
        ASSERT_TRUE(TranslationCache::GetInstance()->SetStop(start + behind_insn));
        TestingRunGeneratedCode(&state_, exec_->get(), start + p.code.size() * 4);
        TranslationCache::GetInstance()->TestingClearStop(start + behind_insn);
        const GuestAddr exit_pc = state_.cpu.insn_addr;
        const uint64_t iterations_left = state_.cpu.x[9];
        const bool compared = RunCase(p, Exit::kEnd, Corpus::kSpecialValues);
        _mm_setcsr(saved);
        EXPECT_EQ(exit_pc, start + behind_insn);
        EXPECT_EQ(iterations_left, kIterations - at);
        EXPECT_TRUE(compared);
        ASSERT_FALSE(HasFailure()) << std::hex << form.insn << " " << special.double_bits
                                   << (special.is_addend ? " as addend" : " as factor") << " at "
                                   << at;
      }
    }
  }
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, ArithmeticToTheEnd) {
  Fuzz(1, Corpus::kArithmetic, Exit::kEnd, 1200, 600);
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, ArithmeticUpToAFault) {
  Fuzz(2, Corpus::kArithmetic, Exit::kFault, 1200, 150);
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, ArithmeticUpToAPendingSignal) {
  Fuzz(3, Corpus::kArithmetic, Exit::kPendingSignal, 800, 400);
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, SpecialValuesToTheEnd) {
  Fuzz(4, Corpus::kSpecialValues, Exit::kEnd, 1200, 600);
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, SpecialValuesUpToAFault) {
  Fuzz(5, Corpus::kSpecialValues, Exit::kFault, 1200, 150);
}

TEST_F(Arm64HeavyScalarFpLoopFuzz, SpecialValuesUpToAPendingSignal) {
  Fuzz(6, Corpus::kSpecialValues, Exit::kPendingSignal, 800, 400);
}

}  // namespace

}  // namespace berberis
