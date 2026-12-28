// Guest store-to-load ordering, the one ordering x86 does not give for free: which instructions
// emit which fence in both tiers, and litmus tests with two and three threads that the fences are
// enough, wherever the store and the load run.

#include "gtest/gtest.h"

#include <atomic>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "berberis/assembler/machine_code.h"
#include "berberis/code_gen_lib/gen_adaptor.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/heavy_optimizer/arm64/heavy_optimize_region.h"
#include "berberis/interpreter/arm64/interpreter.h"
#include "berberis/lite_translator/lite_translate_region.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/scoped_exec_region.h"

namespace berberis {

namespace {

constexpr uint32_t kStlrX0X1 = 0xc89ffc20;       // stlr x0, [x1]
constexpr uint32_t kStlrW0X1 = 0x889ffc20;       // stlr w0, [x1]
constexpr uint32_t kStlrbW0X1 = 0x089ffc20;      // stlrb w0, [x1]
constexpr uint32_t kLdarX3X2 = 0xc8dffc43;       // ldar x3, [x2]
constexpr uint32_t kLdarX6X7 = 0xc8dffce6;       // ldar x6, [x7]
constexpr uint32_t kLdxrX6X7 = 0xc85f7ce6;       // ldxr x6, [x7]
constexpr uint32_t kStxrW8X6X7 = 0xc8087ce6;     // stxr w8, x6, [x7]
constexpr uint32_t kLdaxrX3X2 = 0xc85ffc43;      // ldaxr x3, [x2]
constexpr uint32_t kLdaxpW3W6X2 = 0x887f9843;    // ldaxp w3, w6, [x2]
constexpr uint32_t kLdaxpX3X6X2 = 0xc87f9843;    // ldaxp x3, x6, [x2]
constexpr uint32_t kLdaddaXzrX3X2 = 0xf8bf0043;  // ldadda xzr, x3, [x2]
constexpr uint32_t kLdsetaXzrX3X2 = 0xf8bf3043;  // ldseta xzr, x3, [x2]
constexpr uint32_t kLdaddXzrX6X7 = 0xf83f00e6;   // ldadd xzr, x6, [x7]
constexpr uint32_t kLdclrXzrX6X7 = 0xf83f10e6;   // ldclr xzr, x6, [x7]
constexpr uint32_t kLdsmaxXzrX6X7 = 0xf83f40e6;  // ldsmax xzr, x6, [x7]
constexpr uint32_t kSwpXzrX6X7 = 0xf83f80e6;     // swp xzr, x6, [x7]
constexpr uint32_t kCasX6X6X7 = 0xc8a67ce6;      // cas x6, x6, [x7]
constexpr uint32_t kCaspX8X8X7 = 0x48287ce8;     // casp x8, x9, x8, x9, [x7]
constexpr uint32_t kStrX0X1 = 0xf9000020;        // str x0, [x1]
constexpr uint32_t kLdrX3X2 = 0xf9400043;        // ldr x3, [x2]
constexpr uint32_t kDmbSy = 0xd5033fbf;
constexpr uint32_t kDmbIsh = 0xd5033bbf;
constexpr uint32_t kDmbNsh = 0xd50337bf;
constexpr uint32_t kDmbOsh = 0xd50333bf;
constexpr uint32_t kDmbIshst = 0xd5033abf;
constexpr uint32_t kDmbIshld = 0xd50339bf;
constexpr uint32_t kDsbSy = 0xd5033f9f;
constexpr uint32_t kDsbIsh = 0xd5033b9f;
constexpr uint32_t kDsbIshst = 0xd5033a9f;
constexpr uint32_t kIsb = 0xd5033fdf;
constexpr uint32_t kNop = 0xd503201f;
constexpr uint32_t kAddX0X0Imm1 = 0x91000400;   // add x0, x0, #1
constexpr uint32_t kStrX3X4Post8 = 0xf8008483;  // str x3, [x4], #8
constexpr uint32_t kSubsX5X5Imm1 = 0xf10004a5;  // subs x5, x5, #1

// B.NE .+offset
constexpr uint32_t BneBy(int32_t offset) {
  return 0x54000001 | ((static_cast<uint32_t>(offset / 4) & 0x7FFFF) << 5);
}

class Arm64MemoryOrderingTest : public ::testing::TestWithParam<bool> {
 protected:
  static void Translate(const uint32_t* code,
                        size_t size,
                        MachineCode* machine_code,
                        bool heavy = GetParam()) {
    GuestAddr start = ToGuestAddr(code);
    GuestAddr end_pc = start + size * 4;
    if (heavy) {
      auto [stop, ok, n] =
          HeavyOptimizeRegion(start, machine_code, HeavyOptimizeParams{.end_pc = end_pc});
      ASSERT_TRUE(ok);
      ASSERT_EQ(stop, end_pc);
    } else {
      auto [ok, stop] = TryLiteTranslateRegion(
          start,
          machine_code,
          LiteTranslateParams{
              .end_pc = end_pc, .allow_dispatch = false, .allow_in_region_loops = true});
      ASSERT_TRUE(ok);
      ASSERT_EQ(stop, end_pc);
    }
  }

  // What a one-instruction region does about ordering: "sfence", "mfence", and with
  // is_stlr_fence_pending: "note" (sets it), "settle" (clears it), "check" and "xchg".
  static std::string FencesFor(uint32_t insn) {
    static uint32_t code[1];
    code[0] = insn;
    MachineCode machine_code;
    Translate(code, 1, &machine_code);
    std::string text;
    machine_code.AsString(&text, InstructionSize::OneByte);
    std::string bytes;
    for (char c : text) {
      if (isxdigit(c)) bytes += static_cast<char>(tolower(c));
    }
    // Little-endian disp32 behind opcode and ModRM.
    char pending[9];
    snprintf(pending,
             sizeof(pending),
             "%08x",
             __builtin_bswap32(offsetof(ThreadState, is_stlr_fence_pending)));
    std::string found;
    for (size_t i = 0; i + 6 <= bytes.size(); i += 2) {
      if (bytes.compare(i, 6, "0faef8") == 0) found += "sfence ";
      if (bytes.compare(i, 6, "0faef0") == 0) found += "mfence ";
      if (i < 4 || bytes.compare(i, 8, pending) != 0) continue;
      const std::string opcode = bytes.substr(i - 4, 2);
      if (opcode == "86") found += "xchg ";
      if (opcode == "80") found += "check ";
      if (opcode == "c6") found += bytes.substr(i + 8, 2) == "01" ? "note " : "settle ";
    }
    return found;
  }

  static constexpr size_t kRounds = 1'000'000;
  using Log = std::vector<uint64_t>;

  // Counts up in x0 and runs body, kRounds times, logging x3 each time.
  class GuestLoop {
   public:
    explicit GuestLoop(const std::vector<uint32_t>& body) {
      size_t n = 0;
      code_[n++] = kAddX0X0Imm1;
      for (uint32_t insn : body) code_[n++] = insn;
      code_[n++] = kStrX3X4Post8;
      code_[n++] = kSubsX5X5Imm1;
      code_[n] = BneBy(-4 * static_cast<int32_t>(n));
      n++;
      stop_pc_ = ToGuestAddr(code_ + n);
      auto* cache = TranslationCache::GetInstance();
      cache->InvalidateGuestRange(ToGuestAddr(code_), stop_pc_ + 4);
      Translate(code_, n, &machine_code_);
      exec_ = std::make_unique<ScopedExecRegion>(&machine_code_);
      cache->SetStop(stop_pc_);
    }
    ~GuestLoop() { TranslationCache::GetInstance()->TestingClearStop(stop_pc_); }

    void Run(uint64_t* x1, uint64_t* x2, Log* log) const {
      alignas(16) uint64_t scratch[2] = {};
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(x1);
      state.cpu.x[2] = ToGuestAddr(x2);
      state.cpu.x[4] = ToGuestAddr(log->data());
      state.cpu.x[5] = kRounds;
      state.cpu.x[7] = ToGuestAddr(scratch);
      // A region may leave through its pending-signal check or, in a one-iteration region, at the
      // back-edge; either way it continues at the loop head.
      do {
        state.cpu.insn_addr = ToGuestAddr(code_);
        berberis_RunGeneratedCode(&state, exec_->get());
      } while (state.cpu.insn_addr == ToGuestAddr(code_));
      EXPECT_EQ(state.cpu.insn_addr, stop_pc_);
      EXPECT_EQ(state.cpu.x[0], kRounds);
    }

   private:
    static inline uint32_t code_[16];
    GuestAddr stop_pc_;
    MachineCode machine_code_;
    std::unique_ptr<ScopedExecRegion> exec_;
  };

  enum Runner { kLite, kHeavy, kInterpreter, kHostCall };

  // One guest instruction, or a host function that does a seq_cst load like kLdarX3X2.
  class Step {
   public:
    Step(Runner runner, uint32_t insn) : runner_(runner), code_{insn} {
      auto* cache = TranslationCache::GetInstance();
      cache->InvalidateGuestRange(pc(), stop_pc() + 4);
      if (runner == kInterpreter) return;
      if (runner == kHostCall) {
        GenTrampolineAdaptor(&machine_code_, pc(), AsHostCode(HostLoad), nullptr, "HostLoad");
      } else {
        Translate(code_, 1, &machine_code_, runner == kHeavy);
      }
      exec_ = std::make_unique<ScopedExecRegion>(&machine_code_);
      cache->SetStop(stop_pc());
    }
    ~Step() {
      if (exec_) TranslationCache::GetInstance()->TestingClearStop(stop_pc());
    }

    void Run(ThreadState* state) const {
      state->cpu.insn_addr = pc();
      if (runner_ == kInterpreter) {
        InterpretInsn(state);
      } else {
        state->cpu.x[30] = stop_pc();
        berberis_RunGeneratedCode(state, exec_->get());
      }
    }

   private:
    static void HostLoad(void*, ThreadState* state) {
      state->cpu.x[3] =
          ToHostAddr<std::atomic<uint64_t>>(state->cpu.x[2])->load(std::memory_order_seq_cst);
    }
    GuestAddr pc() const { return ToGuestAddr(code_); }
    GuestAddr stop_pc() const { return pc() + 4; }

    Runner runner_;
    uint32_t code_[2];
    MachineCode machine_code_;
    std::unique_ptr<ScopedExecRegion> exec_;
  };

  // Starts all functions at the same time and waits for them.
  static void RunThreads(const std::vector<std::function<void()>>& functions) {
    std::atomic<size_t> ready{0};
    std::vector<std::thread> threads;
    for (const auto& function : functions) {
      threads.emplace_back([&] {
        ready++;
        while (ready != functions.size()) {
        }
        function();
      });
    }
    for (auto& thread : threads) thread.join();
  }

  // Thread 0 counts up in X and logs what it reads from Y, thread 1 the other way around. If
  // thread 0 stored i in X and then read y from Y, thread 1's store of y + 1 comes later, so
  // thread 1 must read at least i from X after it. Returns how often it did not.
  template <typename RunFunction>
  static size_t CountStoreBuffering(RunFunction run) {
    alignas(128) static uint64_t cells[32];
    cells[0] = cells[16] = 0;
    Log seen[2] = {Log(kRounds), Log(kRounds)};
    RunThreads({[&] { run(&cells[0], &cells[16], &seen[0]); },
                [&] { run(&cells[16], &cells[0], &seen[1]); }});
    size_t reorderings = 0;
    for (size_t i = 0; i < kRounds; i++) {
      // Store number y + 1 is logged at index y.
      uint64_t y = seen[0][i];
      if (y < kRounds && seen[1][y] < i + 1) reorderings++;
    }
    return reorderings;
  }

  static size_t CountStoreBuffering(const std::vector<uint32_t>& body) {
    GuestLoop loop(body);
    return CountStoreBuffering(
        [&](uint64_t* x1, uint64_t* x2, Log* log) { loop.Run(x1, x2, log); });
  }

  static size_t CountStoreBuffering(const Step& store, const Step& load) {
    return CountStoreBuffering([&](uint64_t* x1, uint64_t* x2, Log* log) {
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(x1);
      state.cpu.x[2] = ToGuestAddr(x2);
      for (uint64_t& entry : *log) {
        state.cpu.x[0]++;
        store.Run(&state);
        load.Run(&state);
        entry = state.cpu.x[3];
      }
    });
  }

  // Host thread 0 counts up in X, the guest in Y and logs what it reads from X, host thread 1
  // reads X, then Y. If that read x and y, the guest's store of y + 1 comes later than thread 0's
  // of x, so the guest must read at least x after it. Returns how often it did not.
  static size_t CountThreeThreadReorderings(const std::vector<uint32_t>& body) {
    GuestLoop loop(body);
    alignas(128) static uint64_t cells[32];
    cells[0] = cells[16] = 0;
    uint64_t *x = &cells[0], *y = &cells[16];
    Log guest_x(kRounds), host_x(kRounds), host_y(kRounds);
    std::atomic<bool> done{false};
    RunThreads({[&] {
                  for (uint64_t i = 1; !done; i++) __atomic_store_n(x, i, __ATOMIC_RELEASE);
                },
                [&] {
                  loop.Run(y, x, &guest_x);
                  done = true;
                },
                [&] {
                  for (size_t i = 0; i < kRounds; i++) {
                    host_x[i] = __atomic_load_n(x, __ATOMIC_ACQUIRE);
                    host_y[i] = __atomic_load_n(y, __ATOMIC_ACQUIRE);
                  }
                }});
    size_t reorderings = 0;
    for (size_t i = 0; i < kRounds; i++) {
      if (host_y[i] < kRounds && guest_x[host_y[i]] < host_x[i]) reorderings++;
    }
    return reorderings;
  }
};

INSTANTIATE_TEST_SUITE_P(Tiers, Arm64MemoryOrderingTest, ::testing::Bool(), [](const auto& info) {
  return info.param ? "Heavy" : "Lite";
});

TEST_P(Arm64MemoryOrderingTest, FencesPerInstruction) {
  for (uint32_t insn : {kStlrX0X1, kStlrW0X1, kStlrbW0X1}) {
    EXPECT_EQ(FencesFor(insn), "sfence note ") << std::hex << insn;
  }
  for (uint32_t insn : {kLdarX3X2, kLdaxrX3X2, kLdaxpW3W6X2}) {
    EXPECT_EQ(FencesFor(insn), "check xchg ") << std::hex << insn;
  }
  for (uint32_t insn : {kLdaddaXzrX3X2,
                        kLdsetaXzrX3X2,
                        kLdaddXzrX6X7,
                        kLdclrXzrX6X7,
                        kLdsmaxXzrX6X7,
                        kSwpXzrX6X7,
                        kCasX6X6X7,
                        kCaspX8X8X7}) {
    EXPECT_EQ(FencesFor(insn), "settle ") << std::hex << insn;
  }
  EXPECT_EQ(FencesFor(kDmbIsh), "xchg ");
  EXPECT_EQ(FencesFor(kDmbNsh), "xchg ");
  // Also order accesses for observers other than CPUs.
  EXPECT_EQ(FencesFor(kDmbSy), "mfence ");
  EXPECT_EQ(FencesFor(kDmbOsh), "mfence ");
  EXPECT_EQ(FencesFor(kDsbSy), "mfence ");
  EXPECT_EQ(FencesFor(kDsbIsh), "mfence ");
  // Write-combining stores.
  EXPECT_EQ(FencesFor(kDmbIshst), "sfence ");
  EXPECT_EQ(FencesFor(kDsbIshst), "sfence ");
  // x86 already gives these orderings.
  for (uint32_t insn : {kLdxrX6X7, kStxrW8X6X7, kDmbIshld, kIsb, kNop}) {
    EXPECT_EQ(FencesFor(insn), "") << std::hex << insn;
  }
}

TEST_P(Arm64MemoryOrderingTest, StlrThenAcquireStaysOrdered) {
  // The 64-bit LDAXP and the atomics order themselves: they are LOCKed.
  for (uint32_t load :
       {kLdarX3X2, kLdaxrX3X2, kLdaxpW3W6X2, kLdaxpX3X6X2, kLdaddaXzrX3X2, kLdsetaXzrX3X2}) {
    EXPECT_EQ(CountStoreBuffering({kStlrX0X1, load}), 0u) << std::hex << load;
  }
}

TEST_P(Arm64MemoryOrderingTest, StlrThenLdarStaysOrderedAcrossOthers) {
  // Accesses to memory of the thread's own, some of which settle the fence.
  for (uint32_t other : {kLdarX6X7,
                         kLdxrX6X7,
                         kStxrW8X6X7,
                         kLdaddXzrX6X7,
                         kLdclrXzrX6X7,
                         kSwpXzrX6X7,
                         kDmbIsh,
                         kDmbIshld}) {
    EXPECT_EQ(CountStoreBuffering({kStlrX0X1, other, kLdarX3X2}), 0u) << std::hex << other;
  }
  EXPECT_EQ(CountStoreBuffering({kStlrX0X1, kLdxrX6X7, kStxrW8X6X7, kLdarX3X2}), 0u);
}

TEST_P(Arm64MemoryOrderingTest, FullBarriersOrderStoreThenLoad) {
  EXPECT_EQ(CountStoreBuffering({kStrX0X1, kDmbIsh, kLdrX3X2}), 0u);
  EXPECT_EQ(CountStoreBuffering({kStrX0X1, kDsbSy, kLdrX3X2}), 0u);
}

TEST_P(Arm64MemoryOrderingTest, StlrThenLdarStaysOrderedForAThirdThread) {
  EXPECT_EQ(CountThreeThreadReorderings({kStlrX0X1, kLdarX3X2}), 0u);
}

TEST_P(Arm64MemoryOrderingTest, StlrStaysOrderedBeforeLoadsElsewhere) {
  Step store(GetParam() ? kHeavy : kLite, kStlrX0X1);
  for (Runner runner : {kLite, kHeavy, kInterpreter, kHostCall}) {
    EXPECT_EQ(CountStoreBuffering(store, Step(runner, kLdarX3X2)), 0u) << runner;
  }
  EXPECT_EQ(CountStoreBuffering(store, Step(kInterpreter, kLdaxrX3X2)), 0u);
  EXPECT_EQ(CountStoreBuffering(store, Step(kInterpreter, kLdaxpW3W6X2)), 0u);
}

TEST_P(Arm64MemoryOrderingTest, InterpretedStlrStaysOrderedBeforeLdar) {
  Step load(GetParam() ? kHeavy : kLite, kLdarX3X2);
  EXPECT_EQ(CountStoreBuffering(Step(kInterpreter, kStlrX0X1), load), 0u);
}

}  // namespace

}  // namespace berberis
