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

#include "address_bounds.h"

#include <algorithm>
#include <bit>

namespace berberis {

namespace {

using Bound = AddressBounds::Bound;

constexpr Bound kUnknownBound{AddressBounds::kUnknown, 0};
constexpr Bound k32Bits{32, 0};

Bound MakeBound(int bits, uint32_t entry_regs) {
  return bits > AddressBounds::kMaxBits ? kUnknownBound
                                        : Bound{static_cast<uint8_t>(bits), entry_regs};
}

// Either of two values.
Bound Join(Bound a, Bound b) {
  return MakeBound(std::max(a.bits, b.bits), a.entry_regs | b.entry_regs);
}

// The same if the result may also be negative or its bits inverted.
Bound JoinSigned(Bound a, Bound b) {
  return Join(Join(a, b), k32Bits);
}

Bound Add(Bound a, Bound b) {
  Bound sum = JoinSigned(a, b);
  return MakeBound(sum.bits + 1, sum.entry_regs);
}

// Adding less than 2^12 does not count: it takes 2^42 steps in a loop, more
// than an hour, to get from kCheckedBits to kMaxBits this way.
Bound AddSmall(Bound a) {
  return Join(a, {AddressBounds::kCheckedBits, 0});
}

// Bits below the bound of the mask change. A value that AddSmall took just above
// its bound may then have all bits set below that, and the next carry goes one
// bit further: count it. The lowest 12 bits are like adding a small number.
Bound ChangeBits(Bound value, Bound mask) {
  const bool may_exceed_bound = value.bits >= AddressBounds::kCheckedBits;
  return Join(may_exceed_bound && mask.bits > 12 ? MakeBound(value.bits + 1, value.entry_regs)
                                                 : value,
              mask);
}

void JoinAll(AddressBounds::Registers* registers, const AddressBounds::Registers& others) {
  for (size_t reg = 0; reg < registers->size(); reg++) {
    (*registers)[reg] = Join((*registers)[reg], others[reg]);
  }
}

}  // namespace

AddressBounds::AddressBounds(Arena* arena,
                             GuestAddr start_pc,
                             GetFailedChecks get_failed_checks,
                             LoopHeads* loop_heads,
                             std::span<const uint32_t> snapshot)
    : start_pc_(start_pc),
      get_failed_checks_(get_failed_checks),
      loop_heads_(loop_heads),
      snapshot_(snapshot),
      pc_(start_pc),
      at_insn_(arena),
      forward_jumps_(arena) {
  const uint32_t checkable_regs = GetCheckableRegs(start_pc);
  for (size_t reg = 0; reg < registers_.size(); reg++) {
    const uint32_t bit = uint32_t{1} << reg;
    registers_[reg] = checkable_regs & bit ? Bound{kCheckedBits, bit}
                                           : Bound{get_failed_checks_ ? kTagged : kUnknown, 0};
  }
  loop_heads_->num_translations++;
}

[[gnu::noinline]] void AddressBounds::History::Grow() {
  chunks_.push_back(ArenaAllocator<Row>(arena_).allocate(kChunk));
}

[[gnu::noinline]] AddressBounds::History::Row AddressBounds::History::Save(
    const Registers& source, uint8_t checked) {
  return Row(new (arena_->Alloc(sizeof(Registers), alignof(Registers))) Registers(source), checked);
}

void AddressBounds::History::Append(const Registers& registers) {
  const uint32_t mask = dirty_;
  const uint32_t rest = mask & (mask - 1);
  if (size_ % kChunk == 0 || (rest & (rest - 1))) [[unlikely]] {
    Push(Save(registers, kSame));
    active_ = registers;
  } else {
    auto record = [&](uint32_t bits) -> Edit {
      if (!bits) {
        return {0, 0, kSame};
      }
      const uint8_t reg = std::countr_zero(bits);
      const Bound bound = registers[reg];
      active_[reg] = bound;
      return {bound.entry_regs, bound.bits, reg};
    };
    Push(Row{record(mask), record(rest)});
  }
  dirty_ = 0;
  empty_row_ = false;
}

AddressBounds::Registers AddressBounds::History::Read(size_t index) const {
  const Row* rows = chunks_[index / kChunk];
  const size_t last = index % kChunk;
  if (rows[last].first.reg == kZero) {
    return {};
  }
  // Row zero is either a checkpoint or an empty row. The first nonempty
  // row after an empty one is always a checkpoint in the same chunk.
  size_t start = last;
  while (rows[start].first.reg != kCheckpoint) {
    --start;
  }
  Registers result = *rows[start].full;
  auto apply = [&](const Edit& edit) {
    if (edit.reg < kSame) {
      result[edit.reg] = {edit.bits, edit.entry_regs};
    }
  };
  for (size_t i = start + 1; i <= last; ++i) {
    apply(rows[i].first);
    apply(rows[i].second);
  }
  return result;
}

void AddressBounds::History::Replace(size_t index, const Registers& registers) {
  // A changed predecessor must not modify an already recorded successor.
  if (index + 1 == size_) {
    active_ = registers;
    empty_row_ = false;
    Invalidate();
  } else {
    Row& next = At(index + 1);
    if (next.first.reg <= kSame) {
      next = Save(Read(index + 1), next.first.checked);
    }
  }
  At(index) = Save(registers, At(index).first.checked);
}


uint32_t AddressBounds::History::ChecksSince(size_t index) const {
  uint32_t mask = 0;
  while (index < size_) {
    const Row* rows = chunks_[index / kChunk];
    const size_t first = index % kChunk;
    const size_t count = std::min(kChunk - first, size_ - index);
    for (size_t i = first; i < first + count; ++i) {
      const uint8_t reg = rows[i].first.checked;
      mask |= reg < kSame ? uint32_t{1} << reg : 0;
    }
    index += count;
  }
  return mask;
}

uint32_t AddressBounds::GetCheckableRegs(GuestAddr pc) const {
  return get_failed_checks_ ? ~get_failed_checks_(pc) : 0;
}

uint32_t AddressBounds::GetChecksBefore(GuestAddr target) const {
  const auto head = loop_heads_->map.find(target);
  if (head == loop_heads_->map.end() || at_insn_.empty()) {
    return 0;
  }
  uint32_t large_regs = 0;
  for (size_t reg = 0; reg < registers_.size(); reg++) {
    large_regs |= registers_[reg].bits > kCheckedBits ? uint32_t{1} << reg : 0;
  }
  return head->second.checked_regs & large_regs & GetCheckableRegs(target);
}

uint32_t AddressBounds::PassChecksBefore(GuestAddr target, Registers* registers) const {
  const uint32_t mask = GetChecksBefore(target);
  for (uint32_t checks = mask; checks != 0; checks &= checks - 1) {
    (*registers)[std::countr_zero(checks)] = {kCheckedBits, 0};
  }
  return mask;
}

void AddressBounds::Jump(GuestAddr target) {
  if (target > pc_) {
    auto [it, is_new] = forward_jumps_.try_emplace(target, registers_);
    if (!is_new || !loop_heads_->map.empty()) {
      Registers registers = registers_;
      PassChecksBefore(target, &registers);
      if (is_new) {
        it->second = registers;
      } else {
        JoinAll(&it->second, registers);
      }
    }
    return;
  }
  const size_t index = (target - start_pc_) / 4;
  if (target < start_pc_ || index >= at_insn_.size() || at_insn_.Checks(index) == kSkipped) {
    return;
  }

  Registers registers = registers_;
  PassChecksBefore(target, &registers);
  LoopHead head{.registers = at_insn_.Read(index)};
  if (auto it = loop_heads_->map.find(target); it != loop_heads_->map.end()) {
    head.checked_regs = it->second.checked_regs;
  }
  const uint32_t checks_in_loop = at_insn_.ChecksSince(index);
  bool is_changed = false;
  for (size_t reg = 0; reg < registers.size(); reg++) {
    const uint32_t bit = uint32_t{1} << reg;
    Bound& bound = head.registers[reg];
    Bound joined = Join(bound, registers[reg]);
    if (joined.bits > bound.bits && loop_heads_->num_translations > 1) {
      joined = kUnknownBound;  // It may keep growing.
    }
    if (joined != bound) {
      bound = joined;
      is_changed = true;
    } else if (bound.bits > kMaxBits && registers[reg].bits <= kMaxBits &&
               checks_in_loop & GetCheckableRegs(target) & ~head.checked_regs & bit) {
      bound = {};
      head.checked_regs |= bit;
      is_changed = true;
    }
  }
  if (is_changed) {
    at_insn_.Replace(index, head.registers);
    loop_heads_->map[target] = head;
    hold_ = false;
  }
}

void AddressBounds::StartInsn(GuestAddr pc, uint32_t insn, bool follows_previous) {
  bool zero = !follows_previous;
  if (follows_previous) {
    at_insn_.Mark(PassChecksBefore(pc, &registers_));
  } else {
    registers_ = {};
    at_insn_.Invalidate();
  }
  if (auto it = forward_jumps_.find(pc); it != forward_jumps_.end()) {
    zero = false;
    JoinAll(&registers_, it->second);
    at_insn_.Invalidate();
  }
  if (auto it = loop_heads_->map.find(pc); it != loop_heads_->map.end()) {
    zero = false;
    JoinAll(&registers_, it->second.registers);
    at_insn_.Invalidate();
  }
  pc_ = pc;
  insn_ = insn;
  is_base_checked_ = false;
  if (zero) {
    at_insn_.AppendZero(/*skipped=*/false);
  } else {
    at_insn_.Append(registers_);
  }
}

void AddressBounds::SkipInsn() {
  at_insn_.AppendZero(/*skipped=*/true);
}

void AddressBounds::SetReg(uint8_t reg) {
  WriteReg(reg, GetResult(reg));
}

bool AddressBounds::CanCheckBase() const {
  return at_insn_.back()[base_reg()].bits != kTagged &&
         (GetCheckableRegs(pc_) >> base_reg()) & 1;
}

void AddressBounds::CheckBase() {
  is_base_checked_ = true;
  WriteReg(base_reg(), GetBase());
  at_insn_.Check(base_reg());
}

bool AddressBounds::Use(Bound address) {
  if (address.bits > kMaxBits) {
    return false;
  }
  entry_regs_ |= address.entry_regs;
  return true;
}

bool AddressBounds::IsBaseUntagged() {
  const bool is_pc_relative = (insn_ & 0x3b00'0000) == 0x1800'0000;
  return is_pc_relative || Use(GetBase());
}

// A check at the end of a short loop cannot help the next iteration if
// it reloads the pointer. Prefer the ordinary masked address in this case.
// This is a cost hint only: it can never justify omitting a mask or check.
bool AddressBounds::ReloadsBaseOnBackedge() const {
  const size_t here = (pc_ - start_pc_) / 4;
  if (here >= snapshot_.size() || base_reg() == kSp) {
    return false;
  }
  // Look through at most four arithmetic instructions to B.cond or CBZ/CBNZ.
  for (size_t i = here + 1; i < snapshot_.size() && i <= here + 5; ++i) {
    const uint32_t op = snapshot_[i];
    if ((op & 0x1c00'0000) == 0x1000'0000 || (op & 0x0e00'0000) == 0x0a00'0000) {
      continue;
    }
    if ((op & 0xff80'0010) != 0x5480'0000 && (op & 0x7e80'0000) != 0x3480'0000) {
      return false;
    }
    const size_t distance = 0x80000 - ((op >> 5) & 0x7ffff);
    if (distance > i || distance > 16) {
      return false;
    }
    for (size_t j = i - distance; j < here; ++j) {
      const uint32_t prev = snapshot_[j];
      if ((prev & 31) == base_reg() &&
          ((prev & 0xffc0'0000) == 0xf940'0000 || (prev & 0xffe0'0c00) == 0xf860'0800)) {
        return true;  // LDR Xt, [Xn, #imm] or LDR Xt, [Xn, Xm].
      }
    }
    break;
  }
  return false;
}

AddressBounds::IndexedAccess AddressBounds::PrepareIndexedAccess(bool is_index_32bit,
                                                                 uint8_t shift) {
  const Bound index = is_index_32bit ? MakeBound(32 + shift, 0) : GetSource2(shift);
  if (Use(Add(GetBase(), index))) {
    return IndexedAccess::kDirect;
  }
  // A pointer loaded inside the region may have no bound, even when its
  // index is small. Check it once so later accesses can reuse the bound.
  // Use also records any entry checks the index depends on.
  if (GetBase().bits == kUnknown) {
    if (!CanCheckBase()) {
      // A previous check failed here. Do not make the next access to the
      // same pointer leave the region too.
      MaskBase();
    } else if (!ReloadsBaseOnBackedge() && Use(Add({kCheckedBits, 0}, index))) {
      CheckBase();
      return IndexedAccess::kCheckBase;
    }
  }
  return IndexedAccess::kMaskSum;
}

Bound AddressBounds::GetBase() const {
  return is_base_checked_ ? Bound{kCheckedBits, 0} : at_insn_.back()[base_reg()];
}

Bound AddressBounds::GetSource1() const {
  return base_reg() == 31 ? Bound{} : at_insn_.back()[base_reg()];
}

Bound AddressBounds::GetSource2(int shift) const {
  const uint8_t reg = (insn_ >> 16) & 31;
  if (reg == 31) {
    return {};
  }
  const Bound source = at_insn_.back()[reg];
  return MakeBound(source.bits + shift, source.entry_regs);
}

// Only knows the usual sources of addresses and indices.
Bound AddressBounds::GetResult(uint8_t reg) const {
  if ((insn_ & 0x0a00'0000) == 0x0800'0000) {
    return GetLoadStoreResult(reg);
  }
  if (reg != (insn_ & 31)) {
    return kUnknownBound;
  }
  if ((insn_ & 0x1c00'0000) == 0x1000'0000) {
    return GetImmResult();
  }
  if ((insn_ & 0x0e00'0000) == 0x0a00'0000) {
    return GetRegResult();
  }
  return kUnknownBound;
}

Bound AddressBounds::GetLoadStoreResult(uint8_t reg) const {
  const uint8_t rt = insn_ & 31;
  const uint8_t rn = (insn_ >> 5) & 31;
  const uint8_t rt2 = (insn_ >> 10) & 31;
  const uint32_t size = insn_ >> 30;
  const bool is_simd = insn_ & (1 << 26);
  const bool is_pair = (insn_ & 0x3a00'0000) == 0x2800'0000;
  const bool is_single = (insn_ & 0x3a00'0000) == 0x3800'0000;
  const bool is_loaded = !is_simd && (reg == rt || (is_pair && reg == rt2));

  if (reg == rn) {
    const bool adds_immediate =
        (insn_ & 0x3b20'0400) == 0x3800'0400 ||  // LDR/STR, pre-index and post-index
        (insn_ & 0x3a80'0000) == 0x2880'0000 ||  // LDP/STP, pre-index and post-index
        (insn_ & 0xbfbf'0000) == 0x0c9f'0000 ||  // LD1-4/ST1-4 of multiple structures, post-index
        (insn_ & 0xbf9f'0000) == 0x0d9f'0000;    // of single structures
    if (adds_immediate) {
      return is_loaded ? kUnknownBound : AddSmall(GetBase());
    }
  }
  if (!is_loaded) {
    return kUnknownBound;
  }
  const bool is_literal = (insn_ & 0x3b00'0000) == 0x1800'0000;
  const bool is_ordered = (insn_ & 0x3f20'0000) == 0x0800'0000;  // LDXR, LDAR
  const bool is_32bit = is_pair      ? size < 2
                        : is_literal ? size != 1
                                     : (is_single || is_ordered) && size != 3;
  return is_32bit ? k32Bits : kUnknownBound;
}

Bound AddressBounds::GetImmResult() const {
  const bool is_64bit = insn_ >> 31;
  const uint32_t opc = (insn_ >> 29) & 3;
  const uint32_t immr = (insn_ >> 16) & 63;
  const uint32_t imms = (insn_ >> 10) & 63;

  switch ((insn_ >> 23) & 7) {
    case 0:
    case 1:  // ADR, ADRP
      return {kCheckedBits, 0};
    case 2:  // ADD, SUB
      if (is_64bit) {
        const bool is_shifted = insn_ & (1 << 22);
        return is_shifted ? Add(GetBase(), {24, 0}) : AddSmall(GetBase());
      }
      break;
    case 4: {  // AND, ORR, EOR, ANDS
      const bool is_whole_register = insn_ & (1 << 22);
      if (is_64bit) {
        if (!is_whole_register) {
          return kUnknownBound;
        }
        const uint64_t imm = std::rotr((uint64_t{2} << imms) - 1, immr);
        const bool is_negative = imm >> 63;
        const Bound mask = MakeBound(std::bit_width(is_negative ? ~imm : imm), 0);
        if ((opc == 0 || opc == 3) && !is_negative) {
          return mask;
        }
        return JoinSigned(ChangeBits(GetSource1(), mask), {});
      }
      break;
    }
    case 5: {  // MOVN, MOVZ, MOVK
      const Bound imm = MakeBound(16 * (((insn_ >> 21) & 3) + 1), 0);
      if (opc == 2) {
        return imm;
      }
      if (is_64bit) {
        return opc == 0 ? JoinSigned(imm, {}) : ChangeBits(at_insn_.back()[insn_ & 31], imm);
      }
      break;
    }
    case 6: {  // SBFM, BFM, UBFM
      if (!is_64bit) {
        break;
      }
      const Bound source = GetSource1();
      const Bound field = MakeBound(imms >= immr ? imms - immr + 1 : 64 - immr + imms + 1, 0);
      if (opc == 1) {
        return ChangeBits(at_insn_.back()[insn_ & 31], field);
      }
      if (field.bits <= kMaxBits) {
        return opc == 0 ? JoinSigned(field, {}) : field;
      }
      if (opc == 0 && imms == 63) {  // ASR
        return JoinSigned(source, {});
      }
      if (opc == 2 && imms + 1 == immr) {  // LSL
        return JoinSigned(MakeBound(source.bits + 63 - imms, source.entry_regs), {});
      }
      return kUnknownBound;
    }
    default:
      if (is_64bit) {
        return kUnknownBound;
      }
      break;
  }
  return k32Bits;
}

Bound AddressBounds::GetRegResult() const {
  if (!(insn_ >> 31)) {
    return k32Bits;
  }
  const uint32_t imm6 = (insn_ >> 10) & 63;
  const bool is_lsl = ((insn_ >> 22) & 3) == 0;
  const Bound source1 = GetSource1();
  const Bound source2 = is_lsl || imm6 == 0 ? GetSource2(imm6) : kUnknownBound;

  if ((insn_ & 0x1f00'0000) == 0x0a00'0000) {  // logical operations
    const bool is_inverted = insn_ & (1 << 21);
    const Bound result = Join(ChangeBits(source1, source2), ChangeBits(source2, source1));
    return is_inverted ? JoinSigned(result, {}) : result;
  }
  if ((insn_ & 0x1f20'0000) == 0x0b00'0000) {  // ADD, SUB
    return Add(source1, source2);
  }
  if ((insn_ & 0x1f20'0000) == 0x0b20'0000) {  // with an extended register
    const bool is_32bit = ((insn_ >> 13) & 3) != 3;
    const int shift = (insn_ >> 10) & 7;
    return Add(GetBase(),
               is_32bit ? Bound{static_cast<uint8_t>(32 + shift), 0} : GetSource2(shift));
  }
  if ((insn_ & 0x1fe0'0000) == 0x1a80'0000) {  // CSEL, CSINC, CSINV, CSNEG
    return Add(source1, GetSource2(0));
  }
  const bool is_madd = (insn_ & 0x1fe0'0000) == 0x1b00'0000;   // MADD, MSUB
  const bool is_maddl = (insn_ & 0x1f60'0000) == 0x1b20'0000;  // SMADDL, UMADDL, ...
  if (is_madd || is_maddl) {
    const uint32_t ra = (insn_ >> 10) & 31;
    const Bound factor = GetSource2(0);
    // The long form only reads 32 bits of the factors.
    const Bound product =
        is_madd ? MakeBound(source1.bits + factor.bits, source1.entry_regs | factor.entry_regs)
                : MakeBound(std::min<int>(source1.bits, 32) + std::min<int>(factor.bits, 32), 0);
    return Add(product, ra == 31 ? Bound{} : at_insn_.back()[ra]);
  }
  return kUnknownBound;
}

}  // namespace berberis
