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

#ifndef BERBERIS_BACKEND_X86_64_INSN_FOLDING_H_
#define BERBERIS_BACKEND_X86_64_INSN_FOLDING_H_

#include <cstdint>
#include <optional>
#include <tuple>
#include <utility>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/base/algorithm.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/page_size.h"
#include "berberis/guest_state/guest_state.h"

namespace berberis::x86_64 {

// Flags in LAHF-compatible format.
enum class LahfFlags : uint16_t {
  kNegative = 1 << 15,
  kZero = 1 << 14,
  kCarry = 1 << 8,
  kOverflow = 1,
};

enum class FoldingType {
  kImpossible,
  kInsertInsn,
  kRemoveInsn,
  kReplaceInsn,
  kReplaceInsnAndSwapOperands,
  kReplaceInsnAndSetBranchConditionToZero,
  kReplaceInsnAndSetBranchConditionToNotZero
};

struct DefMapEntry {
  // The iterator to the instruction that defines the register
  MachineInsnList::iterator def_insn_it;
  // The index of the instruction that defines the register
  int def_insn_index;
  // The position of the register in the instruction that defines it
  int def_insn_reg_pos;
};

// The DefMap class stores a map between registers and their latest definitions and positions.
// It also contains the index of the last insn which accessed memory.
class DefMap {
 public:
  DefMap(MachineIR* machine_ir)
      : def_map_(machine_ir->NumVReg(), DefMapEntry{.def_insn_index = kNoDef}, machine_ir->arena()),
        live_in_bb_(nullptr),
        machine_ir_(machine_ir),
        flags_reg_(kInvalidMachineReg),
        index_(0),
        first_index_(0),
        last_context_write_insn_(0) {}
  [[nodiscard]] bool IsContextReadActive(int context_read_pos) {
    if (last_context_write_insn_ == first_index_) {
      return true;
    }
    CHECK_NE(last_context_write_insn_, context_read_pos);
    return last_context_write_insn_ < context_read_pos;
  }
  [[nodiscard]] bool IsRegisterValueStillLive(MachineReg reg, int use_index) {
    CHECK(reg.IsVReg());
    if (const auto* def = Find(reg)) {
      return def->def_insn_index < use_index;
    }
    return live_in_bb_ && Contains(live_in_bb_->live_in(), reg);
  }
  void ProcessLiveIns(MachineBasicBlock* bb);
  void ProcessInsn(MachineInsnList::iterator insn_it) {
    MapDefRegs(insn_it);
    ++index_;
  }
  // Forgets everything, before another basic block.
  void Initialize();
  // Returns null if there is no such definition in the basic block. The result is valid until the
  // next change of the map.
  const DefMapEntry* FindNonCopyDef(MachineReg src_reg) const;

  [[nodiscard]] std::optional<DefMapEntry> GetForTesting(MachineReg reg) const {
    const auto* def = Find(reg);
    return def ? std::optional(*def) : std::nullopt;
  }
  [[nodiscard]] std::optional<DefMapEntry> GetForTesting(MachineReg reg, int use_index) const {
    const auto* def = Find(reg);
    return def && def->def_insn_index < use_index ? std::optional(*def) : std::nullopt;
  }
  [[nodiscard]] std::optional<DefMapEntry> SafeGetForTesting(MachineReg reg) const {
    if (!reg.IsVReg() || reg.GetVRegIndex() >= def_map_.size()) {
      return {std::nullopt};
    }
    return GetForTesting(reg);
  }
  void SetForTesting(MachineReg reg, MachineInsnList::iterator insn_it, int reg_pos) {
    Set(reg, insn_it, reg_pos);
  }

 private:
  static constexpr int kNoDef = -1;

  // The latest definition in the basic block, or null.
  [[nodiscard]] const DefMapEntry* Find(MachineReg reg) const {
    if (!reg.IsVReg()) {
      return nullptr;
    }
    const auto& entry = def_map_.at(reg.GetVRegIndex());
    return entry.def_insn_index >= first_index_ ? &entry : nullptr;
  }
  void Set(MachineReg reg, const MachineInsnList::iterator insn_it, int reg_pos) {
    if (!reg.IsVReg()) {
      return;
    }
    uint32_t reg_index = reg.GetVRegIndex();
    if (reg_index >= def_map_.size()) {
      // Resize with a buffer to avoid frequent resizes.
      def_map_.resize(reg_index + 256, DefMapEntry{.def_insn_index = kNoDef});
    }
    def_map_[reg_index] = {insn_it, index_, reg_pos};
  }
  void MapDefRegs(MachineInsnList::iterator insn_it);

  // Entries with an index below first_index_ are not valid.
  ArenaVector<DefMapEntry> def_map_;
  // Its live-in registers are not in def_map_, because hardly any of them is looked up.
  MachineBasicBlock* live_in_bb_;
  MachineIR* machine_ir_;
  MachineReg flags_reg_;
  // Grows across basic blocks, which start at first_index_.
  int index_;
  int first_index_;
  int last_context_write_insn_;
};

// Tracks the usage of values read from the guest CPU state within a basic block.
// For each guest CPU state offset, it counts how many times a value loaded from that offset is
// used by subsequent instructions.
class ContextAccessInfo {
 public:
  ContextAccessInfo(MachineIR* machine_ir)
      : machine_ir_(machine_ir),
        reg_to_offset_map_(machine_ir->NumVReg(), kNoOffset, machine_ir->arena()),
        mapped_vregs_(machine_ir->arena()),
        context_read_usage_map_(sizeof(CPUState), {0}, machine_ir->arena()),
        context_read_offsets_(machine_ir->arena()) {}

  [[nodiscard]] uint32_t GetContextReadUsageCount(uint32_t disp) const {
    return context_read_usage_map_.at(disp);
  }

  // region digitalis
#if defined(NATIVE_BRIDGE_GUEST_ARCH_ARM64)
  void CountLiveOutUses(const MachineBasicBlock& bb);
#endif
  // endregion

  // Counts the uses in the rest of a basic block from its first context read.
  void Initialize(MachineInsnList::const_iterator first_read_it,
                  MachineInsnList::const_iterator end_it);

 private:
  static constexpr int32_t kNoOffset = -1;

  void ProcessInsn(const berberis::MachineInsn* insn);
  void HandleRegisterDef(const berberis::MachineInsn* insn, uint32_t reg_index);

  MachineIR* machine_ir_;
  // reg_to_offset_map_[i] contains the offset of the context read stored in register i, or
  // kNoOffset if the register is unwritten or contains a value that isn't the result of a context
  // read.
  ArenaVector<int32_t> reg_to_offset_map_;
  // Indices of all vregs that may have a value in reg_to_offset_map_, for
  // Initialize.
  ArenaVector<uint32_t> mapped_vregs_;

  // context_read_usage_map_[i] stores the number of times the value loaded from
  // kCPUStatePointer + (8 * i) was used in an instruction.
  ArenaVector<uint32_t> context_read_usage_map_;
  // The offsets of all context reads, which may have a count, for Initialize.
  ArenaVector<uint32_t> context_read_offsets_;
};

class InsnFolding {
 public:
  explicit InsnFolding(DefMap& def_map,
                       ContextAccessInfo& context_access_info,
                       MachineIR* machine_ir)
      : def_map_(def_map), context_access_info_(context_access_info), machine_ir_(machine_ir) {}

  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldInsn(const MachineInsnList::iterator insn,
                                                              const MachineBasicBlock* bb);

  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldContextReadForTesting(
      const berberis::MachineInsn* insn,
      int32_t mem_reg_pos) {
    return TryFoldContextRead(insn, mem_reg_pos);
  }

  // Returns the range of insns in the place of the folded one, which DefMap has to process. The
  // end of the range is the next insn to fold.
  std::pair<MachineInsnList::iterator, MachineInsnList::iterator> ExecuteInsnFold(
      MachineInsnList& insn_list,
      MachineInsnList::iterator folded_insn_it,
      berberis::MachineInsn* new_insn,
      FoldingType folding_type);

 private:
  DefMap& def_map_;
  ContextAccessInfo& context_access_info_;
  MachineIR* machine_ir_;
  std::optional<uint64_t> GetImmValueIfPossible(MachineReg reg) const;
  bool IsWritingSameFlagsValue(MachineInsnList::iterator insn_it) const;
  template <bool kIsInput64Bit>
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldImmediateInput(
      MachineInsnList::iterator insn_it);
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldTwoImmediates(
      MachineInsnList::iterator insn_it);
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldRedundantMovl(
      MachineInsnList::iterator insn_it);
  template <bool kBMI, bool kIsInput64Bit>
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldCountLeadingZeros(
      MachineInsnList::iterator insn_it,
      const MachineBasicBlock* bb);
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldContextRead(
      const berberis::MachineInsn* insn,
      int32_t mem_reg_pos);
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldContextReadAndSwapOperands(
      const berberis::MachineInsn* insn);
  template <bool kIsInput64Bit>
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldImmediateAndContextReadInputs(
      MachineInsnList::iterator insn_it);
  template <bool kIsMemWrite>
  std::tuple<FoldingType, berberis::MachineInsn*> TryFoldScaleIntoMemAccess(
      const berberis::MachineInsn* insn);
  std::tuple<FoldingType, berberis::MachineInsn*> TryReplaceWriteFlagsWithCmp(
      const berberis::MachineInsn* insn,
      const MachineBasicBlock* bb);
  std::tuple<FoldingType, berberis::MachineInsn*> TryReplaceWriteFlagsWithTest(
      MachineInsnList::iterator insn_it,
      const MachineBasicBlock* bb);
  berberis::MachineInsn* NewImmInsnFromRegInsn(const berberis::MachineInsn* insn, int32_t imm);
  berberis::MachineInsn* NewInsnFromTwoImmediatesOperation(const berberis::MachineInsn* insn,
                                                           uint64_t imm1,
                                                           uint64_t imm2);
  berberis::MachineInsn* NewArithmeticInsnWithFoldedContextRead(const berberis::MachineInsn* insn,
                                                                int32_t context_read_disp,
                                                                int32_t mem_reg_pos);
  berberis::MachineInsn* NewArithmeticInsnWithSwappedOperands(const berberis::MachineInsn* insn,
                                                              berberis::MachineReg new_reg,
                                                              int32_t context_read_disp);
};

void FoldInsns(MachineIR* machine_ir);

}  // namespace berberis::x86_64

#endif  // BERBERIS_BACKEND_X86_64_INSN_FOLDING_H_
