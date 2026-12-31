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

#include "berberis/backend/x86_64/simplify_scalar_simd_moves.h"

#include <algorithm>
#include <cstdint>
#include <iterator>

#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/logging.h"

namespace berberis::x86_64 {

namespace {

// Both analyses count the low bytes of an XMM register that matter: the ones
// that may be nonzero (forward), or the ones that some later instruction reads
// (backward). Only the widths of guest scalars are told apart.
using ByteCount = uint8_t;
constexpr ByteCount kNone = 0;
constexpr ByteCount kSingle = 4;
constexpr ByteCount kDouble = 8;
constexpr ByteCount kFull = 16;

enum class Shape {
  kOther,
  // dst = src
  kCopy,
  // dst = low `size` bytes of src, the rest zero.
  kZeroExtend,
  // dst[size-1:0] = src, the rest of dst is kept.
  kInsertLow,
  // dst[size-1:0] = op(dst, src...), the rest of dst is kept.
  kScalarOp,
  // dst[size-1:0] = op(src1, src2), the rest of dst is that of src1.
  kScalarVexOp,
  // Reads the low `size` bytes of its XMM inputs. An XMM destination is unknown.
  kReadLow,
  // dst = x of `size` bytes from a general register or memory, the rest zero.
  kLoadLow,
  // dst = dst op src, bitwise.
  kAnd,
  kAndNot,
  kOrXor,
  // dst = dst shifted by a constant within each lane of `size` bytes.
  kShift,
  // dst[i] = src1[i] or src2[i] for each lane i, by the sign of src3[i].
  kBlend,
  // dst = op(dst or src1, src...) in each lane of `size` bytes, with op(0...) = 0.
  kLanes,
  // A definition without a value.
  kUndefined,
};

struct SimdInsn {
  Shape shape;
  ByteCount size;
};

SimdInsn GetSimdInsn(const berberis::MachineInsn* insn) {
#define BERBERIS_MEM_FORMS(before, after)        \
  case kMachineOp##before##MemAbsolute##after:   \
  case kMachineOp##before##MemBaseDisp##after:   \
  case kMachineOp##before##MemIndexDisp##after:  \
  case kMachineOp##before##MemBaseIndexDisp##after
  switch (insn->opcode()) {
    case kMachineOpCopy:
    case kMachineOpMovdqaXRegXReg:
      return {Shape::kCopy, kFull};
    case kMachineOpMovqXRegXReg:
      return {Shape::kZeroExtend, kDouble};
    case kMachineOpMovssXRegXReg:
      return {Shape::kInsertLow, kSingle};
    case kMachineOpMovsdXRegXReg:
      return {Shape::kInsertLow, kDouble};
    case kMachineOpAddssXRegXReg:
    case kMachineOpSubssXRegXReg:
    case kMachineOpMulssXRegXReg:
    case kMachineOpDivssXRegXReg:
    case kMachineOpMaxssXRegXReg:
    case kMachineOpMinssXRegXReg:
    case kMachineOpCmpeqssXRegXReg:
    case kMachineOpCmpunordssXRegXReg:
    case kMachineOpVfmadd132ssXRegXRegXReg:
    case kMachineOpVfmadd213ssXRegXRegXReg:
    case kMachineOpVfmadd231ssXRegXRegXReg:
    case kMachineOpVfmsub132ssXRegXRegXReg:
    case kMachineOpVfmsub213ssXRegXRegXReg:
    case kMachineOpVfmsub231ssXRegXRegXReg:
    case kMachineOpVfnmadd132ssXRegXRegXReg:
    case kMachineOpVfnmadd213ssXRegXRegXReg:
    case kMachineOpVfnmadd231ssXRegXRegXReg:
    case kMachineOpVfnmsub132ssXRegXRegXReg:
    case kMachineOpVfnmsub213ssXRegXRegXReg:
    case kMachineOpVfnmsub231ssXRegXRegXReg:
      return {Shape::kScalarOp, kSingle};
    case kMachineOpAddsdXRegXReg:
    case kMachineOpSubsdXRegXReg:
    case kMachineOpMulsdXRegXReg:
    case kMachineOpDivsdXRegXReg:
    case kMachineOpMaxsdXRegXReg:
    case kMachineOpMinsdXRegXReg:
    case kMachineOpCmpeqsdXRegXReg:
    case kMachineOpCmpunordsdXRegXReg:
    case kMachineOpVfmadd132sdXRegXRegXReg:
    case kMachineOpVfmadd213sdXRegXRegXReg:
    case kMachineOpVfmadd231sdXRegXRegXReg:
    case kMachineOpVfmsub132sdXRegXRegXReg:
    case kMachineOpVfmsub213sdXRegXRegXReg:
    case kMachineOpVfmsub231sdXRegXRegXReg:
    case kMachineOpVfnmadd132sdXRegXRegXReg:
    case kMachineOpVfnmadd213sdXRegXRegXReg:
    case kMachineOpVfnmadd231sdXRegXRegXReg:
    case kMachineOpVfnmsub132sdXRegXRegXReg:
    case kMachineOpVfnmsub213sdXRegXRegXReg:
    case kMachineOpVfnmsub231sdXRegXRegXReg:
      return {Shape::kScalarOp, kDouble};
    case kMachineOpVaddssXRegXRegXReg:
    case kMachineOpVsubssXRegXRegXReg:
    case kMachineOpVmulssXRegXRegXReg:
    case kMachineOpVdivssXRegXRegXReg:
    case kMachineOpVsqrtssXRegXRegXReg:
    case kMachineOpVcvtsi2sslXRegXRegReg:
    case kMachineOpVcvtsi2ssqXRegXRegReg:
    case kMachineOpVcmpeqssXRegXRegXReg:
    case kMachineOpVcmpleOqssXRegXRegXReg:
    case kMachineOpVcmpltOqssXRegXRegXReg:
    case kMachineOpVcmpneqssXRegXRegXReg:
    case kMachineOpVcmpnleUqssXRegXRegXReg:
    case kMachineOpVcmpnltUqssXRegXRegXReg:
    case kMachineOpVcmpordssXRegXRegXReg:
    case kMachineOpVcmpunordssXRegXRegXReg:
      return {Shape::kScalarVexOp, kSingle};
    case kMachineOpVaddsdXRegXRegXReg:
    case kMachineOpVsubsdXRegXRegXReg:
    case kMachineOpVmulsdXRegXRegXReg:
    case kMachineOpVdivsdXRegXRegXReg:
    case kMachineOpVsqrtsdXRegXRegXReg:
    case kMachineOpVcvtsi2sdlXRegXRegReg:
    case kMachineOpVcvtsi2sdqXRegXRegReg:
    case kMachineOpVcmpeqsdXRegXRegXReg:
    case kMachineOpVcmpleOqsdXRegXRegXReg:
    case kMachineOpVcmpltOqsdXRegXRegXReg:
    case kMachineOpVcmpneqsdXRegXRegXReg:
    case kMachineOpVcmpnleUqsdXRegXRegXReg:
    case kMachineOpVcmpnltUqsdXRegXRegXReg:
    case kMachineOpVcmpordsdXRegXRegXReg:
    case kMachineOpVcmpunordsdXRegXRegXReg:
      return {Shape::kScalarVexOp, kDouble};
    case kMachineOpComissXRegXReg:
    case kMachineOpUcomissXRegXReg:
    case kMachineOpSqrtssXRegXReg:
    case kMachineOpCvtss2sdXRegXReg:
    case kMachineOpCvttss2silRegXReg:
    case kMachineOpCvttss2siqRegXReg:
    case kMachineOpMovdRegXReg:
    BERBERIS_MEM_FORMS(Movss, XReg):
    BERBERIS_MEM_FORMS(Movd, XReg):
      return {Shape::kReadLow, kSingle};
    case kMachineOpComisdXRegXReg:
    case kMachineOpUcomisdXRegXReg:
    case kMachineOpSqrtsdXRegXReg:
    case kMachineOpRoundsdXRegXRegImm:
    case kMachineOpCvtsd2ssXRegXReg:
    case kMachineOpCvttsd2silRegXReg:
    case kMachineOpCvttsd2siqRegXReg:
    case kMachineOpMovqRegXReg:
    BERBERIS_MEM_FORMS(Movsd, XReg):
    BERBERIS_MEM_FORMS(Movq, XReg):
      return {Shape::kReadLow, kDouble};
    case kMachineOpMovdXRegReg:
    BERBERIS_MEM_FORMS(MovssXReg, ):
    BERBERIS_MEM_FORMS(MovdXReg, ):
      return {Shape::kLoadLow, kSingle};
    case kMachineOpMovqXRegReg:
    BERBERIS_MEM_FORMS(MovsdXReg, ):
    BERBERIS_MEM_FORMS(MovqXReg, ):
      return {Shape::kLoadLow, kDouble};
    case kMachineOpPandXRegXReg:
      return {Shape::kAnd, kFull};
    case kMachineOpPandnXRegXReg:
      return {Shape::kAndNot, kFull};
    case kMachineOpPorXRegXReg:
    case kMachineOpPxorXRegXReg:
    case kMachineOpXorpdXRegXReg:
      return {Shape::kOrXor, kFull};
    case kMachineOpPslldXRegImm:
    case kMachineOpPsrldXRegImm:
      return {Shape::kShift, kSingle};
    case kMachineOpPsllqXRegImm:
    case kMachineOpPsrlqXRegImm:
      return {Shape::kShift, kDouble};
    case kMachineOpCvtdq2psXRegXReg:
    case kMachineOpCvttps2dqXRegXReg:
    case kMachineOpMaxpsXRegXReg:
    case kMachineOpMinpsXRegXReg:
    case kMachineOpPabsdXRegXReg:
    case kMachineOpRoundpsXRegXRegImm:
      return {Shape::kLanes, kSingle};
    case kMachineOpMaxpdXRegXReg:
    case kMachineOpMinpdXRegXReg:
    case kMachineOpRoundpdXRegXRegImm:
      return {Shape::kLanes, kDouble};
    case kMachineOpVblendvpsXRegXRegXRegXReg:
      return {Shape::kBlend, kFull};
    case kMachineOpPseudoDefReg:
      return {Shape::kUndefined, kFull};
    default:
      return {Shape::kOther, kFull};
  }
#undef BERBERIS_MEM_FORMS
}

// Whether insn loads more than `bytes` low bytes of a guest register.
bool IsWiderGuestLoad(const berberis::MachineInsn* insn, ByteCount bytes) {
  switch (insn->opcode()) {
    case kMachineOpMovdqaXRegMemBaseDisp:
      return bytes <= kDouble && insn->RegAt(1) == kCPUStatePointer;
    case kMachineOpMovsdXRegMemBaseDisp:
      return bytes <= kSingle && insn->RegAt(1) == kCPUStatePointer;
    default:
      return false;
  }
}

class ScalarSimdMoves {
 public:
  explicit ScalarSimdMoves(MachineIR* machine_ir)
      : machine_ir_(machine_ir),
        blocks_(machine_ir->arena()),
        block_of_id_(machine_ir->arena()),
        insns_(machine_ir->arena()),
        operands_(machine_ir->arena()),
        live_regs_(machine_ir->arena()),
        at_edge_(machine_ir->arena()),
        bytes_(machine_ir->arena()) {}

  void Run() {
    CollectInsns();
    if (insns_.empty()) {
      return;
    }
    CollectLiveRegs();
    // Loading less makes more values clean, and a value that no longer has to be
    // cleaned is read in full.
    RemoveMovesOfUnreadBytes();
    RemoveMovesOfCleanValues();
    RemoveMovesOfUnreadBytes();
  }

 private:
  // Registers are indexes of bytes_. This one stands for all that are not
  // virtual SIMD registers: every byte of them matters.
  uint32_t OtherReg() const { return machine_ir_->NumVReg(); }

  // Of elements of one of the vectors below.
  struct Range {
    uint32_t begin;
    uint32_t end;
  };

  struct Operand {
    uint32_t reg;
    int index;
    bool is_def;
    bool is_input;
  };

  // The analyses visit an instruction many times: keep what they need together.
  struct Insn {
    MachineInsnList::iterator it;
    SimdInsn kind;
    uint32_t first_regs[3];
    // The virtual SIMD registers.
    Range operands;
  };

  struct Block {
    const MachineBasicBlock* bb;
    Range insns;
    Range live_in;
    Range live_out;
    uint32_t visited_at;
    // Has instructions that VisitBackward may replace.
    bool has_moves;
  };

  // Most regions have no SIMD instruction at all.
  void CollectInsns() {
    blocks_.reserve(machine_ir_->bb_list().size());
    for (auto* bb : machine_ir_->bb_list()) {
      Block block{.bb = bb};
      block.insns.begin = insns_.size();
      for (auto it = bb->insn_list().begin(); it != bb->insn_list().end(); ++it) {
        const auto* insn = *it;
        for (int i = 0; i < insn->NumRegOperands(); i++) {
          if (!IsXReg(insn->RegKindAt(i).RegClass())) {
            continue;
          }
          auto& simd_insn = insns_.emplace_back(Insn{.it = it});
          // The copies between blocks are as wide as the widest single access. Make
          // them carry the whole register, so that bytes only ever change where an
          // instruction changes them.
          SetInsn(simd_insn, insn->opcode() == kMachineOpCopy ? NewCopy(insn) : *it);
          block.has_moves |= simd_insn.kind.shape == Shape::kZeroExtend ||
                             simd_insn.kind.shape == Shape::kInsertLow ||
                             simd_insn.kind.shape == Shape::kLoadLow ||
                             IsWiderGuestLoad(insn, kNone);
          break;
        }
      }
      block.insns.end = insns_.size();
      blocks_.push_back(block);
    }
  }

  void SetInsn(Insn& simd_insn, berberis::MachineInsn* insn) {
    *simd_insn.it = insn;
    simd_insn.kind = GetSimdInsn(insn);
    std::fill(std::begin(simd_insn.first_regs), std::end(simd_insn.first_regs), OtherReg());
    simd_insn.operands.begin = operands_.size();
    for (int i = 0; i < insn->NumRegOperands(); i++) {
      const auto& kind = insn->RegKindAt(i);
      if (!insn->RegAt(i).IsVReg() || !IsXReg(kind.RegClass())) {
        continue;
      }
      const uint32_t reg = insn->RegAt(i).GetVRegIndex();
      operands_.push_back({reg, i, kind.IsDef(), kind.IsInput()});
      if (i < 3) {
        simd_insn.first_regs[i] = reg;
      }
    }
    simd_insn.operands.end = operands_.size();
  }

  // Leaves out the registers and the blocks without any SIMD.
  void CollectLiveRegs() {
    bytes_.resize(OtherReg() + 1, kNone);
    bytes_[OtherReg()] = kFull;
    ArenaVector<bool> is_simd(OtherReg(), false, machine_ir_->arena());
    for (const auto& operand : operands_) {
      is_simd[operand.reg] = true;
    }
    auto add_live_regs = [&](const MachineRegVector& regs) {
      const uint32_t begin = live_regs_.size();
      for (MachineReg reg : regs) {
        if (reg.IsVReg() && is_simd[reg.GetVRegIndex()]) {
          live_regs_.push_back(reg.GetVRegIndex());
        }
      }
      return Range{begin, static_cast<uint32_t>(live_regs_.size())};
    };
    auto block = blocks_.begin();
    for (const auto* bb : machine_ir_->bb_list()) {
      block->live_in = add_live_regs(bb->live_in());
      block->live_out = add_live_regs(bb->live_out());
      ++block;
    }
    // Keep the blocks that only pass registers on: these pass on their state.
    std::erase_if(blocks_, [](const Block& block) {
      return block.insns.begin == block.insns.end && block.live_in.begin == block.live_out.end;
    });
    at_edge_.resize(live_regs_.size());
    block_of_id_.resize(machine_ir_->NumBasicBlocks(), nullptr);
    for (const auto& block : blocks_) {
      block_of_id_[block.bb->id()] = &block;
    }
  }

  // Both fixed points start from "no bytes" and only ever add some, since every
  // transfer function is monotonic. Visits a block again if one of its inputs has
  // grown since the last visit.
  template <typename Iterator, typename VisitBlock>
  void Iterate(Iterator begin, Iterator end, Range Block::*inputs, VisitBlock visit_block) {
    std::fill(at_edge_.begin(), at_edge_.end(), Edge{});
    for (auto& block : blocks_) {
      block.visited_at = 0;
    }
    now_ = 0;
    bool changed = true;
    while (changed) {
      changed = false;
      for (auto block = begin; block != end; ++block) {
        const auto [first, last] = (*block).*inputs;
        if (block->visited_at == 0 ||
            std::any_of(at_edge_.begin() + first, at_edge_.begin() + last, [&](const Edge& edge) {
              return edge.grown_at >= block->visited_at;
            })) {
          block->visited_at = ++now_;
          visit_block(*block, /*rewrite=*/false);
          changed = true;
        }
      }
    }
  }

  void LoadFromEdge(Range regs) {
    for (uint32_t i = regs.begin; i < regs.end; i++) {
      bytes_[live_regs_[i]] = at_edge_[i].bytes;
    }
  }

  // Adds the current state to that of `regs`, the registers of `bb` at its side
  // of an edge.
  void StoreToEdge(const MachineBasicBlock* bb, Range Block::*regs) {
    const Block* block = block_of_id_[bb->id()];
    if (block == nullptr) {
      return;
    }
    for (uint32_t i = (block->*regs).begin; i < (block->*regs).end; i++) {
      auto& edge = at_edge_[i];
      if (bytes_[live_regs_[i]] > edge.bytes) {
        edge = {bytes_[live_regs_[i]], now_};
      }
    }
  }

  berberis::MachineInsn* NewCopy(const berberis::MachineInsn* move) {
    return machine_ir_->NewInsn<Copy>(move->RegAt(0), move->RegAt(1), kMeta<&kXmmReg>);
  }

  ByteCount BytesOf(const Insn& simd_insn, int i) const { return bytes_[simd_insn.first_regs[i]]; }

  // How many low bytes of `reg` may be nonzero.
  void RemoveMovesOfCleanValues() {
    auto visit_block = [&](const Block& block, bool rewrite) {
      LoadFromEdge(block.live_in);
      for (uint32_t i = block.insns.begin; i < block.insns.end; i++) {
        VisitForward(block, i, rewrite);
      }
      if (!rewrite) {
        for (const auto* edge : block.bb->out_edges()) {
          StoreToEdge(edge->dst(), &Block::live_in);
        }
      }
    };
    Iterate(blocks_.begin(), blocks_.end(), &Block::live_in, visit_block);
    for (const auto& block : blocks_) {
      visit_block(block, /*rewrite=*/true);
    }
    // The backward analysis expects it so.
    std::fill(bytes_.begin(), bytes_.begin() + OtherReg(), kNone);
  }

  void VisitForward(const Block& block, uint32_t i, bool rewrite) {
    Insn& simd_insn = insns_[i];
    const auto [shape, size] = simd_insn.kind;
    const ByteCount dst = BytesOf(simd_insn, 0);
    const ByteCount source = BytesOf(simd_insn, 1);
    ByteCount result = kFull;
    switch (shape) {
      case Shape::kCopy:
        result = source;
        break;
      case Shape::kZeroExtend:
        result = std::min(source, size);
        if (rewrite && source <= size) {
          SetInsn(simd_insn, NewCopy(*simd_insn.it));
        }
        break;
      case Shape::kInsertLow:
        result = std::max(dst, std::min(source, size));
        if (rewrite && dst == kNone && source <= size) {
          SetInsn(simd_insn, NewCopy(*simd_insn.it));
        }
        break;
      case Shape::kScalarOp:
        result = std::max(KeepCleanFmaOperand(block, i, size, rewrite), size);
        break;
      case Shape::kScalarVexOp:
        result = std::max(source, size);
        break;
      case Shape::kLoadLow:
        result = size;
        break;
      case Shape::kAnd:
        result = std::min(dst, source);
        break;
      case Shape::kAndNot:
        result = source;
        break;
      case Shape::kOrXor: {
        const auto* insn = *simd_insn.it;
        result = insn->RegAt(0) == insn->RegAt(1) && insn->opcode() != kMachineOpPorXRegXReg
                     ? kNone
                     : std::max(dst, source);
        break;
      }
      case Shape::kShift:
        result = dst == kNone ? kNone : std::max(dst, size);
        break;
      case Shape::kBlend:
        result = std::max(source, BytesOf(simd_insn, 2));
        break;
      case Shape::kLanes:
        result = std::max(source, size);
        if ((*simd_insn.it)->RegKindAt(0).IsInput()) {
          result = std::max(result, dst);
        }
        break;
      case Shape::kOther: {
        // The immediate's low bits zero lanes after the insertion.
        const auto* insn = *simd_insn.it;
        if (insn->opcode() == kMachineOpInsertpsXRegXRegImm &&
            (AsMachineInsnX86_64(insn)->imm() & 0b1110) == 0b1110) {
          result = kSingle;
        }
        break;
      }
      case Shape::kReadLow:
      case Shape::kUndefined:
        break;
    }
    for (uint32_t j = simd_insn.operands.begin; j < simd_insn.operands.end; j++) {
      if (operands_[j].is_def) {
        bytes_[operands_[j].reg] = result;
      }
    }
  }

  // The upper part of a fused multiply-add (n * m) + a is that of the operand its
  // destination starts with. The frontend copies a:
  //   dst = a;  dst = VFMADD231(dst, n, m)
  // Start with n or m if they are clean and a is not, like the running sum of a
  // loop. The forms agree on which NaN operand wins: the first factor, the
  // second factor, then a (Intel SDM volume 1, "FMA Instruction Operand Order and
  // Arithmetic Behavior"). Returns the bytes of the operand the result starts with.
  ByteCount KeepCleanFmaOperand(const Block& block, uint32_t i, ByteCount size, bool rewrite) {
    Insn& fma = insns_[i];
    const berberis::MachineInsn* insn = *fma.it;
    const ByteCount bytes = BytesOf(fma, 0);
    if (bytes <= size || !IsFma231(insn) || i == block.insns.begin) {
      return bytes;
    }
    Insn& simd_copy = insns_[i - 1];
    const berberis::MachineInsn* copy = *simd_copy.it;
    MachineReg dst = insn->RegAt(0);
    MachineReg n = insn->RegAt(1);
    MachineReg m = insn->RegAt(2);
    const bool start_with_n = BytesOf(fma, 1) <= size;
    if ((!start_with_n && BytesOf(fma, 2) > size) || simd_copy.it != std::prev(fma.it) ||
        simd_copy.kind.shape != Shape::kCopy || copy->RegAt(0) != dst || copy->RegAt(1) == dst ||
        n == dst || m == dst) {
      return bytes;
    }
    if (rewrite) {
      MachineReg a = copy->RegAt(1);
      SetInsn(simd_copy, machine_ir_->NewInsn<Copy>(dst, start_with_n ? n : m, kMeta<&kXmmReg>));
      auto* new_fma = start_with_n ? NewFma132(insn->opcode(), dst, a, m)
                                   : NewFma213(insn->opcode(), dst, n, a);
      // The exceptions may matter without the result.
      if (insn->has_side_effects()) new_fma->set_has_side_effects();
      SetInsn(fma, new_fma);
    }
    return size;
  }

  static bool IsFma231(const berberis::MachineInsn* insn) {
    switch (insn->opcode()) {
#define BERBERIS_FMA_CASE(name, type) case kMachineOp##name##231##type##XRegXRegXReg:
#define BERBERIS_SCALAR_FMAS(FORM) \
  FORM(Vfmadd, ss)                 \
  FORM(Vfmsub, ss)                 \
  FORM(Vfnmadd, ss)                \
  FORM(Vfnmsub, ss)                \
  FORM(Vfmadd, sd)                 \
  FORM(Vfmsub, sd)                 \
  FORM(Vfnmadd, sd)                \
  FORM(Vfnmsub, sd)
      BERBERIS_SCALAR_FMAS(BERBERIS_FMA_CASE)
#undef BERBERIS_FMA_CASE
      return true;
      default:
        return false;
    }
  }

  // dst = (dst * m) + a, for the operation of a 231 form.
  berberis::MachineInsn* NewFma132(MachineOpcode opcode, MachineReg dst, MachineReg a, MachineReg m) {
    switch (opcode) {
#define BERBERIS_FMA_CASE(name, type)              \
  case kMachineOp##name##231##type##XRegXRegXReg:  \
    return machine_ir_->NewInsn<name##132##type##XRegXRegXReg, kNoSSA>(dst, a, m);
      BERBERIS_SCALAR_FMAS(BERBERIS_FMA_CASE)
#undef BERBERIS_FMA_CASE
      default:
        FATAL("not a scalar 231 form: %d", opcode);
    }
  }

  // dst = (n * dst) + a, for the operation of a 231 form.
  berberis::MachineInsn* NewFma213(MachineOpcode opcode, MachineReg dst, MachineReg n, MachineReg a) {
    switch (opcode) {
#define BERBERIS_FMA_CASE(name, type)              \
  case kMachineOp##name##231##type##XRegXRegXReg:  \
    return machine_ir_->NewInsn<name##213##type##XRegXRegXReg, kNoSSA>(dst, n, a);
      BERBERIS_SCALAR_FMAS(BERBERIS_FMA_CASE)
#undef BERBERIS_FMA_CASE
#undef BERBERIS_SCALAR_FMAS
      default:
        FATAL("not a scalar 231 form: %d", opcode);
    }
  }

  // How many low bytes of `reg` are read before its next definition.
  void RemoveMovesOfUnreadBytes() {
    auto visit_block = [&](const Block& block, bool rewrite) {
      LoadFromEdge(block.live_out);
      // A register that is not live out is unread at the end of the block.
      for (uint32_t i = block.insns.end; i > block.insns.begin; i--) {
        VisitBackward(insns_[i - 1], rewrite);
      }
      if (!rewrite) {
        for (const auto* edge : block.bb->in_edges()) {
          StoreToEdge(edge->src(), &Block::live_out);
        }
      }
      for (uint32_t i = block.live_out.begin; i < block.live_out.end; i++) {
        bytes_[live_regs_[i]] = kNone;
      }
      for (uint32_t i = block.insns.begin; i < block.insns.end; i++) {
        for (uint32_t j = insns_[i].operands.begin; j < insns_[i].operands.end; j++) {
          bytes_[operands_[j].reg] = kNone;
        }
      }
    };
    Iterate(blocks_.rbegin(), blocks_.rend(), &Block::live_out, visit_block);
    for (const auto& block : blocks_) {
      if (block.has_moves) {
        visit_block(block, /*rewrite=*/true);
      }
    }
  }

  void VisitBackward(Insn& simd_insn, bool rewrite) {
    // Reads of the result, for the shapes that have one.
    const ByteCount read = BytesOf(simd_insn, 0);
    if (rewrite) {
      const auto* insn = *simd_insn.it;
      if (read <= simd_insn.kind.size && (simd_insn.kind.shape == Shape::kZeroExtend ||
                                          simd_insn.kind.shape == Shape::kInsertLow)) {
        SetInsn(simd_insn, NewCopy(insn));
      } else if (read != kNone && IsWiderGuestLoad(insn, read)) {
        const auto disp = static_cast<int32_t>(AsMachineInsnX86_64(insn)->disp());
        const MemoryOperand mem = {.base = kCPUStatePointer, .disp = disp};
        if (read <= kSingle) {
          SetInsn(simd_insn, machine_ir_->NewInsn<MovssXRegOp>(insn->RegAt(0), mem));
        } else {
          SetInsn(simd_insn, machine_ir_->NewInsn<MovsdXRegOp>(insn->RegAt(0), mem));
        }
      }
    }
    const auto [shape, size] = simd_insn.kind;
    // What the inputs are read for, and the one that differs from the others.
    ByteCount input = kFull;
    int other_index = -1;
    ByteCount other_input = kNone;
    switch (shape) {
      case Shape::kCopy:
      case Shape::kAnd:
      case Shape::kAndNot:
      case Shape::kOrXor:
      case Shape::kBlend:
        input = read;
        break;
      case Shape::kZeroExtend:
        input = std::min(read, size);
        break;
      case Shape::kInsertLow:
        input = std::min(read, size);
        other_index = 0;
        other_input = read <= size ? kNone : read;
        break;
      case Shape::kScalarOp:
        input = size;
        other_index = 0;
        other_input = std::max(read, size);
        break;
      case Shape::kScalarVexOp:
        input = size;
        other_index = 1;
        other_input = std::max(read, size);
        break;
      case Shape::kReadLow:
        input = size;
        break;
      case Shape::kShift:
        input = read == kNone ? kNone : std::max(read, size);
        break;
      case Shape::kLoadLow:
      case Shape::kUndefined:
      // The lanes no one reads can still raise FP exceptions.
      case Shape::kLanes:
      case Shape::kOther:
        break;
    }
    for (uint32_t i = simd_insn.operands.begin; i < simd_insn.operands.end; i++) {
      if (operands_[i].is_def) {
        bytes_[operands_[i].reg] = kNone;
      }
    }
    for (uint32_t i = simd_insn.operands.begin; i < simd_insn.operands.end; i++) {
      const auto& operand = operands_[i];
      if (operand.is_input) {
        auto& bytes = bytes_[operand.reg];
        bytes = std::max(bytes, operand.index == other_index ? other_input : input);
      }
    }
  }

  struct Edge {
    ByteCount bytes = kNone;
    uint32_t grown_at = 0;
  };

  MachineIR* machine_ir_;
  ArenaVector<Block> blocks_;
  // Null for the blocks left out.
  ArenaVector<const Block*> block_of_id_;
  ArenaVector<Insn> insns_;
  ArenaVector<Operand> operands_;
  ArenaVector<uint32_t> live_regs_;
  // For each element of live_regs_, the union over the edges at this end of the
  // block. The forward analysis uses those of live_in, the backward one those of
  // live_out.
  ArenaVector<Edge> at_edge_;
  // The same at the current instruction.
  ArenaVector<ByteCount> bytes_;
  // Counts the visits of blocks.
  uint32_t now_ = 0;
};

}  // namespace

void SimplifyScalarSimdMoves(MachineIR* machine_ir) {
  ScalarSimdMoves(machine_ir).Run();
}

void ForwardReadOnlySimdCopies(MachineIR* machine_ir) {
  // For each register, at least the number of operands behind a copy into it that
  // name it. Needs no updates: forwarding adds reads of src only in front of the
  // next write of it.
  ArenaVector<uint32_t> refs(machine_ir->arena());
  for (auto* bb : machine_ir->bb_list()) {
    // Most blocks have no such copy.
    bool has_refs = false;
    auto& insns = bb->insn_list();
    for (auto it = insns.begin(); it != insns.end();) {
      auto* copy = *it;
      if (copy->opcode() != kMachineOpCopy || copy->RegKindAt(0).RegClass() != &kXmmReg) {
        ++it;
        continue;
      }
      MachineReg dst = copy->RegAt(0);
      MachineReg src = copy->RegAt(1);
      if (!dst.IsVReg() || !src.IsVReg() || dst == src ||
          std::find(bb->live_out().begin(), bb->live_out().end(), dst) != bb->live_out().end()) {
        ++it;
        continue;
      }
      if (!has_refs) {
        refs.resize(machine_ir->NumVReg());
        for (const auto* insn : insns) {
          for (int i = 0; i < insn->NumRegOperands(); i++) {
            if (insn->RegAt(i).IsVReg()) {
              refs[insn->RegAt(i).GetVRegIndex()]++;
            }
          }
        }
        has_refs = true;
      }
      // Reads of dst after src has changed, and a dst that is written again,
      // need the copy. So does a read that takes one register only (XMM0 of
      // SHA256RNDS2): all of src would have to live there.
      bool src_changed = false;
      bool can_forward = true;
      uint32_t remaining = refs[dst.GetVRegIndex()] - 1;
      auto end = std::next(it);
      for (; remaining != 0 && end != insns.end() && can_forward; ++end) {
        const auto* insn = *end;
        bool reads_dst = false;
        bool writes_src = false;
        for (int i = 0; i < insn->NumRegOperands(); i++) {
          const MachineReg reg = insn->RegAt(i);
          if (reg == dst) {
            const auto& kind = insn->RegKindAt(i);
            can_forward &= !src_changed && !kind.IsDef() && kind.IsInput() &&
                           kind.RegClass()->HasSameRegs(&kXmmReg);
            reads_dst = true;
            remaining--;
          } else if (reg == src) {
            writes_src |= insn->RegKindAt(i).IsDef();
          }
        }
        if (writes_src) {
          // An instruction that writes src may still write it before it reads dst.
          can_forward &= !reads_dst;
          src_changed = true;
        }
      }
      if (!can_forward) {
        ++it;
        continue;
      }
      for (auto next = std::next(it); next != end; ++next) {
        for (int i = 0; i < (*next)->NumRegOperands(); i++) {
          if ((*next)->RegAt(i) == dst) {
            (*next)->SetRegAt(i, src);
          }
        }
      }
      it = insns.erase(it);
    }
  }
}

}  // namespace berberis::x86_64
