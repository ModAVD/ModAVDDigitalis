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

// Register allocation for regions that have enough registers, which are nearly all of them.
//
// Makes the same decisions as the allocator in reg_alloc.cc, see there for the algorithm. But only
// spilling needs to know each access of a lifetime. Without spills, a lifetime is just a set of
// ticks, and lifetimes interfere if they have a tick in common. So, instead of comparing lists of
// live ranges pair by pair, track what is occupied with bit sets.
//
// Whatever is not covered here is left to the other allocator, with machine IR still unchanged:
// - spills;
// - live-ins that are overwritten before they are used, as lifetimes might be not sorted by begin;
// - live-outs that are neither live-in nor defined in the basic block;
// - merged lifetimes that got two live ranges with the same begin, one of them empty. The other
//   allocator depends on the order of such ranges.

#include <algorithm>  // std::fill, std::max
#include <cstddef>
#include <cstdint>
#include <memory>  // std::construct_at
#include <type_traits>

#include "berberis/backend/common/machine_ir.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/checks.h"
#include "berberis/base/config.h"

#include "reg_alloc_internal.h"

namespace berberis {

namespace {

// Never extends over several basic blocks. Empty for a live-in that is not used.
struct LiveRange {
  int begin;
  int end;
  // Another live range of the same lifetime, in no particular order.
  LiveRange* next;
};

struct Lifetime;

// Another lifetime to coalesce with.
struct CoalescingLink {
  Lifetime* lifetime;
  CoalescingLink* next;
};

struct Lifetime {
  // Most lifetimes only have this one, which is the last until other lifetimes are merged in.
  LiveRange range;
  // Register class that fits all accesses.
  const MachineRegClass* reg_class;
  CoalescingLink* first_link;
  // The list tail is only used by collection and coalescing. Assignment
  // starts after the final merge and never reads it again.
  union Assignment {
    constexpr Assignment() : last_link(nullptr) {}
    CoalescingLink* last_link;
    MachineReg hard_reg;
  } assignment;
  // If set, this lifetime is not in use anymore.
  Lifetime* merged_into;
};

class TickSet {
 public:
  explicit TickSet(uint64_t* words) : words_(words) {}

  bool Intersects(const Lifetime& lifetime) const {
    return Visit(lifetime, [](uint64_t& word, uint64_t mask) { return (word & mask) != 0; });
  }

  void Add(const Lifetime& lifetime) {
    Visit(lifetime, [](uint64_t& word, uint64_t mask) {
      word |= mask;
      return false;
    });
  }

  static constexpr uint32_t kWordBits = 64;

 private:
  // Calls 'visitor' for each word with ticks of the lifetime until it returns true.
  template <typename Visitor>
  bool Visit(const Lifetime& lifetime, Visitor visitor) const {
    for (const LiveRange* range = &lifetime.range; range; range = range->next) {
      if (range->begin == range->end) {
        continue;
      }
      const uint32_t first_tick = range->begin;
      const uint32_t last_tick = range->end - 1;
      uint64_t mask = ~uint64_t{0} << (first_tick % kWordBits);
      uint32_t i = first_tick / kWordBits;
      for (; i != last_tick / kWordBits; ++i) {
        if (visitor(words_[i], mask)) {
          return true;
        }
        mask = ~uint64_t{0};
      }
      mask &= ~uint64_t{0} >> (kWordBits - 1 - last_tick % kWordBits);
      if (visitor(words_[i], mask)) {
        return true;
      }
    }
    return false;
  }

  uint64_t* words_;
};

class NoSpillsAllocator {
 public:
  explicit NoSpillsAllocator(MachineIR* machine_ir)
      : machine_ir_(machine_ir),
        arena_(machine_ir->arena()),
        lifetimes_(ArenaAllocator<Lifetime>(arena_).allocate(machine_ir->NumVReg())),
        vreg_lifetimes_(machine_ir->NumVReg(), &no_lifetime_, arena_),
        unused_live_ins_(arena_) {}

  bool Allocate() {
    if (!CollectLifetimes()) {
      return false;
    }
    CoalesceLifetimes();
    if (!IsOrderOfRangesUnique() || !AssignHardRegs()) {
      return false;
    }
    Rewrite();
    return true;
  }

 private:
  struct UnusedLiveIn {
    const Lifetime* lifetime;
    int tick;
  };

  bool CollectLifetimes();
  bool AddInsn(const MachineInsn* insn);
  bool AddUse(MachineReg vreg, const MachineRegKind& reg_kind);
  bool AddDef(MachineReg vreg, const MachineRegKind& reg_kind, int begin);
  void AddLink(Lifetime* lifetime, Lifetime* other);
  Lifetime* StartLiveRange(MachineReg vreg, int begin);

  void CoalesceLifetimes();
  void Merge(Lifetime* lifetime, Lifetime* other);
  bool IsOrderOfRangesUnique() const;
  bool AssignHardRegs();
  void Rewrite();

  // Whether the lifetime has a live range in the current basic block.
  bool IsLive(const Lifetime* lifetime) const { return lifetime->range.begin >= bb_tick_; }

  static const Lifetime* GetMerged(const Lifetime* lifetime) {
    while (lifetime->merged_into) {
      lifetime = lifetime->merged_into;
    }
    return lifetime;
  }

  size_t NumTickWords() const { return tick_ / TickSet::kWordBits + 1; }

  MachineIR* machine_ir_;
  Arena* arena_;
  // Instruction reads inputs at tick_ and writes outputs at tick_ + 1.
  int tick_ = 0;
  // Begin of the current basic block.
  int bb_tick_ = 0;
  // Only the first num_lifetimes_ slots have live objects. Construct them in
  // begin order as registers are encountered, including on early fallback.
  static_assert(std::is_trivially_destructible_v<Lifetime>);
  Lifetime* lifetimes_;
  int num_lifetimes_ = 0;
  // Stands for the lifetime of a virtual register that was not seen yet. Never live.
  Lifetime no_lifetime_{.range = {-1, -1, nullptr}};
  // Map vreg index -> lifetime.
  ArenaVector<Lifetime*> vreg_lifetimes_;
  ArenaVector<UnusedLiveIn> unused_live_ins_;
};

Lifetime* NoSpillsAllocator::StartLiveRange(MachineReg vreg, int begin) {
  Lifetime*& lifetime = vreg_lifetimes_[vreg.GetVRegIndex()];
  LiveRange* next = nullptr;
  if (lifetime != &no_lifetime_) {
    next = NewInArena<LiveRange>(arena_, lifetime->range);
  } else {
    lifetime = std::construct_at(&lifetimes_[num_lifetimes_++]);
  }
  lifetime->range = {begin, begin, next};
  return lifetime;
}

void AddAccess(Lifetime* lifetime, int end, const MachineRegClass* reg_class) {
  // An instruction may use the same register as 'use_def, use', so this access may end earlier.
  lifetime->range.end = std::max(lifetime->range.end, end);
  if (lifetime->reg_class != reg_class) {
    lifetime->reg_class =
        lifetime->reg_class ? lifetime->reg_class->GetIntersection(reg_class) : reg_class;
    CHECK(lifetime->reg_class);
  }
}

bool NoSpillsAllocator::AddUse(MachineReg vreg, const MachineRegKind& reg_kind) {
  Lifetime* lifetime = vreg_lifetimes_[vreg.GetVRegIndex()];
  if (!IsLive(lifetime)) {
    return false;
  }
  AddAccess(lifetime, tick_ + (reg_kind.IsDef() ? 2 : 1), reg_kind.RegClass());
  return true;
}

bool NoSpillsAllocator::AddDef(MachineReg vreg, const MachineRegKind& reg_kind, int begin) {
  Lifetime* lifetime = vreg_lifetimes_[vreg.GetVRegIndex()];
  if (!IsLive(lifetime)) {
    lifetime = StartLiveRange(vreg, begin);
  } else if (lifetime->range.end < begin) {
    if (lifetime->range.begin == lifetime->range.end) {
      return false;
    }
    // The previous value is not used anymore, so there is a hole in the lifetime.
    StartLiveRange(vreg, begin);
  }
  AddAccess(lifetime, tick_ + 2, reg_kind.RegClass());
  return true;
}

void NoSpillsAllocator::AddLink(Lifetime* lifetime, Lifetime* other) {
  auto* link = NewInArena<CoalescingLink>(arena_, CoalescingLink{other, nullptr});
  if (lifetime->assignment.last_link) {
    lifetime->assignment.last_link->next = link;
  } else {
    lifetime->first_link = link;
  }
  lifetime->assignment.last_link = link;
}

bool NoSpillsAllocator::AddInsn(const MachineInsn* insn) {
  const MachineReg* regs = insn->reg_operands();
  const int num_regs = insn->NumRegOperands();
  // To get lifetimes sorted by begin, first add what begins at tick_: use, use-def and
  // def-early-clobber operands. Then add def-only operands.
  int num_def_only = 0;
  int first_def_only = 0;
  for (int i = 0; i < num_regs; ++i) {
    if (!regs[i].IsVReg()) {
      continue;
    }
    const MachineRegKind& reg_kind = insn->RegKindAt(i);
    if (reg_kind.IsInput()) {
      if (!AddUse(regs[i], reg_kind)) {
        return false;
      }
    } else if (reg_kind.IsDefEarlyClobber()) {
      if (!AddDef(regs[i], reg_kind, tick_)) {
        return false;
      }
    } else if (num_def_only++ == 0) {
      first_def_only = i;
    }
  }
  for (int i = first_def_only; num_def_only > 0; ++i) {
    const MachineRegKind& reg_kind = insn->RegKindAt(i);
    if (regs[i].IsVReg() && !reg_kind.IsInput() && !reg_kind.IsDefEarlyClobber()) {
      if (!AddDef(regs[i], reg_kind, tick_ + 1)) {
        return false;
      }
      --num_def_only;
    }
  }
  tick_ += 2;

  // A copy of a register to itself is left for RemoveNopCopyAndMovq.
  if (insn->is_copy() && insn->RegAt(0).IsVReg() && insn->RegAt(1).IsVReg() &&
      insn->RegAt(0) != insn->RegAt(1)) {
    Lifetime* dst = vreg_lifetimes_[insn->RegAt(0).GetVRegIndex()];
    Lifetime* src = vreg_lifetimes_[insn->RegAt(1).GetVRegIndex()];
    CHECK_NE(dst, src);
    AddLink(dst, src);
    AddLink(src, dst);
  }
  return true;
}

bool NoSpillsAllocator::CollectLifetimes() {
  for (auto* bb : machine_ir_->bb_list()) {
    for (MachineReg reg : bb->live_in()) {
      if (!IsLive(vreg_lifetimes_[reg.GetVRegIndex()])) {
        StartLiveRange(reg, bb_tick_);
      }
    }
    for (auto* insn : bb->insn_list()) {
      if (!AddInsn(insn)) {
        return false;
      }
    }
    for (MachineReg reg : bb->live_out()) {
      Lifetime* lifetime = vreg_lifetimes_[reg.GetVRegIndex()];
      if (!IsLive(lifetime)) {
        return false;
      }
      lifetime->range.end = tick_;
    }
    for (MachineReg reg : bb->live_in()) {
      const Lifetime* lifetime = vreg_lifetimes_[reg.GetVRegIndex()];
      if (lifetime->range.end == bb_tick_) {
        unused_live_ins_.push_back({lifetime, bb_tick_});
      }
    }
    // Basic block should at least have a control transfer instruction.
    CHECK_GT(tick_, bb_tick_);
    bb_tick_ = tick_;
  }
  return true;
}

void NoSpillsAllocator::Merge(Lifetime* lifetime, Lifetime* other) {
  auto* range = NewInArena<LiveRange>(arena_, other->range);
  LiveRange* last_range = range;
  while (last_range->next) {
    last_range = last_range->next;
  }
  last_range->next = lifetime->range.next;
  lifetime->range.next = range;

  // The lifetimes linked to 'other' do not get links to 'lifetime' instead. That makes no
  // difference: if they do not merge into 'lifetime' now, they interfere with it from now on.
  lifetime->assignment.last_link->next = other->first_link;
  lifetime->assignment.last_link = other->assignment.last_link;

  other->merged_into = lifetime;
}

void NoSpillsAllocator::CoalesceLifetimes() {
  ArenaVector<uint64_t> words(NumTickWords(), 0, arena_);
  TickSet ticks(words.data());
  for (int i = 0; i < num_lifetimes_; ++i) {
    Lifetime* lifetime = &lifetimes_[i];
    if (lifetime->merged_into || !lifetime->first_link) {
      continue;
    }
    std::fill(words.begin(), words.end(), 0);
    ticks.Add(*lifetime);
    // Merge() adds links.
    for (auto* link = lifetime->first_link; link; link = link->next) {
      Lifetime* other = link->lifetime;
      if (!other->merged_into && other != lifetime &&
          lifetime->reg_class->HasSameRegs(other->reg_class) && !ticks.Intersects(*other)) {
        ticks.Add(*other);
        Merge(lifetime, other);
      }
    }
  }
}

bool NoSpillsAllocator::IsOrderOfRangesUnique() const {
  for (auto [lifetime, tick] : unused_live_ins_) {
    int num_ranges = 0;
    for (const auto* range = &GetMerged(lifetime)->range; range; range = range->next) {
      num_ranges += range->begin == tick;
    }
    if (num_ranges != 1) {
      return false;
    }
  }
  return true;
}

bool NoSpillsAllocator::AssignHardRegs() {
  const size_t num_words = NumTickWords();
  ArenaVector<uint64_t> words(num_words * config::kMaxHardRegs, 0, arena_);
  for (int i = 0; i < num_lifetimes_; ++i) {
    Lifetime* lifetime = &lifetimes_[i];
    if (lifetime->merged_into) {
      continue;
    }
    CHECK(lifetime->reg_class);
    MachineReg assigned;
    // For a single nonempty range within one word, all candidate registers
    // use the same mask. Compute it once and commit the first free register
    // in class order without walking the range again.
    const LiveRange& range = lifetime->range;
    if (!range.next && range.begin < range.end) {
      const uint32_t first = range.begin;
      const uint32_t last = range.end - 1;
      constexpr uint32_t kBits = TickSet::kWordBits;
      if (first / kBits == last / kBits) {
        const uint64_t mask = (~uint64_t{0} << (first % kBits)) &
                              (~uint64_t{0} >> (kBits - 1 - last % kBits));
        for (MachineReg hard_reg : *lifetime->reg_class) {
          auto& word = words[num_words * hard_reg.reg() + first / kBits];
          if ((word & mask) == 0) {
            word |= mask;
            assigned = hard_reg;
            break;
          }
        }
        if (assigned.IsInvalidReg()) return false;
        std::construct_at(&lifetime->assignment.hard_reg, assigned);
        continue;
      }
    }
    for (MachineReg hard_reg : *lifetime->reg_class) {
      TickSet occupied(&words[num_words * hard_reg.reg()]);
      if (!occupied.Intersects(*lifetime)) {
        occupied.Add(*lifetime);
        assigned = hard_reg;
        break;
      }
    }
    if (assigned.IsInvalidReg()) {
      return false;
    }
    std::construct_at(&lifetime->assignment.hard_reg, assigned);
  }
  return true;
}

void NoSpillsAllocator::Rewrite() {
  for (int i = 0; i < num_lifetimes_; ++i) {
    if (auto* parent = lifetimes_[i].merged_into) {
      // AssignHardRegs constructed registers only for representatives.
      std::construct_at(&lifetimes_[i].assignment.hard_reg,
                        GetMerged(parent)->assignment.hard_reg);
    }
  }
  for (auto* bb : machine_ir_->bb_list()) {
    for (auto* insn : bb->insn_list()) {
      MachineReg* regs = insn->reg_operands();
      for (int i = 0; i < insn->NumRegOperands(); ++i) {
        if (regs[i].IsVReg()) {
          regs[i] = vreg_lifetimes_[regs[i].GetVRegIndex()]->assignment.hard_reg;
        }
      }
    }
  }
}

}  // namespace

bool AllocRegsWithoutSpills(MachineIR* machine_ir) {
  return NoSpillsAllocator(machine_ir).Allocate();
}

}  // namespace berberis
