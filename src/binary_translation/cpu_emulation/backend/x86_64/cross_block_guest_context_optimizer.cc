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

#include "berberis/backend/x86_64/cross_block_guest_context_optimizer.h"

#include <algorithm>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <numeric>
#include <span>

#include "berberis/backend/x86_64/guest_context_analysis.h"
#include "berberis/backend/x86_64/local_guest_context_optimizer.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_analysis.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/checks.h"
#include "berberis/guest_state/guest_state_arch.h"

namespace berberis::x86_64 {

namespace {

// All general and vector registers of the guest, and some room for the upper
// halves of vectors accessed on their own.
constexpr size_t kMaxSlots = 96;
using SlotSet = std::bitset<kMaxSlots>;

enum class Access : uint8_t { kNone, kRead, kWrite };

class CrossBlockGuestContextOptimizer {
 public:
  CrossBlockGuestContextOptimizer(MachineIR* ir, const OptimizeCrossBlockParams& params)
      : ir_(ir),
        params_(params),
        slot_by_disp_(sizeof(CPUState), -1, ir->arena()),
        slots_(ir->arena()),
        blocks_(ir->NumBasicBlocks(), BlockInfo{}, ir->arena()),
        events_(ir->arena()),
        vregs_(ir->NumVReg(), VRegInfo{}, ir->arena()),
        num_live_{ArenaVector<uint16_t>(ir->arena()), ArenaVector<uint16_t>(ir->arena())},
        holders_(ir->arena()),
        writes_(ir->arena()),
        last_writes_(ir->arena()),
        points_(ir->arena()),
        worklist_(ir->arena()) {
    events_.reserve(kUsualNumEvents);
    holders_.reserve(kUsualNumAccesses);
    writes_.reserve(kUsualNumAccesses);
  }

  void Run();

 private:
  struct Slot {
    int32_t disp;
    int32_t size;
  };

  struct SlotState {
    // Equal versions mean that the same definition arrives on every path.
    uint32_t version = 0;
    // Index in holders_, or -1.
    int32_t holder = -1;
  };

  struct BlockInfo {
    // Positions of the first instruction and behind the last one.
    uint32_t begin = 0;
    uint32_t end = 0;
    // The events of the block in events_.
    uint32_t events_begin = 0;
    uint32_t events_end = 0;
    uint32_t walk_mark = 0;
    bool is_reachable = false;
    bool is_resume_exit = false;
    // The state of every slot at the beginning and the end of the block, null
    // before the block is visited. Blocks share a state while it doesn't change.
    SlotState* in = nullptr;
    SlotState* out = nullptr;
    // The first access of these slots in the block reads or overwrites them.
    SlotSet first_reads;
    SlotSet first_writes;
    // Read before they are overwritten: on some path, and on all paths that
    // don't take a resume exit.
    SlotSet live_in;
    SlotSet needed_in;
  };

  struct VRegInfo {
    uint32_t num_defs = 0;
    // Only maintained for registers that a context access loads or stores.
    uint32_t num_seen_defs = 0;
    uint32_t first = 0;
    uint32_t last = 0;
    const MachineBasicBlock* def_bb = nullptr;  // null if there are several
    bool is_simd = false;
    bool is_live = false;
    bool is_accessed = false;
  };

  // All that VisitBlock has to know of the instructions: the accesses of the
  // guest context, and the definitions of registers that an access loads or
  // that an earlier one stores.
  struct Event {
    MachineInsnList::iterator insn;
    uint32_t position;
    GuestContextRange range;
    VRegInfo* def;  // null for an access
  };

  // A host register that holds a slot, from the load or store that made it so,
  // or the constant stored there if `reg` is invalid.
  struct Holder {
    MachineReg reg;
    uint64_t constant;
    ContextAccess access;
    uint32_t num_seen_defs;
    const MachineBasicBlock* bb;
    // The rest of the register is zero, as a load leaves it.
    bool is_zero_extended;
  };

  struct Write {
    MachineBasicBlock* bb;
    MachineInsnList::iterator insn;
    size_t slot;
    uint32_t version;
    bool is_movable;
    // The next access of the slot in the same block.
    Access next = Access::kNone;
  };

  struct SinkPoint {
    MachineBasicBlock* bb;
    // Before the terminator rather than at the beginning.
    bool at_end;
  };

  // Repeating a write in more places than this costs more code than it saves.
  static constexpr size_t kMaxResumeExits = 24;
  static constexpr size_t kMaxOtherPoints = 3;
  // Bounds the time to look for the most loaded position of a longer lifetime.
  static constexpr size_t kMaxExtension = 256;
  // Enough for most regions.
  static constexpr size_t kUsualNumEvents = 128;
  static constexpr size_t kUsualNumAccesses = 32;

  BlockInfo& Block(const MachineBasicBlock* bb) { return blocks_[bb->id()]; }
  VRegInfo* Info(MachineReg reg) {
    return reg.IsVReg() && reg.GetVRegIndex() < vregs_.size() ? &vregs_[reg.GetVRegIndex()]
                                                              : nullptr;
  }

  void CollectSlot(const GuestContextRange& range);
  void FindOverlaps();
  void CollectAccess(MachineInsnList::iterator it, uint32_t position);
  void CollectEvents(const MachineBasicBlockList& rpo);
  void ComputeLifetimes(const MachineBasicBlockList& rpo);
  bool ExtendLifetime(MachineReg reg, size_t to);

  void EnterBlock(MachineBasicBlock* bb);
  SlotState* StateToChange(BlockInfo* block);
  void VisitBlock(MachineBasicBlock* bb);
  void RecordAccess(MachineBasicBlock* bb, size_t slot, Access access, uint32_t version);
  bool ForwardRead(MachineBasicBlock* bb, const Event& event, size_t slot);

  void ComputeLiveness(const MachineBasicBlockList& rpo);
  void SinkWrite(const Write& write, uint32_t mark);

  MachineIR* ir_;
  OptimizeCrossBlockParams params_;
  ArenaVector<int16_t> slot_by_disp_;
  ArenaVector<Slot> slots_;
  // Some slots share bytes, so that one access can touch several of them.
  bool have_overlaps_ = false;
  ArenaVector<BlockInfo> blocks_;
  bool have_loops_ = false;
  ArenaVector<Event> events_;
  uint32_t num_positions_ = 0;
  uint32_t num_versions_ = 0;
  ArenaVector<VRegInfo> vregs_;
  // Estimated number of live general and SIMD registers at every position.
  ArenaVector<uint16_t> num_live_[2];
  ArenaVector<Holder> holders_;
  ArenaVector<Write> writes_;
  // Index of the latest write of every slot in writes_, or -1.
  ArenaVector<int32_t> last_writes_;
  ArenaVector<SinkPoint> points_;
  ArenaVector<MachineBasicBlock*> worklist_;
};

// Flag-sized slots belong to OptimizeGuestFlags.
void CrossBlockGuestContextOptimizer::CollectSlot(const GuestContextRange& range) {
  const int32_t size = range.end - range.begin;
  if ((!range.is_get && !range.is_put) || size == 2) {
    return;
  }
  auto& index = slot_by_disp_[range.begin];
  if (index < 0) {
    index = slots_.size();
    slots_.push_back({range.begin, size});
  }
  slots_[index].size = std::max(slots_[index].size, size);
}

void CrossBlockGuestContextOptimizer::FindOverlaps() {
  for (size_t i = 0; i < slots_.size(); i++) {
    for (size_t j = 0; j < i; j++) {
      have_overlaps_ |= slots_[i].disp < slots_[j].disp + slots_[j].size &&
                        slots_[j].disp < slots_[i].disp + slots_[i].size;
    }
  }
}

void CrossBlockGuestContextOptimizer::CollectAccess(MachineInsnList::iterator it,
                                                    uint32_t position) {
  const auto* insn = *it;
  // Most instructions have nothing to do with the guest context.
  bool may_access = insn->opcode() == kMachineOpCallImm || insn->recovery_pc() != kNullGuestAddr;
  for (int i = 0; i < insn->NumRegOperands(); i++) {
    may_access |= insn->RegAt(i) == kCPUStatePointer;
  }
  if (!may_access) {
    return;
  }
  const GuestContextRange range = GetGuestContextRange(ir_, insn);
  events_.push_back({.insn = it, .position = position, .range = range, .def = nullptr});
  CollectSlot(range);
  if (range.is_get || (range.is_put && insn->opcode() != kMachineOpMovqMemBaseDispImm)) {
    auto* info = Info(insn->RegAt(range.is_get ? 0 : 1));
    if (info && !info->is_accessed) {
      info->is_accessed = true;
      info->num_seen_defs = info->num_defs;
    }
  }
}

// Walks over all instructions, so that the other steps don't have to. Resume
// exits have no positions: they extend their predecessor.
void CrossBlockGuestContextOptimizer::CollectEvents(const MachineBasicBlockList& rpo) {
  // The loop below would load the pointers in vregs_ again after every store.
  const auto vregs = std::span(vregs_);
  for (auto* bb : rpo) {
    auto& block = Block(bb);
    block.is_reachable = true;
    block.is_resume_exit = IsResumeExit(bb);
    block.begin =
        block.is_resume_exit ? Block(bb->in_edges().front()->src()).end - 1 : num_positions_;
    if (!block.is_resume_exit) {
      num_positions_ += bb->insn_list().size();
    }
    block.end = block.is_resume_exit ? block.begin + 1 : num_positions_;
    block.events_begin = events_.size();

    uint32_t current = block.begin;
    for (auto it = bb->insn_list().begin(); it != bb->insn_list().end(); ++it) {
      CollectAccess(it, current);
      const auto* insn = *it;
      for (int i = 0; i < insn->NumRegOperands(); i++) {
        const MachineReg reg = insn->RegAt(i);
        if (!reg.IsVReg() || reg.GetVRegIndex() >= vregs.size()) {
          continue;
        }
        auto* info = &vregs[reg.GetVRegIndex()];
        const auto& kind = insn->RegKindAt(i);
        if (!info->is_live) {
          if (kind.RegClass()->IsSubsetOf(&kFLAGS)) {
            continue;
          }
          info->is_live = true;
          info->is_simd = IsXReg(kind.RegClass());
          info->first = current;
        }
        info->last = std::max(info->last, current);
        if (kind.IsDef()) {
          info->def_bb = info->num_defs == 0 || info->def_bb == bb ? bb : nullptr;
          info->num_defs++;
          if (info->is_accessed) {
            events_.push_back({.insn = it, .position = current, .range = {}, .def = info});
          }
        }
      }
      current += !block.is_resume_exit;
    }
    block.events_end = events_.size();
  }

  if (rpo.size() != ir_->bb_list().size()) {
    for (auto* bb : ir_->bb_list()) {
      if (!Block(bb).is_reachable) {
        for (const auto* insn : bb->insn_list()) {
          CollectSlot(GetGuestContextRange(ir_, insn));
        }
      }
    }
  }
}

// Approximates every lifetime by one interval of positions in reverse post
// order.
void CrossBlockGuestContextOptimizer::ComputeLifetimes(const MachineBasicBlockList& rpo) {
  // A value that enters a loop and is used there lives until the loop ends.
  for (auto* bb : rpo) {
    for (auto* edge : bb->out_edges()) {
      const uint32_t head = Block(edge->dst()).begin;
      const uint32_t end = Block(bb).end - 1;
      if (head > Block(bb).begin || Block(edge->dst()).is_resume_exit) {
        continue;
      }
      have_loops_ = true;
      for (auto& info : vregs_) {
        if (info.is_live && info.first < head && info.last >= head && info.last < end) {
          info.last = end;
        }
      }
    }
  }

  for (auto& num_live : num_live_) {
    num_live.resize(num_positions_ + 1, 0);
  }
  for (const auto& info : vregs_) {
    if (info.is_live) {
      auto& num_live = num_live_[info.is_simd];
      num_live[info.first]++;
      num_live[info.last + 1]--;
    }
  }
  for (auto& num_live : num_live_) {
    std::partial_sum(num_live.begin(), num_live.end(), num_live.begin());
  }
}

// Keeps `reg` live up to the position if enough registers are free.
bool CrossBlockGuestContextOptimizer::ExtendLifetime(MachineReg reg, size_t to) {
  auto* info = Info(reg);
  if (!info || !info->is_live) {
    return false;
  }
  if (to <= info->last) {
    return true;
  }
  auto& num_live = num_live_[info->is_simd];
  const size_t limit = info->is_simd ? params_.simd_reg_limit : params_.general_reg_limit;
  auto begin = num_live.begin() + info->last + 1;
  auto end = num_live.begin() + to + 1;
  if (to - info->last > kMaxExtension ||
      std::any_of(begin, end, [&](uint16_t count) { return count >= limit; })) {
    return false;
  }
  std::for_each(begin, end, [](uint16_t& count) { count++; });
  info->last = to;
  return true;
}

void CrossBlockGuestContextOptimizer::EnterBlock(MachineBasicBlock* bb) {
  auto& block = Block(bb);
  const auto& edges = bb->in_edges();
  const bool all_visited =
      !edges.empty() && std::all_of(edges.begin(), edges.end(), [&](const auto* edge) {
        return Block(edge->src()).out != nullptr;
      });
  if (all_visited && edges.size() == 1) {
    block.in = Block(edges.front()->src()).out;
  } else {
    auto* in = NewArrayInArena<SlotState>(ir_->arena(), slots_.size());
    for (size_t slot = 0; slot < slots_.size(); slot++) {
      if (!all_visited) {
        in[slot] = {.version = num_versions_++};
        continue;
      }
      in[slot] = Block(edges.front()->src()).out[slot];
      for (size_t i = 1; i < edges.size(); i++) {
        const auto& other = Block(edges[i]->src()).out[slot];
        if (other.version != in[slot].version) {
          in[slot] = {.version = num_versions_++};
          break;
        }
        if (other.holder != in[slot].holder) {
          in[slot].holder = -1;
        }
      }
    }
    block.in = in;
  }
  block.out = block.in;
}

CrossBlockGuestContextOptimizer::SlotState* CrossBlockGuestContextOptimizer::StateToChange(
    BlockInfo* block) {
  if (block->out == block->in) {
    block->out = NewArrayInArena<SlotState>(ir_->arena(), slots_.size());
    std::copy_n(block->in, slots_.size(), block->out);
  }
  return block->out;
}

void CrossBlockGuestContextOptimizer::RecordAccess(MachineBasicBlock* bb,
                                                   size_t slot,
                                                   Access access,
                                                   uint32_t version) {
  auto& block = Block(bb);
  if (!block.first_reads[slot] && !block.first_writes[slot]) {
    (access == Access::kRead ? block.first_reads : block.first_writes).set(slot);
  }
  if (last_writes_[slot] >= 0) {
    auto& write = writes_[last_writes_[slot]];
    if (write.bb == bb && write.version == version && write.next == Access::kNone) {
      write.next = access;
    }
  }
}

// Replaces a load of a slot by a copy of the register that holds the slot.
bool CrossBlockGuestContextOptimizer::ForwardRead(MachineBasicBlock* bb,
                                                  const Event& event,
                                                  size_t slot) {
  auto it = event.insn;
  auto* insn = *it;
  const auto access = GetContextAccess(insn);
  const MachineReg dst = insn->RegAt(0);
  if (const int32_t index = Block(bb).out[slot].holder; index >= 0) {
    const Holder& holder = holders_[index];
    if (holder.reg == kInvalidMachineReg) {
      if (access.is_simd || access.size != 8) {
        return false;
      }
      *it = ir_->NewInsn<MovqRegImm>(dst, holder.constant);
      return true;
    }
    const auto* info = Info(holder.reg);
    if (holder.access.is_simd == access.is_simd && holder.access.size >= access.size &&
        info->num_seen_defs == holder.num_seen_defs && ExtendLifetime(holder.reg, event.position)) {
      // MOVSD from memory zeroes the upper half; the holder may contain a full
      // vector or, behind a scalar store, a stale upper half. Within one block
      // scalar code doesn't mind, and always got the plain register.
      if (access.is_simd && access.size == 8 && holder.bb != bb &&
          !(holder.access.size == 8 && holder.is_zero_extended)) {
        *it = ir_->NewInsn<MovqXRegXReg>(dst, holder.reg);
      } else {
        *it = ir_->NewInsn<Copy>(dst, holder.reg, insn->RegKindAt(0).RegClass());
      }
      return true;
    }
  }
  if (const auto* info = Info(dst)) {
    // The load has defined the register by then, but isn't counted yet.
    StateToChange(&Block(bb))[slot].holder = holders_.size();
    holders_.push_back({.reg = dst,
                        .constant = 0,
                        .access = access,
                        .num_seen_defs = info->num_seen_defs + 1,
                        .bb = bb,
                        .is_zero_extended = true});
  }
  return false;
}

void CrossBlockGuestContextOptimizer::VisitBlock(MachineBasicBlock* bb) {
  EnterBlock(bb);
  auto& block = Block(bb);
  for (size_t event_index = block.events_begin; event_index < block.events_end; event_index++) {
    const auto& event = events_[event_index];
    if (event.def) {
      event.def->num_seen_defs++;
      continue;
    }
    const auto& range = event.range;
    const int slot = range.is_get || range.is_put ? slot_by_disp_[range.begin] : -1;
    bool is_forwarded = false;
    if (slot >= 0 && range.is_get && !block.is_resume_exit) {
      is_forwarded = ForwardRead(bb, event, slot);
    }
    const bool one_slot = slot >= 0 && !have_overlaps_;
    const size_t end_slot = is_forwarded ? 0 : one_slot ? slot + 1 : slots_.size();
    for (size_t i = one_slot ? slot : 0; i < end_slot; i++) {
      if (range.end <= slots_[i].disp || range.begin >= slots_[i].disp + slots_[i].size) {
        continue;
      }
      const bool overwrites = range.is_put && range.begin <= slots_[i].disp &&
                              range.end >= slots_[i].disp + slots_[i].size;
      RecordAccess(bb, i, overwrites ? Access::kWrite : Access::kRead, block.out[i].version);
      if (!range.is_get) {
        StateToChange(&block)[i] = {.version = num_versions_++};
      }
    }

    if (slot >= 0 && range.is_put) {
      const auto* insn = *event.insn;
      const bool has_reg = insn->opcode() != kMachineOpMovqMemBaseDispImm;
      const auto* info = has_reg ? Info(insn->RegAt(1)) : nullptr;
      if (info || !has_reg) {
        StateToChange(&block)[slot].holder = holders_.size();
        holders_.push_back({.reg = has_reg ? insn->RegAt(1) : kInvalidMachineReg,
                            .constant = has_reg ? 0 : AsMachineInsnX86_64(insn)->imm(),
                            .access = GetContextAccess(insn),
                            .num_seen_defs = info ? info->num_seen_defs : 0,
                            .bb = bb,
                            .is_zero_extended = false});
      }
      // The register must keep its value: all its definitions are behind, in one
      // block, which then dominates every place this write alone reaches.
      const bool is_stable =
          !has_reg || (info && info->num_defs == info->num_seen_defs && info->def_bb);
      last_writes_[slot] = writes_.size();
      writes_.push_back({.bb = bb,
                         .insn = event.insn,
                         .slot = static_cast<size_t>(slot),
                         .version = block.out[slot].version,
                         .is_movable = is_stable && !block.is_resume_exit &&
                                       range.end - range.begin == slots_[slot].size});
    }
  }
}

void CrossBlockGuestContextOptimizer::ComputeLiveness(const MachineBasicBlockList& rpo) {
  for (auto* bb : rpo) {
    Block(bb).needed_in.set();
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto it = rpo.rbegin(); it != rpo.rend(); ++it) {
      auto& block = Block(*it);
      SlotSet live, needed;
      needed.set();
      if ((*it)->out_edges().empty()) {
        live.set();
      }
      for (auto* edge : (*it)->out_edges()) {
        const auto& next = Block(edge->dst());
        live |= next.live_in;
        if (!next.is_resume_exit) {
          needed &= next.needed_in;
        }
      }
      live = (live & ~block.first_writes) | block.first_reads;
      needed = (needed & ~block.first_writes) | block.first_reads;
      if (live != block.live_in || needed != block.needed_in) {
        block.live_in = live;
        block.needed_in = needed;
        // Without loops, all successors come first.
        changed = have_loops_;
      }
    }
  }
}

void CrossBlockGuestContextOptimizer::SinkWrite(const Write& write, uint32_t mark) {
  if (write.next == Access::kWrite) {
    write.bb->insn_list().erase(write.insn);
    return;
  }
  // If the region ends in this block, its exit reads the slot.
  if (!write.is_movable || write.next == Access::kRead || write.bb->out_edges().empty()) {
    return;
  }
  bool is_dead_on_some_path = false;
  size_t num_resume_exits = 0;
  uint32_t last_position = 0;
  points_.clear();
  worklist_.clear();
  worklist_.push_back(write.bb);
  while (!worklist_.empty()) {
    auto* bb = worklist_.back();
    worklist_.pop_back();
    for (auto* edge : bb->out_edges()) {
      auto* next = edge->dst();
      auto& block = Block(next);
      if (block.in[write.slot].version != write.version) {
        // Other definitions arrive here as well.
        if (!block.live_in[write.slot]) {
          is_dead_on_some_path = true;
        } else {
          // There are no critical edges.
          CHECK_EQ(bb->out_edges().size(), 1);
          points_.push_back({bb, /*at_end=*/true});
          last_position = std::max(last_position, Block(bb).end - 1);
        }
        continue;
      }
      if (block.walk_mark == mark) {
        continue;
      }
      block.walk_mark = mark;
      if (block.first_writes[write.slot]) {
        is_dead_on_some_path |= !block.is_resume_exit;
      } else if (block.is_resume_exit || block.needed_in[write.slot]) {
        num_resume_exits += block.is_resume_exit;
        points_.push_back({next, /*at_end=*/false});
        last_position = std::max(last_position, block.begin);
      } else {
        worklist_.push_back(next);
      }
    }
  }

  const size_t num_other_points = points_.size() - num_resume_exits;
  if ((!is_dead_on_some_path && num_other_points != 0) || num_resume_exits > kMaxResumeExits ||
      num_other_points > kMaxOtherPoints) {
    return;
  }
  auto* insn = *write.insn;
  if (!points_.empty() && insn->opcode() != kMachineOpMovqMemBaseDispImm &&
      !ExtendLifetime(insn->RegAt(1), last_position)) {
    return;
  }
  for (const auto& point : points_) {
    auto& insns = point.bb->insn_list();
    insns.insert(point.at_end ? std::prev(insns.end()) : insns.begin(), ir_->CloneInsn(insn));
  }
  write.bb->insn_list().erase(write.insn);
}

void CrossBlockGuestContextOptimizer::Run() {
  auto rpo = GetReversePostOrderBBList(ir_);
  CollectEvents(rpo);
  if (slots_.empty() || slots_.size() > kMaxSlots) {
    return;
  }
  FindOverlaps();
  ComputeLifetimes(rpo);
  last_writes_.resize(slots_.size(), -1);
  for (auto* bb : rpo) {
    VisitBlock(bb);
  }
  ComputeLiveness(rpo);
  for (size_t i = 0; i < writes_.size(); i++) {
    SinkWrite(writes_[i], i + 1);
  }
}

}  // namespace

void OptimizeGuestContextAcrossBlocks(MachineIR* machine_ir,
                                      const OptimizeCrossBlockParams& params) {
  CrossBlockGuestContextOptimizer(machine_ir, params).Run();
}

}  // namespace berberis::x86_64
