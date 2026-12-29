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

#include "berberis/backend/x86_64/guest_flags_optimizer.h"

#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <optional>
#include <utility>

#include "berberis/backend/x86_64/guest_context_analysis.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_analysis.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/checks.h"
#include "berberis/guest_state/guest_state_arch.h"

namespace berberis::x86_64 {

namespace {

using Cond = CodeEmitter::Condition;

constexpr int32_t kFlagsDisp = offsetof(ThreadState, cpu.flags);

// The guest state a compare can be rebuilt from: x0-x30, sp and the flags.
constexpr size_t kSpSlot = kNumGuestRegs;
constexpr size_t kFlagsSlot = kNumGuestRegs + 1;
constexpr size_t kNumSlots = kNumGuestRegs + 2;

constexpr int32_t SlotDisp(size_t slot) {
  return slot == kFlagsSlot ? kFlagsDisp
         : slot == kSpSlot  ? static_cast<int32_t>(offsetof(ThreadState, cpu.sp))
                            : static_cast<int32_t>(offsetof(ThreadState, cpu.x) + slot * 8);
}

constexpr int32_t SlotSize(size_t slot) {
  return slot == kFlagsSlot ? 2 : 8;
}

struct SlotRange {
  size_t begin;
  size_t end;
};

// The slots the access can touch. The caller still has to compare their bytes.
SlotRange GetSlots(const GuestContextRange& access) {
  constexpr int32_t kRegsDisp = offsetof(ThreadState, cpu.x);
  if (access.begin == access.end) {
    return {0, 0};
  }
  if ((access.is_get || access.is_put) && access.end <= SlotDisp(kSpSlot - 1) + 8) {
    const size_t slot = (access.begin - kRegsDisp) / 8;
    return {slot, slot + 1};
  }
  for (size_t slot : {kSpSlot, kFlagsSlot}) {
    if (access.begin >= SlotDisp(slot) && access.end <= SlotDisp(slot) + SlotSize(slot)) {
      return {slot, slot + 1};
    }
  }
  if (access.begin >= std::max(SlotDisp(kSpSlot) + 8, kFlagsDisp + 2)) {
    return {0, 0};
  }
  return {0, kNumSlots};
}

enum class Access : uint8_t { kNone, kRead, kWrite };

// How the host flags behind a store of cpu.flags were produced.
struct FlagSource {
  enum Kind : uint8_t {
    kUnknown,  // only the packed value exists
    kConst,    // the packed value is `constant`
    kSub,      // CMP/SUB lhs, rhs; the carry is inverted
    kAdd,      // ADD lhs, rhs
    kTest,     // TEST/AND lhs, rhs
  };
  Kind kind = kUnknown;
  bool wide = false;
  uint16_t constant = 0;
  // Any of them may be invalid. `result` is the register an ADD, SUB or AND
  // left its result in; a comparison has none.
  MachineReg lhs;
  MachineReg rhs;  // invalid: use `imm`
  MachineReg result;
  int32_t imm = 0;
  MachineReg host_flags;
};

struct FlagStore {
  MachineBasicBlock* bb;
  // [first, store] is the AND, the optional XOR and the store.
  MachineInsnList::iterator first;
  MachineInsnList::iterator store;
  // The matching ReadFlags; in the predecessor if a fused B.cond separates them.
  MachineBasicBlock* read_bb = nullptr;
  MachineInsnList::iterator read;
  // The instruction whose host flags ReadFlags captures, if in the same block.
  // Its carry is the inverted ARM carry with is_sub.
  MachineInsnList::iterator setter;
  bool is_sub = false;
  bool is_removed = false;
  // Another instruction reads the packed value from its register.
  bool is_copied = false;
  FlagSource source;
  uint32_t version;
  // The next access of cpu.flags in the same block.
  Access next = Access::kNone;
};

struct SinkPoint {
  MachineBasicBlock* bb;
  // Before the terminator rather than at the beginning.
  bool at_end;
};

bool IsFlagsLoad(const berberis::MachineInsn* insn) {
  return insn->opcode() == kMachineOpMovwRegMemBaseDisp && insn->RegAt(1) == kCPUStatePointer &&
         static_cast<int32_t>(AsMachineInsnX86_64(insn)->disp()) == kFlagsDisp;
}

bool IsFlagsStore(const berberis::MachineInsn* insn) {
  return insn->opcode() == kMachineOpMovwMemBaseDispReg && insn->RegAt(0) == kCPUStatePointer &&
         static_cast<int32_t>(AsMachineInsnX86_64(insn)->disp()) == kFlagsDisp;
}

// Predicates of the packed NZCV that a single test of the frontend decides.
enum Predicate : uint8_t { kZ, kC, kN, kV, kNotEqualNV, kZOrNotEqualNV, kCAndNotZ };

struct FlagsTest {
  Predicate predicate;
  // Whether the test sets ZF if the predicate holds, or clears it.
  bool sets_zero;
  // How many operands read the loaded value.
  uint32_t num_uses;
  MachineReg host_flags;
  // The instruction behind the test.
  MachineInsnList::iterator reader;
};

// Recognizes the tests of a value loaded from cpu.flags that EmitHostCondition
// emits right behind the load.
std::optional<FlagsTest> MatchFlagsTest(MachineInsnList& insns, MachineInsnList::iterator load) {
  const MachineReg value = (*load)->RegAt(0);
  auto it = std::next(load);
  auto next = [&](MachineOpcode opcode, MachineReg reg) -> const MachineInsnX86_64* {
    if (it == insns.end() || (*it)->opcode() != opcode ||
        (reg != kInvalidMachineReg && (*it)->RegAt(0) != reg)) {
      return nullptr;
    }
    return AsMachineInsnX86_64(*it++);
  };
  if (const auto* copy = next(kMachineOpMovlRegReg, kInvalidMachineReg)) {
    // Fold N ^ V into the bit of N.
    const MachineReg folded = copy->RegAt(0);
    const auto* shift = next(kMachineOpShllRegImm, folded);
    const auto* fold = next(kMachineOpXorlRegReg, folded);
    const auto* test = next(kMachineOpTestwRegImm, folded);
    if (copy->RegAt(1) != value || !shift || !fold || !test ||
        shift->imm() != kFlagNegativeBit - kFlagOverflowBit || fold->RegAt(1) != value) {
      return std::nullopt;
    }
    switch (static_cast<uint16_t>(test->imm())) {
      case CPUState::kFlagNegative:
        return FlagsTest{kNotEqualNV, false, 2, test->RegAt(1), it};
      case CPUState::kFlagNegative | CPUState::kFlagZero:
        return FlagsTest{kZOrNotEqualNV, false, 2, test->RegAt(1), it};
      default:
        return std::nullopt;
    }
  }
  if (const auto* test = next(kMachineOpTestwRegImm, value)) {
    switch (static_cast<uint16_t>(test->imm())) {
      case CPUState::kFlagZero:
        return FlagsTest{kZ, false, 1, test->RegAt(1), it};
      case CPUState::kFlagCarry:
        return FlagsTest{kC, false, 1, test->RegAt(1), it};
      case CPUState::kFlagNegative:
        return FlagsTest{kN, false, 1, test->RegAt(1), it};
      case CPUState::kFlagOverflow:
        return FlagsTest{kV, false, 1, test->RegAt(1), it};
      default:
        return std::nullopt;
    }
  }
  const auto* mask = next(kMachineOpAndlRegImm, value);
  const auto* compare = next(kMachineOpCmplRegImm, value);
  if (!mask || !compare || compare->imm() != CPUState::kFlagCarry ||
      mask->imm() != (CPUState::kFlagCarry | CPUState::kFlagZero)) {
    return std::nullopt;
  }
  return FlagsTest{kCAndNotZ, true, 2, compare->RegAt(1), it};
}

bool EvaluatePredicate(Predicate predicate, uint16_t nzcv) {
  const bool n = nzcv & CPUState::kFlagNegative;
  const bool z = nzcv & CPUState::kFlagZero;
  const bool c = nzcv & CPUState::kFlagCarry;
  const bool v = nzcv & CPUState::kFlagOverflow;
  switch (predicate) {
    case kZ:
      return z;
    case kC:
      return c;
    case kN:
      return n;
    case kV:
      return v;
    case kNotEqualNV:
      return n != v;
    case kZOrNotEqualNV:
      return z || n != v;
    case kCAndNotZ:
      return c && !z;
  }
}

class GuestFlagsOptimizer {
 public:
  explicit GuestFlagsOptimizer(MachineIR* ir)
      : ir_(ir),
        num_vregs_(ir->NumVReg()),
        blocks_(ir->arena()),
        vregs_(ir->arena()),
        context_insns_(ir->arena()),
        stores_(ir->arena()),
        points_(ir->arena()),
        worklist_(ir->arena()) {}

  void Run();

 private:
  struct VRegInfo {
    uint32_t num_defs = 0;
    uint32_t num_uses = 0;
    // The block of all definitions, or null if there are several.
    const MachineBasicBlock* def_bb = nullptr;
    // The position of the last definition.
    uint32_t last_def = 0;
    // The value also was in this guest register slot at that version.
    int16_t slot = -1;
    uint32_t slot_version = 0;
    // The first definition.
    const berberis::MachineInsn* def = nullptr;
  };

  // An instruction that may access the guest context, and its position.
  struct ContextInsn {
    MachineInsnList::iterator it;
    uint32_t position;
  };

  struct BlockInfo {
    // The range of context_insns_.
    uint32_t context_insns_begin = 0;
    uint32_t context_insns_end = 0;
    // Version of every slot at the beginning and the end of the block. Equal
    // versions mean that the same definition reaches both places on every path.
    // Null until the block is visited.
    const uint32_t* in = nullptr;
    uint32_t* out = nullptr;
    uint32_t walked = 0;
    Access first_access = Access::kNone;
    // cpu.flags is read before it is written on some path that doesn't take a
    // resume exit.
    bool live_in = false;
    // The same on every such path.
    bool needed_in = true;
    // Whether some path reaches a read or any exit, resume exits included, before
    // the next write.
    bool observed_in = false;
    // Entered from a block behind it.
    bool is_loop_head = false;
    bool is_resume_exit = false;
  };

  // The versions of cpu.flags that stores_ define start here, in the same order.
  static constexpr uint32_t kFirstStoreVersion = uint32_t{1} << 31;

  VRegInfo* Info(MachineReg reg) {
    return reg.IsVReg() && reg.GetVRegIndex() < num_vregs_ ? &vregs_[reg.GetVRegIndex()] : nullptr;
  }
  BlockInfo& Info(const MachineBasicBlock* bb) { return blocks_[bb->id()]; }
  // The store that wrote the current value of cpu.flags, or null.
  FlagStore* CurrentStore(const uint32_t* versions) {
    const uint32_t version = versions[kFlagsSlot];
    return version >= kFirstStoreVersion ? &stores_[version - kFirstStoreVersion] : nullptr;
  }

  bool HasFlagStore() const;
  void CollectInsns();
  const uint32_t* EnterBlock(const MachineBasicBlock* bb);
  void VisitBlock(MachineBasicBlock* bb);
  void VisitInsn(MachineBasicBlock* bb, MachineInsnList::iterator it, uint32_t* versions);
  bool IsStable(MachineReg reg);
  FlagStore MatchStore(MachineBasicBlock* bb, MachineInsnList::iterator store);
  FlagSource MatchSource(const berberis::MachineInsn* setter, MachineReg host_flags, bool is_sub);
  bool AreHostFlagsIntact(const FlagStore& store, MachineInsnList::iterator pos);
  bool FuseReader(MachineBasicBlock* bb, MachineInsnList::iterator load, const uint32_t* versions);
  void FuseCarryReader(MachineBasicBlock* bb,
                       MachineInsnList::iterator load,
                       MachineInsnList::iterator reader,
                       bool wants_inverted_carry,
                       MachineReg reader_flags,
                       const uint32_t* versions);
  void MoveStoreBehind(FlagStore& store, MachineInsnList::iterator reader, bool was_next_to_load);
  bool CopyPackedFlags(MachineBasicBlock* bb,
                       MachineInsnList::iterator load,
                       const uint32_t* versions);

  MachineReg Resolve(MachineReg reg,
                     MachineBasicBlock* bb,
                     MachineInsnList::iterator pos,
                     const uint32_t* versions);
  bool IsInSlot(MachineReg reg, const uint32_t* versions);
  // Which flags of the original instruction EmitCompare has to reproduce.
  enum Needed : uint8_t { kAllFlags, kZeroAndSign, kCarry };
  void EmitCompare(const FlagSource& source,
                   MachineBasicBlock* bb,
                   MachineInsnList::iterator pos,
                   const uint32_t* versions,
                   Needed needed);
  void EmitStore(const FlagSource& source,
                 MachineBasicBlock* bb,
                 MachineInsnList::iterator pos,
                 const uint32_t* versions);

  void ComputeLiveness(const MachineBasicBlockList& rpo);
  void SinkStore(FlagStore& store, uint32_t mark);
  void RemoveStore(FlagStore& store);

  // Repeating a compare in more places than this costs more code than it saves.
  static constexpr size_t kMaxResumeExits = 16;
  static constexpr size_t kMaxOtherPoints = 4;

  MachineIR* ir_;
  const size_t num_vregs_;
  ArenaVector<BlockInfo> blocks_;
  ArenaVector<VRegInfo> vregs_;
  ArenaVector<ContextInsn> context_insns_;
  // Where the walk over the blocks is.
  const MachineBasicBlock* current_bb_ = nullptr;
  uint32_t current_position_ = 0;
  // Not fused if it is a load: see MoveStoreBehind.
  MachineInsnList::iterator behind_moved_store_;
  // Version 0 is the value at the region entry.
  uint32_t next_version_ = 1;
  ArenaVector<FlagStore> stores_;
  ArenaVector<SinkPoint> points_;
  ArenaVector<MachineBasicBlock*> worklist_;
};

bool GuestFlagsOptimizer::HasFlagStore() const {
  for (const auto* bb : ir_->bb_list()) {
    if (std::any_of(bb->insn_list().begin(), bb->insn_list().end(), IsFlagsStore)) {
      return true;
    }
  }
  return false;
}

void GuestFlagsOptimizer::CollectInsns() {
  uint32_t position = 0;
  for (auto* bb : ir_->bb_list()) {
    Info(bb).context_insns_begin = context_insns_.size();
    for (auto it = bb->insn_list().begin(); it != bb->insn_list().end(); ++it, ++position) {
      const auto* insn = *it;
      bool may_access_context =
          insn->opcode() == kMachineOpCallImm || insn->recovery_pc() != kNullGuestAddr;
      for (int i = 0; i < insn->NumRegOperands(); i++) {
        may_access_context |= insn->RegAt(i) == kCPUStatePointer;
        auto* info = Info(insn->RegAt(i));
        if (!info) {
          continue;
        }
        if (insn->RegKindAt(i).IsDef()) {
          info->def_bb = info->num_defs == 0 || info->def_bb == bb ? bb : nullptr;
          if (info->num_defs++ == 0) {
            info->def = insn;
          }
          info->last_def = position;
        }
        if (insn->RegKindAt(i).IsInput()) {
          info->num_uses++;
        }
      }
      if (may_access_context) {
        context_insns_.push_back({it, position});
      }
    }
    Info(bb).context_insns_end = context_insns_.size();
  }
}

// A stable register keeps its value wherever the current point dominates: every
// definition is behind, in one block that itself dominates the current point.
bool GuestFlagsOptimizer::IsStable(MachineReg reg) {
  const auto* info = Info(reg);
  if (!info || !info->def_bb) {
    return false;
  }
  return info->def_bb == current_bb_ ? info->last_def < current_position_
                                     : Info(info->def_bb).out != nullptr;
}

// Returns the versions at the beginning of the block.
const uint32_t* GuestFlagsOptimizer::EnterBlock(const MachineBasicBlock* bb) {
  const auto& edges = bb->in_edges();
  if (edges.size() == 1 && Info(edges.front()->src()).out) {
    return Info(edges.front()->src()).out;
  }
  auto* in = NewArrayInArena<uint32_t>(ir_->arena(), kNumSlots);
  if (edges.empty()) {
    std::fill_n(in, kNumSlots, 0);  // The region entry.
    return in;
  }
  const uint32_t* first = Info(edges.front()->src()).out;
  bool differs[kNumSlots] = {};
  for (const auto* edge : edges) {
    const uint32_t* out = Info(edge->src()).out;
    if (!out) {
      Info(bb).is_loop_head = true;
      std::fill_n(differs, kNumSlots, true);
      break;
    }
    for (size_t slot = 0; slot < kNumSlots; slot++) {
      differs[slot] |= out[slot] != first[slot];
    }
  }
  for (size_t slot = 0; slot < kNumSlots; slot++) {
    in[slot] = differs[slot] ? next_version_++ : first[slot];
  }
  return in;
}

bool ReadsHostFlags(const berberis::MachineInsn* insn, MachineReg host_flags) {
  for (int i = 0; i < insn->NumRegOperands(); i++) {
    if (insn->RegAt(i) == host_flags && insn->RegKindAt(i).IsInput()) {
      return true;
    }
  }
  return false;
}

bool DefinesHostFlags(const berberis::MachineInsn* insn, MachineReg host_flags) {
  for (int i = 0; i < insn->NumRegOperands(); i++) {
    if (insn->RegAt(i) == host_flags && insn->RegKindAt(i).IsDef()) {
      return true;
    }
  }
  return false;
}

// Recognizes [ReadFlags raw], AND raw, XOR raw, MOVW [flags], raw.
FlagStore GuestFlagsOptimizer::MatchStore(MachineBasicBlock* bb, MachineInsnList::iterator store) {
  FlagStore result{.bb = bb, .first = store, .store = store};
  auto& insns = bb->insn_list();
  const MachineReg raw = (*store)->RegAt(1);
  const auto* info = Info(raw);
  if (!info) {
    return result;
  }
  if (info->num_defs == 1 && IsStable(raw) &&
      (info->def->opcode() == kMachineOpMovqRegImm ||
       info->def->opcode() == kMachineOpMovlRegImm)) {
    result.source.kind = FlagSource::kConst;
    result.source.constant = AsMachineInsnX86_64(info->def)->imm();
    return result;
  }

  auto it = store;
  auto is_previous = [&](MachineOpcode opcode, uint64_t imm) {
    if (it == insns.begin()) {
      return false;
    }
    const auto* insn = *std::prev(it);
    return insn->opcode() == opcode && insn->RegAt(0) == raw &&
           static_cast<uint32_t>(AsMachineInsnX86_64(insn)->imm()) == imm;
  };
  bool is_sub = false;
  if (is_previous(kMachineOpXorlRegImm, CPUState::kFlagCarry)) {
    is_sub = true;
    --it;
  }
  if (!is_previous(kMachineOpAndlRegImm, kFlagsNZCVMask)) {
    return result;
  }
  --it;

  auto first = it;
  auto* read_bb = bb;
  auto is_read = [&](const berberis::MachineInsn* insn) {
    return insn->opcode() == kMachineOpReadFlagsWithOverflow && insn->RegAt(0) == raw;
  };
  MachineInsnList::iterator read;
  if (first != insns.begin()) {
    read = std::prev(first);
    if (!is_read(*read)) {
      return result;
    }
  } else {
    // A fused B.cond: ReadFlags precedes the branch in the predecessor.
    if (bb->in_edges().size() != 1) {
      return result;
    }
    read_bb = bb->in_edges().front()->src();
    auto& pred_insns = read_bb->insn_list();
    auto rit = std::find_if(pred_insns.rbegin(), pred_insns.rend(), is_read);
    if (read_bb == bb || rit == pred_insns.rend()) {
      return result;
    }
    read = std::prev(rit.base());
  }
  result.first = first;
  result.read_bb = read_bb;
  result.read = read;
  result.is_sub = is_sub;
  const MachineReg host_flags = (*read)->RegAt(1);
  auto& read_insns = read_bb->insn_list();
  auto setter = std::find_if(std::make_reverse_iterator(read),
                             read_insns.rend(),
                             [&](const auto* insn) { return DefinesHostFlags(insn, host_flags); });
  if (setter == read_insns.rend()) {
    return result;
  }
  result.setter = std::prev(setter.base());
  result.source = MatchSource(*setter, host_flags, is_sub);

  // The edge taken on equality knows all four flags.
  const auto* last = read_bb->insn_list().back();
  if (read_bb != bb && last->opcode() == kMachineOpCondBranch &&
      (result.source.kind == FlagSource::kSub || result.source.kind == FlagSource::kTest)) {
    const auto* branch = static_cast<const CondBranch*>(last);
    if (branch->then_bb() != branch->else_bb() &&
        ((branch->cond() == Cond::kZero && branch->then_bb() == bb) ||
         (branch->cond() == Cond::kNotZero && branch->else_bb() == bb))) {
      const bool is_compare = result.source.kind == FlagSource::kSub;
      result.source.kind = FlagSource::kConst;
      result.source.constant = CPUState::kFlagZero | (is_compare ? CPUState::kFlagCarry : 0);
    }
  }
  return result;
}

FlagSource GuestFlagsOptimizer::MatchSource(const berberis::MachineInsn* setter,
                                            MachineReg host_flags,
                                            bool is_sub) {
  FlagSource source{.host_flags = host_flags};
  bool has_result = false;
  bool has_imm = false;
  switch (setter->opcode()) {
    case kMachineOpCmpqRegImm:
    case kMachineOpCmplRegImm:
      has_imm = true;
      [[fallthrough]];
    case kMachineOpCmpqRegReg:
    case kMachineOpCmplRegReg:
      source.kind = FlagSource::kSub;
      break;
    case kMachineOpSubqRegImm:
    case kMachineOpSublRegImm:
      has_imm = true;
      [[fallthrough]];
    case kMachineOpSubqRegReg:
    case kMachineOpSublRegReg:
      source.kind = FlagSource::kSub;
      has_result = true;
      break;
    case kMachineOpAddqRegImm:
    case kMachineOpAddlRegImm:
      has_imm = true;
      [[fallthrough]];
    case kMachineOpAddqRegReg:
    case kMachineOpAddlRegReg:
      source.kind = FlagSource::kAdd;
      has_result = true;
      break;
    case kMachineOpTestqRegReg:
    case kMachineOpTestlRegReg:
      source.kind = FlagSource::kTest;
      break;
    case kMachineOpAndqRegReg:
    case kMachineOpAndlRegReg:
      source.kind = FlagSource::kTest;
      has_result = true;
      break;
    default:
      return {};
  }
  if (is_sub != (source.kind == FlagSource::kSub) || setter->has_side_effects()) {
    return {};
  }
  switch (setter->opcode()) {
    case kMachineOpCmpqRegImm:
    case kMachineOpCmpqRegReg:
    case kMachineOpSubqRegImm:
    case kMachineOpSubqRegReg:
    case kMachineOpAddqRegImm:
    case kMachineOpAddqRegReg:
    case kMachineOpTestqRegReg:
    case kMachineOpAndqRegReg:
      source.wide = true;
      break;
    default:
      break;
  }
  if (has_imm) {
    source.imm = static_cast<int32_t>(AsMachineInsnX86_64(setter)->imm());
  } else {
    source.rhs = setter->RegAt(1);
    if (!IsStable(source.rhs)) {
      return {};
    }
  }
  const MachineReg first = setter->RegAt(0);
  if (!IsStable(first)) {
    return {};
  }
  if (!has_result) {
    source.lhs = first;
    return source;
  }
  if (first == source.rhs) {
    return {};
  }
  source.result = first;
  // The frontend copies the left operand, then operates on the copy in place.
  const auto* copy = Info(first)->def;
  if (Info(first)->num_defs == 2 &&
      ((copy->opcode() == kMachineOpCopy && copy->RegKindAt(0).RegClass() == &kGeneralReg64) ||
       (copy->opcode() == kMachineOpMovlRegReg && !source.wide)) &&
      IsStable(copy->RegAt(1))) {
    source.lhs = copy->RegAt(1);
  }
  return source;
}

bool GuestFlagsOptimizer::IsInSlot(MachineReg reg, const uint32_t* versions) {
  const auto* info = Info(reg);
  return info && info->slot >= 0 && versions[info->slot] == info->slot_version;
}

// Returns a register that holds the value of `reg` at `pos`. Reads the guest
// register that still holds it if there is one, so that a rarely taken path
// doesn't keep a host register occupied.
MachineReg GuestFlagsOptimizer::Resolve(MachineReg reg,
                                        MachineBasicBlock* bb,
                                        MachineInsnList::iterator pos,
                                        const uint32_t* versions) {
  const auto* info = Info(reg);
  if (IsInSlot(reg, versions)) {
    MachineReg result = ir_->AllocVReg();
    bb->insn_list().insert(
        pos,
        ir_->NewInsn<MovqRegOp>(result, {.base = kCPUStatePointer, .disp = SlotDisp(info->slot)}));
    return result;
  }
  if (info->num_defs == 1 && info->def->opcode() == kMachineOpMovqRegImm) {
    auto* insn = ir_->CloneInsn(info->def);
    MachineReg result = ir_->AllocVReg();
    insn->SetRegAt(0, result);
    bb->insn_list().insert(pos, insn);
    return result;
  }
  return reg;
}

// Leaves in source.host_flags the needed flags of the original instruction.
void GuestFlagsOptimizer::EmitCompare(const FlagSource& source,
                                      MachineBasicBlock* bb,
                                      MachineInsnList::iterator pos,
                                      const uint32_t* versions,
                                      Needed needed) {
  auto& insns = bb->insn_list();
  const MachineReg flags = source.host_flags;
  auto test = [&](MachineReg a, MachineReg b) {
    if (source.wide) {
      insns.insert(pos, ir_->NewInsn<TestqRegReg>(a, b, flags));
    } else {
      insns.insert(pos, ir_->NewInsn<TestlRegReg>(a, b, flags));
    }
  };
  const bool has_result = source.result != kInvalidMachineReg;
  const bool has_lhs = source.lhs != kInvalidMachineReg;
  const bool result_in_slot = has_result && IsInSlot(source.result, versions);
  // Prefer an operand the guest registers hold, then the left operand: it is
  // more likely to be needed anyway than a result nobody stored.
  const bool use_result =
      has_result &&
      (!has_lhs ||
       (result_in_slot && (needed == kZeroAndSign || !IsInSlot(source.lhs, versions))) ||
       (needed == kCarry && source.kind == FlagSource::kAdd));
  if (use_result && (needed == kZeroAndSign || source.kind == FlagSource::kTest)) {
    MachineReg result = Resolve(source.result, bb, pos, versions);
    test(result, result);
    return;
  }

  const MachineReg left = use_result ? source.result : source.lhs;
  MachineReg lhs = Resolve(left, bb, pos, versions);
  MachineReg rhs = source.rhs;
  if (rhs != kInvalidMachineReg) {
    rhs = rhs == left ? lhs : Resolve(rhs, bb, pos, versions);
  }
  auto add = [&](MachineReg dst) {
    if (rhs != kInvalidMachineReg) {
      if (source.wide) {
        insns.insert(pos, ir_->NewInsn<AddqRegReg, kNoSSA>(dst, rhs, flags));
      } else {
        insns.insert(pos, ir_->NewInsn<AddlRegReg, kNoSSA>(dst, rhs, flags));
      }
    } else if (source.wide) {
      insns.insert(pos, ir_->NewInsn<AddqRegImm, kNoSSA>(dst, source.imm, flags));
    } else {
      insns.insert(pos, ir_->NewInsn<AddlRegImm, kNoSSA>(dst, source.imm, flags));
    }
  };
  auto sub = [&](MachineReg dst) {
    if (rhs != kInvalidMachineReg) {
      if (source.wide) {
        insns.insert(pos, ir_->NewInsn<SubqRegReg, kNoSSA>(dst, rhs, flags));
      } else {
        insns.insert(pos, ir_->NewInsn<SublRegReg, kNoSSA>(dst, rhs, flags));
      }
    } else if (source.wide) {
      insns.insert(pos, ir_->NewInsn<SubqRegImm, kNoSSA>(dst, source.imm, flags));
    } else {
      insns.insert(pos, ir_->NewInsn<SublRegImm, kNoSSA>(dst, source.imm, flags));
    }
  };
  auto compare = [&] {
    if (rhs != kInvalidMachineReg) {
      if (source.wide) {
        insns.insert(pos, ir_->NewInsn<CmpqRegReg>(lhs, rhs, flags));
      } else {
        insns.insert(pos, ir_->NewInsn<CmplRegReg>(lhs, rhs, flags));
      }
    } else if (source.wide) {
      insns.insert(pos, ir_->NewInsn<CmpqRegImm>(lhs, source.imm, flags));
    } else {
      insns.insert(pos, ir_->NewInsn<CmplRegImm>(lhs, source.imm, flags));
    }
  };
  if (use_result && needed == kCarry && source.kind == FlagSource::kAdd) {
    // A sum is less than its addends exactly if the addition carried.
    compare();
    return;
  }
  if (use_result || source.kind == FlagSource::kAdd) {
    MachineReg copy = ir_->AllocVReg();
    insns.insert(pos, ir_->NewInsn<Copy>(copy, lhs, kMeta<&kGeneralReg64>));
    lhs = copy;
  }
  switch (source.kind) {
    case FlagSource::kSub:
      if (use_result) {
        // Adding the subtrahend back carries exactly if subtracting it borrowed.
        add(lhs);
        if (needed == kCarry) {
          return;
        }
      }
      compare();
      return;
    case FlagSource::kAdd:
      if (use_result) {
        sub(lhs);
      }
      add(lhs);
      return;
    case FlagSource::kTest:
      test(lhs, rhs);
      return;
    case FlagSource::kUnknown:
    case FlagSource::kConst:
      break;
  }
  CHECK(false);
}

void GuestFlagsOptimizer::EmitStore(const FlagSource& source,
                                    MachineBasicBlock* bb,
                                    MachineInsnList::iterator pos,
                                    const uint32_t* versions) {
  auto& insns = bb->insn_list();
  MachineReg raw = ir_->AllocVReg();
  if (source.kind == FlagSource::kConst) {
    insns.insert(pos, ir_->NewInsn<MovqRegImm>(raw, source.constant));
  } else {
    EmitCompare(source, bb, pos, versions, kAllFlags);
    insns.insert(pos, ir_->NewInsn<ReadFlagsWithOverflow>(raw, source.host_flags));
    insns.insert(pos,
                 ir_->NewInsn<AndlRegImm, kNoSSA>(
                     raw, static_cast<int32_t>(kFlagsNZCVMask), source.host_flags));
    if (source.kind == FlagSource::kSub) {
      insns.insert(pos,
                   ir_->NewInsn<XorlRegImm, kNoSSA>(
                       raw, static_cast<int32_t>(CPUState::kFlagCarry), source.host_flags));
    }
  }
  insns.insert(pos, ir_->NewInsn<MovwOpReg>({.base = kCPUStatePointer, .disp = kFlagsDisp}, raw));
}

// If the instructions starting at `load` test cpu.flags for a conditional branch
// or move the way the frontend does, and one known compare produced the flags,
// repeats the compare instead and returns true. The load is gone then.
bool GuestFlagsOptimizer::FuseReader(MachineBasicBlock* bb,
                                     MachineInsnList::iterator load,
                                     const uint32_t* versions) {
  auto& insns = bb->insn_list();
  if (!CurrentStore(versions)) {
    return false;
  }
  auto& store = *CurrentStore(versions);
  const FlagSource& source = store.source;
  const MachineReg value = (*load)->RegAt(0);
  const auto* info = Info(value);
  const bool is_known = source.kind != FlagSource::kUnknown && source.kind != FlagSource::kConst;
  const bool is_intact = AreHostFlagsIntact(store, load);
  if ((!is_known && !is_intact) || !info || info->num_defs > 2) {
    return false;
  }
  if (info->num_uses == 1) {
    // ADC, SBC: set the host carry, or its inverse, from the ARM carry.
    auto it = std::next(load);
    if (it != insns.end() && (*it)->opcode() == kMachineOpBtqRegImm && (*it)->RegAt(0) == value &&
        AsMachineInsnX86_64(*it)->imm() == static_cast<uint64_t>(kFlagCarryBit)) {
      const MachineReg host_flags = (*it)->RegAt(1);
      ++it;
      const bool is_inverted = it != insns.end() && (*it)->opcode() == kMachineOpCmc;
      it = is_inverted ? std::next(it) : it;
      if (it == insns.end() || !ReadsHostFlags(*it, host_flags)) {
        return false;
      }
      FuseCarryReader(bb, load, it, is_inverted, host_flags, versions);
      return true;
    }
  }
  const auto test = MatchFlagsTest(insns, load);
  if (!test || test->reader == insns.end() || info->num_uses != test->num_uses) {
    return false;
  }
  const auto reader = test->reader;
  const bool is_branch = (*reader)->opcode() == kMachineOpCondBranch;
  if ((!is_branch && (*reader)->opcode() != kMachineOpCmovqRegReg) ||
      (*reader)->RegAt((*reader)->NumRegOperands() - 1) != test->host_flags) {
    return false;
  }
  const Cond cond = is_branch ? static_cast<const CondBranch*>(*reader)->cond()
                              : AsMachineInsnX86_64(*reader)->cond();
  if (cond != Cond::kZero && cond != Cond::kNotZero) {
    return false;
  }

  // The host condition for the predicate being true.
  const bool is_sub = store.is_sub;
  Cond host_cond;
  Needed needed = kAllFlags;
  switch (test->predicate) {
    case kZ:
      host_cond = Cond::kZero;
      needed = kZeroAndSign;
      break;
    case kC:
      host_cond = is_sub ? Cond::kNotCarry : Cond::kCarry;
      needed = kCarry;
      break;
    case kN:
      host_cond = Cond::kSign;
      needed = kZeroAndSign;
      break;
    case kV:
      host_cond = Cond::kOverflow;
      break;
    case kNotEqualNV:
      host_cond = Cond::kLess;
      break;
    case kZOrNotEqualNV:
      host_cond = Cond::kLessEqual;
      break;
    case kCAndNotZ:
      // x86 has no single condition for CF && !ZF.
      if (!is_sub) {
        return false;
      }
      host_cond = Cond::kAbove;
      break;
  }
  if ((cond == Cond::kZero) != test->sets_zero) {
    host_cond = ToReverseCond(host_cond);
  }
  // A branch ends the block, so there is no place behind it for the store.
  const bool use_intact = is_intact && !is_branch;
  if (!use_intact && !is_known) {
    return false;
  }
  if (!use_intact) {
    FlagSource local = source;
    local.host_flags = test->host_flags;
    EmitCompare(local, bb, load, versions, needed);
  }
  const bool is_next_to_store = load == std::next(store.store);
  insns.erase(load, reader);
  if (use_intact) {
    MoveStoreBehind(store, reader, is_next_to_store);
  }
  if (is_branch) {
    static_cast<CondBranch*>(*reader)->set_cond(host_cond);
  } else {
    AsMachineInsnX86_64(*reader)->set_cond(host_cond);
  }
  return true;
}

// Whether the host flags an earlier instruction of the block set, and which the
// store packs, still exist at `pos`: only the packing itself overwrites them.
bool GuestFlagsOptimizer::AreHostFlagsIntact(const FlagStore& store,
                                             MachineInsnList::iterator pos) {
  if (store.read_bb != store.bb || store.setter == MachineInsnList::iterator{} || store.is_copied) {
    return false;
  }
  const MachineReg host_flags = (*store.read)->RegAt(1);
  constexpr int kMaxDistance = 64;
  auto it = std::next(store.setter);
  for (int n = 0; it != pos; ++n, ++it) {
    if (n == kMaxDistance || it == store.bb->insn_list().end()) {
      return false;
    }
    if (it == store.first) {
      it = store.store;
    } else if (DefinesHostFlags(*it, host_flags)) {
      return false;
    }
  }
  return true;
}

// Moves the AND, XOR and store of cpu.flags behind an instruction that uses the
// host flags they overwrite.
void GuestFlagsOptimizer::MoveStoreBehind(FlagStore& store,
                                          MachineInsnList::iterator reader,
                                          bool was_next_to_load) {
  auto& insns = store.bb->insn_list();
  insns.splice(std::next(reader), insns, store.first, std::next(store.store));
  if (!was_next_to_load) {
    return;
  }
  // TODO: Lift two limits that nothing requires: the results of this reader never
  // count as stable, and a load right behind the store is copied but not fused.
  for (int i = 0; i < (*reader)->NumRegOperands(); i++) {
    if (auto* info = Info((*reader)->RegAt(i)); info && (*reader)->RegKindAt(i).IsDef()) {
      info->def_bb = nullptr;
    }
  }
  behind_moved_store_ = std::next(store.store);
}

// Replaces a load of cpu.flags that can't be fused by a copy of the value an
// earlier instruction of the block stored. Returns true if it did.
bool GuestFlagsOptimizer::CopyPackedFlags(MachineBasicBlock* bb,
                                          MachineInsnList::iterator load,
                                          const uint32_t* versions) {
  if (!CurrentStore(versions)) {
    return false;
  }
  auto& store = *CurrentStore(versions);
  if (store.bb != bb || !IsStable((*store.store)->RegAt(1))) {
    return false;
  }
  const MachineReg packed = (*store.store)->RegAt(1);
  Info(packed)->num_uses++;
  store.is_copied = true;
  *load = ir_->NewInsn<Copy>((*load)->RegAt(0), packed, (*load)->RegKindAt(0).RegClass());
  return true;
}

// Makes the ADC or SBB `reader` take the carry of the instruction that produced
// it, or of a repeated compare, instead of loading cpu.flags and testing a bit.
void GuestFlagsOptimizer::FuseCarryReader(MachineBasicBlock* bb,
                                          MachineInsnList::iterator load,
                                          MachineInsnList::iterator reader,
                                          bool wants_inverted_carry,
                                          MachineReg reader_flags,
                                          const uint32_t* versions) {
  auto& insns = bb->insn_list();
  auto& store = *CurrentStore(versions);
  const bool is_intact = AreHostFlagsIntact(store, load);
  const bool is_next_to_store = load == std::next(store.store);
  if (!is_intact) {
    FlagSource local = store.source;
    local.host_flags = reader_flags;
    EmitCompare(local, bb, load, versions, kCarry);
  }
  insns.erase(load, reader);
  if (store.is_sub != wants_inverted_carry) {
    insns.insert(reader, ir_->NewInsn<Cmc, kNoSSA>(reader_flags));
  }
  if (is_intact) {
    auto next = std::next(reader);
    if (next != insns.end() && (*next)->opcode() == kMachineOpReadFlagsWithOverflow) {
      // ADCS, SBCS: its own flags replace the ones stored before.
      RemoveStore(store);
      store.is_removed = true;
    } else {
      MoveStoreBehind(store, reader, is_next_to_store);
    }
  }
}

void GuestFlagsOptimizer::VisitInsn(MachineBasicBlock* bb,
                                    MachineInsnList::iterator it,
                                    uint32_t* versions) {
  auto* insn = *it;
  const GuestContextRange access = GetGuestContextRange(ir_, insn);
  int32_t exact_slot = -1;
  bool writes_flags = false;
  const SlotRange slots = GetSlots(access);
  for (size_t slot = slots.begin; slot < slots.end; slot++) {
    if (access.end <= SlotDisp(slot) || access.begin >= SlotDisp(slot) + SlotSize(slot)) {
      continue;
    }
    const bool exact =
        access.begin == SlotDisp(slot) && access.end == SlotDisp(slot) + SlotSize(slot);
    if (exact && (access.is_get || access.is_put)) {
      exact_slot = slot;
    }
    if (slot == kFlagsSlot) {
      writes_flags = exact && access.is_put;
      const Access kind = writes_flags ? Access::kWrite : Access::kRead;
      if (Info(bb).first_access == Access::kNone) {
        Info(bb).first_access = kind;
      }
      if (auto* store = CurrentStore(versions);
          store && store->bb == bb && store->next == Access::kNone) {
        store->next = kind;
      }
    }
    if (!access.is_get) {
      versions[slot] = next_version_++;
    }
  }

  if (writes_flags) {
    FlagStore store = MatchStore(bb, it);
    store.version = kFirstStoreVersion + stores_.size();
    versions[kFlagsSlot] = store.version;
    stores_.push_back(store);
  } else if (exact_slot >= 0 && exact_slot != kFlagsSlot) {
    if (access.is_get) {
      if (auto* info = Info(insn->RegAt(0)); info && info->num_defs == 1) {
        info->slot = exact_slot;
        info->slot_version = versions[exact_slot];
      }
    } else if (insn->opcode() == kMachineOpMovqMemBaseDispReg && IsStable(insn->RegAt(1))) {
      auto* info = Info(insn->RegAt(1));
      if (info->slot < 0 || versions[info->slot] != info->slot_version) {
        info->slot = exact_slot;
        info->slot_version = versions[exact_slot];
      }
    }
  }
}

void GuestFlagsOptimizer::VisitBlock(MachineBasicBlock* bb) {
  const uint32_t* in = EnterBlock(bb);
  auto* versions = NewArrayInArena<uint32_t>(ir_->arena(), kNumSlots);
  std::copy_n(in, kNumSlots, versions);
  current_bb_ = bb;
  for (uint32_t i = Info(bb).context_insns_begin; i < Info(bb).context_insns_end; i++) {
    const auto [it, position] = context_insns_[i];
    current_position_ = position;
    // Fuse before the load counts as a read. The instructions that replace it
    // read at most general registers from the guest context.
    if (IsFlagsLoad(*it) && ((it != behind_moved_store_ && FuseReader(bb, it, versions)) ||
                             CopyPackedFlags(bb, it, versions))) {
      continue;
    }
    VisitInsn(bb, it, versions);
  }
  Info(bb).in = in;
  Info(bb).out = versions;
}

void GuestFlagsOptimizer::ComputeLiveness(const MachineBasicBlockList& rpo) {
  for (const auto* bb : rpo) {
    Info(bb).is_resume_exit = IsResumeExit(bb);
  }
  bool changed = true;
  while (changed) {
    changed = false;
    for (auto it = rpo.rbegin(); it != rpo.rend(); ++it) {
      const auto* bb = *it;
      auto& info = Info(bb);
      bool live = false;
      bool needed = false;
      bool observed = false;
      if (info.first_access == Access::kRead) {
        live = needed = observed = true;
      } else if (info.first_access == Access::kNone) {
        needed = true;
        if (bb->out_edges().empty()) {
          live = !info.is_resume_exit;
          observed = true;
        }
        for (const auto* edge : bb->out_edges()) {
          const auto& next = Info(edge->dst());
          live |= next.live_in;
          observed |= next.observed_in;
          needed &= next.needed_in || next.is_resume_exit;
        }
      }
      if (live != info.live_in || needed != info.needed_in || observed != info.observed_in) {
        info.observed_in = observed;
        info.live_in = live;
        info.needed_in = needed;
        changed = true;
      }
    }
  }
}

void GuestFlagsOptimizer::RemoveStore(FlagStore& store) {
  const MachineReg raw = (*store.store)->RegAt(1);
  auto* info = Info(raw);
  if (store.is_copied) {
    info->num_uses--;
    store.bb->insn_list().erase(store.store);
    return;
  }
  auto end = std::next(store.store);
  for (auto it = store.first; it != end; ++it) {
    info->num_uses--;
  }
  store.bb->insn_list().erase(store.first, end);
  if (store.read_bb && info->num_uses == 0) {
    store.read_bb->insn_list().erase(store.read);
  }
}

void GuestFlagsOptimizer::SinkStore(FlagStore& store, uint32_t mark) {
  if (store.is_removed) {
    return;
  }
  if (store.next == Access::kWrite) {
    RemoveStore(store);
    return;
  }

  // The region ends in this block: its exit reads the flags.
  bool sink = store.next == Access::kNone && !store.bb->out_edges().empty();
  bool is_dead_on_some_path = false;
  size_t num_resume_exits = 0;
  points_.clear();
  if (sink) {
    worklist_.clear();
    worklist_.push_back(store.bb);
    while (!worklist_.empty()) {
      auto* bb = worklist_.back();
      worklist_.pop_back();
      for (auto* edge : bb->out_edges()) {
        auto* next = edge->dst();
        auto& info = Info(next);
        if (info.in[kFlagsSlot] != store.version) {
          // Other definitions arrive here as well, so no exit behind can repeat
          // the compare. Exact flags cost a store then: accept it, but not at a
          // loop head, where it would run in every iteration. This does not go
          // for a store from elsewhere, i.e. of FCMP: the frontend fused its
          // readers, also those behind a loop head, so they do not show here.
          const bool may_be_stale = info.is_loop_head && store.source.kind != FlagSource::kUnknown;
          if (!(may_be_stale ? info.live_in : info.observed_in)) {
            is_dead_on_some_path = true;
          } else {
            // There are no critical edges.
            CHECK_EQ(bb->out_edges().size(), 1);
            points_.push_back({bb, /*at_end=*/true});
          }
          continue;
        }
        if (info.walked == mark) {
          continue;
        }
        info.walked = mark;
        if (IsResumeExit(next)) {
          num_resume_exits++;
          points_.push_back({next, /*at_end=*/false});
        } else if (info.first_access == Access::kWrite) {
          is_dead_on_some_path = true;
        } else if (info.live_in && info.needed_in) {
          points_.push_back({next, /*at_end=*/false});
        } else {
          worklist_.push_back(next);
        }
      }
    }
  }

  sink = sink && (is_dead_on_some_path || points_.size() == num_resume_exits) &&
         num_resume_exits <= kMaxResumeExits &&
         points_.size() - num_resume_exits <= kMaxOtherPoints &&
         (points_.empty() || store.source.kind != FlagSource::kUnknown);
  if (sink) {
    for (const auto& point : points_) {
      auto& insns = point.bb->insn_list();
      auto pos = point.at_end ? std::prev(insns.end()) : insns.begin();
      EmitStore(store.source, point.bb, pos, point.at_end ? Info(point.bb).out : Info(point.bb).in);
    }
    RemoveStore(store);
    return;
  }
  // Keep the store, but let the compare stand next to the branch it fused with.
  if (store.read_bb && store.read_bb != store.bb && store.source.kind != FlagSource::kUnknown &&
      !store.is_copied) {
    EmitStore(store.source, store.bb, store.first, Info(store.bb).in);
    RemoveStore(store);
  }
}

void GuestFlagsOptimizer::Run() {
  if (!HasFlagStore()) {
    return;
  }
  blocks_.resize(ir_->NumBasicBlocks());
  vregs_.resize(num_vregs_);
  CollectInsns();
  auto rpo = GetReversePostOrderBBList(ir_);
  for (auto* bb : rpo) {
    VisitBlock(bb);
  }
  ComputeLiveness(rpo);
  for (size_t i = 0; i < stores_.size(); i++) {
    SinkStore(stores_[i], i + 1);
  }
}

void RemoveEdge(MachineEdge* edge) {
  std::erase(edge->src()->out_edges(), edge);
  std::erase(edge->dst()->in_edges(), edge);
}

// The constant the block stores to cpu.flags right before its last instruction.
std::optional<uint16_t> GetStoredConstant(const MachineBasicBlock* bb) {
  auto it = bb->insn_list().rbegin();
  if (bb->insn_list().size() < 3 || !IsFlagsStore(*++it)) {
    return std::nullopt;
  }
  const MachineReg value = (*it)->RegAt(1);
  const auto* def = *++it;
  if (def->opcode() != kMachineOpMovqRegImm || def->RegAt(0) != value) {
    return std::nullopt;
  }
  return AsMachineInsnX86_64(def)->imm();
}

}  // namespace

void OptimizeGuestFlags(MachineIR* machine_ir) {
  GuestFlagsOptimizer(machine_ir).Run();
}

void ThreadGuestFlagBranches(MachineIR* machine_ir) {
  bool changed = false;
  for (auto* bb : machine_ir->bb_list()) {
    auto& insns = bb->insn_list();
    if (bb->in_edges().size() < 2 || !IsFlagsLoad(insns.front())) {
      continue;
    }
    const auto test = MatchFlagsTest(insns, insns.begin());
    if (!test || std::next(test->reader) != insns.end() ||
        (*test->reader)->opcode() != kMachineOpCondBranch) {
      continue;
    }
    const auto* branch = static_cast<const CondBranch*>(*test->reader);
    if (branch->cond() != Cond::kZero && branch->cond() != Cond::kNotZero) {
      continue;
    }
    auto* then_bb = bb->out_edges()[0]->dst();
    auto* else_bb = bb->out_edges()[1]->dst();
    if (then_bb != branch->then_bb()) {
      std::swap(then_bb, else_bb);
    }
    // Copy the branch to every predecessor that sets the flags itself.
    for (size_t i = 0; i < bb->in_edges().size();) {
      auto* edge = bb->in_edges()[i];
      auto* pred = edge->src();
      auto& pred_insns = pred->insn_list();
      if (pred == bb || pred_insns.back()->opcode() != kMachineOpBranch ||
          pred->out_edges().size() != 1 ||
          std::none_of(pred_insns.begin(), pred_insns.end(), IsFlagsStore)) {
        ++i;
        continue;
      }
      changed = true;
      const auto nzcv = GetStoredConstant(pred);
      RemoveEdge(edge);
      pred_insns.pop_back();
      if (nzcv) {
        const bool is_zero = EvaluatePredicate(test->predicate, *nzcv) == test->sets_zero;
        auto* target = is_zero == (branch->cond() == Cond::kZero) ? then_bb : else_bb;
        pred_insns.push_back(machine_ir->NewInsn<Branch>(target));
        machine_ir->AddEdge(pred, target);
        continue;
      }
      // The test reads at most two registers of its own.
      const MachineReg old_regs[] = {insns.front()->RegAt(0),
                                     (*std::next(insns.begin()))->RegAt(0)};
      const MachineReg new_regs[] = {machine_ir->AllocVReg(), machine_ir->AllocVReg()};
      for (auto it = insns.begin(); it != test->reader; ++it) {
        auto* clone = machine_ir->CloneInsn(*it);
        for (int op = 0; op < clone->NumRegOperands(); op++) {
          if (clone->RegAt(op) == old_regs[0]) {
            clone->SetRegAt(op, new_regs[0]);
          } else if (clone->RegAt(op) == old_regs[1]) {
            clone->SetRegAt(op, new_regs[1]);
          }
        }
        pred_insns.push_back(clone);
      }
      pred_insns.push_back(
          machine_ir->NewInsn<CondBranch>(branch->cond(), then_bb, else_bb, branch->eflags()));
      machine_ir->AddEdge(pred, then_bb);
      machine_ir->AddEdge(pred, else_bb);
    }
  }
  if (!changed) {
    return;
  }
  // The block itself is unreachable now, and so is what only an outcome that
  // never happens led to.
  ArenaVector<bool> is_reachable(machine_ir->NumBasicBlocks(), false, machine_ir->arena());
  for (const auto* bb : GetReversePostOrderBBList(machine_ir)) {
    is_reachable[bb->id()] = true;
  }
  machine_ir->bb_list().remove_if([&](MachineBasicBlock* bb) {
    if (is_reachable[bb->id()]) {
      return false;
    }
    while (!bb->out_edges().empty()) {
      RemoveEdge(bb->out_edges().back());
    }
    return true;
  });
}

}  // namespace berberis::x86_64

#endif  // defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
