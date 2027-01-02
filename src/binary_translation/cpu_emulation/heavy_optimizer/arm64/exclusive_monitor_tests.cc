// The exclusive monitor (exclusive_monitor.h) across the interpreter, the lite and the heavy tier:
// a store-exclusive must fail if another thread's store-exclusive has written since the
// load-exclusive, even if the old value is back. Only if the guest has not accessed memory in
// between, nobody can tell the difference.

#include "gtest/gtest.h"

#include <signal.h>
#include <sys/mman.h>
#include <ucontext.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <thread>
#include <utility>
#include <vector>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/mmap.h"
#include "berberis/base/page_size.h"
#include "berberis/decoder/arm64/exclusive_sequence.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/heavy_optimizer/arm64/heavy_optimize_region.h"
#include "berberis/interpreter/arm64/interpreter.h"
#include "berberis/lite_translator/lite_translate_region.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/exclusive_monitor.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/scoped_exec_region.h"

namespace berberis {

namespace {

enum Tier { kInterpreter, kLite, kHeavy };
constexpr Tier kTiers[] = {kInterpreter, kLite, kHeavy};

// Guest code that runs from its first instruction to its end, or only the first `length`
// instructions of it.
class GuestCode {
 public:
  GuestCode(Tier tier, std::vector<uint32_t> insns, size_t length = 0)
      : tier_(tier), length_(length ? length : insns.size()), code_(std::move(insns)) {
    code_.push_back(0xd503201f);  // nop, not part of it
    if (tier == kInterpreter) return;
    auto* cache = TranslationCache::GetInstance();
    cache->InvalidateGuestRange(pc(), stop_pc() + 4);
    MachineCode machine_code;
    if (tier == kHeavy) {
      // The translator sees the other instructions even if it does not get to them.
      auto [stop, ok, n] = HeavyOptimizeRegion(
          pc(),
          &machine_code,
          HeavyOptimizeParams{.max_number_of_instructions = length_,
                              .end_pc = pc() + (code_.size() - 1) * 4});
      EXPECT_TRUE(ok);
      EXPECT_EQ(stop, stop_pc());
    } else {
      auto [ok, stop] = TryLiteTranslateRegion(
          pc(),
          &machine_code,
          LiteTranslateParams{
              .end_pc = stop_pc(), .allow_dispatch = false, .allow_in_region_loops = true});
      EXPECT_TRUE(ok);
      EXPECT_EQ(stop, stop_pc());
    }
    exec_ = std::make_unique<ScopedExecRegion>(&machine_code);
    cache->SetStop(stop_pc());
  }
  ~GuestCode() {
    if (exec_) TranslationCache::GetInstance()->TestingClearStop(stop_pc());
  }
  GuestCode(const GuestCode&) = delete;
  GuestCode& operator=(const GuestCode&) = delete;

  void Run(ThreadState* state) const {
    state->cpu.insn_addr = pc();
    if (tier_ == kInterpreter) {
      while (state->cpu.insn_addr != stop_pc()) InterpretInsn(state);
      return;
    }
    // A region may leave at a back-edge. Then it continues at the loop head.
    do {
      berberis_RunGeneratedCode(state, exec_->get());
    } while (state->cpu.insn_addr == pc());
    EXPECT_EQ(state->cpu.insn_addr, stop_pc());
  }

  // Runs up to an access that faults.
  void RunIntoFault(ThreadState* state) const {
    state->cpu.insn_addr = pc();
    berberis_RunGeneratedCode(state, exec_->get());
  }

  [[nodiscard]] GuestAddr pc() const { return ToGuestAddr(code_.data()); }
  [[nodiscard]] GuestAddr stop_pc() const { return pc() + length_ * 4; }
  [[nodiscard]] const RecoveryMap& recovery_map() const { return exec_->recovery_map(); }

 private:
  Tier tier_;
  size_t length_;
  std::vector<uint32_t> code_;
  std::unique_ptr<ScopedExecRegion> exec_;
};

constexpr uint64_t kA0 = 0x1122334455667700, kA1 = 0x0123456789abcdef;
constexpr uint64_t kB0 = 0x1122334455669901, kB1 = 0x0fedcba987654321;

constexpr uint32_t kLdxrX6X1 = 0xc85f7c26;  // ldxr x6, [x1]

// Writes to the pair at x1. See SetWriterRegs for the registers.
struct Write {
  const char* name;
  std::vector<uint32_t> change;
  std::vector<uint32_t> change_back;
};

const Write kWrites[] = {
    {"stxr", {kLdxrX6X1, 0xc8077c24}, {kLdxrX6X1, 0xc8077c25}},  // stxr w7, x4/x5, [x1]
    // ldxrb w6, [x20]; stxrb w7, w4/w21, [x20]
    {"stxrb", {0x085f7e86, 0x08077e84}, {0x085f7e86, 0x08077e95}},
    // ldxp x6, x22, [x1]; stxp w7, x14/x12, x15/x13, [x1]
    {"stxp", {0xc87f5826, 0xc8273c2e}, {0xc87f5826, 0xc827342c}},
    // ldxp w6, w22, [x1]; stxp w7, w26/w24, w27/w25, [x1]
    {"stxp_w", {0x887f5826, 0x88276c3a}, {0x887f5826, 0x88276438}},
};

void SetWriterRegs(ThreadState* state, uint64_t* cell) {
  auto& x = state->cpu.x;
  x[1] = ToGuestAddr(cell);
  x[4] = x[14] = kB0;
  x[5] = x[12] = kA0;
  x[15] = kB1;
  x[13] = kA1;
  x[20] = x[1] + 1;
  x[21] = (kA0 >> 8) & 0xff;
  x[24] = kA0 & 0xffffffff;
  x[25] = kA0 >> 32;
  x[26] = kB0 & 0xffffffff;
  x[27] = kB0 >> 32;
}

// Load- and store-exclusives of the pair at x1. The status goes to w2.
struct Exclusive {
  const char* name;
  uint32_t load;
  uint32_t store;
};

constexpr Exclusive kExclusives[] = {
    {"x", 0xc85ffc20, 0xc802fc23},       // ldaxr x0, [x1]; stlxr w2, x3, [x1]
    {"w", 0x885f7c20, 0x88027c23},       // ldxr w0, [x1]; stxr w2, w3, [x1]
    {"b", 0x085f7c20, 0x08027c23},       // ldxrb w0, [x1]; stxrb w2, w3, [x1]
    {"pair_x", 0xc87f9020, 0xc8229423},  // ldaxp x0, x4, [x1]; stlxp w2, x3, x5, [x1]
    {"pair_w", 0x887f1020, 0x88221423},  // ldxp w0, w4, [x1]; stxp w2, w3, w5, [x1]
};

// What the signal handler below does.
const RecoveryMap* g_recovery_map = nullptr;
void* g_page = nullptr;
std::atomic<uint64_t>* g_entry = nullptr;
std::atomic<uint64_t> g_entry_in_handler;

// Inside generated code, does what the runtime's guest signal handler does: continue at the
// access's recovery code. The interpreter has none: make the page writable, as the handler of a
// garbage collector would.
void SegvHandler(int, siginfo_t*, void* raw_context) {
  auto& rip = static_cast<ucontext_t*>(raw_context)->uc_mcontext.gregs[REG_RIP];
  if (g_recovery_map) {
    auto it = g_recovery_map->find(rip);
    if (it != g_recovery_map->end()) {
      rip = it->second;
      return;
    }
  } else if (g_page) {
    g_entry_in_handler = g_entry->load();
    if (mprotect(g_page, kPageSize, PROT_READ | PROT_WRITE) == 0) return;
  }
  signal(SIGSEGV, SIG_DFL);
}

class ScopedSegvHandler {
 public:
  ScopedSegvHandler(void* page, std::atomic<uint64_t>* entry) {
    g_page = page;
    g_entry = entry;
    struct sigaction action = {};
    action.sa_sigaction = SegvHandler;
    action.sa_flags = SA_SIGINFO;
    sigemptyset(&action.sa_mask);
    installed_ = sigaction(SIGSEGV, &action, &old_action_) == 0;
  }
  ~ScopedSegvHandler() {
    if (installed_) {
      sigaction(SIGSEGV, &old_action_, nullptr);
    }
    g_recovery_map = nullptr;
    g_page = nullptr;
    g_entry = nullptr;
  }
  ScopedSegvHandler(const ScopedSegvHandler&) = delete;
  ScopedSegvHandler& operator=(const ScopedSegvHandler&) = delete;

  bool installed() const { return installed_; }

 private:
  struct sigaction old_action_ = {};
  bool installed_ = false;
};

// Starts all functions at the same time and waits for them.
void RunThreads(const std::vector<std::function<void()>>& functions) {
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

TEST(Arm64ExclusiveMonitor, StoreFailsIfValueWasChangedAndRestored) {
  alignas(16) static uint64_t cell[2];
  for (Tier writer : kTiers) {
    for (const Write& write : kWrites) {
      GuestCode change(writer, write.change);
      GuestCode change_back(writer, write.change_back);
      for (const Exclusive& exclusive : kExclusives) {
        for (Tier load_tier : kTiers) {
          for (Tier store_tier : kTiers) {
            SCOPED_TRACE(testing::Message() << write.name << " in " << writer << ", "
                                            << exclusive.name << " in " << load_tier << " and "
                                            << store_tier);
            GuestCode load(load_tier, {exclusive.load});
            GuestCode store(store_tier, {exclusive.store});
            cell[0] = kA0;
            cell[1] = kA1;
            ThreadState state{};
            state.cpu.x[1] = ToGuestAddr(cell);
            state.cpu.x[3] = 0xabcd;
            state.cpu.x[5] = 0xef01;
            load.Run(&state);

            ThreadState other{};
            SetWriterRegs(&other, cell);
            change.Run(&other);
            ASSERT_NE(cell[0], kA0);
            change_back.Run(&other);
            ASSERT_EQ(cell[0], kA0);
            ASSERT_EQ(cell[1], kA1);

            store.Run(&state);
            EXPECT_EQ(state.cpu.x[2], 1u);
            EXPECT_EQ(cell[0], kA0);
            EXPECT_EQ(cell[1], kA1);

            // Nothing stays behind that would make the next attempt fail.
            load.Run(&state);
            store.Run(&state);
            EXPECT_EQ(state.cpu.x[2], 0u);
            EXPECT_NE(cell[0], kA0);
            if (HasFailure()) return;
          }
        }
      }
    }
  }
}

TEST(Arm64ExclusiveMonitor, StoreSucceedsIfNobodyWroteToTheAddress) {
  alignas(16) static uint64_t cells[4];
  for (Tier tier : kTiers) {
    for (Tier other_tier : kTiers) {
      SCOPED_TRACE(testing::Message() << tier << " " << other_tier);
      GuestCode load(tier, {0xc85ffc20});   // ldaxr x0, [x1]
      GuestCode store(tier, {0xc802fc23});  // stlxr w2, x3, [x1]
      GuestCode write(other_tier, kWrites[0].change);
      GuestCode write_without_load(other_tier, {kWrites[0].change[1]});
      cells[0] = kA0;
      cells[1] = kA1;
      cells[2] = cells[3] = 0;
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(cells);
      state.cpu.x[3] = 5;
      load.Run(&state);

      ThreadState other{};
      SetWriterRegs(&other, cells);
      write_without_load.Run(&other);
      EXPECT_EQ(other.cpu.x[7], 1u);
      SetWriterRegs(&other, &cells[2]);
      write.Run(&other);
      EXPECT_EQ(cells[2], kB0);

      store.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 0u);
      EXPECT_EQ(cells[0], 5u);
      // The reservation is gone.
      store.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 1u);
    }
  }
}

TEST(Arm64ExclusiveMonitor, StoreFailsAfterClrex) {
  alignas(16) static uint64_t cell[2];
  for (Tier tier : kTiers) {
    for (const Exclusive& exclusive : kExclusives) {
      SCOPED_TRACE(testing::Message() << exclusive.name << " in " << tier);
      GuestCode code(tier, {exclusive.load, 0xd5033f5f, exclusive.store});  // with CLREX
      cell[0] = kA0;
      cell[1] = kA1;
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(cell);
      code.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 1u);
      EXPECT_EQ(cell[0], kA0);
    }
  }
}

TEST(Arm64ExclusiveMonitor, StoreFailsWhileAnotherThreadHasTheLock) {
  alignas(16) static uint64_t cell[2];
  const GuestAddr addr = ToGuestAddr(cell);
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(addr);
  for (Tier load_tier : kTiers) {
    for (Tier store_tier : kTiers) {
      for (const Exclusive& exclusive : kExclusives) {
        for (bool locked_before_load : {false, true}) {
          SCOPED_TRACE(testing::Message() << exclusive.name << " in " << load_tier << " and "
                                          << store_tier << ", " << locked_before_load);
          GuestCode load(load_tier, {exclusive.load});
          GuestCode store(store_tier, {exclusive.store});
          cell[0] = kA0;
          cell[1] = kA1;
          ThreadState state{};
          state.cpu.x[1] = addr;
          const uint64_t version = GetExclusiveMonitorVersion(addr);
          if (!locked_before_load) load.Run(&state);
          ASSERT_TRUE(TryLockExclusiveMonitor(addr, version));
          if (locked_before_load) load.Run(&state);
          store.Run(&state);
          EXPECT_EQ(state.cpu.x[2], 1u);
          EXPECT_EQ(cell[0], kA0);
          EXPECT_EQ(cell[1], kA1);
          EXPECT_EQ(entry->load(), version + 1);
          UnlockExclusiveMonitor(addr);
        }
      }
    }
  }
}

TEST(Arm64ExclusiveMonitor, EntryIsForSixteenBytes) {
  alignas(16) static uint64_t cells[4];
  const auto* entry = GetExclusiveMonitorEntry(ToGuestAddr(&cells[0]));
  EXPECT_EQ(entry, GetExclusiveMonitorEntry(ToGuestAddr(&cells[1])));
  EXPECT_NE(entry, GetExclusiveMonitorEntry(ToGuestAddr(&cells[2])));
}

constexpr uint32_t kLdaxrX0X1 = 0xc85ffc20;
constexpr uint32_t kStlxrW2X3X1 = 0xc802fc23;

TEST(Arm64ExclusiveMonitor, FindExclusiveCounterpart) {
  constexpr uint32_t kAdd = 0x91000403, kCmp = 0xeb04001f, kBNe = 0x54000041, kCbnz = 0x35000040;
  constexpr uint32_t kLdr = 0xf9400002, kStr = 0xf9000002, kDmb = 0xd5033bbf, kB = 0x14000001;
  constexpr uint32_t kMrs = 0xd53be040, kFmov = 0x9e660000, kLdxrW = 0x885f7c20;
  constexpr uint32_t kLdxp = 0xc87f1020, kStxp = 0xc8221423, kLdar = 0xc8dffc20;
  const auto find = [](std::vector<uint32_t> insns) {
    const auto forward = [&](unsigned n) {
      return n < insns.size() ? std::optional{insns[n]} : std::nullopt;
    };
    const auto back = [&](unsigned n) {
      return n < insns.size() ? std::optional{insns[insns.size() - 1 - n]} : std::nullopt;
    };
    const unsigned distance = FindExclusiveCounterpart(insns.front(), forward);
    EXPECT_EQ(FindExclusiveCounterpart(insns.back(), back), distance);
    return distance;
  };
  EXPECT_EQ(find({kLdaxrX0X1, kStlxrW2X3X1}), 1u);
  EXPECT_EQ(find({kLdaxrX0X1, kAdd, kStlxrW2X3X1}), 2u);
  EXPECT_EQ(find({kLdaxrX0X1, kCmp, kBNe, kCbnz, kStlxrW2X3X1}), 4u);
  EXPECT_EQ(find({kLdaxrX0X1, kBNe | 0xe, kStlxrW2X3X1}), 0u);  // B.AL
  for (uint32_t insn : {kLdr, kStr, kDmb, kB, kMrs, kFmov, kLdar, kLdxp, kLdxrW}) {
    SCOPED_TRACE(testing::Message() << std::hex << insn);
    EXPECT_EQ(find({kLdaxrX0X1, insn, kStlxrW2X3X1}), 0u);
  }
  EXPECT_EQ(find({kLdxrW, kAdd, kStlxrW2X3X1}), 0u);  // other sizes
  EXPECT_EQ(find({kLdxp, kStxp}), 0u);
  std::vector<uint32_t> too_long(18, kAdd);
  too_long.front() = kLdaxrX0X1;
  too_long.back() = kStlxrW2X3X1;
  EXPECT_EQ(find(too_long), 0u);
}

// Counters, locks and the like cost no more than their CMPXCHG until somebody else uses the address
// in a way that a value changed and changed back would harm.
TEST(Arm64ExclusiveMonitor, OnlyStoresThatNeedItUseTheTable) {
  alignas(16) static uint64_t cell[2];
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(ToGuestAddr(cell));
  const std::vector<uint32_t> kIncrement{kLdaxrX0X1, 0x91000403, kStlxrW2X3X1};  // add x3, x0, #1
  const std::vector<uint32_t> kLoadBetween{kLdaxrX0X1, 0xf9400424, 0x91000403, kStlxrW2X3X1};
  const std::vector<uint32_t> kPair{0xc87f9020, 0x91000403, 0xc8229423};
  for (Tier tier : {kLite, kHeavy}) {
    for (const auto* insns : {&kIncrement, &kLoadBetween, &kPair}) {
      SCOPED_TRACE(testing::Message() << tier << ", " << insns->size());
      GuestCode code(tier, *insns);
      cell[0] = 7;
      cell[1] = 0;
      entry->store(0);
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(cell);
      // The first attempt succeeds, watched or not.
      code.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 0u);
      EXPECT_EQ(cell[0], 8u);
      if (insns == &kIncrement) {
        EXPECT_EQ(entry->load(), 0u);
        entry->store(kExclusiveMonitorWatched);
        code.Run(&state);
        EXPECT_EQ(state.cpu.x[2], 0u);
        EXPECT_EQ(cell[0], 9u);
      }
      EXPECT_EQ(entry->load(), uint64_t{kExclusiveMonitorWatched + kExclusiveMonitorNextVersion});
    }
  }
}

// The interpreter may get to a load-exclusive while another thread translates it. It runs such a
// store-exclusive together with it, so that it can treat it the same.
TEST(Arm64ExclusiveMonitor, InterpreterRunsSimpleSequenceInOneGo) {
  alignas(16) static uint64_t cell[2];
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(ToGuestAddr(cell));
  const auto run = [](const std::vector<uint32_t>& insns, ThreadState* state) {
    state->cpu.insn_addr = ToGuestAddr(insns.data());
    InterpretBatch(state, /*max_insns=*/1, TranslationCache::GetInstance());
    return (state->cpu.insn_addr - ToGuestAddr(insns.data())) / 4;
  };
  ThreadState state{};
  state.cpu.x[1] = ToGuestAddr(cell);

  const std::vector<uint32_t> kIncrement{kLdaxrX0X1, 0x91000403, kStlxrW2X3X1, 0xd503201f};
  for (uint64_t watched : {0, 1}) {
    cell[0] = 7;
    entry->store(watched * kExclusiveMonitorWatched);
    EXPECT_EQ(run(kIncrement, &state), 3u);
    EXPECT_EQ(state.cpu.x[2], 0u);
    EXPECT_EQ(cell[0], 8u);
    EXPECT_EQ(entry->load(), watched * (kExclusiveMonitorWatched + kExclusiveMonitorNextVersion));
  }

  // cbz x9 leaves before the store-exclusive. Another one must fail then.
  const std::vector<uint32_t> kLeave{kLdaxrX0X1, 0xb4000069, kStlxrW2X3X1, 0xd503201f, 0xd503201f};
  cell[0] = 7;
  entry->store(0);
  EXPECT_EQ(run(kLeave, &state), 4u);
  EXPECT_EQ(entry->load(), 0u);
  const std::vector<uint32_t> kStore{kStlxrW2X3X1, 0xd503201f};
  EXPECT_EQ(run(kStore, &state), 1u);
  EXPECT_EQ(state.cpu.x[2], 1u);
  EXPECT_EQ(cell[0], 7u);

  // With a load in between, one instruction at a time.
  const std::vector<uint32_t> kLoadBetween{kLdaxrX0X1, 0xf9400424, kStlxrW2X3X1, 0xd503201f};
  entry->store(0);
  EXPECT_EQ(run(kLoadBetween, &state), 1u);
  EXPECT_EQ(entry->load(), uint64_t{kExclusiveMonitorWatched});

  // Both kinds in the same batch.
  std::vector<uint32_t> both = kIncrement;
  both.insert(both.end() - 1, kLoadBetween.begin(), kLoadBetween.end());
  const GuestAddr pc = ToGuestAddr(both.data());
  auto* cache = TranslationCache::GetInstance();
  cache->InvalidateGuestRange(pc, pc + both.size() * 4);
  GuestCodeEntry* second = cache->AddAndLockForTranslation(pc + 12, 0);
  ASSERT_NE(second, nullptr);
  cache->SetTranslatedAndUnlock(
      pc + 12, second, 4, GuestCodeEntry::Kind::kInterpreted, {kEntryInterpret, 0});
  entry->store(0);
  state.cpu.insn_addr = pc;
  InterpretBatch(&state, 500, cache);
  EXPECT_EQ(state.cpu.insn_addr, pc + 16);
  EXPECT_EQ(state.cpu.x[2], 0u);
  EXPECT_EQ(entry->load(), uint64_t{kExclusiveMonitorWatched});
  cache->InvalidateGuestRange(pc, pc + both.size() * 4);
}

// The instructions behind a load-exclusive may not even exist.
TEST(Arm64ExclusiveMonitor, InterpreterDoesNotLookBeyondThePage) {
  alignas(16) static uint64_t cell[2];
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(ToGuestAddr(cell));
  ScopedMmap map(2 * kPageSize);
  auto* code = static_cast<uint32_t*>(map.data()) + kPageSize / 4 - 2;
  code[0] = kLdaxrX0X1;
  code[1] = 0x91000403;  // add x3, x0, #1
  ASSERT_EQ(mprotect(code + 2, kPageSize, PROT_NONE), 0);
  cell[0] = 7;
  entry->store(0);
  ThreadState state{};
  state.cpu.x[1] = ToGuestAddr(cell);
  state.cpu.insn_addr = ToGuestAddr(code);
  InterpretBatch(&state, /*max_insns=*/1, TranslationCache::GetInstance());
  EXPECT_EQ(state.cpu.insn_addr, ToGuestAddr(code + 1));
  EXPECT_EQ(state.cpu.x[0], 7u);
  EXPECT_EQ(entry->load(), uint64_t{kExclusiveMonitorWatched});
}

// A load-exclusive that was going to have its store-exclusive right behind it, but the guest left
// for another one. Nobody had to tell about writes, so that one fails, but the next succeeds.
TEST(Arm64ExclusiveMonitor, StoreFailsOnceIfNobodyHadToTell) {
  alignas(16) static uint64_t cell[2];
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(ToGuestAddr(cell));
  for (Tier load_tier : {kLite, kHeavy}) {
    for (Tier store_tier : kTiers) {
      SCOPED_TRACE(testing::Message() << load_tier << " " << store_tier);
      GuestCode load(load_tier, {kLdaxrX0X1, 0xb4000049, kStlxrW2X3X1});  // with cbz x9, .+8
      GuestCode store(store_tier, {kStlxrW2X3X1});
      cell[0] = kA0;
      entry->store(0);
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(cell);
      state.cpu.x[2] = 5;
      state.cpu.x[3] = kB0;
      load.Run(&state);
      ASSERT_EQ(state.cpu.x[2], 5u);
      ASSERT_EQ(entry->load(), 0u);
      store.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 1u);
      EXPECT_EQ(cell[0], kA0);
      EXPECT_EQ(entry->load(), uint64_t{kExclusiveMonitorWatched});
      load.Run(&state);
      store.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 0u);
      EXPECT_EQ(cell[0], kB0);
    }
  }
}

// Before the last STLXR there is an LDAXR with only an ADD in between. But a jump gets there from
// another LDAXR, with a load in between.
TEST(Arm64ExclusiveMonitor, JumpBetweenLoadAndStoreLeavesTheRegion) {
  alignas(16) static uint64_t cell[2];
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(ToGuestAddr(cell));
  for (uint32_t target : {7, 8}) {
    SCOPED_TRACE(target);
    GuestCode code(kHeavy,
                   {
                       kLdaxrX0X1,
                       0xb5000069,  // cbnz x9, .+12
                       kStlxrW2X3X1,
                       0x14000006,                      // b .+24
                       0xf9400424,                      // ldr x4, [x1, #8]
                       0xb500000a | (target - 5) << 5,  // cbnz x10, target
                       kLdaxrX0X1,
                       0x91000063,  // add x3, x3, #0
                       kStlxrW2X3X1,
                   });
    const GuestAddr target_pc = code.pc() + target * 4;
    TranslationCache::GetInstance()->SetStop(target_pc);
    cell[0] = kA0;
    cell[1] = kA1;
    entry->store(0);
    ThreadState state{};
    state.cpu.x[1] = ToGuestAddr(cell);
    state.cpu.x[3] = kB0;
    state.cpu.x[9] = 1;
    state.cpu.x[10] = 1;
    code.RunIntoFault(&state);
    EXPECT_EQ(state.cpu.insn_addr, target_pc);
    EXPECT_EQ(state.cpu.x[4], kA1);
    EXPECT_EQ(cell[0], kA0);
    TranslationCache::GetInstance()->TestingClearStop(target_pc);

    for (uint64_t x9 : {0, 1}) {
      cell[0] = kA0;
      state.cpu.x[9] = x9;
      state.cpu.x[10] = 0;
      code.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 0u);
      EXPECT_EQ(cell[0], kB0);
    }
  }
}

// If nothing else can happen between the two, the heavy tier does not store the reservation.
TEST(Arm64ExclusiveMonitor, StraightPairKeepsTheReservationInRegisters) {
  constexpr uint32_t kAddX4X0 = 0x91000404;  // add x4, x0, #1
  constexpr uint32_t kStlxrW2X3X10 = 0xc802fd43;
  constexpr uint64_t kUntouched = 0x5aa55aa55aa55aa5;
  enum { kAlways, kIfX10IsX1, kNever };
  static const struct {
    const char* name;
    std::vector<uint32_t> insns;
    bool is_straight;
    int succeeds;
  } kCases[] = {
      {"adjacent", {kLdaxrX0X1, kStlxrW2X3X1}, true, kAlways},
      {"add", {kLdaxrX0X1, kAddX4X0, kStlxrW2X3X1}, true, kAlways},
      {"cbz x9, .+8", {kLdaxrX0X1, 0xb4000049, kStlxrW2X3X1}, false, kAlways},
      {"cmp x0, x4; b.eq .+4", {kLdaxrX0X1, 0xeb04001f, 0x54000020, kStlxrW2X3X1}, false, kAlways},
      {"mov x1, x10", {kLdaxrX0X1, 0xaa0a03e1, kStlxrW2X3X1}, false, kIfX10IsX1},
      {"another register", {kLdaxrX0X1, kAddX4X0, kStlxrW2X3X10}, false, kIfX10IsX1},
      {"ldaxr x1, [x1]", {0xc85ffc21, kAddX4X0, kStlxrW2X3X1}, false, kNever},
      {"ldaxr xzr, [x1]", {0xc85ffc3f, kAddX4X0, kStlxrW2X3X1}, false, kAlways},
  };
  alignas(16) static uint64_t cell[2], other[2];
  for (const auto& c : kCases) {
    GuestCode code(kHeavy, c.insns);
    for (uint64_t watched : {0, int{kExclusiveMonitorWatched}}) {
      for (bool is_other : {false, true}) {
        SCOPED_TRACE(testing::Message() << c.name << ", " << watched << ", " << is_other);
        for (uint64_t* address : {cell, other}) {
          GetExclusiveMonitorEntry(ToGuestAddr(address))->store(watched);
        }
        // The value is an address, too: one case reads its own base register.
        const uint64_t value = ToGuestAddr(other);
        cell[0] = other[0] = value;
        ThreadState state{};
        state.cpu.x[1] = ToGuestAddr(cell);
        state.cpu.x[3] = kB0;
        state.cpu.x[9] = 1;  // and x4 is 0: neither branch is taken
        state.cpu.x[10] = ToGuestAddr(is_other ? other : cell);
        state.reservation_version = kUntouched;
        code.Run(&state);
        const bool succeeds = c.succeeds == kAlways || (c.succeeds == kIfX10IsX1 && !is_other);
        EXPECT_EQ(state.cpu.x[2], succeeds ? 0u : 1u);
        EXPECT_EQ(cell[0], succeeds ? kB0 : value);
        EXPECT_EQ(other[0], value);
        EXPECT_EQ(state.cpu.reservation_address, 0u);
        EXPECT_EQ(state.reservation_version == kUntouched, c.is_straight);
      }
    }
  }
}

// The translator looks ahead to the store-exclusive, but the region may end before it. Then the
// store-exclusive needs the reservation. It may fail once, see StoreFailsOnceIfNobodyHadToTell.
TEST(Arm64ExclusiveMonitor, RegionEndsBetweenLoadAndStore) {
  alignas(16) static uint64_t cell[2];
  const std::vector<uint32_t> insns{kLdaxrX0X1, 0x91000404, 0x91000404, kStlxrW2X3X1};
  for (size_t length : {1, 2, 3}) {
    GuestCode load(kHeavy, insns, length);
    for (Tier tier : kTiers) {
      SCOPED_TRACE(testing::Message() << length << ", " << tier);
      GuestCode store(tier, {kStlxrW2X3X1});
      GetExclusiveMonitorEntry(ToGuestAddr(cell))->store(0);
      cell[0] = kA0;
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(cell);
      state.cpu.x[3] = kB0;
      for (int attempt = 0; attempt < 2; attempt++) {
        load.Run(&state);
        EXPECT_EQ(state.cpu.reservation_address, ToGuestAddr(cell));
        store.Run(&state);
      }
      EXPECT_EQ(state.cpu.x[2], 0u);
      EXPECT_EQ(cell[0], kB0);
    }
  }
}

// A pair in between for another address ends an older reservation, wherever it keeps its own.
TEST(Arm64ExclusiveMonitor, StraightPairClearsAnOlderReservation) {
  alignas(16) static uint64_t cell[2], other[2];
  GuestCode pair(kHeavy, {kLdaxrX0X1, 0x91000404, kStlxrW2X3X1});
  for (Tier load_tier : kTiers) {
    for (Tier store_tier : kTiers) {
      SCOPED_TRACE(testing::Message() << load_tier << " " << store_tier);
      GuestCode load(load_tier, {kLdaxrX0X1});
      GuestCode store(store_tier, {kStlxrW2X3X1});
      cell[0] = other[0] = kA0;
      ThreadState state{};
      state.cpu.x[3] = kB0;
      state.cpu.x[1] = ToGuestAddr(cell);
      load.Run(&state);
      ASSERT_EQ(state.cpu.reservation_address, ToGuestAddr(cell));
      state.cpu.x[1] = ToGuestAddr(other);
      pair.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 0u);
      EXPECT_EQ(other[0], kB0);
      state.cpu.x[1] = ToGuestAddr(cell);
      store.Run(&state);
      EXPECT_EQ(state.cpu.x[2], 1u);
      EXPECT_EQ(cell[0], kA0);
    }
  }
}

// The same with a jump to a B.cond that takes the host flags of the instruction before it.
TEST(Arm64ExclusiveMonitor, JumpToConditionalBranchBetweenLoadAndStore) {
  alignas(16) static uint64_t cell[2];
  GuestCode code(kHeavy,
                 {
                     0xb5000069,  // cbnz x9, .+12
                     kLdaxrX0X1,
                     0xeb05001f,  // cmp x0, x5
                     0x54000061,  // b.ne .+12
                     kStlxrW2X3X1,
                     0x35ffff82,  // cbnz w2, .-16
                 });
  const GuestAddr target_pc = code.pc() + 3 * 4;
  TranslationCache::GetInstance()->SetStop(target_pc);
  ThreadState state{};
  state.cpu.x[1] = ToGuestAddr(cell);
  state.cpu.x[3] = kB0;
  state.cpu.x[9] = 1;
  code.RunIntoFault(&state);
  EXPECT_EQ(state.cpu.insn_addr, target_pc);
  TranslationCache::GetInstance()->TestingClearStop(target_pc);

  state.cpu.x[9] = 0;
  for (uint64_t expected : {kA0, kA1}) {
    cell[0] = kA0;
    state.cpu.x[5] = expected;
    code.Run(&state);
    EXPECT_EQ(cell[0], expected == kA0 ? kB0 : kA0);
  }
}
// The page may have become read-only since the load-exclusive, for example for the write barrier of
// a garbage collector. If the store-exclusive that faults kept the lock, all others to the
// addresses of that entry would fail forever.
TEST(Arm64ExclusiveMonitor, FaultReleasesTheLock) {
  constexpr size_t kSharedEntryDistance = kExclusiveMonitorEntries * 16;
  ScopedMmap map(kSharedEntryDistance + kPageSize);
  auto* cell = static_cast<uint64_t*>(map.data());
  auto* other_cell = cell + kSharedEntryDistance / sizeof(uint64_t);
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(ToGuestAddr(cell));
  ASSERT_EQ(entry, GetExclusiveMonitorEntry(ToGuestAddr(other_cell)));
  ScopedSegvHandler segv_handler(cell, entry);
  ASSERT_TRUE(segv_handler.installed());

  for (Tier tier : kTiers) {
    for (int prot : {PROT_READ, PROT_NONE}) {
      for (const Exclusive& exclusive : kExclusives) {
        SCOPED_TRACE(testing::Message() << exclusive.name << " in " << tier << ", prot " << prot);
        GuestCode load(tier, {exclusive.load});
        GuestCode store(tier, {exclusive.store});
        cell[0] = kA0;
        cell[1] = kA1;
        ThreadState state{};
        state.cpu.x[1] = ToGuestAddr(cell);
        load.Run(&state);
        const uint64_t version = entry->load();
        ASSERT_EQ(version & 0xff, 0u);

        ASSERT_EQ(mprotect(cell, kPageSize, prot), 0);
        if (tier == kInterpreter) {
          g_entry_in_handler = ~uint64_t{0};
          store.Run(&state);
          EXPECT_EQ(g_entry_in_handler, version);
          EXPECT_EQ(state.cpu.x[2], 0u);
        } else {
          g_recovery_map = &store.recovery_map();
          store.RunIntoFault(&state);
          g_recovery_map = nullptr;
          ASSERT_EQ(mprotect(cell, kPageSize, PROT_READ | PROT_WRITE), 0);
          EXPECT_EQ(state.cpu.insn_addr, store.pc());
          EXPECT_EQ(entry->load(), version);
          EXPECT_EQ(cell[0], kA0);
          // The guest returns from its signal handler to the same instruction.
          store.Run(&state);
          EXPECT_EQ(state.cpu.x[2], 1u);
        }

        for (Tier other_tier : kTiers) {
          for (uint64_t* address : {other_cell, cell}) {
            GuestCode write(other_tier, kWrites[0].change);
            ThreadState other{};
            SetWriterRegs(&other, address);
            write.Run(&other);
            EXPECT_EQ(other.cpu.x[7], 0u);
            EXPECT_EQ(*address, kB0);
          }
        }
      }
    }
  }
}

TEST(Arm64ExclusiveMonitor, FaultWithoutTheLock) {
  ScopedMmap map(kPageSize);
  auto* cell = static_cast<uint64_t*>(map.data());
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(ToGuestAddr(cell));
  ScopedSegvHandler segv_handler(cell, entry);
  ASSERT_TRUE(segv_handler.installed());
  for (Tier tier : {kLite, kHeavy}) {
    SCOPED_TRACE(tier);
    GuestCode code(tier, {kLdaxrX0X1, 0x91000403, kStlxrW2X3X1});  // with add x3, x0, #1
    cell[0] = 7;
    entry->store(0);
    ThreadState state{};
    state.cpu.x[1] = ToGuestAddr(cell);
    ASSERT_EQ(mprotect(cell, kPageSize, PROT_READ), 0);
    g_recovery_map = &code.recovery_map();
    code.RunIntoFault(&state);
    g_recovery_map = nullptr;
    ASSERT_EQ(mprotect(cell, kPageSize, PROT_READ | PROT_WRITE), 0);
    EXPECT_EQ(state.cpu.insn_addr, code.pc() + 8);
    EXPECT_EQ(state.cpu.x[0], 7u);
    EXPECT_EQ(state.cpu.x[3], 8u);
    EXPECT_EQ(cell[0], 7u);
    EXPECT_EQ(entry->load(), 0u);
  }
}

// Another thread may have had a lock when the child was forked. With a real fork():
// NativeCallsGuest.ForkedChildStartsWithoutReservation.
TEST(Arm64ExclusiveMonitor, UnlockAfterFork) {
  alignas(16) static uint64_t cells[4];
  const GuestAddr addr = ToGuestAddr(&cells[0]);
  std::atomic<uint64_t>* entry = GetExclusiveMonitorEntry(addr);
  std::atomic<uint64_t>* other_entry = GetExclusiveMonitorEntry(ToGuestAddr(&cells[2]));
  ASSERT_NE(entry, other_entry);
  const uint64_t version = GetExclusiveMonitorVersion(addr);
  const uint64_t other_version = other_entry->load();
  ASSERT_TRUE(TryLockExclusiveMonitor(addr, version));
  UnlockExclusiveMonitorAfterFork();
  EXPECT_EQ(entry->load(), version + kExclusiveMonitorNextVersion);
  EXPECT_EQ(other_entry->load(), other_version);
}

// The free list of lock objects in Unity's il2cpp: a list without a counter against ABA. It relies
// on STLXR failing if the head has been taken and put back since LDAXR, with another successor.
TEST(Arm64ExclusiveMonitor, FreeListWithoutCounter) {
  struct alignas(64) Node {
    std::atomic<Node*> next;
    std::atomic<uint32_t> num_owners;
  };
  constexpr size_t kThreads = 8;
  constexpr size_t kNodes = kThreads + 2;
  constexpr size_t kRounds = 20'000;
  static Node nodes[kNodes];
  // Behind the last node, which a correct list never gets to.
  static Node end;
  alignas(64) static std::atomic<Node*> head;

  for (int first_tier : {0, 1, 2, 3}) {
    SCOPED_TRACE(first_tier);  // 3: mixed
    end.next = &end;
    for (size_t i = 0; i < kNodes; i++) {
      nodes[i].next = i + 1 < kNodes ? &nodes[i + 1] : &end;
      nodes[i].num_owners = 0;
    }
    head = &nodes[0];

    std::vector<std::unique_ptr<GuestCode>> pops, pushes;
    for (Tier tier : kTiers) {
      pops.push_back(std::make_unique<GuestCode>(tier,
                                                 std::vector<uint32_t>{
                                                     0xc85ffc20,  // ldaxr x0, [x1]
                                                     0xf9400002,  // ldr x2, [x0]
                                                     0xc803fc22,  // stlxr w3, x2, [x1]
                                                     0x35ffffa3,  // cbnz w3, .-12
                                                 }));
      pushes.push_back(std::make_unique<GuestCode>(tier,
                                                   std::vector<uint32_t>{
                                                       0xc85ffc22,  // ldaxr x2, [x1]
                                                       0xf9000002,  // str x2, [x0]
                                                       0xc803fc20,  // stlxr w3, x0, [x1]
                                                       0x35ffffa3,  // cbnz w3, .-12
                                                   }));
    }

    std::atomic<size_t> errors{0};
    std::vector<std::function<void()>> functions;
    for (size_t thread = 0; thread < kThreads; thread++) {
      const size_t tier = first_tier < 3 ? first_tier : thread % 3;
      functions.push_back([&, tier] {
        ThreadState state{};
        state.cpu.x[1] = ToGuestAddr(&head);
        for (size_t i = 0; i < kRounds && errors == 0; i++) {
          pops[tier]->Run(&state);
          Node* node = ToHostAddr<Node>(state.cpu.x[0]);
          if (node == &end || node->num_owners.fetch_add(1) != 0) {
            errors++;
            return;
          }
          node->num_owners.fetch_sub(1);
          pushes[tier]->Run(&state);
        }
      });
    }
    RunThreads(functions);
    ASSERT_EQ(errors, 0u);
    size_t num_nodes = 0;
    for (Node* node = head; node != &end && num_nodes <= kNodes; node = node->next) num_nodes++;
    EXPECT_EQ(num_nodes, kNodes);
  }
}

// The same kind of list. Some threads take all of it with an exchange and put it back in another
// order with a compare and swap. Neither needs the monitor for itself, but the pops of the others
// need to know about both.
TEST(Arm64ExclusiveMonitor, FreeListTakenByExchange) {
  struct alignas(64) Node {
    std::atomic<Node*> next;
    std::atomic<uint32_t> num_owners;
  };
  constexpr size_t kThreads = 8;
  constexpr size_t kNodes = 6;
  constexpr size_t kRounds = 20'000;
  static Node nodes[kNodes];
  static Node end;
  alignas(64) static std::atomic<Node*> head;

  const std::vector<uint32_t> kPop{0xc85ffc20, 0xf9400002, 0xc803fc22, 0x35ffffa3};
  const std::vector<uint32_t> kPush{0xc85ffc22, 0xf9000002, 0xc803fc20, 0x35ffffa3};
  const std::vector<uint32_t> kTakeAll{
      0xc85ffc20,  // ldaxr x0, [x1]
      0xc803fc24,  // stlxr w3, x4, [x1]
      0x35ffffc3,  // cbnz w3, .-8
  };
  const std::vector<uint32_t> kPutBack{
      0xc85ffc20,  // ldaxr x0, [x1]
      0xeb04001f,  // cmp x0, x4
      0x54000061,  // b.ne .+12
      0xc803fc25,  // stlxr w3, x5, [x1]
      0x35ffff83,  // cbnz w3, .-16
  };
  for (Tier tier : kTiers) {
    SCOPED_TRACE(tier);
    end.next = &end;
    for (size_t i = 0; i < kNodes; i++) {
      nodes[i].next = i + 1 < kNodes ? &nodes[i + 1] : &end;
      nodes[i].num_owners = 0;
    }
    head = &nodes[0];
    GuestCode pop(tier, kPop), push(tier, kPush);
    GuestCode take_all(tier, kTakeAll), put_back(tier, kPutBack);
    // From here on, all stores have to tell.
    (void)GetExclusiveMonitorVersion(ToGuestAddr(&head));

    std::atomic<size_t> errors{0};
    std::vector<std::function<void()>> functions;
    for (size_t thread = 0; thread < kThreads; thread++) {
      functions.push_back([&, takes_all = thread % 2 == 0] {
        ThreadState state{};
        auto& x = state.cpu.x;
        x[1] = ToGuestAddr(&head);
        x[4] = ToGuestAddr(&end);
        for (size_t i = 0; i < kRounds && errors == 0; i++) {
          (takes_all ? take_all : pop).Run(&state);
          std::vector<Node*> taken;
          for (Node* node = ToHostAddr<Node>(x[0]); node != &end; node = node->next) {
            if (taken.size() == kNodes || node->num_owners.fetch_add(1) != 0) {
              errors++;
              return;
            }
            taken.push_back(node);
            if (!takes_all) break;
          }
          if (taken.empty()) continue;
          for (Node* node : taken) node->num_owners.fetch_sub(1);
          if (takes_all) {
            // The first one stays the first: a pop that has seen it before can fall for it.
            for (size_t n = 1; n < taken.size(); n++) {
              taken[n]->next = n > 1 ? taken[n - 1] : &end;
            }
            taken[0]->next = taken.size() > 1 ? taken.back() : &end;
            x[5] = ToGuestAddr(taken[0]);
            put_back.Run(&state);
            if (x[0] == x[4]) continue;
          }
          for (Node* node : taken) {
            x[0] = ToGuestAddr(node);
            push.Run(&state);
          }
        }
      });
    }
    RunThreads(functions);
    ASSERT_EQ(errors, 0u);
    size_t num_nodes = 0;
    for (Node* node = head; node != &end && num_nodes <= kNodes; node = node->next) num_nodes++;
    EXPECT_EQ(num_nodes, kNodes);
  }
}
// The other atomics do not take part in the monitor. On the same address, in all tiers at once,
// still no write is lost.
TEST(Arm64ExclusiveMonitor, ExclusivesAndLseAtomicsCountTogether) {
  constexpr size_t kRounds = 50'000;
  alignas(64) static uint64_t counter;
  counter = 0;
  std::vector<std::unique_ptr<GuestCode>> codes;
  for (Tier tier : kTiers) {
    codes.push_back(std::make_unique<GuestCode>(tier,
                                                std::vector<uint32_t>{
                                                    0xc85f7c20,  // ldxr x0, [x1]
                                                    0x91000400,  // add x0, x0, #1
                                                    0xc8037c20,  // stxr w3, x0, [x1]
                                                    0x35ffffa3,  // cbnz w3, .-12
                                                }));
    codes.push_back(std::make_unique<GuestCode>(
        tier, std::vector<uint32_t>{0xf8280026}));  // ldadd x8, x6, [x1]
  }
  std::vector<std::function<void()>> functions;
  for (const auto& code : codes) {
    functions.push_back([&code] {
      ThreadState state{};
      state.cpu.x[1] = ToGuestAddr(&counter);
      state.cpu.x[8] = 1;
      for (size_t i = 0; i < kRounds; i++) code->Run(&state);
    });
  }
  RunThreads(functions);
  EXPECT_EQ(counter, codes.size() * kRounds);
}

}  // namespace

}  // namespace berberis
