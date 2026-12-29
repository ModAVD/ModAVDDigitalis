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

#ifndef BERBERIS_HEAVY_OPTIMIZER_ARM64_ADDRESS_BOUNDS_H_
#define BERBERIS_HEAVY_OPTIMIZER_ARM64_ADDRESS_BOUNDS_H_

#include <array>
#include <cstddef>
#include <cstdint>
#include <map>
#include <new>
#include <span>
#include <type_traits>

#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_map.h"
#include "berberis/base/arena_vector.h"
#include "berberis/guest_state/guest_addr.h"

namespace berberis {

// ARM64 loads and stores ignore the top byte of an address, x86 ones do not.
// Clearing it costs every access two instructions and a cycle, and keeps the
// index of a register offset out of the memory operand. Yet hardly any program
// puts something there. This class finds the accesses of a region that need no
// clearing: it tracks how large the value of each guest register can be, given
// that some registers have been checked, at the entry of the region or later.
//
// For an address of at most kMaxBits bits clearing the top byte changes
// nothing. A negative one faults with and without it.
class AddressBounds {
 public:
  static constexpr uint8_t kSp = 31;
  static constexpr uint8_t kCheckedBits = 48;
  static constexpr uint8_t kMaxBits = 54;
  static constexpr uint8_t kUnknown = 64;
  // The same, and a check of this value has failed before.
  static constexpr uint8_t kTagged = 65;

  struct Bound {
    // -2^bits <= value < 2^bits, and the value is not negative if bits < 32.
    uint8_t bits = 0;
    // Provided that these registers were below 2^kCheckedBits at the entry.
    uint32_t entry_regs = 0;

    friend bool operator==(const Bound&, const Bound&) = default;
  };
  using Registers = std::array<Bound, 32>;  // X0-X30, SP

  // What the back edges of a region bring to the instructions they lead to. It
  // is only known behind them, so the region has to be translated again if this
  // makes a difference.
  struct LoopHead {
    Registers registers;
    // The loop would check these registers in every iteration, although they stay
    // small in it. So they are checked wherever the region goes to its head.
    uint32_t checked_regs = 0;
  };
  struct LoopHeads {
    std::map<GuestAddr, LoopHead> map;
    int num_translations = 0;
  };

  // See HeavyOptimizeParams::get_failed_tag_checks.
  using GetFailedChecks = uint32_t (*)(GuestAddr pc);

  AddressBounds(Arena* arena,
                GuestAddr start_pc,
                GetFailedChecks get_failed_checks,
                LoopHeads* loop_heads,
                std::span<const uint32_t> snapshot = {});

  // The registers to check before the current instruction continues at target, by
  // a jump or because the target follows it.
  [[nodiscard]] uint32_t GetChecksBefore(GuestAddr target) const;
  void Jump(GuestAddr target);
  void StartInsn(GuestAddr pc, uint32_t insn, bool follows_previous);
  // The next instruction is not part of the region.
  void SkipInsn();

  // The current instruction writes X0-X30 or kSp.
  void SetReg(uint8_t reg);

  // Whether the base can be used without masking its top byte.
  [[nodiscard]] bool IsBaseUntagged();
  // How to form a register-offset address. kCheckBase requires the caller
  // to check the base before the memory access, not the sum.
  enum class IndexedAccess { kDirect, kCheckBase, kMaskSum };
  [[nodiscard]] IndexedAccess PrepareIndexedAccess(bool is_index_32bit, uint8_t shift);
  // Whether it is worth to check the base register right before the access.
  [[nodiscard]] bool CanCheckBase() const;
  void CheckBase();
  // The access clears the top byte. Do not check the same value at the next one.
  void MaskBase() { WriteReg(base_reg(), {kTagged, 0}); }

  // What is known behind the current instruction.
  [[nodiscard]] const Registers& registers() const { return registers_; }
  // The registers to check at the entry.
  [[nodiscard]] uint32_t entry_regs() const { return entry_regs_; }
  // False if the region has to be translated again.
  [[nodiscard]] bool hold() const { return hold_; }

 private:
  // An instruction that is not part of the region.
  static constexpr uint32_t kSkipped = ~uint32_t{0};

  [[nodiscard]] uint8_t base_reg() const { return (insn_ >> 5) & 31; }
  [[nodiscard]] uint32_t GetCheckableRegs(GuestAddr pc) const;
  // Notes the registers that these checks leave.
  uint32_t PassChecksBefore(GuestAddr target, Registers* registers) const;
  [[nodiscard]] Bound GetResult(uint8_t reg) const;
  [[nodiscard]] Bound GetLoadStoreResult(uint8_t reg) const;
  [[nodiscard]] Bound GetImmResult() const;
  [[nodiscard]] Bound GetRegResult() const;
  // The registers in bits 9-5 and 20-16, without and with register 31 as zero.
  [[nodiscard]] Bound GetBase() const;
  [[nodiscard]] Bound GetSource1() const;
  [[nodiscard]] Bound GetSource2(int shift) const;
  [[nodiscard]] bool Use(Bound address);
  [[nodiscard]] bool ReloadsBaseOnBackedge() const;
  void WriteReg(uint8_t reg, Bound value) {
    registers_[reg] = value;
    at_insn_.Mark(uint32_t{1} << reg);
  }

  const GuestAddr start_pc_;
  const GetFailedChecks get_failed_checks_;
  LoopHeads* const loop_heads_;
  const std::span<const uint32_t> snapshot_;
  GuestAddr pc_;
  uint32_t insn_ = 0;
  bool is_base_checked_ = false;
  Registers registers_;
  // A complete row anchors each group. Other rows record up to two updates
  // relative to their predecessor. The hot reads use a single mutable image.
  class History {
   public:
    explicit History(Arena* arena) : arena_(arena), chunks_(arena) {}
    // Keep independently mutable rows when an AddressBounds is copied.
    // Checkpoint payloads are immutable and live in the shared Arena.
    History(const History& other)
        : arena_(other.arena_),
          chunks_(arena_),
          active_(other.active_),
          dirty_(other.dirty_),
          empty_row_(other.empty_row_) {
      for (size_t i = 0; i < other.size_; ++i) {
        Push(other.At(i));
      }
    }
    [[nodiscard]] size_t size() const { return size_; }
    [[nodiscard]] bool empty() const { return !size_; }
    [[nodiscard]] const Registers& back() const {
      static constexpr Registers kEmpty{};
      return empty_row_ ? kEmpty : active_;
    }
    [[nodiscard]] Registers Read(size_t index) const;
    [[nodiscard]] uint32_t ChecksSince(size_t index) const;
    void Replace(size_t index, const Registers& registers);
    void Append(const Registers& registers);
    void AppendZero(bool skipped) {
      Push(Row{Edit{0, 0, kZero}, Edit{0, 0, kSame}, skipped ? kSkip : kSame});
      empty_row_ = true;
      Invalidate();
    }
    void Mark(uint32_t mask) { dirty_ |= mask; }
    void Invalidate() { dirty_ = kAll; }
    // Each row belongs to a single instruction, hence a single base register.
    // Rechecking its base is idempotent. A skipped row stays skipped.
    void Check(uint8_t reg) {
      uint8_t& checked = At(size_ - 1).first.checked;
      if (checked != kSkip) {
        checked = reg;
      }
    }
    [[nodiscard]] uint32_t Checks(size_t i) const {
      uint8_t reg = At(i).first.checked;
      return reg < kSame ? uint32_t{1} << reg : reg == kSkip ? kSkipped : 0;
    }

   private:
    static constexpr uint32_t kAll = ~uint32_t{0};
    static constexpr size_t kChunk = 32;
    static constexpr uint8_t kSame = 32;
    static constexpr uint8_t kSkip = 33;
    static constexpr uint8_t kZero = 33;
    static constexpr uint8_t kCheckpoint = 34;
    struct Edit {
      uint32_t entry_regs;
      uint8_t bits;
      uint8_t reg;
      uint8_t checked = kSame;
    };
    struct Row {
      Row(Edit a, Edit b, uint8_t checked = kSame) : first(a), second(b) {
        first.checked = checked;
      }
      Row(const Registers* image, uint8_t checked) : first{0, 0, kCheckpoint, checked}, full(image) {}
      Edit first;
      union {
        Edit second;
        const Registers* full;
      };
    };
    static_assert(std::is_trivially_copyable_v<Row>);
    static_assert(std::is_trivially_destructible_v<Registers>);

    [[nodiscard]] Row& At(size_t index) { return chunks_[index / kChunk][index % kChunk]; }
    [[nodiscard]] const Row& At(size_t index) const {
      return chunks_[index / kChunk][index % kChunk];
    }
    [[nodiscard]] Row Save(const Registers& source, uint8_t checked);
    void Grow();
    void Push(Row row) {
      const size_t offset = size_ % kChunk;
      if (offset == 0) [[unlikely]] {
        Grow();
      }
      new (chunks_.back() + offset) Row(row);
      ++size_;
    }

    Arena* const arena_;
    ArenaVector<Row*> chunks_;
    Registers active_;
    size_t size_ = 0;
    uint32_t dirty_ = kAll;
    bool empty_row_ = false;
  };
  History at_insn_;
  ArenaMap<GuestAddr, Registers> forward_jumps_;
  uint32_t entry_regs_ = 0;
  bool hold_ = true;
};

}  // namespace berberis

#endif  // BERBERIS_HEAVY_OPTIMIZER_ARM64_ADDRESS_BOUNDS_H_
