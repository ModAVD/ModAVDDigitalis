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

#include "gtest/gtest.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <iterator>
#include <string>
#include <tuple>
#include <vector>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/heavy_optimizer/arm64/heavy_optimize_region.h"
#include "berberis/interpreter/arm64/interpreter.h"
#include "berberis/runtime_primitives/translation_cache.h"
#include "berberis/test_utils/scoped_exec_region.h"
#include "berberis/test_utils/testing_run_generated_code.h"

#include "address_bounds.h"

namespace berberis {

namespace {

constexpr uint32_t kNumPointers = 6;  // X0-X5
constexpr uint32_t kFirstIndex = 6;   // X6, X7
constexpr uint32_t kOuterCounter = 8;
constexpr uint32_t kInnerCounter = 9;

uint32_t NoFailedTagChecks(GuestAddr) {
  return 0;
}

uint32_t SomeFailedTagChecks(GuestAddr pc) {
  return static_cast<uint32_t>((pc >> 2) * 0x9e3779b1);
}

std::string Describe(const std::vector<uint32_t>& code) {
  std::string d;
  for (uint32_t insn : code) {
    char b[16];
    snprintf(b, sizeof(b), " %08x", insn);
    d += b;
  }
  return d;
}

class Arm64AddressBoundsTest : public ::testing::Test {
 protected:
  uint32_t Rnd() {
    seed_ = seed_ * 6364136223846793005ULL + 1442695040888963407ULL;
    return seed_ >> 33;
  }
  uint64_t Rnd64() { return (static_cast<uint64_t>(Rnd()) << 33) ^ Rnd(); }

  // An instruction that AddressBounds knows, with random operands.
  uint32_t GenInt() {
    static constexpr struct {
      uint32_t opcode;
      uint32_t random_bits;
    } kInsns[] = {
        {0x10000000, 0xe0ffffff},  // adr, adrp
        {0x11000000, 0xc07fffff},  // add, sub imm
        {0x92400000, 0x603f7fff},  // and, orr, eor, ands imm
        {0x92408000, 0x603f7bff},
        {0x12000000, 0x603f3fff},
        {0xd2800000, 0x007fffff},  // movz, movk, movn
        {0xf2800000, 0x007fffff},
        {0x92800000, 0x007fffff},
        {0x52800000, 0x003fffff},
        {0x93400000, 0x003fffff},  // sbfm, bfm, ubfm
        {0xb3400000, 0x003fffff},
        {0xd3400000, 0x003fffff},
        {0x53000000, 0x001f7fff},
        {0x8a000000, 0x60ffffff},  // logical operations
        {0x8b000000, 0x405fffff},  // add, sub
        {0x0b000000, 0x405f7fff},
        {0x8b200000, 0x401fefff},  // add, sub, extended register
        {0x9a800000, 0x401ff7ff},  // csel, csinc, csinv, csneg
        {0x9b000000, 0x001fffff},  // madd, msub
        {0x9b200000, 0x009fffff},  // smaddl, umaddl, ...
        {0x9ac02000, 0x001f0fff},  // lslv, ...
    };
    const auto& insn = kInsns[Rnd() % std::size(kInsns)];
    const uint32_t bits = Rnd() ^ (Rnd() << 16);
    return insn.opcode | (bits & insn.random_bits);
  }

  // Runs the instructions in the interpreter and compares every register with what is said about
  // it. Returns how many instructions had a result with a bound.
  int CheckBounds(const std::vector<uint32_t>& code, ThreadState* state) {
    int num_known = 0;
    state->cpu.insn_addr = ToGuestAddr(code.data());
    Arena arena;
    AddressBounds::LoopHeads loop_heads;
    AddressBounds bounds(&arena, state->cpu.insn_addr, NoFailedTagChecks, &loop_heads);
    for (uint32_t insn : code) {
      const GuestAddr pc = state->cpu.insn_addr;
      bounds.StartInsn(pc, insn, /*follows_previous=*/true);
      InterpretInsn(state);
      EXPECT_EQ(state->cpu.insn_addr, pc + 4) << Describe(code);
      bounds.SetReg(insn & 31);
      for (uint32_t reg = 0; reg <= AddressBounds::kSp; reg++) {
        const auto bits = bounds.registers()[reg].bits;
        // Register 31 may also be XZR, which has no bounds.
        if (bits > AddressBounds::kMaxBits || (reg == AddressBounds::kSp && (insn & 31) == 31)) {
          continue;
        }
        num_known += reg == (insn & 31);
        const auto value =
            static_cast<int64_t>(reg == AddressBounds::kSp ? state->cpu.sp : state->cpu.x[reg]);
        // Immediates below 2^12 are not counted. What makes the value larger may do so with them.
        const int64_t limit =
            (int64_t{1} << bits) +
            (code.size() * 0x1000 << std::max(bits - AddressBounds::kCheckedBits, 0));
        EXPECT_LT(value, limit) << "reg " << reg << Describe(code);
        EXPECT_GE(value, bits < 32 ? 0 : -limit) << "reg " << reg << Describe(code);
      }
      if ((insn & 31) == 31 || HasFailure()) {
        break;
      }
    }
    return num_known;
  }

  uint64_t seed_ = 0x5eed;
};

TEST_F(Arm64AddressBoundsTest, IndexedAccessReusesCheckedBase) {
  using Access = AddressBounds::IndexedAccess;
  constexpr GuestAddr kStart = 0x1000;
  constexpr uint32_t kIndexed = 0xf8627823;  // ldr x3, [x1, x2, lsl #3]
  Arena arena;
  AddressBounds::LoopHeads heads;
  AddressBounds bounds(&arena, kStart, NoFailedTagChecks, &heads);
  bounds.StartInsn(kStart, 0xf9400001, true);  // ldr x1, [x0]
  bounds.SetReg(1);
  bounds.StartInsn(kStart + 4, kIndexed, true);
  EXPECT_EQ(bounds.PrepareIndexedAccess(false, 3), Access::kCheckBase);
  EXPECT_EQ(bounds.entry_regs(), 1u << 2);
  bounds.SetReg(3);
  bounds.StartInsn(kStart + 8, kIndexed, true);
  EXPECT_EQ(bounds.PrepareIndexedAccess(false, 3), Access::kDirect);
  bounds.SetReg(3);
  bounds.StartInsn(kStart + 12, 0xf9400002, true);  // ldr x2, [x0]
  bounds.SetReg(2);
  bounds.StartInsn(kStart + 16, kIndexed, true);
  EXPECT_EQ(bounds.PrepareIndexedAccess(false, 3), Access::kMaskSum);
}

TEST_F(Arm64AddressBoundsTest, IndexedLoopTailUsesMaskForReloadedPointer) {
  using Access = AddressBounds::IndexedAccess;
  constexpr GuestAddr kStart = 0x1000;
  constexpr uint32_t kLoad = 0xf9400001;     // ldr x1, [x0]
  constexpr uint32_t kIndexed = 0xf8627823;  // ldr x3, [x1, x2, lsl #3]
  constexpr uint32_t kAdd = 0x8b030084;      // add x4, x4, x3
  constexpr uint32_t kBack = 0x54ffffa1;     // b.ne to kStart
  auto check = [&](uint32_t load, uint32_t next, uint32_t branch, size_t words,
                   Access expected) {
    const uint32_t code[] = {load, kIndexed, next, branch};
    Arena arena;
    AddressBounds::LoopHeads heads;
    AddressBounds bounds(&arena, kStart, NoFailedTagChecks, &heads, {code, words});
    bounds.StartInsn(kStart, load, true);
    bounds.SetReg(1);
    bounds.StartInsn(kStart + 4, kIndexed, true);
    EXPECT_EQ(bounds.PrepareIndexedAccess(false, 3), expected);
    EXPECT_EQ(bounds.entry_regs(), expected == Access::kCheckBase ? 1u << 2 : 0u);
    if (expected == Access::kMaskSum) {
      EXPECT_EQ(bounds.registers()[1].bits, AddressBounds::kUnknown);
    }
  };
  check(kLoad, kAdd, kBack, 4, Access::kMaskSum);
  check(0xf8657801, kAdd, 0xb5ffffa4, 4, Access::kMaskSum);  // register offset, CBNZ
  check(kLoad, kIndexed, kBack, 4, Access::kCheckBase);     // a second use
  check(kLoad, kAdd, 0x54ffffc1, 4, Access::kCheckBase);    // load outside loop
  check(kLoad, kAdd, 0x54ffff81, 4, Access::kCheckBase);    // target before snapshot
  check(kLoad, kAdd, kBack, 3, Access::kCheckBase);         // truncated snapshot
}

TEST_F(Arm64AddressBoundsTest, IndexedAccessKeepsFailedCheckMasked) {
  Arena arena;
  AddressBounds::LoopHeads heads;
  auto failed = [](GuestAddr pc) { return pc == 0x1004 ? 1u << 1 : 0u; };
  AddressBounds bounds(&arena, 0x1000, failed, &heads);
  bounds.StartInsn(0x1000, 0xf9400001, true);  // ldr x1, [x0]
  bounds.SetReg(1);
  bounds.StartInsn(0x1004, 0xf862d823, true);  // ldr x3, [x1, w2, sxtw #3]
  EXPECT_EQ(bounds.PrepareIndexedAccess(true, 3), AddressBounds::IndexedAccess::kMaskSum);
  bounds.SetReg(3);
  bounds.StartInsn(0x1008, 0xf8627824, true);  // ldr x4, [x1, x2, lsl #3]
  EXPECT_EQ(bounds.PrepareIndexedAccess(false, 3), AddressBounds::IndexedAccess::kMaskSum);
  EXPECT_EQ(bounds.entry_regs(), 0u);
}

TEST_F(Arm64AddressBoundsTest, UpdatingAnEarlierLoopHeadPreservesItsSuccessor) {
  Arena arena;
  constexpr GuestAddr kStart = 0x1000;
  constexpr uint32_t kLoad = 0xf9400001;  // ldr x1, [x0]
  for (int index : {0, 1, 30, 31, 32, 33, 62, 63, 64}) {
    SCOPED_TRACE(index);
    AddressBounds::LoopHeads heads;
    AddressBounds bounds(&arena, kStart, NoFailedTagChecks, &heads);
    for (int i = 0; i <= index + 2; ++i) {
      bounds.StartInsn(kStart + 4 * i, kLoad, true);
    }
    bounds.MaskBase();
    ASSERT_EQ(bounds.registers()[0].bits, AddressBounds::kTagged);
    const GuestAddr first = kStart + 4 * index;
    bounds.Jump(first);
    bounds.Jump(first + 4);
    // Join widens a tagged value to unknown. Both targets originally had
    // a checked X0, so each back edge must create its own changed head.
    for (GuestAddr target : {first, first + 4}) {
      const auto it = heads.map.find(target);
      ASSERT_NE(it, heads.map.end());
      EXPECT_EQ(it->second.registers[0].bits, AddressBounds::kUnknown);
    }
  }
}

TEST_F(Arm64AddressBoundsTest, SkippedAndUnreachableRowsHaveDistinctBackEdges) {
  Arena arena;
  constexpr GuestAddr kStart = 0x1000;
  constexpr uint32_t kLoad = 0xf9400001;  // ldr x1, [x0]
  AddressBounds::LoopHeads heads;
  AddressBounds bounds(&arena, kStart, NoFailedTagChecks, &heads);
  bounds.StartInsn(kStart, kLoad, true);
  bounds.SkipInsn();
  bounds.StartInsn(kStart + 8, kLoad, false);
  bounds.StartInsn(kStart + 12, kLoad, true);
  bounds.StartInsn(kStart + 16, kLoad, true);
  bounds.MaskBase();
  bounds.Jump(kStart + 4);
  EXPECT_EQ(heads.map.count(kStart + 4), 0u);
  bounds.Jump(kStart + 8);
  bounds.Jump(kStart + 12);
  EXPECT_EQ(heads.map.count(kStart + 8), 1u);
  EXPECT_EQ(heads.map.count(kStart + 12), 1u);
}

// Random integer instructions.
TEST_F(Arm64AddressBoundsTest, ResultsAreInBounds) {
  int num_known = 0;
  for (int i = 0; i < 20000 && !HasFailure(); i++) {
    std::vector<uint32_t> code(8);
    for (auto& insn : code) {
      insn = GenInt();
    }
    ThreadState state{};
    for (auto& x : state.cpu.x) {
      x = Rnd64() >> (16 + Rnd() % 48);
    }
    state.cpu.sp = Rnd64() >> 17;
    num_known += CheckBounds(code, &state);
  }
  EXPECT_GT(num_known, 80000);
}

// Adding a small number can carry into the bit above the bound. A bitwise operation can then set all
// bits below that one, so that the next carry goes one bit further.
TEST_F(Arm64AddressBoundsTest, BitwiseOperationsAfterCarry) {
  // With X0 and X1.
  static constexpr struct {
    uint32_t opcode;
    uint32_t random_bits;
  } kInsns[] = {
      {0x92748c00, 0x60000021},  // and, orr, eor, ands with 0x0000fffffffff000
      {0x92507c00, 0x60000021},  // with 0xffff00000000ffff
      {0x9274cc00, 0x60000021},  // with 0xfffffffffffff000
      {0xf2dfffe0, 0x00000001},  // movk 0xffff, lsl 32
      {0xb3748c00, 0x00000021},  // bfi, 36 bits from bit 12
      {0x8a000000, 0x60210021},  // logical operations
      {0x8b000000, 0x40010021},  // add, sub
  };
  int num_known = 0;
  for (int i = 0; i < 5000 && !HasFailure(); i++) {
    std::vector<uint32_t> code(48);
    for (auto& insn : code) {
      const auto& random = kInsns[Rnd() % std::size(kInsns)];
      insn = Rnd() % 2 ? 0x913ffc00 | (Rnd() & 0x40000021)  // add, sub 4095
                       : random.opcode | (Rnd() & random.random_bits);
    }
    ThreadState state{};
    state.cpu.x[0] = Rnd64() >> 16;
    state.cpu.x[1] = Rnd64() >> 16;
    num_known += CheckBounds(code, &state);
  }
  EXPECT_GT(num_known, 150000);
}

// Random regions with loops that load, compute, tag and untag pointers. Every
// 8 bytes of the memory they walk through are a pointer to the middle of it.
class Arm64HeavyTagCheckFuzz : public Arm64AddressBoundsTest {
 protected:
  static constexpr size_t kNumSlots = 8192;

  uint64_t RandomPointer() {
    const uint64_t tag = Rnd() % num_tagged_ == 0 ? uint64_t{Rnd()} << 56 : 0;
    return ToGuestAddr(&memory_[kNumSlots / 2 + Rnd() % 256]) | tag;
  }

  uint32_t Pointer() { return Rnd() % kNumPointers; }
  uint32_t Index() { return kFirstIndex + Rnd() % 2; }

  uint32_t GenInsn() {
    const uint32_t rt = Pointer(), rn = Pointer() << 5, rm = Pointer() << 16;
    const uint32_t index = Index() << 16;
    const uint32_t cond = (Rnd() % 14) << 12;
    switch (Rnd() % 27) {
      case 0:
        return 0xaa0003e0 | rm | rt;  // mov
      case 1:
      case 2:
        return 0x91000000 | ((Rnd() % 8) << 13) | rn | rt;  // add imm
      case 3:
        return 0xd1000000 | ((Rnd() % 8) << 13) | rn | rt;  // sub imm
      case 4:
        return 0x8b000c00 | index | rn | rt;  // add, lsl #3
      case 5:
        return 0x8b204c00 | index | rn | rt;  // add, uxtw #3
      case 6:
        return 0x9a800000 | rm | cond | rn | rt;  // csel
      case 7:
        return 0xb2480000 | rn | rt;  // orr, 1 << 56
      case 8:
        return 0x9240dc00 | rn | rt;  // and, 2^56 - 1
      case 9:
        return 0xd340bc00 | rn | rt;  // ubfx, 48 bits
      case 10:
        return 0xeb00001f | rm | rn;  // cmp
      case 11:
        return 0x12000c00 | (Index() << 5) | Index();  // and, 15
      case 12:
      case 13:
      case 14:
        return 0xf9400000 | ((Rnd() % 8) << 10) | rn | rt;  // ldr
      case 15:
        return 0xf9000000 | ((Rnd() % 8) << 10) | rn | rt;  // str
      case 16:
        return 0xf8607800 | index | rn | rt;  // ldr, lsl #3
      case 17:
        return 0xf8205800 | index | rn | rt;  // str, uxtw #3
      case 18: {  // ldr, post-index or pre-index
        const uint32_t base = (rt + 1) % kNumPointers;
        return 0xf8408400 | ((Rnd() % 2) << 11) | (base << 5) | rt;
      }
      case 19:
        return 0xf8008400 | ((Rnd() % 2) << 11) | (((rt + 1) % kNumPointers) << 5) | rt;  // str
      case 20: {  // ldp, post-index
        const uint32_t rt2 = (rt + 1) % kNumPointers, base = (rt + 2) % kNumPointers;
        return 0xa8c10000 | (rt2 << 10) | (base << 5) | rt;
      }
      case 21:
        return 0x3dc00000 | rn | rt;  // ldr q
      case 22:
        return 0x4c9f7000 | (1 << 22) | rn | rt;  // ld1, post-index
      case 23:
        return 0xc8dffc00 | rn | rt;  // ldar
      case 24:
        return 0xc89ffc00 | rn | rt;  // stlr
      case 25:
        return 0xc85f7c00 | rn | rt;  // ldxr
      default:
        return 0x39400000 | rn | Index();  // ldrb
    }
  }

  // Two nested loops, with branches out of the inner one and around in it.
  std::vector<uint32_t> GenRegion() {
    std::vector<uint32_t> code;
    auto generate = [&](int max) {
      for (int i = Rnd() % (max + 1); i > 0; i--) {
        if (Rnd() % 8 == 0 && i > 1) {
          code.push_back(0x54000000 | ((1 + Rnd() % (i - 1)) << 5) | (Rnd() % 14));  // b.cond
        } else {
          code.push_back(GenInsn());
        }
      }
    };
    auto generate_loop_end = [&](uint32_t counter, size_t head) {
      code.push_back(0x51000400 | (counter << 5) | counter);  // sub, 1
      code.push_back(0x35000000 | counter |
                     (((head - code.size()) & 0x7ffff) << 5));  // cbnz
    };
    generate(6);
    const size_t outer = code.size();
    code.push_back(0x52800040 | kInnerCounter);  // mov, 2
    generate(4);
    const size_t inner = code.size();
    generate(8);
    generate_loop_end(kInnerCounter, inner);
    generate(4);
    generate_loop_end(kOuterCounter, outer);
    generate(4);
    code.push_back(GenInsn());
    return code;
  }

  // The same with parts that some branch goes around. They end in a jump behind the region or back
  // into it, so that only the next target of a branch is reached after them.
  std::vector<uint32_t> GenRegionWithGaps() {
    std::vector<uint32_t> code;
    const size_t num_parts = 3 + Rnd() % 4;
    std::vector<size_t> starts;
    std::vector<std::pair<size_t, size_t>> branches;  // Instruction and part.
    code.push_back(0x52800000 | ((1 + Rnd() % 2) << 5) | kInnerCounter);  // mov
    for (size_t part = 0; part < num_parts; part++) {
      starts.push_back(code.size());
      for (int i = Rnd() % 6; i > 0; i--) {
        code.push_back(GenInsn());
      }
      if (part + 1 < num_parts) {
        for (int i = 1 + Rnd() % 2; i > 0; i--) {
          branches.push_back({code.size(), part + 1 + Rnd() % (num_parts - part - 1)});
          code.push_back(0x54000000 | (Rnd() % 14));  // b.cond
          code.push_back(GenInsn());
        }
      }
      if (part != 0 && Rnd() % 3 == 0) {
        // Back to any part, also one that the region leaves out, a few times.
        code.push_back(0x34000060 | kInnerCounter);                         // cbz, 12
        code.push_back(0x51000400 | (kInnerCounter << 5) | kInnerCounter);  // sub, 1
        branches.push_back({code.size(), Rnd() % (part + 1)});
        code.push_back(0x14000000);  // b
      }
      if (Rnd() % 4 != 0) {
        branches.push_back({code.size(), num_parts});
        code.push_back(0x14000000);  // b
      }
    }
    starts.push_back(code.size());
    code.push_back(GenInsn());
    for (auto [insn, part] : branches) {
      const uint32_t offset = static_cast<uint32_t>(starts[part] - insn);
      code[insn] |= code[insn] == 0x14000000 ? offset & 0x3ffffff : (offset & 0x7ffff) << 5;
    }
    return code;
  }

  void Interpret(GuestAddr end) {
    for (int i = 0; i < 2000 && state_.cpu.insn_addr != end; i++) {
      InterpretInsn(&state_);
    }
    ASSERT_EQ(state_.cpu.insn_addr, end);
  }

  // Returns whether a tag check left the region.
  bool RunOne(const std::vector<uint32_t>& code,
              uint32_t (*get_failed_tag_checks)(GuestAddr),
              bool (*has_run)(GuestAddr) = nullptr) {
    const GuestAddr start = ToGuestAddr(code.data());
    const GuestAddr end = start + code.size() * 4;
    MachineCode machine_code;
    auto [stop, success, num_insns] = HeavyOptimizeRegion(
        start,
        &machine_code,
        {.end_pc = end, .get_failed_tag_checks = get_failed_tag_checks, .has_run = has_run});
    EXPECT_TRUE(success);
    if (!has_run) {
      EXPECT_EQ(stop, end);
    }
    num_skipped_insns_ += (stop - start) / 4 - num_insns;
    TranslationCache::GetInstance()->InvalidateGuestRange(start, end + 4);
    ScopedExecRegion exec(&machine_code);

    std::vector<uint64_t> seed_memory(kNumSlots);
    for (auto& slot : seed_memory) {
      slot = RandomPointer();
    }
    ThreadState seed_state{};
    for (uint32_t reg = 0; reg < std::size(seed_state.cpu.x); reg++) {
      seed_state.cpu.x[reg] = reg < kNumPointers ? RandomPointer() : Rnd() % 16;
    }
    for (auto& v : seed_state.cpu.v) {
      v = static_cast<__uint128_t>(Rnd64()) << 64 | Rnd64();
    }
    seed_state.cpu.x[kOuterCounter] = 1 + Rnd() % 3;
    seed_state.cpu.insn_addr = start;

    memory_ = seed_memory;
    state_.cpu = seed_state.cpu;
    TestingRunGeneratedCode(&state_, exec.get(), end);
    const bool is_failed = state_.cpu.insn_addr != end;
    Interpret(end);
    const CPUState heavy = state_.cpu;
    const std::vector<uint64_t> heavy_memory = memory_;

    memory_ = seed_memory;
    state_.cpu = seed_state.cpu;
    Interpret(end);
    for (uint32_t reg = 0; reg < std::size(heavy.x); reg++) {
      EXPECT_EQ(heavy.x[reg], state_.cpu.x[reg]) << "x" << reg << Describe(code);
    }
    EXPECT_EQ(heavy.flags & kFlagsNZCVMask, state_.cpu.flags & kFlagsNZCVMask) << Describe(code);
    EXPECT_EQ(memcmp(heavy.v, state_.cpu.v, sizeof(heavy.v)), 0) << Describe(code);
    EXPECT_EQ(heavy_memory, memory_) << Describe(code);
    return is_failed;
  }

  std::vector<uint64_t> memory_ = std::vector<uint64_t>(kNumSlots);
  ThreadState state_{};
  size_t num_skipped_insns_ = 0;
  // One pointer in this many has a tag.
  uint32_t num_tagged_ = 1;
};

TEST_F(Arm64HeavyTagCheckFuzz, ReloadedIndexedBase) {
  const std::vector<uint32_t> code = {
      0xf9400001,  // ldr x1, [x0]
      0xf8667822,  // ldr x2, [x1, x6, lsl #3]
      0xf8265823,  // str x3, [x1, w6, uxtw #3]
      0xf866d821,  // ldr x1, [x1, w6, sxtw #3]
  };
  for (int i = 0; i < 64; ++i) {
    num_tagged_ = i % 2 ? 2 : 1 << 20;
    RunOne(code, NoFailedTagChecks);
    RunOne(code, [](GuestAddr) { return 1u << 1; });
  }
}

TEST_F(Arm64HeavyTagCheckFuzz, SameResultAsInterpreter) {
  int num_failed = 0, num_passed = 0;
  for (int i = 0; i < 6000 && !HasFailure(); i++) {
    num_tagged_ = i % 4 == 0 ? 8 : i % 4 == 1 ? 64 : 1 << 20;
    const bool is_failed =
        RunOne(GenRegion(), i % 3 == 0 ? SomeFailedTagChecks : NoFailedTagChecks);
    (is_failed ? num_failed : num_passed)++;
  }
  EXPECT_GT(num_failed, 1000);
  EXPECT_GT(num_passed, 1000);
}

// Regions that leave out instructions. For some of them, not every target has run.
TEST_F(Arm64HeavyTagCheckFuzz, SameResultWithSkippedInsns) {
  static constexpr bool (*kHasRun[])(GuestAddr) = {
      [](GuestAddr) { return true; },
      [](GuestAddr pc) { return ((pc >> 2) * 0x9e3779b1 >> 16) % 2 == 0; },
  };
  for (int i = 0; i < 12000 && !HasFailure(); i++) {
    num_tagged_ = i % 4 == 0 ? 8 : i % 4 == 1 ? 64 : 1 << 20;
    RunOne(GenRegionWithGaps(),
           i % 3 == 0 ? SomeFailedTagChecks : NoFailedTagChecks,
           kHasRun[i % 5 == 0]);
  }
  EXPECT_GT(num_skipped_insns_, 10000u);
}

// SHA256H2 needs the state that SHA256H overwrites, and looks for a copy in the instructions
// before. Those that are not part of the region have not run.
TEST_F(Arm64HeavyTagCheckFuzz, NoVectorMoveInSkippedInsns) {
  const std::vector<uint32_t> code{
      0xb5000080,  // cbnz x0, 16
      0xd503201f,  // nop
      0x14000005,  // b 20
      0x4ea01c02,  // mov v2.16b, v0.16b  (skipped)
      0x5e034020,  // sha256h q0, q1, v3.4s
      0x5e035041,  // sha256h2 q1, q2, v3.4s
      0xd503201f,  // nop
      0xd503201f,  // nop
  };
  num_tagged_ = 1 << 20;
  for (int i = 0; i < 20; i++) {
    RunOne(code, NoFailedTagChecks, [](GuestAddr) { return true; });
  }
  EXPECT_EQ(num_skipped_insns_, 20u);
}

// A loop through such a part ends for a signal.
TEST(Arm64HeavySkippedInsnsTest, LoopChecksSignals) {
  static const uint32_t code[] = {
      0xb5000061,  // cbnz x1, 12
      0x14000004,  // b 16
      0,           // (skipped)
      0xd1000421,  // sub x1, x1, 1
      0x17fffffc,  // b -16
  };
  const GuestAddr start = ToGuestAddr(code);
  const GuestAddr end = start + sizeof(code);
  MachineCode machine_code;
  bool has_backedge = false;
  auto [stop, success, num_insns] =
      HeavyOptimizeRegion(start,
                          &machine_code,
                          {.end_pc = end, .has_run = [](GuestAddr) { return true; }},
                          &has_backedge);
  ASSERT_TRUE(success);
  ASSERT_TRUE(has_backedge);
  ASSERT_EQ(num_insns, 4u);
  ScopedExecRegion exec(&machine_code);
  for (bool is_pending : {false, true}) {
    ThreadState state{};
    state.cpu.insn_addr = start;
    state.cpu.x[1] = 3;
    state.pending_signals_status.store(is_pending ? kPendingSignalsPresent
                                                  : kPendingSignalsEnabled);
    TestingRunGeneratedCode(&state, exec.get(), end);
    EXPECT_EQ(state.cpu.insn_addr, is_pending ? start : end);
    EXPECT_EQ(state.cpu.x[1], is_pending ? 2u : 0u);
  }
}

// A region goes on at the next target of its branches, behind instructions that are not part of it.
TEST(Arm64HeavySkippedInsnsTest, GoesOnAtForwardTargetThatHasRun) {
  constexpr uint32_t kRet = 0xd65f03c0;
  constexpr uint32_t kUdf = 0;
  uint32_t code[] = {
      0xb4000080,  // cbz x0, 16
      0x91000421,  // add x1, x1, 1
      kRet,
      kUdf,
      0x91000442,  // add x2, x2, 1
      kRet,
      kUdf,
  };
  const GuestAddr start = ToGuestAddr(code);
  auto optimize = [&](bool (*has_run)(GuestAddr)) {
    MachineCode machine_code;
    return HeavyOptimizeRegion(
        start, &machine_code, {.end_pc = start + sizeof(code), .has_run = has_run});
  };
  const std::tuple whole{start + 24, true, size_t{5}};
  const std::tuple first_part{start + 12, true, size_t{3}};
  EXPECT_EQ(optimize([](GuestAddr) { return true; }), whole);
  EXPECT_EQ(optimize([](GuestAddr) { return false; }), first_part);
  EXPECT_EQ(optimize(nullptr), first_part);
  // An instruction that cannot be translated there does not cost the first part.
  code[4] = kUdf;
  EXPECT_EQ(optimize([](GuestAddr) { return true; }), first_part);
  // Nor does one that asks for a longer region.
  code[4] = 0x1f020c20;  // fmadd s0, s1, s2, s3
  MachineCode machine_code;
  auto result = HeavyOptimizeRegion(start,
                                    &machine_code,
                                    {.end_pc = start + sizeof(code),
                                     .min_number_of_instructions_with_fma_single = 20,
                                     .has_run = [](GuestAddr) { return true; }});
  EXPECT_EQ(result, first_part);
}

// ISB ends the region for good: what it falls through to is looked up again. Going on at a later
// target would run that right after ISB instead.
TEST(Arm64HeavySkippedInsnsTest, EndsAtIsb) {
  static const uint32_t code[] = {
      0xb4000080,  // cbz x0, 16
      0xd5033fdf,  // isb
      0x91000421,  // add x1, x1, 1
      0xd65f03c0,  // ret
      0x91000442,  // add x2, x2, 1
      0xd65f03c0,  // ret
  };
  const GuestAddr start = ToGuestAddr(code);
  MachineCode machine_code;
  EXPECT_EQ(
      HeavyOptimizeRegion(start,
                          &machine_code,
                          {.end_pc = start + sizeof(code), .has_run = [](GuestAddr) { return true; }}),
      (std::tuple{start + 8, true, size_t{2}}));
  ScopedExecRegion exec(&machine_code);
  for (uint64_t x0 : {0, 1}) {
    const GuestAddr next = start + (x0 ? 8 : 16);
    ThreadState state{};
    state.cpu.insn_addr = start;
    state.cpu.x[0] = x0;
    TestingRunGeneratedCode(&state, exec.get(), next);
    EXPECT_EQ(state.cpu.insn_addr, next);
    EXPECT_EQ(state.cpu.x[2], 0u);
  }
}

// Neither end_pc nor the largest size is exceeded.
TEST(Arm64HeavySkippedInsnsTest, StaysInRange) {
  constexpr uint32_t kRet = 0xd65f03c0;
  for (size_t distance : {199, 200}) {
    std::vector<uint32_t> code(distance + 1, kRet);
    code[0] = 0xb4000000 | (distance << 5);  // cbz x0
    const GuestAddr start = ToGuestAddr(code.data());
    for (size_t end : {distance, distance + 1}) {
      MachineCode machine_code;
      auto [stop, success, num_insns] =
          HeavyOptimizeRegion(start,
                              &machine_code,
                              {.end_pc = start + end * 4,
                               .has_run = [](GuestAddr) { return true; }});
      EXPECT_TRUE(success);
      EXPECT_EQ(num_insns, distance == 199 && end == 200 ? 3u : 2u);
    }
  }
}
}  // namespace

}  // namespace berberis
