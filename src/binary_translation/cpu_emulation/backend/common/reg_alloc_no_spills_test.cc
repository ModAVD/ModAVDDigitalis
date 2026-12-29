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

#include "gtest/gtest.h"

#include <algorithm>
#include <random>
#include <string>
#include <vector>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/base/logging.h"

#include "reg_alloc_internal.h"

namespace berberis::x86_64 {
namespace {

struct Operand {
  MachineReg reg;
  MachineRegKind kind;
};

class TestInsn : public berberis::MachineInsn {
 public:
  TestInsn(const std::vector<Operand>& operands, MachineInsnKind kind)
      : berberis::MachineInsn(kMachineOpUndefined, operands.size(), kinds_, regs_, kind) {
    for (size_t i = 0; i < operands.size(); ++i) {
      regs_[i] = operands[i].reg;
      kinds_[i] = operands[i].kind;
    }
  }

  std::string GetDebugString() const override { return "TEST"; }
  void Emit(CodeEmitter* /*as*/) const override { FATAL("not implemented"); }

 private:
  berberis::MachineInsn* Clone(Arena* /*arena*/) const override { FATAL("not implemented"); }
  MachineInsnList Lower(Arena* /*arena*/) const override { FATAL("not implemented"); }

  MachineReg regs_[4];
  MachineRegKind kinds_[4];
};

class RegAllocNoSpillsTest : public ::testing::Test {
 protected:
  static MachineReg VReg(int index) { return MachineReg::CreateVRegFromIndex(index); }

  static Operand Use(int vreg, const MachineRegClass* reg_class = &kGeneralReg64) {
    return {VReg(vreg), {reg_class, MachineRegKind::kUse}};
  }
  static Operand Def(int vreg, const MachineRegClass* reg_class = &kGeneralReg64) {
    return {VReg(vreg), {reg_class, MachineRegKind::kDef}};
  }

  static MachineBasicBlock* AddBasicBlock(berberis::MachineIR* ir,
                                          const std::vector<int>& live_in,
                                          const std::vector<std::vector<Operand>>& insns,
                                          const std::vector<int>& live_out) {
    auto* bb = ir->NewBasicBlock();
    ir->bb_list().push_back(bb);
    for (int vreg : live_in) {
      bb->live_in().push_back(VReg(vreg));
    }
    for (const auto& operands : insns) {
      AddInsn(ir, bb, operands, kMachineInsnDefault);
    }
    for (int vreg : live_out) {
      bb->live_out().push_back(VReg(vreg));
    }
    return bb;
  }

  static void AddInsn(berberis::MachineIR* ir,
                      MachineBasicBlock* bb,
                      const std::vector<Operand>& operands,
                      MachineInsnKind kind) {
    bb->insn_list().push_back(NewInArena<TestInsn>(ir->arena(), operands, kind));
  }

  static void AddCopy(berberis::MachineIR* ir, MachineBasicBlock* bb, Operand dst, Operand src) {
    AddInsn(ir, bb, {dst, src}, kMachineInsnCopy);
  }

  static std::vector<int> GetRegs(const berberis::MachineIR& ir) {
    std::vector<int> regs;
    for (const auto* bb : ir.bb_list()) {
      for (const auto* insn : bb->insn_list()) {
        for (int i = 0; i < insn->NumRegOperands(); ++i) {
          regs.push_back(insn->RegAt(i).reg());
        }
      }
    }
    return regs;
  }

  // Runs both allocators on the same machine IR. Returns whether the one without spills was able to
  // handle it.
  template <typename Build>
  static bool CheckSameResult(Build build) {
    Arena arena;
    berberis::MachineIR ir(&arena, kNumVReg, 0);
    build(&ir);
    const std::vector<int> before = GetRegs(ir);
    if (!AllocRegsWithoutSpills(&ir)) {
      EXPECT_EQ(GetRegs(ir), before);
      return false;
    }
    berberis::MachineIR expected_ir(&arena, kNumVReg, 0);
    build(&expected_ir);
    AllocRegsWithSpills(&expected_ir);
    EXPECT_EQ(GetRegs(ir), GetRegs(expected_ir));
    EXPECT_EQ(expected_ir.FrameSize(), 0u);
    return true;
  }

  static constexpr int kNumVReg = 64;
};

TEST_F(RegAllocNoSpillsTest, ShortRangesAtWordBoundaries) {
  for (int padding : {0, 28, 29, 30, 31, 32, 61, 62, 63, 64}) {
    EXPECT_TRUE(CheckSameResult([padding](berberis::MachineIR* ir) {
      std::vector<std::vector<Operand>> insns(padding);
      insns.push_back({Def(0)});
      insns.push_back({Def(1)});
      insns.push_back({Use(0), Use(1), Def(2)});
      insns.push_back({Use(1), Use(2)});
      AddBasicBlock(ir, {}, insns, {});
    }));
  }
}

TEST_F(RegAllocNoSpillsTest, CoalescesAcrossBasicBlocks) {
  EXPECT_TRUE(CheckSameResult([](berberis::MachineIR* ir) {
    auto* bb1 = AddBasicBlock(ir, {}, {{Def(0)}, {Def(1)}}, {});
    AddCopy(ir, bb1, Def(2), Use(0));
    AddCopy(ir, bb1, Def(3), Use(1));
    bb1->live_out() = {{VReg(2), VReg(3)}, ir->arena()};
    auto* bb2 = AddBasicBlock(ir, {2, 3}, {{Use(3), Use(2)}, {Def(4), Use(2)}}, {});
    AddCopy(ir, bb2, Def(2), Use(4));
    bb2->live_out() = {{VReg(2)}, ir->arena()};
    AddBasicBlock(ir, {2}, {{Use(2)}}, {});
  }));
}

TEST_F(RegAllocNoSpillsTest, SparseVRegsCanMergeIntoFirstLifetime) {
  // Use a high virtual register first and leave holes. The first
  // constructed lifetime can later merge with lower register numbers.
  EXPECT_TRUE(CheckSameResult([](berberis::MachineIR* ir) {
    auto* bb = AddBasicBlock(ir, {}, {{Def(kNumVReg - 1)}}, {});
    AddCopy(ir, bb, Def(0), Use(kNumVReg - 1));
    AddCopy(ir, bb, Def(31), Use(0));
    AddInsn(ir, bb, {Use(31)}, kMachineInsnDefault);
  }));
}

TEST_F(RegAllocNoSpillsTest, MergesThroughTheLastCopyLink) {
  // Each new merge appends more links while processing the current tail.
  // Keep another value live so register assignment order is observable.
  EXPECT_TRUE(CheckSameResult([](berberis::MachineIR* ir) {
    auto* bb = AddBasicBlock(ir, {}, {{Def(0)}, {Def(1)}}, {});
    for (int i = 2; i < kNumVReg; ++i) {
      AddCopy(ir, bb, Def(i), Use(i - 1));
    }
    AddInsn(ir, bb, {Use(0), Use(kNumVReg - 1)}, kMachineInsnDefault);
  }));
}

TEST_F(RegAllocNoSpillsTest, CopyToItself) {
  EXPECT_TRUE(CheckSameResult([](berberis::MachineIR* ir) {
    auto* bb = AddBasicBlock(ir, {}, {{Def(0)}}, {});
    AddCopy(ir, bb, Def(0), Use(0));
    AddCopy(ir, bb, Def(1), Use(0));
    AddInsn(ir, bb, {Use(0), Use(1)}, kMachineInsnDefault);
  }));
}

TEST_F(RegAllocNoSpillsTest, LeavesSpillsToTheOtherAllocator) {
  EXPECT_FALSE(CheckSameResult([](berberis::MachineIR* ir) {
    std::vector<std::vector<Operand>> insns;
    for (int i = 0; i <= kGeneralReg64.NumRegs(); ++i) {
      insns.push_back({Def(i)});
    }
    for (int i = 0; i <= kGeneralReg64.NumRegs(); ++i) {
      insns.push_back({Use(i)});
    }
    AddBasicBlock(ir, {}, insns, {});
  }));
}

TEST_F(RegAllocNoSpillsTest, UnusedLiveIn) {
  EXPECT_TRUE(CheckSameResult([](berberis::MachineIR* ir) {
    AddBasicBlock(ir, {}, {{Def(0)}, {Def(1)}}, {0, 1});
    AddBasicBlock(ir, {0, 1}, {{Use(1)}, {Def(2), Use(1)}, {Use(2)}}, {});
  }));
}

TEST_F(RegAllocNoSpillsTest, LiveInOverwrittenBeforeUse) {
  EXPECT_FALSE(CheckSameResult([](berberis::MachineIR* ir) {
    AddBasicBlock(ir, {}, {{Def(0)}}, {0});
    AddBasicBlock(ir, {0}, {{Def(1)}, {Def(0), Use(1)}, {Use(0)}}, {});
  }));
}

TEST_F(RegAllocNoSpillsTest, UnusedLiveInMergedWithUsedOne) {
  EXPECT_FALSE(CheckSameResult([](berberis::MachineIR* ir) {
    auto* bb = AddBasicBlock(ir, {}, {{Def(0)}}, {});
    AddCopy(ir, bb, Def(1), Use(0));
    AddInsn(ir, bb, {Use(1)}, kMachineInsnDefault);
    AddBasicBlock(ir, {0, 1}, {{Use(1)}}, {});
  }));
}

// Random machine IR, not necessarily one that makes sense.
void BuildRandomIR(berberis::MachineIR* ir,
                   std::minstd_rand rng,
                   int num_vreg,
                   void (*add_insn)(berberis::MachineIR*,
                                    MachineBasicBlock*,
                                    const std::vector<Operand>&,
                                    MachineInsnKind)) {
  static constexpr const MachineRegClass* kGRegClasses[] = {
      &kGeneralReg64, &kGeneralReg64, &kGeneralReg32, &kGeneralReg32, &kRAX};
  static constexpr const MachineRegClass* kXRegClasses[] = {&kXmmReg, &kFpReg64, &kFpReg32};
  auto random = [&rng](int limit) { return static_cast<int>(rng() / 16 % limit); };
  auto random_class = [&](int vreg) {
    return vreg % 4 == 0 ? kXRegClasses[random(3)] : kGRegClasses[random(random(8) ? 4 : 5)];
  };
  std::vector<int> prev_live_out;
  std::vector<int> accessed;
  const int num_bb = 1 + random(8);
  for (int b = 0; b < num_bb; ++b) {
    auto* bb = ir->NewBasicBlock();
    ir->bb_list().push_back(bb);
    std::vector<int> live;
    auto add_live = [&live](int vreg) {
      if (std::find(live.begin(), live.end(), vreg) == live.end()) {
        live.push_back(vreg);
      }
    };
    for (int vreg : prev_live_out) {
      if (random(8)) {
        bb->live_in().push_back(MachineReg::CreateVRegFromIndex(vreg));
        add_live(vreg);
      }
    }
    if (!accessed.empty() && !random(8)) {
      const int vreg = accessed[random(accessed.size())];
      bb->live_in().push_back(MachineReg::CreateVRegFromIndex(vreg));
      add_live(vreg);
    }
    for (int n = 1 + random(12); n > 0; --n) {
      std::vector<Operand> operands;
      std::vector<int> defs;
      auto add = [&](int vreg, MachineRegKind::StandardAccess access) {
        operands.push_back({MachineReg::CreateVRegFromIndex(vreg), {random_class(vreg), access}});
        accessed.push_back(vreg);
        if (access != MachineRegKind::kUse) {
          defs.push_back(vreg);
        }
      };
      const bool is_copy = !live.empty() && random(3) == 0;
      if (is_copy) {
        const int src = live[random(live.size())];
        int dst = random(num_vreg);
        // Copy within a kind of registers.
        dst += (src % 4 == 0 ? 0 : 1 + random(3)) - dst % 4;
        if (dst >= num_vreg) {
          continue;
        }
        add(dst, MachineRegKind::kDef);
        add(src, MachineRegKind::kUse);
      } else {
        for (int i = random(5); i > 0; --i) {
          if (live.empty() || random(2)) {
            add(random(num_vreg),
                random(4) ? MachineRegKind::kDef : MachineRegKind::kDefEarlyClobber);
          } else {
            add(live[random(live.size())],
                random(4) ? MachineRegKind::kUse : MachineRegKind::kUseDef);
          }
        }
        if (random(4) == 0 && operands.size() < 4) {
          operands.push_back({kMachineRegFLAGS, {&kFLAGS, MachineRegKind::kDef}});
        }
      }
      add_insn(ir, bb, operands, is_copy ? kMachineInsnCopy : kMachineInsnDefault);
      for (int vreg : defs) {
        add_live(vreg);
      }
    }
    add_insn(ir, bb, {}, kMachineInsnSideEffects);
    prev_live_out.clear();
    for (int vreg : live) {
      if (random(3) == 0) {
        bb->live_out().push_back(MachineReg::CreateVRegFromIndex(vreg));
        prev_live_out.push_back(vreg);
      }
    }
  }
}

TEST_F(RegAllocNoSpillsTest, SameResultForRandomIR) {
  int num_allocated = 0;
  constexpr int kNumSeeds = 20000;
  for (int seed = 1; seed <= kNumSeeds; ++seed) {
    SCOPED_TRACE(seed);
    const int num_vreg = 4 + seed % (kNumVReg - 4);
    num_allocated += CheckSameResult([seed, num_vreg](berberis::MachineIR* ir) {
      BuildRandomIR(ir, std::minstd_rand(seed), num_vreg, &AddInsn);
    });
    ASSERT_FALSE(HasFailure());
  }
  // Make sure that the test compares something.
  EXPECT_GT(num_allocated, kNumSeeds / 4);
}

}  // namespace
}  // namespace berberis::x86_64
