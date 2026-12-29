/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef BERBERIS_BACKEND_COMMON_LIFETIME_H_
#define BERBERIS_BACKEND_COMMON_LIFETIME_H_

#include <string>

#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_list.h"
#include "berberis/base/checks.h"
#include "berberis/base/stringprintf.h"

#include "berberis/backend/common/machine_ir.h"

namespace berberis {

// One use of virtual register.
// TODO(b/232598137): should probably go inside machine IR?
// Or make it internal in VRegLifetime?
class VRegAccess {
 public:
  VRegAccess(const MachineInsnListPosition& pos, int index, int begin, int end)
      : pos_(pos), index_(index), begin_(begin), end_(end) {}

  MachineReg GetVReg() const { return pos_.insn()->RegAt(index_); }

  void RewriteVReg(MachineReg hard_reg) {
    CHECK(pos_.insn()->RegAt(index_).IsVReg());
    pos_.insn()->SetRegAt(index_, hard_reg);
  }

  void Spill(MachineIR* machine_ir, MachineReg hard_reg, int slot, bool needs_value_in_hard_reg);

  void Reload(MachineIR* machine_ir, MachineReg hard_reg, int slot, bool needs_value_in_hard_reg);

  const MachineRegClass* GetRegClass() const { return pos_.insn()->RegKindAt(index_).RegClass(); }

  int begin() const { return begin_; }

  int end() const { return end_; }

  // One line.
  std::string GetDebugString() const {
    return StringPrintf("[%d, %d) %s", begin(), end(), GetMachineRegDebugString(GetVReg()).c_str());
  }

  // One line.
  std::string GetInsnDebugString() const { return pos_.insn()->GetDebugString(); }

  bool IsInput() const { return pos_.insn()->RegKindAt(index_).IsInput(); }

  bool IsDef() const { return pos_.insn()->RegKindAt(index_).IsDef(); }

 private:
  // Insn to rewrite and spill/reload insert position.
  MachineInsnListPosition pos_;
  // Index of register operand.
  int index_;
  // Range for interference test.
  int begin_;
  int end_;
};

using VRegAccessList = ArenaList<VRegAccess>;

// Continuous live range of virtual register.
class VRegLiveRange {
 public:
  VRegLiveRange(Arena* arena, int begin)
      : begin_(begin), end_(begin), access_list_(arena), has_def_(false) {}

  VRegLiveRange(Arena* arena, const VRegAccess& access)
      : begin_(access.begin()),
        end_(access.end()),
        access_list_(1, access, arena),
        has_def_(access.IsDef()) {}

  int begin() const { return begin_; }

  // Modify begin only if there are no uses yet.
  void set_begin(int begin) {
    CHECK_LE(begin_, begin);
    CHECK_LE(end_, begin);
    CHECK(access_list_.empty());
    begin_ = begin;
    end_ = begin;
  }

  int end() const { return end_; }

  template <bool kAllowShrink = false>
  void set_end(int end) {
    if (!kAllowShrink) {
      CHECK_LE(end_, end);
    }
    end_ = end;
  }

  const VRegAccessList& access_list() const { return access_list_; }

  // Try to kill this!
  VRegAccessList& access_list() { return access_list_; }

  void AppendAccess(const VRegAccess& access) {
    CHECK_LE(begin_, access.begin());
    // It can happen that use overlaps previous use.
    // For example, if an insn 'FOO use_def, use' appears as 'FOO x, x',
    // then 'x' uses will come (ordered by begin) as [0, 2), [0, 1).
    // We record each use separately so we can rewrite them.
    // But because of this lame case we have to do extra check for set_end.
    // TODO(b/232598137): another option is to order uses as 'use, use_def, def'
    // in lifetime_analysis::AddInsn, so that uses with equal begin are sorted
    // by end.
    access_list_.push_back(access);
    if (end_ < access.end()) {
      end_ = access.end();
    }
    if (access.IsDef()) {
      has_def_ = true;
    }
  }

  bool has_def() const { return has_def_; }

  void UpdateHasDef() {
    has_def_ = false;
    for (const auto& access : access_list_) {
      if (access.IsDef()) {
        has_def_ = true;
        break;
      }
    }
  }

  void RewriteVReg(MachineIR* machine_ir, MachineReg hard_reg, int spill_slot);

  // Multiline
  std::string GetDebugString() const;

 private:
  bool DoesAccessNeedValueInHardReg(VRegAccessList::const_iterator it) const {
    return std::next(it) != access_list_.end() && std::next(it)->IsInput();
  }

  // Actual live range, might start before first use and end after last use.
  int begin_;
  int end_;
  // Use list might be empty if register is live but not used :)
  VRegAccessList access_list_;
  bool has_def_;
};

using VRegLiveRangeList = ArenaList<VRegLiveRange>;

// We might consider spilling 'lifetime' to free its hard register 'reg'
// after 'begin' position to be used by 'new_lifetime'.
//
// We assume all lifetimes that start before 'begin' are already allocated.
// Here is what we do:
// - We assign spill slot to 'lifetime', virtual register of this lifetime
//   now lives in that spill slot;
// - If instructions needs virtual register to be in hard register, we create
//   a 'tiny' lifetime that only describes use of that virtual register in
//   that instruction. Such tiny lifetime can't be spilled;
// - Tiny lifetimes that start before 'begin' are allocated to 'reg'. This
//   doesn't create any conflicts with other lifetimes that start before
//   'begin';
// - Remaining tiny lifetimes start at or after 'begin', so will be allocated
//   in order, after 'new_lifetime';
// - 'reg' is now free at 'begin', so 'new_lifetime' can use it;
//
// If some tiny lifetime starts before but ends after 'begin', spilling is
// impossible. As that tiny lifetime starts before 'begin', it has to be
// allocated to 'reg', otherwise there might be conflicts (and we don't
// backtrack to resolve them), so 'reg' is not free at 'begin'.
//
// If some tiny lifetime starts right at 'begin', it means 'lifetime' and
// 'new_lifetime' virtual registers are used in the same instruction.
// Spilling is still possible, as that tiny lifetime will be allocated after
// 'new_lifetime', so 'new_lifetime' will use 'reg', and tiny lifetime will
// get some other hard register. However, that makes sense only if tiny
// lifetime will not compete with 'new_lifetime' for the same hard register,
// so we mark this case explicitly.

enum SplitKind {
  SPLIT_IMPOSSIBLE = 0,
  SPLIT_CONFLICT,
  SPLIT_CONFLICT_WITH_ACCESS_SEPARATION,
  SPLIT_OK
};

struct SplitPos {
  VRegLiveRangeList::iterator range_it;
  VRegAccessList::iterator access_it;
};

// Lifetime of virtual register.
// Basically, list of live ranges.
class VRegLifetime {
 public:
  using List = ArenaList<VRegLifetime>;

  explicit VRegLifetime(Arena* arena)
      : arena_(arena),
        range_list_(arena),
        reg_class_(nullptr),
        hard_reg_(0),
        spill_slot_(-1),
        coalescing_candidates_(arena) {}

  VRegLifetime(Arena* arena, int begin)
      : arena_(arena),
        range_list_(1, VRegLiveRange(arena, begin), arena),
        reg_class_(nullptr),
        hard_reg_(0),
        spill_slot_(-1),
        coalescing_candidates_(arena) {}

  void StartLiveRange(int begin) {
    // Range list may be empty in tests.
    if (!range_list_.empty()) {
      CHECK_LE(end(), begin);
    }
    range_list_.push_back(VRegLiveRange(arena_, begin));
  }

  void AppendAccess(const VRegAccess& access);

  void set_hard_reg(MachineReg reg) { hard_reg_ = reg; }

  MachineReg hard_reg() const { return hard_reg_; }

  int GetSpill() const { return spill_slot_; }

  void SetSpill(int slot) {
    CHECK_EQ(spill_slot_, -1);
    spill_slot_ = slot;
  }

  int ComputeWeight() const;

  // Connects this lifetime with 'other' as coalescing candidates.
  void LinkCoalescingCandidate(VRegLifetime* other) {
    CHECK_NE(this, other);  // A lifetime cannot coalesce with itself.
    coalescing_candidates_.push_back(other);
    other->coalescing_candidates_.push_back(this);
  }

  const ArenaVector<VRegLifetime*>& coalescing_candidates() const {
    return coalescing_candidates_;
  }

  int begin() const {
    CHECK(!range_list_.empty());
    return range_list_.front().begin();
  }

  int LastLiveRangeBegin() const {
    CHECK(!range_list_.empty());
    return range_list_.back().begin();
  }

  int end() const {
    CHECK(!range_list_.empty());
    return range_list_.back().end();
  }

  void set_end(int end) {
    CHECK(!range_list_.empty());
    range_list_.back().set_end(end);
  }

  // Multiline.
  std::string GetDebugString() const;

  const MachineRegClass* GetRegClass() const {
    CHECK(reg_class_);
    return reg_class_;
  }

  // Return true if lifetimes interfere.
  bool TestInterference(const VRegLifetime& other) const {
    return TestInterference(other, range_list_.begin());
  }
  // The same, if the caller knows that all ranges before 'first' end before 'other' begins.
  bool TestInterference(const VRegLifetime& other, VRegLiveRangeList::const_iterator first) const;

  VRegLiveRangeList::iterator FirstRange() { return range_list_.begin(); }
  // Return the first live range from 'it' on that ends after 'pos'.
  VRegLiveRangeList::iterator SkipRangesUntil(VRegLiveRangeList::iterator it, int pos) {
    while (it != range_list_.end() && it->end() <= pos) {
      ++it;
    }
    return it;
  }

  // Consider splitting into tiny lifetimes after 'begin'.
  // Non-const, as we return non-const iterator?!
  SplitKind FindSplitPos(int begin, SplitPos* pos) {
    return FindSplitPos(begin, FirstRange(), pos);
  }
  // The same, if the caller knows that all ranges before 'first' end at 'begin' or before.
  SplitKind FindSplitPos(int begin, VRegLiveRangeList::iterator first, SplitPos* pos);

  bool IsEmpty() const { return range_list_.empty(); }

  void Merge(VRegLifetime* other);

  void Split(const SplitPos& split_pos,
             SplitKind split_kind,
             ArenaList<VRegLifetime>* new_lifetimes);

  // Walk reg accesses and replace vreg with assigned hard reg.
  void Rewrite(MachineIR* machine_ir);

  const VRegLiveRangeList& GetLiveRangesForTesting() const { return range_list_; }

 private:
  // Helper function to create a new VRegLifetime from a list of VRegAccesses.
  // Declaring it inside the class to avoid complicated forward declarations.
  static void AddLifetimeFromAccessList(ArenaList<VRegLifetime>* lifetimes,
                                        VRegAccessList::iterator start_it,
                                        VRegAccessList::iterator end_it,
                                        int spill_slot,
                                        Arena* arena);
  // Arena for allocations.
  Arena* arena_;
  // List of live ranges, must be non-empty after lifetime is populated!
  VRegLiveRangeList range_list_;
  // Register class that fits all accesses.
  const MachineRegClass* reg_class_;
  // Assigned hard register.
  MachineReg hard_reg_;
  // Where to spill previous value of assigned hard register.
  int spill_slot_;
  // Result of ComputeWeight(), or -1 if accesses changed since.
  mutable int weight_ = -1;
  ArenaVector<VRegLifetime*> coalescing_candidates_;
};

using VRegLifetimeList = VRegLifetime::List;

}  // namespace berberis

#endif  // BERBERIS_BACKEND_COMMON_LIFETIME_H_
