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

#include "frontend.h"

#include "berberis/runtime_primitives/indirect_call_profile.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cinttypes>
#include <cstddef>
#include <cstdint>
#include <iterator>

#include "berberis/assembler/x86_64.h"
#include "berberis/backend/common/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir.h"
#include "berberis/backend/x86_64/machine_ir_opt.h"
#include "berberis/base/algorithm.h"
#include "berberis/base/arena_map.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/checks.h"
#include "berberis/base/config.h"
#include "berberis/base/config_globals.h"
#include "berberis/base/tracing.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/interpreter/arm64/bfloat_convert.h"
#include "berberis/interpreter/arm64/fcvt_away.h"
#include "berberis/interpreter/arm64/fcvtxn.h"
#include "berberis/interpreter/arm64/half_binary.h"
#include "berberis/interpreter/arm64/half_compare.h"
#include "berberis/interpreter/arm64/half_complex.h"
#include "berberis/interpreter/arm64/half_fixed.h"
#include "berberis/interpreter/arm64/half_fma.h"
#include "berberis/interpreter/arm64/half_frint.h"
#include "berberis/interpreter/arm64/half_mask.h"
#include "berberis/interpreter/arm64/half_min_max.h"
#include "berberis/interpreter/arm64/half_sqrt.h"
#include "berberis/interpreter/arm64/half_step.h"
#include "berberis/interpreter/arm64/interpreter.h"

namespace berberis {

namespace {

constexpr x86_64::MemoryOperand kStlrFencePending{
    .base = x86_64::kMachineRegRBP,
    .disp = offsetof(ThreadState, is_stlr_fence_pending)};

// Process-global heavy-tier bail histogram. Relaxed atomics: best-effort
// diagnostic counters, not a synchronization point. Only mutated under
// Tracing::IsOn(), so production builds never touch it.
struct HeavyBailStats {
  std::atomic<uint64_t> total{0};
  std::atomic<uint64_t> by_reason[static_cast<size_t>(BailReason::kCount)] = {};
};
HeavyBailStats g_heavy_bail_stats;

void DumpHeavyBailStats() {
  TRACE("heavy-bail histogram: total=%" PRIu64,
        g_heavy_bail_stats.total.load(std::memory_order_relaxed));
  for (size_t i = 0; i < static_cast<size_t>(BailReason::kCount); ++i) {
    uint64_t n = g_heavy_bail_stats.by_reason[i].load(std::memory_order_relaxed);
    if (n != 0) {
      // NOTE: FormatBuffer (TRACE's formatter) does not support the '-' width
      // flag; keep the format to plain specifiers.
      TRACE("heavy-bail   %s=%" PRIu64, BailReasonName(static_cast<BailReason>(i)), n);
    }
  }
}

// URECPE / URSQRTE unsigned integer reciprocal / reciprocal-sqrt estimate tables.
// The result is a pure function of the 9-bit field (lane>>23)&0x1FF (the saturation
// condition — top bit clear for URECPE, top two bits clear for URSQRTE — is encoded
// in that field's high bits), so a 512-entry table per op lets the JIT do a per-lane
// lookup that bit-matches the interpreter's UnsignedRecipEstimate/RSqrtEstimate. This
// mirrors the identical table the lite translator builds; kept self-contained here so
// the heavy backend takes no cross-file dependency.
constexpr std::array<uint32_t, 512> BuildHeavyUnsignedEstimateTable(bool is_rsqrt) {
  std::array<uint32_t, 512> t{};
  for (int idx = 0; idx < 512; ++idx) {
    uint32_t r;
    if (!is_rsqrt) {
      if (idx < 256) {  // top bit (bit31 of input) clear -> saturate
        r = 0xFFFFFFFFu;
      } else {
        int a2 = idx * 2 + 1;
        int b = (1 << 19) / a2;
        int estimate = (b + 1) / 2;
        r = static_cast<uint32_t>(estimate) << 23;
      }
    } else {
      if (idx < 128) {  // top two bits clear -> saturate
        r = 0xFFFFFFFFu;
      } else {
        int aa;
        if (idx < 256) {
          aa = idx * 2 + 1;
        } else {
          aa = (idx >> 1) << 1;
          aa = (aa + 1) * 2;
        }
        int b = 512;
        while (static_cast<int64_t>(aa) * (b + 1) * (b + 1) < (1 << 28)) {
          b += 1;
        }
        int estimate = (b + 1) / 2;
        r = static_cast<uint32_t>(estimate) << 23;
      }
    }
    t[idx] = r;
  }
  return t;
}
const uint32_t* HeavyUnsignedEstimateTable(bool is_rsqrt) {
  static constexpr auto kRecpe = BuildHeavyUnsignedEstimateTable(false);
  static constexpr auto kRsqrte = BuildHeavyUnsignedEstimateTable(true);
  return (is_rsqrt ? kRsqrte : kRecpe).data();
}

// What the inline FRECPE and FRSQRTE of FP32 lanes read, by address. Arm defines
// both as table lookups. For a normal operand x with exponent field e:
//   FRSQRTE = FP32(exponent (380 - e) / 2, fraction estimate[e's lowest bit, fraction])
//   FRECPE  = FP32(exponent 253 - e,       fraction estimate[fraction])
// Only the upper 8 fraction bits of x matter. An entry already holds the
// exponent for e = 0 or 1, so that the rest is a subtraction:
//   FRSQRTE = entries[x[23:15]] - (e >> 1 << 23)
//   FRECPE  = entries[x[22:15]] - (e << 23), with the sign of x
struct alignas(16) FpEstimateTable {
  using Lanes = std::array<uint32_t, 4>;
  static constexpr Lanes Splat(uint32_t lane) { return {lane, lane, lane, lane}; }

  std::array<uint32_t, 512> entries;
  // The range of operands with a normal result: x - first <= range (unsigned).
  Lanes first;
  Lanes range;
  Lanes magnitude = Splat(0x7fffffff);
  Lanes exponent = Splat(0x7f800000);  // also +Inf
  Lanes one = Splat(0x3f800000);
};

// Arm ARM RecipSqrtEstimate(a), 128 <= a < 512: a result from 256 to 511. The
// pseudocode steps b up from 512 to the largest value with a * b * b < 2^28.
constexpr uint32_t RecipSqrtEstimate(uint32_t a) {
  const uint64_t scaled = a < 256 ? a * 2 + 1 : (a >> 1 << 1) * 2 + 2;
  uint64_t b = 512;
  for (uint64_t step = 256; step != 0; step >>= 1) {
    if (scaled * (b + step) * (b + step) < (uint64_t{1} << 28)) {
      b += step;
    }
  }
  return static_cast<uint32_t>((b + 1) / 2);
}

constexpr FpEstimateTable kFrsqrteTable = [] {
  FpEstimateTable table{};
  for (uint32_t i = 0; i < 512; i++) {
    // Arm ARM FPRSqrtEstimate: an even exponent selects the upper half of the
    // table, an odd one the lower half, without the lowest fraction bit.
    const uint32_t fraction = i & 0xff;
    const bool is_odd = i & 0x100;
    const uint32_t estimate = RecipSqrtEstimate(is_odd ? 0x80 | fraction >> 1 : 0x100 | fraction);
    table.entries[i] = (is_odd ? 189u : 190u) << 23 | (estimate & 0xff) << 15;
  }
  table.first = FpEstimateTable::Splat(0x00800000);
  table.range = FpEstimateTable::Splat(0x7f7fffff - 0x00800000);
  return table;
}();

constexpr FpEstimateTable kFrecpeTable = [] {
  FpEstimateTable table{};
  for (uint32_t i = 0; i < 256; i++) {
    // Arm ARM RecipEstimate.
    const uint32_t a = (0x100 | i) * 2 + 1;
    const uint32_t estimate = ((1u << 19) / a + 1) / 2;
    table.entries[i] = 253u << 23 | (estimate & 0xff) << 15;
  }
  table.first = FpEstimateTable::Splat(0x00800000);
  // From exponent field 253 on the result is subnormal.
  table.range = FpEstimateTable::Splat((253u << 23) - 1 - 0x00800000);
  return table;
}();

// What the Newton steps FRECPS and FRSQRTS read, by address.
template <typename T>
struct alignas(16) FpStepTable {
  using Lanes = std::array<T, 16 / sizeof(T)>;
  static constexpr Lanes Splat(T lane) {
    Lanes lanes{};
    for (auto& element : lanes) element = lane;
    return lanes;
  }

  Lanes minuend;
  static constexpr uint64_t kBias = sizeof(T) == 4 ? 0x7f0000007f000000 : 0x7fe0000000000000;
  std::array<uint64_t, 2> nonfinite_bias{kBias, kBias};
  Lanes half = Splat(T{0.5});
  Lanes exponent_unit = Splat(std::numeric_limits<T>::min());
  Lanes nan = Splat(std::numeric_limits<T>::quiet_NaN());
};

template <typename T>
constexpr FpStepTable<T> kFrecpsTable{FpStepTable<T>::Splat(2)};
template <typename T>
constexpr FpStepTable<T> kFrsqrtsTable{FpStepTable<T>::Splat(3)};

// PSHUFB masks for the interleaved LD2/LD3/LD4 and ST2/ST3/ST4. The guest
// memory of one instruction, num_regs * (Q ? 16 : 8) bytes, is moved as
// 16-byte chunks (the last one 8 bytes when the total is not a multiple of
// 16). Memory byte `off` belongs to register (off / esize) % num_regs, at
// register byte (off / esize / num_regs) * esize + off % esize.
//   load:  mask (r, j) moves the bytes of chunk j that belong to register r
//          to their register bytes; the OR over j is register r.
//   store: mask (r, j) moves the bytes of register r that belong to chunk j
//          to their chunk bytes; the OR over r is chunk j.
// Every other mask byte is 0x80, which PSHUFB turns into zero, so a Q=0
// register's upper half comes out zero.
constexpr int kStructMaxChunks = 4;
constexpr int kStructMaxRegs = 4;
struct alignas(16) StructPermuteMask {
  uint8_t bytes[16];
  bool used;
};
using StructPermuteMasks = std::array<StructPermuteMask, kStructMaxRegs * kStructMaxChunks>;

constexpr int StructTotalBytes(int num_regs, bool q) {
  return num_regs * (q ? 16 : 8);
}

constexpr StructPermuteMasks BuildStructPermuteMasks(bool is_store, int num_regs, int size, bool q) {
  StructPermuteMasks masks{};
  for (auto& mask : masks) {
    std::fill(std::begin(mask.bytes), std::end(mask.bytes), uint8_t{0x80});
  }
  const int esize = 1 << size;
  for (int off = 0; off < StructTotalBytes(num_regs, q); off++) {
    const int element = off / esize;
    const int r = element % num_regs;
    const int reg_byte = (element / num_regs) * esize + off % esize;
    const int j = off / 16;
    auto& mask = masks[r * kStructMaxChunks + j];
    if (is_store) {
      mask.bytes[off % 16] = static_cast<uint8_t>(reg_byte);
    } else {
      mask.bytes[reg_byte] = static_cast<uint8_t>(off % 16);
    }
    mask.used = true;
  }
  return masks;
}

// Indexed by [is_store][num_regs - 2][size][q]. Translated code reads the masks
// by address.
const StructPermuteMasks& GetStructPermuteMasks(bool is_store, int num_regs, int size, bool q) {
  using Table = std::array<StructPermuteMasks, 2 * 3 * 4 * 2>;
  static constexpr Table kTable = [] {
    Table table{};
    for (int st = 0; st < 2; st++) {
      for (int n = 2; n <= 4; n++) {
        for (int s = 0; s < 4; s++) {
          for (int qq = 0; qq < 2; qq++) {
            table[((st * 3 + (n - 2)) * 4 + s) * 2 + qq] =
                BuildStructPermuteMasks(st != 0, n, s, qq != 0);
          }
        }
      }
    }
    return table;
  }();
  return kTable[(((is_store ? 1 : 0) * 3 + (num_regs - 2)) * 4 + size) * 2 + (q ? 1 : 0)];
}

// The first value that fails a tag check, see HeavyOptimizeParams::get_failed_tag_checks.
x86_64::MemoryOperand TagCheckLimit() {
  return {.disp = constants_pool::kConst<uint64_t{1} << kTagCheckShift>};
}

}  // namespace

using Register = HeavyOptimizerFrontend::Register;

int32_t HeavyOptimizerFrontend::GetThreadStateRegOffset(uint8_t reg) {
  return static_cast<int32_t>(offsetof(ThreadState, cpu.x[0]) + reg * sizeof(uint64_t));
}

int32_t HeavyOptimizerFrontend::GetThreadStateSpOffset() {
  return static_cast<int32_t>(offsetof(ThreadState, cpu.sp));
}

void HeavyOptimizerFrontend::GenJump(GuestAddr target) {
  if (address_bounds_) {
    CheckTagsBefore(target);
    address_bounds_->Jump(target);
  }

  if (target > GetInsnAddr()) {
    // Remember that this address was taken to help region formation.
    forward_targets_.push_back(target);
  }

  // Checking pending signals only on back jumps guarantees no infinite loops
  // without pending-signal checks.
  auto kind = target <= GetInsnAddr() ? Jump::Kind::kJumpWithPendingSignalsCheck
                                      : Jump::Kind::kJumpWithoutPendingSignalsCheck;

  builder_.Gen<Jump>(target, kind);
}

void HeavyOptimizerFrontend::ExitGeneratedCode(GuestAddr target) {
  builder_.Gen<Jump>(target, Jump::Kind::kExitGeneratedCode);
}

void HeavyOptimizerFrontend::ExitRegionIndirect(Register target) {
  builder_.Gen<IndirectJump>(target);
}

// After a faulting host memory access, split off a recovery basic block that
// exits the region so the guest signal handler runs. This mechanism is
// guest-agnostic and is copied verbatim from heavy_optimizer/riscv64.
void HeavyOptimizerFrontend::GenRecoveryBlockForLastInsn() {
  auto* ir = builder_.ir();
  auto* current_bb = builder_.bb();
  auto* continue_bb = ir->NewBasicBlock();
  auto* recovery_bb = ir->NewBasicBlock();
  ir->AddEdge(current_bb, continue_bb);
  ir->AddEdge(current_bb, recovery_bb);

  builder_.SetRecoveryPointAtLastInsn(recovery_bb);

  // Note, even though there are two bb successors, we only explicitly branch to
  // the continue_bb, since jump to the recovery_bb is set up by the signal
  // handler.
  builder_.Gen<berberis::Branch>(continue_bb);

  builder_.StartBasicBlock(recovery_bb);
  ExitGeneratedCode(GetInsnAddr());

  builder_.StartBasicBlock(continue_bb);
}

void HeavyOptimizerFrontend::GenCondBranchOnLastAccess(x86_64::Assembler::Condition cond,
                                                       MachineBasicBlock* then_bb,
                                                       MachineBasicBlock* else_bb,
                                                       Register flags) {
  auto* ir = builder_.ir();
  auto* current_bb = builder_.bb();
  auto* recovery_bb = ir->NewBasicBlock();
  ir->AddEdge(current_bb, then_bb);
  ir->AddEdge(current_bb, else_bb);
  ir->AddEdge(current_bb, recovery_bb);

  builder_.SetRecoveryPointAtLastInsn(recovery_bb);
  builder_.Gen<CondBranch>(cond, then_bb, else_bb, flags);

  builder_.StartBasicBlock(recovery_bb);
  ExitGeneratedCode(GetInsnAddr());
}

//
// Branches.
//

// B (unconditional). SemanticsPlayer has already written X30 for the BL form.
void HeavyOptimizerFrontend::Branch(int32_t offset) {
  if (!success()) {
    return;
  }
  is_uncond_branch_ = true;
  GenJump(GetInsnAddr() + offset);
}

void HeavyOptimizerFrontend::GuardLoopCall(uint8_t rn, GuestAddr expected, bool guard_at_entry) {
  // BLR X30 has to read the old link before replacing it.
  Register target = GetReg(rn);
  SetReg(30, GetImm(GetInsnAddr() + 4));
  auto* ir = builder_.ir();
  auto* miss = ir->NewBasicBlock();
  auto* hit = ir->NewBasicBlock();
  miss->MarkAsCold();
  ir->AddEdge(builder_.bb(), miss);
  ir->AddEdge(builder_.bb(), hit);
  Register flags = std::get<0>(Gen<x86_64::CmpqRegReg>(target, GetImm(expected)));
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotEqual, miss, hit, flags);
  builder_.StartBasicBlock(miss);
  ExitRegionIndirect(target);
  builder_.StartBasicBlock(hit);
  if (guard_at_entry) {
    // Only this region's backedge can skip a proven invariant check. A
    // fresh entry, including one after a signal, always checks again.
    insn_positions_.back() = builder_.GetMachineInsnPosition();
  }
}

// BR / RET / BLR (indirect). SemanticsPlayer has already written X30 for BLR.
// Mirrors lite_translator.h::BranchRegister, which does NOT mask the top byte
// (no TBI): it simply exits indirect to `target`.
void HeavyOptimizerFrontend::BranchRegister(Register target, bool is_link) {
  if (!success()) {
    return;
  }
  is_uncond_branch_ = true;
  if (is_link && indirect_call_profile_) {
    auto [first, second] = indirect_call_profile_->PredictionsAt(GetInsnAddr());
    if (first) {
      builder_.Gen<IndirectJump>(target, first, second);
      return;
    }
  }
  ExitRegionIndirect(target);
}

// Set host FLAGS for either a branch or a conditional move from the NZCV bits in
// ThreadState.cpu.flags: N = bit 15, Z = bit 14, C = bit 8, V = bit 0. The loop
// optimizer needs the 16-bit load of cpu.flags, the width every write uses.
// Every mask below ignores the stale upper bits of the host register.
static x86_64::Assembler::Condition EmitHostCondition(
    x86_64::MachineIRBuilder& builder,
    HeavyOptimizerFrontend::Decoder::Condition cond,
    Register host_flags) {
  using Cond = HeavyOptimizerFrontend::Decoder::Condition;
  using HostCond = x86_64::Assembler::Condition;
  Register flags = builder.ir()->AllocVReg();
  builder.Gen<x86_64::MovwRegOp>(flags,
                                 {.base = x86_64::kMachineRegRBP,
                                  .disp = static_cast<int32_t>(offsetof(ThreadState, cpu.flags))});

  auto test = [&](Register r, int32_t mask) {
    // cpu.flags is stored as a word. A TESTL here can fold into a
    // 32-bit memory read following that 16-bit store, blocking store
    // forwarding. These predicates use ZF only, and all masks fit in 16 bits.
    builder.Gen<x86_64::TestwRegImm>(r, static_cast<int16_t>(mask), host_flags);
  };
  // Fold N^V into bit 15 without disturbing Z at bit 14.
  auto fold_n_xor_v = [&]() -> Register {
    Register r = builder.ir()->AllocVReg();
    builder.Gen<x86_64::MovlRegReg>(r, flags);
    builder.Gen<x86_64::ShllRegImm, x86_64::kNoSSA>(
        r, int8_t{kFlagNegativeBit - kFlagOverflowBit}, host_flags);
    builder.Gen<x86_64::XorlRegReg, x86_64::kNoSSA>(r, flags, host_flags);
    return r;
  };
  constexpr int32_t kN = int32_t{1} << kFlagNegativeBit;
  constexpr int32_t kZ = int32_t{1} << kFlagZeroBit;
  constexpr int32_t kC = int32_t{1} << kFlagCarryBit;
  constexpr int32_t kV = int32_t{1} << kFlagOverflowBit;
  switch (cond) {
    case Cond::kEq:
    case Cond::kNe:
      test(flags, kZ);
      return cond == Cond::kEq ? HostCond::kNotZero : HostCond::kZero;
    case Cond::kCs:
    case Cond::kCc:
      test(flags, kC);
      return cond == Cond::kCs ? HostCond::kNotZero : HostCond::kZero;
    case Cond::kMi:
    case Cond::kPl:
      test(flags, kN);
      return cond == Cond::kMi ? HostCond::kNotZero : HostCond::kZero;
    case Cond::kVs:
    case Cond::kVc:
      test(flags, kV);
      return cond == Cond::kVs ? HostCond::kNotZero : HostCond::kZero;
    case Cond::kHi:
    case Cond::kLs:
      builder.Gen<x86_64::AndlRegImm, x86_64::kNoSSA>(flags, kC | kZ, host_flags);
      builder.Gen<x86_64::CmplRegImm>(flags, kC, host_flags);
      return cond == Cond::kHi ? HostCond::kEqual : HostCond::kNotEqual;
    case Cond::kGe:
    case Cond::kLt:
      test(fold_n_xor_v(), kN);
      return cond == Cond::kLt ? HostCond::kNotZero : HostCond::kZero;
    case Cond::kGt:
    case Cond::kLe:
      test(fold_n_xor_v(), kN | kZ);
      return cond == Cond::kLe ? HostCond::kNotZero : HostCond::kZero;
    case Cond::kAl:
    case Cond::kNv:
      break;  // Unconditional: handled by the caller.
  }
  CHECK(false);
  return HostCond::kZero;
}

// The condition on the fallback edge is known, even after FCCMPE. Use the
// four Arm immediate bits directly, before they are packed into cpu.flags.
static bool HoldsOnImmediate(HeavyOptimizerFrontend::Decoder::Condition cond, uint8_t nzcv) {
  using Cond = HeavyOptimizerFrontend::Decoder::Condition;
  const bool n = nzcv & 8, z = nzcv & 4, c = nzcv & 2, v = nzcv & 1;
  switch (cond) {
    case Cond::kEq:
      return z;
    case Cond::kNe:
      return !z;
    case Cond::kCs:
      return c;
    case Cond::kCc:
      return !c;
    case Cond::kMi:
      return n;
    case Cond::kPl:
      return !n;
    case Cond::kVs:
      return v;
    case Cond::kVc:
      return !v;
    case Cond::kHi:
      return c && !z;
    case Cond::kLs:
      return !c || z;
    case Cond::kGe:
      return n == v;
    case Cond::kLt:
      return n != v;
    case Cond::kGt:
      return !z && n == v;
    case Cond::kLe:
      return z || n != v;
    case Cond::kAl:
    case Cond::kNv:
      return true;
  }
}

// Redirect only the immediate arm, keeping its store for any live-out NZCV.
// The original test remains the target of direct entries. After ResolveJumps
// the existing FpCompareFuser can fold the test on a single incoming compare.
bool HeavyOptimizerFrontend::ThreadFccmpFallback(Decoder::Condition cond,
                                                 MachineBasicBlock* then_bb,
                                                 MachineBasicBlock* else_bb) {
  auto* edge = fccmp_fallback_;
  if (!edge || edge->dst() != builder_.bb()) {
    return false;
  }
  // The new destination can itself be a fallthrough. Consume this edge
  // once so a series of B.cond instructions cannot accumulate copies.
  fccmp_fallback_ = nullptr;
  auto& incoming = builder_.bb()->in_edges();
  auto& gap = builder_.bb()->insn_list();
  // Bound code growth to the size of a typical scalar operation, including
  // its context transfers, lane clearing and an optional SSE register copy.
  // Preserve it exactly once on each path. No guest memory, calls, branches,
  // flag accesses or recovery sites may be copied.
  constexpr size_t kMaxCopies = 9;
  auto can_copy = [&](const MachineInsn* op) {
    if (!IsNZCVGapInsn(op)) return false;
    // Two-address scalar SSE instructions may already be in SSA form.
    switch (op->opcode() & ~(1 << kSSAOpcodeBit)) {
      case kMachineOpMovsdXRegMemBaseDisp:
        return builder_.ir()->IsCPUStateGet(op);
      case kMachineOpMovdqaMemBaseDispXReg:
        return builder_.ir()->IsCPUStatePut(op);
      case kMachineOpVaddssXRegXRegXReg:
      case kMachineOpVaddsdXRegXRegXReg:
      case kMachineOpVsubssXRegXRegXReg:
      case kMachineOpVsubsdXRegXRegXReg:
      case kMachineOpVmulssXRegXRegXReg:
      case kMachineOpVmulsdXRegXRegXReg:
      case kMachineOpCopy:
      case kMachineOpPseudoDefReg:
      case kMachineOpPxorXRegXReg:
      case kMachineOpMovssXRegXReg:
      case kMachineOpMovqXRegXReg:
      case kMachineOpAddssXRegXReg:
      case kMachineOpAddsdXRegXReg:
      case kMachineOpSubssXRegXReg:
      case kMachineOpSubsdXRegXReg:
      case kMachineOpMulssXRegXReg:
      case kMachineOpMulsdXRegXReg:
        return true;
      default:
        return false;
    }
  };
  if (incoming.size() != 2 || incoming.back() != edge || gap.size() > kMaxCopies ||
      !std::all_of(gap.begin(), gap.end(), can_copy)) {
    return false;
  }
  auto& body = edge->src()->insn_list();
  auto* target = HoldsOnImmediate(cond, fccmp_nzcv_) ? then_bb : else_bb;
  for (auto* op : gap) {
    body.insert(std::prev(body.end()), builder_.ir()->CloneInsn(op));
  }
  static_cast<berberis::Branch*>(body.back())->set_then_bb(target);
  edge->set_dst(target);
  target->in_edges().push_back(edge);
  incoming.pop_back();
  return true;
}

void HeavyOptimizerFrontend::EmitCondBranch(Decoder::Condition cond,
                                            MachineBasicBlock* then_bb,
                                            MachineBasicBlock* else_bb) {
  auto& insns = builder_.bb()->insn_list();
  const bool empty = insns.empty();
  auto last = empty ? insns.end() : std::prev(insns.end());
  auto taken = EmitHostCondition(builder_, cond, GetFlagsRegister());
  builder_.Gen<CondBranch>(taken, then_bb, else_bb, GetFlagsRegister());
  cond_branch_tests_.push_back(
      {cond, empty ? insns.begin() : std::next(last), std::prev(insns.end())});
}

// B.cond (conditional). AL/NV are unconditional. Otherwise split into a taken
// then_bb (GenJump to the target) and a fall-through else_bb in which
// translation continues.
void HeavyOptimizerFrontend::BranchCond(Decoder::Condition cond, int32_t offset) {
  if (!success()) {
    return;
  }
  GuestAddr target = GetInsnAddr() + offset;

  // AL/NV always branch: lower as an unconditional B.
  if (cond == Decoder::Condition::kAl || cond == Decoder::Condition::kNv) {
    is_uncond_branch_ = true;
    GenJump(target);
    return;
  }

  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* then_bb = ir->NewBasicBlock();
  MachineBasicBlock* else_bb = ir->NewBasicBlock();
  ir->AddEdge(cur_bb, then_bb);
  ir->AddEdge(cur_bb, else_bb);

  std::optional<NZCVStoreTail> tail = TakeNZCVStoreTail(cond);
  if (tail) {
    // StartInsn recorded this B.cond's position as the store just removed;
    // point it at the ReadFlags so the iterator stays valid. A jump to
    // this B.cond never uses it: AddFusedCondBranchEntries gives it an entry.
    insn_positions_.back() = builder_.GetMachineInsnPosition();
    fused_cond_branches_.push_back({GetInsnAddr(), cond, *tail, then_bb, else_bb});
    builder_.Gen<CondBranch>(tail->host_cond, then_bb, else_bb, tail->host_flags);
  } else {
    // A lone FCCMP followed by B.cond is faster with the original shared
    // test. Only redirect the final branch of an already threaded chain.
    if (fccmp_in_chain_) {
      ThreadFccmpFallback(cond, then_bb, else_bb);
    }
    EmitCondBranch(cond, then_bb, else_bb);
  }

  builder_.StartBasicBlock(then_bb);
  if (tail) {
    EmitNZCVStoreTail(*tail);
  }
  GenJump(target);

  // Continue translating the not-taken path. A backward target is handled as an
  // in-region back-edge by GenJump+ResolveJumps (with the pending-signal
  // check), so do NOT set is_uncond_branch_/region-end here.
  builder_.StartBasicBlock(else_bb);
  if (tail) {
    EmitNZCVStoreTail(*tail);
  }
}

// A B.cond right after a flag-setting instruction finds the current block
// ending with that instruction's EmitMaterializeNZCV sequence:
//   ReadFlags raw, flags   (LAHF + SETO: reads the host flags only)
//   AND raw, kFlagsNZCVMask
//   XOR raw, kFlagCarry          (only for a subtraction)
//   MOVW cpu.flags, raw
// The host flags still hold the setter's result at the ReadFlags, and
// the packed NZCV is N = SF, Z = ZF, C = CF ^ is_sub, V = OF, so every ARM
// condition is one x86 condition on them, except HI/LS when C = CF (x86 has no
// single test for CF && !ZF). In that case the AND, XOR and store are removed
// here, since they clobber the host flags, and the caller branches on the host
// flags and re-emits them in both successors with EmitNZCVStoreTail. The
// stored NZCV is the same on every path. A block that does not end with the
// sequence (a setter in another block, or anything emitted after it) keeps
// EmitCondBranch's read of cpu.flags, and so does a jump from elsewhere in the
// region to the B.cond itself (AddFusedCondBranchEntries).
std::optional<HeavyOptimizerFrontend::NZCVStoreTail> HeavyOptimizerFrontend::TakeNZCVStoreTail(
    Decoder::Condition cond) {
  auto& insns = builder_.bb()->insn_list();
  auto it = insns.end();
  auto previous = [&]() -> const MachineInsn* {
    if (it == insns.begin()) {
      return nullptr;
    }
    return *--it;
  };

  // Walk back over the gap: instructions of the guest instructions between the
  // setter and the B.cond that leave the host flags and cpu.flags alone.
  std::array<const MachineInsn*, kMaxNZCVGapInsns + 1> tail_insns;
  size_t num_tail_insns = 0;
  const MachineInsn* store = previous();
  while (store != nullptr && !IsNZCVStore(store)) {
    if (num_tail_insns == kMaxNZCVGapInsns || !IsNZCVGapInsn(store)) {
      return std::nullopt;
    }
    tail_insns[num_tail_insns++] = store;
    store = previous();
  }
  if (store == nullptr) {
    return std::nullopt;
  }
  tail_insns[num_tail_insns++] = store;
  auto store_it = it;
  auto tail = MatchNZCVStoreTail(cond, insns.begin(), it);
  if (!tail) {
    return std::nullopt;
  }
  auto read_it = it;
  // The guest instructions of the gap start right after the store or a gap
  // instruction. Point the ones at the store (to be erased) at the
  // ReadFlags, and find where the gap starts: a jump into it cannot
  // reach the B.cond's host flags (AddFusedCondBranchEntries).
  GuestAddr gap_begin = GetInsnAddr();
  auto in_tail = [&](const MachineInsnPosition& pos) {
    if (pos.first != builder_.bb() || !pos.second.has_value()) {
      return false;
    }
    const MachineInsn* insn = *pos.second.value();
    return std::find(tail_insns.begin(), tail_insns.begin() + num_tail_insns, insn) !=
           tail_insns.begin() + num_tail_insns;
  };
  while (gap_begin != start_pc_) {
    auto& pos = *FindInsnPosition(gap_begin - kInsnSize);
    if (!in_tail(pos)) {
      break;
    }
    if (pos.second.value() == store_it) {
      pos.second = read_it;
    }
    gap_begin -= kInsnSize;
  }

  insns.erase(std::next(read_it), std::next(store_it));
  tail->gap_begin = gap_begin;
  return tail;
}

std::optional<HeavyOptimizerFrontend::NZCVStoreTail> HeavyOptimizerFrontend::MatchNZCVStoreTail(
    Decoder::Condition cond,
    MachineInsnList::iterator begin,
    MachineInsnList::iterator& it) {
  using HostCond = x86_64::Assembler::Condition;
  auto previous = [&]() -> const MachineInsn* { return it == begin ? nullptr : *--it; };
  Register raw = (*it)->RegAt(1);

  const MachineInsn* insn = previous();
  bool is_sub = false;
  if (insn != nullptr && insn->opcode() == kMachineOpXorlRegImm) {
    if (insn->RegAt(0) != raw || x86_64::AsMachineInsnX86_64(insn)->imm() != CPUState::kFlagCarry) {
      return std::nullopt;
    }
    is_sub = true;
    insn = previous();
  }
  if (insn == nullptr || insn->opcode() != kMachineOpAndlRegImm || insn->RegAt(0) != raw ||
      x86_64::AsMachineInsnX86_64(insn)->imm() != kFlagsNZCVMask) {
    return std::nullopt;
  }

  const MachineInsn* read = previous();
  // The overflow variant is its own opcode now, so the opcode test alone says
  // what with_overflow() used to.
  if (read == nullptr || read->opcode() != kMachineOpReadFlagsWithOverflow ||
      read->RegAt(0) != raw) {
    return std::nullopt;
  }

  HostCond host_cond;
  switch (cond) {
    case Decoder::Condition::kEq:
      host_cond = HostCond::kZero;
      break;
    case Decoder::Condition::kNe:
      host_cond = HostCond::kNotZero;
      break;
    case Decoder::Condition::kCs:
      host_cond = is_sub ? HostCond::kNotCarry : HostCond::kCarry;
      break;
    case Decoder::Condition::kCc:
      host_cond = is_sub ? HostCond::kCarry : HostCond::kNotCarry;
      break;
    case Decoder::Condition::kMi:
      host_cond = HostCond::kSign;
      break;
    case Decoder::Condition::kPl:
      host_cond = HostCond::kNotSign;
      break;
    case Decoder::Condition::kVs:
      host_cond = HostCond::kOverflow;
      break;
    case Decoder::Condition::kVc:
      host_cond = HostCond::kNoOverflow;
      break;
    case Decoder::Condition::kHi:  // C==1 && Z==0: CF==0 && ZF==0 after a subtraction.
      if (!is_sub) {
        return std::nullopt;
      }
      host_cond = HostCond::kAbove;
      break;
    case Decoder::Condition::kLs:  // C==0 || Z==1: CF==1 || ZF==1 after a subtraction.
      if (!is_sub) {
        return std::nullopt;
      }
      host_cond = HostCond::kBelowEqual;
      break;
    case Decoder::Condition::kGe:
      host_cond = HostCond::kGreaterEqual;
      break;
    case Decoder::Condition::kLt:
      host_cond = HostCond::kLess;
      break;
    case Decoder::Condition::kGt:
      host_cond = HostCond::kGreater;
      break;
    case Decoder::Condition::kLe:
      host_cond = HostCond::kLessEqual;
      break;
    case Decoder::Condition::kAl:
    case Decoder::Condition::kNv:
      return std::nullopt;
  }

  return NZCVStoreTail{raw, read->RegAt(1), is_sub, host_cond, /*gap_begin=*/0};
}

bool HeavyOptimizerFrontend::IsNZCVStore(const MachineInsn* insn) {
  return insn->opcode() == kMachineOpMovwMemBaseDispReg &&
         insn->RegAt(0) == x86_64::kMachineRegRBP &&
         x86_64::AsMachineInsnX86_64(insn)->disp() == offsetof(ThreadState, cpu.flags);
}

// A gap instruction must keep the host flags (no FLAGS operand: no flag setter,
// flag reader or call), must not fault (a fault would see the stale cpu.flags
// the erased store leaves until a successor writes it), and must not access
// cpu.flags through the ThreadState.
bool HeavyOptimizerFrontend::IsNZCVGapInsn(const MachineInsn* insn) {
  if (insn->recovery_bb() != nullptr || insn->recovery_pc() != 0 ||
      insn->opcode() == kMachineOpCallImm || insn->opcode() == kMachineOpJump ||
      insn->opcode() == kMachineOpBranch || insn->opcode() == kMachineOpCondBranch ||
      insn->opcode() == kMachineOpIndirectJump) {
    return false;
  }
  bool uses_thread_state = false;
  for (int i = 0; i < insn->NumRegOperands(); i++) {
    if (insn->RegAt(i) == x86_64::kMachineRegFLAGS ||
        insn->RegKindAt(i).RegClass()->IsSubsetOf(&x86_64::kFLAGS)) {
      return false;
    }
    uses_thread_state |= insn->RegAt(i) == x86_64::kMachineRegRBP;
  }
  if (!uses_thread_state) {
    return true;
  }
  // Only accept a simple [RBP + disp] access. Unused displacement fields
  // are uninitialized, and indexed or additional addresses need more analysis.
  auto [base, index] = x86_64::OpcodeHasMemoryBaseIndex(insn->opcode(), 0);
  if (!base || index) {
    return false;
  }
  for (size_t operand = 1; operand < 3; ++operand) {
    auto [extra_base, extra_index] = x86_64::OpcodeHasMemoryBaseIndex(insn->opcode(), operand);
    if (extra_base || extra_index) {
      return false;
    }
  }
  // Any access of up to 32 bytes that could overlap the 16-bit cpu.flags.
  const int64_t flags_disp = offsetof(ThreadState, cpu.flags);
  const int64_t offset = static_cast<int32_t>(x86_64::AsMachineInsnX86_64(insn)->disp());
  return offset <= flags_disp - 32 || offset >= flags_disp + 2;
}

void HeavyOptimizerFrontend::EmitNZCVStoreTail(const NZCVStoreTail& tail) {
  Register raw = tail.raw;
  raw = std::get<0>(GenInPlace<x86_64::AndlRegImm>(raw, static_cast<int32_t>(kFlagsNZCVMask)));
  if (tail.is_sub) {
    raw = std::get<0>(
        GenInPlace<x86_64::XorlRegImm>(raw, static_cast<int32_t>(CPUState::kFlagCarry)));
  }
  GenRaw<x86_64::MovwOpReg>({.base = x86_64::kMachineRegRBP,
                             .disp = static_cast<int32_t>(offsetof(ThreadState, cpu.flags))},
                            raw);
}

// An in-region jump to a fused B.cond arrives without the setter's host flags
// or `raw`, so it cannot enter the setter's block at the CondBranch.
// Give it an entry block that loads `raw` from cpu.flags (pre-inverting C for a
// subtraction, so the successors' AND/XOR/store write back the same NZCV) and
// branches on the stored NZCV like an unfused B.cond, into the same
// successors. The B.cond's branch target then starts that block. Runs in
// Finalize before ResolveJumps, which is the only user of the target positions.
void HeavyOptimizerFrontend::AddFusedCondBranchEntries() {
  if (fused_cond_branches_.empty()) {
    return;
  }
  auto* ir = builder_.ir();
  ArenaVector<GuestAddr> jump_targets(ir->arena());
  for (auto* bb : ir->bb_list()) {
    if (bb->is_recovery() || bb->insn_list().empty()) {
      continue;
    }
    const MachineInsn* last_insn = bb->insn_list().back();
    if (last_insn->opcode() != kMachineOpJump) {
      continue;
    }
    auto* jump = static_cast<const Jump*>(last_insn);
    if (jump->kind() == Jump::Kind::kSyscall ||
        jump->kind() == Jump::Kind::kExitGeneratedCode ||
        jump->kind() == Jump::Kind::kInterpret) {
      continue;
    }
    jump_targets.push_back(jump->target());
  }

  const int32_t flags_disp = static_cast<int32_t>(offsetof(ThreadState, cpu.flags));
  for (const auto& fused : fused_cond_branches_) {
    if (!Contains(jump_targets, fused.addr)) {
      continue;
    }
    auto* entry_bb = ir->NewBasicBlock();
    builder_.StartBasicBlock(entry_bb);
    GenRaw<x86_64::MovwRegOp>(fused.tail.raw, {.base = x86_64::kMachineRegRBP, .disp = flags_disp});
    if (fused.tail.is_sub) {
      GenInPlace<x86_64::XorlRegImm>(fused.tail.raw, static_cast<int32_t>(CPUState::kFlagCarry));
    }
    EmitCondBranch(fused.cond, fused.then_bb, fused.else_bb);
    ir->AddEdge(entry_bb, fused.then_bb);
    ir->AddEdge(entry_bb, fused.else_bb);
    *FindInsnPosition(fused.addr) = MachineInsnPosition{entry_bb, std::nullopt};
  }

  // A jump into a gap would run the rest of the gap and reach the
  // CondBranch without the setter's host flags. Leave it a region exit:
  // the gap's guest code is translated again from that address.
  for (const auto& fused : fused_cond_branches_) {
    for (GuestAddr addr = fused.tail.gap_begin; addr < fused.addr; addr += kInsnSize) {
      if (Contains(jump_targets, addr)) {
        *FindInsnPosition(addr) = MachineInsnPosition{};
      }
    }
  }
}

// CBZ (is_nonzero=false) / CBNZ (is_nonzero=true). Test the source for zero and
// branch like B.cond, mirroring lite_translator.h::CompareAndBranch.
void HeavyOptimizerFrontend::CompareAndBranch(bool is_nonzero,
                                              bool is_64bit,
                                              Register src,
                                              int32_t offset) {
  if (!success()) {
    return;
  }
  // TEST sets ZF=1 when src is zero. CBNZ branches when nonzero (ZF==0 ->
  // kNotZero); CBZ branches when zero (ZF==1 -> kZero).
  Register flags = is_64bit ? std::get<0>(Gen<x86_64::TestqRegReg>(src, src))
                            : std::get<0>(Gen<x86_64::TestlRegReg>(src, src));
  using Cond = x86_64::Assembler::Condition;
  BranchOnHostFlags(is_nonzero ? Cond::kNotZero : Cond::kZero, flags, offset);
}

void HeavyOptimizerFrontend::CmpBranch(Decoder::Condition cond,
                                       bool is_64bit,
                                       Register lhs,
                                       Register rhs,
                                       int32_t offset) {
  if (!success()) {
    return;
  }
  // CMP produces temporary host flags only. ARM HS/LO correspond to !CF/CF.
  using C = Decoder::Condition;
  using Host = x86_64::Assembler::Condition;
  Host taken;
  switch (cond) {
    case C::kEq: taken = Host::kEqual; break;
    case C::kNe: taken = Host::kNotEqual; break;
    case C::kGt: taken = Host::kGreater; break;
    case C::kGe: taken = Host::kGreaterEqual; break;
    case C::kLt: taken = Host::kLess; break;
    case C::kHi: taken = Host::kAbove; break;
    case C::kCs: taken = Host::kAboveEqual; break;
    case C::kCc: taken = Host::kBelow; break;
    default: CHECK(false); return;
  }
  Register flags = is_64bit ? std::get<0>(Gen<x86_64::CmpqRegReg>(lhs, rhs))
                            : std::get<0>(Gen<x86_64::CmplRegReg>(lhs, rhs));
  BranchOnHostFlags(taken, flags, offset);
}

void HeavyOptimizerFrontend::BranchOnHostFlags(x86_64::Assembler::Condition cond,
                                               Register flags,
                                               int32_t offset) {
  GuestAddr target = GetInsnAddr() + offset;

  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* then_bb = ir->NewBasicBlock();
  MachineBasicBlock* else_bb = ir->NewBasicBlock();
  ir->AddEdge(cur_bb, then_bb);
  ir->AddEdge(cur_bb, else_bb);

  builder_.Gen<CondBranch>(cond, then_bb, else_bb, flags);

  builder_.StartBasicBlock(then_bb);
  GenJump(target);

  builder_.StartBasicBlock(else_bb);
}

// TBZ (is_nonzero=false) / TBNZ (is_nonzero=true). Test one bit of src and
// branch like B.cond, mirroring lite_translator.h::TestAndBranch.
void HeavyOptimizerFrontend::TestAndBranch(bool is_nonzero,
                                           Register src,
                                           uint8_t bit,
                                           int32_t offset) {
  if (!success()) {
    return;
  }
  GuestAddr target = GetInsnAddr() + offset;

  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* then_bb = ir->NewBasicBlock();
  MachineBasicBlock* else_bb = ir->NewBasicBlock();
  ir->AddEdge(cur_bb, then_bb);
  ir->AddEdge(cur_bb, else_bb);

  // TBNZ branches when the bit is set. TEST fuses with the branch, BT doesn't,
  // but TEST has no immediate for bits 32 to 62.
  using Cond = x86_64::Assembler::Condition;
  Register flags;
  Cond is_set;
  if (bit < 32) {
    flags = std::get<0>(Gen<x86_64::TestlRegImm>(src, static_cast<int32_t>(uint32_t{1} << bit)));
    is_set = Cond::kNotZero;
  } else if (bit == 63) {
    flags = std::get<0>(Gen<x86_64::TestqRegReg>(src, src));
    is_set = Cond::kSign;
  } else {
    // CF = bit of src.
    flags = std::get<0>(Gen<x86_64::BtqRegImm>(src, static_cast<int8_t>(bit)));
    is_set = Cond::kCarry;
  }
  builder_.Gen<CondBranch>(is_nonzero ? is_set : ToReverseCond(is_set), then_bb, else_bb, flags);

  builder_.StartBasicBlock(then_bb);
  GenJump(target);

  builder_.StartBasicBlock(else_bb);
}

// CSEL/CSINC/CSINV/CSNEG. Materialize the false case (transform(src2)) into a
// result vreg, then conditionally overwrite it with src1 when `cond` holds.
// Mirrors lite_translator.h::ConditionalSelect. AL/NV always select src1.
Register HeavyOptimizerFrontend::ConditionalSelect(Decoder::ConditionalSelectOpcode opcode,
                                                   bool is_64bit,
                                                   Register src1,
                                                   Register src2,
                                                   Decoder::Condition cond) {
  if (!success()) {
    return AllocTempReg();
  }

  // All false-case transforms commute with truncation to 32 bits. Select
  // at full width and zero-extend once, even if the CMOV was not taken.
  auto finish = [&](Register value) -> Register {
    return is_64bit ? value : std::get<0>(Gen<x86_64::MovlRegReg>(value));
  };
  if (cond == Decoder::Condition::kAl || cond == Decoder::Condition::kNv) {
    return finish(src1);
  }

  Register result;
  switch (opcode) {
    case Decoder::ConditionalSelectOpcode::kCsel:
      result = Copy(src2);
      break;
    case Decoder::ConditionalSelectOpcode::kCsinc: {
      // ADD would destroy the preceding comparison's FLAGS before CMOV.
      // LEA wraps identically and has no memory access. For CSET and other
      // XZR/WZR forms the decoder just materialized zero for src2.
      const auto& list = builder_.bb()->insn_list();
      if (!list.empty() && list.back()->opcode() == kMachineOpMovqRegImm &&
          list.back()->RegAt(0) == src2 && x86_64::AsMachineInsnX86_64(list.back())->imm() == 0) {
        result = GetImm(1);
      } else {
        result = std::get<0>(Gen<x86_64::LeaqRegOp>({.base = src2, .disp = 1}));
      }
      break;
    }
    case Decoder::ConditionalSelectOpcode::kCsinv:
      result = std::get<0>(GenInPlace<x86_64::NotqReg>(Copy(src2)));
      break;
    case Decoder::ConditionalSelectOpcode::kCsneg:
      result = std::get<0>(GenInPlace<x86_64::SubqRegReg>(GetImm(0), src2));
      break;
  }

  // The transform may clobber host FLAGS, so test the guest NZCV last.
  auto& insns = builder_.bb()->insn_list();
  auto transform = std::prev(insns.end());
  auto taken = EmitHostCondition(builder_, cond, GetFlagsRegister());
  GenRaw<x86_64::CmovqRegReg>(taken, result, src1, GetFlagsRegister());
  cond_selects_.push_back({.addr = GetInsnAddr(),
                           .cond = cond,
                           .predicate = std::next(transform),
                           .cmov = std::prev(insns.end())});
  return finish(result);
}

void HeavyOptimizerFrontend::FuseCondSelects() {
  for (const auto& select : cond_selects_) {
    // ResolveJumps splits at direct entries. A select at the start of a
    // block must use the saved NZCV, even when the previous guest op was CMP.
    const auto& [bb, start] = *FindInsnPosition(select.addr);
    if (!bb || *start == bb->insn_list().begin()) {
      continue;
    }
    auto& insns = bb->insn_list();
    auto read = std::prev(*start);
    // SUBS/ADDS/ANDS with a real destination commit their GPR after NZCV.
    // Keep that write before the select's reads, even for aliased operands.
    if (read != insns.begin() && (*read)->opcode() == kMachineOpMovqMemBaseDispReg &&
        (*read)->RegAt(0) == x86_64::kMachineRegRBP && IsNZCVGapInsn(*read) &&
        x86_64::AsMachineInsnX86_64(*read)->disp() - offsetof(ThreadState, cpu.x) <=
            sizeof(CPUState::x) - sizeof(uint64_t)) {
      --read;
    }
    if (!IsNZCVStore(*read) || !std::all_of(*start, select.predicate, IsNZCVGapInsn)) {
      continue;
    }
    auto after_store = std::next(read);
    auto tail = MatchNZCVStoreTail(select.cond, insns.begin(), read);
    if (!tail) {
      continue;
    }
    // CMOV leaves FLAGS intact. Move the complete NZCV write after it so
    // subsequent readers and exits see the same flags as before.
    auto* cmov = x86_64::AsMachineInsnX86_64(*select.cmov);
    cmov->set_cond(tail->host_cond);
    cmov->SetRegAt(2, tail->host_flags);
    insns.erase(select.predicate, select.cmov);
    insns.splice(std::next(select.cmov), insns, read, after_store);
  }
}

// UDIV Xd/Wd, Xn/Wn, Xm/Wm. ARM division never traps: if the divisor is 0 the
// result is 0. x86 DIV #DE-faults on a zero divisor, so guard it with a branch.
// Mirrors lite_translator.h::DataProc2Src kUdiv. The dividend goes into RAX and
// the high half (zero, unsigned) into RDX; the DivRegRegReg pseudo-op binds
// those fixed registers via the Gen<> SSA wrapper, so the divisor stays a free
// vreg. A 32-bit DIV writes EAX, which zero-extends to the X register.
Register HeavyOptimizerFrontend::EmitUDiv(bool is_64bit, Register src1, Register src2) {
  if (!success()) {
    return AllocTempReg();
  }

  Register result = AllocTempReg();
  // Divide-by-zero path writes 0; the divide path overwrites result with the
  // quotient. Both edges define `result`, so it holds the right value at merge.
  Register zero = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));
  builder_.Gen<berberis::Copy>(result, zero, kMeta<&x86_64::kGeneralReg64>);

  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* div_bb = ir->NewBasicBlock();
  MachineBasicBlock* merge_bb = ir->NewBasicBlock();
  ir->AddEdge(cur_bb, div_bb);
  ir->AddEdge(cur_bb, merge_bb);

  // TEST sets ZF=1 when the divisor is zero -> skip the divide (result stays 0).
  Register flags = is_64bit ? std::get<0>(Gen<x86_64::TestqRegReg>(src2, src2))
                            : std::get<0>(Gen<x86_64::TestlRegReg>(src2, src2));
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kZero, merge_bb, div_bb, flags);

  builder_.StartBasicBlock(div_bb);
  // High half of the dividend is 0 for unsigned division.
  Register hi = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));
  Register quotient;
  if (is_64bit) {
    quotient = std::get<0>(Gen<x86_64::DivqRegRegReg>(src1, hi, src2));
  } else {
    quotient = std::get<0>(Gen<x86_64::DivlRegRegReg>(src1, hi, src2));
  }
  builder_.Gen<berberis::Copy>(result, quotient, kMeta<&x86_64::kGeneralReg64>);
  ir->AddEdge(div_bb, merge_bb);
  builder_.Gen<berberis::Branch>(merge_bb);

  builder_.StartBasicBlock(merge_bb);
  return result;
}

// SDIV Xd/Wd, Xn/Wn, Xm/Wm. ARM division never traps: Rm==0 -> 0, and the
// INT_MIN/-1 overflow case -> INT_MIN (x86 IDIV #DE-faults on both). Mirrors
// lite_translator.h::DataProc2Src kSdiv. Three blocks: zero divisor (result
// stays 0), divisor==-1 (result = -Rn, which is INT_MIN for INT_MIN input and
// correct for every other Rn), and the real IDIV (RDX = sign-extension of RAX).
Register HeavyOptimizerFrontend::EmitSDiv(bool is_64bit, Register src1, Register src2) {
  if (!success()) {
    return AllocTempReg();
  }

  Register result = AllocTempReg();
  Register zero = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));
  builder_.Gen<berberis::Copy>(result, zero, kMeta<&x86_64::kGeneralReg64>);

  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* nonzero_bb = ir->NewBasicBlock();
  MachineBasicBlock* neg_one_bb = ir->NewBasicBlock();
  MachineBasicBlock* div_bb = ir->NewBasicBlock();
  MachineBasicBlock* merge_bb = ir->NewBasicBlock();

  // Divisor == 0 -> result stays 0.
  ir->AddEdge(cur_bb, merge_bb);
  ir->AddEdge(cur_bb, nonzero_bb);
  Register zflags = is_64bit ? std::get<0>(Gen<x86_64::TestqRegReg>(src2, src2))
                             : std::get<0>(Gen<x86_64::TestlRegReg>(src2, src2));
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kZero, merge_bb, nonzero_bb, zflags);

  // Divisor == -1 -> result = -Rn (= INT_MIN when Rn==INT_MIN, no IDIV).
  builder_.StartBasicBlock(nonzero_bb);
  ir->AddEdge(nonzero_bb, neg_one_bb);
  ir->AddEdge(nonzero_bb, div_bb);
  Register cflags = is_64bit
                        ? std::get<0>(Gen<x86_64::CmpqRegImm>(src2, int32_t{-1}))
                        : std::get<0>(Gen<x86_64::CmplRegImm>(src2, int32_t{-1}));
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kEqual, neg_one_bb, div_bb, cflags);

  // result = 0 - Rn (the heavy IR has no NEG op; a 32-bit sub zero-extends).
  builder_.StartBasicBlock(neg_one_bb);
  Register negbase = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));
  Register neg;
  if (is_64bit) {
    neg = std::get<0>(GenInPlace<x86_64::SubqRegReg>(negbase, src1));
  } else {
    neg = std::get<0>(GenInPlace<x86_64::SublRegReg>(negbase, src1));
  }
  builder_.Gen<berberis::Copy>(result, neg, kMeta<&x86_64::kGeneralReg64>);
  ir->AddEdge(neg_one_bb, merge_bb);
  builder_.Gen<berberis::Branch>(merge_bb);

  // Real division: RDX = sign-extension of the dividend (CQO/CDQ equivalent).
  builder_.StartBasicBlock(div_bb);
  Register quotient;
  if (is_64bit) {
    Register hi = std::get<0>(Gen<x86_64::SarqRegImm>(Copy(src1), int8_t{63}));
    quotient = std::get<0>(Gen<x86_64::IdivqRegRegReg>(src1, hi, src2));
  } else {
    Register hi = std::get<0>(Gen<x86_64::SarlRegImm>(
        std::get<0>(Gen<x86_64::MovlRegReg>(src1)), int8_t{31}));
    quotient = std::get<0>(Gen<x86_64::IdivlRegRegReg>(src1, hi, src2));
  }
  builder_.Gen<berberis::Copy>(result, quotient, kMeta<&x86_64::kGeneralReg64>);
  ir->AddEdge(div_bb, merge_bb);
  builder_.Gen<berberis::Branch>(merge_bb);

  builder_.StartBasicBlock(merge_bb);
  return result;
}

// CCMP/CCMN. If `cond` holds, set NZCV from a real CMP (is_neg=false) / CMN
// (is_neg=true); otherwise set NZCV from the 4-bit nzcv immediate. Mirrors
// lite_translator.cc::ConditionalCompare with then/else/merge basic blocks.
void HeavyOptimizerFrontend::ConditionalCompare(bool is_neg,
                                                bool is_64bit,
                                                Register rn,
                                                Register rm,
                                                Decoder::Condition cond,
                                                uint8_t nzcv) {
  if (!success()) {
    return;
  }

  const int32_t flags_disp = static_cast<int32_t>(offsetof(ThreadState, cpu.flags));

  // Pack the immediate-path NZCV: ARM bit3=N,bit2=Z,bit1=C,bit0=V map to
  // cpu.flags N@15, Z@14, C@8, V@0 (the same layout EmitMaterializeNZCV writes).
  auto emit_immediate_path = [&]() {
    uint16_t flags_val = 0;
    if (nzcv & 0x8) {
      flags_val |= CPUState::kFlagNegative;
    }
    if (nzcv & 0x4) {
      flags_val |= CPUState::kFlagZero;
    }
    if (nzcv & 0x2) {
      flags_val |= CPUState::kFlagCarry;
    }
    if (nzcv & 0x1) {
      flags_val |= CPUState::kFlagOverflow;
    }
    Register imm_reg = GetImm(flags_val);
    GenRaw<x86_64::MovwOpReg>({.base = x86_64::kMachineRegRBP, .disp = flags_disp}, imm_reg);
  };

  // The compare path: CMP is non-destructive (CmpqRegReg only defs FLAGS); CMN
  // has no non-destructive x86 add, so add rn+rm into a scratch (never into rn,
  // which is the live guest register under register mapping) and take its flags.
  auto emit_compare_path = [&]() {
    Register flags;
    if (is_64bit) {
      if (is_neg) {
        Register tmp = Copy(rn);
        flags = std::get<1>(GenInPlace<x86_64::AddqRegReg>(tmp, rm));
      } else {
        flags = std::get<0>(Gen<x86_64::CmpqRegReg>(rn, rm));
      }
    } else {
      if (is_neg) {
        Register tmp = std::get<0>(Gen<x86_64::MovlRegReg>(rn));
        flags = std::get<1>(GenInPlace<x86_64::AddlRegReg>(tmp, rm));
      } else {
        flags = std::get<0>(Gen<x86_64::CmplRegReg>(rn, rm));
      }
    }
    EmitMaterializeNZCV(flags, /*is_sub=*/!is_neg);
  };

  // AL/NV: always the compare path (no branch).
  if (cond == Decoder::Condition::kAl || cond == Decoder::Condition::kNv) {
    emit_compare_path();
    return;
  }

  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* cmp_bb = ir->NewBasicBlock();   // condition met -> real compare
  MachineBasicBlock* imm_bb = ir->NewBasicBlock();   // condition not met -> nzcv imm
  MachineBasicBlock* merge_bb = ir->NewBasicBlock();
  ir->AddEdge(cur_bb, cmp_bb);
  ir->AddEdge(cur_bb, imm_bb);

  EmitCondBranch(cond, cmp_bb, imm_bb);

  builder_.StartBasicBlock(cmp_bb);
  emit_compare_path();
  ir->AddEdge(cmp_bb, merge_bb);
  builder_.Gen<berberis::Branch>(merge_bb);

  builder_.StartBasicBlock(imm_bb);
  emit_immediate_path();
  ir->AddEdge(imm_bb, merge_bb);
  builder_.Gen<berberis::Branch>(merge_bb);

  builder_.StartBasicBlock(merge_bb);
}

// The flags of (U)COMIS{S,D} n, m for the four outcomes, and the Arm NZCV:
//   less        CF            N     (0x8000)
//   equal       ZF            Z,C   (0x4100)
//   greater     none          C     (0x0100)
//   unordered   CF, ZF, PF    C,V   (0x0101)
Register HeavyOptimizerFrontend::EmitFpHostCompare(const ScalarCompare& compare, bool swap) {
  MachineReg a = compare.n.machine_reg();
  MachineReg b = GetSecondOperand(compare).machine_reg();
  if (swap) {
    std::swap(a, b);
  }
  if (compare.signal_nans) {
    return compare.is_double ? std::get<0>(Gen<x86_64::ComisdXRegXReg>(a, b))
                             : std::get<0>(Gen<x86_64::ComissXRegXReg>(a, b));
  }
  return compare.is_double ? std::get<0>(Gen<x86_64::UcomisdXRegXReg>(a, b))
                           : std::get<0>(Gen<x86_64::UcomissXRegXReg>(a, b));
}

void HeavyOptimizerFrontend::EmitFpNZCV(const ScalarCompare& compare) {
  Register flags = EmitFpHostCompare(compare, /*swap=*/false);
  Register nzcv = std::get<0>(Gen<x86_64::MovlRegImm>(int32_t{kFlagsFpGreater}));
  // MOV and CMOV keep the host flags. Unordered comes last: it also has the
  // host flags of the other two.
  auto select = [&](x86_64::Assembler::Condition cond, uint16_t value) {
    Register imm = std::get<0>(Gen<x86_64::MovlRegImm>(int32_t{value}));
    GenRaw<x86_64::CmovqRegReg>(cond, nzcv, imm, flags);
  };
  select(x86_64::Assembler::Condition::kBelow, kFlagsFpLess);
  select(x86_64::Assembler::Condition::kEqual, kFlagsFpEqual);
  select(x86_64::Assembler::Condition::kParityEven, kFlagsFpUnordered);
  GenRaw<x86_64::MovwOpReg>({.base = x86_64::kMachineRegRBP,
                             .disp = static_cast<int32_t>(offsetof(ThreadState, cpu.flags))},
                            nzcv);
}

Register HeavyOptimizerFrontend::TestFpcr(int32_t bits) {
  // All of these controls are in the high half. An explicit context load
  // lets the loop optimizer keep it in a register. MSR FPCR ends the region.
  CHECK_EQ(bits & 0xffff, 0);
  auto control = std::get<0>(Gen<x86_64::MovwRegOp>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr) + 2}));
  return std::get<0>(Gen<x86_64::TestwRegImm>(control, static_cast<int16_t>(bits >> 16)));
}

// Only skip work that records IDC. DAZ must still handle the numerical
// result, and conversions using raw bits must still classify their input.
void HeavyOptimizerFrontend::SkipIfIdcSet(MachineBasicBlock* done) {
  auto* ir = builder_.ir();
  auto* inspect = ir->NewBasicBlock();
  inspect->MarkAsCold();
  Register flags = std::get<0>(Gen<x86_64::TestlOpImm>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.emulated_fpsr)}, 1 << 7));
  ir->AddEdge(builder_.bb(), done);
  ir->AddEdge(builder_.bb(), inspect);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, done, inspect, flags);
  builder_.StartBasicBlock(inspect);
}

MachineReg HeavyOptimizerFrontend::LoadFpSubnormalBias(bool is_double) {
  if (is_double && !host_platform::kHasSSE4_2) return no_register;
  auto base = std::get<0>(Gen<x86_64::MovqRegImm>(
      reinterpret_cast<uintptr_t>(FpSubnormalBias(is_double))));
  return std::get<0>(Gen<x86_64::MovdqaXRegOp>({.base = base}));
}

MachineReg HeavyOptimizerFrontend::FpSubnormalMask(FpRegister input,
                                                   bool is_double,
                                                   MachineReg bias,
                                                   std::optional<FpRegister> other) {
  if (!is_double) {
    auto biased = [&](FpRegister value) {
      auto bits = CopySimd(value).machine_reg();
      GenRaw<x86_64::PslldXRegImm>(bits, int8_t{1});
      GenRaw<x86_64::PadddXRegXReg>(bits, bias);
      return bits;
    };
    auto any = biased(input);
    if (other && host_platform::kHasSSE4_1) {
      // max(a, b) > bias iff at least one of the two signed values exceeds it.
      GenRaw<x86_64::PmaxsdXRegXReg>(any, biased(*other));
    }
    GenRaw<x86_64::PcmpgtdXRegXReg>(any, bias);
    if (other && !host_platform::kHasSSE4_1) {
      auto second = biased(*other);
      GenRaw<x86_64::PcmpgtdXRegXReg>(second, bias);
      GenRaw<x86_64::PorXRegXReg>(any, second);
    }
    return any;
  }
  auto classify = [&](FpRegister value) {
    auto bits = CopySimd(value).machine_reg();
    GenRaw<x86_64::PsllqXRegImm>(bits, int8_t{1});
    if (host_platform::kHasSSE4_2) {
      GenRaw<x86_64::PaddqXRegXReg>(bits, bias);
      GenRaw<x86_64::PcmpgtqXRegXReg>(bits, bias);
      return bits;
    }
    // SSE2 compares the high dwords. Exclude zero using both halves.
    GenRaw<x86_64::PsrlqXRegImm>(bits, int8_t{1});
    auto zero = AllocZeroedSimdReg();
    GenRaw<x86_64::PcmpeqdXRegXReg>(zero.machine_reg(), bits);
    auto low = CopySimd(zero).machine_reg();
    GenRaw<x86_64::PsllqXRegImm>(low, int8_t{32});
    GenRaw<x86_64::PandXRegXReg>(zero.machine_reg(), low);
    auto tiny = EmitSplat32(0x00100000).machine_reg();
    GenRaw<x86_64::PcmpgtdXRegXReg>(tiny, bits);
    GenRaw<x86_64::PandnXRegXReg>(zero.machine_reg(), tiny);
    return zero.machine_reg();
  };
  auto any = classify(input);
  if (other) GenRaw<x86_64::PorXRegXReg>(any, classify(*other));
  return any;
}

// Set IDC for a flushed input, preserving all sticky flags. Conversions
// can also get here with IDC already set, since they still clear inputs.
void HeavyOptimizerFrontend::FinishIdcCheck(x86_64::Assembler::Condition cond,
                                           Register flags,
                                           MachineBasicBlock* done) {
  auto* ir = builder_.ir();
  auto* set = ir->NewBasicBlock();
  set->MarkAsCold();
  ir->AddEdge(builder_.bb(), set);
  ir->AddEdge(builder_.bb(), done);
  builder_.Gen<CondBranch>(cond, set, done, flags);
  builder_.StartBasicBlock(set);
  AccumulateFpExceptions(std::get<0>(Gen<x86_64::MovlRegImm>(1 << 7)));
  ir->AddEdge(set, done);
  builder_.Gen<berberis::Branch>(done);
}

// Between decoding and ResolveJumps a direct entry may still appear in
// the middle of a run. Leave a block for the mode check at each guest PC.
// For a widening this block also produces the result. For an input check
// the arithmetic follows in its own normal code.
void HeavyOptimizerFrontend::DeferFpCheck(FpCheckKind kind,
                                          std::optional<uint8_t> rd,
                                          uint8_t rn,
                                          uint8_t rm,
                                          int lanes) {
  auto* ir = builder_.ir();
  auto* entry = ir->NewBasicBlock();
  auto* next = ir->NewBasicBlock();
  ir->AddEdge(builder_.bb(), entry);
  builder_.Gen<berberis::Branch>(entry);
  builder_.StartBasicBlock(next);
  fp_checks_.push_back({GetInsnAddr(), entry, next, kind, rd, rn, rm, lanes});
  if (!rd && !cond_selects_.empty()) {
    const auto& select = cond_selects_.back();
    fp_checks_.back().follows_integer_select =
        !select.is_fp && select.addr + kInsnSize == GetInsnAddr();
  }
}

void HeavyOptimizerFrontend::DeferLaneConversion(uint8_t rd,
                                                 uint8_t rn,
                                                 int lanes,
                                                 bool is_unsigned,
                                                 FcvtRound mode,
                                                 int fbits) {
  DeferFpCheck(FpCheckKind::kConvert, rd, rn, rn, lanes);
  auto& op = fp_checks_.back();
  op.is_unsigned = is_unsigned;
  op.rounding = mode;
  op.fbits = fbits;
}

// After resolving jumps, the original fallthrough must still be the only
// way to enter the next check. Each conversion emits its reads and writes
// in guest order. Other runs inspect all sources before the first write.
bool HeavyOptimizerFrontend::CanShareFpCheck(const FpCheck& prev,
                                              const FpCheck& op,
                                              uint32_t written) {
  auto* before = op.entry->in_edges().front()->src();
  auto& insns = before->insn_list();
  if (prev.IsWidening() || prev.kind == FpCheckKind::kConvert) {
    return op.pc == prev.pc + kInsnSize && before == prev.next && before->in_edges().empty() &&
           insns.size() == 1 && (prev.IsWidening() ? op.IsWidening() : op.kind == prev.kind);
  }
  if (op.kind != prev.kind || op.lanes != prev.lanes ||
      op.rd.has_value() != prev.rd.has_value() || (written & ((1u << op.rn) | (1u << op.rm)))) {
    return false;
  }
  auto boundary = std::prev(insns.end());  // Branch to op.entry.
  if (op.pc != prev.pc + kInsnSize) {
    // FCMP, integer CSEL (including CSET), FCMP. The select consumes
    // NZCV without touching the FP inputs. Reject entry at either gap.
    if (op.rd || !op.follows_integer_select || op.pc != prev.pc + 2 * kInsnSize ||
        before != prev.next || !before->in_edges().empty()) {
      return false;
    }
    auto* select = FindInsnPosition(prev.pc + kInsnSize);
    if (!select || select->first != before || !select->second) return false;
    boundary = *select->second;
  }
  // A jump to the next guest instruction splits off the preceding store.
  if (boundary == insns.begin()) return false;
  const auto* store = *std::prev(boundary);
  auto dest = prev.StoreOffset();
  return dest && builder_.ir()->IsCPUStatePut(store) &&
         x86_64::AsMachineInsnX86_64(store)->disp() == *dest;
}

void HeavyOptimizerFrontend::EmitFpChecks() {
  auto* ir = builder_.ir();
  auto pending = std::span<const FpCheck>(fp_checks_);
  while (!pending.empty()) {
    const auto& head = pending.front();
    uint32_t written = head.WrittenVReg();
    size_t n = 1;
    while (n < pending.size() && n < 8 && CanShareFpCheck(pending[n - 1], pending[n], written)) {
      written |= pending[n++].WrittenVReg();
    }
    auto run = pending.first(n);
    builder_.StartBasicBlock(head.entry);
    if (head.IsWidening()) {
      EmitHalfWidening(run);
    } else if (head.kind == FpCheckKind::kConvert) {
      EmitLaneConversions(run);
    } else {
      EmitInputCheck(run, TestFpcr(1 << 24));
    }
    // Preserve the original fallthroughs. MergeBasicBlocks removes the
    // empty checks without changing any direct branch target.
    for (const auto& op : run.subspan(1)) {
      builder_.StartBasicBlock(op.entry);
      ir->AddEdge(op.entry, op.next);
      builder_.Gen<berberis::Branch>(op.next);
    }
    pending = pending.subspan(n);
  }
}

// Keep IDC out of the NZCV computation, which the compare fuser can
// move or repeat. FCCMP needs the check only on the taken path.
void HeavyOptimizerFrontend::CheckConditionalFpInputs(uint8_t rn, uint8_t rm, bool is_double) {
  auto* next = builder_.ir()->NewBasicBlock();
  const auto kind = is_double ? FpCheckKind::kInputD : FpCheckKind::kInputS;
  const FpCheck op{GetInsnAddr(), builder_.bb(), next, kind, std::nullopt, rn, rm, 1};
  // Test in memory on the taken path. Neither the condition nor the
  // register holding FPCR has to stay live across the other path.
  Register flags = std::get<0>(Gen<x86_64::TestlOpImm>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}, 1 << 24));
  EmitInputCheck({&op, 1}, flags);
  builder_.StartBasicBlock(next);
}

// Read and commit one conversion at a time in both paths. Holding all
// inputs live across the FZ branch forces spills even for ordinary values.
void HeavyOptimizerFrontend::EmitLaneConversions(std::span<const FpCheck> ops) {
  auto* ir = builder_.ir();
  auto* done = ops.front().next;
  auto* normal = ir->NewBasicBlock();
  auto* flush = ir->NewBasicBlock();
  flush->MarkAsCold();
  auto flags = TestFpcr(1 << 24);
  ir->AddEdge(builder_.bb(), flush);
  ir->AddEdge(builder_.bb(), normal);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, flush, normal, flags);

  auto convert = [&](bool fz) {
    auto bias = fz ? LoadFpSubnormalBias(false) : no_register;
    auto any = no_register;
    for (const auto& op : ops) {
      auto input = GetVRegVector(op.rn, true);
      if (op.lanes != 4) {
        auto clean = AllocTempSimdReg();
        EmitScalarToSimd(clean, input, op.lanes == 2);
        input = clean;
      }
      if (fz) {
        // An already sticky IDC cannot suppress flushing a later operand.
        auto tiny = FpSubnormalMask(input, false, bias);
        if (any == no_register) {
          any = CopySimd(FpRegister{tiny}).machine_reg();
        } else {
          GenRaw<x86_64::PorXRegXReg>(any, tiny);
        }
        GenRaw<x86_64::PandnXRegXReg>(tiny, input.machine_reg());
        input = FpRegister{tiny};
      }
      auto result = EmitFcvtIntegerLanes(input, op.is_unsigned, op.rounding, op.fbits);
      builder_.GenSetSimd<16>(GetVRegOffset(*op.rd), result.machine_reg());
    }
    return any;
  };

  builder_.StartBasicBlock(normal);
  convert(false);
  ir->AddEdge(normal, done);
  builder_.Gen<berberis::Branch>(done);

  builder_.StartBasicBlock(flush);
  auto any = convert(true);
  Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(any));
  Register active = std::get<0>(Gen<x86_64::TestlRegReg>(mask, mask));
  FinishIdcCheck(x86_64::Assembler::Condition::kNotZero, active, done);
}

void HeavyOptimizerFrontend::EmitInputCheck(std::span<const FpCheck> ops, Register fz_test) {
  auto* ir = builder_.ir();
  auto* next = ops.front().next;
  auto* check = ir->NewBasicBlock();
  check->MarkAsCold();
  ir->AddEdge(builder_.bb(), check);
  ir->AddEdge(builder_.bb(), next);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, check, next, fz_test);
  builder_.StartBasicBlock(check);
  SkipIfIdcSet(next);
  const bool is_double = ops.front().kind == FpCheckKind::kInputD ||
                         ops.front().kind == FpCheckKind::kToGprD;
  const int lanes = ops.front().lanes;
  uint32_t sources = 0;
  for (const auto& op : ops) sources |= (1u << op.rn) | (1u << op.rm);
  auto take = [&] {
    auto reg = std::countr_zero(sources);
    sources &= sources - 1;
    return GetVRegVector(reg, true);
  };
  // Combine only already classified masks. Narrow inputs may share an XMM
  // register. Duplicate the last input to keep unused lanes out of the test.
  const bool pack = lanes * (is_double ? 8 : 4) <= 8 && !std::has_single_bit(sources);
  auto read = [&] {
    auto a = take();
    if (pack) {
      auto b = sources ? take() : a;
      if (!is_double && lanes == 1) {
        GenRaw<x86_64::PunpckldqXRegXReg>(a.machine_reg(), b.machine_reg());
      } else {
        GenRaw<x86_64::PunpcklqdqXRegXReg>(a.machine_reg(), b.machine_reg());
      }
    }
    return a;
  };
  auto bias = LoadFpSubnormalBias(is_double);
  MachineReg any = no_register;
  while (sources) {
    auto a = read();
    std::optional<FpRegister> b;
    if (sources) b = read();
    auto tiny = FpSubnormalMask(a, is_double, bias, b);
    if (any == no_register) {
      any = tiny;
    } else {
      GenRaw<x86_64::PorXRegXReg>(any, tiny);
    }
  }
  Register mask = is_double ? std::get<0>(Gen<x86_64::MovmskpdRegXReg>(any))
                            : std::get<0>(Gen<x86_64::MovmskpsRegXReg>(any));
  const int count = pack ? 2 * lanes : lanes;
  Register active = std::get<0>(Gen<x86_64::TestlRegImm>(mask, (1 << count) - 1));
  FinishIdcCheck(x86_64::Assembler::Condition::kNotZero, active, next);
}

void HeavyOptimizerFrontend::EmitFpCompare(FpRegister n,
                                           FpRegister m,
                                           bool is_double,
                                           bool signal_nans) {
  if (!success()) {
    return;
  }
  // The block is not empty: it just read the operands.
  auto& insns = builder_.bb()->insn_list();
  auto operands = std::prev(insns.end());
  ScalarCompare compare{.n = n, .m = m, .is_double = is_double, .signal_nans = signal_nans};
  EmitFpNZCV(compare);
  compare.first = std::next(operands);
  compare.store = std::prev(insns.end());
  fp_compares_.push_back(compare);
}

// Runs once the region's control flow is final, so that "the last write of
// cpu.flags on every path to this point is that FCMP" can be computed exactly:
//   * a B.cond or CSEL in that state repeats the comparison with the operand
//     order that turns its condition into one host condition, next to the host
//     instruction that consumes it. FCSEL compares and blends in XMM registers.
//   * the FCMP's own NZCV store then usually only serves region exits (faults,
//     pending signals). It moves to those, and disappears if there are none.
// UCOMIS and CMPEQSS raise the same exceptions on each repetition.
struct HeavyOptimizerFrontend::FpCompareFuser {
  using HostCond = x86_64::Assembler::Condition;
  using Position = std::pair<MachineBasicBlock*, MachineInsnList::iterator>;
  // A reader of cpu.flags, and the compare that wrote it.
  struct Reader {
    int compare;
    MachineBasicBlock* bb;
  };
  // Where the NZCV store of a compare goes: before each of these instructions,
  // and on the edges to blocks that other writers of cpu.flags reach too.
  struct Move {
    int compare;
    ArenaVector<Position> readers;
    ArenaVector<MachineEdge*> edges;
    // Whether the host compare has to stay where it is for its exceptions.
    bool keep_compare;
  };

  // Which FCMP wrote cpu.flags last: its index in fp_compares_, or
  static constexpr int kOther = -1;       // something else, or it depends on the path
  static constexpr int kUnreached = -2;   // no path found yet

  // At most this many copies of an NZCV computation (about 45 bytes each).
  static constexpr size_t kMaxStores = 8;

  explicit FpCompareFuser(HeavyOptimizerFrontend* frontend)
      : frontend_(frontend),
        compare_of_store_(ir()->arena()),
        at_entry_(ir()->arena()),
        tests_(ir()->arena()),
        selects_(ir()->arena()),
        compare_bbs_(ir()->arena()),
        is_repeated_(ir()->arena()),
        repeats_entry_(ir()->arena()),
        live_in_(ir()->arena()) {}

  void Run() {
    FindLastCompares();
    auto& compares = frontend_->fp_compares_;
    for (size_t i = 0; i < tests_.size(); i++) {
      if (tests_[i].compare != kOther) {
        FuseBranch(tests_[i].bb, frontend_->cond_branch_tests_[i], compares[tests_[i].compare]);
      }
    }
    // FuseCondSelects only looks at the selects that are left.
    auto& selects = frontend_->cond_selects_;
    size_t num_selects = 0;
    for (size_t i = 0; i < selects.size(); i++) {
      if (selects_[i].compare != kOther) {
        FuseSelect(selects_[i].bb, selects[i], compares[selects_[i].compare]);
      } else {
        selects[num_selects++] = selects[i];
      }
    }
    selects.resize(num_selects);

    // Find the new places of all stores before any of them moves: each store
    // ends the search for the ones before it.
    FindLiveNZCV();
    ArenaVector<Move> moves(ir()->arena());
    for (size_t i = 0; i < compares.size(); i++) {
      if (compare_bbs_[i] != nullptr) {
        FindReaders(static_cast<int>(i), &moves);
      }
    }
    for (const Move& move : moves) {
      MoveStore(move);
    }
  }

 private:
  x86_64::MachineIR* ir() const { return frontend_->builder_.ir(); }

  // Whether insn may read or write cpu.flags. Like IsNZCVGapInsn, assume the
  // worst of anything but a simple [RBP + disp] access.
  static bool AccessesNZCV(const MachineInsn* insn) {
    if (insn->opcode() == kMachineOpCallImm) {
      return true;
    }
    bool uses_thread_state = false;
    for (int i = 0; i < insn->NumRegOperands(); i++) {
      uses_thread_state |= insn->RegAt(i) == x86_64::kMachineRegRBP;
    }
    if (!uses_thread_state) {
      return false;
    }
    auto [base, index] = x86_64::OpcodeHasMemoryBaseIndex(insn->opcode(), 0);
    if (!base || index) {
      return true;
    }
    const int64_t flags_disp = offsetof(ThreadState, cpu.flags);
    const int64_t offset = static_cast<int32_t>(x86_64::AsMachineInsnX86_64(insn)->disp());
    return offset > flags_disp - 32 && offset < flags_disp + 2;
  }

  // Whether the region ends at the end of bb: guest code, the runtime or a
  // signal handler may then read cpu.flags.
  static bool IsExit(const MachineBasicBlock* bb) { return bb->out_edges().empty(); }

  int CompareOf(const MachineInsn* store) const {
    auto it = compare_of_store_.find(store);
    return it == compare_of_store_.end() ? kOther : it->second;
  }

  void FindLastCompares() {
    auto& compares = frontend_->fp_compares_;
    for (size_t i = 0; i < compares.size(); i++) {
      compare_of_store_[*compares[i].store] = static_cast<int>(i);
    }
    const size_t num_bbs = ir()->NumBasicBlocks();
    // What each block leaves in cpu.flags, kUnreached if it does not write it.
    ArenaVector<int> written(num_bbs, kUnreached, ir()->arena());
    for (auto* bb : ir()->bb_list()) {
      for (auto* insn : bb->insn_list()) {
        if (AccessesNZCV(insn) && (IsNZCVStore(insn) || insn->opcode() == kMachineOpCallImm)) {
          written[bb->id()] = CompareOf(insn);
        }
      }
    }
    // An optimistic fixed point: a state only changes from kUnreached to one
    // compare, and from that to kOther.
    at_entry_.assign(num_bbs, kUnreached);
    for (bool changed = true; changed;) {
      changed = false;
      for (auto* bb : ir()->bb_list()) {
        int state = bb->in_edges().empty() ? kOther : kUnreached;
        for (auto* edge : bb->in_edges()) {
          const uint32_t src = edge->src()->id();
          const int incoming = written[src] != kUnreached ? written[src] : at_entry_[src];
          if (state == kUnreached) {
            state = incoming;
          } else if (incoming != kUnreached && incoming != state) {
            state = kOther;
          }
        }
        if (state != at_entry_[bb->id()]) {
          at_entry_[bb->id()] = state;
          changed = true;
        }
      }
    }

    // The state at each reader, by its first instruction.
    ArenaMap<const MachineInsn*, Reader*> readers(ir()->arena());
    tests_.assign(frontend_->cond_branch_tests_.size(), {kOther, nullptr});
    for (size_t i = 0; i < tests_.size(); i++) {
      readers[*frontend_->cond_branch_tests_[i].first] = &tests_[i];
    }
    selects_.assign(frontend_->cond_selects_.size(), {kOther, nullptr});
    for (size_t i = 0; i < selects_.size(); i++) {
      readers[*frontend_->cond_selects_[i].predicate] = &selects_[i];
    }
    compare_bbs_.assign(compares.size(), nullptr);
    is_repeated_.assign(compares.size(), false);
    repeats_entry_.assign(num_bbs, false);
    for (auto* bb : ir()->bb_list()) {
      int state = at_entry_[bb->id()];
      for (auto* insn : bb->insn_list()) {
        if (!AccessesNZCV(insn)) {
          continue;
        }
        if (IsNZCVStore(insn) || insn->opcode() == kMachineOpCallImm) {
          state = CompareOf(insn);
          if (state != kOther) {
            compare_bbs_[state] = bb;
          }
        } else if (auto it = readers.find(insn); it != readers.end() && state != kUnreached) {
          *it->second = {state, bb};
          // Fused EQ/NE and SIMD selects use quiet comparisons. For FCMPE
          // only count the COMIS emitted by a moved NZCV store as a repeat.
          if (state != kOther && !compares[state].signal_nans) {
            if (compare_bbs_[state] == bb) {
              is_repeated_[state] = true;
            } else {
              repeats_entry_[bb->id()] = true;
            }
          }
        }
      }
    }
  }

  // Emits with the frontend's helpers, then moves the instructions before pos.
  template <typename EmitFunction>
  void InsertBefore(MachineInsnList& insns, MachineInsnList::iterator pos, EmitFunction emit) {
    auto& tail = frontend_->builder_.bb()->insn_list();
    auto last = std::prev(tail.end());
    emit();
    insns.splice(pos, tail, std::next(last), tail.end());
  }

  // Compares so that the result is true exactly if cond holds.
  HostCond EmitCompare(const ScalarCompare& compare, Decoder::Condition cond) {
    using Cond = Decoder::Condition;
    auto ucomis = [&](bool swap, HostCond host_cond) {
      frontend_->EmitFpHostCompare(compare, swap);
      return host_cond;
    };
    switch (cond) {
      case Cond::kEq:
      case Cond::kNe: {
        // UCOMIS would need both ZF and PF. CMPEQ{SS,SD} is false if unordered.
        FpRegister equal = frontend_->AllocTempSimdReg();
        FpRegister m = frontend_->GetSecondOperand(compare);
        frontend_->GenRaw<x86_64::MovdqaXRegXReg>(equal.machine_reg(), compare.n.machine_reg());
        if (compare.is_double) {
          frontend_->GenRaw<x86_64::CmpeqsdXRegXReg>(equal.machine_reg(), m.machine_reg());
        } else {
          frontend_->GenRaw<x86_64::CmpeqssXRegXReg>(equal.machine_reg(), m.machine_reg());
        }
        Register bits = std::get<0>(frontend_->Gen<x86_64::MovdRegXReg>(equal.machine_reg()));
        frontend_->Gen<x86_64::TestlRegReg>(bits, bits);
        return cond == Cond::kEq ? HostCond::kNotZero : HostCond::kZero;
      }
      case Cond::kCc:  // less
      case Cond::kMi:
        return ucomis(/*swap=*/true, HostCond::kAbove);
      case Cond::kCs:  // equal, greater or unordered
      case Cond::kPl:
        return ucomis(/*swap=*/true, HostCond::kBelowEqual);
      case Cond::kLs:  // less or equal
        return ucomis(/*swap=*/true, HostCond::kAboveEqual);
      case Cond::kHi:  // greater or unordered
        return ucomis(/*swap=*/true, HostCond::kBelow);
      case Cond::kGe:  // equal or greater
        return ucomis(/*swap=*/false, HostCond::kAboveEqual);
      case Cond::kLt:  // less or unordered
        return ucomis(/*swap=*/false, HostCond::kBelow);
      case Cond::kGt:  // greater
        return ucomis(/*swap=*/false, HostCond::kAbove);
      case Cond::kLe:  // less, equal or unordered
        return ucomis(/*swap=*/false, HostCond::kBelowEqual);
      case Cond::kVs:  // unordered
        return ucomis(/*swap=*/false, HostCond::kParityEven);
      case Cond::kVc:
        return ucomis(/*swap=*/false, HostCond::kParityOdd);
      case Cond::kAl:
      case Cond::kNv:
        break;  // Unconditional: these do not test the flags.
    }
    CHECK(false);
    return HostCond::kZero;
  }

  void FuseBranch(MachineBasicBlock* bb, const CondBranchTest& test, const ScalarCompare& compare) {
    auto& insns = bb->insn_list();
    HostCond host_cond;
    InsertBefore(insns, test.first, [&] { host_cond = EmitCompare(compare, test.cond); });
    insns.erase(test.first, test.branch);
    static_cast<CondBranch*>(*test.branch)->set_cond(host_cond);
  }

  void FuseSelect(MachineBasicBlock* bb, const CondSelect& select, const ScalarCompare& compare) {
    auto& insns = bb->insn_list();
    if (select.is_fp && select.is_double == compare.is_double && host_platform::kHasAVX) {
      // The host has the quiet comparisons only in AVX. The others would raise
      // Invalid Operation on a quiet NaN, which FCMP does not.
      auto result = std::next(select.cmov);
      InsertBefore(insns, select.predicate, [&] {
        EmitSimdSelect(FpRegister{(*result)->RegAt(0)}, select, compare);
      });
      insns.erase(select.predicate, std::next(result));
      return;
    }
    HostCond host_cond;
    InsertBefore(insns, select.predicate, [&] { host_cond = EmitCompare(compare, select.cond); });
    insns.erase(select.predicate, select.cmov);
    x86_64::AsMachineInsnX86_64(*select.cmov)->set_cond(host_cond);
  }

  // result = cond ? select.if_true : select.if_false, the rest of result zero.
  void EmitSimdSelect(FpRegister result, const CondSelect& select, const ScalarCompare& compare) {
    FpRegister mask = EmitCompareMask(compare, select.cond);
    FpRegister value{std::get<0>(frontend_->Gen<x86_64::VblendvpsXRegXRegXRegXReg>(
        select.if_false.machine_reg(), select.if_true.machine_reg(), mask.machine_reg()))};
    frontend_->EmitScalarToSimd(result, value, select.is_double);
  }

  // All ones in lane 0 if cond holds, else zero.
  FpRegister EmitCompareMask(const ScalarCompare& compare, Decoder::Condition cond) {
    using Cond = Decoder::Condition;
    MachineReg n = compare.n.machine_reg();
    MachineReg m = frontend_->GetSecondOperand(compare).machine_reg();
#define BERBERIS_COMPARE(predicate, a, b)                                                     \
  FpRegister{compare.is_double                                                                \
                 ? std::get<0>(frontend_->Gen<x86_64::Vcmp##predicate##sdXRegXRegXReg>(a, b)) \
                 : std::get<0>(frontend_->Gen<x86_64::Vcmp##predicate##ssXRegXRegXReg>(a, b))}
    switch (cond) {
      case Cond::kEq:
        return BERBERIS_COMPARE(eq, n, m);
      case Cond::kNe:
        return BERBERIS_COMPARE(neq, n, m);
      case Cond::kCc:  // less
      case Cond::kMi:
        return BERBERIS_COMPARE(ltOq, n, m);
      case Cond::kCs:  // equal, greater or unordered
      case Cond::kPl:
        return BERBERIS_COMPARE(nltUq, n, m);
      case Cond::kLs:  // less or equal
        return BERBERIS_COMPARE(leOq, n, m);
      case Cond::kHi:  // greater or unordered
        return BERBERIS_COMPARE(nleUq, n, m);
      case Cond::kGe:  // equal or greater
        return BERBERIS_COMPARE(leOq, m, n);
      case Cond::kLt:  // less or unordered
        return BERBERIS_COMPARE(nleUq, m, n);
      case Cond::kGt:  // greater
        return BERBERIS_COMPARE(ltOq, m, n);
      case Cond::kLe:  // less, equal or unordered
        return BERBERIS_COMPARE(nltUq, m, n);
      case Cond::kVs:  // unordered
        return BERBERIS_COMPARE(unord, n, m);
      case Cond::kVc:
        return BERBERIS_COMPARE(ord, n, m);
      case Cond::kAl:
      case Cond::kNv:
        break;  // Unconditional: these do not test the flags.
    }
#undef BERBERIS_COMPARE
    CHECK(false);
    return no_fp_register;
  }

  void FindLiveNZCV() {
    const size_t num_bbs = ir()->NumBasicBlocks();
    // Whether each block reads cpu.flags before it writes it, or passes it on.
    enum class Use : uint8_t { kNone, kRead, kWritten };
    ArenaVector<Use> uses(num_bbs, Use::kNone, ir()->arena());
    for (auto* bb : ir()->bb_list()) {
      for (auto* insn : bb->insn_list()) {
        if (AccessesNZCV(insn)) {
          uses[bb->id()] = IsNZCVStore(insn) ? Use::kWritten : Use::kRead;
          break;
        }
      }
    }
    live_in_.assign(num_bbs, false);
    for (bool changed = true; changed;) {
      changed = false;
      auto& bb_list = ir()->bb_list();
      for (auto it = bb_list.rbegin(); it != bb_list.rend(); ++it) {
        auto* bb = *it;
        const Use use = uses[bb->id()];
        bool live = use == Use::kRead || (use == Use::kNone && IsExit(bb));
        if (use == Use::kNone) {
          for (auto* edge : bb->out_edges()) {
            live |= live_in_[edge->dst()->id()];
          }
        }
        if (live && !live_in_[bb->id()]) {
          live_in_[bb->id()] = true;
          changed = true;
        }
      }
    }
  }

  // Finds where cpu.flags is read next on each path from a compare. With the
  // NZCV store there, no path stores more often than before.
  void FindReaders(int index, ArenaVector<Move>* moves) {
    MachineBasicBlock* compare_bb = compare_bbs_[index];
    Move move{index,
              ArenaVector<Position>(ir()->arena()),
              ArenaVector<MachineEdge*>(ir()->arena()),
              /*keep_compare=*/false};
    ArenaVector<bool> visited(live_in_.size(), false, ir()->arena());
    ArenaVector<Position> worklist(ir()->arena());
    worklist.push_back({compare_bb, std::next(frontend_->fp_compares_[index].store)});
    while (!worklist.empty()) {
      auto [bb, it] = worklist.back();
      worklist.pop_back();
      auto& insns = bb->insn_list();
      it = std::find_if(it, insns.end(), AccessesNZCV);
      if (it != insns.end()) {
        if (!IsNZCVStore(*it)) {
          move.readers.push_back({bb, it});
        }
        continue;
      }
      if (IsExit(bb)) {
        move.readers.push_back({bb, std::prev(insns.end())});
        continue;
      }
      for (auto* edge : bb->out_edges()) {
        auto* dst = edge->dst();
        if (!live_in_[dst->id()]) {
          continue;
        }
        if (at_entry_[dst->id()] != index) {
          move.edges.push_back(edge);
        } else if (!visited[dst->id()]) {
          visited[dst->id()] = true;
          worklist.push_back({dst, dst->insn_list().begin()});
        }
      }
    }
    const bool stays_in_block =
        !move.readers.empty() && move.edges.empty() &&
        std::all_of(move.readers.begin(), move.readers.end(), [&](const Position& reader) {
          return reader.first == compare_bb;
        });
    if (!stays_in_block && move.readers.size() + move.edges.size() <= kMaxStores) {
      move.keep_compare = NeedsExceptions(index);
      moves->push_back(move);
    }
  }

  // Whether the region has a path from a compare on which nothing repeats it,
  // neither a branch or select nor a moved store: then only the compare itself
  // raises Invalid Operation there.
  bool NeedsExceptions(int index) const {
    if (is_repeated_[index]) {
      return false;
    }
    ArenaVector<bool> visited(live_in_.size(), false, ir()->arena());
    ArenaVector<Position> worklist(ir()->arena());
    worklist.push_back({compare_bbs_[index], std::next(frontend_->fp_compares_[index].store)});
    while (!worklist.empty()) {
      auto [bb, it] = worklist.back();
      worklist.pop_back();
      it = std::find_if(it, bb->insn_list().end(), AccessesNZCV);
      if (it != bb->insn_list().end()) {
        if (IsNZCVStore(*it)) {
          return true;
        }
        continue;
      }
      for (auto* edge : bb->out_edges()) {
        auto* dst = edge->dst();
        if (at_entry_[dst->id()] != index) {
          if (!live_in_[dst->id()]) {
            return true;
          }
        } else if (!repeats_entry_[dst->id()] && !visited[dst->id()]) {
          visited[dst->id()] = true;
          worklist.push_back({dst, dst->insn_list().begin()});
        }
      }
    }
    return false;
  }

  void MoveStore(const Move& move) {
    const ScalarCompare& compare = frontend_->fp_compares_[move.compare];
    for (auto [bb, it] : move.readers) {
      InsertBefore(bb->insn_list(), it, [&] { frontend_->EmitFpNZCV(compare); });
    }
    for (auto* edge : move.edges) {
      auto* bb = edge->src();
      if (bb->out_edges().size() > 1) {
        auto& in_edges = edge->dst()->in_edges();
        x86_64::InsertNodeOnEdge(
            ir(), edge, std::find(in_edges.begin(), in_edges.end(), edge) - in_edges.begin());
        bb = edge->dst();
      }
      InsertBefore(bb->insn_list(), std::prev(bb->insn_list().end()), [&] {
        frontend_->EmitFpNZCV(compare);
      });
    }
    auto first = compare.first;
    if (move.keep_compare) {
      while ((*first)->opcode() != kMachineOpUcomissXRegXReg &&
             (*first)->opcode() != kMachineOpUcomisdXRegXReg &&
             (*first)->opcode() != kMachineOpComissXRegXReg &&
             (*first)->opcode() != kMachineOpComisdXRegXReg) {
        ++first;
      }
      (*first++)->set_has_side_effects();
    }
    compare_bbs_[move.compare]->insn_list().erase(first, std::next(compare.store));
  }

  HeavyOptimizerFrontend* frontend_;
  ArenaMap<const MachineInsn*, int> compare_of_store_;
  // The compare that wrote cpu.flags last at the entry of each block and at
  // each reader, and the block that now holds each compare.
  ArenaVector<int> at_entry_;
  ArenaVector<Reader> tests_;
  ArenaVector<Reader> selects_;
  ArenaVector<MachineBasicBlock*> compare_bbs_;
  // Whether a branch or select repeats each compare behind it in its block, and
  // whether one in each block repeats the compare of at_entry_.
  ArenaVector<bool> is_repeated_;
  ArenaVector<bool> repeats_entry_;
  // Whether cpu.flags may be read before it is written, from the entry of each block.
  ArenaVector<bool> live_in_;
};

// Select zero for subnormal inputs only when FZ16 is set. Do this inside
// the taken FCCMP block so a skipped sNaN does not raise IOC at the widen.
void HeavyOptimizerFrontend::EmitHalfCompare(uint8_t rn,
                                             uint8_t rm,
                                             bool with_zero,
                                             bool signal_nans) {
  Register limit = std::get<0>(Gen<x86_64::MovlRegOp>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}));
  limit = std::get<0>(GenInPlace<x86_64::AndlRegImm>(limit, int32_t{half_compare::kFz16}));
  limit = std::get<0>(GenInPlace<x86_64::ShrlRegImm>(limit, int8_t{9}));  // 0x400 or 0
  const Register zero = GetImm(0);
  auto load = [&](uint8_t reg) {
    auto src = GetVRegScalar(reg, /*is_double=*/false);
    auto bits = std::get<0>(Gen<x86_64::PextrwRegXRegImm>(src.machine_reg(), int8_t{0}));
    auto mag = std::get<0>(GenInPlace<x86_64::AndlRegImm>(Copy(bits), int32_t{0x7fff}));
    auto flags = std::get<0>(Gen<x86_64::CmplRegReg>(mag, limit));
    GenRaw<x86_64::CmovqRegReg>(x86_64::Assembler::Condition::kBelow, bits, zero, flags);
    auto value = AllocTempSimdReg();
    GenRaw<x86_64::MovdXRegReg>(value.machine_reg(), bits);
    GenRaw<x86_64::Vcvtph2psXRegXReg>(value.machine_reg(), value.machine_reg());
    return value;
  };
  auto n = load(rn);
  auto m = with_zero ? no_fp_register : load(rm);
  EmitFpCompare(n, m, /*is_double=*/false, signal_nans);
}

// FCMP/FCMPE Sn/Dn, Sm/Dm (or #0.0). Mirrors lite_translator.h::FpCompare:
// load lane 0 of the operands, (U)COMIS{S,D}, then store the NZCV. The reserved
// ftype 0b10 bails to the lite tier, and so does FP16 without host F16C.
void HeavyOptimizerFrontend::FpCompare(const Decoder::FpCompareArgs& args) {
  if (!success()) {
    return;
  }
  if (args.ftype == 0b10) {
    Undefined();
    return;
  }
  if (args.ftype == 0b11) {
    // FP16: widen both operands to FP32, then (U)COMISS (mirrors lite FpCompare).
    // FCMP Hn,#0.0 compares against +0.0 (a zeroed XMM widens to +0.0f). Bails
    // to lite/interp without host F16C.
    if (!host_platform::kHasF16C) {
      Undefined();
      return;
    }
    EmitHalfCompare(args.rn, args.rm, args.with_zero, args.signal_nans);
    return;
  }
  const bool is_double = (args.ftype == 0b01);

  DeferFpCheck(is_double ? FpCheckKind::kInputD : FpCheckKind::kInputS,
               std::nullopt,
               args.rn,
               args.with_zero ? args.rn : args.rm,
               1);
  FpRegister n = GetVRegScalar(args.rn, is_double);
  FpRegister m = args.with_zero ? no_fp_register : GetVRegScalar(args.rm, is_double);
  EmitFpCompare(n, m, is_double, args.signal_nans);
}

// FCCMP/FCCMPE: if `cond` holds do the FCMP compare + NZCV mapping, else write
// the 4-bit nzcv immediate straight to cpu.flags. Same then/else/merge shape as
// ConditionalCompare. FP16 without host F16C / reserved ftype bail.
void HeavyOptimizerFrontend::FpConditionalCompare(
    const Decoder::FpConditionalCompareArgs& args) {
  if (!success()) {
    return;
  }
  if (args.ftype == 0b10 || (args.ftype == 0b11 && !host_platform::kHasF16C)) {
    Undefined();
    return;
  }
  const bool is_double = (args.ftype == 0b01);
  const bool is_half = (args.ftype == 0b11);
  const int32_t flags_disp = static_cast<int32_t>(offsetof(ThreadState, cpu.flags));

  // Pack the false-path NZCV immediate: bit3=N,bit2=Z,bit1=C,bit0=V map to
  // cpu.flags N@15, Z@14, C@8, V@0 (same layout EmitMaterializeNZCV writes).
  auto emit_immediate_path = [&]() {
    uint16_t flags_val = 0;
    if (args.nzcv & 0x8) {
      flags_val |= CPUState::kFlagNegative;
    }
    if (args.nzcv & 0x4) {
      flags_val |= CPUState::kFlagZero;
    }
    if (args.nzcv & 0x2) {
      flags_val |= CPUState::kFlagCarry;
    }
    if (args.nzcv & 0x1) {
      flags_val |= CPUState::kFlagOverflow;
    }
    Register imm = GetImm(flags_val);
    GenRaw<x86_64::MovwOpReg>({.base = x86_64::kMachineRegRBP, .disp = flags_disp}, imm);
  };

  auto emit_compare_path = [&]() {
    if (is_half) return EmitHalfCompare(args.rn, args.rm, /*with_zero=*/false, args.signal_nans);
    CheckConditionalFpInputs(args.rn, args.rm, is_double);
    FpRegister xmm_n = GetVRegScalar(args.rn, is_double);
    FpRegister xmm_m = GetVRegScalar(args.rm, is_double);
    EmitFpCompare(xmm_n, xmm_m, is_double, args.signal_nans);
  };

  // AL/NV: always the compare path (no predicate branch).
  if (args.cond == Decoder::Condition::kAl || args.cond == Decoder::Condition::kNv) {
    emit_compare_path();
    return;
  }

  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* cmp_bb = ir->NewBasicBlock();
  MachineBasicBlock* imm_bb = ir->NewBasicBlock();
  MachineBasicBlock* merge_bb = ir->NewBasicBlock();
  ir->AddEdge(cur_bb, cmp_bb);
  ir->AddEdge(cur_bb, imm_bb);

  // Condition is read from the pre-compare cpu.flags (EmitCondBranch loads them
  // in cur_bb, before the compare path overwrites them).
  fccmp_in_chain_ = ThreadFccmpFallback(args.cond, cmp_bb, imm_bb);
  EmitCondBranch(args.cond, cmp_bb, imm_bb);

  builder_.StartBasicBlock(cmp_bb);
  emit_compare_path();
  // The input-denormal check can split the comparison path.
  ir->AddEdge(builder_.bb(), merge_bb);
  builder_.Gen<berberis::Branch>(merge_bb);

  builder_.StartBasicBlock(imm_bb);
  emit_immediate_path();
  ir->AddEdge(imm_bb, merge_bb);
  fccmp_fallback_ = imm_bb->out_edges().front();
  fccmp_nzcv_ = args.nzcv;
  builder_.Gen<berberis::Branch>(merge_bb);

  builder_.StartBasicBlock(merge_bb);
}

// SCVTF (op 010) / UCVTF (op 011), unscaled (rmode == 00): convert a general
// register integer to scalar FP via x86 CVTSI2SS/SD, which reads a SIGNED
// source. Mirrors lite_translator.h::FpIntConversion's SCVTF/UCVTF path.
//   * SCVTF: the L-form sign-extends the 32-bit source (sf=0), the Q-form takes
//     the 64-bit source (sf=1) — both match ARM's signed convert directly.
//   * UCVTF sf=0 (32-bit unsigned): zero-extend with a 32-bit MOV (auto-clears
//     the upper 32) then Q-convert (value <= UINT32_MAX < INT64_MAX, exact).
//   * UCVTF sf=1 (64-bit unsigned): values < 2^63 Q-convert directly; values
//     >= 2^63 branch to the round-to-odd halve/convert/double fix-up so the
//     round-to-nearest-even result matches static_cast<float|double>(uint64_t)
//     bit-for-bit.
// The scalar result is committed with SetVRegScalar (upper V[] bytes zeroed).
void HeavyOptimizerFrontend::EmitScvtfUcvtf(const Decoder::FpIntConvArgs& args,
                                            bool is_double,
                                            uint8_t fbits,
                                            bool src_from_simd) {
  if (!success()) {
    return;
  }
  const bool is_unsigned = (args.op == 0b011);

  // Fixed-point SCVTF/UCVTF (fbits != 0): scale the FP result by 2^-fbits before
  // storing to V[rd]. Exact power-of-2 multiply; fbits == 0 is a no-op (plain
  // integer form). Applied on every result path via this closure.
  auto finish = [&](FpRegister xmm) {
    if (fbits != 0) {
      FpRegister xscale = AllocTempSimdReg();
      if (is_double) {
        const uint64_t scale_bits = static_cast<uint64_t>(1023u - fbits) << 52;
        GenRaw<x86_64::MovqXRegReg>(xscale.machine_reg(), GetImm(scale_bits));
        GenRaw<x86_64::MulsdXRegXReg>(xmm.machine_reg(), xscale.machine_reg());
      } else {
        const uint32_t scale_bits = static_cast<uint32_t>(127u - fbits) << 23;
        GenRaw<x86_64::MovdXRegReg>(xscale.machine_reg(), GetImm(uint64_t{scale_bits}));
        GenRaw<x86_64::MulssXRegXReg>(xmm.machine_reg(), xscale.machine_reg());
      }
    }
    SetVRegScalar(args.rd, xmm, is_double);
  };

  // rn == 31 is WZR/XZR -> 0 for the GP-source form; static_cast<FP>(0) == +0.0
  // (scaled 0 is still 0). For the scalar-SIMD source form V31 is a real
  // register, so skip this special case.
  if (!src_from_simd && args.rn == 31) {
    finish(AllocZeroedSimdReg());
    return;
  }

  // Source integer: X[rn] (GP form) or the low 64-bit lane of V[rn] (scalar-SIMD
  // `.d` form; MOVQ pulls the int64 into a GP so the same CVTSI2SD ladder runs).
  Register src;
  if (src_from_simd) {
    FpRegister xn = GetVRegScalar(args.rn, is_double);
    src = std::get<0>(Gen<x86_64::MovqRegXReg>(xn.machine_reg()));
  } else {
    src = GetReg(args.rn);
  }

  // SCVTF (any sf): straight-line signed convert.
  if (!is_unsigned) {
    finish(EmitIntToFp(src, args.sf, is_double));
    return;
  }

  // UCVTF sf=0: zero-extend the 32-bit source, convert as signed 64-bit.
  if (!args.sf) {
    Register zx = std::get<0>(Gen<x86_64::MovlRegReg>(src));
    finish(EmitIntToFp(zx, /*is_64bit=*/true, is_double));
    return;
  }

  // UCVTF sf=1: 64-bit unsigned.
  finish(EmitU64ToFp(src, is_double));
}

// A 64-bit unsigned integer to FP. The signed Q-convert is right below 2^63.
// From there on fix the result up out of line. (That first conversion raises no
// exception that the right one does not: if src is representable, so is
// src - 2^64.)
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitU64ToFp(Register src,
                                                                       bool is_double) {
  FpRegister result = EmitIntToFp(src, /*is_64bit=*/true, is_double);
  Register flags = std::get<0>(Gen<x86_64::TestqRegReg>(src, src));  // SF = bit 63
  EmitCold(x86_64::Assembler::Condition::kNegative, flags, [&] {
    // odd = (src >> 1) | (src & 1); convert; double.
    Register low_bit = std::get<0>(Gen<x86_64::AndqRegImm>(Copy(src), int32_t{1}));
    Register halved = std::get<0>(Gen<x86_64::ShrqRegImm>(Copy(src), int8_t{1}));
    Register odd = std::get<0>(Gen<x86_64::OrqRegReg>(halved, low_bit));
    FpRegister half = EmitIntToFp(odd, /*is_64bit=*/true, is_double);
    if (is_double) {
      GenRaw<x86_64::AddsdXRegXReg>(half.machine_reg(), half.machine_reg());
    } else {
      GenRaw<x86_64::AddssXRegXReg>(half.machine_reg(), half.machine_reg());
    }
    GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), half.machine_reg());
  });
  return result;
}

// CVTSI2{SS,SD} of a signed integer. All other bits of the result are zero with
// AVX. The SSE form keeps them from its destination, and waits for it.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitIntToFp(Register src,
                                                                       bool is_64bit,
                                                                       bool is_double) {
  if (host_platform::kHasAVX) {
    MachineReg zero = AllocZeroedSimdReg().machine_reg();
    if (is_64bit) {
      return FpRegister{is_double
                            ? std::get<0>(Gen<x86_64::Vcvtsi2sdqXRegXRegReg>(zero, src))
                            : std::get<0>(Gen<x86_64::Vcvtsi2ssqXRegXRegReg>(zero, src))};
    }
    return FpRegister{is_double ? std::get<0>(Gen<x86_64::Vcvtsi2sdlXRegXRegReg>(zero, src))
                                : std::get<0>(Gen<x86_64::Vcvtsi2sslXRegXRegReg>(zero, src))};
  }
  FpRegister result = AllocTempSimdReg();
  if (is_64bit) {
    if (is_double) {
      GenRaw<x86_64::Cvtsi2sdqXRegReg>(result.machine_reg(), src);
    } else {
      GenRaw<x86_64::Cvtsi2ssqXRegReg>(result.machine_reg(), src);
    }
  } else if (is_double) {
    GenRaw<x86_64::Cvtsi2sdlXRegReg>(result.machine_reg(), src);
  } else {
    GenRaw<x86_64::Cvtsi2sslXRegReg>(result.machine_reg(), src);
  }
  return result;
}

// Invalid conversions raise IOC instead of the flags that a floating
// multiply or round on the same input would have left in MXCSR.
void HeavyOptimizerFrontend::AccumulateFpExceptions(Register bits) {
  const x86_64::MemoryOperand fpsr{.base = x86_64::kMachineRegRBP,
                                  .disp = offsetof(ThreadState, cpu.emulated_fpsr)};
  Register flags = std::get<0>(Gen<x86_64::MovlRegOp>(fpsr));
  flags = std::get<0>(GenInPlace<x86_64::OrlRegReg>(flags, bits));
  GenRaw<x86_64::MovlOpReg>(fpsr, flags);
}

void HeavyOptimizerFrontend::EmitFcvtInteger(const Decoder::FpIntConvArgs& args,
                                             bool is_double,
                                             FcvtRound mode,
                                             uint8_t fbits,
                                             bool dest_to_simd) {
  if (!success()) return;
  using Cond = x86_64::Assembler::Condition;
  const bool is_unsigned = args.op == 1;
  const bool wide = args.sf;
  const auto limits = GetFcvtLimits(is_double, wide, is_unsigned, mode, fbits);
  const unsigned fraction = is_double ? 52 : 23;
  const unsigned bias = is_double ? 1023 : 127;
  const auto twice = [&](uint64_t bits) {
    return GetImm(is_double ? bits * 2 : static_cast<uint32_t>(bits * 2));
  };
  auto* ir = builder_.ir();
  auto* done = ir->NewBasicBlock();
  Register result = AllocTempReg();
  auto finish = [&](Register value) {
    builder_.Gen<berberis::Copy>(result, value, kMeta<&x86_64::kGeneralReg64>);
    ir->AddEdge(builder_.bb(), done);
    builder_.Gen<berberis::Branch>(done);
  };
  auto branch = [&](Cond cond, Register flags, MachineBasicBlock* taken, MachineBasicBlock* other) {
    ir->AddEdge(builder_.bb(), taken);
    ir->AddEdge(builder_.bb(), other);
    builder_.Gen<CondBranch>(cond, taken, other, flags);
  };

  // CVTT handles signed truncation directly. For other rounding modes
  // only D -> W can still have a fraction at overflow. Test that case
  // first, or ROUND would set IXC for an invalid conversion.
  const bool use_sentinel = !is_unsigned && !fbits &&
                            (mode == FcvtRound::kZero || !is_double || wide);
  if (use_sentinel) {
    // DAZ supplies signed zero to ROUND and CVTT. Check the original
    // bits for IDC before any scalar operation can change the input.
    auto kind = dest_to_simd ? (is_double ? FpCheckKind::kInputD : FpCheckKind::kInputS)
                             : (is_double ? FpCheckKind::kToGprD : FpCheckKind::kToGprS);
    DeferFpCheck(kind, args.rd, args.rn, args.rn, 1);
  }
  FpRegister src = GetVRegScalar(args.rn, is_double);
  auto bits = [&] {
    return is_double ? std::get<0>(Gen<x86_64::MovqRegXReg>(src.machine_reg()))
                     : std::get<0>(Gen<x86_64::MovdRegXReg>(src.machine_reg()));
  };
  Register raw = no_register;
  if (!use_sentinel) {
    auto* special = ir->NewBasicBlock();
    auto* direct = ir->NewBasicBlock();
    special->MarkAsCold();
    raw = bits();
    Register top = Copy(raw);
    if (is_double) top = std::get<0>(GenInPlace<x86_64::ShrqRegImm>(top, int8_t{32}));
    if (!is_unsigned) top = std::get<0>(GenInPlace<x86_64::AndlRegImm>(top, 0x7fffffff));
    const int32_t first = is_double ? 0x00100000 : 0x00800000;
    const int32_t end = limits.DirectEnd(is_double, is_unsigned && wide);
    Register range = std::get<0>(GenInPlace<x86_64::SublRegImm>(top, first));
    branch(Cond::kAboveEqual, std::get<0>(Gen<x86_64::CmplRegImm>(range, end - first)),
           special, direct);

    builder_.StartBasicBlock(special);
    // Adding the encoding to itself puts the sign in CF and leaves twice
    // the magnitude, so a single unsigned comparison covers both bounds.
    Register limit = twice(limits.positive);
    Register negative = twice(limits.negative);
    auto [magnitude, sign] = is_double ? GenInPlace<x86_64::AddqRegReg>(Copy(raw), raw)
                                       : GenInPlace<x86_64::AddlRegReg>(Copy(raw), raw);
    GenRaw<x86_64::CmovqRegReg>(Cond::kBelow, limit, negative, sign);
    Register adjusted = std::get<0>(GenInPlace<x86_64::SubqRegImm>(Copy(magnitude), 1));
    Register subnormal = std::get<0>(
        Gen<x86_64::CmpqRegReg>(adjusted, GetImm((uint64_t{2} << fraction) - 1)));
    auto* flush = ir->NewBasicBlock();
    flush->MarkAsCold();
    auto* tiny = ir->NewBasicBlock();
    auto* classify = ir->NewBasicBlock();
    auto* invalid = ir->NewBasicBlock();
    tiny->MarkAsCold();
    classify->MarkAsCold();
    invalid->MarkAsCold();
    branch(Cond::kBelow, subnormal, tiny, classify);
    builder_.StartBasicBlock(tiny);
    branch(Cond::kNotZero, TestFpcr(1 << 24), flush, classify);

    builder_.StartBasicBlock(classify);
    auto* valid = is_unsigned && wide ? ir->NewBasicBlock() : direct;
    branch(Cond::kAboveEqual, std::get<0>(Gen<x86_64::CmpqRegReg>(magnitude, limit)),
           invalid, valid);
    builder_.StartBasicBlock(invalid);
    AccumulateFpExceptions(GetImm(1));
    const uint64_t max = (wide ? UINT64_MAX : uint64_t{UINT32_MAX}) >> !is_unsigned;
    Register clamped = GetImm(max);
    Register minimum = GetImm(is_unsigned ? 0 : max + 1);
    Register zero = GetImm(0);
    Register is_negative = is_double ? std::get<0>(Gen<x86_64::TestqRegReg>(raw, raw))
                                     : std::get<0>(Gen<x86_64::TestlRegReg>(raw, raw));
    GenRaw<x86_64::CmovqRegReg>(Cond::kNegative, clamped, minimum, is_negative);
    Register inf = twice(is_double ? 0x7ff0000000000000ULL : 0x7f800000ULL);
    Register nan = std::get<0>(Gen<x86_64::CmpqRegReg>(magnitude, inf));
    GenRaw<x86_64::CmovqRegReg>(Cond::kAbove, clamped, zero, nan);
    finish(clamped);

    if (is_unsigned && wide) {
      valid->MarkAsCold();
      builder_.StartBasicBlock(valid);
      auto* high = ir->NewBasicBlock();
      high->MarkAsCold();
      Register split = twice(uint64_t{bias + 63 - fbits} << fraction);
      branch(Cond::kAboveEqual, std::get<0>(Gen<x86_64::CmpqRegReg>(magnitude, split)),
             high, direct);
      // Scaled exponent 63: every significant bit is integral. CVTT on
      // this range would incorrectly report signed overflow.
      builder_.StartBasicBlock(high);
      Register value =
          std::get<0>(GenInPlace<x86_64::ShlqRegImm>(Copy(raw), static_cast<int8_t>(63 - fraction)));
      finish(std::get<0>(GenInPlace<x86_64::BtsqRegImm>(value, int8_t{63})));
    }
    builder_.StartBasicBlock(flush);
    AccumulateFpExceptions(GetImm(1 << 7));
    finish(GetImm(0));
    builder_.StartBasicBlock(direct);
  }

  const auto x = src.machine_reg();
  if (fbits) {
    Register scale = GetImm(uint64_t{bias + fbits} << fraction);
    auto factor = AllocTempSimdReg().machine_reg();
    if (is_double) {
      GenRaw<x86_64::MovqXRegReg>(factor, scale);
      GenRaw<x86_64::MulsdXRegXReg>(x, factor);
    } else {
      GenRaw<x86_64::MovdXRegReg>(factor, scale);
      GenRaw<x86_64::MulssXRegXReg>(x, factor);
    }
  }
  // Rounding remains observable through FPSR even for WZR/XZR or a
  // result that will be overwritten. Do not round inactive S lanes.
  if (mode != FcvtRound::kZero) {
    if (is_double) {
      GenRaw<x86_64::RoundsdXRegXRegImm>(x, x, FcvtRoundImm(mode))->set_has_side_effects();
    } else {
      GenRaw<x86_64::MovdXRegReg>(x, use_sentinel ? bits() : raw);
      GenRaw<x86_64::RoundpsXRegXRegImm>(x, x, FcvtRoundImm(mode))->set_has_side_effects();
    }
  }
  Register converted = AllocTempReg();
  if (wide || is_unsigned) {
    if (is_double) GenRaw<x86_64::Cvttsd2siqRegXReg>(converted, x)->set_has_side_effects();
    else GenRaw<x86_64::Cvttss2siqRegXReg>(converted, x)->set_has_side_effects();
  } else {
    if (is_double) GenRaw<x86_64::Cvttsd2silRegXReg>(converted, x)->set_has_side_effects();
    else GenRaw<x86_64::Cvttss2silRegXReg>(converted, x)->set_has_side_effects();
  }
  if (use_sentinel) {
    // INT_MIN is both a valid result and the CVTT error sentinel.
    // It is the only result for which subtracting one overflows.
    Register flags = wide ? std::get<0>(Gen<x86_64::CmpqRegImm>(converted, 1))
                          : std::get<0>(Gen<x86_64::CmplRegImm>(converted, 1));
    EmitCold(Cond::kOverflow, flags, [&] {
      Register max = GetImm(wide ? INT64_MAX : INT32_MAX);
      Register zero = GetImm(0);
      auto origin = AllocZeroedSimdReg().machine_reg();
      Register cmp = is_double ? std::get<0>(Gen<x86_64::UcomisdXRegXReg>(x, origin))
                               : std::get<0>(Gen<x86_64::UcomissXRegXReg>(x, origin));
      GenRaw<x86_64::CmovqRegReg>(Cond::kAbove, converted, max, cmp);
      GenRaw<x86_64::CmovqRegReg>(Cond::kParityEven, converted, zero, cmp);
    });
  }
  finish(converted);
  builder_.StartBasicBlock(done);
  if (dest_to_simd) SetVRegScalarFromGp(args.rd, result, wide);
  else if (args.rd != 31) SetReg(args.rd, result);
}

// LDXR/STXR/LDAXR/STLXR (exclusive) and LDAR/STLR (acquire/release). Mirrors
// lite_translator.h::LoadStoreExclusive byte-for-byte:
//   * base is TBI-masked first (the top-byte-ignore tag is not part of the host
//     address), then used for the reservation address, the load/store, and the
//     CMPXCHG memory operand, so the heavy and lite/interp monitors agree on the
//     same guest under tagged pointers.
//   * LDAR/STLR: x86-TSO gives acquire/release for plain loads/stores, so they
//     are a plain sized Load()/Store() (both emit fault recovery internally).
//   * LDXR/LDAXR: Load() the value, then record cpu.reservation_address = base
//     and cpu.reservation_value = value (64-bit slot, matching the lite tier and
//     interpreter; only LDXP/STXP use the full 128-bit width).
//   * STXR/STLXR: if cpu.reservation_address still equals base, do a sized
//     LOCK CMPXCHG of the saved reservation_value (expected, in the accumulator)
//     against [base] with Rt as the new value; clear cpu.reservation_address;
//     Rs gets 0 on CMPXCHG success (ZF=1), 1 on CMPXCHG failure or address
//     mismatch. XZR (reg 31) reads as 0 / discards writes.
// This deliberately reuses the lite tier's reservation_address + reservation_value
// + plain CMPXCHG monitor model (NOT the riscv64 heavy tier's
// MemoryRegionReservation owner-tracking model), so the heavy, lite, and
// interpreter tiers share one monitor scheme for the same guest.
void HeavyOptimizerFrontend::LoadStoreExclusive(const Decoder::LoadStoreExclusiveArgs& args,
                                                Register base) {
  EmitLoadStoreExclusive(args, base);
  // LOCKed instructions are full fences.
  if (success() && Decoder::IsReadModifyWrite(args.op)) {
    GenRaw<x86_64::MovbOpImm>(kStlrFencePending, int8_t{0});
  }
}

void HeavyOptimizerFrontend::EmitLoadStoreExclusive(const Decoder::LoadStoreExclusiveArgs& args,
                                                    Register base) {
  if (!success()) {
    return;
  }

  // Apply the TBI mask before using base as a memory operand or reservation key.
  // It is needed even if other accesses do without: a tag must not end up in the
  // key. Do not use Load and Store here: they would add a tag check, which would
  // pass for the masked base and say nothing about Rn.
  base = ClearTopByte(base);

  // The STADD/STCLR/STEOR/STSET aliases discard the old value. A single
  // locked memory update preserves atomicity and ordering, including when
  // the operand is zero. Keep the normal fault edge and RMW fence bookkeeping.
  using Op = Decoder::AtomicOp;
  if (args.rt == 31 && args.size <= 3 &&
      (args.op == Op::kLdadd || args.op == Op::kLdclr ||
       args.op == Op::kLdeor || args.op == Op::kLdset)) {
    Register value = args.rs == 31 ? GetImm(0) : GetReg(args.rs);
    if (args.op == Op::kLdclr) {
      value = std::get<0>(GenInPlace<x86_64::NotqReg>(Copy(value)));
    }
    switch (args.op) {
      case Op::kLdadd:
        switch (args.size) {
          case 0: Gen<x86_64::LockAddbOpReg>({.base = base}, value); break;
          case 1: Gen<x86_64::LockAddwOpReg>({.base = base}, value); break;
          case 2: Gen<x86_64::LockAddlOpReg>({.base = base}, value); break;
          case 3: Gen<x86_64::LockAddqOpReg>({.base = base}, value); break;
        }
        break;
      case Op::kLdclr:
        switch (args.size) {
          case 0: Gen<x86_64::LockAndbOpReg>({.base = base}, value); break;
          case 1: Gen<x86_64::LockAndwOpReg>({.base = base}, value); break;
          case 2: Gen<x86_64::LockAndlOpReg>({.base = base}, value); break;
          case 3: Gen<x86_64::LockAndqOpReg>({.base = base}, value); break;
        }
        break;
      case Op::kLdset:
        switch (args.size) {
          case 0: Gen<x86_64::LockOrbOpReg>({.base = base}, value); break;
          case 1: Gen<x86_64::LockOrwOpReg>({.base = base}, value); break;
          case 2: Gen<x86_64::LockOrlOpReg>({.base = base}, value); break;
          case 3: Gen<x86_64::LockOrqOpReg>({.base = base}, value); break;
        }
        break;
      case Op::kLdeor:
        switch (args.size) {
          case 0: Gen<x86_64::LockXorbOpReg>({.base = base}, value); break;
          case 1: Gen<x86_64::LockXorwOpReg>({.base = base}, value); break;
          case 2: Gen<x86_64::LockXorlOpReg>({.base = base}, value); break;
          case 3: Gen<x86_64::LockXorqOpReg>({.base = base}, value); break;
        }
        break;
      default:
        CHECK(false);
    }
    GenRecoveryBlockForLastInsn();
    return;
  }

  auto lss = static_cast<Decoder::LoadStoreSize>(args.size);
  const int32_t resv_addr_off = static_cast<int32_t>(offsetof(ThreadState, cpu.reservation_address));
  const int32_t resv_val_off = static_cast<int32_t>(offsetof(ThreadState, cpu.reservation_value));

  switch (args.op) {
    case Decoder::AtomicOp::kLdar: {
      // Load-acquire: x86-TSO provides acquire ordering for all loads.
      PendingStlrFence();
      Register res = LoadFrom(lss, args.is_signed, args.is_64bit_target, {.base = base});
      if (!success()) {
        return;
      }
      if (args.rt != 31) {
        SetReg(args.rt, res);
      }
      return;
    }

    case Decoder::AtomicOp::kStlr: {
      // Store-release: x86-TSO gives release ordering for free, but ARM STLR is
      // sequentially consistent (RCsc) and also orders the store before later
      // LDARs. x86 permits StoreLoad reordering, so a fence has to come between them.
      // It costs many times the store: only note that it is due (see
      // is_stlr_fence_pending).
      // The SFENCE before it orders earlier stores to write-combining memory.
      Register data = (args.rt != 31) ? GetReg(args.rt) : GetImm(0);
      if (!success()) {
        return;
      }
      StoreStoreBarrier();
      StoreTo(lss, {.base = base}, data);
      if (AreMfenceBarriersForced()) {
        GenRaw<x86_64::Mfence>();
      } else {
        GenRaw<x86_64::MovbOpImm>(kStlrFencePending, int8_t{1});
      }
      return;
    }

    case Decoder::AtomicOp::kLdxr: {
      // Load-exclusive: load the value, then record the reservation.
      if (args.acquire) {
        PendingStlrFence();
      }
      Register res = LoadFrom(lss, /*is_signed=*/false, /*is_64bit_target=*/true, {.base = base});
      if (!success()) {
        return;
      }
      // reservation_address = base.
      GenRaw<x86_64::MovqOpReg>({.base = x86_64::kMachineRegRBP, .disp = resv_addr_off}, base);
      // reservation_value = res (low 64 bits of the 128-bit slot, as the lite
      // tier does; the single-register forms only ever use 64 bits).
      GenRaw<x86_64::MovqOpReg>({.base = x86_64::kMachineRegRBP, .disp = resv_val_off}, res);
      if (args.rt != 31) {
        SetReg(args.rt, res);
      }
      return;
    }

    case Decoder::AtomicOp::kStxr: {
      // Store-exclusive: compare-and-swap against the reservation. Structured to
      // mirror the riscv64 heavy frontend's MemoryRegionReservationExchange: the
      // status vreg (result) is written only in the two terminal predecessors of
      // the merge block (XOR -> 0 on success, MOVQ #1 on failure), never in the
      // entry block, so its live range is the simple two-def/one-use shape the
      // lifetime analyzer expects.
      Register new_val = (args.rt != 31) ? GetReg(args.rt) : GetImm(0);
      Register resv_addr =
          std::get<0>(Gen<x86_64::MovqRegOp>({.base = x86_64::kMachineRegRBP, .disp = resv_addr_off}));
      if (!success()) {
        return;
      }

      // Clear the reservation (STXR always clears, success or not).
      builder_.GenPutImm(resv_addr_off, 0);

      Register status = AllocTempReg();
      auto* ir = builder_.ir();
      auto* cur_bb = builder_.bb();
      MachineBasicBlock* match_bb = ir->NewBasicBlock();   // reservation addr matches base
      MachineBasicBlock* fail_bb = ir->NewBasicBlock();    // addr mismatch or CMPXCHG fail
      MachineBasicBlock* swap_ok_bb = ir->NewBasicBlock();  // CMPXCHG succeeded
      MachineBasicBlock* merge_bb = ir->NewBasicBlock();
      ir->AddEdge(cur_bb, match_bb);
      ir->AddEdge(cur_bb, fail_bb);

      // if (reservation_address != base) goto fail_bb (status = 1).
      builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotEqual,
                               fail_bb,
                               match_bb,
                               std::get<0>(Gen<x86_64::CmpqRegReg>(resv_addr, base)));

      // --- match path: sized LOCK CMPXCHG(expected, [base], new_val). ---
      builder_.StartBasicBlock(match_bb);
      // Load the expected value (saved reservation) into the CMPXCHG accumulator.
      Register expected =
          std::get<0>(Gen<x86_64::MovqRegOp>({.base = x86_64::kMachineRegRBP, .disp = resv_val_off}));
      Register host_flags;
      switch (args.size) {
        case 0:
          std::tie(expected, host_flags) =
              Gen<x86_64::LockCmpXchgbRegOpReg>(expected, {.base = base}, new_val);
          break;
        case 1:
          std::tie(expected, host_flags) =
              Gen<x86_64::LockCmpXchgwRegOpReg>(expected, {.base = base}, new_val);
          break;
        case 2:
          std::tie(expected, host_flags) =
              Gen<x86_64::LockCmpXchglRegOpReg>(expected, {.base = base}, new_val);
          break;
        case 3:
          std::tie(expected, host_flags) =
              Gen<x86_64::LockCmpXchgqRegOpReg>(expected, {.base = base}, new_val);
          break;
        default:
          UndefinedReturningVoid();
          return;
      }
      // ZF=0 (kNotZero) means CMPXCHG failed -> fail_bb (status = 1); ZF=1 ->
      // swap_ok_bb (status = 0). It can fault even after a successful LDXR: the
      // page may be read-only.
      GenCondBranchOnLastAccess(
          x86_64::Assembler::Condition::kNotZero, fail_bb, swap_ok_bb, host_flags);

      // --- success: status = 0 (XOR self, with a PseudoDef to seat the value). ---
      builder_.StartBasicBlock(swap_ok_bb);
      builder_.Gen<PseudoDefReg>(status, kMeta<&x86_64::kGeneralReg64>);
      GenRaw<x86_64::XorqRegReg>(status, status, GetFlagsRegister());
      ir->AddEdge(swap_ok_bb, merge_bb);
      builder_.Gen<berberis::Branch>(merge_bb);

      // --- failure (addr mismatch or CMPXCHG miss): status = 1. ---
      builder_.StartBasicBlock(fail_bb);
      GenRaw<x86_64::MovqRegImm>(status, int64_t{1});
      ir->AddEdge(fail_bb, merge_bb);
      builder_.Gen<berberis::Branch>(merge_bb);

      builder_.StartBasicBlock(merge_bb);
      if (args.rs != 31) {
        SetReg(args.rs, status);
      }
      return;
    }

    case Decoder::AtomicOp::kCas: {
      // CAS Xs, Xt, [Xn]: compare [Xn] with Xs; on a match store Xt to [Xn];
      // the old value of [Xn] is written back to Xs. Mirrors lite_translator.h's
      // kCas: x86 LOCK CMPXCHG compares RAX with [mem], stores the source on a
      // match, and leaves the old memory value in RAX. GenRecoveryBlockForLastInsn()
      // delivers a guest fault on a bad pointer. Plain CAS never branches, so the
      // CMPXCHG's FLAGS output is discarded (std::get<0> keeps only the RAX
      // result); nothing FLAGS-class is live across the recovery edge.
      Register expected = (args.rs != 31) ? GetReg(args.rs) : GetImm(0);
      Register desired = (args.rt != 31) ? GetReg(args.rt) : GetImm(0);
      switch (args.size) {
        case 0:
          expected =
              std::get<0>(Gen<x86_64::LockCmpXchgbRegOpReg>(expected, {.base = base}, desired));
          break;
        case 1:
          expected =
              std::get<0>(Gen<x86_64::LockCmpXchgwRegOpReg>(expected, {.base = base}, desired));
          break;
        case 2:
          expected =
              std::get<0>(Gen<x86_64::LockCmpXchglRegOpReg>(expected, {.base = base}, desired));
          break;
        case 3:
          expected =
              std::get<0>(Gen<x86_64::LockCmpXchgqRegOpReg>(expected, {.base = base}, desired));
          break;
        default:
          UndefinedReturningVoid();
          return;
      }
      GenRecoveryBlockForLastInsn();
      // The old value is now in RAX (expected). ARM CAS Ws zero-extends the old
      // value to 64 bits; on a CMPXCHG *match* the accumulator keeps the full
      // 64-bit operand's upper bits, so re-zero-extend the sub-64 forms (mirrors
      // lite's byte/halfword AND masks and 32-bit MOVL).
      if (args.rs != 31) {
        if (args.size == 0) {
          expected =
              std::get<0>(Gen<x86_64::AndqRegImm>(expected, static_cast<int32_t>(0xFF)));
        } else if (args.size == 1) {
          expected =
              std::get<0>(Gen<x86_64::AndqRegImm>(expected, static_cast<int32_t>(0xFFFF)));
        } else if (args.size == 2) {
          expected = std::get<0>(Gen<x86_64::MovlRegReg>(expected));
        }
        SetReg(args.rs, expected);
      }
      return;
    }

    case Decoder::AtomicOp::kSwp: {
      // SWP Xs, Xt, [Xn]: atomically swap [Xn] with Xs; the old value goes to
      // Xt. Mirrors lite_translator.h's kSwp: x86 XCHG with a memory operand is
      // implicitly LOCKed. XCHG has no FLAGS operand, so the recovery split is
      // exactly as safe as a plain Store's.
      Register new_val = (args.rs != 31) ? GetReg(args.rs) : GetImm(0);
      switch (args.size) {
        case 0:
          new_val = std::get<0>(Gen<x86_64::XchgbRegOp>(new_val, {.base = base}));
          break;
        case 1:
          new_val = std::get<0>(Gen<x86_64::XchgwRegOp>(new_val, {.base = base}));
          break;
        case 2:
          new_val = std::get<0>(Gen<x86_64::XchglRegOp>(new_val, {.base = base}));
          break;
        case 3:
          new_val = std::get<0>(Gen<x86_64::XchgqRegOp>(new_val, {.base = base}));
          break;
        default:
          UndefinedReturningVoid();
          return;
      }
      GenRecoveryBlockForLastInsn();
      // byte/halfword XCHG leaves the upper bits of new_val as the original guest
      // Xs; ARM SWP Wt zero-extends the old memory value to 64. The 32-bit XCHG
      // already zero-extends (a 32-bit reg write clears bits 63:32), matching
      // lite, which only masks the byte/halfword forms.
      if (args.size == 0) {
        new_val = std::get<0>(Gen<x86_64::AndqRegImm>(new_val, static_cast<int32_t>(0xFF)));
      } else if (args.size == 1) {
        new_val = std::get<0>(Gen<x86_64::AndqRegImm>(new_val, static_cast<int32_t>(0xFFFF)));
      }
      if (args.rt != 31) {
        SetReg(args.rt, new_val);
      }
      return;
    }

    case Decoder::AtomicOp::kLdadd: {
      // LDADD Xs, Xt, [Xn]: atomically add Xs to [Xn]; the old value goes to Xt.
      // Mirrors lite_translator.h's kLdadd: x86 LOCK XADD adds the source to
      // [mem] and leaves the old memory value in the source register. ARM LDADD
      // does not set NZCV, so the XADD's FLAGS output is discarded (std::get<0>
      // keeps only the value); nothing FLAGS-class is live across the recovery
      // edge.
      Register addend = (args.rs != 31) ? GetReg(args.rs) : GetImm(0);
      switch (args.size) {
        case 0:
          addend = std::get<0>(Gen<x86_64::LockXaddbOpReg>({.base = base}, addend));
          break;
        case 1:
          addend = std::get<0>(Gen<x86_64::LockXaddwOpReg>({.base = base}, addend));
          break;
        case 2:
          addend = std::get<0>(Gen<x86_64::LockXaddlOpReg>({.base = base}, addend));
          break;
        case 3:
          addend = std::get<0>(Gen<x86_64::LockXaddqOpReg>({.base = base}, addend));
          break;
        default:
          UndefinedReturningVoid();
          return;
      }
      GenRecoveryBlockForLastInsn();
      // byte/halfword XADD only updates the low bits of addend; ARM LDADD Wt
      // zero-extends the old memory value to 64. The 32-bit XADD already
      // zero-extends, so mirror lite and mask only the byte/halfword forms.
      if (args.size == 0) {
        addend = std::get<0>(Gen<x86_64::AndqRegImm>(addend, static_cast<int32_t>(0xFF)));
      } else if (args.size == 1) {
        addend = std::get<0>(Gen<x86_64::AndqRegImm>(addend, static_cast<int32_t>(0xFFFF)));
      }
      if (args.rt != 31) {
        SetReg(args.rt, addend);
      }
      return;
    }

    case Decoder::AtomicOp::kLdclr:
    case Decoder::AtomicOp::kLdset:
    case Decoder::AtomicOp::kLdeor: {
      // LSE bitwise fetch-and-{clear,set,xor}: old=[Xn]; [Xn] = old OP Xs;
      // Xt = old. x86 has no single fetch-and-bitwise, so emit a LOCK CMPXCHG
      // retry loop. Mirrors lite_translator's kLdclr/kLdset/kLdeor. The loop
      // re-reads [mem] fresh each iteration, so no value is carried across the
      // back-edge (only the loop-invariant mask enters the loop). All four
      // widths: the relaxed load zero-extends the sized value (byte/half via
      // Movzxbl/Movzxwl, 32-bit via Movl, 64-bit via Movq), and the sized LOCK
      // CMPXCHG (b/w/l/q) compares the accumulator's low bits against [mem].
      // The bitwise op runs on the full 64-bit register; only the low `size`
      // bytes reach memory (CMPXCHGB/W store AL/AX), so the upper bits are
      // don't-care and the exit reads the zero-extended `old` for Xt.
      if (args.size > 3) {
        UndefinedReturningVoid();
        return;
      }
      Register mask = (args.rs != 31) ? GetReg(args.rs) : GetImm(0);
      // LDCLR clears the bits in Xs, i.e. AND with ~Xs. Precompute ~Xs once
      // (loop-invariant). For byte/half only the low 8/16 bits of ~Xs matter.
      Register applied = mask;
      if (args.op == Decoder::AtomicOp::kLdclr) {
        applied = std::get<0>(GenInPlace<x86_64::NotqReg>(Copy(mask)));
      }

      auto* ir = builder_.ir();
      MachineBasicBlock* loop_bb = ir->NewBasicBlock();
      MachineBasicBlock* exit_bb = ir->NewBasicBlock();
      ir->AddEdge(builder_.bb(), loop_bb);
      builder_.Gen<berberis::Branch>(loop_bb);

      builder_.StartBasicBlock(loop_bb);
      // Relaxed, zero-extended load of the current memory value (the CMPXCHG
      // provides atomicity/ordering; a mismatch just retries).
      Register old;
      switch (args.size) {
        case 0:
          old = std::get<0>(Gen<x86_64::MovzxblRegOp>({.base = base}));
          break;
        case 1:
          old = std::get<0>(Gen<x86_64::MovzxwlRegOp>({.base = base}));
          break;
        case 2:
          old = std::get<0>(Gen<x86_64::MovlRegOp>({.base = base}));
          break;
        default:  // size == 3
          old = std::get<0>(Gen<x86_64::MovqRegOp>({.base = base}));
          break;
      }
      GenRecoveryBlockForLastInsn();
      Register new_val = Copy(old);
      switch (args.op) {
        case Decoder::AtomicOp::kLdclr:
          new_val = std::get<0>(GenInPlace<x86_64::AndqRegReg>(new_val, applied));
          break;
        case Decoder::AtomicOp::kLdset:
          new_val = std::get<0>(GenInPlace<x86_64::OrqRegReg>(new_val, applied));
          break;
        default:  // kLdeor
          new_val = std::get<0>(GenInPlace<x86_64::XorqRegReg>(new_val, applied));
          break;
      }
      // CMPXCHG(expected=old, [mem], new_val). On a miss RAX is reloaded from
      // [mem] and ZF=0 -> loop; on a match ZF=1 -> exit. Pass a copy of `old` so
      // the original loaded value survives to the exit block for Xt. The sized
      // CMPXCHG compares only the low 8/16/32/64 bits of the accumulator.
      Register expected = Copy(old);
      Register cmpxchg_flags;
      Register unused_rax;
      switch (args.size) {
        case 0:
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchgbRegOpReg>(expected, {.base = base}, new_val);
          break;
        case 1:
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchgwRegOpReg>(expected, {.base = base}, new_val);
          break;
        case 2:
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchglRegOpReg>(expected, {.base = base}, new_val);
          break;
        default:  // size == 3
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchgqRegOpReg>(expected, {.base = base}, new_val);
          break;
      }
      UNUSED_ARGS(unused_rax);
      GenCondBranchOnLastAccess(
          x86_64::Assembler::Condition::kNotZero, loop_bb, exit_bb, cmpxchg_flags);

      builder_.StartBasicBlock(exit_bb);
      if (args.rt != 31) {
        // `old` was loaded zero-extended (Movzxbl/Movzxwl/Movl clear the upper
        // bits; Movq is full-width), matching ARM Wt/Xt zero-extension.
        SetReg(args.rt, old);
      }
      return;
    }

    case Decoder::AtomicOp::kLdsmax:
    case Decoder::AtomicOp::kLdsmin:
    case Decoder::AtomicOp::kLdumax:
    case Decoder::AtomicOp::kLdumin: {
      // LSE atomic min/max: old=[Xn]; [Xn] = {max,min}(old, Xs); Xt = old. Same
      // CMPXCHG retry loop as LDCLR/LDSET/LDEOR, with a select diamond inside the
      // loop to compute the new value. All four widths.
      //
      // Sign-extension discipline for the compare: both operands are extended to
      // 64 bits at the guest size before Cmpq, so the ordering condition is
      // correct for the guest width.
      //   * signed (LDSMAX/LDSMIN): sign-extend from the guest size — byte
      //     Movsxbq, half Movsxwq, 32-bit Movsxlq; 64-bit is a no-op.
      //   * unsigned (LDUMAX/LDUMIN): zero-extend from the guest size — byte
      //     Movzxbq, half Movzxwq, 32-bit Movl; 64-bit is a no-op.
      // `old` was loaded via a zero-extending sized load, but for the SIGNED
      // compare we must re-extend from the byte/half so its sign bit is honored;
      // for the UNSIGNED compare re-zero-extending is idempotent. `operand`
      // (guest Xs) may hold non-zero upper bits, so it is always re-extended too.
      // Only the low `size` bytes of the picked value reach memory (sized
      // CMPXCHG), and the exit reads the zero-extended `old` for Xt.
      if (args.size > 3) {
        UndefinedReturningVoid();
        return;
      }
      const bool is_signed = (args.op == Decoder::AtomicOp::kLdsmax ||
                              args.op == Decoder::AtomicOp::kLdsmin);
      const bool is_max = (args.op == Decoder::AtomicOp::kLdsmax ||
                           args.op == Decoder::AtomicOp::kLdumax);
      Register operand = (args.rs != 31) ? GetReg(args.rs) : GetImm(0);

      auto* ir = builder_.ir();
      MachineBasicBlock* loop_bb = ir->NewBasicBlock();
      MachineBasicBlock* pick_old_bb = ir->NewBasicBlock();
      MachineBasicBlock* pick_op_bb = ir->NewBasicBlock();
      MachineBasicBlock* cmpxchg_bb = ir->NewBasicBlock();
      MachineBasicBlock* exit_bb = ir->NewBasicBlock();
      ir->AddEdge(builder_.bb(), loop_bb);
      builder_.Gen<berberis::Branch>(loop_bb);

      builder_.StartBasicBlock(loop_bb);
      Register old;
      switch (args.size) {
        case 0:
          old = std::get<0>(Gen<x86_64::MovzxblRegOp>({.base = base}));
          break;
        case 1:
          old = std::get<0>(Gen<x86_64::MovzxwlRegOp>({.base = base}));
          break;
        case 2:
          old = std::get<0>(Gen<x86_64::MovlRegOp>({.base = base}));
          break;
        default:  // size == 3
          old = std::get<0>(Gen<x86_64::MovqRegOp>({.base = base}));
          break;
      }
      GenRecoveryBlockForLastInsn();
      // Extend both operands to a full 64-bit signed/unsigned value for Cmpq.
      Register ext_old = old;
      Register ext_op = operand;
      switch (args.size) {
        case 0:
          if (is_signed) {
            ext_old = std::get<0>(Gen<x86_64::MovsxbqRegReg>(old));
            ext_op = std::get<0>(Gen<x86_64::MovsxbqRegReg>(operand));
          } else {
            ext_old = std::get<0>(Gen<x86_64::MovzxbqRegReg>(old));
            ext_op = std::get<0>(Gen<x86_64::MovzxbqRegReg>(operand));
          }
          break;
        case 1:
          if (is_signed) {
            ext_old = std::get<0>(Gen<x86_64::MovsxwqRegReg>(old));
            ext_op = std::get<0>(Gen<x86_64::MovsxwqRegReg>(operand));
          } else {
            ext_old = std::get<0>(Gen<x86_64::MovzxwqRegReg>(old));
            ext_op = std::get<0>(Gen<x86_64::MovzxwqRegReg>(operand));
          }
          break;
        case 2:
          if (is_signed) {
            ext_old = std::get<0>(Gen<x86_64::MovsxlqRegReg>(old));
            ext_op = std::get<0>(Gen<x86_64::MovsxlqRegReg>(operand));
          } else {
            ext_old = std::get<0>(Gen<x86_64::MovlRegReg>(old));
            ext_op = std::get<0>(Gen<x86_64::MovlRegReg>(operand));
          }
          break;
        default:  // size == 3: already full width.
          break;
      }
      Register cmp_flags = std::get<0>(Gen<x86_64::CmpqRegReg>(ext_old, ext_op));
      // Keep old when old {>=,<=} op (max/min). Signed uses G/L, unsigned A/B.
      x86_64::Assembler::Condition keep_old =
          is_max ? (is_signed ? x86_64::Assembler::Condition::kGreaterEqual
                              : x86_64::Assembler::Condition::kAboveEqual)
                 : (is_signed ? x86_64::Assembler::Condition::kLessEqual
                              : x86_64::Assembler::Condition::kBelowEqual);
      Register new_val = AllocTempReg();
      ir->AddEdge(builder_.bb(), pick_old_bb);
      ir->AddEdge(builder_.bb(), pick_op_bb);
      builder_.Gen<CondBranch>(keep_old, pick_old_bb, pick_op_bb, cmp_flags);

      builder_.StartBasicBlock(pick_old_bb);
      builder_.Gen<berberis::Copy>(new_val, old, kMeta<&x86_64::kGeneralReg64>);
      ir->AddEdge(pick_old_bb, cmpxchg_bb);
      builder_.Gen<berberis::Branch>(cmpxchg_bb);

      builder_.StartBasicBlock(pick_op_bb);
      builder_.Gen<berberis::Copy>(new_val, operand, kMeta<&x86_64::kGeneralReg64>);
      ir->AddEdge(pick_op_bb, cmpxchg_bb);
      builder_.Gen<berberis::Branch>(cmpxchg_bb);

      builder_.StartBasicBlock(cmpxchg_bb);
      Register expected = Copy(old);
      Register cmpxchg_flags;
      Register unused_rax;
      switch (args.size) {
        case 0:
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchgbRegOpReg>(expected, {.base = base}, new_val);
          break;
        case 1:
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchgwRegOpReg>(expected, {.base = base}, new_val);
          break;
        case 2:
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchglRegOpReg>(expected, {.base = base}, new_val);
          break;
        default:  // size == 3
          std::tie(unused_rax, cmpxchg_flags) =
              Gen<x86_64::LockCmpXchgqRegOpReg>(expected, {.base = base}, new_val);
          break;
      }
      UNUSED_ARGS(unused_rax);
      GenCondBranchOnLastAccess(
          x86_64::Assembler::Condition::kNotZero, loop_bb, exit_bb, cmpxchg_flags);

      builder_.StartBasicBlock(exit_bb);
      if (args.rt != 31) {
        SetReg(args.rt, old);
      }
      return;
    }

    case Decoder::AtomicOp::kCasp: {
      // CASP: compare-and-swap pair. Rs:Rs+1 = expected, Rt:Rt+1 = new; the old
      // pair is written back to Rs:Rs+1. size=2 packs each 32-bit half into a
      // 64-bit value and uses LOCK CMPXCHGq. size=3 (128-bit DWCAS) uses LOCK
      // CMPXCHG16B (RDX:RAX = expected, RCX:RBX = desired, RDX:RAX = old after).
      // Mirrors lite for both widths.
      if (args.size != 2 && args.size != 3) {
        UndefinedReturningVoid();
        return;
      }
      const uint8_t rs_lo = args.rs;
      const uint8_t rs_hi = static_cast<uint8_t>(args.rs + 1);
      const uint8_t rt_lo = args.rt;
      const uint8_t rt_hi = static_cast<uint8_t>(args.rt + 1);

      if (args.size == 3) {
        // 128-bit DWCAS. Like the single CAS, CASP always writes the old pair
        // back to Rs:Rs+1 and does not branch on the result, so the CMPXCHG16B
        // FLAGS output is discarded and GenRecoveryBlockForLastInsn() can wrap
        // the memory access (nothing FLAGS-class is live across the recovery
        // edge). Each half is read/written as a full 64-bit guest register; XZR (31) reads 0 and
        // discards its write-back half.
        Register exp_lo = (rs_lo != 31) ? GetReg(rs_lo) : GetImm(0);
        Register exp_hi = (rs_hi != 31) ? GetReg(rs_hi) : GetImm(0);
        Register des_lo = (rt_lo != 31) ? GetReg(rt_lo) : GetImm(0);
        Register des_hi = (rt_hi != 31) ? GetReg(rt_hi) : GetImm(0);
        auto res = Gen<x86_64::LockCmpXchg16bRegRegRegRegOp>(
            exp_lo, exp_hi, des_lo, des_hi, {.base = base});
        GenRecoveryBlockForLastInsn();
        Register old_lo = std::get<0>(res);  // RAX
        Register old_hi = std::get<1>(res);  // RDX
        if (rs_lo != 31) {
          SetReg(rs_lo, old_lo);
        }
        if (rs_hi != 31) {
          SetReg(rs_hi, old_hi);
        }
        return;
      }

      // Pack (hi << 32) | zext(lo) for both expected and desired.
      auto pack = [&](uint8_t lo, uint8_t hi) -> Register {
        Register v = (lo != 31)
            ? std::get<0>(Gen<x86_64::MovlRegReg>(GetReg(lo)))
            : std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));
        if (hi != 31) {
          Register h = std::get<0>(Gen<x86_64::MovlRegReg>(GetReg(hi)));
          h = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(h, int8_t{32}));
          v = std::get<0>(GenInPlace<x86_64::OrqRegReg>(v, h));
        }
        return v;
      };
      Register expected = pack(rs_lo, rs_hi);
      Register desired = pack(rt_lo, rt_hi);
      Register old =
          std::get<0>(Gen<x86_64::LockCmpXchgqRegOpReg>(expected, {.base = base}, desired));
      GenRecoveryBlockForLastInsn();
      // Unpack the old pair back to Rs:Rs+1 (each half zero-extended).
      if (rs_lo != 31) {
        SetReg(rs_lo, std::get<0>(Gen<x86_64::MovlRegReg>(old)));
      }
      if (rs_hi != 31) {
        SetReg(rs_hi, std::get<0>(Gen<x86_64::ShrqRegImm>(Copy(old), int8_t{32})));
      }
      return;
    }

    case Decoder::AtomicOp::kLdxp: {
      // LDXP/LDAXP (load-exclusive pair). Loads Rt:Rt2 atomically and arms the
      // monitor (reservation_address = base, reservation_value = the full pair).
      // Mirrors lite_translator_int_carry_excl.inc's kLdxp. x86 TSO gives
      // acquire order for free, so LDAXP needs no fence after it.
      if (args.size == 2) {
        // 32-bit pair: a single aligned 64-bit load is atomic on x86.
        if (args.acquire) {
          PendingStlrFence();
        }
        Register pair = std::get<0>(Gen<x86_64::MovqRegOp>({.base = base}));
        GenRecoveryBlockForLastInsn();
        // reservation_address = base; reservation_value = the 64-bit pair.
        GenRaw<x86_64::MovqOpReg>({.base = x86_64::kMachineRegRBP, .disp = resv_addr_off}, base);
        GenRaw<x86_64::MovqOpReg>({.base = x86_64::kMachineRegRBP, .disp = resv_val_off}, pair);
        if (args.rt != 31) {
          // Rt = low 32, zero-extended (Movl clears the upper 32).
          SetReg(args.rt, std::get<0>(Gen<x86_64::MovlRegReg>(pair)));
        }
        if (args.rt2 != 31) {
          // Rt2 = high 32, zero-extended.
          SetReg(args.rt2, std::get<0>(Gen<x86_64::ShrqRegImm>(Copy(pair), int8_t{32})));
        }
        return;
      }
      if (args.size == 3) {
        // 64-bit pair: atomic 128-bit read via LOCK CMPXCHG16B with
        // expected==desired==0 (writes 0 only when *addr==0, i.e. a no-op) — the
        // same trick the interpreter and lite tier use. FLAGS discarded, so
        // GenRecoveryBlockForLastInsn() safely wraps the access.
        Register zero_a = GetImm(0);
        Register zero_b = GetImm(0);
        Register zero_c = GetImm(0);
        Register zero_d = GetImm(0);
        auto res = Gen<x86_64::LockCmpXchg16bRegRegRegRegOp>(
            zero_a, zero_b, zero_c, zero_d, {.base = base});
        GenRecoveryBlockForLastInsn();
        Register old_lo = std::get<0>(res);  // RAX
        Register old_hi = std::get<1>(res);  // RDX
        // reservation_address = base; reservation_value = full 128-bit pair.
        GenRaw<x86_64::MovqOpReg>({.base = x86_64::kMachineRegRBP, .disp = resv_addr_off}, base);
        GenRaw<x86_64::MovqOpReg>({.base = x86_64::kMachineRegRBP, .disp = resv_val_off}, old_lo);
        GenRaw<x86_64::MovqOpReg>({.base = x86_64::kMachineRegRBP, .disp = resv_val_off + 8},
                                  old_hi);
        if (args.rt != 31) {
          SetReg(args.rt, old_lo);
        }
        if (args.rt2 != 31) {
          SetReg(args.rt2, old_hi);
        }
        return;
      }
      UndefinedReturningVoid();
      return;
    }

    case Decoder::AtomicOp::kStxp: {
      // STXP/STLXP (store-exclusive pair). Stores Rt:Rt2 atomically iff the
      // monitor still holds the value LDXP read (an exact compare-and-swap
      // against reservation_value); reports success(0)/failure(1) in Rs and
      // clears the reservation. Mirrors lite's kStxp and the single-register
      // STXR structure: the status vreg is written only in the terminal
      // predecessors of the merge block (never in the entry block), so its live
      // range keeps the two-def/one-use shape the lifetime analyzer expects.
      if (args.size == 2) {
        // 32-bit pair: new = (Rt2_lo32 << 32) | Rt_lo32; single 64-bit CAS
        // against the reserved 64-bit value.
        Register new_val =
            (args.rt != 31) ? std::get<0>(Gen<x86_64::MovlRegReg>(GetReg(args.rt))) : GetImm(0);
        if (args.rt2 != 31) {
          Register hi = std::get<0>(Gen<x86_64::MovlRegReg>(GetReg(args.rt2)));
          hi = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(hi, int8_t{32}));
          new_val = std::get<0>(GenInPlace<x86_64::OrqRegReg>(new_val, hi));
        }
        Register resv_addr = std::get<0>(
            Gen<x86_64::MovqRegOp>({.base = x86_64::kMachineRegRBP, .disp = resv_addr_off}));
        builder_.GenPutImm(resv_addr_off, 0);  // STXP always clears the reservation.

        Register status = AllocTempReg();
        auto* ir = builder_.ir();
        auto* cur_bb = builder_.bb();
        MachineBasicBlock* match_bb = ir->NewBasicBlock();
        MachineBasicBlock* fail_bb = ir->NewBasicBlock();
        MachineBasicBlock* swap_ok_bb = ir->NewBasicBlock();
        MachineBasicBlock* merge_bb = ir->NewBasicBlock();
        ir->AddEdge(cur_bb, match_bb);
        ir->AddEdge(cur_bb, fail_bb);
        builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotEqual,
                                 fail_bb,
                                 match_bb,
                                 std::get<0>(Gen<x86_64::CmpqRegReg>(resv_addr, base)));

        builder_.StartBasicBlock(match_bb);
        Register expected = std::get<0>(
            Gen<x86_64::MovqRegOp>({.base = x86_64::kMachineRegRBP, .disp = resv_val_off}));
        auto [unused_rax, host_flags] =
            Gen<x86_64::LockCmpXchgqRegOpReg>(expected, {.base = base}, new_val);
        UNUSED_ARGS(unused_rax);
        GenCondBranchOnLastAccess(
            x86_64::Assembler::Condition::kNotZero, fail_bb, swap_ok_bb, host_flags);

        builder_.StartBasicBlock(swap_ok_bb);
        builder_.Gen<PseudoDefReg>(status, kMeta<&x86_64::kGeneralReg64>);
        GenRaw<x86_64::XorqRegReg>(status, status, GetFlagsRegister());
        ir->AddEdge(swap_ok_bb, merge_bb);
        builder_.Gen<berberis::Branch>(merge_bb);

        builder_.StartBasicBlock(fail_bb);
        GenRaw<x86_64::MovqRegImm>(status, int64_t{1});
        ir->AddEdge(fail_bb, merge_bb);
        builder_.Gen<berberis::Branch>(merge_bb);

        builder_.StartBasicBlock(merge_bb);
        if (args.rs != 31) {
          SetReg(args.rs, status);
        }
        return;
      }
      if (args.size == 3) {
        // 64-bit pair via LOCK CMPXCHG16B: expected = reservation_value
        // (RDX:RAX), desired = Rt:Rt2 (RCX:RBX). Guard on reservation_address ==
        // base; on mismatch the store fails without touching memory.
        Register des_lo = (args.rt != 31) ? GetReg(args.rt) : GetImm(0);
        Register des_hi = (args.rt2 != 31) ? GetReg(args.rt2) : GetImm(0);
        Register resv_addr = std::get<0>(
            Gen<x86_64::MovqRegOp>({.base = x86_64::kMachineRegRBP, .disp = resv_addr_off}));
        builder_.GenPutImm(resv_addr_off, 0);  // STXP always clears the reservation.

        Register status = AllocTempReg();
        auto* ir = builder_.ir();
        auto* cur_bb = builder_.bb();
        MachineBasicBlock* match_bb = ir->NewBasicBlock();
        MachineBasicBlock* fail_bb = ir->NewBasicBlock();
        MachineBasicBlock* swap_ok_bb = ir->NewBasicBlock();
        MachineBasicBlock* merge_bb = ir->NewBasicBlock();
        ir->AddEdge(cur_bb, match_bb);
        ir->AddEdge(cur_bb, fail_bb);
        builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotEqual,
                                 fail_bb,
                                 match_bb,
                                 std::get<0>(Gen<x86_64::CmpqRegReg>(resv_addr, base)));

        builder_.StartBasicBlock(match_bb);
        // expected = reservation_value (low @ resv_val_off, high @ +8).
        Register exp_lo = std::get<0>(
            Gen<x86_64::MovqRegOp>({.base = x86_64::kMachineRegRBP, .disp = resv_val_off}));
        Register exp_hi = std::get<0>(Gen<x86_64::MovqRegOp>(
            {.base = x86_64::kMachineRegRBP, .disp = resv_val_off + 8}));
        auto res = Gen<x86_64::LockCmpXchg16bRegRegRegRegOp>(
            exp_lo, exp_hi, des_lo, des_hi, {.base = base});
        Register host_flags = std::get<2>(res);  // FLAGS (== GetFlagsRegister())
        GenCondBranchOnLastAccess(
            x86_64::Assembler::Condition::kNotZero, fail_bb, swap_ok_bb, host_flags);

        builder_.StartBasicBlock(swap_ok_bb);
        builder_.Gen<PseudoDefReg>(status, kMeta<&x86_64::kGeneralReg64>);
        GenRaw<x86_64::XorqRegReg>(status, status, GetFlagsRegister());
        ir->AddEdge(swap_ok_bb, merge_bb);
        builder_.Gen<berberis::Branch>(merge_bb);

        builder_.StartBasicBlock(fail_bb);
        GenRaw<x86_64::MovqRegImm>(status, int64_t{1});
        ir->AddEdge(fail_bb, merge_bb);
        builder_.Gen<berberis::Branch>(merge_bb);

        builder_.StartBasicBlock(merge_bb);
        if (args.rs != 31) {
          SetReg(args.rs, status);
        }
        return;
      }
      UndefinedReturningVoid();
      return;
    }

    default:
      // Any remaining atomic op form not mirrored into the heavy tier bails to
      // the lite translator (correct, just slower).
      UndefinedReturningVoid();
      return;
  }
}

void HeavyOptimizerFrontend::DataMemoryBarrier(bool cpus_only) {
  // Full DMB/DSB: recover the StoreLoad ordering x86 TSO omits.
  if (cpus_only) {
    StoreLoadFence();
  } else {
    GenRaw<x86_64::Mfence>();
  }
}

void HeavyOptimizerFrontend::StoreLoadFence() {
  if (AreMfenceBarriersForced()) {
    GenRaw<x86_64::Mfence>();
    return;
  }
  // Implicitly LOCKed: a full barrier for write-back memory, cheaper than MFENCE. That settles the
  // fence of an earlier STLR, too.
  Gen<x86_64::XchgbRegOp>(GetImm(0), kStlrFencePending);
}

void HeavyOptimizerFrontend::PendingStlrFence() {
  EmitCold(x86_64::Assembler::Condition::kNotEqual,
           std::get<0>(Gen<x86_64::CmpbOpImm>(kStlrFencePending, int8_t{0})),
           [this] { StoreLoadFence(); });
}

void HeavyOptimizerFrontend::RecordBail(BailReason reason) {
  const GuestAddr pc = GetInsnAddr();
  // The frontend doesn't retain the 32-bit word; read it back from guest code
  // so the trace line carries the encoding for offline per-opcode bucketing.
  const uint32_t insn = *static_cast<const uint32_t*>(GetInsnPtr(pc));

  g_heavy_bail_stats.by_reason[static_cast<size_t>(reason)].fetch_add(1,
                                                                      std::memory_order_relaxed);
  const uint64_t total = g_heavy_bail_stats.total.fetch_add(1, std::memory_order_relaxed) + 1;

  TRACE("heavy-bail pc=0x%lx insn=0x%08x reason=%s", pc, insn, BailReasonName(reason));

  const size_t dump_every = GetHeavyBailDumpEvery();
  if (dump_every != 0 && (total % dump_every) == 0) {
    DumpHeavyBailStats();
  }
}

void HeavyOptimizerFrontend::Undefined(BailReason reason) {
  // Idempotent: a single guest instruction can trigger several listener calls
  // (e.g. a pre/post-index access calls AddImm then Load/Store). If more than one
  // bails, only the first may append the region-exit terminator — a second exit
  // in the same basic block would make it fail CheckMachineIR.
  if (!success_) {
    return;
  }
  success_ = false;

  // Bail-reason instrumentation, gated on the trace fd: a production build with
  // no berberis.tracing property pays only this branch.
  if (Tracing::IsOn()) {
    RecordBail(reason);
  }

  ExitGeneratedCode(GetInsnAddr());
  // We don't require the region to end here as control flow may jump around the
  // undefined instruction, so handle it as an unconditional branch.
  is_uncond_branch_ = true;
}

bool HeavyOptimizerFrontend::IsRegionEndReached() const {
  // Even if another branch targets the next instruction, ResolveJumps must
  // not turn the dispatch after ISB into a branch within the old translation.
  if (ends_with_isb_) {
    return true;
  }
  if (!is_uncond_branch_) {
    return false;
  }

  // If this instruction following an unconditional branch isn't reachable by
  // some other branch - it's a region end.
  return !Contains(forward_targets_, GetInsnAddr());
}

bool HeavyOptimizerFrontend::SkipToForwardTarget(GuestAddr end_pc, bool (*has_run)(GuestAddr pc)) {
  // The dispatch after ISB comes from Finalize, so nothing may follow it.
  if (ends_with_isb_) {
    return false;
  }
  GuestAddr next = end_pc;
  for (GuestAddr target : forward_targets_) {
    if (target > GetInsnAddr() && target < next && has_run(target)) {
      next = target;
    }
  }
  if (next == end_pc) {
    return false;
  }
  has_skipped_insns_ = true;
  for (; pc_ != next; pc_ += kInsnSize) {
    insn_positions_.push_back({});
    if (address_bounds_) {
      address_bounds_->SkipInsn();
    }
  }
  return true;
}

void HeavyOptimizerFrontend::ResolveJumps() {
  if (IsConfigFlagSet(kDisableLinkJumpsWithinRegion)) {
    return;
  }
  auto ir = builder_.ir();

  ArenaVector<MachineBasicBlock*> bbs(ir->bb_list().begin(), ir->bb_list().end(), ir->arena());
  // Splitting adds blocks.
  for (size_t i = 0; i < bbs.size(); i++) {
    auto* bb = bbs[i];
    if (bb->is_recovery()) {
      // Recovery blocks must exit the region, do not try to resolve into a local branch.
      continue;
    }

    const MachineInsn* last_insn = bb->insn_list().back();
    if (last_insn->opcode() != kMachineOpJump) {
      continue;
    }

    auto* jump = static_cast<const Jump*>(last_insn);
    if (jump->kind() == Jump::Kind::kSyscall ||
        jump->kind() == Jump::Kind::kExitGeneratedCode ||
        jump->kind() == Jump::Kind::kInterpret) {
      // Syscall or generated-code exit must always exit the region.
      continue;
    }

    GuestAddr target = jump->target();
    const auto* pos = FindInsnPosition(target);
    if (!pos || !pos->first || no_entry_.contains(target)) {
      // Branch target is not in the current region.
      continue;
    }

    MachineBasicBlock* target_containing_bb = pos->first;
    CHECK(pos->second.has_value());
    auto target_insn_it = pos->second.value();
    MachineBasicBlock* target_bb;
    if (target_insn_it == target_containing_bb->insn_list().begin()) {
      // We don't need to split if target_insn_it is at the beginning of target_containing_bb.
      target_bb = target_containing_bb;
    } else {
      // target_bb is split from target_containing_bb.
      target_bb = ir->SplitBasicBlock(target_containing_bb, target_insn_it);
      UpdateInsnPositionsAfterSplit(target, target_containing_bb, target_bb);

      // Make sure target_bb is also considered for jump resolution. Otherwise we
      // may leave code referenced by it unlinked from the rest of the IR.
      bbs.push_back(target_bb);

      // If bb is equal to target_containing_bb, then the branch instruction at
      // the end of bb is moved to the new target_bb, so we replace the
      // instruction at the end of target_bb instead of bb.
      if (bb == target_containing_bb) {
        bb = target_bb;
      }
    }

    ReplaceJumpWithBranch(bb, target_bb);
  }
}

void HeavyOptimizerFrontend::ReplaceJumpWithBranch(MachineBasicBlock* bb,
                                                   MachineBasicBlock* target_bb) {
  auto ir = builder_.ir();
  const auto* last_insn = bb->insn_list().back();
  CHECK_EQ(last_insn->opcode(), kMachineOpJump);
  auto* jump = static_cast<const Jump*>(last_insn);
  GuestAddr target = static_cast<const Jump*>(jump)->target();
  // Do not invalidate this iterator as it may be a target for another jump.
  // Instead overwrite the instruction.
  auto jump_it = std::prev(bb->insn_list().end());

  if (jump->kind() == Jump::Kind::kJumpWithoutPendingSignalsCheck) {
    // Simple branch for forward jump.
    *jump_it = ir->NewInsn<berberis::Branch>(target_bb);
    ir->AddEdge(bb, target_bb);
  } else {
    CHECK(jump->kind() == Jump::Kind::kJumpWithPendingSignalsCheck);
    // This is a backward branch resolved into an in-region target, i.e. an
    // in-region loop back-edge. Record that the region captured a hot loop.
    has_in_region_backedge_ = true;
    // See EmitCheckSignalsAndMaybeReturn.
    auto* exit_bb = ir->NewBasicBlock();
    // Note that we intentionally don't mark exit_bb as recovery and therefore
    // don't request its reordering away from hot code spots. target_bb is a
    // back branch and is unlikely to be a fall-through jump for the current bb.
    // At the same time exit_bb can be a fall-through jump and benchmarks benefit
    // from it.
    const size_t offset = offsetof(ThreadState, pending_signals_status);
    auto* cmpb = ir->NewInsn<x86_64::CmpbOpImm>({.base = x86_64::kMachineRegRBP, .disp = offset},
                                                kPendingSignalsPresent,
                                                GetFlagsRegister());
    *jump_it = cmpb;
    auto* cond_branch = ir->NewInsn<CondBranch>(
        x86_64::Assembler::Condition::kEqual, exit_bb, target_bb, GetFlagsRegister());
    bb->insn_list().push_back(cond_branch);

    builder_.StartBasicBlock(exit_bb);
    ExitGeneratedCode(target);

    ir->AddEdge(bb, exit_bb);
    ir->AddEdge(bb, target_bb);
  }
}

void HeavyOptimizerFrontend::UpdateInsnPositionsAfterSplit(GuestAddr addr,
                                                           const MachineBasicBlock* old_bb,
                                                           MachineBasicBlock* new_bb) {
  auto it = insn_positions_.begin() + (addr - start_pc_) / kInsnSize;
  // Earlier guest instructions that emit nothing (e.g. NOP) can share the
  // split point. Their iterators moved to new_bb too. Compare the instructions,
  // since iterators on opposite sides of the split now belong to different lists.
  while (it != insn_positions_.begin()) {
    const auto& [bb, position] = *std::prev(it);
    if (bb != old_bb || !position || **position != new_bb->insn_list().front()) {
      break;
    }
    --it;
  }
  for (; it != insn_positions_.end() && it->first == old_bb; ++it) {
    it->first = new_bb;
  }
}

//
// Methods that are not part of the SemanticsListener implementation.
//
void HeavyOptimizerFrontend::StartInsn() {
  if (is_uncond_branch_) {
    auto* ir = builder_.ir();
    builder_.StartBasicBlock(ir->NewBasicBlock());
  } else if (address_bounds_) {
    CheckTagsBefore(GetInsnAddr());
  }

  if (address_bounds_) {
    address_bounds_->StartInsn(GetInsnAddr(),
                               *static_cast<const uint32_t*>(GetInsnPtr(GetInsnAddr())),
                               /*follows_previous=*/!is_uncond_branch_);
  }

  is_uncond_branch_ = false;
  // The iterators in insn_positions_ are the last iterators before generating an
  // insn. We advance iterators by one step in Finalize(), as we'll use it to
  // iterate the sub-list of instructions starting from the first one for the
  // given guest address.
  //
  // If a basic block is empty before generating insn, an empty optional typed
  // value is returned. We will resolve it to the first insn of the basic block
  // in Finalize().
  CHECK_EQ(GetInsnAddr(), start_pc_ + insn_positions_.size() * kInsnSize);
  insn_positions_.push_back(builder_.GetMachineInsnPosition());
}

namespace {

// An integer memory access ending a recovery split.
struct GuestAccess {
  MachineInsnList::iterator position;
  int base_operand;
};

std::optional<GuestAccess> MatchGuestAccess(MachineBasicBlock* bb) {
  auto& insns = bb->insn_list();
  if (bb->is_recovery() || insns.size() < 2 || insns.back()->opcode() != kMachineOpBranch) {
    return std::nullopt;
  }
  auto it = std::prev(insns.end(), 2);
  auto* access = *it;
  const auto* recovery = access->recovery_bb();
  if (!recovery || !recovery->is_recovery() || bb->out_edges().size() != 2) return std::nullopt;
  const auto* next = static_cast<const Branch*>(insns.back())->then_bb();
  const auto* a = bb->out_edges()[0]->dst();
  const auto* b = bb->out_edges()[1]->dst();
  if (next == recovery || !((a == next && b == recovery) || (b == next && a == recovery))) {
    return std::nullopt;
  }
  int operand;
  switch (access->opcode()) {
    case kMachineOpMovqRegMemBaseDisp:
    case kMachineOpMovlRegMemBaseDisp:
    case kMachineOpMovsxblRegMemBaseDisp:
    case kMachineOpMovsxbqRegMemBaseDisp:
    case kMachineOpMovsxlqRegMemBaseDisp:
    case kMachineOpMovsxwlRegMemBaseDisp:
    case kMachineOpMovsxwqRegMemBaseDisp:
    case kMachineOpMovzxblRegMemBaseDisp:
    case kMachineOpMovzxwlRegMemBaseDisp:
    case kMachineOpMovlRegMemBaseIndexDisp:
    case kMachineOpMovzxblRegMemBaseIndexDisp:
    case kMachineOpMovzxwlRegMemBaseIndexDisp:
      operand = 1;
      break;
    case kMachineOpMovqMemBaseDispReg:
    case kMachineOpMovlMemBaseDispReg:
    case kMachineOpMovwMemBaseDispReg:
    case kMachineOpMovbMemBaseDispReg:
      operand = 0;
      break;
    default:
      return std::nullopt;
  }
  return GuestAccess{it, operand};
}

// The same with its address computation. Require the exact ClearTopByte
// sequence so the saved address is a fresh, full-width vreg.
struct MaskedAccess {
  MachineInsnList::iterator limit;
  MachineReg base;
  MachineInsn* access;
  int base_operand;
};

std::optional<MaskedAccess> MatchMaskedAccess(MachineBasicBlock* bb) {
  auto& insns = bb->insn_list();
  auto guest_access = MatchGuestAccess(bb);
  if (!guest_access || insns.size() < 4) {
    return std::nullopt;
  }
  auto [it, operand] = *guest_access;
  auto* access = *it;
  const auto* mask = *--it;
  const auto* limit = *--it;
  // ClearTopByte emits BZHI on BMI2 hosts and an AND of a 64-bit copy on older
  // hosts. Never share a guest vreg that the AND itself may have overwritten.
  if (mask->opcode() == kMachineOpBzhiqRegRegReg) {
    if (mask->RegAt(0) != access->RegAt(operand) || limit->opcode() != kMachineOpMovqRegImm ||
        limit->RegAt(0) != mask->RegAt(2) || x86_64::AsMachineInsnX86_64(limit)->imm() != 56) {
      return std::nullopt;
    }
    return MaskedAccess{it, mask->RegAt(1), access, operand};
  }
  const auto* copy = limit;
  if (mask->opcode() != kMachineOpAndqRegReg || copy->opcode() != kMachineOpCopy ||
      it == insns.begin() || mask->RegAt(0) != access->RegAt(operand) ||
      copy->RegAt(0) != mask->RegAt(0) || copy->RegAt(0) == copy->RegAt(1) ||
      copy->RegKindAt(0).RegClass() != &x86_64::kGeneralReg64) {
    return std::nullopt;
  }
  limit = *--it;
  if (limit->opcode() != kMachineOpMovqRegImm || limit->RegAt(0) != mask->RegAt(1) ||
      x86_64::AsMachineInsnX86_64(limit)->imm() != 0x00ff'ffff'ffff'ffff) {
    return std::nullopt;
  }
  return MaskedAccess{it, copy->RegAt(1), access, operand};
}

// A pair uses the very same base vreg twice. For separate accesses,
// recognize a load followed by another access via the same guest register
// or a full-width copy made immediately before that load. Only the load's
// result may be committed between them, and not to the second base.
bool SamePointer(const MaskedAccess& first,
                 MachineInsnList::iterator first_begin,
                 const MaskedAccess& second,
                 MachineInsnList::iterator second_begin) {
  if (second_begin == second.limit) return first.base == second.base;
  if (first.base_operand != 1 || first_begin == first.limit) return false;
  auto get = [](const MachineInsn* insn) {
    return insn->opcode() == kMachineOpMovqRegMemBaseDisp &&
           insn->RegAt(1) == x86_64::kMachineRegRBP;
  };
  auto put = [](const MachineInsn* insn) {
    return insn->opcode() == kMachineOpMovqMemBaseDispReg &&
           insn->RegAt(0) == x86_64::kMachineRegRBP;
  };
  auto slot = [](const MachineInsn* insn) { return x86_64::AsMachineInsnX86_64(insn)->disp(); };
  auto a = std::prev(first.limit);
  if (!get(*a) || (*a)->RegAt(0) != first.base) return false;
  auto b = second_begin;
  if (put(*b)) {
    if ((*b)->RegAt(1) != first.access->RegAt(0) || ++b == second.limit) return false;
  }
  if (!get(*b) || (*b)->RegAt(0) != second.base) return false;
  if (b != second_begin && slot(*second_begin) == slot(*b)) return false;
  // A store may read its data from a register or XZR after reading its base.
  auto data = std::next(b);
  if (data != second.limit && (second.base_operand != 0 || std::next(data) != second.limit ||
                               (!get(*data) && (*data)->opcode() != kMachineOpMovqRegImm) ||
                               (*data)->RegAt(0) != second.access->RegAt(1))) {
    return false;
  }
  if (slot(*a) == slot(*b)) return true;
  // MOV Xsaved, Xbase is GET + PUT. A W-register move also has MOVL
  // between them and cannot establish that the full pointers are equal.
  if (a == first_begin) return false;
  auto save = std::prev(a);
  if (!put(*save) || slot(*save) != slot(*b) || save == first_begin) return false;
  auto src = std::prev(save);
  return get(*src) && slot(*src) == slot(*a) && (*src)->RegAt(0) == (*save)->RegAt(1);
}

void ReuseMaskedAddresses(x86_64::MachineIR* ir) {
  for (auto* bb : ir->bb_list()) {
    if (bb == ir->bb_list().front() || bb->in_edges().size() != 1) continue;
    auto second = MatchMaskedAccess(bb);
    if (!second) continue;
    auto* pred = bb->in_edges().front()->src();
    if (pred == bb) continue;
    auto first = MatchMaskedAccess(pred);
    if (!first || static_cast<const Branch*>(pred->insn_list().back())->then_bb() != bb ||
        !SamePointer(*first, pred->insn_list().begin(), *second, bb->insn_list().begin())) {
      continue;
    }
    // Preserve both faulting instructions and their recovery edges. The
    // backend removes the second mask and its inputs only if now unused.
    second->access->SetRegAt(second->base_operand, first->access->RegAt(first->base_operand));
  }
}

// Prove that the unsigned bound in CMP fits in the positive signed range.
// The frontend reads the right operand just before CMP. For register bounds,
// require the successful continuation of a zero-extending load whose result
// was written to precisely that slot and hasn't since been overwritten.
bool HasNonnegativeBound(x86_64::MachineIR* ir,
                         MachineBasicBlock* bb,
                         MachineInsnList::iterator cmp) {
  const auto opcode = (*cmp)->opcode();
  if (opcode == kMachineOpCmpqRegImm || opcode == kMachineOpCmplRegImm) {
    // CMN #n is lowered to CMP #-n. Exclude sign-extended immediates.
    const auto imm = x86_64::AsMachineInsnX86_64(*cmp)->imm();
    return imm > 0 && imm <= 0x7fff'ffff;
  }
  if ((opcode != kMachineOpCmpqRegReg && opcode != kMachineOpCmplRegReg) ||
      bb == ir->bb_list().front() || bb->in_edges().size() != 1 || bb->insn_list().size() < 5) {
    return false;
  }
  auto* pred = bb->in_edges().front()->src();
  auto load = MatchGuestAccess(pred);
  if (!load || static_cast<const Branch*>(pred->insn_list().back())->then_bb() != bb) return false;
  const auto* access = *load->position;
  const auto op = access->opcode();
  if (op == kMachineOpMovlRegMemBaseDisp || op == kMachineOpMovlRegMemBaseIndexDisp) {
    if (opcode != kMachineOpCmpqRegReg) return false;
  } else if (op != kMachineOpMovzxblRegMemBaseDisp && op != kMachineOpMovzxwlRegMemBaseDisp &&
             op != kMachineOpMovzxblRegMemBaseIndexDisp &&
             op != kMachineOpMovzxwlRegMemBaseIndexDisp) {
    return false;
  }
  auto get = std::prev(cmp);
  const auto* put = bb->insn_list().front();
  if (put->opcode() != kMachineOpMovqMemBaseDispReg || put->RegAt(0) != x86_64::kMachineRegRBP ||
      put->RegAt(1) != access->RegAt(0) || (*get)->opcode() != kMachineOpMovqRegMemBaseDisp ||
      (*get)->RegAt(1) != x86_64::kMachineRegRBP || (*get)->RegAt(0) != (*cmp)->RegAt(1)) {
    return false;
  }
  const int64_t slot = x86_64::AsMachineInsnX86_64(put)->disp();
  if (slot != x86_64::AsMachineInsnX86_64(*get)->disp() ||
      slot - offsetof(ThreadState, cpu.x) > sizeof(CPUState::x) - sizeof(uint64_t)) {
    return false;
  }
  for (auto it = std::next(bb->insn_list().begin()); it != get; ++it) {
    const auto* insn = *it;
    if (!insn->has_side_effects()) continue;
    if (insn->opcode() != kMachineOpMovqMemBaseDispReg ||
        insn->RegAt(0) != x86_64::kMachineRegRBP || insn->recovery_bb() || insn->recovery_pc()) {
      return false;
    }
    const int64_t disp = static_cast<int32_t>(x86_64::AsMachineInsnX86_64(insn)->disp());
    if (disp < slot + 8 && disp + 8 > slot) return false;
  }
  return true;
}

}  // namespace

// On the unsigned-below edge, 0 <= lhs < rhs <= INT_MAX. Subtraction
// therefore sets N alone. Keep CMP adjacent to Jcc and only capture flags
// on the other edge. Repeat the read-only CMP there so no host FLAGS lifetime
// crosses a block boundary.
void HeavyOptimizerFrontend::FoldUnsignedCompareNZCV() {
  auto* ir = builder_.ir();
  for (const auto& fused : fused_cond_branches_) {
    if (!fused.tail.is_sub ||
        (fused.cond != Decoder::Condition::kCc && fused.cond != Decoder::Condition::kCs)) {
      continue;
    }
    auto* below = fused.then_bb;
    auto* other = fused.else_bb;
    if (fused.cond == Decoder::Condition::kCs) std::swap(below, other);
    // A separate entry for a jump to B.cond uses the incoming guest flags.
    if (below->in_edges().size() != 1 || other->in_edges().size() != 1) continue;
    auto* bb = below->in_edges().front()->src();
    if (bb != other->in_edges().front()->src()) continue;
    auto& list = bb->insn_list();
    if (list.size() < 3 || list.back()->opcode() != kMachineOpCondBranch) continue;
    auto read = std::prev(list.end(), 2);
    auto cmp = std::prev(read);
    auto* branch = static_cast<const CondBranch*>(list.back());
    if (branch->cond() != fused.tail.host_cond || branch->then_bb() != fused.then_bb ||
        branch->else_bb() != fused.else_bb || branch->RegAt(0) != fused.tail.host_flags ||
        (*read)->opcode() != kMachineOpReadFlagsWithOverflow ||
        (*read)->RegAt(0) != fused.tail.raw || (*read)->RegAt(1) != fused.tail.host_flags ||
        !HasNonnegativeBound(ir, bb, cmp) || (*cmp)->has_side_effects() ||
        (*cmp)->RegAt((*cmp)->NumRegOperands() - 1) != fused.tail.host_flags) {
      continue;
    }
    // EmitNZCVStoreTail emitted AND, XOR, MOVW on both edges. Retain the
    // ordinary MOVW so the context passes can still track the guest flags.
    auto& save = below->insn_list();
    if (save.size() < 3 || save.front()->opcode() != kMachineOpAndlRegImm ||
        (*std::next(save.begin()))->opcode() != kMachineOpXorlRegImm ||
        !IsNZCVStore(*std::next(save.begin(), 2)) ||
        (*std::next(save.begin(), 2))->RegAt(1) != fused.tail.raw) {
      continue;
    }
    save.pop_front();
    save.front() = ir->NewInsn<x86_64::MovlRegImm>(fused.tail.raw, CPUState::kFlagNegative);
    auto& rest = other->insn_list();
    rest.splice(rest.begin(), list, read);
    auto* repeat = ir->CloneInsn(*cmp);
    rest.push_front(repeat);
    // Keeping CMP inputs live into the slow arm can force a separate GET
    // even when the hot comparison uses a folded memory operand. Recreate
    // adjacent guest-register reads locally. Only read the private GPR
    // slots, never the guest load that supplied the bound. No instruction
    // between the GETs and the branch can have changed these slots.
    if (repeat->opcode() != kMachineOpCmplRegReg && repeat->opcode() != kMachineOpCmpqRegReg) {
      continue;
    }
    auto it = cmp;
    for (int i = 1; i >= 0 && it != list.begin(); --i) {
      auto* get = *--it;
      if (get->opcode() != kMachineOpMovqRegMemBaseDisp || get->has_side_effects() ||
          get->RegAt(1) != x86_64::kMachineRegRBP || get->RegAt(0) != (*cmp)->RegAt(i) ||
          x86_64::AsMachineInsnX86_64(get)->disp() - offsetof(ThreadState, cpu.x) >
              sizeof(CPUState::x) - sizeof(uint64_t)) {
        break;
      }
      auto* reload = ir->CloneInsn(get);
      auto local = ir->AllocVReg();
      reload->SetRegAt(0, local);
      repeat->SetRegAt(i, local);
      rest.push_front(reload);
    }
  }
}

// Only ordinary integer operations and guest GPR transfers are safe between a
// delayed compare and its original position. In particular, do not cross a
// guest memory access, a FLAGS consumer or a write to either captured input.
static bool CanDelayCompareAcross(const MachineInsn* op, const MachineInsn* cmp, MachineReg raw) {
  if (op->recovery_bb() || op->recovery_pc()) return false;
  switch (op->opcode() & ~(1 << kSSAOpcodeBit)) {
    case kMachineOpMovqRegMemBaseDisp:
    case kMachineOpMovqMemBaseDispReg: {
      const int base = op->opcode() == kMachineOpMovqRegMemBaseDisp ? 1 : 0;
      const auto disp = x86_64::AsMachineInsnX86_64(op)->disp();
      if (op->RegAt(base) != x86_64::kMachineRegRBP ||
          disp - offsetof(ThreadState, cpu.x) > sizeof(CPUState::x) - sizeof(uint64_t)) {
        return false;
      }
      break;
    }
    case kMachineOpCopy:
    case kMachineOpMovlRegReg:
    case kMachineOpMovqRegImm:
    case kMachineOpAddlRegImm:
    case kMachineOpAddqRegImm:
    case kMachineOpAddlRegReg:
    case kMachineOpAddqRegReg:
    case kMachineOpImullRegReg:
    case kMachineOpImulqRegReg:
    case kMachineOpShrlRegImm:
    case kMachineOpShrqRegImm:
    case kMachineOpAndlRegImm:
    case kMachineOpAndqRegReg:
      break;
    default:
      return false;
  }
  for (int i = 0; i < op->NumRegOperands(); ++i) {
    if (op->RegAt(i) == raw) return false;
    if (op->RegKindAt(i).IsInput() && (op->RegAt(i) == x86_64::kMachineRegFLAGS ||
                                       op->RegKindAt(i).RegClass()->IsSubsetOf(&x86_64::kFLAGS)))
      return false;
    if (!op->RegKindAt(i).IsDef()) continue;
    for (int j = 0; j < cmp->NumRegOperands(); ++j) {
      if (cmp->RegKindAt(j).IsInput() && op->RegAt(i) == cmp->RegAt(j)) return false;
    }
  }
  return true;
}

void HeavyOptimizerFrontend::Finalize(GuestAddr stop_pc) {
  // Make sure the last basic block isn't empty before fixing iterators in
  // insn_positions_.
  if (builder_.bb()->insn_list().empty() ||
      !builder_.ir()->IsControlTransfer(builder_.bb()->insn_list().back())) {
    GenJump(stop_pc);
  }

  AddFusedCondBranchEntries();

  // This loop advances the iterators in insn_positions_ by one. Because in
  // StartInsn(), we saved the iterator to the last insn before we generate the
  // first insn for each guest address. If an insn is saved as an empty optional,
  // then the basic block is empty before we generate the first insn for the
  // guest address. So we resolve it to the first insn in the basic block.
  for (auto& [bb, insn_it] : insn_positions_) {
    if (!bb) {
      // AddFusedCondBranchEntries keeps jumps out.
      continue;
    }

    if (insn_it.has_value()) {
      insn_it.value()++;
    } else {
      // Make sure bb isn't still empty.
      CHECK(!bb->insn_list().empty());
      insn_it = bb->insn_list().begin();
    }
  }

  ResolveJumps();
  EmitFpChecks();
  CombineExactQc();
  ReuseShaStates();
  if (!fp_compares_.empty()) {
    FpCompareFuser(this).Run();
  }
  FuseCondSelects();
  FoldUnsignedCompareNZCV();
  // A B.EQ/B.NE separated from CMP/TST by integer arithmetic could not use
  // the host flags at decode time. Direct entries have now split the blocks,
  // so a matching setter in this same block dominates the entire gap.
  using HostCond = x86_64::Assembler::Condition;
  for (auto* bb : builder_.ir()->bb_list()) {
    auto& list = bb->insn_list();
    if (list.size() < 8 || list.back()->opcode() != kMachineOpCondBranch ||
        bb->out_edges().size() != 2)
      continue;
    auto* branch = static_cast<CondBranch*>(list.back());
    auto test = std::prev(list.end(), 2);
    auto load = std::prev(test);
    if ((*test)->opcode() != kMachineOpTestwRegImm ||
        x86_64::AsMachineInsnX86_64(*test)->imm() != CPUState::kFlagZero ||
        (*load)->opcode() != kMachineOpMovwRegMemBaseDisp ||
        (*load)->RegAt(1) != x86_64::kMachineRegRBP ||
        x86_64::AsMachineInsnX86_64(*load)->disp() != offsetof(ThreadState, cpu.flags) ||
        (*load)->RegAt(0) != (*test)->RegAt(0) || (*test)->RegAt(1) != branch->RegAt(0) ||
        (branch->cond() != HostCond::kZero && branch->cond() != HostCond::kNotZero))
      continue;
    auto store = std::prev(load);
    size_t gap = 0;
    while (store != list.begin() && !IsNZCVStore(*store) && gap < kMaxNZCVGapInsns) {
      --store;
      ++gap;
    }
    if (!gap || store == list.begin() || !IsNZCVStore(*store)) continue;
    auto read = store;
    auto cond =
        branch->cond() == HostCond::kZero ? Decoder::Condition::kNe : Decoder::Condition::kEq;
    auto tail = MatchNZCVStoreTail(cond, list.begin(), read);
    if (!tail || read == list.begin() || tail->host_flags != branch->RegAt(0)) continue;
    auto cmp = std::prev(read);
    const auto opcode = (*cmp)->opcode();
    if (opcode != kMachineOpCmpqRegReg && opcode != kMachineOpCmplRegReg &&
        opcode != kMachineOpCmpqRegImm && opcode != kMachineOpCmplRegImm &&
        opcode != kMachineOpTestqRegReg && opcode != kMachineOpTestlRegReg)
      continue;
    if ((*cmp)->RegAt((*cmp)->NumRegOperands() - 1) != tail->host_flags ||
        !std::all_of(std::next(store), load, [&](const MachineInsn* op) {
          return CanDelayCompareAcross(op, *cmp, tail->raw);
        }))
      continue;
    auto* left = bb->out_edges()[0]->dst();
    auto* right = bb->out_edges()[1]->dst();
    if (left == bb || right == bb || left == builder_.ir()->bb_list().front() ||
        right == builder_.ir()->bb_list().front() || left->in_edges().size() != 1 ||
        right->in_edges().size() != 1)
      continue;
    // Keep the exact NZCV packing on both exits. The compare's inputs remain
    // live in vregs from their original reads, even if a guest slot changes.
    for (auto it = store; it != read; --it) {
      left->insn_list().push_front(builder_.ir()->CloneInsn(*it));
    }
    right->insn_list().splice(right->insn_list().begin(), list, std::next(read), std::next(store));
    list.splice(load, list, cmp, std::next(read));
    list.erase(load, std::next(test));
    branch->set_cond(tail->host_cond);
  }
  // ResolveJumps has exposed all direct entries that could bypass the mask or MOV.
  ReuseMaskedAddresses(builder_.ir());
  FuseByteProducts();
  CheckTagsAtEntry();
}

// SMULL/UMULL on bytes followed by SADDLP/UADDLP on words.
// PMADDWD sees sign- or zero-extended bytes, so neither its products nor
// their sums overflow. In particular, two unsigned 255*255 products give
// 130050, not a pair of sign-extended truncated products.
void HeavyOptimizerFrontend::FuseByteProducts() {
  if (byte_products_.empty() || half_sums_.empty()) {
    return;
  }
  auto* ir = builder_.ir();
  // Stop at any possible observer outside the recognized context accesses.
  auto barrier = [](const MachineInsn* op) {
    if (op->has_side_effects() || op->opcode() == kMachineOpCallImm) return true;
    for (int i = 0; i < op->NumRegOperands(); ++i) {
      if (op->RegAt(i) == x86_64::kMachineRegRBP) return true;
    }
    return false;
  };
  for (auto* bb : ir->bb_list()) {
    auto& ops = bb->insn_list();
    // Adjacent products often share the same multiplier. Its widened temporary
    // is read-only. Redirect the second input before rewriting any products,
    // leaving the unused load, shift and extension to dead-code elimination.
    for (auto put = ops.begin(); put != ops.end(); ++put) {
      if ((*put)->opcode() != kMachineOpMovdqaMemBaseDispXReg || put == ops.begin()) continue;
      const auto cur = byte_products_.find(*put);
      if (cur == byte_products_.end()) continue;
      auto mul = std::prev(put);
      if (*mul != cur->second.other) continue;
      const int32_t slot = cur->second.multiplier;
      auto it = mul;
      for (int n = 0; n < 32 && it != ops.begin(); ++n) {
        auto* op = *--it;
        if (ir->IsCPUStateGet(op)) continue;
        if (!ir->IsCPUStatePut(op)) {
          if (barrier(op)) break;
          continue;
        }
        const int32_t off = x86_64::AsMachineInsnX86_64(op)->disp();
        if (off < slot + 16 && slot < off + 16) break;
        const auto prev = byte_products_.find(op);
        if (prev != byte_products_.end() && prev->second.multiplier == slot &&
            prev->second.is_signed == cur->second.is_signed &&
            prev->second.upper == cur->second.upper && it != ops.begin() &&
            *std::prev(it) == prev->second.other) {
          (*mul)->SetRegAt(1, prev->second.other->RegAt(1));
          break;
        }
      }
    }

    // Eliminate a separate product only when the next access overwrites
    // the entire product. A use, partial write, fault or block exit keeps it.
    auto overwritten = [&](MachineInsnList::iterator it, int32_t slot) {
      for (int n = 0; n < 48 && it != ops.end(); ++n, ++it) {
        auto* op = *it;
        if (ir->IsCPUStateGet(op) || ir->IsCPUStatePut(op)) {
          const int32_t off = x86_64::AsMachineInsnX86_64(op)->disp();
          if (off < slot + 16 && slot < off + 16) {
            return off == slot && op->opcode() == kMachineOpMovdqaMemBaseDispXReg;
          }
        } else if (barrier(op)) {
          return false;
        }
      }
      return false;
    };
    for (auto get = ops.begin(); get != ops.end();) {
      const auto sum = half_sums_.find(*get);
      if (sum == half_sums_.end()) {
        ++get;
        continue;
      }
      // The lowering of this one instruction has no internal branches.
      auto last = get;
      while (last != ops.end() && *last != sum->second.other) {
        ++last;
      }
      if (last == ops.end()) {
        break;
      }
      const int32_t slot = x86_64::AsMachineInsnX86_64(*get)->disp();
      auto after = std::next(last);
      const int32_t dst = x86_64::AsMachineInsnX86_64(*last)->disp();
      // Do not move the sum across an observer of the intermediate value,
      // a fault, a helper, or a control-flow boundary. Limit compile time
      // for a reduction with no matching multiply.
      auto cursor = get;
      for (int n = 0; n < 96 && cursor != ops.begin(); ++n) {
        auto* op = *--cursor;
        if (ir->IsCPUStateGet(op) || ir->IsCPUStatePut(op)) {
          const int32_t off = x86_64::AsMachineInsnX86_64(op)->disp();
          if (off + 16 <= slot || off >= slot + 16) {
            continue;
          }
          const auto mul = byte_products_.find(op);
          if (off == slot && mul != byte_products_.end() &&
              mul->second.is_signed == sum->second.is_signed && cursor != ops.begin()) {
            auto product = std::prev(cursor);
            if (*product == mul->second.other && (*product)->opcode() == kMachineOpPmullwXRegXReg) {
              const auto lhs = (*product)->RegAt(0);
              const auto rhs = (*product)->RegAt(1);
              if (dst == slot) {
                // Preserve the early write for an in-place reduction.
                *product = ir->NewInsn<x86_64::PmaddwdXRegXReg, x86_64::kNoSSA>(lhs, rhs);
                ops.erase(get, after);
              } else {
                // Keep the result store at the original reduction point. Its
                // destination may still be read or written in the gap.
                if (overwritten(after, slot)) {
                  *product = ir->NewInsn<x86_64::PmaddwdXRegXReg, x86_64::kNoSSA>(lhs, rhs);
                  (*last)->SetRegAt(1, lhs);
                  ops.erase(cursor);
                } else {
                  // The product remains visible. Compute both results from the
                  // widened bytes instead of reloading and extending the words.
                  const auto result = (*last)->RegAt(1);
                  ops.insert(product, ir->NewInsn<berberis::Copy>(result, lhs, &x86_64::kXmmReg));
                  ops.insert(product,
                             ir->NewInsn<x86_64::PmaddwdXRegXReg, x86_64::kNoSSA>(result, rhs));
                }
                ops.erase(get, last);
              }
            }
          }
          break;
        }
        if (barrier(op)) {
          break;
        }
      }
      get = after;
    }
  }
}

void HeavyOptimizerFrontend::CheckTag(Register address, GuestAddr target) {
  Register flags = std::get<0>(Gen<x86_64::CmpqRegOp>(address, TagCheckLimit()));
  EmitInterpretExit(x86_64::Assembler::Condition::kAboveEqual, flags, target | kTagCheckFailed);
}

void HeavyOptimizerFrontend::CheckTagsBefore(GuestAddr target) {
  for (uint32_t regs = address_bounds_->GetChecksBefore(target); regs != 0; regs &= regs - 1) {
    const uint8_t reg = std::countr_zero(regs);
    CheckTag(reg == AddressBounds::kSp ? GetSp() : GetReg(reg), target);
  }
}

// Leaves the region at once if a register that addresses come from has a tag.
void HeavyOptimizerFrontend::CheckTagsAtEntry() {
  if (!address_bounds_ || address_bounds_->entry_regs() == 0) {
    return;
  }
  auto* ir = builder_.ir();
  auto* entry_bb = ir->bb_list().front();
  auto* cont_bb = entry_bb->out_edges().front()->dst();
  auto& insns = entry_bb->insn_list();
  insns.clear();
  Register all_bits = no_register;
  for (uint32_t regs = address_bounds_->entry_regs(); regs != 0; regs &= regs - 1) {
    const uint8_t reg = std::countr_zero(regs);
    const int32_t offset =
        reg == AddressBounds::kSp ? GetThreadStateSpOffset() : GetThreadStateRegOffset(reg);
    Register value = AllocTempReg();
    insns.push_back(
        ir->NewInsn<x86_64::MovqRegOp>(value, {.base = x86_64::kMachineRegRBP, .disp = offset}));
    if (all_bits == no_register) {
      all_bits = value;
    } else {
      insns.push_back(
          ir->NewInsn<x86_64::OrqRegReg, x86_64::kNoSSA>(all_bits, value, GetFlagsRegister()));
    }
  }
  insns.push_back(ir->NewInsn<x86_64::CmpqRegOp>(all_bits, TagCheckLimit(), GetFlagsRegister()));
  auto* exit_bb = ir->NewBasicBlock();
  exit_bb->MarkAsCold();
  insns.push_back(ir->NewInsn<CondBranch>(
      x86_64::Assembler::Condition::kAboveEqual, exit_bb, cont_bb, GetFlagsRegister()));
  ir->AddEdge(entry_bb, exit_bb);

  builder_.StartBasicBlock(exit_bb);
  builder_.Gen<Jump>(start_pc_ | kTagCheckFailed, Jump::Kind::kInterpret);
}

// ---------------------------------------------------------------------------
// Decoder-callback handlers and large emit-helpers (moved out of frontend.h
// to match the upstream riscv64 h/cc split; definitions kept in header
// declaration order).
// ---------------------------------------------------------------------------

// ADD/SUB (immediate), including the flag-setting SUBS/ADDS/CMP/CMN forms.
// When set_flags is true the op always emits (even imm==0) so host EFLAGS are
// valid, then EmitMaterializeNZCV packs NZCV into cpu.flags exactly as
// lite_translator.h::EmitStoreArmNZCV. CMP/CMN to XZR (rd==31) discard the
// result in the SemanticsPlayer (SetRegOrIgnore). Mirrors
// lite_translator.h::AddSubImm: a 32-bit op uses the l-suffix insns (which
// zero-extend the upper 32 bits, matching ARM64 W-register write semantics).
Register HeavyOptimizerFrontend::AddSubImm(bool is_sub, bool set_flags, bool is_64bit, Register src, uint32_t imm) {
  // A prior callback for this guest instruction may have already bailed (e.g.
  // post-index Load() bails before this AddImm-equivalent runs); emit nothing.
  if (!success()) {
    return AllocTempReg();
  }
  // The ARM imm12 fits in int32 and x86 add/sub-immediate take int32.
  if (is_64bit) {
    Register res = Copy(src);
    // When setting flags, always emit the op (even imm==0) so EFLAGS are valid.
    if (set_flags || imm != 0) {
      if (is_sub) {
        auto [r, flags] = GenInPlace<x86_64::SubqRegImm>(res, static_cast<int32_t>(imm));
        res = r;
        if (set_flags) {
          EmitMaterializeNZCV(flags, /*is_sub=*/true);
        }
      } else {
        auto [r, flags] = GenInPlace<x86_64::AddqRegImm>(res, static_cast<int32_t>(imm));
        res = r;
        if (set_flags) {
          EmitMaterializeNZCV(flags, /*is_sub=*/false);
        }
      }
    }
    return res;
  }
  // 32-bit: the 32-bit op zero-extends its result (ARM64 W-write semantics), so
  // only a plain move has to do it itself.
  if (!set_flags && imm == 0) {
    return std::get<0>(Gen<x86_64::MovlRegReg>(src));
  }
  auto [res, flags] =
      is_sub ? GenInPlace<x86_64::SublRegImm>(CopyForWrite32(src), static_cast<int32_t>(imm))
             : GenInPlace<x86_64::AddlRegImm>(CopyForWrite32(src), static_cast<int32_t>(imm));
  if (set_flags) {
    EmitMaterializeNZCV(flags, is_sub);
  }
  return res;
}

Register HeavyOptimizerFrontend::UnsignedMinMaxImm(bool is_64bit,
                                                   bool is_min,
                                                   Register src,
                                                   uint8_t imm) {
  if (!success()) return AllocTempReg();
  using Condition = x86_64::Assembler::Condition;
  Register result = GetImm(imm);
  Register flags = is_64bit ? std::get<0>(Gen<x86_64::CmpqRegImm>(src, int32_t{imm}))
                            : std::get<0>(Gen<x86_64::CmplRegImm>(src, int32_t{imm}));
  GenRaw<x86_64::CmovqRegReg>(is_min ? Condition::kBelow : Condition::kAbove, result, src, flags);
  return is_64bit ? result : std::get<0>(Gen<x86_64::MovlRegReg>(result));
}

Register HeavyOptimizerFrontend::AddSubImmTags(bool is_sub, Register src, uint8_t uimm6, uint8_t uimm4) {
  UndefinedReturningReg();
  UNUSED_ARGS(is_sub, src, uimm6, uimm4);
  return AllocTempReg();
}

// AND/ORR/EOR (immediate, decoded 64-bit bitmask), including ANDS/TST. x86 AND
// clears CF and OF, so ANDS materializes ARM64 NZCV with C=0 and V=0 (is_sub
// false, no borrow XOR). x86 logical-immediate forms only take a 32-bit
// immediate, but the bitmask
// immediate needs the full 64 bits, so materialize it into a register and use
// the reg-reg forms (mirrors lite_translator.h::LogicalImm).
Register HeavyOptimizerFrontend::LogicalImm(Decoder::LogicalImmOpcode opcode, bool is_64bit, Register src, uint64_t imm) {
  if (!success()) {
    return AllocTempReg();
  }
  Register imm_reg = GetImm(imm);
  if (is_64bit) {
    Register res = Copy(src);
    switch (opcode) {
      case Decoder::LogicalImmOpcode::kAnd:
        return std::get<0>(GenInPlace<x86_64::AndqRegReg>(res, imm_reg));
      case Decoder::LogicalImmOpcode::kAnds: {
        // ANDS/TST: x86 AND clears CF and OF, so ARM64 C=0 and V=0 naturally.
        auto [r, flags] = GenInPlace<x86_64::AndqRegReg>(res, imm_reg);
        EmitMaterializeNZCV(flags, /*is_sub=*/false);
        return r;
      }
      case Decoder::LogicalImmOpcode::kOrr:
        return std::get<0>(GenInPlace<x86_64::OrqRegReg>(res, imm_reg));
      case Decoder::LogicalImmOpcode::kEor:
        return std::get<0>(GenInPlace<x86_64::XorqRegReg>(res, imm_reg));
      default:
        UndefinedReturningReg();
        return AllocTempReg();
    }
  }
  // 32-bit op: the l-suffix form zero-extends the result to 64 bits.
  Register res = CopyForWrite32(src);
  switch (opcode) {
    case Decoder::LogicalImmOpcode::kAnd:
      return std::get<0>(GenInPlace<x86_64::AndlRegReg>(res, imm_reg));
    case Decoder::LogicalImmOpcode::kAnds: {
      auto [r, flags] = GenInPlace<x86_64::AndlRegReg>(res, imm_reg);
      EmitMaterializeNZCV(flags, /*is_sub=*/false);
      return r;
    }
    case Decoder::LogicalImmOpcode::kOrr:
      return std::get<0>(GenInPlace<x86_64::OrlRegReg>(res, imm_reg));
    case Decoder::LogicalImmOpcode::kEor:
      return std::get<0>(GenInPlace<x86_64::XorlRegReg>(res, imm_reg));
    default:
      UndefinedReturningReg();
      return AllocTempReg();
  }
}

// MOVZ / MOVN: result is compile-time known.
Register HeavyOptimizerFrontend::MoveWide(Decoder::MoveWideOpcode opcode, bool is_64bit, uint16_t imm16, uint8_t shift) {
  uint64_t value = static_cast<uint64_t>(imm16) << shift;
  if (opcode == Decoder::MoveWideOpcode::kMovn) {
    value = ~value;
  }
  if (!is_64bit) {
    value &= 0xFFFFFFFFULL;
  }
  return std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(value)));
}

// MOVK: keep other bits of `current`, overwrite the 16-bit window at `shift`.
// x86_64 AND/OR-immediate forms only accept a 32-bit sign-extended immediate,
// but ~mask / value can need a full 64-bit immediate (shift up to 48), so
// materialize each constant into a register and use the reg-reg forms,
// mirroring the lite translator.
Register HeavyOptimizerFrontend::MoveWideKeep(Register current, uint16_t imm16, uint8_t shift, bool is_64bit) {
  uint64_t mask = static_cast<uint64_t>(0xFFFF) << shift;
  uint64_t value = static_cast<uint64_t>(imm16) << shift;
  // res = current & ~mask
  Register not_mask = std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(~mask)));
  Register res = std::get<0>(Gen<x86_64::AndqRegReg>(current, not_mask));
  // res = res | value
  Register value_reg = std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(value)));
  res = std::get<0>(GenInPlace<x86_64::OrqRegReg>(res, value_reg));
  if (!is_64bit) {
    // Zero-extend 32->64 (a 32-bit mov clears the upper 32 bits).
    res = std::get<0>(GenInPlace<x86_64::MovlRegReg>(res));
  }
  return res;
}

// ADR / ADRP: the target is a pure function of the (translation-time-constant)
// guest PC and the decoded offset, so materialize it as an immediate. ADRP
// page-aligns the PC first. Mirrors lite_translator.h::PcRelAddr.
Register HeavyOptimizerFrontend::PcRelAddr(bool is_adrp, int64_t offset) {
  if (!success()) {
    return AllocTempReg();
  }
  GuestAddr pc = GetInsnAddr();
  GuestAddr target = is_adrp ? ((pc & ~static_cast<GuestAddr>(0xFFF)) + offset) : (pc + offset);
  return GetImm(static_cast<uint64_t>(target));
}

// LDR/LDRSW (literal): load from [insn_addr + offset]. The address is constant
// at translation time, so materialize it with GetImm and reuse Load() (which
// applies TBI, emits the size-appropriate movzx/movsx, and sets the recovery
// point). Mirrors lite_translator.h::LoadLiteral.
Register HeavyOptimizerFrontend::LoadLiteral(Decoder::LoadStoreSize size, bool is_signed, int64_t offset) {
  if (!success()) {
    return AllocTempReg();
  }
  GuestAddr target = GetInsnAddr() + offset;
  Register addr = GetImm(target);
  bool is_64bit_target = (size == Decoder::LoadStoreSize::k64bit) || is_signed;
  return Load(size, is_signed, is_64bit_target, addr, 0);
}

// SBFM/UBFM/BFM (bitfield move). Mirrors lite_translator.h::Bitfield. The
// 32-bit paths use l-suffix shifts/and (which zero-extend the upper 32 bits,
// matching ARM64 W-register write semantics).
Register HeavyOptimizerFrontend::Bitfield(Decoder::BitfieldOpcode opcode,
                                          bool is_64bit,
                                          Register dst_val,
                                          Register src,
                                          uint8_t immr,
                                          uint8_t imms) {
  if (!success()) {
    return AllocTempReg();
  }
  unsigned reg_size = is_64bit ? 64 : 32;

  if (opcode == Decoder::BitfieldOpcode::kUbfm) {
    // LSR: UBFM Rd, Rn, #shift, #(regsize-1).
    if (imms == reg_size - 1) {
      if (is_64bit) {
        Register res = Copy(src);
        if (immr != 0) {
          res = std::get<0>(GenInPlace<x86_64::ShrqRegImm>(res, static_cast<int8_t>(immr)));
        }
        return res;
      }
      if (immr == 0) {
        return std::get<0>(Gen<x86_64::MovlRegReg>(src));
      }
      return std::get<0>(
          GenInPlace<x86_64::ShrlRegImm>(CopyForWrite32(src), static_cast<int8_t>(immr)));
    }
    // LSL: UBFM Rd, Rn, #(regsize-shift), #(regsize-1-shift).
    if (imms + 1 == immr && imms < reg_size - 1) {
      uint8_t shift = reg_size - immr;
      if (is_64bit) {
        Register res = Copy(src);
        return std::get<0>(GenInPlace<x86_64::ShlqRegImm>(res, static_cast<int8_t>(shift)));
      }
      Register res = CopyForWrite32(src);
      return std::get<0>(GenInPlace<x86_64::ShllRegImm>(res, static_cast<int8_t>(shift)));
    }
    // UXTB: UBFM Wd, Wn, #0, #7.
    if (!is_64bit && immr == 0 && imms == 7) {
      return std::get<0>(Gen<x86_64::MovzxblRegReg>(src));
    }
    // UXTH: UBFM Wd, Wn, #0, #15.
    if (!is_64bit && immr == 0 && imms == 15) {
      return std::get<0>(Gen<x86_64::MovzxwlRegReg>(src));
    }
    // General UBFM (UBFX extract; UBFIZ insert).
    if (imms >= immr) {
      // UBFX-like: extract bits[imms:immr] of src to low bits of dst.
      unsigned width = imms - immr + 1;
      uint64_t mask = (width >= 64) ? ~uint64_t{0} : ((uint64_t{1} << width) - 1);
      if (is_64bit) {
        Register res = Copy(src);
        if (immr != 0) {
          res = std::get<0>(GenInPlace<x86_64::ShrqRegImm>(res, static_cast<int8_t>(immr)));
        }
        if (width == 32) {
          return std::get<0>(Gen<x86_64::MovlRegReg>(res));
        }
        if (width < 64) {
          Register mask_reg = GetImm(mask);
          res = std::get<0>(GenInPlace<x86_64::AndqRegReg>(res, mask_reg));
        }
        return res;
      }
      // Shorter than 32 bits, the whole word being a plain move or LSR above:
      // the AND below writes the register.
      Register res = CopyForWrite32(src);
      if (immr != 0) {
        res = std::get<0>(GenInPlace<x86_64::ShrlRegImm>(res, static_cast<int8_t>(immr)));
      }
      if (width < 32) {
        res = std::get<0>(
            GenInPlace<x86_64::AndlRegImm>(res, static_cast<int32_t>(mask & 0xFFFFFFFFULL)));
      }
      return res;
    }
    // UBFIZ-like: extract low (imms+1) bits of src, shift left by (reg_size-immr).
    unsigned width = imms + 1;
    unsigned pos = reg_size - immr;
    uint64_t mask = (width >= 64) ? ~uint64_t{0} : ((uint64_t{1} << width) - 1);
    if (is_64bit) {
      Register res = width == 32 ? std::get<0>(Gen<x86_64::MovlRegReg>(src)) : Copy(src);
      if (width < 64 && width != 32) {
        Register mask_reg = GetImm(mask);
        res = std::get<0>(GenInPlace<x86_64::AndqRegReg>(res, mask_reg));
      }
      if (pos != 0) {
        res = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(res, static_cast<int8_t>(pos)));
      }
      return res;
    }
    Register res = std::get<0>(Gen<x86_64::MovlRegReg>(src));
    if (width < 32) {
      res = std::get<0>(
          GenInPlace<x86_64::AndlRegImm>(res, static_cast<int32_t>(mask & 0xFFFFFFFFULL)));
    }
    if (pos != 0) {
      res = std::get<0>(GenInPlace<x86_64::ShllRegImm>(res, static_cast<int8_t>(pos)));
    }
    return res;
  }

  if (opcode == Decoder::BitfieldOpcode::kSbfm) {
    // ASR: SBFM Rd, Rn, #shift, #(regsize-1).
    if (imms == reg_size - 1) {
      if (is_64bit) {
        Register res = Copy(src);
        if (immr != 0) {
          res = std::get<0>(GenInPlace<x86_64::SarqRegImm>(res, static_cast<int8_t>(immr)));
        }
        return res;
      }
      // 32-bit ASR: Sarl writes the low 32 and zero-extends to 64, matching
      // ARM64 W-write semantics. Do NOT sign-extend further.
      if (immr == 0) {
        return std::get<0>(Gen<x86_64::MovlRegReg>(src));
      }
      return std::get<0>(
          GenInPlace<x86_64::SarlRegImm>(CopyForWrite32(src), static_cast<int8_t>(immr)));
    }
    // SXTB: SBFM Xd/Wd, Wn, #0, #7.
    if (immr == 0 && imms == 7) {
      if (is_64bit) {
        return std::get<0>(Gen<x86_64::MovsxbqRegReg>(src));
      }
      return std::get<0>(Gen<x86_64::MovsxblRegReg>(src));
    }
    // SXTH: SBFM Xd/Wd, Wn, #0, #15.
    if (immr == 0 && imms == 15) {
      if (is_64bit) {
        return std::get<0>(Gen<x86_64::MovsxwqRegReg>(src));
      }
      return std::get<0>(Gen<x86_64::MovsxwlRegReg>(src));
    }
    // SXTW: SBFM Xd, Wn, #0, #31.
    if (is_64bit && immr == 0 && imms == 31) {
      return std::get<0>(Gen<x86_64::MovsxlqRegReg>(src));
    }
    // General SBFX (imms >= immr): sign-extend the field src[imms:immr] down to
    // bit 0. Two shifts: LSL by (reg_size-1-imms) lands bit imms at the MSB,
    // then ASR by (reg_size-1-imms+immr) shifts the field back to bit 0 while
    // sign-extending from the field's top bit. For 32-bit the Sar writes the
    // low 32 and zero-extends to 64, matching ARM64 W-write semantics. The
    // imms < immr case (SBFIZ) is handled separately below.
    if (imms >= immr) {
      const uint8_t left = static_cast<uint8_t>(reg_size - 1 - imms);
      const uint8_t right = static_cast<uint8_t>(left + immr);
      if (is_64bit) {
        Register res = Copy(src);
        if (left != 0) {
          res = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(res, static_cast<int8_t>(left)));
        }
        if (right != 0) {
          res = std::get<0>(GenInPlace<x86_64::SarqRegImm>(res, static_cast<int8_t>(right)));
        }
        return res;
      }
      Register res = std::get<0>(Gen<x86_64::MovlRegReg>(src));
      if (left != 0) {
        res = std::get<0>(GenInPlace<x86_64::ShllRegImm>(res, static_cast<int8_t>(left)));
      }
      if (right != 0) {
        res = std::get<0>(GenInPlace<x86_64::SarlRegImm>(res, static_cast<int8_t>(right)));
      }
      return res;
    }
    // SBFIZ (imms < immr): sign-extend the low (imms+1) bits of src, then shift
    // left by lsb = reg_size - immr. Two shifts mirror the general-SBFX idiom:
    // LSL by (reg_size-1-imms) lands the field's top bit at the MSB, then ASR
    // by (immr-1-imms) sign-extends and lands bit 0 at position lsb. Since
    // imms < immr, right = immr-1-imms >= 0. For 32-bit the Sar writes the low
    // 32 and zero-extends to 64 (ARM64 W-write semantics).
    const uint8_t sbfiz_left = static_cast<uint8_t>(reg_size - 1 - imms);
    const uint8_t sbfiz_right = static_cast<uint8_t>(immr - 1 - imms);
    if (is_64bit) {
      Register res = Copy(src);
      if (sbfiz_left != 0) {
        res = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(res, static_cast<int8_t>(sbfiz_left)));
      }
      if (sbfiz_right != 0) {
        res = std::get<0>(GenInPlace<x86_64::SarqRegImm>(res, static_cast<int8_t>(sbfiz_right)));
      }
      return res;
    }
    Register res = std::get<0>(Gen<x86_64::MovlRegReg>(src));
    if (sbfiz_left != 0) {
      res = std::get<0>(GenInPlace<x86_64::ShllRegImm>(res, static_cast<int8_t>(sbfiz_left)));
    }
    if (sbfiz_right != 0) {
      res = std::get<0>(GenInPlace<x86_64::SarlRegImm>(res, static_cast<int8_t>(sbfiz_right)));
    }
    return res;
  }

  // General BFM (BFI / BFXIL / BFC).
  //   result = (dst_val & ~mask) | (shifted_src & mask)
  if (opcode == Decoder::BitfieldOpcode::kBfm) {
    uint64_t mask;
    Register res;
    if (imms >= immr) {
      // BFXIL: extract width = imms-immr+1 bits, deposit at bit 0.
      unsigned width = imms - immr + 1;
      mask = (width >= 64) ? ~uint64_t{0} : ((uint64_t{1} << width) - 1);
      if (is_64bit) {
        res = Copy(src);
        if (immr != 0) {
          res = std::get<0>(GenInPlace<x86_64::ShrqRegImm>(res, static_cast<int8_t>(immr)));
        }
        Register mask_reg = GetImm(mask);
        res = std::get<0>(GenInPlace<x86_64::AndqRegReg>(res, mask_reg));
      } else {
        res = std::get<0>(Gen<x86_64::MovlRegReg>(src));
        if (immr != 0) {
          res = std::get<0>(GenInPlace<x86_64::ShrlRegImm>(res, static_cast<int8_t>(immr)));
        }
        res = std::get<0>(
            GenInPlace<x86_64::AndlRegImm>(res, static_cast<int32_t>(mask & 0xFFFFFFFFULL)));
      }
    } else {
      // BFI / BFC: extract low width = imms+1 bits, deposit at pos.
      unsigned width = imms + 1;
      unsigned pos = reg_size - immr;
      uint64_t field_mask = (width >= 64) ? ~uint64_t{0} : ((uint64_t{1} << width) - 1);
      mask = (pos >= 64) ? 0 : (field_mask << pos);
      if (is_64bit) {
        res = Copy(src);
        Register fmask_reg = GetImm(field_mask);
        res = std::get<0>(GenInPlace<x86_64::AndqRegReg>(res, fmask_reg));
        if (pos != 0) {
          res = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(res, static_cast<int8_t>(pos)));
        }
      } else {
        res = std::get<0>(Gen<x86_64::MovlRegReg>(src));
        res = std::get<0>(
            GenInPlace<x86_64::AndlRegImm>(res, static_cast<int32_t>(field_mask & 0xFFFFFFFFULL)));
        if (pos != 0) {
          res = std::get<0>(GenInPlace<x86_64::ShllRegImm>(res, static_cast<int8_t>(pos)));
        }
      }
    }
    // Merge: res = res | (dst_val & ~mask). Copy dst_val into a fresh temp.
    if (is_64bit) {
      Register keep = Copy(dst_val);
      Register notmask_reg = GetImm(~mask);
      keep = std::get<0>(GenInPlace<x86_64::AndqRegReg>(keep, notmask_reg));
      return std::get<0>(GenInPlace<x86_64::OrqRegReg>(res, keep));
    }
    Register keep = std::get<0>(Gen<x86_64::MovlRegReg>(dst_val));
    keep = std::get<0>(
        GenInPlace<x86_64::AndlRegImm>(keep, static_cast<int32_t>((~mask) & 0xFFFFFFFFULL)));
    return std::get<0>(GenInPlace<x86_64::OrlRegReg>(res, keep));
  }

  UndefinedReturningReg();
  return AllocTempReg();
}

// Integer load with a base+imm offset. Mirrors lite_translator.h::Load: ApplyTbi
// sees to the top byte of the address (ARM64 TBI), then a size/sign-appropriate
// host load reads from {base, offset}. A <32-bit unsigned load zero-extends to
// 32 (a 32-bit dest reg clears the upper 32); a signed load sign-extends to 32 or
// 64 per is_64bit_target; a 32-bit unsigned load zero-extends to 64 (Movl), and
// LDRSW (signed 32->64) uses Movsxlq. GenRecoveryBlockForLastInsn() exits the
// region if the host access faults, so the guest signal is delivered.
Register HeavyOptimizerFrontend::Load(Decoder::LoadStoreSize size,
                                      bool is_signed,
                                      bool is_64bit_target,
                                      Register base,
                                      int32_t offset) {
  if (!success()) {
    return AllocTempReg();
  }
  return LoadFrom(size, is_signed, is_64bit_target, {.base = ApplyTbi(base), .disp = offset});
}

Register HeavyOptimizerFrontend::LoadFrom(Decoder::LoadStoreSize size,
                                          bool is_signed,
                                          bool is_64bit_target,
                                          const x86_64::MemoryOperand& mem) {
  Register res;
  switch (size) {
    case Decoder::LoadStoreSize::k64bit:
      res = std::get<0>(Gen<x86_64::MovqRegOp>(mem));
      break;
    case Decoder::LoadStoreSize::k32bit:
      if (is_signed && is_64bit_target) {
        // LDRSW: 32 -> sign-extend to 64.
        res = std::get<0>(Gen<x86_64::MovsxlqRegOp>(mem));
      } else {
        // 32-bit unsigned: zero-extends to 64.
        res = std::get<0>(Gen<x86_64::MovlRegOp>(mem));
      }
      break;
    case Decoder::LoadStoreSize::k16bit:
      if (is_signed) {
        if (is_64bit_target) {
          res = std::get<0>(Gen<x86_64::MovsxwqRegOp>(mem));
        } else {
          res = std::get<0>(Gen<x86_64::MovsxwlRegOp>(mem));
        }
      } else {
        res = std::get<0>(Gen<x86_64::MovzxwlRegOp>(mem));
      }
      break;
    case Decoder::LoadStoreSize::k8bit:
      if (is_signed) {
        if (is_64bit_target) {
          res = std::get<0>(Gen<x86_64::MovsxbqRegOp>(mem));
        } else {
          res = std::get<0>(Gen<x86_64::MovsxblRegOp>(mem));
        }
      } else {
        res = std::get<0>(Gen<x86_64::MovzxblRegOp>(mem));
      }
      break;
    default:
      UndefinedReturningReg();
      return AllocTempReg();
  }
  GenRecoveryBlockForLastInsn();
  return res;
}

// Integer store of the low `size` bytes of `data` to {ApplyTbi(base), offset}.
// Mirrors lite_translator.h::Store. GenRecoveryBlockForLastInsn() exits the
// region on a host fault so the guest signal handler runs.
void HeavyOptimizerFrontend::Store(Decoder::LoadStoreSize size, Register base, int32_t offset, Register data) {
  if (!success()) {
    return;
  }
  StoreTo(size, {.base = ApplyTbi(base), .disp = offset}, data);
}

void HeavyOptimizerFrontend::StoreTo(Decoder::LoadStoreSize size,
                                     const x86_64::MemoryOperand& mem,
                                     Register data) {
  switch (size) {
    case Decoder::LoadStoreSize::k64bit:
      Gen<x86_64::MovqOpReg>(mem, data);
      break;
    case Decoder::LoadStoreSize::k32bit:
      Gen<x86_64::MovlOpReg>(mem, data);
      break;
    case Decoder::LoadStoreSize::k16bit:
      Gen<x86_64::MovwOpReg>(mem, data);
      break;
    case Decoder::LoadStoreSize::k8bit:
      Gen<x86_64::MovbOpReg>(mem, data);
      break;
    default:
      UndefinedReturningVoid();
      return;
  }
  GenRecoveryBlockForLastInsn();
}

// Plain 64-bit add of an immediate (used for address computation). Always
// non-flag-setting. Mirrors lite_translator.h::AddImm.
Register HeavyOptimizerFrontend::AddImm(Register base, int32_t offset) {
  // A prior callback (e.g. a post-index Load) may have already bailed; emit
  // nothing so we don't append IR after the region-exit terminator.
  if (!success()) {
    return AllocTempReg();
  }
  Register res = Copy(base);
  if (offset != 0) {
    res = std::get<0>(GenInPlace<x86_64::AddqRegImm>(res, offset));
  }
  return res;
}

// LDP/LDPSW: load two adjacent sized elements at {base, offset} and
// {base, offset + scale}.
// The SemanticsPlayer passes rt1/rt2 as register NUMBERS and applies any
// pre/post-index base writeback itself; this method commits the two loaded
// values to the destination registers. Mirrors lite_translator.h::LoadPair:
// both halves are loaded into temps FIRST, then committed via SetReg, so when
// a destination aliases the base register (e.g. `ldp x0, x8, [x0]`) the second
// load still reads from the original base. LDPSW (is_signed) sign-extends each
// 32-bit element into its 64-bit target.
void HeavyOptimizerFrontend::LoadPair(Decoder::LoadStoreSize size,
                                      Register base,
                                      int32_t offset,
                                      uint8_t rt1,
                                      uint8_t rt2,
                                      uint8_t scale,
                                      bool is_signed) {
  if (!success()) {
    return;
  }
  bool is_64bit_target = (size == Decoder::LoadStoreSize::k64bit) || is_signed;
  // Each half has its own recovery point, and neither destination changes until both loads have
  // succeeded.
  Register addr = ApplyTbi(base);
  Register val1 = LoadFrom(size, is_signed, is_64bit_target, {.base = addr, .disp = offset});
  if (!success()) {
    return;
  }
  Register val2 =
      LoadFrom(size, is_signed, is_64bit_target, {.base = addr, .disp = offset + scale});
  if (!success()) {
    return;
  }
  if (rt1 != 31) {
    SetReg(rt1, val1);
  }
  if (rt2 != 31) {
    SetReg(rt2, val2);
  }
}

// STP: store two adjacent sized elements at {base, offset} and
// {base, offset + scale}.
// The SemanticsPlayer applies any pre/post-index base writeback itself.
// Mirrors lite_translator.h::StorePair.
void HeavyOptimizerFrontend::StorePair(Decoder::LoadStoreSize size,
                                       Register base,
                                       int32_t offset,
                                       Register data1,
                                       Register data2,
                                       uint8_t scale) {
  if (!success()) {
    return;
  }
  Register addr = ApplyTbi(base);
  StoreTo(size, {.base = addr, .disp = offset}, data1);
  if (!success()) {
    return;
  }
  StoreTo(size, {.base = addr, .disp = offset + scale}, data2);
}

// LDR (register offset): address = base + extend(offset_reg) << shift_amount,
// then the same sized/sign-appropriate access + recovery as Load().
// Mirrors lite_translator.h::LoadReg. The decoder only
// emits the word-or-larger options (010=UXTW, 011=LSL/UXTX, 110=SXTW,
// 111=SXTX); any other option was already rejected as UNDEFINED.
Register HeavyOptimizerFrontend::LoadReg(Decoder::LoadStoreSize size,
                                         bool is_signed,
                                         bool is_64bit_target,
                                         Register base,
                                         Register offset_reg,
                                         uint8_t extend_type,
                                         uint8_t shift_amount) {
  if (!success()) {
    return AllocTempReg();
  }
  return LoadFrom(size,
                  is_signed,
                  is_64bit_target,
                  RegOffsetAddress(base, offset_reg, extend_type, shift_amount));
}

// STR (register offset): mirrors lite_translator.h::StoreReg (+
// ApplyOffsetExtend).
void HeavyOptimizerFrontend::StoreReg(Decoder::LoadStoreSize size,
                                      Register base,
                                      Register offset_reg,
                                      uint8_t extend_type,
                                      uint8_t shift_amount,
                                      Register data) {
  if (!success()) {
    return;
  }
  StoreTo(size, RegOffsetAddress(base, offset_reg, extend_type, shift_amount), data);
}

// SVC #imm: lowered as a region exit of kind Jump::Kind::kSyscall, which
// the backend emits through code_gen_lib's EmitSyscall, the same call
// LiteTranslator::Svc ends its region with: store the SVC's PC to
// cpu.insn_addr, call RunGuestSyscall(ThreadState*), then direct-dispatch to
// pc+4 with a pending-signals check. Unlike lite there is no MXCSR-to-FPSR
// mirror first; this tier does not accumulate FPSR at any region exit (see the
// FPSR note above FpDataProc2). The immediate is ignored, as the Linux AArch64
// kernel ignores it: the syscall number is X8.
//
// It has to be a region exit rather than a call in the middle of the region.
// RunGuestSyscall reads X8/X0-X5 from ThreadState, writes X0, and may run a
// guest signal handler that sees, and can rewrite, the whole guest context.
// ContextLivenessAnalyzer treats a block with no successors as reading every
// CPUState slot, so RemoveRedundantPut keeps every pending guest-register store
// ahead of this exit, and RemoveLoopGuestContextAccesses writes back what it
// hoisted on the loop-exit edge into this block. None of the guest-context
// passes model a CallImm as reading or writing guest state, so a call inside
// the region would get no such barrier.
//
// Bailing here instead keeps a hot region that ends in a syscall on the lite
// tier, or cuts it short at the SVC with an exit to the dispatcher.
void HeavyOptimizerFrontend::Svc(uint16_t imm) {
  UNUSED_ARGS(imm);
  if (!success()) {
    return;
  }
  builder_.Gen<Jump>(GetInsnAddr(), Jump::Kind::kSyscall);
  // Control never falls through to pc+4 inside this region: EmitSyscall
  // dispatches there itself. Like an unconditional B, the region ends here
  // unless an in-region branch targets pc+4, in which case translation
  // continues in a fresh basic block that only that branch reaches.
  is_uncond_branch_ = true;
}

void HeavyOptimizerFrontend::Brk(uint16_t imm) {
  UndefinedReturningVoid();
  UNUSED_ARGS(imm);
}

// MRS Xt, TPIDR_EL0: read the guest thread-local-storage pointer from
// ThreadState.tls. This is the read the bionic stack-canary prologue and all
// TLS accesses issue, so it appears in nearly every real function; without it
// the heavy tier bails on almost all real-app code. Other system registers
// (NZCV, the CPU-detect MIDR/ID regs, FPSR) bail to the lite tier, which
// handles them. Mirrors lite_translator.h::Mrs for the TPIDR_EL0 case.
Register HeavyOptimizerFrontend::Mrs(Decoder::SystemReg sysreg) {
  if (sysreg == Decoder::SystemReg::kTpidrEl0) {
    Register res = AllocTempReg();
    if (success()) {
      builder_.GenGet(res, static_cast<int32_t>(offsetof(ThreadState, tls)));
    }
    return res;
  }
  UndefinedReturningReg();
  UNUSED_ARGS(sysreg);
  return AllocTempReg();
}

void HeavyOptimizerFrontend::Msr(Decoder::SystemReg sysreg, Register src) {
  UndefinedReturningVoid();
  UNUSED_ARGS(sysreg, src);
}

void HeavyOptimizerFrontend::IcIvau(uint8_t rt) {
  UndefinedReturningVoid();
  UNUSED_ARGS(rt);
}

// AND/ORR/EOR/BIC/ORN/EON (shifted register), including ANDS/BICS/TST. `invert`
// selects the BIC/ORN/EON variants (src2 is bitwise-inverted before the op).
// x86 AND clears CF and OF, so ANDS materializes NZCV with C=0 and V=0.
// Mirrors lite_translator.h::LogicalShiftedReg.
Register HeavyOptimizerFrontend::LogicalShiftedReg(Decoder::LogicalShiftedRegOpcode opcode,
                                                   bool is_64bit,
                                                   bool invert,
                                                   Register src1,
                                                   Register src2,
                                                   Decoder::ShiftType shift_type,
                                                   uint8_t shift_amount) {
  if (!success()) {
    return AllocTempReg();
  }
  Register op2 = EmitShiftImm(src2, shift_type, shift_amount, is_64bit);
  if (invert) {
    // NotqReg is 64-bit only; for the 32-bit case the upper half is re-cleared
    // by the subsequent 32-bit op, so a 64-bit NOT is safe.
    op2 = std::get<0>(GenInPlace<x86_64::NotqReg>(op2));
  }
  // An operand that had to be computed is in a register of its own: the
  // operation can overwrite it instead of a copy of the other one.
  const bool is_computed = invert || shift_amount != 0;
  if (is_64bit) {
    Register res = is_computed ? op2 : Copy(src1);
    if (is_computed) {
      op2 = src1;
    }
    switch (opcode) {
      case Decoder::LogicalShiftedRegOpcode::kAnd:
        return std::get<0>(GenInPlace<x86_64::AndqRegReg>(res, op2));
      case Decoder::LogicalShiftedRegOpcode::kAnds: {
        // ANDS/BICS/TST: x86 AND clears CF and OF, so ARM64 C=0 and V=0.
        auto [r, flags] = GenInPlace<x86_64::AndqRegReg>(res, op2);
        EmitMaterializeNZCV(flags, /*is_sub=*/false);
        return r;
      }
      case Decoder::LogicalShiftedRegOpcode::kOrr:
        return std::get<0>(GenInPlace<x86_64::OrqRegReg>(res, op2));
      case Decoder::LogicalShiftedRegOpcode::kEor:
        return std::get<0>(GenInPlace<x86_64::XorqRegReg>(res, op2));
      default:
        UndefinedReturningReg();
        return AllocTempReg();
    }
  }
  Register res = is_computed ? op2 : CopyForWrite32(src1);
  if (is_computed) {
    op2 = src1;
  }
  switch (opcode) {
    case Decoder::LogicalShiftedRegOpcode::kAnd:
      return std::get<0>(GenInPlace<x86_64::AndlRegReg>(res, op2));
    case Decoder::LogicalShiftedRegOpcode::kAnds: {
      auto [r, flags] = GenInPlace<x86_64::AndlRegReg>(res, op2);
      EmitMaterializeNZCV(flags, /*is_sub=*/false);
      return r;
    }
    case Decoder::LogicalShiftedRegOpcode::kOrr:
      return std::get<0>(GenInPlace<x86_64::OrlRegReg>(res, op2));
    case Decoder::LogicalShiftedRegOpcode::kEor:
      return std::get<0>(GenInPlace<x86_64::XorlRegReg>(res, op2));
    default:
      UndefinedReturningReg();
      return AllocTempReg();
  }
}

// ADD/SUB (shifted register), including the flag-setting ADDS/SUBS/CMP/CMN
// forms (NZCV materialized via EmitMaterializeNZCV). ROR is not a valid shift
// for add/sub and bails. Mirrors lite_translator.h::AddSubShiftedReg.
Register HeavyOptimizerFrontend::AddSubShiftedReg(bool is_sub,
                                                  bool set_flags,
                                                  bool is_64bit,
                                                  Register src1,
                                                  Register src2,
                                                  Decoder::ShiftType shift_type,
                                                  uint8_t shift_amount) {
  if (!success()) {
    return AllocTempReg();
  }
  // Validate first; emit nothing on bail. ROR is not a valid shift for ADD/SUB.
  if (shift_type == Decoder::ShiftType::kRor) {
    UndefinedReturningReg();
    return AllocTempReg();
  }
  if (!is_sub && !set_flags && is_64bit && shift_type == Decoder::ShiftType::kLsl &&
      shift_amount >= 1 && shift_amount <= 3) {
    return EmitLeaBaseIndex(src1, src2, shift_amount);
  }
  Register op2 = EmitShiftImm(src2, shift_type, shift_amount, is_64bit);
  if (!is_sub && shift_amount != 0) {
    // The shifted operand is a register of its own: add to it.
    std::swap(src1, op2);
    auto [r, flags] = is_64bit ? GenInPlace<x86_64::AddqRegReg>(src1, op2)
                               : GenInPlace<x86_64::AddlRegReg>(src1, op2);
    if (set_flags) {
      EmitMaterializeNZCV(flags, /*is_sub=*/false);
    }
    return r;
  }
  if (is_64bit) {
    Register res = Copy(src1);
    if (is_sub) {
      auto [r, flags] = GenInPlace<x86_64::SubqRegReg>(res, op2);
      if (set_flags) {
        EmitMaterializeNZCV(flags, /*is_sub=*/true);
      }
      return r;
    }
    auto [r, flags] = GenInPlace<x86_64::AddqRegReg>(res, op2);
    if (set_flags) {
      EmitMaterializeNZCV(flags, /*is_sub=*/false);
    }
    return r;
  }
  Register res = CopyForWrite32(src1);
  if (is_sub) {
    auto [r, flags] = GenInPlace<x86_64::SublRegReg>(res, op2);
    if (set_flags) {
      EmitMaterializeNZCV(flags, /*is_sub=*/true);
    }
    return r;
  }
  auto [r, flags] = GenInPlace<x86_64::AddlRegReg>(res, op2);
  if (set_flags) {
    EmitMaterializeNZCV(flags, /*is_sub=*/false);
  }
  return r;
}

// ADD/SUB (extended register), including the flag-setting ADDS/SUBS/CMP/CMN
// forms (NZCV materialized via EmitMaterializeNZCV). Mirrors
// lite_translator.h::AddSubExtendedReg.
Register HeavyOptimizerFrontend::AddSubExtendedReg(bool is_sub,
                                                   bool set_flags,
                                                   bool is_64bit,
                                                   Register src1,
                                                   Register src2,
                                                   uint8_t extend_type,
                                                   uint8_t shift_amount) {
  if (!success()) {
    return AllocTempReg();
  }
  // Validate first; emit nothing on bail.
  if (shift_amount > 4 || extend_type > 0b111) {
    UndefinedReturningReg();
    return AllocTempReg();
  }

  // Apply extension to src2.
  // extend_type: 000=UXTB 001=UXTH 010=UXTW 011=UXTX 100=SXTB 101=SXTH
  //              110=SXTW 111=SXTX.
  Register ext;
  switch (extend_type) {
    case 0b000:  // UXTB
      ext = std::get<0>(Gen<x86_64::MovzxblRegReg>(src2));
      break;
    case 0b001:  // UXTH
      ext = std::get<0>(Gen<x86_64::MovzxwlRegReg>(src2));
      break;
    case 0b010:  // UXTW: 32-bit mov zero-extends to 64.
      ext = std::get<0>(Gen<x86_64::MovlRegReg>(src2));
      break;
    case 0b011:  // UXTX: no extension.
      ext = Copy(src2);
      break;
    case 0b100:  // SXTB
      if (is_64bit) {
        ext = std::get<0>(Gen<x86_64::MovsxbqRegReg>(src2));
      } else {
        ext = std::get<0>(Gen<x86_64::MovsxblRegReg>(src2));
      }
      break;
    case 0b101:  // SXTH
      if (is_64bit) {
        ext = std::get<0>(Gen<x86_64::MovsxwqRegReg>(src2));
      } else {
        ext = std::get<0>(Gen<x86_64::MovsxwlRegReg>(src2));
      }
      break;
    case 0b110:  // SXTW
      if (is_64bit) {
        ext = std::get<0>(Gen<x86_64::MovsxlqRegReg>(src2));
      } else {
        ext = std::get<0>(Gen<x86_64::MovlRegReg>(src2));
      }
      break;
    default:  // 0b111 SXTX: no extension.
      ext = Copy(src2);
      break;
  }

  if (!is_sub && !set_flags && is_64bit && shift_amount <= 3) {
    return EmitLeaBaseIndex(src1, ext, shift_amount);
  }
  // Apply shift.
  if (shift_amount > 0) {
    if (is_64bit) {
      ext = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(ext, static_cast<int8_t>(shift_amount)));
    } else {
      ext = std::get<0>(GenInPlace<x86_64::ShllRegImm>(ext, static_cast<int8_t>(shift_amount)));
    }
  }

  if (is_64bit) {
    Register res = Copy(src1);
    if (is_sub) {
      auto [r, flags] = GenInPlace<x86_64::SubqRegReg>(res, ext);
      if (set_flags) {
        EmitMaterializeNZCV(flags, /*is_sub=*/true);
      }
      return r;
    }
    auto [r, flags] = GenInPlace<x86_64::AddqRegReg>(res, ext);
    if (set_flags) {
      EmitMaterializeNZCV(flags, /*is_sub=*/false);
    }
    return r;
  }
  Register res = CopyForWrite32(src1);
  if (is_sub) {
    auto [r, flags] = GenInPlace<x86_64::SublRegReg>(res, ext);
    if (set_flags) {
      EmitMaterializeNZCV(flags, /*is_sub=*/true);
    }
    return r;
  }
  auto [r, flags] = GenInPlace<x86_64::AddlRegReg>(res, ext);
  if (set_flags) {
    EmitMaterializeNZCV(flags, /*is_sub=*/false);
  }
  return r;
}

// LSLV/LSRV/ASRV/RORV (variable shifts) and UDIV/SDIV. CRC32/PACGA still bail.
// Division routes to the .cc EmitUDiv/EmitSDiv helpers because the ARM
// divide-by-zero (Rd=0) and SDIV INT_MIN/-1 (Rd=INT_MIN) guards need basic
// blocks around the fixed-RDX:RAX x86 DIV/IDIV pseudo-op. The variable shifts
// use the BMI2 forms, which take the count in any register and mask it to the
// operand size like ARM64. Without BMI2 and for rotates they use the
// shift-by-CL forms; the backend register allocator binds the count operand to
// RCX automatically.
Register HeavyOptimizerFrontend::DataProc2Src(Decoder::DataProc2SrcOpcode opcode,
                                              bool is_64bit,
                                              Register src1,
                                              Register src2) {
  if (!success()) {
    return AllocTempReg();
  }
  if (host_platform::kHasBMI2) {
    switch (opcode) {
      case Decoder::DataProc2SrcOpcode::kLslv:
        return is_64bit ? std::get<0>(Gen<x86_64::ShlxqRegRegReg>(src1, src2))
                        : std::get<0>(Gen<x86_64::ShlxlRegRegReg>(src1, src2));
      case Decoder::DataProc2SrcOpcode::kLsrv:
        return is_64bit ? std::get<0>(Gen<x86_64::ShrxqRegRegReg>(src1, src2))
                        : std::get<0>(Gen<x86_64::ShrxlRegRegReg>(src1, src2));
      case Decoder::DataProc2SrcOpcode::kAsrv:
        return is_64bit ? std::get<0>(Gen<x86_64::SarxqRegRegReg>(src1, src2))
                        : std::get<0>(Gen<x86_64::SarxlRegRegReg>(src1, src2));
      default:
        break;
    }
  }
  switch (opcode) {
    case Decoder::DataProc2SrcOpcode::kLslv:
      if (is_64bit) {
        return std::get<0>(Gen<x86_64::ShlqRegReg>(src1, src2));
      }
      return std::get<0>(Gen<x86_64::ShllRegReg>(src1, src2));
    case Decoder::DataProc2SrcOpcode::kLsrv:
      if (is_64bit) {
        return std::get<0>(Gen<x86_64::ShrqRegReg>(src1, src2));
      }
      return std::get<0>(Gen<x86_64::ShrlRegReg>(src1, src2));
    case Decoder::DataProc2SrcOpcode::kAsrv:
      if (is_64bit) {
        return std::get<0>(Gen<x86_64::SarqRegReg>(src1, src2));
      }
      return std::get<0>(Gen<x86_64::SarlRegReg>(src1, src2));
    case Decoder::DataProc2SrcOpcode::kRorv:
      if (is_64bit) {
        return std::get<0>(Gen<x86_64::RorqRegReg>(src1, src2));
      }
      return std::get<0>(Gen<x86_64::RorlRegReg>(src1, src2));
    case Decoder::DataProc2SrcOpcode::kUdiv:
      return EmitUDiv(is_64bit, src1, src2);
    case Decoder::DataProc2SrcOpcode::kSdiv:
      return EmitSDiv(is_64bit, src1, src2);
    // CRC32C* (Castagnoli) via the host SSE4.2 CRC32 instruction, which uses
    // the same polynomial as ARM's CRC32C ops. The accumulator is Wn
    // (zero-extended) and the data is Wm (b/h/w) or Xm (x). Mirrors
    // lite_translator_integer_ctrl.inc. The IEEE CRC32* ops use a different
    // polynomial and stay on the interpreter (they fall through to the default
    // bail below). Bail to lite if the host lacks SSE4.2.
    case Decoder::DataProc2SrcOpcode::kCrc32cb:
    case Decoder::DataProc2SrcOpcode::kCrc32ch:
    case Decoder::DataProc2SrcOpcode::kCrc32cw:
    case Decoder::DataProc2SrcOpcode::kCrc32cx: {
      if (!host_platform::kHasSSE4_2) {
        UndefinedReturningReg();
        return AllocTempReg();
      }
      // Wn accumulator, zero-extended into a fresh 32-bit vreg (upper bits
      // cleared so the CRC32 result also zero-extends into Xd).
      Register acc = std::get<0>(Gen<x86_64::MovlRegReg>(src1));
      switch (opcode) {
        case Decoder::DataProc2SrcOpcode::kCrc32cb:
          return std::get<0>(GenInPlace<x86_64::Crc32cbRegReg>(acc, src2));
        case Decoder::DataProc2SrcOpcode::kCrc32ch:
          return std::get<0>(GenInPlace<x86_64::Crc32chRegReg>(acc, src2));
        case Decoder::DataProc2SrcOpcode::kCrc32cw:
          return std::get<0>(GenInPlace<x86_64::Crc32cwRegReg>(acc, src2));
        default:
          return std::get<0>(GenInPlace<x86_64::Crc32cxRegReg>(acc, src2));
      }
    }
    // IEEE CRC32B/H/W/X — poly 0x04C11DB7 (reflected 0xEDB88320). The host SSE4.2
    // CRC32 computes the *Castagnoli* poly (CRC32C* above) and cannot serve
    // these; lower them with a carry-less multiply (PCLMULQDQ) reflected Barrett
    // reduction. Accumulator is Wn (low 32); data is Wm (b/h/w) or Xm (x). Line-
    // by-line mirror of lite_translator_integer_ctrl.inc. Reflected fold/Barrett
    // constants (rev33 of x^k mod P, of P, of mu=floor(x^64/P); == zlib's):
    //   K64=0x163CD6124 K32=0x1DB710640 K16=0x10000 K8=0x1000000
    //   MU=0x1F7011641  POLYR=0x1DB710641
    // Bail to lite if the host lacks PCLMULQDQ.
    case Decoder::DataProc2SrcOpcode::kCrc32b:
    case Decoder::DataProc2SrcOpcode::kCrc32h:
    case Decoder::DataProc2SrcOpcode::kCrc32w:
    case Decoder::DataProc2SrcOpcode::kCrc32x: {
      if (!host_platform::kHasCLMUL) {
        UndefinedReturningReg();
        return AllocTempReg();
      }
      FpRegister xt = AllocTempSimdReg();  // fold accumulator (proc)
      FpRegister xk = AllocTempSimdReg();  // constant loader
      Register acc = std::get<0>(Gen<x86_64::MovlRegReg>(src1));  // zext Wn
      if (opcode == Decoder::DataProc2SrcOpcode::kCrc32x) {
        Register t = std::get<0>(Gen<x86_64::XorqRegReg>(acc, src2));  // T=acc^Xm
        Register tlo = std::get<0>(Gen<x86_64::MovlRegReg>(t));
        Register thi = std::get<0>(Gen<x86_64::ShrqRegImm>(t, int8_t{32}));
        FpRegister xh = AllocTempSimdReg();
        GenRaw<x86_64::MovdXRegReg>(xt.machine_reg(), tlo);
        GenRaw<x86_64::MovdXRegReg>(xh.machine_reg(), thi);
        GenRaw<x86_64::MovqXRegReg>(xk.machine_reg(), GetImm(uint64_t{0x163CD6124}));
        GenRaw<x86_64::PclmulqdqXRegXRegImm>(xt.machine_reg(), xk.machine_reg(), int8_t{0x00});
        GenRaw<x86_64::MovqXRegReg>(xk.machine_reg(), GetImm(uint64_t{0x1DB710640}));
        GenRaw<x86_64::PclmulqdqXRegXRegImm>(xh.machine_reg(), xk.machine_reg(), int8_t{0x00});
        GenRaw<x86_64::PxorXRegXReg>(xt.machine_reg(), xh.machine_reg());
      } else {
        Register masked = std::get<0>(Gen<x86_64::MovlRegReg>(src2));  // zext Wm
        uint64_t kc;
        switch (opcode) {
          case Decoder::DataProc2SrcOpcode::kCrc32h:
            masked = std::get<0>(Gen<x86_64::AndqRegImm>(masked, int32_t{0xFFFF}));
            kc = 0x10000; break;
          case Decoder::DataProc2SrcOpcode::kCrc32b:
            masked = std::get<0>(Gen<x86_64::AndqRegImm>(masked, int32_t{0xFF}));
            kc = 0x1000000; break;
          default: /* kCrc32w */
            kc = 0x1DB710640; break;
        }
        Register t = std::get<0>(Gen<x86_64::XorqRegReg>(acc, masked));  // T
        GenRaw<x86_64::MovdXRegReg>(xt.machine_reg(), t);
        GenRaw<x86_64::MovqXRegReg>(xk.machine_reg(), GetImm(kc));
        GenRaw<x86_64::PclmulqdqXRegXRegImm>(xt.machine_reg(), xk.machine_reg(), int8_t{0x00});
      }
      // Reflected Barrett reduction of the 64-bit fold value (xt.q0) -> 32-bit.
      // 32-bit MOVD round-trips realize the R&M32 / t1&M32 masks. A fresh xb
      // holds the Barrett running value so xt is only read, never rewritten.
      FpRegister xb = AllocTempSimdReg();
      Register r = std::get<0>(Gen<x86_64::MovqRegXReg>(xt.machine_reg()));  // R=proc
      Register rlo = std::get<0>(Gen<x86_64::MovlRegReg>(r));                // R&M32
      GenRaw<x86_64::MovdXRegReg>(xb.machine_reg(), rlo);
      GenRaw<x86_64::MovqXRegReg>(xk.machine_reg(), GetImm(uint64_t{0x1F7011641}));  // MU
      GenRaw<x86_64::PclmulqdqXRegXRegImm>(xb.machine_reg(), xk.machine_reg(), int8_t{0x00});
      Register t1 = std::get<0>(Gen<x86_64::MovdRegXReg>(xb.machine_reg()));  // t1&M32
      GenRaw<x86_64::MovdXRegReg>(xb.machine_reg(), t1);
      GenRaw<x86_64::MovqXRegReg>(xk.machine_reg(), GetImm(uint64_t{0x1DB710641}));  // POLYR
      GenRaw<x86_64::PclmulqdqXRegXRegImm>(xb.machine_reg(), xk.machine_reg(), int8_t{0x00});
      Register t2 = std::get<0>(Gen<x86_64::MovqRegXReg>(xb.machine_reg()));  // t2 (64-bit)
      Register xored = std::get<0>(Gen<x86_64::XorqRegReg>(r, t2));
      Register crc = std::get<0>(Gen<x86_64::ShrqRegImm>(xored, int8_t{32}));
      return std::get<0>(Gen<x86_64::MovlRegReg>(crc));  // Wd (zero-extends into Xd)
    }
    default:
      UndefinedReturningReg();
      return AllocTempReg();
  }
}

// The product of the multiply-accumulates below, which is all of MUL, SMULL and
// UMULL. The widening forms extend both 32-bit sources, then multiply 64 bits.
Register HeavyOptimizerFrontend::MultiplyNoAccumulator(Decoder::DataProc3SrcOpcode opcode,
                                                       bool is_64bit,
                                                       Register src1,
                                                       Register src2) {
  if (!success()) {
    return AllocTempReg();
  }
  using Op = Decoder::DataProc3SrcOpcode;
  if (opcode == Op::kMadd || opcode == Op::kMsub) {
    return is_64bit ? std::get<0>(Gen<x86_64::ImulqRegReg>(src1, src2))
                    : std::get<0>(Gen<x86_64::ImullRegReg>(src1, src2));
  }
  const bool is_signed = opcode == Op::kSmaddl || opcode == Op::kSmsubl;
  auto extend = [&](Register src) {
    return is_signed ? std::get<0>(Gen<x86_64::MovsxlqRegReg>(src))
                     : std::get<0>(Gen<x86_64::MovlRegReg>(src));
  };
  Register lhs = extend(src1);
  Register rhs = extend(src2);
  return std::get<0>(GenInPlace<x86_64::ImulqRegReg>(lhs, rhs));
}

// MADD/MSUB and the signed/unsigned widening multiply-accumulates
// (SMADDL/SMSUBL/UMADDL/UMSUBL), plus SMULH/UMULH (high 64 bits of a 64x64
// product via the widening x86 IMUL/MUL into RDX:RAX). Mirrors
// lite_translator.h::DataProc3Src.
//   MADD:  Rd = Ra + Rn * Rm     MSUB:  Rd = Ra - Rn * Rm
//   SMADDL: Xd = Xa + sext(Wn)*sext(Wm)   (UMADDL uses zext; *SUBL subtracts)
Register HeavyOptimizerFrontend::DataProc3Src(Decoder::DataProc3SrcOpcode opcode,
                                              bool is_64bit,
                                              Register src1,
                                              Register src2,
                                              Register src3) {
  if (!success()) {
    return AllocTempReg();
  }
  switch (opcode) {
    case Decoder::DataProc3SrcOpcode::kMadd:
    case Decoder::DataProc3SrcOpcode::kSmaddl:
    case Decoder::DataProc3SrcOpcode::kUmaddl: {
      Register prod = MultiplyNoAccumulator(opcode, is_64bit, src1, src2);
      return is_64bit ? std::get<0>(GenInPlace<x86_64::AddqRegReg>(prod, src3))
                      : std::get<0>(GenInPlace<x86_64::AddlRegReg>(prod, src3));
    }
    case Decoder::DataProc3SrcOpcode::kMsub:
    case Decoder::DataProc3SrcOpcode::kSmsubl:
    case Decoder::DataProc3SrcOpcode::kUmsubl: {
      Register prod = MultiplyNoAccumulator(opcode, is_64bit, src1, src2);
      if (is_64bit) {
        return std::get<0>(GenInPlace<x86_64::SubqRegReg>(Copy(src3), prod));
      }
      Register res = std::get<0>(Gen<x86_64::MovlRegReg>(src3));
      return std::get<0>(GenInPlace<x86_64::SublRegReg>(res, prod));
    }
    case Decoder::DataProc3SrcOpcode::kUmulh:
      // UMULH: Xd = high 64 bits of (Xn * Xm), unsigned. MulqRegRegReg returns
      // [low(RAX), high(RDX), flags]; the high half is the result. X-form only.
      return std::get<1>(Gen<x86_64::MulqRegRegReg>(src1, src2));
    case Decoder::DataProc3SrcOpcode::kSmulh:
      // SMULH: Xd = high 64 bits of (Xn * Xm), signed (ImulqRegRegReg). X-form only.
      return std::get<1>(Gen<x86_64::ImulqRegRegReg>(src1, src2));
    default:
      UndefinedReturningReg();
      return AllocTempReg();
  }
}

void HeavyOptimizerFrontend::Rmif(Register src, uint8_t shift, uint8_t mask) {
  if (!success()) return;
  const int32_t selected = (mask * kNzcvSpread) & kFlagsNZCVMask;
  const int32_t flags = offsetof(ThreadState, cpu.flags);
  Register value = EmitShiftImm(src, Decoder::ShiftType::kRor, shift, /*is_64bit=*/true);
  value = std::get<0>(GenInPlace<x86_64::AndlRegImm>(value, int32_t{15}));
  value = std::get<0>(Gen<x86_64::ImullRegReg>(value, GetImm(kNzcvSpread)));
  value = std::get<0>(GenInPlace<x86_64::AndlRegImm>(value, selected));
  if (mask != 15) {
    Register old =
        std::get<0>(Gen<x86_64::MovwRegOp>({.base = x86_64::kMachineRegRBP, .disp = flags}));
    old = std::get<0>(GenInPlace<x86_64::AndlRegImm>(old, kFlagsNZCVMask ^ selected));
    value = std::get<0>(GenInPlace<x86_64::OrlRegReg>(value, old));
  }
  GenRaw<x86_64::MovwOpReg>({.base = x86_64::kMachineRegRBP, .disp = flags}, value);
}

// ADC/ADCS/SBC/SBCS (add/subtract with the guest carry flag). Mirrors
// lite_translator.h::AddSubWithCarry: the guest carry (ARM NZCV C =
// cpu.flags bit 8) is loaded into x86 CF, then one x86 ADC/SBB does the
// carry op.
//   ADC — ARM C maps directly to x86 CF: BT bit 8 sets CF, then ADC.
//   SBC — x86 SBB computes src1 - src2 - CF = src1 + ~src2 + (1 - CF), while
//         ARM SBC wants src1 + ~src2 + C, so SBB needs CF = !C (CMC after the
//         BT). On output x86 SBB's CF is the borrow; EmitMaterializeNZCV
//         (is_sub=true) inverts it back to ARM's "carry = no borrow".
// res is a fresh temp; the whole MOV/BT/CMC/ADC(SBB) chain stays in one basic
// block so the host FLAGS never cross a BB boundary. MOV does not touch
// FLAGS, so the carry loaded by BT survives to the ADC/SBB.
Register HeavyOptimizerFrontend::AddSubWithCarry(Register src1, Register src2, bool is_64bit, bool is_sub, bool set_flags) {
  if (!success()) {
    return AllocTempReg();
  }
  // res = src1 (32-bit MOV for sf=0 so the later 32-bit ADC/SBB zero-extends).
  Register res = is_64bit ? Copy(src1) : std::get<0>(Gen<x86_64::MovlRegReg>(src1));
  // Load the guest carry into x86 CF. MovwRegOp matches the 16-bit flags-read
  // opcode RemoveLoopGuestContextAccesses recognizes; only bit 8 is tested, so
  // the untouched upper bits of the loaded word do not matter.
  const int32_t flags_disp = static_cast<int32_t>(offsetof(ThreadState, cpu.flags));
  Register armflags =
      std::get<0>(Gen<x86_64::MovwRegOp>({.base = x86_64::kMachineRegRBP, .disp = flags_disp}));
  Gen<x86_64::BtqRegImm>(armflags, static_cast<int8_t>(8));  // CF = bit 8 = ARM carry.
  if (is_sub) {
    Gen<x86_64::Cmc>(GetFlagsRegister());  // SBB wants CF = !(ARM carry).
  }
  if (is_64bit) {
    if (is_sub) {
      auto [r, flags] = GenInPlace<x86_64::SbbqRegReg>(res, src2, GetFlagsRegister());
      if (set_flags) {
        EmitMaterializeNZCV(flags, /*is_sub=*/true);
      }
      return r;
    }
    auto [r, flags] = GenInPlace<x86_64::AdcqRegReg>(res, src2, GetFlagsRegister());
    if (set_flags) {
      EmitMaterializeNZCV(flags, /*is_sub=*/false);
    }
    return r;
  }
  if (is_sub) {
    auto [r, flags] = GenInPlace<x86_64::SbblRegReg>(res, src2, GetFlagsRegister());
    if (set_flags) {
      EmitMaterializeNZCV(flags, /*is_sub=*/true);
    }
    return r;
  }
  auto [r, flags] = GenInPlace<x86_64::AdclRegReg>(res, src2, GetFlagsRegister());
  if (set_flags) {
    EmitMaterializeNZCV(flags, /*is_sub=*/false);
  }
  return r;
}

// RBIT/REV16/REV32/REV/CLZ/CLS. The byte reversals use BSWAP, whose halves or
// words a rotate puts back in place. CLZ maps to LZCNT and CLS to
// LZCNT(x ^ (x>>1))-1 (both gated on host LZCNT). RBIT is a macro instruction
// that insn folding recognizes in front of a CLZ. PAuth DP-1Src variants
// (opcode2 bit 0x40) are treated as identity because Digitalis is PAC-blind.
// Mirrors lite_translator.h::DataProc1Src.
Register HeavyOptimizerFrontend::DataProc1Src(Register src, uint8_t opcode2, bool is_64bit) {
  if (!success()) {
    return AllocTempReg();
  }
  // PAuth DP-1Src: identity copy (the upper-half clear of a 32-bit mov handles
  // the sf=0 zero-extend; PAuth ops are X-form, so the Movq branch is taken).
  if (opcode2 & 0x40) {
    if (is_64bit) {
      return Copy(src);
    }
    return std::get<0>(Gen<x86_64::MovlRegReg>(src));
  }
  switch (opcode2) {
    case 0b000001: {  // REV16: reverse byte order within each 16-bit halfword.
      // res = ((src & lo_mask) << 8) | ((src & hi_mask) >> 8).
      if (is_64bit) {
        Register lo = Copy(src);
        Register lo_mask = GetImm(0x00FF00FF00FF00FFULL);
        lo = std::get<0>(GenInPlace<x86_64::AndqRegReg>(lo, lo_mask));
        lo = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(lo, int8_t{8}));
        Register hi = Copy(src);
        Register hi_mask = GetImm(0xFF00FF00FF00FF00ULL);
        hi = std::get<0>(GenInPlace<x86_64::AndqRegReg>(hi, hi_mask));
        hi = std::get<0>(GenInPlace<x86_64::ShrqRegImm>(hi, int8_t{8}));
        return std::get<0>(GenInPlace<x86_64::OrqRegReg>(lo, hi));
      }
      Register res = std::get<0>(GenInPlace<x86_64::BswaplReg>(CopyForWrite32(src)));
      return std::get<0>(GenInPlace<x86_64::RorlRegImm>(res, int8_t{16}));
    }
    case 0b000010:  // REV32 (sf=1) / REV (sf=0): byte-reverse each 32-bit word.
      if (is_64bit) {
        Register res = std::get<0>(GenInPlace<x86_64::BswapqReg>(Copy(src)));
        return std::get<0>(GenInPlace<x86_64::RorqRegImm>(res, int8_t{32}));
      }
      return std::get<0>(GenInPlace<x86_64::BswaplReg>(CopyForWrite32(src)));
    case 0b000011:  // REV (64-bit full byte reverse).
      if (is_64bit) {
        return std::get<0>(GenInPlace<x86_64::BswapqReg>(Copy(src)));
      }
      // REV is X-form only for opcode2=000011; sf=0 is not encoded. Bail safely.
      UndefinedReturningReg();
      return AllocTempReg();
    case 0b000100:  // CLZ (count leading zeros) maps directly to x86 LZCNT.
      // Without LZCNT the encoding decodes as BSR (wrong result for CLZ), so
      // bail to the lite translator (which uses a BSR-with-zero-check sequence).
      if (!host_platform::kHasLZCNT) {
        UndefinedReturningReg();
        return AllocTempReg();
      }
      if (is_64bit) {
        return std::get<0>(Gen<x86_64::LzcntqRegReg>(src));
      }
      return std::get<0>(Gen<x86_64::LzcntlRegReg>(src));
    case 0b000101:  // CLS (count leading sign bits).
      // CLS = LZCNT(x ^ (x >>arith 1)) - 1. LZCNT(0) == reg_size, so the
      // all-same-bits case yields reg_size-1 with no branch. Needs LZCNT for
      // the zero-input result; without it, bail to the lite/interp path.
      if (!host_platform::kHasLZCNT) {
        UndefinedReturningReg();
        return AllocTempReg();
      }
      if (is_64bit) {
        Register sar = Copy(src);
        sar = std::get<0>(GenInPlace<x86_64::SarqRegImm>(sar, int8_t{1}));
        Register xored = Copy(src);
        xored = std::get<0>(GenInPlace<x86_64::XorqRegReg>(xored, sar));
        Register lz = std::get<0>(Gen<x86_64::LzcntqRegReg>(xored));
        return std::get<0>(GenInPlace<x86_64::SubqRegImm>(lz, int32_t{1}));
      } else {
        // 32-bit: Movl src into a clean 32-bit value first, Sarl/Lzcntl operate
        // over 32 bits and zero-extend the result to 64 (ARM64 W-write).
        Register clean = std::get<0>(Gen<x86_64::MovlRegReg>(src));
        Register sar = Copy(clean);
        sar = std::get<0>(GenInPlace<x86_64::SarlRegImm>(sar, int8_t{1}));
        Register xored = Copy(clean);
        xored = std::get<0>(GenInPlace<x86_64::XorlRegReg>(xored, sar));
        Register lz = std::get<0>(Gen<x86_64::LzcntlRegReg>(xored));
        return std::get<0>(GenInPlace<x86_64::SublRegImm>(lz, int32_t{1}));
      }
    case 0b000000:  // RBIT: reverse bit order.
      // The instruction overwrites its input, and insn folding expects the
      // copy right in front of it.
      return is_64bit ? std::get<0>(GenInPlace<x86_64::ReverseBitsU64>(Copy(src)))
                      : std::get<0>(GenInPlace<x86_64::ReverseBitsU32>(Copy(src)));
    default:
      // Any remaining unhandled DP-1Src opcode: fall back to the interpreter.
      UndefinedReturningReg();
      return AllocTempReg();
  }
}

// EXTR Rd, Rn, Rm, #lsb: Rd = (Rn:Rm) >> lsb. lsb==0 is a copy of Rm. Both the
// 32-bit and 64-bit non-zero cases map to x86 SHRD (the ROR Rn==Rm alias falls
// out for free). Mirrors lite_translator.h::Extr.
Register HeavyOptimizerFrontend::Extr(Register src_n, Register src_m, uint8_t lsb, bool is_64bit) {
  if (!success()) {
    return AllocTempReg();
  }
  if (lsb == 0) {
    if (is_64bit) {
      return Copy(src_m);
    }
    return std::get<0>(Gen<x86_64::MovlRegReg>(src_m));
  }
  // SHRD dest, src, imm: dest = (src:dest) >> imm.
  // ARM EXTR Rd = (Rn:Rm) >> lsb = SHRD(Rm, Rn, lsb): dest=Rm, src=Rn.
  if (is_64bit) {
    Register res = Copy(src_m);
    return std::get<0>(GenInPlace<x86_64::ShrdqRegRegImm>(res, src_n, static_cast<int8_t>(lsb)));
  }
  Register res = std::get<0>(Gen<x86_64::MovlRegReg>(src_m));
  return std::get<0>(GenInPlace<x86_64::ShrdlRegRegImm>(res, src_n, static_cast<int8_t>(lsb)));
}

// SUBP/SUBPS: both operands are SP-capable 56-bit signed addresses, sign-extended
// before the 64-bit subtract. No tag state is consulted. IRG/GMI bail.
void HeavyOptimizerFrontend::MteDataProc(const Decoder::MteDataProcArgs& args) {
  const bool set_flags = args.opcode == Decoder::MteDataProcOpcode::kSubps;
  if (!set_flags && args.opcode != Decoder::MteDataProcOpcode::kSubp) {
    UndefinedReturningVoid();
    return;
  }
  auto address = [&](uint8_t reg) {
    Register res = Copy(reg == 31 ? GetSp() : GetReg(reg));
    res = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(res, int8_t{8}));
    return std::get<0>(GenInPlace<x86_64::SarqRegImm>(res, int8_t{8}));
  };
  Register lhs = address(args.src1);
  Register rhs = address(args.src2);
  auto [result, flags] = GenInPlace<x86_64::SubqRegReg>(lhs, rhs);
  if (set_flags) {
    EmitMaterializeNZCV(flags, /*is_sub=*/true);
  }
  if (args.dst != 31) {
    SetReg(args.dst, result);
  }
}

void HeavyOptimizerFrontend::MteLoadStore(const Decoder::MteLoadStoreArgs& args) {
  UndefinedReturningVoid();
  UNUSED_ARGS(args);
}

// FCSEL Sd|Dd, Sn|Dn, Sm|Dm, cond:
//   V[rd] = ZeroExtend(ConditionHolds(cond) ? V[rn] : V[rm]).
// CMOV between the operands' bits in general registers, which also lets
// FuseCondSelects use the host flags of a preceding integer comparison. After
// an FCMP of the same precision, FpCompareFuser selects in XMM registers.
// ftype 0b11 (FP16) and reserved 0b10 bail to the lite tier, whose intrinsics
// cover them.
void HeavyOptimizerFrontend::FpCondSelect(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ftype, Decoder::Condition cond) {
  if (!success()) {
    return;
  }
  if (ftype != 0b00 && ftype != 0b01) {
    UndefinedReturningVoid();
    return;
  }
  const bool is_double = (ftype == 0b01);

  FpRegister vn = GetVRegScalar(rn, is_double);  // condition-TRUE operand
  FpRegister vm = GetVRegScalar(rm, is_double);  // condition-FALSE operand

  // AL/NV are unconditional on FCSEL and always select the TRUE operand.
  if (cond == Decoder::Condition::kAl || cond == Decoder::Condition::kNv) {
    SetVRegScalar(rd, vn, is_double);
    return;
  }

  auto to_gp = [&](FpRegister value) -> Register {
    return is_double ? std::get<0>(Gen<x86_64::MovqRegXReg>(value.machine_reg()))
                     : std::get<0>(Gen<x86_64::MovdRegXReg>(value.machine_reg()));
  };
  Register if_true = to_gp(vn);
  Register result = to_gp(vm);
  auto& insns = builder_.bb()->insn_list();
  auto operands = std::prev(insns.end());
  auto taken = EmitHostCondition(builder_, cond, GetFlagsRegister());
  GenRaw<x86_64::CmovqRegReg>(taken, result, if_true, GetFlagsRegister());
  cond_selects_.push_back({.addr = GetInsnAddr(),
                           .cond = cond,
                           .predicate = std::next(operands),
                           .cmov = std::prev(insns.end()),
                           .is_fp = true,
                           .is_double = is_double,
                           .if_true = vn,
                           .if_false = vm});
  SetVRegScalarFromGp(rd, result, is_double);
}

// Integer to FP scales after conversion. FP to integer checks the original
// input against the scaled bounds before the power-of-two multiply.
void HeavyOptimizerFrontend::FpFixedPointConversion(const Decoder::FpFixedPointArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::FpFixedPointOp;
  const uint8_t fbits = args.fbits;
  if (fbits == 0 || fbits > (args.sf ? 64u : 32u)) {
    UndefinedReturningVoid();
    return;
  }
  if (args.ftype == 0b11 && (args.op == Op::kScvtf || args.op == Op::kUcvtf)) {
    EmitIntegerToHalf(args.rd, args.rn,
                      half_convert::IntegerOptions(args.sf, args.op == Op::kUcvtf, fbits));
    return;
  }
  if (args.ftype != 0b00 && args.ftype != 0b01) {
    UndefinedReturningVoid(BailReason::kUnsupportedFpType);
    return;
  }
  const bool is_double = (args.ftype == 0b01);
  // Only op/sf/ftype/rd/rn are read by the helpers; `op` uses the
  // FpIntConversion encoding (SCVTF=010, UCVTF=011, FCVTZS=000, FCVTZU=001).
  Decoder::FpIntConvArgs iargs{};
  iargs.rd = args.rd;
  iargs.rn = args.rn;
  iargs.sf = args.sf;
  iargs.ftype = args.ftype;
  switch (args.op) {
    case Op::kScvtf:
      iargs.op = 0b010;
      EmitScvtfUcvtf(iargs, is_double, fbits);
      return;
    case Op::kUcvtf:
      iargs.op = 0b011;
      EmitScvtfUcvtf(iargs, is_double, fbits);
      return;
    case Op::kFcvtzs:
      iargs.op = 0b000;
      EmitFcvtInteger(iargs, is_double, FcvtRound::kZero, fbits);
      return;
    case Op::kFcvtzu:
      iargs.op = 0b001;
      EmitFcvtInteger(iargs, is_double, FcvtRound::kZero, fbits);
      return;
  }
}

// FmaFlush runs in a block that leaves the region. In one that comes back, the
// call would keep the loop optimizer off the whole loop, also without FZ. The
// interpreter is no substitute: its NaNs and FPSR.IDC differ from FmaFlush.
void HeavyOptimizerFrontend::EmitFmaFlush(uint8_t rd,
                                          FpRegister a,
                                          FpRegister n,
                                          FpRegister m,
                                          uint32_t kind) {
  auto* ir = builder_.ir();
  auto* test = ir->NewBasicBlock();
  auto* fast = ir->NewBasicBlock();
  auto* slow = ir->NewBasicBlock();
  auto* exact = ir->NewBasicBlock();
  slow->MarkAsCold();
  exact->MarkAsCold();

  Register control = std::get<0>(Gen<x86_64::MovlRegOp>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}));
  Register flags = std::get<0>(Gen<x86_64::TestlRegImm>(control, int32_t{1 << 24}));
  ir->AddEdge(builder_.bb(), fast);
  ir->AddEdge(builder_.bb(), test);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kZero, fast, test, flags);

  builder_.StartBasicBlock(test);
  // See kFmaDoubleLarge. Test only the active high words.
  auto check = CopySimd(a).machine_reg();
  GenRaw<x86_64::PslldXRegImm>(check, int8_t{1});
  GenRaw<x86_64::PsrldXRegImm>(check, kind == kFnmsubD ? int8_t{28} : int8_t{30});
  GenRaw<x86_64::PcmpeqdXRegXReg>(check, AllocZeroedSimdReg().machine_reg());
  Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(check));
  const int32_t active = kind == kFmls4S ? 15 : kind == kFnmsubD ? 2 : 1;
  flags = std::get<0>(Gen<x86_64::TestlRegImm>(mask, active));
  ir->AddEdge(test, slow);
  ir->AddEdge(test, fast);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, slow, fast, flags);

  // Most often the addend is just zero.
  builder_.StartBasicBlock(slow);
  Register small = EmitSmallFmaInputs(a, n, m, /*is_double=*/kind == kFnmsubD);
  flags = std::get<0>(Gen<x86_64::TestlRegImm>(small, int32_t{kind == kFmls4S ? 15 : 1}));
  ir->AddEdge(slow, exact);
  ir->AddEdge(slow, fast);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, exact, fast, flags);

  builder_.StartBasicBlock(exact);
  auto operands = std::tuple{x86_64::kMachineRegRBP, kind, a.machine_reg(),
                             n.machine_reg(), m.machine_reg()};
  auto [call, result] = builder_.GenCallImm(&FmaFlush, GetFlagsRegister(), operands, "FmaFlush");
  // FmaFlush clears the lanes above a scalar.
  builder_.GenSetSimd<16>(GetVRegOffset(rd), result[0]);
  ExitGeneratedCode(GetInsnAddr() + kInsnSize);

  builder_.StartBasicBlock(fast);
  if (kind == kFmls4S) {
    GenRaw<x86_64::Vfnmadd231psXRegXRegXReg>(a.machine_reg(), n.machine_reg(), m.machine_reg());
  } else if (kind == kFnmsubD) {
    GenRaw<x86_64::Vfmsub231sdXRegXRegXReg>(a.machine_reg(), n.machine_reg(), m.machine_reg());
  } else {
    GenRaw<x86_64::Vfmsub231ssXRegXRegXReg>(a.machine_reg(), n.machine_reg(), m.machine_reg());
  }
}

// FMADD/FMSUB/FNMADD/FNMSUB (FP data-processing, 3 source) at S/D. Lowered to
// the x86 FMA3 231-form ops, which — like ARM's fused multiply-add — round the
// whole a+n*m once. A plain MUL+ADD would double-round and is wrong, so a host
// without FMA3 bails to the lite tier (which uses libc fma()/fmaf()). Mirrors
// lite_translator.h::FpDataProc3's S/D paths. The FMA231 op is use_def on its
// dest (the accumulator = Ra), so copy Ra into a fresh temp first to avoid
// clobbering the guest V[ra] mapping:
//   FMADD  (o1=0,o0=0) Ra + Rn*Rm     -> Vfmadd231  (acc + Rn*Rm)
//   FMSUB  (o1=0,o0=1) Ra - Rn*Rm     -> Vfnmadd231 (acc + -(Rn*Rm))
//   FNMADD (o1=1,o0=0) -(Ra + Rn*Rm)  -> Vfnmsub231 (-(Rn*Rm) - acc)
//   FNMSUB (o1=1,o0=1) Rn*Rm - Ra     -> Vfmsub231  (Rn*Rm - acc)
// FP16 is handled by HalfFma.
void HeavyOptimizerFrontend::FpDataProc3(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra, uint8_t ftype, bool o1, bool o0) {
  if (!success()) {
    return;
  }
  if (ftype > 1) {
    UndefinedReturningVoid(BailReason::kUnsupportedFpType);
    return;
  }
  if (!host_platform::kHasFMA) {
    UndefinedReturningVoid();
    return;
  }
  const bool is_double = (ftype == 0b01);
  FpRegister xmm_n = GetVRegScalar(rn, is_double);
  FpRegister xmm_m = GetVRegScalar(rm, is_double);
  FpRegister xmm_a = GetVRegScalar(ra, is_double);
  FpRegister acc = AllocTempSimdReg();
  GenRaw<x86_64::MovdqaXRegXReg>(acc.machine_reg(), xmm_a.machine_reg());
  if (!o1 && !o0) {  // FMADD
    if (is_double) {
      GenRaw<x86_64::Vfmadd231sdXRegXRegXReg>(
          acc.machine_reg(), xmm_n.machine_reg(), xmm_m.machine_reg());
    } else {
      GenRaw<x86_64::Vfmadd231ssXRegXRegXReg>(
          acc.machine_reg(), xmm_n.machine_reg(), xmm_m.machine_reg());
    }
  } else if (!o1 && o0) {  // FMSUB
    if (is_double) {
      GenRaw<x86_64::Vfnmadd231sdXRegXRegXReg>(
          acc.machine_reg(), xmm_n.machine_reg(), xmm_m.machine_reg());
    } else {
      GenRaw<x86_64::Vfnmadd231ssXRegXRegXReg>(
          acc.machine_reg(), xmm_n.machine_reg(), xmm_m.machine_reg());
    }
  } else if (o1 && !o0) {  // FNMADD
    if (is_double) {
      GenRaw<x86_64::Vfnmsub231sdXRegXRegXReg>(
          acc.machine_reg(), xmm_n.machine_reg(), xmm_m.machine_reg());
    } else {
      GenRaw<x86_64::Vfnmsub231ssXRegXRegXReg>(
          acc.machine_reg(), xmm_n.machine_reg(), xmm_m.machine_reg());
    }
  } else {  // FNMSUB
    EmitFmaFlush(rd, acc, xmm_n, xmm_m, is_double ? kFnmsubD : kFnmsubS);
  }
  SetVRegScalar(rd, acc, is_double);
}

// FMOV (scalar, immediate): the FP constant is fully known at translation
// time (VFPExpandImm of imm8). Zero the 16-byte V[d] slot, then store the
// 32/64-bit constant into lane 0. Mirrors lite_translator.h::FpMovImmediate;
// bail FP16 (ftype=0b11) and the reserved ftype=0b10.
void HeavyOptimizerFrontend::FpMovImmediate(uint8_t rd, uint8_t imm8, uint8_t ftype) {
  if (!success()) {
    return;
  }
  if (ftype == 0b10) {
    UndefinedReturningVoid(BailReason::kUnsupportedFpType);
    return;
  }
  if (ftype == 0b11) {
    // FMOV Hd,#imm: VFPExpandImm16(imm8) is an exact translation-time constant.
    // No F16C. (The lite tier currently bails this to the interpreter; heavy is a
    // correct superset — the interpreter also implements it, so all tiers agree.)
    uint16_t imm16 = VFPExpandImm16(imm8);
    Register tmp = std::get<0>(Gen<x86_64::MovlRegImm>(static_cast<int32_t>(imm16)));
    SetVRegScalarFromGp(rd, tmp, /*is_double=*/false);  // MOVD [imm16,0,0,0] -> zeroed V[rd]
    return;
  }
  if (ftype == 0b00) {
    uint32_t imm32 = VFPExpandImm32(imm8);
    Register tmp = std::get<0>(Gen<x86_64::MovlRegImm>(static_cast<int32_t>(imm32)));
    SetVRegScalarFromGp(rd, tmp, /*is_double=*/false);
  } else {
    uint64_t imm64 = VFPExpandImm64(imm8);
    Register tmp = std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(imm64)));
    SetVRegScalarFromGp(rd, tmp, /*is_double=*/true);
  }
}

// FMOV between a general register and a scalar FP register, single (S/W) or
// double (D/X), via x86 MOVD/MOVQ; plus SCVTF/UCVTF (integer -> FP) via the
// x86 CVTSI2SS/SD ops (EmitScvtfUcvtf) and FCVTZS/FCVTZU (FP -> int, truncate
// toward zero) via EmitFcvtInteger, which preserves the cumulative exception flags.
// The FMOV top-half (V.D[1]) forms are handled here; the rounding FP -> int
// conversions (FCVTNS/PS/MS) use EmitFcvtInteger, and FCVTAS/AU use EmitFcvtAway
// for S and D and call FcvtAway for H.
// Guest V[] access stays in the XMM domain (GetVRegScalar / SetVRegScalar*),
// and the GP<->XMM crossing is an explicit register move, not a forwarded
// guest-context GET. Mirrors lite_translator.h::FpIntConversion (FMOV +
// SCVTF/UCVTF subset).
void HeavyOptimizerFrontend::FpIntConversion(const Decoder::FpIntConvArgs& args) {
  if (!success()) {
    return;
  }
  // FMOV top-half (V.D[1]) forms: rmode=01, op=110/111. These decode with
  // ftype=0b10 (the 128-bit "Q" size selector, sf=1) so they must be handled
  // BEFORE the ftype gate below. Each is a 64-bit lane move between a GP and the
  // HIGH half of V, preserving the LOW half — the scalar-SIMD lane-move idiom
  // (GenGetSimd<16> full load, PEXTRQ/PINSRQ lane 1, GenSetSimd<16> full store),
  // matching the INS-general / UMOV.D handlers and lite_translator_fp_scalar.inc.
  if (args.rmode == 0b01 && (args.op == 0b110 || args.op == 0b111)) {
    if (args.op == 0b111) {
      // FMOV Vd.D[1], Xn: write V[rd].D[1] = Xn, leaving V[rd].D[0] intact.
      const int32_t vd_off = GetVRegOffset(args.rd);
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
      Register src = (args.rn < 31) ? GetReg(args.rn)
                                    : std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));  // XZR
      GenRaw<x86_64::PinsrqXRegRegImm>(xd.machine_reg(), src, int8_t{1});
      builder_.GenSetSimd<16>(vd_off, xd.machine_reg());
    } else {
      // FMOV Xd, Vn.D[1]: read V[rn].D[1] into Xd (rd==31 discards).
      if (args.rd != 31) {
        const int32_t vn_off = GetVRegOffset(args.rn);
        FpRegister xn = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        Register gp = std::get<0>(Gen<x86_64::PextrqRegXRegImm>(xn.machine_reg(), int8_t{1}));
        SetReg(args.rd, gp);
      }
    }
    return;
  }
  if (args.ftype == 0b11 && args.rmode == 0 && (args.op == 0b010 || args.op == 0b011)) {
    EmitIntegerToHalf(args.rd, args.rn, half_convert::IntegerOptions(args.sf, args.op == 0b011, 0));
    return;
  }
  // FMOV H <-> W/X is a raw 16-bit transfer. Neither direction needs F16C.
  if (args.ftype == 0b11 && args.rmode == 0b00 && (args.op == 0b110 || args.op == 0b111)) {
    if (args.op == 0b111) {
      Register half = args.rn == 31 ? GetImm(0)
                                    : std::get<0>(Gen<x86_64::MovzxwlRegReg>(GetReg(args.rn)));
      SetVRegScalarFromGp(args.rd, half, /*is_double=*/false);
    } else if (args.rd != 31) {
      FpRegister src = GetVRegScalar(args.rn, /*is_double=*/false);
      SetReg(args.rd, std::get<0>(Gen<x86_64::PextrwRegXRegImm>(src.machine_reg(), int8_t{0})));
    }
    return;
  }
  if (args.rmode == 0 && (args.op == 4 || args.op == 5) && args.ftype < 2) {
    Register result = EmitFcvtAway(args.rn, args.ftype == 1, args.sf, args.op == 5);
    if (args.rd != 31) SetReg(args.rd, result);
    return;
  }
  if (args.rmode == 0 && (args.op == 4 || args.op == 5) && args.ftype == 3) {
    FpRegister src = GetVRegScalar(args.rn, /*is_double=*/false);
    Register bits = std::get<0>(Gen<x86_64::MovqRegXReg>(src.machine_reg()));
    auto operands = std::tuple{x86_64::kMachineRegRBP, PackFcvtAwayArgs(args), bits};
    auto [call, result] = builder_.GenCallImm(&FcvtAway, GetFlagsRegister(), operands, "FcvtAway");
    if (args.rd != 31) SetReg(args.rd, result[0]);
    return;
  }
  if (args.ftype != 0b00 && args.ftype != 0b01) {
    UndefinedReturningVoid(BailReason::kUnsupportedFpType);
    return;
  }
  const bool is_double = (args.ftype == 0b01);
  if (args.rmode == 0b00 && (args.op == 0b110 || args.op == 0b111)) {
    if (args.op == 0b111) {
      // FMOV Sd, Wn / Dd, Xn: general register -> scalar FP (upper lanes zeroed).
      if (args.rn == 31) {
        SetVRegScalar(args.rd, AllocZeroedSimdReg(), is_double);  // WZR/XZR -> 0
      } else {
        SetVRegScalarFromGp(args.rd, GetReg(args.rn), is_double);
      }
    } else {
      // FMOV Wd, Sn / Xd, Dn: scalar FP -> general register.
      if (args.rd == 31) {
        return;  // WZR/XZR destination: discard.
      }
      FpRegister xmm = GetVRegScalar(args.rn, is_double);
      Register gp = is_double
                        ? std::get<0>(Gen<x86_64::MovqRegXReg>(xmm.machine_reg()))
                        : std::get<0>(Gen<x86_64::MovdRegXReg>(xmm.machine_reg()));
      SetReg(args.rd, gp);
    }
    return;
  }
  // SCVTF (op 010) / UCVTF (op 011): integer -> FP, unscaled (rmode == 00).
  if (args.rmode == 0b00 && (args.op == 0b010 || args.op == 0b011)) {
    EmitScvtfUcvtf(args, is_double);
    return;
  }
  // FCVTZS (op 000) / FCVTZU (op 001): FP -> int, truncate (rmode == 11).
  if (args.op <= 1) {
    EmitFcvtInteger(args, is_double, static_cast<FcvtRound>(args.rmode));
    return;
  }

  UndefinedReturningVoid();
}

// See GetFcvtAwayRange. Zeros convert like the inputs in range, and so do negative inputs
// of FCVTAU but for subnormals, see below. The interpreter takes the rest: subnormals, NaNs
// and all other inputs that may saturate. No call here, not even a cold one: that would
// keep the loop optimizer off the whole loop.
Register HeavyOptimizerFrontend::EmitFcvtAway(uint8_t rn,
                                              bool is_double,
                                              bool wide,
                                              bool is_unsigned) {
  const FpRegister src = GetVRegScalar(rn, is_double);
  // FCVTAU may replace its input. Later reads of Vn may reuse src.
  const MachineReg input = is_unsigned ? CopySimd(src).machine_reg() : src.machine_reg();
  Register bits;
  Register magnitude;
  if (is_double) {
    bits = std::get<0>(Gen<x86_64::MovqRegXReg>(src.machine_reg()));
    magnitude = std::get<0>(GenInPlace<x86_64::ShrqRegImm>(Copy(bits), int8_t{32}));
  } else {
    bits = std::get<0>(Gen<x86_64::MovdRegXReg>(src.machine_reg()));
    magnitude = Copy(bits);
  }
  if (!is_unsigned) {
    magnitude = std::get<0>(GenInPlace<x86_64::AndlRegImm>(magnitude, int32_t{0x7fffffff}));
  }
  const FcvtAwayRange range = GetFcvtAwayRange(is_double, wide, is_unsigned);
  magnitude = std::get<0>(GenInPlace<x86_64::SublRegImm>(magnitude, range.first));
  Register flags = std::get<0>(Gen<x86_64::CmplRegImm>(magnitude, range.size));
  EmitCold(x86_64::Assembler::Condition::kAboveEqual, flags, [&] {
    // Doubling the bits drops the sign.
    Register special = Copy(bits);
    special = std::get<0>(is_double ? GenInPlace<x86_64::AddqRegReg>(special, special)
                                    : GenInPlace<x86_64::AddlRegReg>(special, special));
    if (is_unsigned) {
      // Negative inputs give zero, those above -0.5 with IXC as below. From -0.5 on, with
      // infinity and NaNs, Arm raises IOC alone. So does a quiet NaN below: both conversions
      // return INT64_MIN.
      constexpr auto kBelow = x86_64::Assembler::Condition::kBelow;
      const Register zero = GetImm(0);
      const Register minus_half = GetImm(is_double ? 0xbfe0000000000000 : 0xbf000000);
      const Register value = GetImm(is_double ? 0x7ff8000000000000 : 0x7fc00000);
      Register is_small = std::get<0>(Gen<x86_64::CmpqRegReg>(bits, minus_half));
      GenRaw<x86_64::CmovqRegReg>(kBelow, value, bits, is_small);
      GenRaw<x86_64::MovqXRegReg>(input, value);
      // The upper word of a negative input that is not subnormal: [first + 2^31, 2^32).
      magnitude = std::get<0>(GenInPlace<x86_64::SublRegImm>(magnitude, INT32_MIN));
      Register is_negative = std::get<0>(Gen<x86_64::CmplRegImm>(
          magnitude, static_cast<int32_t>(0x80000000u - range.first)));
      GenRaw<x86_64::CmovqRegReg>(kBelow, special, zero, is_negative);
    }
    Register nonzero = std::get<0>(Gen<x86_64::TestqRegReg>(special, special));
    EmitInterpretExit(x86_64::Assembler::Condition::kNotZero, nonzero);
  });

  // The first conversion raises IXC, also if nothing reads the result.
  MachineReg truncated = AllocTempReg();
  MachineReg result = AllocTempReg();
  MachineReg twice = CopySimd(FpRegister{input}).machine_reg();
  if (is_double) {
    GenRaw<x86_64::Cvttsd2siqRegXReg>(truncated, input)->set_has_side_effects();
    GenRaw<x86_64::AddsdXRegXReg>(twice, twice);
    GenRaw<x86_64::Cvttsd2siqRegXReg>(result, twice);
  } else {
    GenRaw<x86_64::Cvttss2siqRegXReg>(truncated, input)->set_has_side_effects();
    GenRaw<x86_64::AddssXRegXReg>(twice, twice);
    GenRaw<x86_64::Cvttss2siqRegXReg>(result, twice);
  }
  return wide ? std::get<0>(GenInPlace<x86_64::SubqRegReg>(result, truncated))
              : std::get<0>(GenInPlace<x86_64::SublRegReg>(result, truncated));
}

// Like Lite's EmitFrinta. For r = nearest-even(x), change r only if
// x - r == copysign(0.5, x). Subtract zero on equal lanes so infinities
// do not raise invalid. The subtraction and both additions are exact.
// Keep the ROUND even when the result is dead: it raises IOC for sNaN.
// Other FRINTs also need the ROUND for IOC and, for FRINTX, IXC.
void HeavyOptimizerFrontend::EmitFrinta(FpRegister input, bool is_double) {
  MachineReg x = input.machine_reg();
  MachineReg rounded = AllocTempSimdReg().machine_reg();
  MachineReg sign = AllocOnesSimdReg().machine_reg();
  MachineReg tmp = CopySimd(input).machine_reg();
  MachineReg half;
  if (is_double) {
    half = AllocTempSimdReg().machine_reg();
    GenRaw<x86_64::MovqXRegReg>(half, GetImm(uint64_t{0x3fe0000000000000}));
    GenRaw<x86_64::PshufdXRegXRegImm>(half, half, int8_t{0x44});
    GenRaw<x86_64::PsllqXRegImm>(sign, int8_t{63});
    GenRaw<x86_64::RoundpdXRegXRegImm>(rounded, x, int8_t{0x08})->set_has_side_effects();
    GenRaw<x86_64::PcmpeqqXRegXReg>(tmp, rounded);
  } else {
    half = EmitSplat32(0x3f000000).machine_reg();
    GenRaw<x86_64::PslldXRegImm>(sign, int8_t{31});
    GenRaw<x86_64::RoundpsXRegXRegImm>(rounded, x, int8_t{0x08})->set_has_side_effects();
    GenRaw<x86_64::PcmpeqdXRegXReg>(tmp, rounded);
  }
  GenRaw<x86_64::PandXRegXReg>(sign, x);
  GenRaw<x86_64::PandnXRegXReg>(tmp, rounded);
  if (is_double) {
    GenRaw<x86_64::SubpdXRegXReg>(x, tmp);
    GenRaw<x86_64::PxorXRegXReg>(x, sign);
    GenRaw<x86_64::PcmpeqqXRegXReg>(x, half);
  } else {
    GenRaw<x86_64::SubpsXRegXReg>(x, tmp);
    GenRaw<x86_64::PxorXRegXReg>(x, sign);
    GenRaw<x86_64::PcmpeqdXRegXReg>(x, half);
  }
  // Double the signed half or signed zero before adding it to r.
  GenRaw<x86_64::PandXRegXReg>(x, half);
  GenRaw<x86_64::PorXRegXReg>(x, sign);
  if (is_double) {
    GenRaw<x86_64::AddpdXRegXReg>(x, x);
    GenRaw<x86_64::AddpdXRegXReg>(x, rounded);
  } else {
    GenRaw<x86_64::AddpsXRegXReg>(x, x);
    GenRaw<x86_64::AddpsXRegXReg>(x, rounded);
  }
}

void HeavyOptimizerFrontend::EmitBfcvt(uint32_t args) {
  const unsigned rd = args & 31;
  const unsigned rn = (args >> 5) & 31;
  const auto n = GetVRegVector(rn, true);
  const auto d = rd == rn ? n : GetVRegVector(rd, true);
  auto [call, result] = builder_.GenCallImm(
      &ConvertBfloat,
      GetFlagsRegister(),
      std::tuple{x86_64::kMachineRegRBP, args, d.machine_reg(), n.machine_reg()},
      "ConvertBfloat");
  builder_.GenSetSimd<16>(GetVRegOffset(rd), result[0]);
}

// The control bits cannot change during consecutive FCVT or FCVTL
// instructions. Keep the reads and writes in guest order inside each path
// so an in-place result can be the next source, including its upper half.
void HeavyOptimizerFrontend::EmitHalfWidening(std::span<const FpCheck> ops) {
  using Cond = x86_64::Assembler::Condition;
  auto* ir = builder_.ir();
  auto* standard = ir->NewBasicBlock();
  auto* special = ir->NewBasicBlock();
  auto* alternative = ir->NewBasicBlock();
  auto* canonical = ir->NewBasicBlock();
  auto* done = ops.front().next;
  special->MarkAsCold();
  alternative->MarkAsCold();
  canonical->MarkAsCold();
  auto test = [&](int32_t bits, Cond cond, MachineBasicBlock* taken, MachineBasicBlock* other) {
    Register flags = TestFpcr(bits);
    ir->AddEdge(builder_.bb(), taken);
    ir->AddEdge(builder_.bb(), other);
    builder_.Gen<CondBranch>(cond, taken, other, flags);
  };
  auto emit = [&](auto convert) {
    MachineReg low_half = no_register;
    for (const auto& op : ops) {
      auto src = GetVRegVector(op.rn, true).machine_reg();
      if (op.kind == FpCheckKind::kHalfHigh) {
        GenRaw<x86_64::PsrldqXRegImm>(src, int8_t{8});
      } else if (op.kind != FpCheckKind::kHalfLow) {
        // F16C always examines four halfwords. Clear all but lane zero
        // even when a preceding full-width write has been forwarded.
        if (low_half == no_register) {
          low_half = AllocTempSimdReg().machine_reg();
          auto mask = std::get<0>(Gen<x86_64::MovlRegImm>(0xffff));
          GenRaw<x86_64::MovdXRegReg>(low_half, mask);
        }
        GenRaw<x86_64::PandXRegXReg>(src, low_half);
      }
      auto x = AllocTempSimdReg().machine_reg();
      convert(x, src);
      if (op.kind == FpCheckKind::kHalfToD) {
        // Lane 1 is +0 on all three paths. Convert both lanes so the high
        // 64 bits are defined regardless of the previous destination.
        x = std::get<0>(Gen<x86_64::Cvtps2pdXRegXReg>(x));
      }
      builder_.GenSetSimd<16>(GetVRegOffset(*op.rd), x);
    }
    ir->AddEdge(builder_.bb(), done);
    builder_.Gen<berberis::Branch>(done);
  };
  test(half_convert::kAhp | half_convert::kDn, Cond::kNotZero, special, standard);
  builder_.StartBasicBlock(standard);
  emit([&](MachineReg x, MachineReg src) {
    GenRaw<x86_64::Vcvtph2psXRegXReg>(x, src)->set_has_side_effects();
  });

  builder_.StartBasicBlock(special);
  using Masks = half_convert::WidenMasks;
  auto base = std::get<0>(Gen<x86_64::MovqRegImm>(
      reinterpret_cast<uintptr_t>(&half_convert::kWidenMasks)));
  auto load = [&](int32_t offset) {
    return std::get<0>(Gen<x86_64::MovdqaXRegOp>({.base = base, .disp = offset}));
  };
  test(half_convert::kAhp, Cond::kZero, canonical, alternative);

  builder_.StartBasicBlock(alternative);
  auto high_bit = load(offsetof(Masks, high_bit));
  emit([&](MachineReg x, MachineReg src) {
    // AHP treats exponent 31 as finite. Subtract 8 from exponents 16..31
    // so F16C sees only finite inputs, leaving zeros and subnormals alone.
    auto delta = CopySimd(FpRegister{src}).machine_reg();
    GenRaw<x86_64::PandXRegXReg>(delta, high_bit);
    GenRaw<x86_64::PsrlwXRegImm>(delta, int8_t{1});
    GenRaw<x86_64::MovdqaXRegXReg>(x, src);
    GenRaw<x86_64::PsubwXRegXReg>(x, delta);
    GenRaw<x86_64::Vcvtph2psXRegXReg>(x, x);
    // Restore the exponent in the single. Bit 13 moves to bit 26.
    GenRaw<x86_64::PunpcklwdXRegXReg>(delta, delta);
    GenRaw<x86_64::PslldXRegImm>(delta, int8_t{13});
    GenRaw<x86_64::PadddXRegXReg>(x, delta);
  });

  builder_.StartBasicBlock(canonical);
  auto positive = load(offsetof(Masks, nan));
  emit([&](MachineReg x, MachineReg src) {
    // Quiet signaling NaNs with F16C before replacing the payload.
    GenRaw<x86_64::Vcvtph2psXRegXReg>(x, src)->set_has_side_effects();
    auto nan = CopySimd(FpRegister{x}).machine_reg();
    GenRaw<x86_64::CmpunordpsXRegXReg>(nan, x);
    if (host_platform::kHasAVX) {
      GenRaw<x86_64::VblendvpsXRegXRegXRegXReg>(x, x, positive, nan);
    } else {
      GenRaw<x86_64::PxorXRegXReg>(x, positive);
      GenRaw<x86_64::PandnXRegXReg>(nan, x);
      GenRaw<x86_64::PxorXRegXReg>(nan, positive);
      GenRaw<x86_64::MovdqaXRegXReg>(x, nan);
    }
  });
}

// FMOV(reg) / FABS / FNEG for FP32 (ftype=00) and FP64 (ftype=01). These are
// pure bit operations: copy (FMOV), sign-bit clear (FABS), sign-bit flip
// (FNEG). Everything stays in the XMM domain — read the scalar into an XMM,
// apply the sign mask there (PAND for FABS, XORPD for FNEG against a mask XMM),
// and write back. Keeping reads/writes of guest v[] in the XMM domain is
// required: RemoveLocalGuestContextAccesses forwards a prior 16-byte MOVDQA
// store of an XMM vreg straight into a same-offset GET, so a GP-domain read of
// the same v[] slot would funnel an XMM vreg into a GP operand and fail
// register-class intersection.
//
// FSQRT, FRINT*, FCVT (precision change) are lowered below (SQRTSS/SQRTSD,
// ROUNDSS/ROUNDSD, CVTSS2SD/CVTSD2SS). EmitConvertToHalf handles
// FCVT Hd, Sn and FCVT Hd, Dn. The ftype=10 encoding is reserved.
// BFCVT uses the same integer conversion as the interpreter and lite translator.
void HeavyOptimizerFrontend::FpDataProc1(const Decoder::FpDataProc1Args& args) {
  if (!success()) {
    return;
  }
  if (args.ftype == 0b10) {
    UndefinedReturningVoid(BailReason::kUnsupportedFpType);
    return;
  }
  if (args.ftype == 0b11) {
    // FP16 one-source ops. FMOV/FABS/FNEG are pure 16-bit bit ops (no F16C);
    // FCVT-from-half, FRINT*, FRINTA use the F16C round-trip. Bit-exact
    // with lite_translator_fp_dataproc.inc's FpDataProc1 half path.
    if (args.opcode == 0b000000 || args.opcode == 0b000001 || args.opcode == 0b000010) {
      // FMOV Hd,Hn / FABS (clear bit15) / FNEG (flip bit15). No F16C.
      FpRegister raw = GetVRegScalar(args.rn, /*is_double=*/false);
      FpRegister mask = AllocTempSimdReg();
      uint32_t keep = (args.opcode == 0b000001) ? 0x00007FFFu : 0x0000FFFFu;  // FABS clears sign
      GenRaw<x86_64::MovdXRegReg>(mask.machine_reg(), GetImm(uint64_t{keep}));
      GenRaw<x86_64::PandXRegXReg>(raw.machine_reg(), mask.machine_reg());
      if (args.opcode == 0b000010) {  // FNEG: flip sign bit 15
        FpRegister sb = AllocTempSimdReg();
        GenRaw<x86_64::MovdXRegReg>(sb.machine_reg(), GetImm(uint64_t{0x00008000u}));
        GenRaw<x86_64::PxorXRegXReg>(raw.machine_reg(), sb.machine_reg());
      }
      SetVRegScalar(args.rd, raw, /*is_double=*/false);
      return;
    }
    if (!host_platform::kHasF16C) {
      UndefinedReturningVoid();
      return;
    }
    if (args.opcode == 0b000100 || args.opcode == 0b000101) {
      // FCVT Sd,Hn (widen half->single) / FCVT Dd,Hn (->double).
      DeferFpCheck(args.opcode == 0b000101 ? FpCheckKind::kHalfToD : FpCheckKind::kHalfToS,
                   args.rd,
                   args.rn);
      return;
    }
    // FRINT{N,P,M,Z,A,X,I} Hd,Hn.
    int8_t round_imm = 0;
    switch (args.opcode) {
      case 0b001100: break;                           // FRINTA
      case 0b001000: round_imm = int8_t{0x08}; break;  // FRINTN
      case 0b001001: round_imm = int8_t{0x0A}; break;  // FRINTP
      case 0b001010: round_imm = int8_t{0x09}; break;  // FRINTM
      case 0b001011: round_imm = int8_t{0x0B}; break;  // FRINTZ
      case 0b001110: round_imm = int8_t{0x04}; break;  // FRINTX
      case 0b001111: round_imm = int8_t{0x0C}; break;  // FRINTI
      default:
        UndefinedReturningVoid();
        return;
    }
    auto* done = GuardHalfFrint(args.rd, args.rn, 1, round_imm);
    FpRegister w = EmitWidenHalfToF32(args.rn);  // [f32,+0,+0,+0]
    if (args.opcode == 0b001100) {
      EmitFrinta(w, /*is_double=*/false);
    } else {
      GenRaw<x86_64::RoundpsXRegXRegImm>(w.machine_reg(), w.machine_reg(), round_imm)
          ->set_has_side_effects();
    }
    EmitNarrowF32ToHalfAndStore(args.rd, w);
    FinishHalfFrint(done);
    return;
  }
  const bool is_double = (args.ftype == 0b01);

  // FCVT between FP32 and FP64: a single CVTSS2SD (Dd,Sn) / CVTSD2SS (Sd,Dn)
  // into lane 0 of a zeroed dst, then a scalar (upper-zeroing) store. The
  // result precision is the OPPOSITE of the source ftype, so the write uses
  // the complemented is_double. Mirrors lite_translator.h::FpDataProc1's
  // CVTSS2SD/CVTSD2SS arms. FCVT-to-half (0b000111) needs F16C and BFCVT
  // (0b000110) needs the NaN-fixup narrow — both still bail to the lite tier.
  // FSQRT (0b000011) is lowered just below via SQRTSS/SQRTSD.
  if (!is_double && args.opcode == 0b000101) {  // FCVT Dd, Sn (single -> double)
    MachineReg src = GetVRegScalar(args.rn, /*is_double=*/false).machine_reg();
    MachineReg dst = AllocZeroedSimdReg().machine_reg();
    if (host_platform::kHasAVX) {
      dst = std::get<0>(Gen<x86_64::Vcvtss2sdXRegXRegXReg>(dst, src));
    } else {
      GenRaw<x86_64::Cvtss2sdXRegXReg>(dst, src);
    }
    SetVRegScalar(args.rd, FpRegister{dst}, /*is_double=*/true);
    return;
  }
  if (is_double && args.opcode == 0b000100) {  // FCVT Sd, Dn (double -> single)
    MachineReg src = GetVRegScalar(args.rn, /*is_double=*/true).machine_reg();
    MachineReg dst = AllocZeroedSimdReg().machine_reg();
    if (host_platform::kHasAVX) {
      dst = std::get<0>(Gen<x86_64::Vcvtsd2ssXRegXRegXReg>(dst, src));
    } else {
      GenRaw<x86_64::Cvtsd2ssXRegXReg>(dst, src);
    }
    SetVRegScalar(args.rd, FpRegister{dst}, /*is_double=*/false);
    return;
  }

  if (args.opcode == 0b000111) {
    EmitConvertToHalf(args.rd, args.rn, is_double ? half_convert::kDouble : half_convert::kSingle);
    return;
  }

  if (args.opcode == 0b000110) {
    EmitBfcvt(PackBfcvtArgs(args.rd, args.rn, BfcvtForm::kScalar));
    return;
  }

  // FSQRT Sd/Dd, Sn/Dn (opcode 0b000011): a single SQRTSS (FP32) / SQRTSD
  // (FP64). x86 SQRTSS/SQRTSD compute the exact IEEE-754 square root with
  // round-to-nearest-even, matching ARM FSQRT under the default FPCR rounding
  // mode, and propagate NaN/-Inf per the Intel SDM identically to ARM. Mirrors
  // lite_translator.h::FpDataProc1's Sqrtss/Sqrtsd arms. Only lane 0 is read
  // and SetVRegScalar commits only lane 0, so the scalar op is exact.
  if (args.opcode == 0b000011) {
    MachineReg src = GetVRegScalar(args.rn, is_double).machine_reg();
    MachineReg result = AllocZeroedSimdReg().machine_reg();
    if (host_platform::kHasAVX) {
      result = is_double ? std::get<0>(Gen<x86_64::VsqrtsdXRegXRegXReg>(result, src))
                         : std::get<0>(Gen<x86_64::VsqrtssXRegXRegXReg>(result, src));
    } else if (is_double) {
      GenRaw<x86_64::SqrtsdXRegXReg>(result, src);
    } else {
      GenRaw<x86_64::SqrtssXRegXReg>(result, src);
    }
    EmitDefaultNaNFix(
        FpRegister{result}, FpRegister{src}, FpRegister{src}, is_double, /*is_scalar=*/true);
    SetVRegScalar(args.rd, FpRegister{result}, is_double);
    return;
  }

  // ROUND bit 3 suppresses inexact. Only FRINTX leaves it clear.
  {
    int8_t round_imm = 0;
    bool is_frint = true;
    switch (args.opcode) {
      case 0b001100: break;                            // FRINTA
      case 0b001000: round_imm = int8_t{0x08}; break;  // FRINTN (nearest-even)
      case 0b001001: round_imm = int8_t{0x0A}; break;  // FRINTP (toward +inf)
      case 0b001010: round_imm = int8_t{0x09}; break;  // FRINTM (toward -inf)
      case 0b001011: round_imm = int8_t{0x0B}; break;  // FRINTZ (toward zero)
      case 0b001110: round_imm = int8_t{0x04}; break;  // FRINTX (FPCR.RMode)
      case 0b001111: round_imm = int8_t{0x0C}; break;  // FRINTI (SAE+FPCR.RMode)
      default: is_frint = false; break;
    }
    if (is_frint) {
      FpRegister val = GetVRegScalar(args.rn, is_double);
      MachineReg x = val.machine_reg();
      // GetVRegScalar reads 64 bits even for S. Do not round an unrelated
      // lane (it may be a signaling NaN or raise inexact).
      if (!is_double) GenRaw<x86_64::PshufdXRegXRegImm>(x, x, int8_t{0});
      if (args.opcode == 0b001100) {
        if (is_double) GenRaw<x86_64::PshufdXRegXRegImm>(x, x, int8_t{0x44});
        EmitFrinta(val, is_double);
      } else if (is_double) {
        GenRaw<x86_64::RoundsdXRegXRegImm>(x, x, round_imm)->set_has_side_effects();
      } else {
        GenRaw<x86_64::RoundpsXRegXRegImm>(x, x, round_imm)->set_has_side_effects();
      }
      SetVRegScalar(args.rd, val, is_double);
      return;
    }
  }

  // FMOV / FABS / FNEG only. Anything else bails.
  if (args.opcode != 0b000000 && args.opcode != 0b000001 && args.opcode != 0b000010) {
    UndefinedReturningVoid();
    return;
  }

  FpRegister val = GetVRegScalar(args.rn, is_double);

  if (args.opcode != 0b000000) {
    // Build the sign mask in a GP register (a fresh immediate, never a
    // forwarded guest-context value, so the GP->XMM move is conflict-free),
    // move it into an XMM, then PAND (FABS: clear sign) / XORPD (FNEG: flip
    // sign). FP32 masks live in the low 32 bits; lanes above 0 are irrelevant
    // because SetVRegScalar only commits lane 0.
    FpRegister mask = AllocTempSimdReg();
    if (is_double) {
      uint64_t m = (args.opcode == 0b000001) ? 0x7FFFFFFFFFFFFFFFULL : 0x8000000000000000ULL;
      Register gm = std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(m)));
      GenRaw<x86_64::MovqXRegReg>(mask.machine_reg(), gm);
    } else {
      uint32_t m = (args.opcode == 0b000001) ? 0x7FFFFFFFu : 0x80000000u;
      Register gm = std::get<0>(Gen<x86_64::MovlRegImm>(static_cast<int32_t>(m)));
      GenRaw<x86_64::MovdXRegReg>(mask.machine_reg(), gm);
    }
    if (args.opcode == 0b000001) {  // FABS
      GenRaw<x86_64::PandXRegXReg>(val.machine_reg(), mask.machine_reg());
    } else {  // FNEG
      GenRaw<x86_64::XorpdXRegXReg>(val.machine_reg(), mask.machine_reg());
    }
  }
  SetVRegScalar(args.rd, val, is_double);
}

// FADD/FSUB/FMUL/FDIV for FP32 (ftype=00) and FP64 (ftype=01), lowered through
// the guest-agnostic intrinsic layer (InlineIntrinsicForHeavyOptimizer ->
// FXxxHostRounding -> SSE ADDSS/ADDSD/... per machine_ir_intrinsic_binding.json).
// Host default rounding is round-to-nearest, matching ARM FPCR.RMode=0.
//
// FPSR note: heavy-optimizer FP regions do NOT yet accumulate FPSR exception
// bits into cpu.emulated_fpsr (the FeGetExceptions/FeSetExceptions intrinsics
// are riscv64-only macro defs and convert to the RISC-V exception bit layout,
// not ARM's). FP *results* are correct without this; MRS-of-FPSR bails to the
// lite translator/interpreter, which maintains the flags. This is a follow-up.
//
// FMUL/FDIV/FADD/FSUB, FMAX/FMIN/FMAXNM/FMINNM (opcode 0b0100..0b0111), and
// FNMUL (0b1000) are wired here. FP16 (ftype=0b11) and the reserved ftype=0b10
// bail: their intrinsics/SSE ops are not available in this tier.
void HeavyOptimizerFrontend::FpDataProc2Lowering(const Decoder::FpDataProc2Args& args) {
  if (!success()) {
    return;
  }
  if (args.ftype == 0b10) {
    UndefinedReturningVoid(BailReason::kUnsupportedFpType);
    return;
  }
  if (args.ftype == 0b11) {
    // HalfBinary handles half arithmetic. Keep min/max on its existing path.
    if (!host_platform::kHasF16C || args.opcode < 4 || args.opcode > 7) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister n = EmitWidenHalfToF32(args.rn);
    FpRegister m = EmitWidenHalfToF32(args.rm);
    FpRegister result = EmitArmFpMinMax(n,
                                         m,
                                         /*is_max=*/args.opcode == 0b0100 || args.opcode == 0b0110,
                                         /*is_nm=*/args.opcode >= 0b0110,
                                         /*is_double=*/false);
    EmitNarrowF32ToHalfAndStore(args.rd, result);
    return;
  }
  if (args.opcode > 0b1000) {
    // Opcodes above FNMUL (0b1000) are reserved.
    UndefinedReturningVoid();
    return;
  }
  const bool is_double = (args.ftype == 0b01);
  FpRegister src1 = GetVRegScalar(args.rn, is_double);
  FpRegister src2 = GetVRegScalar(args.rm, is_double);

  // FMAX/FMIN/FMAXNM/FMINNM (0b0100..0b0111), behind their NaN guard.
  if (args.opcode >= 0b0100 && args.opcode <= 0b0111) {
    const bool is_max = (args.opcode == 0b0100 || args.opcode == 0b0110);
    FpRegister result = EmitNaNFreeFpMinMax(src1, src2, is_max, is_double, /*is_scalar=*/true);
    SetVRegScalar(args.rd, result, is_double);
    return;
  }

  FpRegister result = AllocTempSimdReg();
  if (is_double) {
    switch (args.opcode) {
      case 0b0000:  // FMUL
      case 0b1000:  // FNMUL: -(n * m) — negate the product below.
        result = EmitFpBinop<&intrinsics::FMul<Float64>>(src1, src2);
        break;
      case 0b0001:  // FDIV
        result = EmitFpBinop<&intrinsics::FDiv<Float64>>(src1, src2);
        break;
      case 0b0010:  // FADD
        result = EmitFpBinop<&intrinsics::FAdd<Float64>>(src1, src2);
        break;
      case 0b0011:  // FSUB
        result = EmitFpBinop<&intrinsics::FSub<Float64>>(src1, src2);
        break;
    }
  } else {
    switch (args.opcode) {
      case 0b0000:  // FMUL
      case 0b1000:  // FNMUL: -(n * m) — negate the product below.
        result = EmitFpBinop<&intrinsics::FMul<Float32>>(src1, src2);
        break;
      case 0b0001:  // FDIV
        result = EmitFpBinop<&intrinsics::FDiv<Float32>>(src1, src2);
        break;
      case 0b0010:  // FADD
        result = EmitFpBinop<&intrinsics::FAdd<Float32>>(src1, src2);
        break;
      case 0b0011:  // FSUB
        result = EmitFpBinop<&intrinsics::FSub<Float32>>(src1, src2);
        break;
    }
  }
  if (args.opcode == 0b1000) {
    // FNMUL: flip the sign bit of the product. Build the sign mask in a fresh
    // GP register (never a forwarded guest value, so the GP->XMM move is
    // conflict-free), move it into an XMM, then XORPD. FP32 masks live in the
    // low 32 bits; upper lanes are irrelevant because SetVRegScalar commits
    // only lane 0. Mirrors lite_translator.h's FpDataProc2 FNMUL path.
    FpRegister sign = AllocTempSimdReg();
    if (is_double) {
      Register gs = std::get<0>(Gen<x86_64::MovqRegImm>(
          static_cast<int64_t>(0x8000000000000000ULL)));
      GenRaw<x86_64::MovqXRegReg>(sign.machine_reg(), gs);
    } else {
      Register gs = std::get<0>(Gen<x86_64::MovlRegImm>(
          static_cast<int32_t>(0x80000000u)));
      GenRaw<x86_64::MovdXRegReg>(sign.machine_reg(), gs);
    }
    GenRaw<x86_64::XorpdXRegXReg>(result.machine_reg(), sign.machine_reg());
  } else if (args.opcode == 0b0001) {  // FDIV
    EmitDefaultNaNFix(result, src1, src2, is_double, /*is_scalar=*/true);
  }
  SetVRegScalar(args.rd, result, is_double);
}

void HeavyOptimizerFrontend::EmitSoftFcmla(uint32_t args) {
  auto load = [&](unsigned reg) { return GetVRegVector(reg & 31, true).machine_reg(); };
  auto operands = std::tuple{x86_64::kMachineRegRBP, args, load(args), load(args >> 5),
                             load(args >> 10)};
  auto [call, result] =
      builder_.GenCallImm(&AccumulateFcmla, GetFlagsRegister(), operands, "AccumulateFcmla");
  builder_.GenSetSimd<16>(GetVRegOffset(args & 31), result[0]);
}

// Same guard as LiteTranslator::EmitFcmla. Inputs at least 2^-40 (S)
// or 2^-459 (D) have products that are multiples of the minimum normal.
// Zero is no small input, including with FPCR.FZ set.
Register HeavyOptimizerFrontend::EmitSmallFmaInputs(FpRegister a,
                                                    FpRegister n,
                                                    FpRegister m,
                                                    bool is_double) {
  MachineReg bias = AllocZeroedSimdReg().machine_reg();
  GenRaw<x86_64::PcmpeqdXRegXReg>(bias, bias);
  if (is_double) GenRaw<x86_64::PsrlqXRegImm>(bias, int8_t{1});
  else GenRaw<x86_64::PsrldXRegImm>(bias, int8_t{1});
  auto magnitude = [&](FpRegister x) {
    MachineReg r = CopySimd(x).machine_reg();
    if (is_double) {
      GenRaw<x86_64::PaddqXRegXReg>(r, r);
      GenRaw<x86_64::PaddqXRegXReg>(r, bias);
    } else {
      GenRaw<x86_64::PadddXRegXReg>(r, r);
      GenRaw<x86_64::PadddXRegXReg>(r, bias);
    }
    return r;
  };
  MachineReg minimum = magnitude(n);
  GenRaw<x86_64::PminsdXRegXReg>(minimum, magnitude(m));
  GenRaw<x86_64::PminsdXRegXReg>(minimum, magnitude(a));
  Register limit = std::get<0>(Gen<x86_64::MovlRegImm>(is_double ? -0x39800001 : -0x29000001));
  MachineReg mask = AllocTempSimdReg().machine_reg();
  GenRaw<x86_64::MovdXRegReg>(mask, limit);
  GenRaw<x86_64::PshufdXRegXRegImm>(mask, mask, int8_t{0});
  GenRaw<x86_64::PcmpgtdXRegXReg>(mask, minimum);
  return is_double ? std::get<0>(Gen<x86_64::MovmskpdRegXReg>(mask))
                   : std::get<0>(Gen<x86_64::MovmskpsRegXReg>(mask));
}

void HeavyOptimizerFrontend::EmitFcmla(FpRegister d,
                                       FpRegister n,
                                       FpRegister m,
                                       bool is_double,
                                       bool q) {
  if (!q) {
    for (FpRegister r : {n, m, d}) {
      GenRaw<x86_64::MovqXRegXReg>(r.machine_reg(), r.machine_reg());
    }
  }
  Register bits = EmitSmallFmaInputs(d, n, m, is_double);
  Register flags = std::get<0>(Gen<x86_64::TestlRegReg>(bits, bits));
  EmitInterpretExit(x86_64::Assembler::Condition::kNotZero, flags);

  if (is_double) {
    GenRaw<x86_64::Vfmadd231pdXRegXRegXReg>(d.machine_reg(), n.machine_reg(), m.machine_reg());
    GenRaw<x86_64::CmpunordpdXRegXReg>(n.machine_reg(), d.machine_reg());
  } else {
    GenRaw<x86_64::Vfmadd231psXRegXRegXReg>(d.machine_reg(), n.machine_reg(), m.machine_reg());
    GenRaw<x86_64::CmpunordpsXRegXReg>(n.machine_reg(), d.machine_reg());
  }
  EmitInterpretExit(x86_64::Assembler::Condition::kNotZero, TestNaNMask(n, 16));
}

void HeavyOptimizerFrontend::AdvSimdFcma(const Decoder::FcmaArgs& args) {
  if (!success()) {
    return;
  }
  if (args.opcode == Decoder::FcmaOpcode::kFcmla && args.size >= 2 && !host_platform::kHasFMA) {
    return EmitSoftFcmla(PackFcmlaArgs(args));
  }
  if (args.size != 0b10 && args.size != 0b11) {
    UndefinedReturningVoid();
    return;
  }
  const int32_t vn_off = GetVRegOffset(args.rn);
  const int32_t vm_off = GetVRegOffset(args.rm);
  const int32_t vd_off = GetVRegOffset(args.rd);
  const bool is_fcmla = (args.opcode == Decoder::FcmaOpcode::kFcmla);

  if (args.size == 0b11) {
    // FP64 (.2D, Q=1 only — decoder rejects Q=0). One complex pair (lane0=re,
    // lane1=im), 8 bytes/lane. Same rotation algebra as the FP32 path with FP64
    // ops. Mirrors lite_translator_simd_fp_misc.inc's FP64 AdvSimdFcma: SHUFPD 0x01
    // swaps the two doubles; SHUFPD 0x00/0x03 broadcasts lane 0/1; PSRLDQ/PSLLDQ 8
    // builds the single-pair 8-byte lane mask.
    FpRegister xn = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);

    // Sign-bit mask for 64-bit FP lanes: [0x8000000000000000]*2. A self-Pcmpeq must
    // start from a zeroed reg to avoid a use-before-def lifetime check.
    FpRegister sign = AllocZeroedSimdReg();
    GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
    GenRaw<x86_64::PsllqXRegImm>(sign.machine_reg(), int8_t{63});

    // Negate exactly the real (lane0) or imag (lane1) 64-bit slot, then XOR into xm.
    auto negate_lane = [&](bool negate_real) {
      FpRegister lane = AllocZeroedSimdReg();
      GenRaw<x86_64::PcmpeqdXRegXReg>(lane.machine_reg(), lane.machine_reg());
      if (negate_real) {
        GenRaw<x86_64::PsrldqXRegImm>(lane.machine_reg(), int8_t{8});  // lane0
      } else {
        GenRaw<x86_64::PslldqXRegImm>(lane.machine_reg(), int8_t{8});  // lane1
      }
      GenRaw<x86_64::PandXRegXReg>(sign.machine_reg(), lane.machine_reg());
      GenRaw<x86_64::XorpdXRegXReg>(xm.machine_reg(), sign.machine_reg());
    };

    FpRegister result;
    if (!is_fcmla) {
      // FCADD: pair-swap Vm (SHUFPD 0x01 -> [im, re]); rot==0 (#90) negates real,
      // rot==1 (#270) negates imag; then Vn + Vm_xformed.
      GenRaw<x86_64::ShufpdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), int8_t{0x01});
      negate_lane(/*negate_real=*/args.rot == 0);
      GenRaw<x86_64::AddpdXRegXReg>(xn.machine_reg(), xm.machine_reg());
      result = xn;
    } else {
      // FCMLA: result = Vd + broadcast(Vn) * Vm_xformed.
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
      switch (args.rot) {
        case 0:
          break;
        case 1:  // swap + negate real
          GenRaw<x86_64::ShufpdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), int8_t{0x01});
          negate_lane(/*negate_real=*/true);
          break;
        case 2:  // negate both lanes
          GenRaw<x86_64::XorpdXRegXReg>(xm.machine_reg(), sign.machine_reg());
          break;
        default:  // rot == 3: swap + negate imag
          GenRaw<x86_64::ShufpdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), int8_t{0x01});
          negate_lane(/*negate_real=*/false);
          break;
      }
      // Broadcast n_re (rot 0/2, SHUFPD 0x00) or n_im (rot 1/3, SHUFPD 0x03).
      const int8_t bcast =
          (args.rot == 0 || args.rot == 2) ? int8_t{0x00} : int8_t{0x03};
      GenRaw<x86_64::ShufpdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), bcast);
      EmitFcmla(xd, xn, xm, /*is_double=*/true, args.q);
      result = xd;
    }
    // FP64 is always Q=1; SetVRegFull(q=true) stores the full 128 bits.
    SetVRegFull(args.rd, result, args.q);
    return;
  }

  FpRegister xn = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
  FpRegister xm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);

  // Sign-bit mask [0x80000000]*4. A self-Pcmpeq must start from a zeroed reg to
  // avoid a use-before-def lifetime check on a fresh temp.
  FpRegister sign = AllocZeroedSimdReg();
  GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
  GenRaw<x86_64::PslldXRegImm>(sign.machine_reg(), int8_t{31});

  // Negate exactly the lanes selected by a [-1] mask shifted into either the
  // real (lanes 0,2) or imag (lanes 1,3) 32-bit slots, then XOR into Vm.
  auto negate_lanes = [&](bool negate_real) {
    FpRegister lane = AllocZeroedSimdReg();
    GenRaw<x86_64::PcmpeqdXRegXReg>(lane.machine_reg(), lane.machine_reg());
    if (negate_real) {
      GenRaw<x86_64::PsrlqXRegImm>(lane.machine_reg(), int8_t{32});  // lanes 0,2
    } else {
      GenRaw<x86_64::PsllqXRegImm>(lane.machine_reg(), int8_t{32});  // lanes 1,3
    }
    GenRaw<x86_64::PandXRegXReg>(sign.machine_reg(), lane.machine_reg());
    GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), sign.machine_reg());
  };

  FpRegister result;
  if (!is_fcmla) {
    // FCADD: swap real/imag of Vm; rot==0 (#90) negates real, rot==1 (#270)
    // negates imag; then Vn + Vm_xformed.
    GenRaw<x86_64::ShufpsXRegXRegImm>(
        xm.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0xB1));
    negate_lanes(/*negate_real=*/args.rot == 0);
    GenRaw<x86_64::AddpsXRegXReg>(xn.machine_reg(), xm.machine_reg());
    result = xn;
  } else {
    // FCMLA: result = Vd + broadcast(Vn) * Vm_xformed.
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
    switch (args.rot) {
      case 0:
        break;
      case 1:  // swap + negate real
        GenRaw<x86_64::ShufpsXRegXRegImm>(
            xm.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0xB1));
        negate_lanes(/*negate_real=*/true);
        break;
      case 2:  // negate both lanes
        GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), sign.machine_reg());
        break;
      default:  // rot == 3: swap + negate imag
        GenRaw<x86_64::ShufpsXRegXRegImm>(
            xm.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0xB1));
        negate_lanes(/*negate_real=*/false);
        break;
    }
    // Broadcast n_re (rot 0/2, PSHUFD 0xA0) or n_im (rot 1/3, PSHUFD 0xF5).
    const int8_t bcast = (args.rot == 0 || args.rot == 2) ? static_cast<int8_t>(0xA0)
                                                          : static_cast<int8_t>(0xF5);
    FpRegister n_bcast =
        FpRegister{std::get<0>(Gen<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), bcast))};
    EmitFcmla(xd, n_bcast, xm, /*is_double=*/false, args.q);
    result = xd;
  }

  // Q=0 (.2s): zero the upper 64 bits of Vd (D-form).
  if (!args.q) {
    FpRegister lane = AllocZeroedSimdReg();
    GenRaw<x86_64::PcmpeqdXRegXReg>(lane.machine_reg(), lane.machine_reg());
    GenRaw<x86_64::PsrldqXRegImm>(lane.machine_reg(), int8_t{8});
    GenRaw<x86_64::PandXRegXReg>(result.machine_reg(), lane.machine_reg());
  }
  builder_.GenSetSimd<16>(vd_off, result.machine_reg());
}

// FCMLA by-element (Armv8.3-FCMA), FP32 (.4s, Q=1) only. Mirrors the FP32 branch
// of lite_translator_simd_fp_misc.inc's AdvSimdFcmaIdx and the vector
// AdvSimdFcma FCMLA path above, adding a one-PSHUFD broadcast of the indexed
// complex pair (Vm.s[2*index], Vm.s[2*index+1]) before the per-rotation Vm
// transform. FP16 (size==0b01, needs an F16C round-trip) and the reserved
// size values bail to the lite tier, which handles them — matching AdvSimdFcma.
void HeavyOptimizerFrontend::AdvSimdFcmaIdx(const Decoder::FcmaIdxArgs& args) {
  if (!success()) {
    return;
  }
  if (args.size == 2 && !host_platform::kHasFMA) {
    return EmitSoftFcmla(PackFcmlaArgs(args, args.index + 1));
  }
  if (args.size != 0b10) {
    UndefinedReturningVoid();
    return;
  }
  const int32_t vn_off = GetVRegOffset(args.rn);
  const int32_t vm_off = GetVRegOffset(args.rm);
  const int32_t vd_off = GetVRegOffset(args.rd);

  FpRegister xn = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
  FpRegister xm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
  FpRegister xd = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);

  // Broadcast the indexed complex pair across both pair slots:
  //   index==0 -> imm 0x44 = [s0,s1,s0,s1];  index==1 -> imm 0xEE = [s2,s3,s2,s3].
  xm = FpRegister{std::get<0>(Gen<x86_64::PshufdXRegXRegImm>(
      xm.machine_reg(), static_cast<int8_t>(args.index == 0 ? 0x44 : 0xEE)))};

  // Sign-bit mask [0x80000000]*4 (self-Pcmpeq off a zeroed reg to satisfy the
  // use-before-def lifetime check on a fresh temp).
  FpRegister sign = AllocZeroedSimdReg();
  GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
  GenRaw<x86_64::PslldXRegImm>(sign.machine_reg(), int8_t{31});

  // Negate the real (lanes 0,2) or imag (lanes 1,3) 32-bit slots of Vm.
  auto negate_lanes = [&](bool negate_real) {
    FpRegister lane = AllocZeroedSimdReg();
    GenRaw<x86_64::PcmpeqdXRegXReg>(lane.machine_reg(), lane.machine_reg());
    if (negate_real) {
      GenRaw<x86_64::PsrlqXRegImm>(lane.machine_reg(), int8_t{32});  // lanes 0,2
    } else {
      GenRaw<x86_64::PsllqXRegImm>(lane.machine_reg(), int8_t{32});  // lanes 1,3
    }
    GenRaw<x86_64::PandXRegXReg>(sign.machine_reg(), lane.machine_reg());
    GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), sign.machine_reg());
  };

  switch (args.rot) {
    case 0:
      break;
    case 1:  // swap pair + negate real
      GenRaw<x86_64::ShufpsXRegXRegImm>(
          xm.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0xB1));
      negate_lanes(/*negate_real=*/true);
      break;
    case 2:  // negate both lanes
      GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), sign.machine_reg());
      break;
    default:  // rot == 3: swap pair + negate imag
      GenRaw<x86_64::ShufpsXRegXRegImm>(
          xm.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0xB1));
      negate_lanes(/*negate_real=*/false);
      break;
  }

  // Broadcast n_re (rot 0/2, PSHUFD 0xA0) or n_im (rot 1/3, PSHUFD 0xF5).
  const int8_t bcast = (args.rot == 0 || args.rot == 2) ? static_cast<int8_t>(0xA0)
                                                        : static_cast<int8_t>(0xF5);
  FpRegister n_bcast =
      FpRegister{std::get<0>(Gen<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), bcast))};
  EmitFcmla(xd, n_bcast, xm, /*is_double=*/false, args.q);
  // FP32-indexed FCMLA mandates Q=1 (decoder rejects Q=0), so no D-form clear.
  builder_.GenSetSimd<16>(vd_off, xd.machine_reg());
}

void HeavyOptimizerFrontend::Fhm(const Decoder::FhmArgs& args) {
  if (!success()) return;
  auto load = [&](unsigned reg) { return GetVRegVector(reg, true).machine_reg(); };
  auto operands = std::tuple{x86_64::kMachineRegRBP, std::bit_cast<uint32_t>(args),
                             load(args.rd), load(args.rn), load(args.rm)};
  auto [call, result] =
      builder_.GenCallImm(&AccumulateFhm, GetFlagsRegister(), operands, "AccumulateFhm");
  SetVRegFull(args.rd, FpRegister{result[0]}, true);
}

void HeavyOptimizerFrontend::AdvSimdBf16ThreeSame(const Decoder::Bf16ThreeSameArgs& args) {
  if (!success()) {
    return;
  }
  // Even a .2S indexed BFDOT can select a pair from the high half of Vm.
  auto load = [&](unsigned reg) { return GetVRegVector(reg, true).machine_reg(); };
  auto operands = std::tuple{x86_64::kMachineRegRBP, PackBf16Args(args),
                             load(args.rd), load(args.rn), load(args.rm)};
  auto [call, result] =
      builder_.GenCallImm(&AccumulateBf16, GetFlagsRegister(), operands, "AccumulateBf16");
  builder_.GenSetSimd<16>(GetVRegOffset(args.rd), result[0]);
}

// I8MM 8-bit matrix multiply-accumulate SMMLA/UMMLA/USMMLA (Q=1 only). Vd is a
// 2x2 int32 matrix, Vn/Vm hold 2 rows of 8 int8. Output lane (2i+j) +=
// dot(Vn row i, Vm row j) over 8 bytes. Mirrors lite's AdvSimdMatMul: widen each
// 8-byte row to 8x int16 (sign per operand — an unsigned byte < 32768 keeps
// PMADDWD's signed 16x16 multiply correct), PMADDWD each (row,col) pairing, then
// three PHADDDs fold the four partial vectors into [d00, d01, d10, d11].
void HeavyOptimizerFrontend::AdvSimdMatMul(const Decoder::MatMulArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::MatMulOpcode;
  const bool n_signed = (args.opcode == Op::kSmmla);
  const bool m_signed = (args.opcode == Op::kSmmla || args.opcode == Op::kUsmmla);
  const int32_t vn_off = GetVRegOffset(args.rn);
  const int32_t vm_off = GetVRegOffset(args.rm);
  const int32_t vd_off = GetVRegOffset(args.rd);

  FpRegister vn = AllocTempSimdReg();
  builder_.GenGetSimd<16>(vn.machine_reg(), vn_off);
  FpRegister vm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(vm.machine_reg(), vm_off);

  // Widen the low 8 bytes of `src` to 8x int16.
  auto widen = [&](FpRegister src, bool is_signed) -> FpRegister {
    if (is_signed) {
      return FpRegister{std::get<0>(Gen<x86_64::PmovsxbwXRegXReg>(src.machine_reg()))};
    }
    return FpRegister{std::get<0>(Gen<x86_64::PmovzxbwXRegXReg>(src.machine_reg()))};
  };
  auto high_half = [&](FpRegister src) -> FpRegister {
    return FpRegister{std::get<0>(
        Gen<x86_64::PshufdXRegXRegImm>(src.machine_reg(), static_cast<int8_t>(0x0E)))};
  };

  FpRegister n0 = widen(vn, n_signed);              // Vn row 0
  FpRegister n1 = widen(high_half(vn), n_signed);   // Vn row 1
  FpRegister m0 = widen(vm, m_signed);              // Vm row 0
  FpRegister m1 = widen(high_half(vm), m_signed);   // Vm row 1

  // p00, p01, p10, p11 (each PMADDWD gives 4 partial int32; PHADDD folds later).
  FpRegister a = FpRegister{std::get<0>(Gen<x86_64::MovdqaXRegXReg>(n0.machine_reg()))};
  GenRaw<x86_64::PmaddwdXRegXReg>(a.machine_reg(), m0.machine_reg());  // p00
  FpRegister b = FpRegister{std::get<0>(Gen<x86_64::MovdqaXRegXReg>(n0.machine_reg()))};
  GenRaw<x86_64::PmaddwdXRegXReg>(b.machine_reg(), m1.machine_reg());  // p01
  FpRegister c = FpRegister{std::get<0>(Gen<x86_64::MovdqaXRegXReg>(n1.machine_reg()))};
  GenRaw<x86_64::PmaddwdXRegXReg>(c.machine_reg(), m0.machine_reg());   // p10
  GenRaw<x86_64::PmaddwdXRegXReg>(n1.machine_reg(), m1.machine_reg());  // p11 (in place)

  GenRaw<x86_64::PhadddXRegXReg>(a.machine_reg(), b.machine_reg());   // pair-sums p00|p01
  GenRaw<x86_64::PhadddXRegXReg>(c.machine_reg(), n1.machine_reg());  // pair-sums p10|p11
  GenRaw<x86_64::PhadddXRegXReg>(a.machine_reg(), c.machine_reg());   // [d00,d01,d10,d11]

  FpRegister vd = AllocTempSimdReg();
  builder_.GenGetSimd<16>(vd.machine_reg(), vd_off);
  GenRaw<x86_64::PadddXRegXReg>(a.machine_reg(), vd.machine_reg());
  builder_.GenSetSimd<16>(vd_off, a.machine_reg());
}

// SDOT/UDOT (and the I8MM mixed-sign USDOT/SUDOT) 8-bit dot product. Each output
// int32 lane is the sum of 4 signed/unsigned byte products accumulated into Vd.
// Mirrors lite_translator_simd_fp_misc.inc's AdvSimdDotProduct: widen bytes to
// int16 (PMOVSXBW/PMOVZXBW; an unsigned byte stays < 32768 so PMADDWD's signed
// 16x16 multiply gives correct mixed-sign products), PMADDWD to pair-multiply-add,
// PHADDD to fold adjacent pairs into the 4 (or 2) lanes, then accumulate into Vd.
void HeavyOptimizerFrontend::AdvSimdDotProduct(const Decoder::DotProductArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::DotProductOpcode;
  const bool n_signed = (args.opcode == Op::kSdot || args.opcode == Op::kSdotIdx ||
                         args.opcode == Op::kSudotIdx);
  const bool m_signed = (args.opcode == Op::kSdot || args.opcode == Op::kSdotIdx ||
                         args.opcode == Op::kUsdot || args.opcode == Op::kUsdotIdx);
  const bool is_indexed = (args.opcode == Op::kSdotIdx || args.opcode == Op::kUdotIdx ||
                           args.opcode == Op::kUsdotIdx || args.opcode == Op::kSudotIdx);
  const int32_t vn_off = GetVRegOffset(args.rn);
  const int32_t vm_off = GetVRegOffset(args.rm);
  const int32_t vd_off = GetVRegOffset(args.rd);

  FpRegister vn = AllocTempSimdReg();
  builder_.GenGetSimd<16>(vn.machine_reg(), vn_off);
  FpRegister vm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(vm.machine_reg(), vm_off);

  // Widen the low 8 bytes of `src` to 8x int16.
  auto widen = [&](FpRegister src, bool is_signed) -> FpRegister {
    if (is_signed) {
      return FpRegister{std::get<0>(Gen<x86_64::PmovsxbwXRegXReg>(src.machine_reg()))};
    }
    return FpRegister{std::get<0>(Gen<x86_64::PmovzxbwXRegXReg>(src.machine_reg()))};
  };
  // Move the high 8 bytes of `src` into the low 8 bytes of a fresh reg (PSHUFD
  // 0x0E puts the high 64 bits into the low 64).
  auto high_half = [&](FpRegister src) -> FpRegister {
    return FpRegister{std::get<0>(
        Gen<x86_64::PshufdXRegXRegImm>(src.machine_reg(), static_cast<int8_t>(0x0E)))};
  };

  // Widened Vm low operand. The indexed form broadcasts dword `index` (PSHUFD
  // with imm = index replicated into all four 2-bit selectors) before widening.
  FpRegister m_lo;
  if (is_indexed) {
    FpRegister m_bcast = FpRegister{std::get<0>(Gen<x86_64::PshufdXRegXRegImm>(
        vm.machine_reg(), static_cast<int8_t>(args.index * 0x55)))};
    m_lo = widen(m_bcast, m_signed);
  } else {
    m_lo = widen(vm, m_signed);
  }
  FpRegister n_lo = widen(vn, n_signed);
  GenRaw<x86_64::PmaddwdXRegXReg>(n_lo.machine_reg(), m_lo.machine_reg());

  if (args.q) {
    FpRegister n_hi = widen(high_half(vn), n_signed);
    FpRegister m_hi = is_indexed ? m_lo : widen(high_half(vm), m_signed);
    GenRaw<x86_64::PmaddwdXRegXReg>(n_hi.machine_reg(), m_hi.machine_reg());
    // Fold adjacent int32 pairs: lanes become [n_lo01, n_lo23, n_hi01, n_hi23].
    GenRaw<x86_64::PhadddXRegXReg>(n_lo.machine_reg(), n_hi.machine_reg());
    FpRegister vd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(vd.machine_reg(), vd_off);
    GenRaw<x86_64::PadddXRegXReg>(n_lo.machine_reg(), vd.machine_reg());
    builder_.GenSetSimd<16>(vd_off, n_lo.machine_reg());
  } else {
    // .2s: only 2 lanes. PHADDD n_lo,n_lo folds the low half into [p01, p23, ..].
    GenRaw<x86_64::PhadddXRegXReg>(n_lo.machine_reg(), n_lo.machine_reg());
    FpRegister vd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(vd.machine_reg(), vd_off);
    GenRaw<x86_64::PadddXRegXReg>(n_lo.machine_reg(), vd.machine_reg());
    // D-form zeroes the upper 64 bits of Vd; PUNPCKLQDQ with a zeroed reg keeps
    // the low 64 (the 2 result lanes) and clears the high 64.
    FpRegister zero = AllocZeroedSimdReg();
    GenRaw<x86_64::PunpcklqdqXRegXReg>(n_lo.machine_reg(), zero.machine_reg());
    builder_.GenSetSimd<16>(vd_off, n_lo.machine_reg());
  }
}

// AdvSIMD modified immediate: MOVI / MVNI / vector FMOV (replace forms) and
// ORR / BIC (vector, immediate) (read-modify-write forms). The 128-bit value
// is a pure function of (op, cmode, abc, defgh, q) via AdvSIMDExpandImm, so it
// is computed at translation time (ExpandSimdModifiedImmJit, shared with the
// lite translator) and materialized into V[rd].
//
// Materialization goes through a GP reg (MOVD or MOVQ) and repeats the value in
// the upper lanes. For the D-form (Q==0) the upper half stays zero, matching ARM64
// 64-bit-vector write semantics. The commit is a single 16-byte MOVDQA store at
// the v[rd] displacement (GenSetSimd<16>). Mirrors lite_translator.h::Simd-
// ModifiedImm. Bails (FP16 vector FMOV / reserved cmodes) never reach here:
// the decoder rejects them upstream, and the lite tier handles whatever does.
void HeavyOptimizerFrontend::SimdModifiedImm(const Decoder::SimdModifiedImmArgs& args) {
  if (!success()) {
    return;
  }
  const uint8_t cmode = args.cmode;
  // ORR/BIC (vector, immediate): cmode<0>==1 and cmode<3:2>!=11. These read-
  // modify-write V[rd] with the MOVI-style (op=0) expanded immediate: ORR
  // (op=0) sets bits, BIC (op=1) clears them.
  const bool is_orr_bic = (cmode & 1) && ((cmode & 0b1100) != 0b1100);
  __uint128_t value =
      is_orr_bic
          ? ExpandSimdModifiedImmJit(0, cmode, args.abc, args.defgh, args.q)
          : ExpandSimdModifiedImmJit(args.op, cmode, args.abc, args.defgh, args.q);
  // Q==1 repeats the low 64 bits, Q==0 zeroes the upper 64 of V[rd].
  const uint64_t lo = static_cast<uint64_t>(value);
  const int32_t off = GetVRegOffset(args.rd);

  FpRegister ximm;
  if (lo == 0) {
    ximm = AllocZeroedSimdReg();
  } else if (args.q && lo == ~uint64_t{0}) {
    ximm = AllocOnesSimdReg();
  } else if (const auto lane = static_cast<uint32_t>(lo); args.q && lo >> 32 == lane) {
    ximm = AllocTempSimdReg();
    GenRaw<x86_64::MovdXRegReg>(ximm.machine_reg(), GetImm(lane));
    GenRaw<x86_64::PshufdXRegXRegImm>(ximm.machine_reg(), ximm.machine_reg(), int8_t{0});
  } else {
    ximm = AllocTempSimdReg();
    GenRaw<x86_64::MovqXRegReg>(ximm.machine_reg(), GetImm(lo));
    if (args.q) {
      GenRaw<x86_64::PunpcklqdqXRegXReg>(ximm.machine_reg(), ximm.machine_reg());
    }
  }

  if (!is_orr_bic) {
    // MOVI / MVNI / FMOV: replace V[rd] with the constant.
    builder_.GenSetSimd<16>(off, ximm.machine_reg());
    return;
  }

  // ORR/BIC: load the full current V[rd], then OR (set) / AND-NOT (clear) the
  // immediate. The D-form zeroes the upper 64 bits in SetVRegFull: a guest
  // context get may be forwarded from an earlier full-width put, so the load
  // itself does not zero them.
  FpRegister xd = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xd.machine_reg(), off);
  if (args.op == 0) {
    GenRaw<x86_64::PorXRegXReg>(xd.machine_reg(), ximm.machine_reg());
    SetVRegFull(args.rd, xd, args.q);
  } else {
    // BIC: xd = ~imm & Vd. PANDN(dst, src) computes dst = ~dst & src, so with
    // dst=ximm, src=xd we get ~imm & Vd; the result lands in ximm.
    GenRaw<x86_64::PandnXRegXReg>(ximm.machine_reg(), xd.machine_reg());
    SetVRegFull(args.rd, ximm, args.q);
  }
}

void HeavyOptimizerFrontend::SimdLoadLiteral(const Decoder::SimdLoadLiteralArgs& args) {
  UndefinedReturningVoid();
  UNUSED_ARGS(args);
}

void HeavyOptimizerFrontend::EmitSimdLoadStoreNarrow(bool is_store,
                                                     Decoder::SimdLoadStoreSize size,
                                                     const x86_64::MemoryOperand& mem,
                                                     int32_t vreg_off) {
  const bool is_byte = (size == Decoder::SimdLoadStoreSize::k8bit);
  if (is_store) {
    FpRegister xmm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xmm.machine_reg(), vreg_off);
    Register data = std::get<0>(Gen<x86_64::MovdRegXReg>(xmm.machine_reg()));
    if (is_byte) {
      Gen<x86_64::MovbOpReg>(mem, data);
    } else {
      Gen<x86_64::MovwOpReg>(mem, data);
    }
    GenRecoveryBlockForLastInsn();
    return;
  }
  Register data = is_byte ? std::get<0>(Gen<x86_64::MovzxblRegOp>(mem))
                          : std::get<0>(Gen<x86_64::MovzxwlRegOp>(mem));
  GenRecoveryBlockForLastInsn();
  FpRegister xmm = AllocTempSimdReg();
  GenRaw<x86_64::MovdXRegReg>(xmm.machine_reg(), data);
  builder_.GenSetSimd<16>(vreg_off, xmm.machine_reg());
}

// LDR/STR (SIMD&FP, immediate): 128/64/32-bit (Q/D/S). A load zero-extends the
// rest of the 128-bit V[rt] (MOVSD/MOVSS already clear the unused lanes; the
// full 16-byte slot is then committed). The memory access uses the unaligned
// MOVDQU/MOVSD/MOVSS forms (guest memory is not 16-byte aligned) and a recovery
// block so a host fault is delivered to the guest signal handler. The V[rt]
// slot is 16-byte aligned, so its access uses GenGetSimd/GenSetSimd (MOVDQA).
// 8/16-bit (B/H) go through a GP register (EmitSimdLoadStoreNarrow). Mirrors
// lite_translator.h::SimdLoadStoreImm.
void HeavyOptimizerFrontend::SimdLoadStoreImm(const Decoder::SimdLoadStoreImmArgs& args, Register base) {
  if (!success()) {
    return;
  }
  EmitSimdLoadStore(args.is_store,
                    args.size,
                    args.rt,
                    {.base = ApplyTbi(base), .disp = static_cast<int32_t>(args.offset)});
}

void HeavyOptimizerFrontend::EmitSimdLoadStore(bool is_store,
                                               Decoder::SimdLoadStoreSize size,
                                               uint8_t rt,
                                               const x86_64::MemoryOperand& mem) {
  const int32_t vreg_off = GetVRegOffset(rt);
  if (size == Decoder::SimdLoadStoreSize::k8bit || size == Decoder::SimdLoadStoreSize::k16bit) {
    EmitSimdLoadStoreNarrow(is_store, size, mem, vreg_off);
    return;
  }
  FpRegister xmm = AllocTempSimdReg();
  if (is_store) {
    builder_.GenGetSimd<16>(xmm.machine_reg(), vreg_off);
    switch (size) {
      case Decoder::SimdLoadStoreSize::k128bit:
        GenRaw<x86_64::MovdquOpXReg>(mem, xmm.machine_reg());
        break;
      case Decoder::SimdLoadStoreSize::k64bit:
        GenRaw<x86_64::MovsdOpXReg>(mem, xmm.machine_reg());
        break;
      default:  // k32bit
        GenRaw<x86_64::MovssOpXReg>(mem, xmm.machine_reg());
        break;
    }
    GenRecoveryBlockForLastInsn();
  } else {
    switch (size) {
      case Decoder::SimdLoadStoreSize::k128bit:
        xmm = FpRegister{std::get<0>(Gen<x86_64::MovdquXRegOp>(mem))};
        break;
      case Decoder::SimdLoadStoreSize::k64bit:
        // MOVSD reg<-mem zero-extends the upper 64 bits of the XMM.
        xmm = FpRegister{std::get<0>(Gen<x86_64::MovsdXRegOp>(mem))};
        break;
      default:  // k32bit; MOVSS reg<-mem zero-extends the upper 96 bits.
        xmm = FpRegister{std::get<0>(Gen<x86_64::MovssXRegOp>(mem))};
        break;
    }
    GenRecoveryBlockForLastInsn();
    builder_.GenSetSimd<16>(vreg_off, xmm.machine_reg());
  }
}

// LDP/STP (SIMD&FP): 128-bit Q-pair, 64-bit D-pair, and 32-bit S-pair. The two
// elements sit at [addr + offset] and element_size (16/8/4) bytes after it. Each memory access
// is recovery-wrapped. A load zero-extends the unused lanes (MOVDQU is full
// width; MOVSD zeroes bits 127:64; MOVSS zeroes bits 127:32) and the full
// 16-byte v[] slot is committed so the guest register's upper bits read as
// zero. The 64/32-bit D/S pair is the ubiquitous callee-saved FP save/restore
// (ldp/stp d8-d15) in function prologues/epilogues. Mirrors
// lite_translator.h::SimdLoadStorePair.
void HeavyOptimizerFrontend::SimdLoadStorePair(const Decoder::SimdLoadStorePairArgs& args,
                                               Register addr,
                                               int32_t offset) {
  if (!success()) {
    return;
  }
  int32_t element_size;
  switch (args.size) {
    case Decoder::SimdLoadStoreSize::k128bit: element_size = 16; break;
    case Decoder::SimdLoadStoreSize::k64bit: element_size = 8; break;
    case Decoder::SimdLoadStoreSize::k32bit: element_size = 4; break;
    default:
      UndefinedReturningVoid();
      return;
  }
  const x86_64::MemoryOperand mem1{.base = ApplyTbi(addr), .disp = offset};
  const x86_64::MemoryOperand mem2{.base = mem1.base, .disp = offset + element_size};
  const int32_t v1_off = GetVRegOffset(args.rt1);
  const int32_t v2_off = GetVRegOffset(args.rt2);
  if (args.is_store) {
    FpRegister xmm1 = AllocTempSimdReg();
    FpRegister xmm2 = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xmm1.machine_reg(), v1_off);
    builder_.GenGetSimd<16>(xmm2.machine_reg(), v2_off);
    switch (args.size) {
      case Decoder::SimdLoadStoreSize::k128bit:
        GenRaw<x86_64::MovdquOpXReg>(mem1, xmm1.machine_reg());
        GenRecoveryBlockForLastInsn();
        GenRaw<x86_64::MovdquOpXReg>(mem2, xmm2.machine_reg());
        GenRecoveryBlockForLastInsn();
        break;
      case Decoder::SimdLoadStoreSize::k64bit:
        GenRaw<x86_64::MovsdOpXReg>(mem1, xmm1.machine_reg());
        GenRecoveryBlockForLastInsn();
        GenRaw<x86_64::MovsdOpXReg>(mem2, xmm2.machine_reg());
        GenRecoveryBlockForLastInsn();
        break;
      default:  // k32bit
        GenRaw<x86_64::MovssOpXReg>(mem1, xmm1.machine_reg());
        GenRecoveryBlockForLastInsn();
        GenRaw<x86_64::MovssOpXReg>(mem2, xmm2.machine_reg());
        GenRecoveryBlockForLastInsn();
        break;
    }
  } else {
    FpRegister xmm1;
    FpRegister xmm2;
    switch (args.size) {
      case Decoder::SimdLoadStoreSize::k128bit:
        xmm1 = FpRegister{std::get<0>(Gen<x86_64::MovdquXRegOp>(mem1))};
        GenRecoveryBlockForLastInsn();
        xmm2 = FpRegister{std::get<0>(Gen<x86_64::MovdquXRegOp>(mem2))};
        GenRecoveryBlockForLastInsn();
        break;
      case Decoder::SimdLoadStoreSize::k64bit:
        // MOVSD reg<-mem zero-extends the upper 64 bits of the XMM.
        xmm1 = FpRegister{std::get<0>(Gen<x86_64::MovsdXRegOp>(mem1))};
        GenRecoveryBlockForLastInsn();
        xmm2 = FpRegister{std::get<0>(Gen<x86_64::MovsdXRegOp>(mem2))};
        GenRecoveryBlockForLastInsn();
        break;
      default:  // k32bit; MOVSS reg<-mem zero-extends the upper 96 bits.
        xmm1 = FpRegister{std::get<0>(Gen<x86_64::MovssXRegOp>(mem1))};
        GenRecoveryBlockForLastInsn();
        xmm2 = FpRegister{std::get<0>(Gen<x86_64::MovssXRegOp>(mem2))};
        GenRecoveryBlockForLastInsn();
        break;
    }
    builder_.GenSetSimd<16>(v1_off, xmm1.machine_reg());
    builder_.GenSetSimd<16>(v2_off, xmm2.machine_reg());
  }
}

// LDR/STR (SIMD&FP, register offset). The address is that of the GP register-offset
// load/store, the access that of SimdLoadStoreImm. Mirrors
// lite_translator.h::SimdLoadStoreReg.
void HeavyOptimizerFrontend::SimdLoadStoreReg(const Decoder::SimdLoadStoreRegArgs& args, Register base, Register offset) {
  if (!success()) {
    return;
  }
  EmitSimdLoadStore(args.is_store,
                    args.size,
                    args.rt,
                    RegOffsetAddress(base, offset, args.extend_type, args.shift_amount));
}

// AdvSIMD copy. DUP (general), INS (general), UMOV, SMOV, and INS (element)
// are implemented in the optimizing tier; DUP (element) still bails to the
// lite translator (its PSHUFB byte-broadcast mask constant / PSHUFD lane
// select don't map cleanly onto the optimizer allowlist). The lane-select
// moves (UMOV/SMOV/INS-element) route through PEXTR/PINSR in the XMM domain
// for MOVDQA store/load-forwarding consistency. Mirrors
// lite_translator.h::AdvSimdCopy.
//
// DUP (general) — broadcast a GP register Rn across all lanes of Vd —
// lowers as follows:
// imm5 encodes the element size: bit0=B(1), bit1=H(2), bit2=S(4), bit3=D(8).
//   B: MOVD Rn->xmm, then PSHUFB with a zeroed mask broadcasts byte 0 to all 16.
//   H: MOVD Rn->xmm (low halfword in lane 0), then PINSRW into all 8 lanes.
//   S: MOVD Rn->xmm, then PINSRD into all 4 lanes.
//   D: MOVQ Rn->xmm (FULL 64 bits — a 32-bit MOVD here would truncate a
//      pointer), then PUNPCKLQDQ self duplicates the low qword to both halves.
// Q==0 forms zero the upper 64 bits of Vd (D-register semantics): for B/H/S
// they are built into a PXOR-zeroed XMM whose upper half is only filled for the
// Q==1 broadcast, and the 64-bit (1D) Q==0 form is ARM-reserved and bails.
void HeavyOptimizerFrontend::AdvSimdCopy(const Decoder::AdvSimdCopyArgs& args) {
  if (!success()) {
    return;
  }
  // INS (general): insert a GP register into one lane of Vd, preserving the
  // others. Read v[rd] as an XMM (GenGetSimd<16>), PINSR the GP value at the
  // lane, and store the full 128 bits back (GenSetSimd<16>) — staying in the
  // XMM domain so the MOVDQA store/load forwarding stays consistent. The lane
  // width and index come from imm5. Mirrors lite_translator.h's INS-general.
  if (args.opcode == Decoder::AdvSimdCopyOpcode::kInsGeneral) {
    const uint8_t imm5 = args.imm5;
    uint8_t esize;
    int8_t lane;
    if (imm5 & 0b00001) {
      esize = 1;
      lane = static_cast<int8_t>((imm5 >> 1) & 0xf);
    } else if (imm5 & 0b00010) {
      esize = 2;
      lane = static_cast<int8_t>((imm5 >> 2) & 0x7);
    } else if (imm5 & 0b00100) {
      esize = 4;
      lane = static_cast<int8_t>((imm5 >> 3) & 0x3);
    } else if (imm5 & 0b01000) {
      esize = 8;
      lane = static_cast<int8_t>((imm5 >> 4) & 0x1);
    } else {
      UndefinedReturningVoid();  // reserved imm5
      return;
    }
    const int32_t off = GetVRegOffset(args.rd);
    FpRegister xmm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xmm.machine_reg(), off);
    if (args.rn == 31 && esize >= 4) {
      // INS from WZR/XZR clears one or two dwords. INSERTPS copies lane 0
      // to itself before applying the zero mask, keeping every other bit.
      const auto mask = static_cast<int8_t>(esize == 4 ? 1 << lane : 3 << (2 * lane));
      GenRaw<x86_64::InsertpsXRegXRegImm>(xmm.machine_reg(), xmm.machine_reg(), mask);
      builder_.GenSetSimd<16>(off, xmm.machine_reg());
      return;
    }
    Register src = (args.rn < 31) ? GetReg(args.rn)
                                  : std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));
    switch (esize) {
      case 1:
        GenRaw<x86_64::PinsrbXRegRegImm>(xmm.machine_reg(), src, lane);
        break;
      case 2:
        GenRaw<x86_64::PinsrwXRegRegImm>(xmm.machine_reg(), src, lane);
        break;
      case 4:
        GenRaw<x86_64::PinsrdXRegRegImm>(xmm.machine_reg(), src, lane);
        break;
      default:
        GenRaw<x86_64::PinsrqXRegRegImm>(xmm.machine_reg(), src, lane);
        break;
    }
    builder_.GenSetSimd<16>(off, xmm.machine_reg());
    return;
  }

  // UMOV / SMOV / INS (element): lane-select moves. Decode element size and
  // the (destination) lane index from imm5 — the same encoding kInsGeneral
  // uses. All three stay in the XMM domain (GenGetSimd<16> full loads,
  // PEXTR/PINSR, GenSetSimd<16> full stores), NOT a narrow memory access to
  // a v[] sub-lane, so the MOVDQA store/load forwarding the optimizer relies
  // on stays consistent (a partial-width access to a 16-byte v[] slot could
  // be reordered around a wide store/load of the same slot). The lite tier
  // is memory-direct instead — safe there because the single-pass lite
  // translator never reorders.
  if (args.opcode == Decoder::AdvSimdCopyOpcode::kUmov ||
      args.opcode == Decoder::AdvSimdCopyOpcode::kSmov ||
      args.opcode == Decoder::AdvSimdCopyOpcode::kInsElement) {
    const uint8_t imm5_low4 = args.imm5 & 0xf;
    uint8_t esize;
    uint8_t index;
    if (imm5_low4 & 0x1) {
      esize = 1;
      index = (args.imm5 >> 1) & 0xf;
    } else if (imm5_low4 & 0x2) {
      esize = 2;
      index = (args.imm5 >> 2) & 0x7;
    } else if (imm5_low4 & 0x4) {
      esize = 4;
      index = (args.imm5 >> 3) & 0x3;
    } else if (imm5_low4 & 0x8) {
      esize = 8;
      index = (args.imm5 >> 4) & 0x1;
    } else {
      UndefinedReturningVoid();  // reserved imm5
      return;
    }
    const int32_t vn_off =
        GetVRegOffset(args.rn);

    // UMOV Vn.<T>[index] -> Rd (unsigned). Canonical (esize, Q) pairs: B/H/S
    // with Q=0 (Wd), D with Q=1 (Xd). PEXTR zero-extends the extracted
    // element into the GP register (upper bits cleared) — exactly UMOV's
    // unsigned semantics; the 32-bit PEXTR forms clear the upper 32 bits,
    // matching a Wd write. rd==31 (WZR/XZR) discards the result.
    if (args.opcode == Decoder::AdvSimdCopyOpcode::kUmov) {
      const bool canonical = (esize == 8 && args.q) || (esize != 8 && !args.q);
      if (!canonical) {
        UndefinedReturningVoid();
        return;
      }
      if (args.rd < 31) {
        FpRegister xn = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        Register res;
        switch (esize) {
          case 1:
            res = std::get<0>(
                Gen<x86_64::PextrbRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(index)));
            break;
          case 2:
            res = std::get<0>(
                Gen<x86_64::PextrwRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(index)));
            break;
          case 4:
            res = std::get<0>(
                Gen<x86_64::PextrdRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(index)));
            break;
          default:
            res = std::get<0>(
                Gen<x86_64::PextrqRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(index)));
            break;
        }
        SetReg(args.rd, res);
      }
      return;
    }

    // SMOV Vn.<T>[index] -> Rd (signed). Canonical: (1,*), (2,*), (4,Q=1).
    // Extract the raw element (zero-extended by PEXTR) then re-sign-extend
    // the low esize bits to the destination width; the 32-bit Movsx*l forms
    // clear the upper 32 (Wd), the 64-bit Movsx*q forms fill it (Xd). No
    // 32-bit sign-extend-from-memory LIR op exists, so this two-step is why
    // SMOV routes through PEXTR + a RegReg sign-extend.
    if (args.opcode == Decoder::AdvSimdCopyOpcode::kSmov) {
      const bool canonical = (esize == 1) || (esize == 2) || (esize == 4 && args.q);
      if (!canonical) {
        UndefinedReturningVoid();
        return;
      }
      if (args.rd < 31) {
        FpRegister xn = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        Register raw;
        if (esize == 4) {
          raw = std::get<0>(
              Gen<x86_64::PextrdRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(index)));
        } else if (esize == 2) {
          raw = std::get<0>(
              Gen<x86_64::PextrwRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(index)));
        } else {
          raw = std::get<0>(
              Gen<x86_64::PextrbRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(index)));
        }
        Register res;
        if (esize == 1 && !args.q) {
          res = std::get<0>(Gen<x86_64::MovsxblRegReg>(raw));
        } else if (esize == 1) {
          res = std::get<0>(Gen<x86_64::MovsxbqRegReg>(raw));
        } else if (esize == 2 && !args.q) {
          res = std::get<0>(Gen<x86_64::MovsxwlRegReg>(raw));
        } else if (esize == 2) {
          res = std::get<0>(Gen<x86_64::MovsxwqRegReg>(raw));
        } else /* esize == 4 && q */ {
          res = std::get<0>(Gen<x86_64::MovsxlqRegReg>(raw));
        }
        SetReg(args.rd, res);
      }
      return;
    }

    // INS (element): Vn.<T>[src_index] -> Vd.<T>[index], other Vd lanes kept.
    // src_index comes from imm4, decoded against the same esize. Load both Vd
    // and Vn as full XMMs, move the source lane into Vd at the dest lane (B and
    // H through a GP temp), store Vd back. Loading both before storing is
    // correct for the rd==rn self-INS case (e.g. INS V0.S[0], V0.S[3]). The
    // decoder enforces Q=1, so the full 128-bit Vd is in play.
    uint8_t src_index;
    switch (esize) {
      case 1:
        src_index = args.imm4 & 0xF;
        break;
      case 2:
        src_index = (args.imm4 >> 1) & 0x7;
        break;
      case 4:
        src_index = (args.imm4 >> 2) & 0x3;
        break;
      default /* esize == 8 */:
        src_index = (args.imm4 >> 3) & 0x1;
        break;
    }
    const int32_t vd_off =
        GetVRegOffset(args.rd);
    FpRegister xd = AllocTempSimdReg();
    FpRegister xn = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    if (esize == 8 && src_index == 1 && index == 0) {
      // SHUFPD takes the low half of the result from its destination.
      std::swap(xd, xn);
    }
    switch (esize) {
      case 1: {
        Register t = std::get<0>(
            Gen<x86_64::PextrbRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(src_index)));
        GenRaw<x86_64::PinsrbXRegRegImm>(xd.machine_reg(), t, static_cast<int8_t>(index));
        break;
      }
      case 2: {
        Register t = std::get<0>(
            Gen<x86_64::PextrwRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(src_index)));
        GenRaw<x86_64::PinsrwXRegRegImm>(xd.machine_reg(), t, static_cast<int8_t>(index));
        break;
      }
      case 4:
        GenRaw<x86_64::InsertpsXRegXRegImm>(
            xd.machine_reg(), xn.machine_reg(), static_cast<int8_t>(src_index << 6 | index << 4));
        break;
      default:
        if (src_index == 1) {
          GenRaw<x86_64::ShufpdXRegXRegImm>(
              xd.machine_reg(), xn.machine_reg(), static_cast<int8_t>(index == 0 ? 0b11 : 0b10));
        } else if (index == 1) {
          GenRaw<x86_64::PunpcklqdqXRegXReg>(xd.machine_reg(), xn.machine_reg());
        } else {
          GenRaw<x86_64::MovsdXRegXReg>(xd.machine_reg(), xn.machine_reg());
        }
        break;
    }
    builder_.GenSetSimd<16>(vd_off, xd.machine_reg());
    return;
  }

  // DUP (element): broadcast Vn.<T>[index] (one esize-byte element) to every
  // lane of Vd. Q=0 fills the low 64 and zeros the upper 64 (D-register
  // semantics); Q=1 fills all 128. imm5 encodes (esize, index) exactly as
  // UMOV/SMOV/INS-element above. Lowering mirrors lite_translator.h's
  // DUP-element:
  //   esize=1 → PSHUFB with a materialized {idx}×16 byte-index mask.
  //   esize=2 → PSHUFB with a {idx*2, idx*2+1}×8 halfword-index mask.
  //   esize=4 → PSHUFD imm = idx*0x55 (broadcast dword[idx]).
  //   esize=8 → PSHUFD imm 0x44 (idx=0) / 0xEE (idx=1); (8,Q=0)=1D reserved.
  // Both halves of the 128-bit index mask are identical, so it is built
  // qword-at-a-time via MOVQ r->xmm + PUNPCKLQDQ self-broadcast (the same
  // mask-materialization recipe used elsewhere in this file). SetVRegFull with
  // q=false zeros the upper 64 for the D-form. Stays entirely in the XMM
  // domain so MOVDQA store/load forwarding remains consistent.
  if (args.opcode == Decoder::AdvSimdCopyOpcode::kDupElement) {
    const uint8_t imm5_low4 = args.imm5 & 0xf;
    uint8_t esize;
    uint8_t index;
    if (imm5_low4 & 0x1) {
      esize = 1;
      index = (args.imm5 >> 1) & 0xf;
    } else if (imm5_low4 & 0x2) {
      esize = 2;
      index = (args.imm5 >> 2) & 0x7;
    } else if (imm5_low4 & 0x4) {
      esize = 4;
      index = (args.imm5 >> 3) & 0x3;
    } else if (imm5_low4 & 0x8) {
      esize = 8;
      index = (args.imm5 >> 4) & 0x1;
    } else {
      UndefinedReturningVoid();  // reserved imm5
      return;
    }
    // DUP Vd.1D (esize=8, Q=0) is ARM-reserved.
    if (esize == 8 && !args.q) {
      UndefinedReturningVoid();
      return;
    }
    const int32_t vn_off =
        GetVRegOffset(args.rn);
    FpRegister xmm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xmm.machine_reg(), vn_off);
    if (esize == 1 || esize == 2) {
      uint64_t mask_qword;
      if (esize == 1) {
        mask_qword = 0x0101010101010101ULL * static_cast<uint64_t>(index);
      } else {
        const uint64_t b0 = static_cast<uint64_t>(index) * 2;
        const uint64_t pair = ((b0 + 1) << 8) | b0;
        mask_qword = pair | (pair << 16) | (pair << 32) | (pair << 48);
      }
      Register r =
          std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(mask_qword)));
      FpRegister mask = AllocTempSimdReg();
      GenRaw<x86_64::MovqXRegReg>(mask.machine_reg(), r);
      GenRaw<x86_64::PunpcklqdqXRegXReg>(mask.machine_reg(), mask.machine_reg());
      GenRaw<x86_64::PshufbXRegXReg>(xmm.machine_reg(), mask.machine_reg());
    } else if (esize == 4) {
      const int8_t imm = static_cast<int8_t>(static_cast<uint8_t>(index * 0x55));
      GenRaw<x86_64::PshufdXRegXRegImm>(xmm.machine_reg(), xmm.machine_reg(), imm);
    } else {  // esize == 8, Q=1
      const int8_t imm =
          (index == 0) ? static_cast<int8_t>(0x44) : static_cast<int8_t>(0xEE);
      GenRaw<x86_64::PshufdXRegXRegImm>(xmm.machine_reg(), xmm.machine_reg(), imm);
    }
    SetVRegFull(args.rd, xmm, args.q);
    return;
  }

  // DUP (scalar): Vd = zero-extend(Vn.element[index]) — e.g. `mov s1,
  // v0.s[1]`, the scalar lane-extract compilers emit around horizontal
  // reductions. INSERTPS moves an S element. For B and H, PSRLDQ brings the
  // element to byte 0 (zero-filling from the top), then a PSLLDQ/PSRLDQ pair
  // clears everything above esize. Stays in the XMM domain end to end.
  if (args.opcode == Decoder::AdvSimdCopyOpcode::kDupScalar) {
    const uint8_t imm5 = args.imm5;
    uint8_t esize;
    uint8_t index;
    if (imm5 & 0b00001) {
      esize = 1;
      index = (imm5 >> 1) & 0xf;
    } else if (imm5 & 0b00010) {
      esize = 2;
      index = (imm5 >> 2) & 0x7;
    } else if (imm5 & 0b00100) {
      esize = 4;
      index = (imm5 >> 3) & 0x3;
    } else if (imm5 & 0b01000) {
      esize = 8;
      index = (imm5 >> 4) & 0x1;
    } else {
      UndefinedReturningVoid();  // reserved imm5
      return;
    }
    if (index == 0 && esize >= 4) {
      SetVRegScalar(args.rd, GetVRegScalar(args.rn, esize == 8), esize == 8);
      return;
    }
    FpRegister xmm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xmm.machine_reg(), GetVRegOffset(args.rn));
    if (esize == 4) {
      // The element into lane 0, zero into the others.
      GenRaw<x86_64::InsertpsXRegXRegImm>(
          xmm.machine_reg(), xmm.machine_reg(), static_cast<int8_t>(index << 6 | 0b1110));
      builder_.GenSetSimd<16>(GetVRegOffset(args.rd), xmm.machine_reg());
      return;
    }
    if (esize == 8) {
      GenRaw<x86_64::PsrldqXRegImm>(xmm.machine_reg(), int8_t{8});
      builder_.GenSetSimd<16>(GetVRegOffset(args.rd), xmm.machine_reg());
      return;
    }
    const int8_t elem_off = static_cast<int8_t>(index * esize);
    if (elem_off != 0) {
      GenRaw<x86_64::PsrldqXRegImm>(xmm.machine_reg(), elem_off);
    }
    const int8_t clear = static_cast<int8_t>(16 - esize);
    GenRaw<x86_64::PslldqXRegImm>(xmm.machine_reg(), clear);
    GenRaw<x86_64::PsrldqXRegImm>(xmm.machine_reg(), clear);
    builder_.GenSetSimd<16>(GetVRegOffset(args.rd), xmm.machine_reg());
    return;
  }

  if (args.opcode != Decoder::AdvSimdCopyOpcode::kDupGeneral) {
    // Any remaining AdvSimdCopy opcode is not lowered by the optimizing tier;
    // the lite translator handles it.
    UndefinedReturningVoid();
    return;
  }

  const uint8_t esize_bits = args.imm5 & 0xf;
  // 1D (Q==0, esize=D) is ARM-reserved.
  if (esize_bits == 0x08 && !args.q) {
    UndefinedReturningVoid();
    return;
  }

  // Source GP value (XZR/WZR -> 0: a common compiler idiom to zero a vector).
  Register src;
  if (args.rn < 31) {
    src = GetReg(args.rn);
  } else {
    src = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0}));
  }

  const int32_t off = GetVRegOffset(args.rd);

  if (esize_bits == 0x08) {  // D (Q==1 only): 2D broadcast.
    FpRegister xmm = AllocTempSimdReg();
    GenRaw<x86_64::MovqXRegReg>(xmm.machine_reg(), src);  // low qword = src, upper = 0
    GenRaw<x86_64::PunpcklqdqXRegXReg>(xmm.machine_reg(), xmm.machine_reg());  // dup low qword
    builder_.GenSetSimd<16>(off, xmm.machine_reg());
    return;
  }

  if (esize_bits == 0x01) {  // B: byte broadcast.
    FpRegister xmm = AllocTempSimdReg();
    GenRaw<x86_64::MovdXRegReg>(xmm.machine_reg(), src);  // byte 0 in lane 0
    // PSHUFB with an all-zero mask selects byte 0 for every output byte.
    FpRegister zero_mask = AllocZeroedSimdReg();
    GenRaw<x86_64::PshufbXRegXReg>(xmm.machine_reg(), zero_mask.machine_reg());
    // PSHUFB filled all 16 bytes; for Q==0 we still must zero the upper half.
    SetVRegFull(args.rd, xmm, args.q);
    return;
  }

  // MOVD zeroes all but the low 32 bits. Repeat the low element in the low half,
  // then that half in the upper one for Q=1.
  FpRegister xmm = AllocTempSimdReg();
  GenRaw<x86_64::MovdXRegReg>(xmm.machine_reg(), src);
  if (esize_bits == 0x02) {  // H
    GenRaw<x86_64::PshuflwXRegXRegImm>(xmm.machine_reg(), xmm.machine_reg(), int8_t{0});
    if (args.q) {
      GenRaw<x86_64::PshufdXRegXRegImm>(xmm.machine_reg(), xmm.machine_reg(), int8_t{0});
    }
  } else {  // S
    GenRaw<x86_64::PshufdXRegXRegImm>(
        xmm.machine_reg(), xmm.machine_reg(), static_cast<int8_t>(args.q ? 0 : 0b01'01'00'00));
  }
  builder_.GenSetSimd<16>(off, xmm.machine_reg());
}

// Vector SQDMULH / SQRDMULH on loaded operands: per lane (2*xn*xm) >> esize,
// plus 2^(esize-1) before the shift when is_round, with the INT_MIN*INT_MIN
// corner saturated to INT_MAX. size is 01 (16-bit lanes) or 10 (32-bit
// lanes); the caller has checked SqdmulhVecSupported. Shared by the
// three-same form and the by-element form (after broadcasting the lane).
// Returns the result register; xn is clobbered.
bool HeavyOptimizerFrontend::SqdmulhVecSupported(uint8_t size, bool is_round) {
  if (size == 0b01) {
    return !is_round || host_platform::kHasSSSE3;
  }
  return size == 0b10 && host_platform::kHasSSE4_1;
}

HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitSqdmulhVec(FpRegister xn,
                                                                          FpRegister xm,
                                                                          uint8_t size,
                                                                          bool is_round,
                                                                          bool q) {
  // The existing corner mask identifies precisely the saturating lanes.
  auto set_corner_qc = [&](FpRegister corner, FpRegister scratch) {
    if (size == 0b01) {
      // Aggregate both halfwords in each dword without a new SIMD temp.
      GenRaw<x86_64::PxorXRegXReg>(scratch.machine_reg(), scratch.machine_reg());
      GenRaw<x86_64::PcmpeqdXRegXReg>(corner.machine_reg(), scratch.machine_reg());
    }
    const int32_t active = q ? 15 : 3;
    Register bits = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(corner.machine_reg()));
    if (!q) {
      bits = std::get<0>(GenInPlace<x86_64::AndlRegImm>(bits, active));
    }
    if (size == 0b01) {
      EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::SublRegImm>(bits, active)));
    } else {
      EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::AddlRegImm>(bits, int32_t{(1 << 27) - 1})));
    }
  };
  if (size == 0b01) {
    if (is_round) {
      // SQRDMULH .4H/.8H via PMULHRSW + corner fixup (SSSE3). PMULHRSW
      // computes ((a*b >> 14) + 1) >> 1 = round((2*a*b)/2^16) already, so
      // only the INT16_MIN*INT16_MIN corner needs the ^0xFFFF flip.
      FpRegister xn_corner = AllocTempSimdReg();
      FpRegister xm_corner = AllocTempSimdReg();
      FpRegister x_min = AllocZeroedSimdReg();  // pre-defined: self-Pcmpeqw idiom
      GenRaw<x86_64::MovdqaXRegXReg>(xn_corner.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::MovdqaXRegXReg>(xm_corner.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PcmpeqwXRegXReg>(x_min.machine_reg(), x_min.machine_reg());
      GenRaw<x86_64::PsllwXRegImm>(x_min.machine_reg(), int8_t{15});  // INT16_MIN
      GenRaw<x86_64::PmulhrswXRegXReg>(xn.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PcmpeqwXRegXReg>(xn_corner.machine_reg(), x_min.machine_reg());
      GenRaw<x86_64::PcmpeqwXRegXReg>(xm_corner.machine_reg(), x_min.machine_reg());
      GenRaw<x86_64::PandXRegXReg>(xn_corner.machine_reg(), xm_corner.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xn_corner.machine_reg());
      set_corner_qc(xn_corner, x_min);
      return xn;
    }
    // SQDMULH .4H/.8H via PMULHW + PMULLW combine + corner fixup (SSE2).
    // high16(2*a*b) = (high16(a*b) << 1) | (top bit of low16(a*b)).
    FpRegister xn_lo = AllocTempSimdReg();
    FpRegister xn_corner = AllocTempSimdReg();
    FpRegister xm_corner = AllocTempSimdReg();
    FpRegister x_min = AllocZeroedSimdReg();  // pre-defined: self-Pcmpeqw idiom
    GenRaw<x86_64::MovdqaXRegXReg>(xn_corner.machine_reg(), xn.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(xm_corner.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(xn_lo.machine_reg(), xn.machine_reg());
    GenRaw<x86_64::PmullwXRegXReg>(xn_lo.machine_reg(), xm.machine_reg());  // low16(a*b)
    GenRaw<x86_64::PmulhwXRegXReg>(xn.machine_reg(), xm.machine_reg());     // high16(a*b)
    GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), int8_t{1});              // high<<1
    GenRaw<x86_64::PsrlwXRegImm>(xn_lo.machine_reg(), int8_t{15});          // low top bit
    GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), xn_lo.machine_reg());     // high16(2*a*b)
    GenRaw<x86_64::PcmpeqwXRegXReg>(x_min.machine_reg(), x_min.machine_reg());
    GenRaw<x86_64::PsllwXRegImm>(x_min.machine_reg(), int8_t{15});  // INT16_MIN
    GenRaw<x86_64::PcmpeqwXRegXReg>(xn_corner.machine_reg(), x_min.machine_reg());
    GenRaw<x86_64::PcmpeqwXRegXReg>(xm_corner.machine_reg(), x_min.machine_reg());
    GenRaw<x86_64::PandXRegXReg>(xn_corner.machine_reg(), xm_corner.machine_reg());
    GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(),
                                 xn_corner.machine_reg());  // INT16_MIN^0xFFFF=MAX
    set_corner_qc(xn_corner, x_min);
    return xn;
  }
  // size=10 .2S/.4S: PMULDQ widen (SSE4.1) + PSLLQ double + optional round
  // + corner fixup; PSHUFD 0xDD lifts each product's upper 32 bits.
  FpRegister x_const = AllocZeroedSimdReg();  // pre-defined: self-Pcmpeqd idiom
  FpRegister corner = AllocTempSimdReg();
  FpRegister xp_lo = AllocTempSimdReg();
  FpRegister xp_hi = AllocTempSimdReg();
  FpRegister xm_hi = AllocTempSimdReg();
  // x_const = INT32_MIN broadcast across 4 dwords.
  GenRaw<x86_64::PcmpeqdXRegXReg>(x_const.machine_reg(), x_const.machine_reg());
  GenRaw<x86_64::PslldXRegImm>(x_const.machine_reg(), int8_t{31});
  // Corner: lanes where Vn.s[i] == INT32_MIN AND Vm.s[i] == INT32_MIN.
  GenRaw<x86_64::MovdqaXRegXReg>(corner.machine_reg(), xn.machine_reg());
  GenRaw<x86_64::PcmpeqdXRegXReg>(corner.machine_reg(), x_const.machine_reg());
  GenRaw<x86_64::MovdqaXRegXReg>(xp_lo.machine_reg(), xm.machine_reg());
  GenRaw<x86_64::PcmpeqdXRegXReg>(xp_lo.machine_reg(), x_const.machine_reg());
  GenRaw<x86_64::PandXRegXReg>(corner.machine_reg(), xp_lo.machine_reg());
  // Two PMULDQs reconstruct the 4 signed 32x32 -> 64 products (even lanes
  // in xp_lo, odd lanes in xp_hi).
  GenRaw<x86_64::MovdqaXRegXReg>(xp_lo.machine_reg(), xn.machine_reg());
  GenRaw<x86_64::PmuldqXRegXReg>(xp_lo.machine_reg(), xm.machine_reg());
  GenRaw<x86_64::MovdqaXRegXReg>(xp_hi.machine_reg(), xn.machine_reg());
  GenRaw<x86_64::PsrlqXRegImm>(xp_hi.machine_reg(), int8_t{32});
  GenRaw<x86_64::MovdqaXRegXReg>(xm_hi.machine_reg(), xm.machine_reg());
  GenRaw<x86_64::PsrlqXRegImm>(xm_hi.machine_reg(), int8_t{32});
  GenRaw<x86_64::PmuldqXRegXReg>(xp_hi.machine_reg(), xm_hi.machine_reg());
  // Double each 64-bit signed product.
  GenRaw<x86_64::PsllqXRegImm>(xp_lo.machine_reg(), int8_t{1});
  GenRaw<x86_64::PsllqXRegImm>(xp_hi.machine_reg(), int8_t{1});
  if (is_round) {
    // SQRDMULH: add rounding constant 2^31 = 0x80000000 per qword.
    GenRaw<x86_64::PcmpeqdXRegXReg>(x_const.machine_reg(), x_const.machine_reg());
    GenRaw<x86_64::PsllqXRegImm>(x_const.machine_reg(), int8_t{63});
    GenRaw<x86_64::PsrlqXRegImm>(x_const.machine_reg(), int8_t{32});
    GenRaw<x86_64::PaddqXRegXReg>(xp_lo.machine_reg(), x_const.machine_reg());
    GenRaw<x86_64::PaddqXRegXReg>(xp_hi.machine_reg(), x_const.machine_reg());
  }
  // Extract the upper 32 bits of each 64-bit lane and interleave.
  GenRaw<x86_64::PshufdXRegXRegImm>(
      xp_lo.machine_reg(), xp_lo.machine_reg(), static_cast<int8_t>(0xDD));
  GenRaw<x86_64::PshufdXRegXRegImm>(
      xp_hi.machine_reg(), xp_hi.machine_reg(), static_cast<int8_t>(0xDD));
  GenRaw<x86_64::PunpckldqXRegXReg>(xp_lo.machine_reg(), xp_hi.machine_reg());
  // Apply corner mask: INT32_MIN ^ 0xFFFFFFFF = INT32_MAX.
  GenRaw<x86_64::PxorXRegXReg>(xp_lo.machine_reg(), corner.machine_reg());
  set_corner_qc(corner, x_const);
  return xp_lo;
}

void HeavyOptimizerFrontend::EmitExactQc(FpRegister exact, bool full, bool underflow) {
  auto& insns = builder_.bb()->insn_list();
  std::optional<MachineInsnList::iterator> zero_test;
  if (underflow) {
    auto last_value = std::prev(insns.end());
    auto zero = AllocZeroedSimdReg();
    GenRaw<x86_64::PcmpeqdXRegXReg>(exact.machine_reg(), zero.machine_reg());
    zero_test = std::next(last_value);
  }
  auto compare = std::prev(insns.end());
  Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(exact.machine_reg()));
  if (!full) {
    mask = std::get<0>(GenInPlace<x86_64::AndlRegImm>(mask, int32_t{3}));
  }
  // A missing active bit borrows through bit 27.
  EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::SublRegImm>(mask, full ? 15 : 3)));
  exact_qc_.push_back({GetInsnAddr(),
                       exact.machine_reg(),
                       full,
                       zero_test,
                       std::next(compare),
                       std::prev(insns.end())});
}

// Consecutive non-faulting SIMD operations can share one FPSR update. A lane
// stayed exact only if it stayed exact in every operation. Wait for ResolveJumps
// so a branch into the sequence never inherits a mask from a skipped instruction.
void HeavyOptimizerFrontend::CombineExactQc() {
  for (size_t i = 1; i < exact_qc_.size(); ++i) {
    const auto& prev = exact_qc_[i - 1];
    auto& curr = exact_qc_[i];
    if (curr.pc != prev.pc + kInsnSize || curr.full != prev.full) {
      continue;
    }
    auto* bb = FindInsnPosition(curr.pc)->first;
    if (!bb || FindInsnPosition(prev.pc)->first != bb) {
      continue;
    }
    auto& insns = bb->insn_list();
    // For adjacent unsigned subtracts, OR the reverse differences and test
    // once. A mixed chain instead combines the exactness masks after the test.
    if (prev.zero_test && curr.zero_test) {
      insns.erase(*prev.zero_test, std::next(prev.last));
      auto* any = builder_.ir()->NewInsn<x86_64::PorXRegXReg, x86_64::kNoSSA>(curr.mask, prev.mask);
      insns.insert(*curr.zero_test, any);
      continue;
    }
    curr.zero_test.reset();
    insns.erase(prev.first, std::next(prev.last));
    auto* both = builder_.ir()->NewInsn<x86_64::PandXRegXReg, x86_64::kNoSSA>(curr.mask, prev.mask);
    insns.insert(curr.first, both);
  }
}

void HeavyOptimizerFrontend::EmitOrFpsrQc(Register bits) {
  const x86_64::MemoryOperand fpsr_slot{.base = x86_64::kMachineRegRBP,
                                        .disp = offsetof(ThreadState, cpu.emulated_fpsr)};
  Register qc = std::get<0>(GenInPlace<x86_64::AndlRegImm>(bits, int32_t{1 << 27}));
  Register fpsr = std::get<0>(Gen<x86_64::MovlRegOp>(fpsr_slot));
  fpsr = std::get<0>(GenInPlace<x86_64::OrlRegReg>(fpsr, qc));
  GenRaw<x86_64::MovlOpReg>(fpsr_slot, fpsr);
}

// Saturating xn + xm or xn - xm of qwords, with FPSR.QC. Clobbers both. The unsigned forms need
// SSE4.2. Mirrors lite_translator.h.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitSaturatingAddSub64(FpRegister xn,
                                                                                  FpRegister xm,
                                                                                  bool is_add,
                                                                                  bool is_signed) {
  const MachineReg a = xn.machine_reg();
  const MachineReg b = xm.machine_reg();
  const MachineReg res = AllocTempSimdReg().machine_reg();
  GenRaw<x86_64::MovdqaXRegXReg>(res, a);
  if (is_add) {
    GenRaw<x86_64::PaddqXRegXReg>(res, b);
  } else {
    GenRaw<x86_64::PsubqXRegXReg>(res, b);
  }
  // The sign bits of the mask tell which qwords overflowed. Any of them carries into bit 27.
  auto set_qc = [&](MachineReg overflow) {
    Register lanes = std::get<0>(Gen<x86_64::MovmskpdRegXReg>(overflow));
    EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::AddlRegImm>(lanes, int32_t{(1 << 27) - 1})));
  };
  const MachineReg ones = AllocOnesSimdReg().machine_reg();
  if (is_signed) {
    // Overflow: the result has not the sign of a, though b has the same sign
    // as a (add) or the other one (sub).
    const MachineReg changed = AllocTempSimdReg().machine_reg();
    GenRaw<x86_64::MovdqaXRegXReg>(changed, a);
    GenRaw<x86_64::PxorXRegXReg>(changed, res);
    GenRaw<x86_64::PxorXRegXReg>(b, a);
    if (is_add) {
      GenRaw<x86_64::PandnXRegXReg>(b, changed);
    } else {
      GenRaw<x86_64::PandXRegXReg>(b, changed);
    }
    set_qc(b);
    // There is no PSRAQ below AVX-512. Spread the sign of the upper dwords.
    for (MachineReg x : {a, b}) {
      GenRaw<x86_64::PsradXRegImm>(x, int8_t{31});
      GenRaw<x86_64::PshufdXRegXRegImm>(x, x, static_cast<int8_t>(0xF5));
    }
    GenRaw<x86_64::PsrlqXRegImm>(ones, int8_t{1});
    GenRaw<x86_64::PxorXRegXReg>(a, ones);  // INT64_MAX, or INT64_MIN for a negative a.
    GenRaw<x86_64::PxorXRegXReg>(a, res);
    GenRaw<x86_64::PandXRegXReg>(a, b);
    GenRaw<x86_64::PxorXRegXReg>(a, res);
    return xn;
  }
  // Overflow: the sum is below a, the difference above. PCMPGTQ compares signed
  // numbers, so flip the signs.
  GenRaw<x86_64::PsllqXRegImm>(ones, int8_t{63});
  GenRaw<x86_64::PxorXRegXReg>(a, ones);
  GenRaw<x86_64::PxorXRegXReg>(ones, res);
  if (is_add) {
    GenRaw<x86_64::PcmpgtqXRegXReg>(a, ones);
    set_qc(a);
    GenRaw<x86_64::PorXRegXReg>(a, res);
    return xn;
  }
  GenRaw<x86_64::PcmpgtqXRegXReg>(ones, a);
  set_qc(ones);
  GenRaw<x86_64::PandnXRegXReg>(ones, res);
  return FpRegister{ones};
}

// ARM FMAX/FMIN/FMAXNM/FMINNM per FP32/FP64 lane. x86 MINP{S,D}/MAXP{S,D}
// return their second operand when either input is NaN or both are zeros of
// either sign, while ARM orders -0 below +0 and FMAXNM/FMINNM return the
// number when one input is NaN. FMAX is -FMIN(-a,-b), and the MIN is taken
// both ways and ORed: a NaN in either keeps a NaN exponent, and a +-0 tie
// keeps the minus sign. For FP16, whose operands may be NaNs.
// The same for FP32/FP64 lanes that FpNaNGuardSources has found free of NaNs,
// where FMAX and FMAXNM are one operation. Only the +-0 tie is left: the two
// orders of the operands return the two zeros, and combine to the right sign.
// The scalar form leaves out the other lanes, which may hold signalling NaNs
// and would raise the invalid flag.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitNaNFreeFpMinMax(FpRegister n,
                                                                               FpRegister m,
                                                                               bool is_max,
                                                                               bool is_double,
                                                                               bool is_scalar) {
  auto min_max = [&](FpRegister a, FpRegister b) -> MachineReg {
    MachineReg result = CopySimd(a).machine_reg();
    if (is_scalar && is_max) {
      is_double ? (void)GenRaw<x86_64::MaxsdXRegXReg>(result, b.machine_reg())
                : (void)GenRaw<x86_64::MaxssXRegXReg>(result, b.machine_reg());
    } else if (is_scalar) {
      is_double ? (void)GenRaw<x86_64::MinsdXRegXReg>(result, b.machine_reg())
                : (void)GenRaw<x86_64::MinssXRegXReg>(result, b.machine_reg());
    } else if (is_max) {
      is_double ? (void)GenRaw<x86_64::MaxpdXRegXReg>(result, b.machine_reg())
                : (void)GenRaw<x86_64::MaxpsXRegXReg>(result, b.machine_reg());
    } else {
      is_double ? (void)GenRaw<x86_64::MinpdXRegXReg>(result, b.machine_reg())
                : (void)GenRaw<x86_64::MinpsXRegXReg>(result, b.machine_reg());
    }
    return result;
  };
  MachineReg nm = min_max(n, m);
  MachineReg mn = min_max(m, n);
  if (is_max) {
    GenRaw<x86_64::PandXRegXReg>(nm, mn);
  } else {
    GenRaw<x86_64::PorXRegXReg>(nm, mn);
  }
  return FpRegister{nm};
}

HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitArmFpMinMax(FpRegister n,
                                                                           FpRegister m,
                                                                           bool is_max,
                                                                           bool is_nm,
                                                                           bool is_double) {
  // FMAX: negate both inputs so the shared FMIN lowering computes it; the
  // per-lane sign mask (all-ones << 31/63) is XORed in now and, after the
  // MIN, XORed back out of the result.
  FpRegister sign_mask = no_fp_register;
  if (is_max) {
    // AllocZeroedSimdReg establishes a def before the all-ones self-compare
    // (a bare AllocTempSimdReg would trip the lifetime use-before-def CHECK).
    sign_mask = AllocZeroedSimdReg();
    GenRaw<x86_64::PcmpeqdXRegXReg>(sign_mask.machine_reg(), sign_mask.machine_reg());
    if (is_double) {
      GenRaw<x86_64::PsllqXRegImm>(sign_mask.machine_reg(), int8_t{63});
    } else {
      GenRaw<x86_64::PslldXRegImm>(sign_mask.machine_reg(), int8_t{31});
    }
    GenRaw<x86_64::PxorXRegXReg>(n.machine_reg(), sign_mask.machine_reg());
    GenRaw<x86_64::PxorXRegXReg>(m.machine_reg(), sign_mask.machine_reg());
  }
  auto gen_min = [&](FpRegister dst, FpRegister src) {
    if (is_double) {
      GenRaw<x86_64::MinpdXRegXReg>(dst.machine_reg(), src.machine_reg());
    } else {
      GenRaw<x86_64::MinpsXRegXReg>(dst.machine_reg(), src.machine_reg());
    }
  };
  auto gen_cmpunord = [&](FpRegister dst, FpRegister src) {
    if (is_double) {
      GenRaw<x86_64::CmpunordpdXRegXReg>(dst.machine_reg(), src.machine_reg());
    } else {
      GenRaw<x86_64::CmpunordpsXRegXReg>(dst.machine_reg(), src.machine_reg());
    }
  };
  FpRegister result;
  if (!is_nm) {
    // NaN-propagating: tmp = m; MIN(tmp, n); MIN(n, m); POR(n, tmp).
    FpRegister tmp = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(tmp.machine_reg(), m.machine_reg());
    gen_min(tmp, n);
    gen_min(n, m);
    GenRaw<x86_64::PorXRegXReg>(n.machine_reg(), tmp.machine_reg());
    result = n;
  } else {
    // NaN-suppressing: substitute each NaN lane with the other operand
    // (a' = select(isnan(a), b, a); b' = select(isnan(b), a, b)), then MIN.
    FpRegister mask_a = AllocTempSimdReg();
    FpRegister mask_b = AllocTempSimdReg();
    FpRegister an_sub = AllocTempSimdReg();
    FpRegister bn_sub = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(mask_a.machine_reg(), n.machine_reg());
    gen_cmpunord(mask_a, mask_a);  // 1s where a is NaN
    GenRaw<x86_64::MovdqaXRegXReg>(mask_b.machine_reg(), m.machine_reg());
    gen_cmpunord(mask_b, mask_b);  // 1s where b is NaN
    GenRaw<x86_64::MovdqaXRegXReg>(an_sub.machine_reg(), mask_a.machine_reg());
    GenRaw<x86_64::PandXRegXReg>(an_sub.machine_reg(), m.machine_reg());  // mask_a & b
    GenRaw<x86_64::MovdqaXRegXReg>(bn_sub.machine_reg(), mask_b.machine_reg());
    GenRaw<x86_64::PandXRegXReg>(bn_sub.machine_reg(), n.machine_reg());      // mask_b & a
    GenRaw<x86_64::PandnXRegXReg>(mask_a.machine_reg(), n.machine_reg());     // ~mask_a & a
    GenRaw<x86_64::PandnXRegXReg>(mask_b.machine_reg(), m.machine_reg());     // ~mask_b & b
    GenRaw<x86_64::PorXRegXReg>(mask_a.machine_reg(), an_sub.machine_reg());  // a'
    GenRaw<x86_64::PorXRegXReg>(mask_b.machine_reg(), bn_sub.machine_reg());  // b'
    // minab|minba|OR so the +-0 tie gets OR-of-signs (ARM's FMINNM rule);
    // operands are NaN-free here (NaN lanes were substituted above).
    FpRegister t_nm = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(t_nm.machine_reg(), mask_b.machine_reg());
    gen_min(t_nm, mask_a);      // min(b', a')
    gen_min(mask_a, mask_b);    // min(a', b')
    GenRaw<x86_64::PorXRegXReg>(mask_a.machine_reg(), t_nm.machine_reg());
    result = mask_a;
  }
  // Negate the FMIN result back to obtain FMAX = -FMIN(-a,-b).
  if (is_max) {
    GenRaw<x86_64::PxorXRegXReg>(result.machine_reg(), sign_mask.machine_reg());
  }
  return result;
}

// AdvSIMD three-same INTEGER ops that lower to a single packed SSE2/SSE4.1
// instruction: ADD, SUB, AND, ORR, EOR, MUL, and CMEQ (register). Each loads
// the full 128-bit Vn and Vm with GenGetSimd<16> (MOVDQA), runs the packed op
// on the host XMM, and writes the result back with GenSetSimd<16> (MOVDQA).
// The 16-byte aligned MOVDQA access at the v[reg] displacement is the form
// RemoveLocalGuestContextAccesses recognizes for store-to-load forwarding, so
// reads of a just-written V register inside the region see the fresh value.
//
// For the D-form (Q=0) the upper 64 bits of Vd are zeroed: the result's low
// 64 bits are merged (MOVSD reg-reg) into a PXOR-zeroed XMM, exactly the
// single-store discipline SetVRegScalar uses, so the committed MOVDQA holds a
// clean zero-extended 64-bit value.
//
// Element size comes from args.size (00=byte, 01=half, 10=word, 11=double).
// The available packed ops constrain which sizes are handled:
//   ADD: Paddb (8), Paddw (16), Paddd (32), Paddq (64) — all sizes handled.
//   SUB: Psubb (8), Psubw (16), Psubd (32), Psubq (64) — all sizes handled.
//   MUL: Pmullw (16), Pmulld (32). 8-bit and 64-bit have no packed op; bail.
//   AND/ORR/EOR: Pand/Por/Pxor are element-size-independent (one op covers
//     all). ORR with rn==rm is the AdvSIMD MOV (vector) alias and lowers the
//     same way.
//   BSL/BIT/BIF: bitwise-select — element-size-independent Pxor/Pand/Pandn
//     sequences that read Vd; handled in a self-contained pre-switch block.
//   CMEQ: Pcmpeqb (8), Pcmpeqw (16), Pcmpeqd (32). 64-bit (Pcmpeqq) bails.
//   CMGT (signed): Pcmpgtb (8), Pcmpgtw (16), Pcmpgtd (32). 64-bit bails.
//   CMGE (signed >=): NOT(Pcmpgt(Vm, Vn)); CMHI/CMHS (unsigned >, >=):
//     sign-bias both operands then the signed Pcmpgt (+ invert for CMHS).
//     All three are 8/16/32-bit; the 64-bit form needs PCMPGTQ and bails.
//     Handled in a self-contained pre-switch block (result register varies).
// Everything else (saturating, shifts, polynomial, FP, pairwise, widening,
// CMTST, etc.) bails to the lite translator/interpreter.
void HeavyOptimizerFrontend::AdvSimdThreeSameLowering(const Decoder::AdvSimdThreeSameArgs& args,
                                                      FpRegister guarded_n,
                                                      FpRegister guarded_m) {
  if (!success()) {
    return;
  }
  const int32_t vn_off = GetVRegOffset(args.rn);
  const int32_t vm_off = GetVRegOffset(args.rm);

  // PMUL polynomial multiply (vector, byte lanes). ARM ARM C7.2.219: per-lane
  // carry-less (GF(2)[x]) multiply keeping the low 8 bits. The decoder pins
  // size=00 (.8B/.16B); other sizes are reserved. Mirror of
  // lite_translator.h::AdvSimdThreeSame kPmul's per-bit unrolled SSE2 recipe
  // (no PCLMULQDQ dependency):
  //   acc = 0; bit = 0x01 (byte-replicated)
  //   for i in 0..7:
  //     shifted_a = (a << i) per byte, byte-masked with (0xFF<<i)&0xFF
  //     selector  = ((b & bit) PCMPEQB bit)   -> 0xFF per byte where bit i set
  //     acc      ^= shifted_a & selector
  //     bit      += bit   (PADDB doubles 0x01->0x02->...->0x80, no overflow)
  // PSLLW shifts whole 16-bit lanes, so the low byte's high bits spill into the
  // adjacent byte; the PAND with shift_mask = -bit re-zeros those spilled bits
  // in every byte. Q=0 (.8B) zeroes Vd[127:64] via SetVRegFull's D-form merge.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kPmul) {
    if (args.size != 0b00) {
      UndefinedReturningVoid();  // decoder pins size=00; defensive bail.
      return;
    }
    FpRegister xa = AllocTempSimdReg();
    FpRegister xb = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xa.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xb.machine_reg(), vm_off);
    // acc/zero pre-zeroed (AllocZeroedSimdReg avoids a use-before-def
    // self-PXOR on a fresh temp — see lifetime.h reg_class_ CHECK).
    FpRegister xacc = AllocZeroedSimdReg();
    FpRegister xzero = AllocZeroedSimdReg();
    // bit = 0x01 replicated across all 16 bytes (MOVQ zero-extends, then
    // PUNPCKLQDQ broadcasts the low 64 into the high 64).
    FpRegister xbit = AllocTempSimdReg();
    Register gp = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0101010101010101LL}));
    GenRaw<x86_64::MovqXRegReg>(xbit.machine_reg(), gp);
    GenRaw<x86_64::PunpcklqdqXRegXReg>(xbit.machine_reg(), xbit.machine_reg());
    FpRegister xshift = AllocTempSimdReg();
    FpRegister xsel = AllocTempSimdReg();
    for (int i = 0; i < 8; ++i) {
      // shifted_a = (a << i) per byte, byte-masked.
      GenRaw<x86_64::MovdqaXRegXReg>(xshift.machine_reg(), xa.machine_reg());
      if (i != 0) {
        GenRaw<x86_64::PsllwXRegImm>(xshift.machine_reg(), static_cast<int8_t>(i));
        // shift_mask = -bit per byte = (0xFF<<i)&0xFF.
        GenRaw<x86_64::MovdqaXRegXReg>(xsel.machine_reg(), xzero.machine_reg());
        GenRaw<x86_64::PsubbXRegXReg>(xsel.machine_reg(), xbit.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xshift.machine_reg(), xsel.machine_reg());
      }
      // selector = (b & bit) PCMPEQB bit -> 0xFF per byte where bit i set.
      GenRaw<x86_64::MovdqaXRegXReg>(xsel.machine_reg(), xb.machine_reg());
      GenRaw<x86_64::PandXRegXReg>(xsel.machine_reg(), xbit.machine_reg());
      GenRaw<x86_64::PcmpeqbXRegXReg>(xsel.machine_reg(), xbit.machine_reg());
      // acc ^= shifted_a & selector.
      GenRaw<x86_64::PandXRegXReg>(xshift.machine_reg(), xsel.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xacc.machine_reg(), xshift.machine_reg());
      // Double bit for the next iteration (skip after the last bit).
      if (i != 7) {
        GenRaw<x86_64::PaddbXRegXReg>(xbit.machine_reg(), xbit.machine_reg());
      }
    }
    SetVRegFull(args.rd, xacc, args.q);
    return;
  }

  // CMGE is signed >=. CMHI and CMHS compare unsigned lanes.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmge ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmhi ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmhs) {
    if (args.size == 0b11 && !host_platform::kHasSSE4_2) {
      UndefinedReturningVoid();  // .2D needs PCMPGTQ.
      return;
    }
    const bool is_unsigned =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmhi) ||
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmhs);
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    const bool strict = args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmhi;
    // For CMHS, n >= m iff min(n, m) == m. For CMHI, invert m >= n.
    // PMINUB is SSE2. PMINUW and PMINUD require SSE4.1.
    if (is_unsigned &&
        (args.size == 0 || (args.size < 3 && host_platform::kHasSSE4_1))) {
      FpRegister dst = strict ? xm : xn;
      FpRegister src = strict ? xn : xm;
      switch (args.size) {
        case 0:
          GenRaw<x86_64::PminubXRegXReg>(dst.machine_reg(), src.machine_reg());
          GenRaw<x86_64::PcmpeqbXRegXReg>(dst.machine_reg(), src.machine_reg());
          break;
        case 1:
          GenRaw<x86_64::PminuwXRegXReg>(dst.machine_reg(), src.machine_reg());
          GenRaw<x86_64::PcmpeqwXRegXReg>(dst.machine_reg(), src.machine_reg());
          break;
        case 2:
          GenRaw<x86_64::PminudXRegXReg>(dst.machine_reg(), src.machine_reg());
          GenRaw<x86_64::PcmpeqdXRegXReg>(dst.machine_reg(), src.machine_reg());
          break;
      }
      if (strict) {
        GenRaw<x86_64::PcmpeqdXRegXReg>(src.machine_reg(), src.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(dst.machine_reg(), src.machine_reg());
      }
      SetVRegFull(args.rd, dst, args.q);
      return;
    }
    // Otherwise use signed PCMPGT, flipping the sign bit of both operands
    // first for unsigned comparisons. CMGE and CMHS invert m > n.
    const bool invert = !strict;
    if (is_unsigned) {
      FpRegister sign = AllocZeroedSimdReg();
      switch (args.size) {
        case 0b01:
          GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
          GenRaw<x86_64::PsllwXRegImm>(sign.machine_reg(), int8_t{15});
          break;
        case 0b10:
          GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
          GenRaw<x86_64::PslldXRegImm>(sign.machine_reg(), int8_t{31});
          break;
        default:  // 0b11
          GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
          GenRaw<x86_64::PsllqXRegImm>(sign.machine_reg(), int8_t{63});
          break;
      }
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), sign.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), sign.machine_reg());
    }
    // CMHI (no invert): PCMPGT(xn, xm) -> result in xn.
    // CMGE/CMHS (invert): PCMPGT(xm, xn) -> result in xm, then invert.
    FpRegister res = invert ? xm : xn;
    FpRegister a = invert ? xm : xn;
    FpRegister b = invert ? xn : xm;
    switch (args.size) {
      case 0b00:
        GenRaw<x86_64::PcmpgtbXRegXReg>(a.machine_reg(), b.machine_reg());
        break;
      case 0b01:
        GenRaw<x86_64::PcmpgtwXRegXReg>(a.machine_reg(), b.machine_reg());
        break;
      case 0b10:
        GenRaw<x86_64::PcmpgtdXRegXReg>(a.machine_reg(), b.machine_reg());
        break;
      default:  // 0b11
        GenRaw<x86_64::PcmpgtqXRegXReg>(a.machine_reg(), b.machine_reg());
        break;
    }
    if (invert) {
      FpRegister ones = AllocOnesSimdReg();
      GenRaw<x86_64::PxorXRegXReg>(res.machine_reg(), ones.machine_reg());
    }
    SetVRegFull(args.rd, res, args.q);
    return;
  }

  // FP vector FMAX/FMIN/FMAXNM/FMINNM (.2S/.4S/.2D) of operands that
  // FpNaNGuardSources found free of NaNs. FP16 (is_fp16, needs an F16C round-trip not in the backend
  // gen inputs) bails to lite; the decoder already filters the reserved
  // sz=1&&!Q (.1D) shape, so only .2S/.4S/.2D reach here.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFminV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxnmV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFminnmV) {
    if (args.is_fp16) {
      // FP16 .4H/.8H via F16C round-trip. The widen makes this the FP32
      // lowering on the widened halves, so it reuses the FP32/FP64 path's
      // +-0-tie handling below: ARM FMAX/FMAXNM = -FMIN(-a,-b), so negating
      // inputs+output makes MAX reuse the FMIN lowering and get ARM's
      // AND-of-signs (most-positive) on the +-0 tie instead of x86 MAXPS's
      // OR-of-signs. NaN-suppressing FMAXNM/FMINNM substitute each NaN lane
      // with the other operand, then minab|minba|OR (matches the FP32 nm path
      // so the +-0 tie is order-independent). FMIN/FMINNM need no negation.
      if (!host_platform::kHasF16C) {
        UndefinedReturningVoid();
        return;
      }
      const bool is_max = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxV ||
                           args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxnmV);
      const bool is_nm = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxnmV ||
                          args.opcode == Decoder::AdvSimdThreeSameOpcode::kFminnmV);
      FpRegister lo_n = no_fp_register, hi_n = no_fp_register;
      FpRegister lo_m = no_fp_register, hi_m = no_fp_register;
      EmitWidenHalfVec(vn_off, args.q, &lo_n, &hi_n);
      EmitWidenHalfVec(vm_off, args.q, &lo_m, &hi_m);
      // FMAX negate-trick: per-lane FP32 sign mask (all-ones << 31), XORed into
      // the widened inputs now and back out of the result after the MIN.
      FpRegister sign_mask = no_fp_register;
      if (is_max) {
        sign_mask = AllocOnesSimdReg();
        GenRaw<x86_64::PslldXRegImm>(sign_mask.machine_reg(), int8_t{31});
        GenRaw<x86_64::PxorXRegXReg>(lo_n.machine_reg(), sign_mask.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(lo_m.machine_reg(), sign_mask.machine_reg());
        if (args.q) {
          GenRaw<x86_64::PxorXRegXReg>(hi_n.machine_reg(), sign_mask.machine_reg());
          GenRaw<x86_64::PxorXRegXReg>(hi_m.machine_reg(), sign_mask.machine_reg());
        }
      }
      // Always MIN now (FMAX reaches here with negated operands).
      auto minmax = [&](FpRegister d, FpRegister s) {
        GenRaw<x86_64::MinpsXRegXReg>(d.machine_reg(), s.machine_reg());
      };
      // Returns the reg holding the (negated-for-max) min of the pair.
      auto do_half = [&](FpRegister a, FpRegister b) -> FpRegister {
        if (!is_nm) {
          // NaN-propagating: minab|minba|OR.
          FpRegister tmp = AllocTempSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(tmp.machine_reg(), b.machine_reg());
          minmax(tmp, a);      // min(b, a)
          minmax(a, b);        // min(a, b)
          GenRaw<x86_64::PorXRegXReg>(a.machine_reg(), tmp.machine_reg());
          return a;
        }
        // NaN-suppressing: a' = select(isnan(a), b, a); b' = select(isnan(b), a, b),
        // then minab|minba|OR so the +-0 tie is order-independent (OR-of-signs).
        FpRegister ma = AllocTempSimdReg(), mb = AllocTempSimdReg();
        FpRegister as = AllocTempSimdReg(), bs = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(ma.machine_reg(), a.machine_reg());
        GenRaw<x86_64::CmpunordpsXRegXReg>(ma.machine_reg(), ma.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(mb.machine_reg(), b.machine_reg());
        GenRaw<x86_64::CmpunordpsXRegXReg>(mb.machine_reg(), mb.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(as.machine_reg(), ma.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(as.machine_reg(), b.machine_reg());  // ma & b
        GenRaw<x86_64::MovdqaXRegXReg>(bs.machine_reg(), mb.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(bs.machine_reg(), a.machine_reg());   // mb & a
        GenRaw<x86_64::PandnXRegXReg>(ma.machine_reg(), a.machine_reg());  // ~ma & a
        GenRaw<x86_64::PandnXRegXReg>(mb.machine_reg(), b.machine_reg());  // ~mb & b
        GenRaw<x86_64::PorXRegXReg>(ma.machine_reg(), as.machine_reg());   // a'
        GenRaw<x86_64::PorXRegXReg>(mb.machine_reg(), bs.machine_reg());   // b'
        FpRegister t_nm = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_nm.machine_reg(), mb.machine_reg());
        minmax(t_nm, ma);   // min(b', a')
        minmax(ma, mb);     // min(a', b')
        GenRaw<x86_64::PorXRegXReg>(ma.machine_reg(), t_nm.machine_reg());
        return ma;
      };
      FpRegister rlo = do_half(lo_n, lo_m);
      FpRegister rhi = args.q ? do_half(hi_n, hi_m) : no_fp_register;
      if (is_max) {
        GenRaw<x86_64::PxorXRegXReg>(rlo.machine_reg(), sign_mask.machine_reg());
        if (args.q) {
          GenRaw<x86_64::PxorXRegXReg>(rhi.machine_reg(), sign_mask.machine_reg());
        }
      }
      EmitNarrowHalfVecAndStore(args.rd, rlo, rhi, args.q);
      return;
    }
    const bool is_max = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxV ||
                         args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxnmV);
    const bool is_double = (args.size & 1);
    FpRegister result =
        EmitNaNFreeFpMinMax(guarded_n, guarded_m, is_max, is_double, /*is_scalar=*/false);
    // For .2S the upper half is that of the guarded sources, zero.
    SetVRegFull(args.rd, result, /*q=*/true);
    return;
  }

  // FP32 and FP64 vector arithmetic. HalfBinary handles FP16.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFaddV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFsubV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmulV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFdivV) {
    const bool is_double = (args.size & 1);
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    if (!is_double && !args.q) {
      // The upper two lanes are inactive. Replicate the low pair before
      // arithmetic so a signaling NaN or 0/0 there cannot affect FPSR.
      GenRaw<x86_64::MovlhpsXRegXReg>(xn.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::MovlhpsXRegXReg>(xm.machine_reg(), xm.machine_reg());
    }
    // The operation keeps xn, for later reads of Vn and for the NaN fix.
    FpRegister result = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), xn.machine_reg());
    if (is_double) {
      switch (args.opcode) {
        case Decoder::AdvSimdThreeSameOpcode::kFaddV:
          GenRaw<x86_64::AddpdXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
        case Decoder::AdvSimdThreeSameOpcode::kFsubV:
          GenRaw<x86_64::SubpdXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
        case Decoder::AdvSimdThreeSameOpcode::kFmulV:
          GenRaw<x86_64::MulpdXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
        default:  // kFdivV
          GenRaw<x86_64::DivpdXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
      }
    } else {
      switch (args.opcode) {
        case Decoder::AdvSimdThreeSameOpcode::kFaddV:
          GenRaw<x86_64::AddpsXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
        case Decoder::AdvSimdThreeSameOpcode::kFsubV:
          GenRaw<x86_64::SubpsXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
        case Decoder::AdvSimdThreeSameOpcode::kFmulV:
          GenRaw<x86_64::MulpsXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
        default:  // kFdivV
          GenRaw<x86_64::DivpsXRegXReg>(result.machine_reg(), xm.machine_reg());
          break;
      }
    }
    if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFdivV) {
      EmitDefaultNaNFix(result, xn, xm, is_double, /*is_scalar=*/false);
    }
    // Q=0 (.2S) zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, result, args.q);
    return;
  }

  // FP32/FP64 vector FMULX still uses lite.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmulxV) {
    UndefinedReturningVoid();
    return;
  }

  // FP32/FP64 vector FADDP (.2S/.4S/.2D). HADDPS xn, xm gives [n0+n1, n2+n3,
  // m0+m1, m2+m3], the .4S result in ARM lane order, and HADDPD gives [n0+n1,
  // m0+m1] for .2D. For .2S, join the low halves before adding. Neither
  // source's unused upper lanes may contribute to the exception flags.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFaddpV) {
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    if (args.q && !(args.size & 1) && args.rn == args.rm) {
      // FADDP Vd.4S, Vn.4S, Vn.4S. One read, two independent shuffles.
      // Keep even + odd in that order, including NaN payload selection.
      GenRaw<x86_64::PshufdXRegXRegImm>(
          xm.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xdd));
      GenRaw<x86_64::PshufdXRegXRegImm>(
          xn.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x88));
      GenRaw<x86_64::AddpsXRegXReg>(xn.machine_reg(), xm.machine_reg());
      SetVRegFull(args.rd, xn, true);
      return;
    }
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    if (args.size & 1) {
      GenRaw<x86_64::HaddpdXRegXReg>(xn.machine_reg(), xm.machine_reg());
    } else if (args.q) {
      GenRaw<x86_64::HaddpsXRegXReg>(xn.machine_reg(), xm.machine_reg());
    } else {
      GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::HaddpsXRegXReg>(xn.machine_reg(), xn.machine_reg());
    }
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // Pairwise min/max gathers adjacent elements from Vn followed by Vm.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxpV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFminpV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxnmpV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFminnmpV) {
    const bool is_max = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxpV ||
                         args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxnmpV);
    if (!args.is_fp16) {
      // FP32/FP64, free of NaNs: gather the even and the odd elements of Vn:Vm.
      const bool is_double = args.size & 1;
      FpRegister xn = guarded_n;
      FpRegister xm = guarded_m;
      FpRegister evens = AllocTempSimdReg();
      FpRegister odds = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(evens.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::MovdqaXRegXReg>(odds.machine_reg(), xn.machine_reg());
      if (is_double) {
        GenRaw<x86_64::ShufpdXRegXRegImm>(evens.machine_reg(), xm.machine_reg(), int8_t{0b00});
        GenRaw<x86_64::ShufpdXRegXRegImm>(odds.machine_reg(), xm.machine_reg(), int8_t{0b11});
      } else if (args.q) {
        GenRaw<x86_64::ShufpsXRegXRegImm>(
            evens.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0b10'00'10'00));
        GenRaw<x86_64::ShufpsXRegXRegImm>(
            odds.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0b11'01'11'01));
      } else {
        // [n0, m0, n1, m1], and its upper half brought down.
        GenRaw<x86_64::PunpckldqXRegXReg>(evens.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PshufdXRegXRegImm>(
            odds.machine_reg(), evens.machine_reg(), static_cast<int8_t>(0b11'10'11'10));
      }
      FpRegister result =
          EmitNaNFreeFpMinMax(evens, odds, is_max, is_double, /*is_scalar=*/false);
      SetVRegFull(args.rd, result, args.q);
      return;
    }
    if (!host_platform::kHasF16C) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_nm = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmaxnmpV ||
                        args.opcode == Decoder::AdvSimdThreeSameOpcode::kFminnmpV);
    FpRegister lo_n = no_fp_register, hi_n = no_fp_register;
    FpRegister lo_m = no_fp_register, hi_m = no_fp_register;
    EmitWidenHalfVec(vn_off, args.q, &lo_n, &hi_n);
    EmitWidenHalfVec(vm_off, args.q, &lo_m, &hi_m);
    // Reduce one output group of 4 lanes formed by cat = X(lower 4):Y(upper 4).
    auto reduce_group = [&](FpRegister x, FpRegister y) -> FpRegister {
      // evens = [x0,x2,y0,y2] (SHUFPS 0x88); odds = [x1,x3,y1,y3] (SHUFPS 0xDD).
      FpRegister evens = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(evens.machine_reg(), x.machine_reg());
      GenRaw<x86_64::ShufpsXRegXRegImm>(
          evens.machine_reg(), y.machine_reg(), static_cast<int8_t>(0x88));
      FpRegister odds = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(odds.machine_reg(), x.machine_reg());
      GenRaw<x86_64::ShufpsXRegXRegImm>(
          odds.machine_reg(), y.machine_reg(), static_cast<int8_t>(0xDD));
      return EmitFpPairwiseMinMaxF32Packed(evens, odds, is_max, is_nm);
    };
    FpRegister rlo, rhi;
    if (!args.q) {
      rlo = reduce_group(lo_n, lo_m);
      rhi = no_fp_register;
    } else {
      rlo = reduce_group(lo_n, hi_n);
      rhi = reduce_group(lo_m, hi_m);
    }
    EmitNarrowHalfVecAndStore(args.rd, rlo, rhi, args.q);
    return;
  }

  // FP vector FMLA/FMLS (.2S/.4S FP32, .2D FP64) — fused multiply-accumulate,
  // single rounding. ARM ARM: FMLA Vd = Vd + Vn*Vm, FMLS Vd = Vd - Vn*Vm, both
  // fused (one rounding). x86 FMA3 packed VFMADD231P{S,D}/VFNMADD231P{S,D}
  // reproduce the single-rounded result lane-for-lane (231 form: dst =
  // src1*src2 (+/-) dst, RMW dst). Mirrors lite_translator.h's non-FP16 path:
  // FP16 (is_fp16) needs an F16C round-trip absent from the heavy Gen inputs and
  // bails to lite; the decoder rejects the reserved sz=1&&!Q (.1D) shape, so only
  // .2S/.4S/.2D reach here. Requires host FMA — bail if absent.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmlaV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmlsV) {
    if (!host_platform::kHasFMA) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_fmls =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFmlsV);
    if (args.is_fp16) {
      // FP16 .4H/.8H FMLA/FMLS: correctly-rounded by fusing each pair of widened
      // lanes in FP64 (two 2-lane passes per 4-lane quad) then RNE-narrowing to
      // fp16 — FP64's 53 significand bits exceed 2*11+1, avoiding the double-
      // rounding a plain FP32 round-trip could suffer. Mirrors the lite tier's
      // is_fp16 recipe and the interpreter's FP64 fma(). Bails without F16C.
      if (!host_platform::kHasF16C) {
        UndefinedReturningVoid();
        return;
      }
      FpRegister lo_n = no_fp_register, hi_n = no_fp_register;
      FpRegister lo_m = no_fp_register, hi_m = no_fp_register;
      FpRegister lo_d = no_fp_register, hi_d = no_fp_register;
      EmitWidenHalfVec(vn_off, args.q, &lo_n, &hi_n);
      EmitWidenHalfVec(vm_off, args.q, &lo_m, &hi_m);
      EmitWidenHalfVec(GetVRegOffset(args.rd), args.q, &lo_d, &hi_d);
      // Fuse one 4-FP32-lane quad in FP64 across two 2-lane passes; returns the 4
      // FP32 results. Destroys xn/xm/xd (PSRLDQ walks them to the high pair).
      auto fma_quad = [&](FpRegister xn, FpRegister xm, FpRegister xd) -> FpRegister {
        FpRegister xn_pd = AllocTempSimdReg();
        FpRegister xm_pd = AllocTempSimdReg();
        FpRegister xd_pd = AllocTempSimdReg();
        FpRegister xres = AllocTempSimdReg();
        GenRaw<x86_64::Cvtps2pdXRegXReg>(xn_pd.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::Cvtps2pdXRegXReg>(xm_pd.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::Cvtps2pdXRegXReg>(xd_pd.machine_reg(), xd.machine_reg());
        if (is_fmls) {
          GenRaw<x86_64::Vfnmadd231pdXRegXRegXReg>(
              xd_pd.machine_reg(), xn_pd.machine_reg(), xm_pd.machine_reg());
        } else {
          GenRaw<x86_64::Vfmadd231pdXRegXRegXReg>(
              xd_pd.machine_reg(), xn_pd.machine_reg(), xm_pd.machine_reg());
        }
        GenRaw<x86_64::Cvtpd2psXRegXReg>(xres.machine_reg(), xd_pd.machine_reg());
        GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
        GenRaw<x86_64::Cvtps2pdXRegXReg>(xn_pd.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{8});
        GenRaw<x86_64::Cvtps2pdXRegXReg>(xm_pd.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PsrldqXRegImm>(xd.machine_reg(), int8_t{8});
        GenRaw<x86_64::Cvtps2pdXRegXReg>(xd_pd.machine_reg(), xd.machine_reg());
        if (is_fmls) {
          GenRaw<x86_64::Vfnmadd231pdXRegXRegXReg>(
              xd_pd.machine_reg(), xn_pd.machine_reg(), xm_pd.machine_reg());
        } else {
          GenRaw<x86_64::Vfmadd231pdXRegXRegXReg>(
              xd_pd.machine_reg(), xn_pd.machine_reg(), xm_pd.machine_reg());
        }
        GenRaw<x86_64::Cvtpd2psXRegXReg>(xn.machine_reg(), xd_pd.machine_reg());
        GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{8});
        GenRaw<x86_64::PorXRegXReg>(xres.machine_reg(), xn.machine_reg());
        return xres;
      };
      FpRegister rlo = fma_quad(lo_n, lo_m, lo_d);
      FpRegister rhi = args.q ? fma_quad(hi_n, hi_m, hi_d) : no_fp_register;
      EmitNarrowHalfVecAndStore(args.rd, rlo, rhi, args.q);
      return;
    }
    const bool is_double = (args.size & 1);
    const int32_t vd_off =
        GetVRegOffset(args.rd);
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
    if (is_fmls) {
      // Vd = Vd + (-Vn)*Vm -- single fused rounding.
      if (is_double) {
        GenRaw<x86_64::Vfnmadd231pdXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
      } else if (args.q) {
        EmitFmaFlush(args.rd, xd, xn, xm, kFmls4S);
      } else {
        GenRaw<x86_64::Vfnmadd231psXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
      }
    } else {
      if (is_double) {
        GenRaw<x86_64::Vfmadd231pdXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::Vfmadd231psXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
      }
    }
    // Q=0 (.2S) zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, xd, args.q);
    return;
  }

  // FP vector FCMEQ/FCMGE/FCMGT (.2S/.4S FP32, .2D FP64) produce a per-lane
  // all-ones/zero mask. Mirrors lite_translator.h's non-FP16 path: the SSE
  // legacy-encoded CMP{EQ,LT,LE}P{S,D} predicates are ordered, returning FALSE
  // (zero) for any NaN operand, exactly matching ARM's unordered-is-false rule.
  //   FCMEQ: CMPEQP* xn, xm                 -> xn = (xn == xm)
  //   FCMGE: CMPLEP* xm, xn   [result = xm] -> xm = (xm <= xn) == (xn >= xm)
  //   FCMGT: CMPLTP* xm, xn   [result = xm] -> xm = (xm <  xn) == (xn >  xm)
  // FP16 (is_fp16, needs an F16C round-trip absent from the backend Gen inputs)
  // bails to lite; the decoder already rejects the reserved sz=1&&!Q (.1D)
  // shape, so only .2S/.4S/.2D reach here. FACGE/FACGT (abs-compare) first clear
  // the sign bit of both operands (magnitude compare), then run the FCMGE/FCMGT
  // shape. SSE legacy Cmp{eq,le,lt}p{s,d} are ordered — FALSE for any NaN lane —
  // matching ARM (sign-clearing a NaN keeps it NaN, so the unordered lane still
  // returns 0).
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFcmeqV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFcmgeV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFcmgtV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFacgeV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFacgtV) {
    if (args.is_fp16) {
      // FP16 .4H/.8H compares via F16C round-trip: widen halves to FP32, run the
      // ordered 128-bit FP32 compare (0xFFFFFFFF/0 dwords), then PACKSSDW narrow the
      // MASK (signed-saturates -1 -> 0xFFFF and 0 -> 0x0000, exactly ARM's per-lane
      // all-ones/zero bit pattern; unordered -> 0 matches ARM). FACGE/FACGT sign-clear
      // both operands first (magnitude compare). Mirrors lite's FP16 compare path.
      if (!host_platform::kHasF16C) {
        UndefinedReturningVoid();
        return;
      }
      using Op = Decoder::AdvSimdThreeSameOpcode;
      const bool is_eq = (args.opcode == Op::kFcmeqV);
      const bool is_ge = (args.opcode == Op::kFcmgeV || args.opcode == Op::kFacgeV);
      const bool is_abs = (args.opcode == Op::kFacgeV || args.opcode == Op::kFacgtV);
      FpRegister lo_n = no_fp_register, hi_n = no_fp_register;
      FpRegister lo_m = no_fp_register, hi_m = no_fp_register;
      EmitWidenHalfVec(vn_off, args.q, &lo_n, &hi_n);
      EmitWidenHalfVec(vm_off, args.q, &lo_m, &hi_m);
      FpRegister mask = no_fp_register;
      if (is_abs) {
        mask = AllocOnesSimdReg();
        GenRaw<x86_64::PsrldXRegImm>(mask.machine_reg(), int8_t{1});  // 0x7FFFFFFF/dword
      }
      // Returns the reg holding the result mask for the pair (a=Vn-half, b=Vm-half).
      auto cmp = [&](FpRegister a, FpRegister b) -> FpRegister {
        if (is_abs) {
          GenRaw<x86_64::PandXRegXReg>(a.machine_reg(), mask.machine_reg());
          GenRaw<x86_64::PandXRegXReg>(b.machine_reg(), mask.machine_reg());
        }
        if (is_eq) {
          GenRaw<x86_64::CmpeqpsXRegXReg>(a.machine_reg(), b.machine_reg());
          return a;
        } else if (is_ge) {  // (b <= a) == (a >= b); mask lands in b
          GenRaw<x86_64::CmplepsXRegXReg>(b.machine_reg(), a.machine_reg());
          return b;
        } else {  // FCMGT/FACGT: (b < a) == (a > b); mask lands in b
          GenRaw<x86_64::CmpltpsXRegXReg>(b.machine_reg(), a.machine_reg());
          return b;
        }
      };
      FpRegister rlo = cmp(lo_n, lo_m);
      if (args.q) {
        FpRegister rhi = cmp(hi_n, hi_m);
        GenRaw<x86_64::PackssdwXRegXReg>(rlo.machine_reg(), rhi.machine_reg());
        SetVRegFull(args.rd, rlo, true);
      } else {
        GenRaw<x86_64::PackssdwXRegXReg>(rlo.machine_reg(), rlo.machine_reg());
        SetVRegFull(args.rd, rlo, false);
      }
      return;
    }
    using Op = Decoder::AdvSimdThreeSameOpcode;
    const bool is_double = (args.size & 1);
    const bool is_eq = (args.opcode == Op::kFcmeqV);
    const bool is_ge = (args.opcode == Op::kFcmgeV || args.opcode == Op::kFacgeV);
    const bool is_abs = (args.opcode == Op::kFacgeV || args.opcode == Op::kFacgtV);
    DeferFpCheck(is_double ? FpCheckKind::kInputD : FpCheckKind::kInputS,
                 args.rd,
                 args.rn,
                 args.rm,
                 is_double || !args.q ? 2 : 4);
    // Ignore both unused source halves before a packed comparison.
    FpRegister xn = GetVRegVector(args.rn, args.q);
    FpRegister xm = GetVRegVector(args.rm, args.q);
    if (is_abs) {
      // Sign-clear mask: 0x7FFFFFFF per dword (FP32) / 0x7FFF..F per qword (FP64),
      // built with the ones>>1 idiom (see FABD). AllocOnesSimdReg is lifetime-safe.
      FpRegister mask = AllocOnesSimdReg();
      if (is_double) {
        GenRaw<x86_64::PsrlqXRegImm>(mask.machine_reg(), int8_t{1});
      } else {
        GenRaw<x86_64::PsrldXRegImm>(mask.machine_reg(), int8_t{1});
      }
      GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), mask.machine_reg());
      GenRaw<x86_64::PandXRegXReg>(xm.machine_reg(), mask.machine_reg());
    }
    FpRegister result;
    if (is_eq) {
      if (is_double) {
        GenRaw<x86_64::CmpeqpdXRegXReg>(xn.machine_reg(), xm.machine_reg())->set_has_side_effects();
      } else {
        GenRaw<x86_64::CmpeqpsXRegXReg>(xn.machine_reg(), xm.machine_reg())->set_has_side_effects();
      }
      result = xn;
    } else if (is_ge) {
      // (xm <= xn) == (xn >= xm); mask lands in xm.
      if (is_double) {
        GenRaw<x86_64::CmplepdXRegXReg>(xm.machine_reg(), xn.machine_reg())->set_has_side_effects();
      } else {
        GenRaw<x86_64::CmplepsXRegXReg>(xm.machine_reg(), xn.machine_reg())->set_has_side_effects();
      }
      result = xm;
    } else {  // FCMGT / FACGT
      // (xm < xn) == (xn > xm); mask lands in xm.
      if (is_double) {
        GenRaw<x86_64::CmpltpdXRegXReg>(xm.machine_reg(), xn.machine_reg())->set_has_side_effects();
      } else {
        GenRaw<x86_64::CmpltpsXRegXReg>(xm.machine_reg(), xn.machine_reg())->set_has_side_effects();
      }
      result = xm;
    }
    // Both .2S operands have zero upper lanes. Strict comparisons already
    // produce zero there; equality and greater-or-equal still need MOVQ.
    SetVRegFull(args.rd, result, args.q || (!is_eq && !is_ge));
    return;
  }

  // FP vector FABD = |a - b| (.2S/.4S FP32, .2D FP64): a packed SUB then a
  // sign-clear (bitwise AND with 0x7FFF…). ARM FABD is FPAbs(FPSub(a,b)); x86
  // SUBP{S,D} matches ARM FPSub lane-for-lane under default rounding, and
  // clearing the sign bit yields FPAbs — including on NaN, where ARM FPAbs
  // also clears the sign bit. Mirrors lite_translator.h's non-FP16 path. The
  // sign-clear mask (0x7FFFFFFF/dword FP32, 0x7FFFFFFFFFFFFFFF/qword FP64) is
  // built with the PCMPEQD-self ; PSRLD/PSRLQ 1 idiom. FP16 (needs an F16C
  // round-trip absent from the backend Gen inputs) bails to lite; the decoder
  // already rejects the reserved sz=1&&!Q (.1D) shape.
  // SSHL / USHL and their rounding (R) and saturating (Q) forms, vector. The
  // count is the signed low BYTE of each Vm lane, left when non-negative,
  // right when negative -- arithmetic for the signed forms, logical for the
  // unsigned ones. Rounding only concerns right shifts, saturation (and
  // FPSR.QC) only left ones.
  //
  // 32-bit lanes use VPSLLVD/VPSRLVD/VPSRAVD directly; their >= 32 count
  // behaviour (zero for the logical forms, sign-fill for VPSRAVD, which
  // saturates the count to 31) matches ARM exactly. Narrower lanes are done in
  // two or four rounds, each extending one lane to its dword: a dword shift of
  // an extended lane gives the ARM result in its low bits for every count.
  // 64-bit lanes use VPSLLVQ/VPSRLVQ, with two SSE tricks where AVX2 has no
  // instruction:
  //   * pack the low dwords before sign-extending their low bytes to qwords;
  //   * there is no VPSRAVQ below AVX-512, so sar(v, s) = ((v ^ m) >>logical s)
  //     ^ m with m = (v < 0 ? ~0 : 0) from PCMPGTQ -- for s >= 64 the logical
  //     shift gives 0 and the XOR restores the sign fill, exactly ARM's
  //     semantics.
  //
  // Rounding: with t = a >> (s - 1), (a + (1 << (s - 1))) >> s is t - (t >> 1),
  // which cannot overflow, and s - 1 is ~count. Both a count too large and the
  // unused count of a left shift leave t = 0 or t = -1, which give zero.
  using ThreeSameOp = Decoder::AdvSimdThreeSameOpcode;
  const bool is_saturating_shift =
      args.opcode == ThreeSameOp::kSqshl || args.opcode == ThreeSameOp::kUqshl ||
      args.opcode == ThreeSameOp::kSqrshl || args.opcode == ThreeSameOp::kUqrshl;
  const bool is_rounding_shift =
      args.opcode == ThreeSameOp::kSrshl || args.opcode == ThreeSameOp::kUrshl ||
      args.opcode == ThreeSameOp::kSqrshl || args.opcode == ThreeSameOp::kUqrshl;
  if (is_saturating_shift || is_rounding_shift || args.opcode == ThreeSameOp::kSshl ||
      args.opcode == ThreeSameOp::kUshl) {
    const bool is_64bit = (args.size == 0b11);
    // .1D is ARM-reserved. Saturating .2D stays with lite.
    if (!host_platform::kHasAVX2 || (is_64bit && (!args.q || is_saturating_shift))) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_signed =
        args.opcode == ThreeSameOp::kSshl || args.opcode == ThreeSameOp::kSrshl ||
        args.opcode == ThreeSameOp::kSqshl || args.opcode == ThreeSameOp::kSqrshl;

    FpRegister xa = AllocTempSimdReg();
    FpRegister xsh = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xa.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xsh.machine_reg(), vm_off);

    if (is_64bit) {
      // Select dwords 0 and 2, then sign-extend just the count byte.
      GenRaw<x86_64::PshufdXRegXRegImm>(
          xsh.machine_reg(), xsh.machine_reg(), static_cast<int8_t>(0x88));
      GenRaw<x86_64::PslldXRegImm>(xsh.machine_reg(), int8_t{24});
      GenRaw<x86_64::PsradXRegImm>(xsh.machine_reg(), int8_t{24});
      GenRaw<x86_64::PmovsxdqXRegXReg>(xsh.machine_reg(), xsh.machine_reg());

      FpRegister xleft = AllocTempSimdReg();
      GenRaw<x86_64::VpsllvqXRegXRegXReg>(xleft.machine_reg(), xa.machine_reg(), xsh.machine_reg());

      FpRegister xm = no_fp_register;
      if (is_signed) {
        xm = AllocZeroedSimdReg();
        GenRaw<x86_64::PcmpgtqXRegXReg>(xm.machine_reg(), xa.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xa.machine_reg(), xm.machine_reg());
      }
      FpRegister xright = AllocTempSimdReg();
      if (is_rounding_shift) {
        FpRegister xs = AllocOnesSimdReg();
        GenRaw<x86_64::PxorXRegXReg>(xs.machine_reg(), xsh.machine_reg());
        GenRaw<x86_64::VpsrlvqXRegXRegXReg>(
            xright.machine_reg(), xa.machine_reg(), xs.machine_reg());
        FpRegister xhalf = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(xhalf.machine_reg(), xright.machine_reg());
        GenRaw<x86_64::PsrlqXRegImm>(xhalf.machine_reg(), int8_t{1});
        GenRaw<x86_64::PsubqXRegXReg>(xright.machine_reg(), xhalf.machine_reg());
        if (is_signed) {
          // For t = ~u, t - (t >> 1) is -(u - (u >> 1)).
          GenRaw<x86_64::PxorXRegXReg>(xright.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PsubqXRegXReg>(xright.machine_reg(), xm.machine_reg());
        }
      } else {
        FpRegister xs = AllocZeroedSimdReg();
        GenRaw<x86_64::PsubqXRegXReg>(xs.machine_reg(), xsh.machine_reg());
        GenRaw<x86_64::VpsrlvqXRegXRegXReg>(
            xright.machine_reg(), xa.machine_reg(), xs.machine_reg());
        if (is_signed) {
          GenRaw<x86_64::PxorXRegXReg>(xright.machine_reg(), xm.machine_reg());
          // Sign restoration also fills inactive lanes. Retain negative counts only.
          FpRegister neg = AllocZeroedSimdReg();
          GenRaw<x86_64::PcmpgtqXRegXReg>(neg.machine_reg(), xsh.machine_reg());
          GenRaw<x86_64::PandXRegXReg>(xright.machine_reg(), neg.machine_reg());
        }
      }
      GenRaw<x86_64::PorXRegXReg>(xleft.machine_reg(), xright.machine_reg());
      SetVRegFull(args.rd, xleft, /*q=*/true);
      return;
    }

    const int lane_bits = 8 << args.size;
    const auto expand = static_cast<int8_t>(32 - lane_bits);
    // All-ones in the dwords without a saturated lane.
    FpRegister xexact = no_fp_register;

    // Left shift of xv that saturates to the limits of the lane.
    auto saturating_left = [&](FpRegister xv, FpRegister xcount, bool is_first) {
      // At the top of its dword the lane loses bits just when it does not
      // survive the way back.
      FpRegister xtop = xv;
      if (expand != 0) {
        xtop = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(xtop.machine_reg(), xv.machine_reg());
        GenRaw<x86_64::PslldXRegImm>(xtop.machine_reg(), expand);
      }
      FpRegister xleft = AllocTempSimdReg();
      GenRaw<x86_64::VpsllvdXRegXRegXReg>(
          xleft.machine_reg(), xtop.machine_reg(), xcount.machine_reg());
      FpRegister xok = AllocTempSimdReg();
      FpRegister xsat = AllocOnesSimdReg();
      if (is_signed) {
        GenRaw<x86_64::VpsravdXRegXRegXReg>(
            xok.machine_reg(), xleft.machine_reg(), xcount.machine_reg());
        FpRegister sign = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(sign.machine_reg(), xtop.machine_reg());
        GenRaw<x86_64::PsradXRegImm>(sign.machine_reg(), int8_t{31});
        GenRaw<x86_64::PsrldXRegImm>(xsat.machine_reg(), int8_t{1});
        GenRaw<x86_64::PxorXRegXReg>(xsat.machine_reg(), sign.machine_reg());
      } else {
        GenRaw<x86_64::VpsrlvdXRegXRegXReg>(
            xok.machine_reg(), xleft.machine_reg(), xcount.machine_reg());
      }
      GenRaw<x86_64::PcmpeqdXRegXReg>(xok.machine_reg(), xtop.machine_reg());
      // A right shift does not saturate. Its xleft is zero.
      FpRegister neg = AllocZeroedSimdReg();
      GenRaw<x86_64::PcmpgtdXRegXReg>(neg.machine_reg(), xcount.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(xok.machine_reg(), neg.machine_reg());

      GenRaw<x86_64::PandXRegXReg>(xleft.machine_reg(), xok.machine_reg());
      FpRegister xlimit = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(xlimit.machine_reg(), xok.machine_reg());
      GenRaw<x86_64::PandnXRegXReg>(xlimit.machine_reg(), xsat.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(xleft.machine_reg(), xlimit.machine_reg());
      if (expand != 0) {
        GenRaw<x86_64::PsrldXRegImm>(xleft.machine_reg(), expand);
      }
      if (is_first) {
        xexact = xok;
      } else {
        GenRaw<x86_64::PandXRegXReg>(xexact.machine_reg(), xok.machine_reg());
      }
      return xleft;
    };

    // Per-dword variable shift of xv by the signed counts in xcount (already
    // sign-extended to dwords).
    auto shift_dwords = [&](FpRegister xv, FpRegister xcount, bool is_first) {
      FpRegister xleft;
      if (is_saturating_shift) {
        xleft = saturating_left(xv, xcount, is_first);
      } else {
        xleft = AllocTempSimdReg();
        GenRaw<x86_64::VpsllvdXRegXRegXReg>(
            xleft.machine_reg(), xv.machine_reg(), xcount.machine_reg());
      }

      FpRegister xs = is_rounding_shift ? AllocOnesSimdReg() : AllocZeroedSimdReg();
      if (is_rounding_shift) {
        GenRaw<x86_64::PxorXRegXReg>(xs.machine_reg(), xcount.machine_reg());
      } else {
        GenRaw<x86_64::PsubdXRegXReg>(xs.machine_reg(), xcount.machine_reg());
      }
      FpRegister xright = AllocTempSimdReg();
      if (is_signed) {
        GenRaw<x86_64::VpsravdXRegXRegXReg>(
            xright.machine_reg(), xv.machine_reg(), xs.machine_reg());
      } else {
        GenRaw<x86_64::VpsrlvdXRegXRegXReg>(
            xright.machine_reg(), xv.machine_reg(), xs.machine_reg());
      }
      if (is_rounding_shift) {
        FpRegister xhalf = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(xhalf.machine_reg(), xright.machine_reg());
        if (is_signed) {
          GenRaw<x86_64::PsradXRegImm>(xhalf.machine_reg(), int8_t{1});
        } else {
          GenRaw<x86_64::PsrldXRegImm>(xhalf.machine_reg(), int8_t{1});
        }
        GenRaw<x86_64::PsubdXRegXReg>(xright.machine_reg(), xhalf.machine_reg());
      } else if (is_signed) {
        // A negative count is out of range for a logical shift, so the
        // inactive direction already contributes zero. For count zero both
        // directions return the input and OR is idempotent. Only arithmetic
        // right shift needs a mask, since an oversized count broadcasts sign.
        FpRegister neg = AllocZeroedSimdReg();
        GenRaw<x86_64::PcmpgtdXRegXReg>(neg.machine_reg(), xcount.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xright.machine_reg(), neg.machine_reg());
      }
      GenRaw<x86_64::PorXRegXReg>(xleft.machine_reg(), xright.machine_reg());
      return xleft;
    };

    auto shift_left_by_imm = [&](FpRegister x, int count) {
      if (count != 0) GenRaw<x86_64::PslldXRegImm>(x.machine_reg(), static_cast<int8_t>(count));
    };
    FpRegister xres = no_fp_register;
    for (int lane = 0; lane < 32; lane += lane_bits) {
      // xv = the lane extended to a dword, xcount = its count byte.
      FpRegister xv = xa;
      FpRegister xcount = xsh;
      if (lane + lane_bits < 32) {
        xv = AllocTempSimdReg();
        xcount = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(xv.machine_reg(), xa.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(xcount.machine_reg(), xsh.machine_reg());
      }
      shift_left_by_imm(xv, expand - lane);
      shift_left_by_imm(xcount, 24 - lane);
      if (expand != 0) {
        if (is_signed) {
          GenRaw<x86_64::PsradXRegImm>(xv.machine_reg(), expand);
        } else {
          GenRaw<x86_64::PsrldXRegImm>(xv.machine_reg(), expand);
        }
      }
      GenRaw<x86_64::PsradXRegImm>(xcount.machine_reg(), int8_t{24});

      // Only the low bits are the lane's result. Move them into its place.
      FpRegister xlane = shift_dwords(xv, xcount, /*is_first=*/lane == 0);
      shift_left_by_imm(xlane, expand);
      if (expand - lane != 0) {
        GenRaw<x86_64::PsrldXRegImm>(xlane.machine_reg(), static_cast<int8_t>(expand - lane));
      }
      if (lane == 0) {
        xres = xlane;
      } else {
        GenRaw<x86_64::PorXRegXReg>(xres.machine_reg(), xlane.machine_reg());
      }
    }

    if (is_saturating_shift) {
      // Ignore the upper lanes of .8B/.4H/.2S. The difference is zero, or
      // negative if a lane saturated, and then its bit 27 is set as well.
      const int32_t all = args.q ? 0b1111 : 0b0011;
      Register qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xexact.machine_reg()));
      if (!args.q) {
        qc = std::get<0>(GenInPlace<x86_64::AndlRegImm>(qc, all));
      }
      EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::SublRegImm>(qc, all)));
    }
    // Q=0 zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, xres, args.q);
    return;
  }

  // FP vector FRECPS/FRSQRTS (.2S/.4S FP32, .2D FP64). HalfStep handles H.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFrecpsV ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kFrsqrtsV) {
    const bool is_double = (args.size & 1);
    if (args.is_fp16 || !host_platform::kHasFMA || (is_double && !args.q)) {  // .1D is reserved.
      UndefinedReturningVoid();
      return;
    }
    if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFrecpsV) {
      DeferFpCheck(is_double ? FpCheckKind::kInputD : FpCheckKind::kInputS,
                   args.rd,
                   args.rn,
                   args.rm,
                   is_double || !args.q ? 2 : 4);
    }
    FpRegister result = EmitFpStep(args.rn,
                                   args.rm,
                                   is_double,
                                   /*is_scalar=*/false,
                                   args.opcode == Decoder::AdvSimdThreeSameOpcode::kFrsqrtsV,
                                   args.q);
    SetVRegFull(args.rd, result, args.q);
    return;
  }

  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kFabdV) {
    const bool is_double = (args.size & 1);
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    if (is_double) {
      GenRaw<x86_64::SubpdXRegXReg>(xn.machine_reg(), xm.machine_reg());
    } else {
      GenRaw<x86_64::SubpsXRegXReg>(xn.machine_reg(), xm.machine_reg());
    }
    FpRegister mask = AllocOnesSimdReg();
    if (is_double) {
      GenRaw<x86_64::PsrlqXRegImm>(mask.machine_reg(), int8_t{1});
    } else {
      GenRaw<x86_64::PsrldXRegImm>(mask.machine_reg(), int8_t{1});
    }
    GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), mask.machine_reg());
    // Q=0 (.2S) zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // Integer vector byte-lane MUL/MLA/MLS (.16B/.8B, size=00). x86 has no
  // packed 8-bit multiply (no PMULLB), so mirror lite_translator.h's
  // EmitByteMulWiden recipe: widen each 64-bit half of Vn/Vm from bytes to
  // 16-bit words (PMOVZXBW), PMULLW, mask each product to its low byte
  // (PAND 0x00FF x8 so PACKUSWB does not saturate), and PACKUSWB back to
  // bytes. MLA/MLS then PADDB/PSUBB the truncated byte product into Vd at
  // byte width (native mod-256 wrap). The 16/32-bit forms fall through to the
  // MLA/MLS block and the shared PMULLW/PMULLD switch below; the reserved .2D
  // (size=11) form has no packed multiply and bails there. Byte SSHR/USHR
  // heavy above widens the same way with no SSE4.1 gate, so match that.
  if ((args.opcode == Decoder::AdvSimdThreeSameOpcode::kMul ||
       args.opcode == Decoder::AdvSimdThreeSameOpcode::kMla ||
       args.opcode == Decoder::AdvSimdThreeSameOpcode::kMls) &&
      args.size == 0b00) {
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    FpRegister xn_hi = AllocTempSimdReg();
    FpRegister xm_hi = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(xn_hi.machine_reg(), xn.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(xm_hi.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PsrldqXRegImm>(xn_hi.machine_reg(), int8_t{8});
    GenRaw<x86_64::PsrldqXRegImm>(xm_hi.machine_reg(), int8_t{8});
    GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
    GenRaw<x86_64::PmovzxbwXRegXReg>(xm.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PmovzxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
    GenRaw<x86_64::PmovzxbwXRegXReg>(xm_hi.machine_reg(), xm_hi.machine_reg());
    GenRaw<x86_64::PmullwXRegXReg>(xn.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PmullwXRegXReg>(xn_hi.machine_reg(), xm_hi.machine_reg());
    // Reuse xm (already defined) as the 0x00FF x8 mask so PACKUSWB does not
    // saturate on the high byte of each 16-bit product lane.
    GenRaw<x86_64::PcmpeqbXRegXReg>(xm.machine_reg(), xm.machine_reg());  // -1
    GenRaw<x86_64::PsrlwXRegImm>(xm.machine_reg(), int8_t{8});            // 0x00FF x8
    GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PandXRegXReg>(xn_hi.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
    if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kMul) {
      // Q=0 (.8B) zeroes Vd[127:64] via SetVRegFull's D-form merge.
      SetVRegFull(args.rd, xn, args.q);
      return;
    }
    // MLA/MLS accumulate the truncated byte product into Vd at byte width.
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xd.machine_reg(), GetVRegOffset(args.rd));
    if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kMls) {
      GenRaw<x86_64::PsubbXRegXReg>(xd.machine_reg(), xn.machine_reg());
    } else {
      GenRaw<x86_64::PaddbXRegXReg>(xd.machine_reg(), xn.machine_reg());
    }
    SetVRegFull(args.rd, xd, args.q);
    return;
  }

  // Integer vector MLA/MLS (multiply-accumulate / multiply-subtract):
  //   MLA: Vd[lane] += Vn[lane] * Vm[lane]
  //   MLS: Vd[lane] -= Vn[lane] * Vm[lane]
  // at .8H/.4H (size=01, PMULLW) and .4S/.2S (size=10, PMULLD). Unlike ADD/SUB
  // above, these READ Vd as the accumulator, so they are handled here rather
  // than in the shared vn-only switch: compute the low-half product Vn*Vm, then
  // PADD (MLA) / PSUB (MLS) it into Vd. Mirrors lite_translator.h's non-byte
  // path exactly (the low 16/32 bits of the product are what ARM keeps). The
  // .16B/.8B (size=00) byte form needs the widen+PMULLW+PACKUSWB recipe and the
  // reserved .2D (size=11) form has no packed 64-bit multiply — both bail to the
  // lite tier, exactly like the heavy kMul path.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kMla ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kMls) {
    if (args.size != 0b01 && args.size != 0b10) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_mls = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kMls);
    const int32_t vd_off =
        GetVRegOffset(args.rd);
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
    // Low-half product Vn*Vm into xn.
    if (args.size == 0b01) {
      GenRaw<x86_64::PmullwXRegXReg>(xn.machine_reg(), xm.machine_reg());
    } else {
      GenRaw<x86_64::PmulldXRegXReg>(xn.machine_reg(), xm.machine_reg());
    }
    // Accumulate into / subtract from Vd at the element width.
    if (is_mls) {
      if (args.size == 0b01) {
        GenRaw<x86_64::PsubwXRegXReg>(xd.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PsubdXRegXReg>(xd.machine_reg(), xn.machine_reg());
      }
    } else {
      if (args.size == 0b01) {
        GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xn.machine_reg());
      }
    }
    // Q=0 (.4H/.2S) zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, xd, args.q);
    return;
  }

  // Integer vector bitwise-select BSL / BIT / BIF (opcode 0b00011, U=1; the
  // size field selects which of the three). These are element-size-independent
  // bit ops that all READ Vd, so they are handled here (like MLA/MLS) rather
  // than in the shared vn-only switch. Sequences mirror lite_translator.h
  // exactly (Pxor/Pand/Pandn are all already allowlisted; no new LIR ops):
  //   BSL  Vd = (Vd & Vn) | (~Vd & Vm) == ((Vn ^ Vm) & Vd) ^ Vm
  //   BIT  Vd = (Vm & Vn) | (~Vm & Vd) == ((Vn ^ Vd) & Vm) ^ Vd  ("if true")
  //   BIF  Vd = (Vm & Vd) | (~Vm & Vn) == Vd ^ (~Vm & (Vn ^ Vd))  ("if false")
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kBsl ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kBit ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kBif) {
    const int32_t vd_off =
        GetVRegOffset(args.rd);
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
    FpRegister res = xn;  // BSL/BIT accumulate into xn; BIF stores xd.
    if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kBsl) {
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());  // Vn^Vm
      GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xd.machine_reg());  // &Vd
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());  // ^Vm
    } else if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kBit) {
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xd.machine_reg());  // Vn^Vd
      GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xm.machine_reg());  // &Vm
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xd.machine_reg());  // ^Vd
    } else {  // kBif: fold the NOT into PANDN (~xm & xn).
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xd.machine_reg());   // Vn^Vd
      GenRaw<x86_64::PandnXRegXReg>(xm.machine_reg(), xn.machine_reg());  // ~Vm & (Vn^Vd)
      GenRaw<x86_64::PxorXRegXReg>(xd.machine_reg(), xm.machine_reg());   // Vd ^ ...
      res = xd;
    }
    // Q=0 (.8B) zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, res, args.q);
    return;
  }

  // Integer vector saturating add/sub SQADD/UQADD/SQSUB/UQSUB (opcode 00001 for
  // add, 00101 for sub; U selects signed/unsigned). The 8-bit (size=00) and
  // 16-bit (size=01) forms have direct SSE2 saturating packed ops; the 32-bit
  // (size=10) forms have no native saturating dword op, so they are emulated
  // exactly as lite_translator.h does (wrap-add/sub + overflow detect +
  // saturate), and so are the 64-bit ones (EmitSaturatingAddSub64). These read
  // only Vn/Vm (never Vd) but need multiple temps and a per-op emulation
  // sequence, so they are handled here rather than in the shared vn-only switch.
  // The result always lands in xn; SetVRegFull's Q=0 merge zeroes Vd[127:64].
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqadd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUqadd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqsub ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUqsub) {
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    if (args.size == 0b11) {
      const bool is_signed = args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqadd ||
                             args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqsub;
      const bool is_add = args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqadd ||
                          args.opcode == Decoder::AdvSimdThreeSameOpcode::kUqadd;
      if (!is_signed && !host_platform::kHasSSE4_2) {
        UndefinedReturningVoid();
        return;
      }
      SetVRegFull(args.rd, EmitSaturatingAddSub64(xn, xm, is_add, is_signed), /*q=*/true);
      return;
    }
    // MOVMSKPS reduces the dword mask to active lanes only. Borrow from zero
    // when an exact-mask lane is missing, or carry into bit 27 on overflow.
    auto set_dword_qc = [&](FpRegister lanes, bool mask_is_exact = false) {
      const int32_t active = args.q ? 0b1111 : 0b0011;
      Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(lanes.machine_reg()));
      if (!args.q) {
        mask = std::get<0>(GenInPlace<x86_64::AndlRegImm>(mask, active));
      }
      if (mask_is_exact) {
        EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::SublRegImm>(mask, active)));
      } else {
        EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::AddlRegImm>(mask, int32_t{(1 << 27) - 1})));
      }
    };
    if (args.size < 0b10) {
      const bool is_signed = args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqadd ||
                             args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqsub;
      const bool is_add = args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqadd ||
                          args.opcode == Decoder::AdvSimdThreeSameOpcode::kUqadd;
      const auto a = xn.machine_reg();
      const auto b = xm.machine_reg();
      if (!is_signed && !is_add) {
        // max(b - a, 0) is nonzero exactly when a - b underflows.
        FpRegister underflow = CopySimd(xm);
        if (args.size == 0) {
          GenRaw<x86_64::PsubusbXRegXReg>(underflow.machine_reg(), a);
          GenRaw<x86_64::PsubusbXRegXReg>(a, b);
        } else {
          GenRaw<x86_64::PsubuswXRegXReg>(underflow.machine_reg(), a);
          GenRaw<x86_64::PsubuswXRegXReg>(a, b);
        }
        EmitExactQc(underflow, args.q, /*underflow=*/true);
        SetVRegFull(args.rd, xn, args.q);
        return;
      }
      FpRegister wrap = CopySimd(xn);
      if (args.size == 0b00) {
        if (is_add) {
          GenRaw<x86_64::PaddbXRegXReg>(wrap.machine_reg(), b);
          if (is_signed) GenRaw<x86_64::PaddsbXRegXReg>(a, b);
          else GenRaw<x86_64::PaddusbXRegXReg>(a, b);
        } else {
          GenRaw<x86_64::PsubbXRegXReg>(wrap.machine_reg(), b);
          GenRaw<x86_64::PsubsbXRegXReg>(a, b);
        }
      } else {
        if (is_add) {
          GenRaw<x86_64::PaddwXRegXReg>(wrap.machine_reg(), b);
          if (is_signed) GenRaw<x86_64::PaddswXRegXReg>(a, b);
          else GenRaw<x86_64::PadduswXRegXReg>(a, b);
        } else {
          GenRaw<x86_64::PsubwXRegXReg>(wrap.machine_reg(), b);
          GenRaw<x86_64::PsubswXRegXReg>(a, b);
        }
      }
      GenRaw<x86_64::PcmpeqdXRegXReg>(wrap.machine_reg(), a);
      EmitExactQc(wrap, args.q);
      SetVRegFull(args.rd, xn, args.q);
      return;
    }
    if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqadd) {
      {
        // 32-bit signed saturating add. sum = a + b (wrap); overflow iff
        // ~(a^b) & (a^sum) has its MSB set; sat = (a<0)?INT_MIN:INT_MAX;
        // result = sum ^ ((sum ^ sat) & ovf_mask).
        FpRegister t_sum = AllocTempSimdReg();
        FpRegister t_ovf = AllocTempSimdReg();
        FpRegister t_sat = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_sum.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PadddXRegXReg>(t_sum.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(t_ovf.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_ovf.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(t_sat.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_sat.machine_reg(), t_sum.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(xm.machine_reg(), xm.machine_reg());  // -1
        GenRaw<x86_64::PxorXRegXReg>(t_ovf.machine_reg(), xm.machine_reg());  // ~(a^b)
        GenRaw<x86_64::PandXRegXReg>(t_ovf.machine_reg(), t_sat.machine_reg());
        GenRaw<x86_64::PsradXRegImm>(t_ovf.machine_reg(), int8_t{31});
        set_dword_qc(t_ovf);
        GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{31});        // a<0?-1:0
        GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), int8_t{1});         // 0x7FFFFFFF
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());  // sat
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_sum.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), t_ovf.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_sum.machine_reg());
      }
    } else if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kUqadd) {
      {
        // 32-bit unsigned saturating add. sum = a + b (wrap); overflow iff
        // sum < a (unsigned), detected via PMAXUD: max(a,sum)==sum iff no
        // overflow; saturate overflowed lanes to UINT32_MAX.
        FpRegister t_save_a = AllocTempSimdReg();
        FpRegister t_ones = AllocZeroedSimdReg();  // def before the self-compare
        GenRaw<x86_64::MovdqaXRegXReg>(t_save_a.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xm.machine_reg());  // sum
        GenRaw<x86_64::PmaxudXRegXReg>(t_save_a.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(t_save_a.machine_reg(), xn.machine_reg());  // -1 if no ovf
        GenRaw<x86_64::PcmpeqdXRegXReg>(t_ones.machine_reg(), t_ones.machine_reg());  // -1
        GenRaw<x86_64::PxorXRegXReg>(t_save_a.machine_reg(), t_ones.machine_reg());   // -1 if ovf
        set_dword_qc(t_save_a);
        GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), t_save_a.machine_reg());        // saturate
      }
    } else if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqsub) {
      {
        // 32-bit signed saturating sub. diff = a - b (wrap); overflow iff
        // (a^b) & (a^diff) has its MSB set; sat = (a<0)?INT_MIN:INT_MAX;
        // result = diff ^ ((diff ^ sat) & ovf_mask).
        FpRegister t_diff = AllocTempSimdReg();
        FpRegister t_ovf = AllocTempSimdReg();
        FpRegister t_sat = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_diff.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(t_diff.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(t_ovf.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_ovf.machine_reg(), xm.machine_reg());  // a^b
        GenRaw<x86_64::MovdqaXRegXReg>(t_sat.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_sat.machine_reg(), t_diff.machine_reg());  // a^diff
        GenRaw<x86_64::PandXRegXReg>(t_ovf.machine_reg(), t_sat.machine_reg());
        GenRaw<x86_64::PsradXRegImm>(t_ovf.machine_reg(), int8_t{31});
        set_dword_qc(t_ovf);
        GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{31});           // a<0?-1:0
        GenRaw<x86_64::PcmpeqdXRegXReg>(xm.machine_reg(), xm.machine_reg());  // -1
        GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), int8_t{1});            // 0x7FFFFFFF
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());     // sat
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_diff.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), t_ovf.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_diff.machine_reg());
      }
    } else {  // kUqsub
      {
        // 32-bit unsigned saturating sub. result = (a>=b) ? a-b : 0. Mask:
        // PMINUD(a,b)==b iff a>=b; AND the wrap-diff with it to zero underflow.
        FpRegister t_mask = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_mask.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PminudXRegXReg>(t_mask.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(t_mask.machine_reg(), xm.machine_reg());  // -1 if a>=b
        set_dword_qc(t_mask, /*mask_is_exact=*/true);
        GenRaw<x86_64::PsubdXRegXReg>(xn.machine_reg(), xm.machine_reg());        // a-b
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), t_mask.machine_reg());     // zero underflow
      }
    }
    // Q=0 zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // Vector saturating-doubling multiply-high SQDMULH / rounding SQRDMULH
  // (opcode 10110; U selects round). Per lane: (2*Vn*Vm) >> esize, with the
  // sole INT_MIN*INT_MIN corner (== -2*minval^2 which would overflow) saturated
  // to INT_MAX. SQRDMULH adds a rounding term of 2^(esize-1) before the shift.
  // Only the 16-bit (size=01) and 32-bit (size=10) lane forms are defined; the
  // decoder reserves size 00/11, so those bail. This is a byte-for-byte mirror
  // of lite_translator.h's kSqdmulh/kSqrdmulh lowering — reads only Vn/Vm, so
  // it lives here (like SQADD) rather than the shared vn-only switch. The
  // recipe is EmitSqdmulhVec; SetVRegFull's Q=0 merge zeroes Vd[127:64].
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqdmulh ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqrdmulh) {
    const bool is_round =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSqrdmulh);
    // size=00 and size=11 are reserved by the decoder; bail to lite/interp.
    if (!SqdmulhVecSupported(args.size, is_round)) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    SetVRegFull(args.rd, EmitSqdmulhVec(xn, xm, args.size, is_round, args.q), args.q);
    return;
  }

  // Integer vector S{MAX,MIN}/U{MAX,MIN} (opcode 01100 max / 01101 min; U
  // selects signed/unsigned): lane-wise signed or unsigned min/max. x86 has
  // direct lane-width-matched PMAXS/PMINS/PMAXU/PMINU for 8/16/32-bit lanes;
  // the .2D (size=11) form has no SSE-era 64-bit min/max (PMAXSQ/… need
  // AVX-512F-VL) and bails to lite. Mirrors lite_translator.h's SMAX/… block
  // exactly, including the per-size SSE4.1 gate (PMAXSB/PMINSB/PMAXSD/PMINSD/
  // PMAXUW/PMINUW/PMAXUD/PMINUD need SSE4.1; PMAXSW/PMINSW/PMAXUB/PMINUB are
  // SSE2). The result lands in xn; SetVRegFull's Q=0 merge zeroes Vd[127:64].
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmax ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmin ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmax ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmin) {
    if (args.size == 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_max = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmax ||
                         args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmax);
    const bool is_signed = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmax ||
                            args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmin);
    const bool needs_sse4_1 = (is_signed && args.size == 0b00) ||
                              (is_signed && args.size == 0b10) ||
                              (!is_signed && args.size == 0b01) ||
                              (!is_signed && args.size == 0b10);
    if (needs_sse4_1 && !host_platform::kHasSSE4_1) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    switch (args.size) {
      case 0b00:  // .16B / .8B
        if (is_signed) {
          if (is_max)
            GenRaw<x86_64::PmaxsbXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminsbXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          if (is_max)
            GenRaw<x86_64::PmaxubXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminubXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
      case 0b01:  // .8H / .4H
        if (is_signed) {
          if (is_max)
            GenRaw<x86_64::PmaxswXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminswXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          if (is_max)
            GenRaw<x86_64::PmaxuwXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminuwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
      default:  // 0b10: .4S / .2S
        if (is_signed) {
          if (is_max)
            GenRaw<x86_64::PmaxsdXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminsdXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          if (is_max)
            GenRaw<x86_64::PmaxudXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminudXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
    }
    // Q=0 zeroes Vd[127:64] via SetVRegFull's D-form merge.
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // SABD/UABD (absolute difference) and SABA/UABA (absolute difference then
  // accumulate into Vd): per-lane |Vn - Vm|. Mirrors lite_translator.h's
  // kSabd/kUabd/kSaba/kUaba block exactly. ARM computes the difference in
  // extended precision then truncates the absolute value; a naive PSUB +
  // sign-mask abs mismatches on the INT_MIN-vs-INT_MAX wrap. The correct
  // modular-arithmetic recipe is per-lane max(a,b) - min(a,b) on the
  // signed (SABD/SABA) or unsigned (UABD/UABA) interpretation, so it reuses
  // the same PMAXS/PMINS/PMAXU/PMINU packed ops as the min/max block above,
  // then PSUB (and PADD into Vd for the *ABA accumulate). The .2D (size=11)
  // form is reserved by the ARM ARM and bails. Per-size SSE4.1 gate matches
  // the min/max block (PMAXSB/PMINSB/PMAXSD/PMINSD/PMAXUW/PMINUW/PMAXUD/
  // PMINUD need SSE4.1; PMAXSW/PMINSW/PMAXUB/PMINUB are SSE2).
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSabd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUabd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kSaba ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUaba) {
    if (args.size == 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_signed = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSabd ||
                            args.opcode == Decoder::AdvSimdThreeSameOpcode::kSaba);
    const bool is_accum = (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSaba ||
                           args.opcode == Decoder::AdvSimdThreeSameOpcode::kUaba);
    const bool needs_sse4_1 = (is_signed && args.size == 0b00) ||
                              (is_signed && args.size == 0b10) ||
                              (!is_signed && args.size == 0b01) ||
                              (!is_signed && args.size == 0b10);
    if (needs_sse4_1 && !host_platform::kHasSSE4_1) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    FpRegister xmax = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    // xmax = max(Vn, Vm); xn = min(Vn, Vm); xmax -= xn == |Vn - Vm|.
    GenRaw<x86_64::MovdqaXRegXReg>(xmax.machine_reg(), xn.machine_reg());
    switch (args.size) {
      case 0b00:  // .16B / .8B
        if (is_signed) {
          GenRaw<x86_64::PmaxsbXRegXReg>(xmax.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PminsbXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PmaxubXRegXReg>(xmax.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PminubXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        GenRaw<x86_64::PsubbXRegXReg>(xmax.machine_reg(), xn.machine_reg());
        break;
      case 0b01:  // .8H / .4H
        if (is_signed) {
          GenRaw<x86_64::PmaxswXRegXReg>(xmax.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PminswXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PmaxuwXRegXReg>(xmax.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PminuwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        GenRaw<x86_64::PsubwXRegXReg>(xmax.machine_reg(), xn.machine_reg());
        break;
      default:  // 0b10: .4S / .2S
        if (is_signed) {
          GenRaw<x86_64::PmaxsdXRegXReg>(xmax.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PminsdXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PmaxudXRegXReg>(xmax.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PminudXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        GenRaw<x86_64::PsubdXRegXReg>(xmax.machine_reg(), xn.machine_reg());
        break;
    }
    if (is_accum) {
      // Accumulate the abs-diff (xmax) into Vd at the element width.
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PaddbXRegXReg>(xd.machine_reg(), xmax.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xmax.machine_reg());
          break;
        default:  // 0b10
          GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xmax.machine_reg());
          break;
      }
      // Q=0 zeroes Vd[127:64] via SetVRegFull's D-form merge.
      SetVRegFull(args.rd, xd, args.q);
    } else {
      // Q=0 zeroes Vd[127:64] via SetVRegFull's D-form merge.
      SetVRegFull(args.rd, xmax, args.q);
    }
    return;
  }

  // SHADD/UHADD (halving add: (a+b)>>1), SRHADD/URHADD (rounding halving add:
  // (a+b+1)>>1), and SHSUB/UHSUB (halving sub: (a-b)>>1), signed or unsigned.
  // Mirrors lite_translator.h's kShadd/kUhadd/kSrhadd/kUrhadd/kShsub/kUhsub
  // blocks. ARM ARM C7.2 reserves the .2D (size=11) form -> bail.
  //   * Unsigned rounding adds on bytes and halfwords map to PAVGB/PAVGW.
  //   * Other halfword/word ADD forms use the bitwise identities (proven from
  //     a+b = (a^b) + 2*(a&b) and a|b = (a^b) + (a&b)):
  //       (a+b)>>1   = (a&b) + ((a^b)>>1)   [SHADD/UHADD]
  //       (a+b+1)>>1 = (a|b) - ((a^b)>>1)   [SRHADD/URHADD]
  //     Arithmetic shift (PSRAW/PSRAD) for signed, logical (PSRLW/PSRLD) for
  //     unsigned. All SSE2, no widening.
  //   * Remaining byte ADD forms and every SUB form widen each half to the next
  //     lane width (PMOVSXBW/PMOVZXBW etc., SSE4.1), do PADDW/PSUBW, shift
  //     right by 1, and PACK back with signed/unsigned saturation. SRHADD on
  //     bytes adds 1 via PCMPEQW and PSUBW. Unsigned SUB masks the low sub-lane
  //     before PACK so a modular a<b result does not saturate up.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kShadd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUhadd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kSrhadd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUrhadd ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kShsub ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUhsub) {
    if (args.size == 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_signed =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kShadd) ||
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSrhadd) ||
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kShsub);
    const bool is_round =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSrhadd) ||
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kUrhadd);
    const bool is_sub =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kShsub) ||
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kUhsub);
    if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kUrhadd && args.size < 2) {
      // SSE2 computes (a + b + 1) >> 1 with one extra bit, including max + max.
      FpRegister xn = AllocTempSimdReg();
      FpRegister xm = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
      if (args.size == 0) {
        GenRaw<x86_64::PavgbXRegXReg>(xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PavgwXRegXReg>(xn.machine_reg(), xm.machine_reg());
      }
      SetVRegFull(args.rd, xn, args.q);
      return;
    }
    // Byte-widened path needs SSE4.1 (PMOVSX/PMOVZX + PACKUSDW at size=01).
    const bool needs_widen = is_sub || (args.size == 0b00);
    if (needs_widen && !host_platform::kHasSSE4_1) {
      UndefinedReturningVoid();
      return;
    }

    // Halfword/word ADD forms: bitwise identity, no widening.
    if (!is_sub && args.size != 0b00) {
      FpRegister xn = AllocTempSimdReg();
      FpRegister xm = AllocTempSimdReg();
      FpRegister xtmp = AllocTempSimdReg();  // (a&b) for floor, (a^b) is in xn
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
      GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
      if (is_round) {
        // (a|b) - ((a^b)>>1): xtmp = a|b, xn = (a^b)>>1, xtmp -= xn.
        GenRaw<x86_64::PorXRegXReg>(xtmp.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());
        if (args.size == 0b01) {
          if (is_signed)
            GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), int8_t{1});
          else
            GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), int8_t{1});
          GenRaw<x86_64::PsubwXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
        } else {  // size == 0b10
          if (is_signed)
            GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{1});
          else
            GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), int8_t{1});
          GenRaw<x86_64::PsubdXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
        }
      } else {
        // (a&b) + ((a^b)>>1): xtmp = a&b, xn = (a^b)>>1, xtmp += xn.
        GenRaw<x86_64::PandXRegXReg>(xtmp.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());
        if (args.size == 0b01) {
          if (is_signed)
            GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), int8_t{1});
          else
            GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), int8_t{1});
          GenRaw<x86_64::PaddwXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
        } else {  // size == 0b10
          if (is_signed)
            GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{1});
          else
            GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), int8_t{1});
          GenRaw<x86_64::PadddXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
        }
      }
      SetVRegFull(args.rd, xtmp, args.q);
      return;
    }

    // Byte ADD forms and all SUB forms: widen each 64-bit half, op, shift, pack.
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    FpRegister xn_hi = AllocTempSimdReg();
    FpRegister xm_hi = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    GenRaw<x86_64::MovdqaXRegXReg>(xn_hi.machine_reg(), xn.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(xm_hi.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PsrldqXRegImm>(xn_hi.machine_reg(), int8_t{8});
    GenRaw<x86_64::PsrldqXRegImm>(xm_hi.machine_reg(), int8_t{8});

    if (args.size == 0b00) {
      // 8->16 widen.
      if (is_signed) {
        GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PmovsxbwXRegXReg>(xm.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PmovsxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
        GenRaw<x86_64::PmovsxbwXRegXReg>(xm_hi.machine_reg(), xm_hi.machine_reg());
      } else {
        GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PmovzxbwXRegXReg>(xm.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PmovzxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
        GenRaw<x86_64::PmovzxbwXRegXReg>(xm_hi.machine_reg(), xm_hi.machine_reg());
      }
      if (is_sub) {
        GenRaw<x86_64::PsubwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PsubwXRegXReg>(xn_hi.machine_reg(), xm_hi.machine_reg());
      } else {
        GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PaddwXRegXReg>(xn_hi.machine_reg(), xm_hi.machine_reg());
        if (is_round) {
          // +1 per word: xm/xm_hi are dead; clobber to all-ones and PSUBW.
          GenRaw<x86_64::PcmpeqwXRegXReg>(xm.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PsubwXRegXReg>(xn.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PsubwXRegXReg>(xn_hi.machine_reg(), xm.machine_reg());
        }
      }
      if (is_signed) {
        GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), int8_t{1});
        GenRaw<x86_64::PsrawXRegImm>(xn_hi.machine_reg(), int8_t{1});
        GenRaw<x86_64::PacksswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
      } else {
        GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), int8_t{1});
        GenRaw<x86_64::PsrlwXRegImm>(xn_hi.machine_reg(), int8_t{1});
        if (is_sub) {
          // Mask low byte per word so PACKUSWB does not saturate the modular
          // a<b result (in [0x7F80, 0x7FFF]) up to 0xFF.
          GenRaw<x86_64::PcmpeqwXRegXReg>(xm.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PsrlwXRegImm>(xm.machine_reg(), int8_t{8});
          GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PandXRegXReg>(xn_hi.machine_reg(), xm.machine_reg());
        }
        GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
      }
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // SUB size=01 (halfword): 16->32 widen, PSUBD, shift, PACKSSDW/PACKUSDW.
    if (args.size == 0b01) {
      if (is_signed) {
        GenRaw<x86_64::PmovsxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PmovsxwdXRegXReg>(xm.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PmovsxwdXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
        GenRaw<x86_64::PmovsxwdXRegXReg>(xm_hi.machine_reg(), xm_hi.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(xn.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(xn_hi.machine_reg(), xm_hi.machine_reg());
        GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{1});
        GenRaw<x86_64::PsradXRegImm>(xn_hi.machine_reg(), int8_t{1});
        GenRaw<x86_64::PackssdwXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
      } else {
        GenRaw<x86_64::PmovzxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PmovzxwdXRegXReg>(xm.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PmovzxwdXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
        GenRaw<x86_64::PmovzxwdXRegXReg>(xm_hi.machine_reg(), xm_hi.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(xn.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(xn_hi.machine_reg(), xm_hi.machine_reg());
        GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), int8_t{1});
        GenRaw<x86_64::PsrldXRegImm>(xn_hi.machine_reg(), int8_t{1});
        // Mask low 16 bits per dword before PACKUSDW.
        GenRaw<x86_64::PcmpeqdXRegXReg>(xm.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), int8_t{16});
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xn_hi.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
      }
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // SUB size=10 (word): 32->64 widen, PSUBQ, PSRLQ 1, gather low dwords via
    // PSHUFD 0x88 + PUNPCKLQDQ. PSRLQ is logical, but the bit-63 difference vs
    // an arithmetic shift is discarded by the low-dword gather, so PMOVSXDQ vs
    // PMOVZXDQ alone distinguishes signed/unsigned.
    if (is_signed) {
      GenRaw<x86_64::PmovsxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PmovsxdqXRegXReg>(xm.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PmovsxdqXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
      GenRaw<x86_64::PmovsxdqXRegXReg>(xm_hi.machine_reg(), xm_hi.machine_reg());
    } else {
      GenRaw<x86_64::PmovzxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PmovzxdqXRegXReg>(xm.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PmovzxdqXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
      GenRaw<x86_64::PmovzxdqXRegXReg>(xm_hi.machine_reg(), xm_hi.machine_reg());
    }
    GenRaw<x86_64::PsubqXRegXReg>(xn.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PsubqXRegXReg>(xn_hi.machine_reg(), xm_hi.machine_reg());
    GenRaw<x86_64::PsrlqXRegImm>(xn.machine_reg(), int8_t{1});
    GenRaw<x86_64::PsrlqXRegImm>(xn_hi.machine_reg(), int8_t{1});
    GenRaw<x86_64::PshufdXRegXRegImm>(
        xn.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x88));
    GenRaw<x86_64::PshufdXRegXRegImm>(
        xn_hi.machine_reg(), xn_hi.machine_reg(), static_cast<int8_t>(0x88));
    GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // Shift even lanes up to their odd neighbors and combine at the original
  // width. Extract the high byte (zero-extended) or halfword (sign-extended)
  // so PACKUSWB / PACKSSDW only compact bits, even after a wrapping ADDP.
  auto narrow_pairwise = [&](auto combine) {
    FpRegister xn = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    FpRegister xm = xn;
    if (args.rn != args.rm) {
      xm = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    }
    // Both D inputs fit in one vector. Identical Q inputs also need only one fold.
    if (!args.q) {
      GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
    }
    auto fold = [&](FpRegister x) {
      FpRegister even = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(even.machine_reg(), x.machine_reg());
      if (args.size == 0) {
        GenRaw<x86_64::PsllwXRegImm>(even.machine_reg(), int8_t{8});
        combine(x, even);
        GenRaw<x86_64::PsrlwXRegImm>(x.machine_reg(), int8_t{8});
      } else {
        GenRaw<x86_64::PslldXRegImm>(even.machine_reg(), int8_t{16});
        combine(x, even);
        GenRaw<x86_64::PsradXRegImm>(x.machine_reg(), int8_t{16});
      }
    };
    fold(xn);
    if (args.q && args.rn != args.rm) {
      fold(xm);
    } else {
      xm = xn;
    }
    if (args.size == 0) {
      GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xm.machine_reg());
    } else {
      GenRaw<x86_64::PackssdwXRegXReg>(xn.machine_reg(), xm.machine_reg());
    }
    SetVRegFull(args.rd, xn, args.q);
  };

  // ADDP concatenates the adjacent sums of Vn and Vm.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kAddp) {
    if (args.size == 0) {
      narrow_pairwise([&](FpRegister dst, FpRegister src) {
        GenRaw<x86_64::PaddbXRegXReg>(dst.machine_reg(), src.machine_reg());
      });
      return;
    }
    // Halfword/word forms need PHADDW/PHADDD (SSSE3); byte and .2D are SSE2.
    if ((args.size == 0b01 || args.size == 0b10) && !host_platform::kHasSSSE3) {
      UndefinedReturningVoid();
      return;
    }
    if (args.size == 0b11 && !args.q) {  // .1D reserved
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    switch (args.size) {
      case 0b01:
        GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        if (!args.q) {
          GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0x08});
        }
        break;
      case 0b10:
        GenRaw<x86_64::PhadddXRegXReg>(xn.machine_reg(), xm.machine_reg());
        if (!args.q) {
          GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0x08});
        }
        break;
      case 0b11: {  // .2D (Q=1); .1D already bailed above.
        FpRegister tmp = AllocTempSimdReg();
        GenRaw<x86_64::PshufdXRegXRegImm>(
            tmp.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xEE));
        GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), tmp.machine_reg());
        GenRaw<x86_64::PshufdXRegXRegImm>(
            tmp.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0xEE));
        GenRaw<x86_64::PaddqXRegXReg>(xm.machine_reg(), tmp.machine_reg());
        GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      }
    }
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // SMAXP/SMINP/UMAXP/UMINP: byte/halfword pairs use the same fold as
  // byte ADDP. Dword pairs use PSHUFD to gather even and odd lanes.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmaxp ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kSminp ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmaxp ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUminp) {
    if (args.size == 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_max =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmaxp ||
         args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmaxp);
    const bool is_signed =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmaxp ||
         args.opcode == Decoder::AdvSimdThreeSameOpcode::kSminp);
    // Feature gate mirrors lite: PMAXSB/PMINSB/PMAXSD/PMINSD/PMAXUW/PMINUW/
    // PMAXUD/PMINUD -> SSE4.1; PMAXSW/PMINSW/PMAXUB/PMINUB -> SSE2.
    const bool needs_sse4_1 =
        (is_signed && args.size == 0b00) ||
        (is_signed && args.size == 0b10) ||
        (!is_signed && args.size == 0b01) ||
        (!is_signed && args.size == 0b10);
    if (needs_sse4_1 && !host_platform::kHasSSE4_1) {
      UndefinedReturningVoid();
      return;
    }
    auto pmax_pmin = [&](FpRegister dst, FpRegister src) {
      switch (args.size) {
        case 0b00:
          if (is_signed) {
            if (is_max)
              GenRaw<x86_64::PmaxsbXRegXReg>(dst.machine_reg(), src.machine_reg());
            else
              GenRaw<x86_64::PminsbXRegXReg>(dst.machine_reg(), src.machine_reg());
          } else {
            if (is_max)
              GenRaw<x86_64::PmaxubXRegXReg>(dst.machine_reg(), src.machine_reg());
            else
              GenRaw<x86_64::PminubXRegXReg>(dst.machine_reg(), src.machine_reg());
          }
          break;
        case 0b01:
          if (is_signed) {
            if (is_max)
              GenRaw<x86_64::PmaxswXRegXReg>(dst.machine_reg(), src.machine_reg());
            else
              GenRaw<x86_64::PminswXRegXReg>(dst.machine_reg(), src.machine_reg());
          } else {
            if (is_max)
              GenRaw<x86_64::PmaxuwXRegXReg>(dst.machine_reg(), src.machine_reg());
            else
              GenRaw<x86_64::PminuwXRegXReg>(dst.machine_reg(), src.machine_reg());
          }
          break;
        case 0b10:
          if (is_signed) {
            if (is_max)
              GenRaw<x86_64::PmaxsdXRegXReg>(dst.machine_reg(), src.machine_reg());
            else
              GenRaw<x86_64::PminsdXRegXReg>(dst.machine_reg(), src.machine_reg());
          } else {
            if (is_max)
              GenRaw<x86_64::PmaxudXRegXReg>(dst.machine_reg(), src.machine_reg());
            else
              GenRaw<x86_64::PminudXRegXReg>(dst.machine_reg(), src.machine_reg());
          }
          break;
      }
    };
    if (args.size <= 1) {
      narrow_pairwise(pmax_pmin);
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    // size == 0b10 (.4S / .2S): dword pairwise via PSHUFD even/odd lift.
    // 0x88 => {d0,d2,d0,d2}; 0xDD => {d1,d3,d1,d3}; PMAX/PMIN yields pair(X)
    // replicated in both halves. Q=1 concatenates the low qwords; Q=0 packs
    // dwords 0 and 2 into positions 0,1 with a final PSHUFD 0x08.
    FpRegister evens_n = AllocTempSimdReg();
    FpRegister odds_n = AllocTempSimdReg();
    FpRegister evens_m = AllocTempSimdReg();
    FpRegister odds_m = AllocTempSimdReg();
    GenRaw<x86_64::PshufdXRegXRegImm>(
        evens_n.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x88));
    GenRaw<x86_64::PshufdXRegXRegImm>(
        odds_n.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xDD));
    pmax_pmin(evens_n, odds_n);
    GenRaw<x86_64::PshufdXRegXRegImm>(
        evens_m.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0x88));
    GenRaw<x86_64::PshufdXRegXRegImm>(
        odds_m.machine_reg(), xm.machine_reg(), static_cast<int8_t>(0xDD));
    pmax_pmin(evens_m, odds_m);
    GenRaw<x86_64::PunpcklqdqXRegXReg>(evens_n.machine_reg(), evens_m.machine_reg());
    if (!args.q) {
      GenRaw<x86_64::PshufdXRegXRegImm>(evens_n.machine_reg(), evens_n.machine_reg(), int8_t{0x08});
    }
    SetVRegFull(args.rd, evens_n, args.q);
    return;
  }

  // SMAX/SMIN/UMAX/UMIN (plain, non-pairwise lane-wise signed/unsigned
  // min/max) — mirror of lite_translator.h. x86 has direct lane-width-matched
  // PMAXS/PMINS/PMAXU/PMINU for 8/16/32-bit widths; the .2D (64-bit) lane has
  // no SSE-era op (PMAXSQ/PMINSQ/PMAXUQ/PMINUQ are AVX-512F-VL only) — bail.
  // Per-size SSE feature gate (Intel SDM Vol 2):
  //   PMAXSB/PMINSB/PMAXSD/PMINSD/PMAXUW/PMINUW/PMAXUD/PMINUD -> SSE4.1;
  //   PMAXSW/PMINSW/PMAXUB/PMINUB                              -> SSE2.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmax ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmin ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmax ||
      args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmin) {
    if (args.size == 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_max =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmax ||
         args.opcode == Decoder::AdvSimdThreeSameOpcode::kUmax);
    const bool is_signed =
        (args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmax ||
         args.opcode == Decoder::AdvSimdThreeSameOpcode::kSmin);
    const bool needs_sse4_1 =
        (is_signed && args.size == 0b00) ||
        (is_signed && args.size == 0b10) ||
        (!is_signed && args.size == 0b01) ||
        (!is_signed && args.size == 0b10);
    if (needs_sse4_1 && !host_platform::kHasSSE4_1) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    switch (args.size) {
      case 0b00:  // .16B / .8B
        if (is_signed) {
          if (is_max)
            GenRaw<x86_64::PmaxsbXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminsbXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          if (is_max)
            GenRaw<x86_64::PmaxubXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminubXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
      case 0b01:  // .8H / .4H
        if (is_signed) {
          if (is_max)
            GenRaw<x86_64::PmaxswXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminswXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          if (is_max)
            GenRaw<x86_64::PmaxuwXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminuwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
      case 0b10:  // .4S / .2S
        if (is_signed) {
          if (is_max)
            GenRaw<x86_64::PmaxsdXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminsdXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          if (is_max)
            GenRaw<x86_64::PmaxudXRegXReg>(xn.machine_reg(), xm.machine_reg());
          else
            GenRaw<x86_64::PminudXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
    }
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // BIC / ORN (vector bitwise AND-NOT / OR-NOT) — mirror of lite_translator.h.
  // Element-size-independent bit ops that read only Vn/Vm, but need the PANDN /
  // ones-materialize sequences rather than a single in-place op, so they live
  // here rather than the shared vn-only switch below.
  //   BIC  Vd = Vn AND NOT Vm.  x86 PANDN(dst, src) = ~dst & src, so
  //        PANDN(xm, xn) lands ~Vm & Vn in xm.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kBic) {
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    GenRaw<x86_64::PandnXRegXReg>(xm.machine_reg(), xn.machine_reg());
    SetVRegFull(args.rd, xm, args.q);
    return;
  }
  //   ORN  Vd = Vn OR NOT Vm.  Materialize all-ones via self-PCMPEQD on a
  //        pre-zeroed vreg (AllocZeroedSimdReg establishes a def before the
  //        self-compare), XOR into xm to get ~Vm, then OR with xn.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kOrn) {
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    FpRegister ones = AllocZeroedSimdReg();  // def before the self-compare
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    GenRaw<x86_64::PcmpeqdXRegXReg>(ones.machine_reg(), ones.machine_reg());
    GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), ones.machine_reg());
    GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), xm.machine_reg());
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // CMTST (test bits) — mirror of lite_translator.h. Vd = (Vn & Vm) != 0 ?
  // all-ones : 0 per lane. PAND, compare the AND result against zero (yielding
  // all-ones where the lane IS zero), then invert so the non-zero lanes are
  // set. Byte/halfword/word use PCMPEQ{B,W,D} (SSE2); the .2D (size=11) form
  // uses PCMPEQQ (SSE4.1) — bail cleanly if absent, matching lite.
  if (args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmtst) {
    if (args.size == 0b11 && !host_platform::kHasSSE4_1) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xm.machine_reg());  // Vn & Vm
    FpRegister z = AllocZeroedSimdReg();  // zero, proper def for the self-compare below
    switch (args.size) {
      case 0b00:
        GenRaw<x86_64::PcmpeqbXRegXReg>(xn.machine_reg(), z.machine_reg());
        break;
      case 0b01:
        GenRaw<x86_64::PcmpeqwXRegXReg>(xn.machine_reg(), z.machine_reg());
        break;
      case 0b10:
        GenRaw<x86_64::PcmpeqdXRegXReg>(xn.machine_reg(), z.machine_reg());
        break;
      default:
        GenRaw<x86_64::PcmpeqqXRegXReg>(xn.machine_reg(), z.machine_reg());
        break;
    }
    // z is now dead as the zero comparand; clobber it to all-ones (it already
    // has a def, so the self-PCMPEQD is legal) and XOR to invert the mask.
    GenRaw<x86_64::PcmpeqdXRegXReg>(z.machine_reg(), z.machine_reg());  // z = -1
    GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), z.machine_reg());
    SetVRegFull(args.rd, xn, args.q);
    return;
  }

  // Validate the (opcode, size) pair up front and emit nothing on bail. After
  // this switch every reachable case has a single allowlisted packed op.
  switch (args.opcode) {
    case Decoder::AdvSimdThreeSameOpcode::kAdd:
    case Decoder::AdvSimdThreeSameOpcode::kSub:
      // ADD -> Padd{b,w,d,q}; SUB -> Psub{b,w,d,q}. All four element sizes
      // (8/16/32/64) have a direct SSE2 packed op, so every size is handled
      // (mirrors lite_translator.h). The reserved .1D shape (size=11, Q=0) is
      // UNALLOCATED; like lite we don't special-case it — SetVRegFull's Q=0
      // merge just zero-extends the low 64 bits.
      break;
    case Decoder::AdvSimdThreeSameOpcode::kMul:
      if (args.size != 0b01 && args.size != 0b10) {
        UndefinedReturningVoid();
        return;
      }
      break;
    case Decoder::AdvSimdThreeSameOpcode::kAnd:
    case Decoder::AdvSimdThreeSameOpcode::kOrr:
    case Decoder::AdvSimdThreeSameOpcode::kEor:
      // Bitwise: element size is irrelevant; all forms are handled.
      break;
    case Decoder::AdvSimdThreeSameOpcode::kCmeq:
    case Decoder::AdvSimdThreeSameOpcode::kCmgt:
      // CMEQ -> PCMPEQ{B,W,D,Q}; CMGT (signed) -> PCMPGT{B,W,D,Q}. The 64-bit
      // (2D) form needs PCMPEQQ (SSE4.1) / PCMPGTQ (SSE4.2) -- gate on the
      // host feature; the scalar D compare block below already relies on both.
      if (args.size == 0b11 &&
          !((args.opcode == Decoder::AdvSimdThreeSameOpcode::kCmeq)
                ? host_platform::kHasSSE4_1
                : host_platform::kHasSSE4_2)) {
        UndefinedReturningVoid();
        return;
      }
      break;
    default:
      UndefinedReturningVoid();
      return;
  }

  FpRegister vn = AllocTempSimdReg();
  FpRegister vm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(vn.machine_reg(), vn_off);
  builder_.GenGetSimd<16>(vm.machine_reg(), vm_off);

  // Run the packed op in place on vn (vn := vn OP vm).
  switch (args.opcode) {
    case Decoder::AdvSimdThreeSameOpcode::kAdd:
      if (args.size == 0b00) {
        GenRaw<x86_64::PaddbXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b01) {
        GenRaw<x86_64::PaddwXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b10) {
        GenRaw<x86_64::PadddXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else {
        GenRaw<x86_64::PaddqXRegXReg>(vn.machine_reg(), vm.machine_reg());
      }
      break;
    case Decoder::AdvSimdThreeSameOpcode::kSub:
      if (args.size == 0b00) {
        GenRaw<x86_64::PsubbXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b01) {
        GenRaw<x86_64::PsubwXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b10) {
        GenRaw<x86_64::PsubdXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else {
        GenRaw<x86_64::PsubqXRegXReg>(vn.machine_reg(), vm.machine_reg());
      }
      break;
    case Decoder::AdvSimdThreeSameOpcode::kMul:
      if (args.size == 0b01) {
        GenRaw<x86_64::PmullwXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else {
        GenRaw<x86_64::PmulldXRegXReg>(vn.machine_reg(), vm.machine_reg());
      }
      break;
    case Decoder::AdvSimdThreeSameOpcode::kAnd:
      GenRaw<x86_64::PandXRegXReg>(vn.machine_reg(), vm.machine_reg());
      break;
    case Decoder::AdvSimdThreeSameOpcode::kOrr:
      GenRaw<x86_64::PorXRegXReg>(vn.machine_reg(), vm.machine_reg());
      break;
    case Decoder::AdvSimdThreeSameOpcode::kEor:
      GenRaw<x86_64::PxorXRegXReg>(vn.machine_reg(), vm.machine_reg());
      break;
    case Decoder::AdvSimdThreeSameOpcode::kCmeq:
      if (args.size == 0b00) {
        GenRaw<x86_64::PcmpeqbXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b01) {
        GenRaw<x86_64::PcmpeqwXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b10) {
        GenRaw<x86_64::PcmpeqdXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else {
        GenRaw<x86_64::PcmpeqqXRegXReg>(vn.machine_reg(), vm.machine_reg());
      }
      break;
    case Decoder::AdvSimdThreeSameOpcode::kCmgt:
      if (args.size == 0b00) {
        GenRaw<x86_64::PcmpgtbXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b01) {
        GenRaw<x86_64::PcmpgtwXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else if (args.size == 0b10) {
        GenRaw<x86_64::PcmpgtdXRegXReg>(vn.machine_reg(), vm.machine_reg());
      } else {
        GenRaw<x86_64::PcmpgtqXRegXReg>(vn.machine_reg(), vm.machine_reg());
      }
      break;
    default:
      // Unreachable: the validation switch above already bailed.
      UndefinedReturningVoid();
      return;
  }

  SetVRegFull(args.rd, vn, args.q);
}

// Widen the selected 64-bit half in place. The callers have already rejected
// reserved sizes. The source registers are private copies of the guest inputs.
void HeavyOptimizerFrontend::WidenIntegerLanes(std::initializer_list<FpRegister> regs,
                                               uint8_t size,
                                               bool high,
                                               bool is_signed) {
  if (high && !is_signed) {
    // Interleave each high element with zero. This selects the upper half and
    // zero-extends in one instruction, sharing the zero across both operands.
    const auto zero = AllocZeroedSimdReg().machine_reg();
    for (auto reg : regs) {
      switch (size) {
        case 0:
          GenRaw<x86_64::PunpckhbwXRegXReg>(reg.machine_reg(), zero);
          break;
        case 1:
          GenRaw<x86_64::PunpckhwdXRegXReg>(reg.machine_reg(), zero);
          break;
        case 2:
          GenRaw<x86_64::PunpckhdqXRegXReg>(reg.machine_reg(), zero);
          break;
      }
    }
    return;
  }
  for (auto reg : regs) {
    const auto x = reg.machine_reg();
    if (high) {
      GenRaw<x86_64::PsrldqXRegImm>(x, int8_t{8});
    }
    switch (size) {
      case 0:
        if (is_signed) {
          GenRaw<x86_64::PmovsxbwXRegXReg>(x, x);
        } else {
          GenRaw<x86_64::PmovzxbwXRegXReg>(x, x);
        }
        break;
      case 1:
        if (is_signed) {
          GenRaw<x86_64::PmovsxwdXRegXReg>(x, x);
        } else {
          GenRaw<x86_64::PmovzxwdXRegXReg>(x, x);
        }
        break;
      case 2:
        if (is_signed) {
          GenRaw<x86_64::PmovsxdqXRegXReg>(x, x);
        } else {
          GenRaw<x86_64::PmovzxdqXRegXReg>(x, x);
        }
        break;
    }
  }
}

// Heavy-tier mirror of the register-domain-pure subset of
// lite_translator.h::AdvSimdThreeDiff:
//   {S,U}MULL{,2}, {S,U}MLAL{,2}, {S,U}MLSL{,2}   (widening multiply-accumulate)
//   {S,U}ADDL{,2}, {S,U}SUBL{,2}                  (widening add/sub, both narrow)
//   {S,U}ADDW{,2}, {S,U}SUBW{,2}                  (widening add/sub, Vn wide)
// at input sizes 8/16/32 (size 00/01/10) and both Q halves. Widening
// add/sub uses WidenIntegerLanes on each narrow operand. The W forms
// already have a wide first operand. The multiply subset handles its own
// widening. Q selects the low or high half of each narrow input, and the
// result always fills 128 bits (8H/4S/2D).
//
// Also mirrors the narrowing-high subset:
//   ADDHN/SUBHN/RADDHN/RSUBHN — add/sub the two wide-lane sources, then take
//   the HIGH half of each lane as the narrow result (rounding variants add a
//   half-ulp bias first). Committed via SetVRegNarrow (Q=0 zero-extend / Q2
//   merge into Vd.high).
//
// Also mirrors the saturating-doubling widening subset:
//   SQDMULL/SQDMLAL/SQDMLSL — signed saturating doubling multiply long, with
//   the accumulate/subtract forms saturating again on the add. size 01
//   (.4H->.4S, manual 32-bit saturation) and size 10 (.2S->.2D, manual 64-bit
//   saturation); size 00/11 are decoder-rejected. The remaining ThreeDiff
//   opcodes (ABDL/ABAL, PMULL) still bail to the lite tier — emit NOTHING
//   before a bail.
void HeavyOptimizerFrontend::AdvSimdThreeDiff(const Decoder::AdvSimdThreeDiffArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::AdvSimdThreeDiffOpcode;

  // PMULL/PMULL2 — polynomial multiply long over GF(2). Line-by-line mirror
  // of lite_translator.h::AdvSimdThreeDiff's kPmull block.
  //   size=11 (PMULL64): a single PCLMULQDQ (x86 CLMUL is an exact GF(2)
  //     carry-less multiply, semantically identical to ARM PMULL64). Q=0
  //     multiplies the low qwords (imm 0x00 = Pclmullqlqdq); Q=1/PMULL2
  //     multiplies the high qwords (imm 0x11 = Pclmulhqhqdq).
  //   size=00 (PMULL .8H, poly8 widening): 8 independent 8-bit polynomial
  //     products widened to 16-bit. Widen the low 8 bytes (Q=1/PMULL2 takes
  //     bytes 8..15) to 16-bit lanes (PMOVZXBW), then run the per-bit carry-
  //     less shift-and-XOR loop in 16-bit lanes. Each lane holds a value <256
  //     and the degree-14 product fits in 16 bits, so the PSLLW shifts never
  //     spill across lanes (no per-lane masking needed). The bit-i selector is
  //     PSLLW(b, 15-i) then PSRAW 15, broadcasting bit i to the whole lane.
  //   size in {01,10} is reserved for PMULL and bails.
  // The "long" result always fills 128 bits, so SetVRegFull q=true regardless
  // of the Q ("2") variant.
  if (args.opcode == Op::kPmull) {
    const int32_t vn_o =
        GetVRegOffset(args.rn);
    const int32_t vm_o =
        GetVRegOffset(args.rm);
    if (args.size == 0b11) {
      FpRegister xn = AllocTempSimdReg();
      FpRegister xm = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_o);
      builder_.GenGetSimd<16>(xm.machine_reg(), vm_o);
      const int8_t imm = args.q ? int8_t{0x11} : int8_t{0x00};
      GenRaw<x86_64::PclmulqdqXRegXRegImm>(xn.machine_reg(), xm.machine_reg(), imm);
      SetVRegFull(args.rd, xn, /*q=*/true);
      return;
    }
    if (args.size == 0b00) {  // PMULL/PMULL2 .8H (poly8 widening)
      const int32_t extra = args.q ? 8 : 0;
      FpRegister za = AllocTempSimdReg();
      FpRegister zb = AllocTempSimdReg();
      FpRegister acc = AllocZeroedSimdReg();  // PXOR acc,acc
      FpRegister shifted = AllocTempSimdReg();
      FpRegister sel = AllocTempSimdReg();
      // MOVSD zero-extends bits [127:64]; PMOVZXBW then widens 8 bytes -> 8
      // 16-bit lanes (Q=1 loads bytes 8..15 via the +8 offset).
      builder_.GenGetSimd<8>(za.machine_reg(), vn_o + extra);
      builder_.GenGetSimd<8>(zb.machine_reg(), vm_o + extra);
      GenRaw<x86_64::PmovzxbwXRegXReg>(za.machine_reg(), za.machine_reg());
      GenRaw<x86_64::PmovzxbwXRegXReg>(zb.machine_reg(), zb.machine_reg());
      for (int i = 0; i < 8; ++i) {
        GenRaw<x86_64::MovdqaXRegXReg>(shifted.machine_reg(), za.machine_reg());
        if (i != 0) {
          GenRaw<x86_64::PsllwXRegImm>(shifted.machine_reg(), static_cast<int8_t>(i));
        }
        // sel = 0xFFFF per lane where bit i of zb is set.
        GenRaw<x86_64::MovdqaXRegXReg>(sel.machine_reg(), zb.machine_reg());
        if (15 - i != 0) {
          GenRaw<x86_64::PsllwXRegImm>(sel.machine_reg(), static_cast<int8_t>(15 - i));
        }
        GenRaw<x86_64::PsrawXRegImm>(sel.machine_reg(), int8_t{15});
        GenRaw<x86_64::PandXRegXReg>(shifted.machine_reg(), sel.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(acc.machine_reg(), shifted.machine_reg());
      }
      SetVRegFull(args.rd, acc, /*q=*/true);
      return;
    }
    UndefinedReturningVoid();  // size in {01,10} reserved
    return;
  }

  // Widening add/sub subset: {S,U}ADDL/{S,U}SUBL (both sources narrow) and
  // {S,U}ADDW/{S,U}SUBW (Vn already a wide-lane 128-bit vector). Handle first;
  // fall through to the multiply-accumulate subset otherwise.
  const bool is_addl = (args.opcode == Op::kSaddl || args.opcode == Op::kUaddl);
  const bool is_subl = (args.opcode == Op::kSsubl || args.opcode == Op::kUsubl);
  const bool is_addw = (args.opcode == Op::kSaddw || args.opcode == Op::kUaddw);
  const bool is_subw = (args.opcode == Op::kSsubw || args.opcode == Op::kUsubw);
  if (is_addl || is_subl || is_addw || is_subw) {
    if (args.size > 0b10) {
      UndefinedReturningVoid();
      return;
    }
    const bool addsub_signed = (args.opcode == Op::kSaddl ||
                                args.opcode == Op::kSsubl ||
                                args.opcode == Op::kSaddw ||
                                args.opcode == Op::kSsubw);
    const bool is_add = (is_addl || is_addw);
    const bool n_is_wide = (is_addw || is_subw);
    const int32_t vn_off_as =
        GetVRegOffset(args.rn);
    const int32_t vm_off_as =
        GetVRegOffset(args.rm);

    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off_as);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off_as);
    // The W forms already hold a full-width first operand.
    if (n_is_wide) {
      WidenIntegerLanes({xm}, args.size, args.q, addsub_signed);
    } else {
      WidenIntegerLanes({xn, xm}, args.size, args.q, addsub_signed);
    }
    // xn = Vn +/- Vm at the wide lane width.
    switch (args.size) {
      case 0b00:
        if (is_add)
          GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        else
          GenRaw<x86_64::PsubwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      case 0b01:
        if (is_add)
          GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xm.machine_reg());
        else
          GenRaw<x86_64::PsubdXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      case 0b10:
        if (is_add)
          GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        else
          GenRaw<x86_64::PsubqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
    }
    SetVRegFull(args.rd, xn, /*q=*/true);
    return;
  }

  // SABDL/UABDL (absolute-difference-long) and SABAL/UABAL (abs-diff-long
  // accumulate). Widen both narrow sources (Q selects the low/high 64 of
  // Vn/Vm), then abs(a - b) at the widened lane width:
  //   size=00/01: max(a,b) - min(a,b) via PMAXS*/PMINS* (signed) or
  //               PMAXU*/PMINU* (unsigned), then PSUB.
  //   size=10   : no 64-bit SSE lane-wise max/min, so diff = a - b (PSUBQ
  //               after the sign/zero-widening), then a Pcmpgtq-against-zero
  //               signed-abs: mask = (0 > diff); abs = (diff ^ mask) - mask.
  // ABAL then accumulates the abs-diff into Vd. The result always fills 128
  // bits (8H/4S/2D). Mirrors lite_translator.h::AdvSimdThreeDiff's
  // SABDL/UABDL/SABAL/UABAL block size-by-size.
  if (args.opcode == Op::kSabdl || args.opcode == Op::kUabdl ||
      args.opcode == Op::kSabal || args.opcode == Op::kUabal) {
    if (args.size > 0b10) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_signed =
        (args.opcode == Op::kSabdl || args.opcode == Op::kSabal);
    const bool is_abal =
        (args.opcode == Op::kSabal || args.opcode == Op::kUabal);
    const int32_t vn_off_ab =
        GetVRegOffset(args.rn);
    const int32_t vm_off_ab =
        GetVRegOffset(args.rm);
    const int32_t vd_off_ab =
        GetVRegOffset(args.rd);

    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off_ab);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off_ab);
    // Q=1 ("2" form) selects the upper 64 of the narrow sources.
    if (args.q) {
      GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
      GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{8});
    }
    // Widen both narrow sources to the wide lane width.
    switch (args.size) {
      case 0b00:
        if (is_signed) {
          GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovsxbwXRegXReg>(xm.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovzxbwXRegXReg>(xm.machine_reg(), xm.machine_reg());
        }
        break;
      case 0b01:
        if (is_signed) {
          GenRaw<x86_64::PmovsxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovsxwdXRegXReg>(xm.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PmovzxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovzxwdXRegXReg>(xm.machine_reg(), xm.machine_reg());
        }
        break;
      case 0b10:
        if (is_signed) {
          GenRaw<x86_64::PmovsxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovsxdqXRegXReg>(xm.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PmovzxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovzxdqXRegXReg>(xm.machine_reg(), xm.machine_reg());
        }
        break;
    }

    if (args.size == 0b10) {
      // 32->64: diff = a - b at 64-bit lane width, then signed-abs via
      // Pcmpgtq against zero. Correct for both signs because the widening
      // already injected the correct sign/zero extension.
      GenRaw<x86_64::PsubqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      FpRegister mask = AllocZeroedSimdReg();
      GenRaw<x86_64::PcmpgtqXRegXReg>(mask.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), mask.machine_reg());
      GenRaw<x86_64::PsubqXRegXReg>(xn.machine_reg(), mask.machine_reg());
      if (is_abal) {
        FpRegister xd = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xd.machine_reg(), vd_off_ab);
        GenRaw<x86_64::PaddqXRegXReg>(xd.machine_reg(), xn.machine_reg());
        SetVRegFull(args.rd, xd, /*q=*/true);
      } else {
        SetVRegFull(args.rd, xn, /*q=*/true);
      }
      return;
    }

    // 8->16 / 16->32: abs diff = max(a,b) - min(a,b). Copy Vn into xmax
    // (max clobbers its dst), leaving xn to hold the min.
    FpRegister xmax = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(xmax.machine_reg(), xn.machine_reg());
    if (args.size == 0b00) {
      if (is_signed) {
        GenRaw<x86_64::PmaxswXRegXReg>(xmax.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PminswXRegXReg>(xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PmaxuwXRegXReg>(xmax.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PminuwXRegXReg>(xn.machine_reg(), xm.machine_reg());
      }
      GenRaw<x86_64::PsubwXRegXReg>(xmax.machine_reg(), xn.machine_reg());
    } else {  // size == 0b01
      if (is_signed) {
        GenRaw<x86_64::PmaxsdXRegXReg>(xmax.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PminsdXRegXReg>(xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PmaxudXRegXReg>(xmax.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PminudXRegXReg>(xn.machine_reg(), xm.machine_reg());
      }
      GenRaw<x86_64::PsubdXRegXReg>(xmax.machine_reg(), xn.machine_reg());
    }
    if (is_abal) {
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xd.machine_reg(), vd_off_ab);
      if (args.size == 0b00) {
        GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xmax.machine_reg());
      } else {
        GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xmax.machine_reg());
      }
      SetVRegFull(args.rd, xd, /*q=*/true);
    } else {
      SetVRegFull(args.rd, xmax, /*q=*/true);
    }
    return;
  }

  // ADDHN/SUBHN/RADDHN/RSUBHN — add/sub the two wide-lane sources, then take
  // the HIGH half of each lane as the narrow result. size 00/01/10 selects
  // source lane 16/32/64 -> narrow dst 8/16/32. Rounding variants add a
  // half-ulp bias (1 << (esize-1) of the SOURCE lane, i.e. bit just below the
  // >>esize truncation point) before the shift. size=00: PADDW/PSUBW, >>8,
  // PACKUSWB gathers the 8 high-bytes to the low 64. size=01: PADDD/PSUBD,
  // >>16, PACKUSDW. size=10: PADDQ/PSUBQ, >>32, PSHUFD 0b00001000 gathers
  // dwords {0,2} to the low 64 (no 64->32 pack). The narrow result is
  // committed via SetVRegNarrow (Q=0 zero-extend / Q2 merge into Vd.high).
  // Mirrors lite_translator.h::AdvSimdThreeDiff's ADDHN/SUBHN block.
  if (args.opcode == Op::kAddhn || args.opcode == Op::kSubhn ||
      args.opcode == Op::kRaddhn || args.opcode == Op::kRsubhn) {
    if (args.size > 0b10) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_sub = (args.opcode == Op::kSubhn || args.opcode == Op::kRsubhn);
    const bool is_round = (args.opcode == Op::kRaddhn || args.opcode == Op::kRsubhn);
    const int32_t vn_o =
        GetVRegOffset(args.rn);
    const int32_t vm_o =
        GetVRegOffset(args.rm);
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_o);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_o);

    // Materialize a broadcast constant (`pattern` in both qwords) for the
    // rounding bias.
    auto broadcast = [&](uint64_t pattern) -> FpRegister {
      FpRegister x = AllocTempSimdReg();
      Register gr =
          std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(pattern)));
      GenRaw<x86_64::MovqXRegReg>(x.machine_reg(), gr);
      GenRaw<x86_64::PinsrqXRegRegImm>(x.machine_reg(), gr, int8_t{1});
      return x;
    };

    if (args.size == 0b10) {
      if (is_sub) {
        GenRaw<x86_64::PsubqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      }
      if (is_round) {
        FpRegister xr = broadcast(uint64_t{0x0000000080000000ULL});
        GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xr.machine_reg());
      }
      GenRaw<x86_64::PsrlqXRegImm>(xn.machine_reg(), int8_t{32});
      GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0b00001000});
      SetVRegNarrow(args.rd, xn, args.q);
      return;
    }
    if (args.size == 0b00) {
      if (is_sub) {
        GenRaw<x86_64::PsubwXRegXReg>(xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xm.machine_reg());
      }
      if (is_round) {
        FpRegister xr = broadcast(uint64_t{0x0080008000800080ULL});
        GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xr.machine_reg());
      }
      GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), int8_t{8});
      FpRegister xz = AllocZeroedSimdReg();
      GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xz.machine_reg());
    } else {  // size == 0b01
      if (is_sub) {
        GenRaw<x86_64::PsubdXRegXReg>(xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xm.machine_reg());
      }
      if (is_round) {
        FpRegister xr = broadcast(uint64_t{0x0000800000008000ULL});
        GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xr.machine_reg());
      }
      GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), int8_t{16});
      FpRegister xz = AllocZeroedSimdReg();
      GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xz.machine_reg());
    }
    SetVRegNarrow(args.rd, xn, args.q);
    return;
  }

  // SQDMULL/SQDMLAL/SQDMLSL — signed saturating doubling multiply long (+
  // saturating accumulate/subtract). Line-by-line mirror of
  // lite_translator.h::AdvSimdThreeDiff's SQDMULL block. Only size=01
  // (.4H->.4S) and size=10 (.2S->.2D) are defined (size 00/11 are
  // decoder-rejected). The exact lane products are doubled with manual
  // saturation of the single INT_MIN^2 overflow lane (product == 2^30 / 2^62
  // -> SMAX), then the accumulate forms apply a second signed-saturating
  // add/sub via the (a^P)&(a^res) sign-bit overflow-detection idiom. The
  // "long" result always fills 128 bits, so SetVRegFull q=true regardless of
  // the Q ("2") bit, which only selects the upper half of the narrow sources.
  if (args.opcode == Op::kSqdmull || args.opcode == Op::kSqdmlal ||
      args.opcode == Op::kSqdmlsl) {
    if (args.size != 0b01 && args.size != 0b10) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_acc = (args.opcode != Op::kSqdmull);
    const bool is_sub = (args.opcode == Op::kSqdmlsl);
    const int32_t vn_o =
        GetVRegOffset(args.rn);
    const int32_t vm_o =
        GetVRegOffset(args.rm);
    const int32_t vd_o =
        GetVRegOffset(args.rd);

    // Materialize a broadcast constant (`pattern` in both qwords).
    auto broadcast = [&](uint64_t pattern) -> FpRegister {
      FpRegister x = AllocTempSimdReg();
      Register gr =
          std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(pattern)));
      GenRaw<x86_64::MovqXRegReg>(x.machine_reg(), gr);
      GenRaw<x86_64::PinsrqXRegRegImm>(x.machine_reg(), gr, int8_t{1});
      return x;
    };

    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_o);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_o);
    // Q=1 ("2") forms take the upper 64 bits of the narrow sources.
    if (args.q) {
      GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
      GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{8});
    }

    // Compute the doubled, saturated product P into xP (128 bits: 4S or 2D).
    Register product_qc;
    FpRegister xP = broadcast(args.size == 0b01 ? uint64_t{0x4000000040000000ULL}
                                                : uint64_t{0x4000000000000000ULL});
    if (args.size == 0b01) {
      GenRaw<x86_64::PmovsxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PmovsxwdXRegXReg>(xm.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PmulldXRegXReg>(xn.machine_reg(), xm.machine_reg());
      // xP starts as INT16_MIN^2 (0x40000000 per lane); mark == lanes.
      GenRaw<x86_64::PcmpeqdXRegXReg>(xP.machine_reg(), xn.machine_reg());
      product_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xP.machine_reg()));
      GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xn.machine_reg());  // double
      FpRegister xsat = broadcast(uint64_t{0x7FFFFFFF7FFFFFFFULL});
      GenRaw<x86_64::PandXRegXReg>(xsat.machine_reg(), xP.machine_reg());  // SMAX in sat lanes
      GenRaw<x86_64::PandnXRegXReg>(xP.machine_reg(), xn.machine_reg());   // doubled in non-sat
      GenRaw<x86_64::PorXRegXReg>(xP.machine_reg(), xsat.machine_reg());   // xP = P
    } else {  // size == 0b10
      GenRaw<x86_64::PmovsxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PmovsxdqXRegXReg>(xm.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PmuldqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      // xP starts as INT32_MIN^2 (2^62 per qword); mark == lanes.
      GenRaw<x86_64::PcmpeqqXRegXReg>(xP.machine_reg(), xn.machine_reg());
      product_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xP.machine_reg()));
      GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xn.machine_reg());  // double
      FpRegister xsat = broadcast(uint64_t{0x7FFFFFFFFFFFFFFFULL});
      GenRaw<x86_64::PandXRegXReg>(xsat.machine_reg(), xP.machine_reg());
      GenRaw<x86_64::PandnXRegXReg>(xP.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(xP.machine_reg(), xsat.machine_reg());
    }

    auto set_qc = [&](Register bits) {
      EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::AddlRegImm>(bits, int32_t{(1 << 27) - 1})));
    };
    if (!is_acc) {
      set_qc(product_qc);
      SetVRegFull(args.rd, xP, /*q=*/true);
      return;
    }

    // Signed saturating accumulate: result = SignedSat(Vd +/- P). a = Vd.
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_o);
    FpRegister xres = AllocTempSimdReg();
    FpRegister xof = AllocTempSimdReg();
    FpRegister xtmp = AllocTempSimdReg();
    if (args.size == 0b01) {
      if (is_sub) {
        GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(xres.machine_reg(), xP.machine_reg());  // diff = a - P
        GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xP.machine_reg());  // a ^ P
        GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // a ^ diff
        GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
      } else {
        GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PadddXRegXReg>(xres.machine_reg(), xP.machine_reg());  // sum = a + P
        GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xres.machine_reg());  // a ^ sum
        GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xP.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // P ^ sum
        GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
      }
      GenRaw<x86_64::PsradXRegImm>(xof.machine_reg(), int8_t{31});  // overflow lanes
      // Either the doubled product or the accumulation can saturate.
      Register acc_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xof.machine_reg()));
      set_qc(std::get<0>(GenInPlace<x86_64::OrlRegReg>(product_qc, acc_qc)));
      GenRaw<x86_64::PsradXRegImm>(xd.machine_reg(), int8_t{31});   // a's sign (0 / -1)
      FpRegister xmaxc = broadcast(uint64_t{0x7FFFFFFF7FFFFFFFULL});
      GenRaw<x86_64::PxorXRegXReg>(xd.machine_reg(),
                                   xmaxc.machine_reg());                  // sat = (a>>31)^INT32_MAX
      GenRaw<x86_64::PandXRegXReg>(xd.machine_reg(), xof.machine_reg());  // sat in overflow lanes
      GenRaw<x86_64::PandnXRegXReg>(xof.machine_reg(),
                                    xres.machine_reg());  // result in non-overflow
      GenRaw<x86_64::PorXRegXReg>(xd.machine_reg(), xof.machine_reg());
      SetVRegFull(args.rd, xd, /*q=*/true);
      return;
    }
    // size == 0b10 accumulate (64-bit signed saturating).
    FpRegister xzero = AllocZeroedSimdReg();
    if (is_sub) {
      GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PsubqXRegXReg>(xres.machine_reg(), xP.machine_reg());  // diff = a - P
      GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xP.machine_reg());  // a ^ P
      GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // a ^ diff
      GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
    } else {
      GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PaddqXRegXReg>(xres.machine_reg(), xP.machine_reg());  // sum = a + P
      GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xres.machine_reg());  // a ^ sum
      GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xP.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // P ^ sum
      GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
    }
    // overflow_mask (xtmp) = all-ones per qword where xof < 0 (sign set).
    GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xzero.machine_reg());
    GenRaw<x86_64::PcmpgtqXRegXReg>(xtmp.machine_reg(), xof.machine_reg());
    // Either the doubled product or the accumulation can saturate.
    Register acc_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xtmp.machine_reg()));
    set_qc(std::get<0>(GenInPlace<x86_64::OrlRegReg>(product_qc, acc_qc)));
    // sat = sign(a) ^ INT64_MAX  (INT64_MIN if a<0, else INT64_MAX).
    GenRaw<x86_64::PcmpgtqXRegXReg>(xzero.machine_reg(), xd.machine_reg());  // all-ones where a<0
    FpRegister xmaxc = broadcast(uint64_t{0x7FFFFFFFFFFFFFFFULL});
    GenRaw<x86_64::PxorXRegXReg>(xzero.machine_reg(), xmaxc.machine_reg());  // xzero = sat value
    GenRaw<x86_64::PandXRegXReg>(xzero.machine_reg(), xtmp.machine_reg());  // sat in overflow lanes
    GenRaw<x86_64::PandnXRegXReg>(xtmp.machine_reg(),
                                  xres.machine_reg());  // result in non-overflow
    GenRaw<x86_64::PorXRegXReg>(xzero.machine_reg(), xtmp.machine_reg());
    SetVRegFull(args.rd, xzero, /*q=*/true);
    return;
  }

  const bool is_mull = (args.opcode == Op::kSmull || args.opcode == Op::kUmull);
  const bool is_mlal = (args.opcode == Op::kSmlal || args.opcode == Op::kUmlal);
  const bool is_mlsl = (args.opcode == Op::kSmlsl || args.opcode == Op::kUmlsl);
  if ((!is_mull && !is_mlal && !is_mlsl) || args.size > 0b10) {
    UndefinedReturningVoid();
    return;
  }
  const bool is_signed = (args.opcode == Op::kSmull ||
                          args.opcode == Op::kSmlal ||
                          args.opcode == Op::kSmlsl);
  const int32_t vn_off =
      GetVRegOffset(args.rn);
  const int32_t vm_off =
      GetVRegOffset(args.rm);

  FpRegister xn = AllocTempSimdReg();
  FpRegister xm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
  builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
  switch (args.size) {
    case 0b00:
      if (args.q) {
        GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
        GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{8});
      }
      if (is_signed) {
        GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PmovsxbwXRegXReg>(xm.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PmovzxbwXRegXReg>(xm.machine_reg(), xm.machine_reg());
      }
      GenRaw<x86_64::PmullwXRegXReg>(xn.machine_reg(), xm.machine_reg());
      break;
    case 0b01: {
      // Multiply all eight pairs in parallel. The low word is independent
      // of signedness. Interleaving selects either half without shifting.
      FpRegister hi = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(hi.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PmullwXRegXReg>(xn.machine_reg(), xm.machine_reg());
      if (is_signed) {
        GenRaw<x86_64::PmulhwXRegXReg>(hi.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PmulhuwXRegXReg>(hi.machine_reg(), xm.machine_reg());
      }
      if (args.q) {
        GenRaw<x86_64::PunpckhwdXRegXReg>(xn.machine_reg(), hi.machine_reg());
      } else {
        GenRaw<x86_64::PunpcklwdXRegXReg>(xn.machine_reg(), hi.machine_reg());
      }
      break;
    }
    case 0b10: {
      // PMUL{U}DQ only consumes dwords 0 and 2. Select [0,0,1,1] or
      // [2,2,3,3] directly instead of shifting and extending twice.
      const int8_t lanes = static_cast<int8_t>(args.q ? 0xfa : 0x50);
      GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), lanes);
      GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), lanes);
      if (is_signed) {
        GenRaw<x86_64::PmuldqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      } else {
        GenRaw<x86_64::PmuludqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      }
      break;
    }
  }

  if (is_mull) {
    const auto* product = builder_.bb()->insn_list().back();
    SetVRegFull(args.rd, xn, /*q=*/true);
    if (args.size == 0) {
      byte_products_.emplace(builder_.bb()->insn_list().back(), PairOp{product, is_signed, vm_off, args.q});
    }
    return;
  }

  const int32_t vd_off =
      GetVRegOffset(args.rd);
  FpRegister xd = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
  switch (args.size) {
    case 0b00:
      if (is_mlal) {
        GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PsubwXRegXReg>(xd.machine_reg(), xn.machine_reg());
      }
      break;
    case 0b01:
      if (is_mlal) {
        GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PsubdXRegXReg>(xd.machine_reg(), xn.machine_reg());
      }
      break;
    case 0b10:
      if (is_mlal) {
        GenRaw<x86_64::PaddqXRegXReg>(xd.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PsubqXRegXReg>(xd.machine_reg(), xn.machine_reg());
      }
      break;
  }
  SetVRegFull(args.rd, xd, /*q=*/true);
}

// Heavy-tier mirror of the lite AdvSimdSingleStruct lowering
// (lite_translator.h). Covers the same subset the lite tier does: LD1R
// (replicate one element to every lane), single-element LD1 (load one lane),
// and single-element ST1 (store one lane), all with num_regs == 1 — critical
// for the dynamic linker's calculate_gnu_hash_neon tail (`ld1r v3.4s, [x10],
// #4`), which otherwise bails heavy->lite on every symbol resolve. Every
// element move routes mem<->lane through a GP temp (the heavy tier has no
// memory-operand PINSR/PEXTR, only the register forms), each guest-memory
// access carries a recovery block, and the v[] slot is always accessed
// full-width (GenGetSimd<16>/GenSetSimd<16>) so the optimizer's 16-byte
// slot store/load forwarding is never split by a narrow sub-lane access
// (see the UMOV/INS-element note above). LD1R starts from a zeroed XMM and
// only fills the active lanes, so Q=0 upper-half zeroing is automatic.
void HeavyOptimizerFrontend::AdvSimdSingleStruct(const Decoder::AdvSimdSingleStructArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::AdvSimdSingleStructOp;
  const bool is_replicate = args.is_replicate;
  const bool is_single_store = (args.op == Op::kSt1 || args.op == Op::kSt2 ||
                                args.op == Op::kSt3 || args.op == Op::kSt4);
  if (args.num_regs < 1 || args.num_regs > 4 || args.size > 3) {
    UndefinedReturningVoid();
    return;
  }
  const int esize = 1 << args.size;  // 1/2/4/8 bytes (B/H/S/D).
  const int32_t vec_bytes = args.q ? 16 : 8;

  Register base_orig = (args.rn == 31) ? GetSp() : GetReg(args.rn);
  Register base = ApplyTbi(base_orig);

  if (is_single_store) {
    // ST1-ST4 lane: for each of the num_regs consecutive registers (mod 32),
    // full-width v[reg] load, PEXTR lane->gp, MOV* gp->mem at consecutive
    // element offsets (+recovery). A fault on any element re-executes the
    // whole instruction from the interpreter; earlier partial stores are
    // architecturally permitted.
    const int8_t lane = static_cast<int8_t>(args.index);
    for (unsigned r = 0; r < args.num_regs; ++r) {
      const uint8_t reg = static_cast<uint8_t>((args.rt + r) & 31);
      const int32_t disp = static_cast<int32_t>(r) * esize;
      FpRegister xmm = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xmm.machine_reg(), GetVRegOffset(reg));
      Register elem;
      switch (esize) {
        case 1:
          elem = std::get<0>(Gen<x86_64::PextrbRegXRegImm>(xmm.machine_reg(), lane));
          Gen<x86_64::MovbOpReg>({.base = base, .disp = disp}, elem);
          break;
        case 2:
          elem = std::get<0>(Gen<x86_64::PextrwRegXRegImm>(xmm.machine_reg(), lane));
          Gen<x86_64::MovwOpReg>({.base = base, .disp = disp}, elem);
          break;
        case 4:
          elem = std::get<0>(Gen<x86_64::PextrdRegXRegImm>(xmm.machine_reg(), lane));
          Gen<x86_64::MovlOpReg>({.base = base, .disp = disp}, elem);
          break;
        default:  // esize == 8
          elem = std::get<0>(Gen<x86_64::PextrqRegXRegImm>(xmm.machine_reg(), lane));
          Gen<x86_64::MovqOpReg>({.base = base, .disp = disp}, elem);
          break;
      }
      GenRecoveryBlockForLastInsn();
    }
  } else if (is_replicate) {
    // LD1R-LD4R: each of the num_regs consecutive registers gets its OWN
    // element, loaded from consecutive memory offsets (+recovery), broadcast
    // via PINSR into every lane. Starting from a zeroed XMM leaves the upper
    // 64 bits zero for Q=0.
    const int num_lanes = vec_bytes / esize;
    for (unsigned r = 0; r < args.num_regs; ++r) {
      const uint8_t reg = static_cast<uint8_t>((args.rt + r) & 31);
      const int32_t disp = static_cast<int32_t>(r) * esize;
      FpRegister xmm = AllocZeroedSimdReg();
      Register elem;
      switch (esize) {
        case 1:
          elem = std::get<0>(Gen<x86_64::MovzxblRegOp>({.base = base, .disp = disp}));
          break;
        case 2:
          elem = std::get<0>(Gen<x86_64::MovzxwlRegOp>({.base = base, .disp = disp}));
          break;
        case 4:
          elem = std::get<0>(Gen<x86_64::MovlRegOp>({.base = base, .disp = disp}));
          break;
        default:  // esize == 8
          elem = std::get<0>(Gen<x86_64::MovqRegOp>({.base = base, .disp = disp}));
          break;
      }
      GenRecoveryBlockForLastInsn();
      for (int l = 0; l < num_lanes; l++) {
        const int8_t lane = static_cast<int8_t>(l);
        switch (esize) {
          case 1:
            GenRaw<x86_64::PinsrbXRegRegImm>(xmm.machine_reg(), elem, lane);
            break;
          case 2:
            GenRaw<x86_64::PinsrwXRegRegImm>(xmm.machine_reg(), elem, lane);
            break;
          case 4:
            GenRaw<x86_64::PinsrdXRegRegImm>(xmm.machine_reg(), elem, lane);
            break;
          default:  // esize == 8
            GenRaw<x86_64::PinsrqXRegRegImm>(xmm.machine_reg(), elem, lane);
            break;
        }
      }
      builder_.GenSetSimd<16>(GetVRegOffset(reg), xmm.machine_reg());
    }
  } else {
    // LD1-LD4 single lane: for each of the num_regs consecutive registers,
    // load full-width v[reg], PINSR the element loaded from its consecutive
    // memory offset into lane[index] (preserving the other lanes), store back
    // full-width.
    const int8_t lane = static_cast<int8_t>(args.index);
    for (unsigned r = 0; r < args.num_regs; ++r) {
      const uint8_t reg = static_cast<uint8_t>((args.rt + r) & 31);
      const int32_t disp = static_cast<int32_t>(r) * esize;
      FpRegister xmm = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xmm.machine_reg(), GetVRegOffset(reg));
      Register elem;
      switch (esize) {
        case 1:
          elem = std::get<0>(Gen<x86_64::MovzxblRegOp>({.base = base, .disp = disp}));
          GenRecoveryBlockForLastInsn();
          GenRaw<x86_64::PinsrbXRegRegImm>(xmm.machine_reg(), elem, lane);
          break;
        case 2:
          elem = std::get<0>(Gen<x86_64::MovzxwlRegOp>({.base = base, .disp = disp}));
          GenRecoveryBlockForLastInsn();
          GenRaw<x86_64::PinsrwXRegRegImm>(xmm.machine_reg(), elem, lane);
          break;
        case 4:
          elem = std::get<0>(Gen<x86_64::MovlRegOp>({.base = base, .disp = disp}));
          GenRecoveryBlockForLastInsn();
          GenRaw<x86_64::PinsrdXRegRegImm>(xmm.machine_reg(), elem, lane);
          break;
        default:  // esize == 8
          elem = std::get<0>(Gen<x86_64::MovqRegOp>({.base = base, .disp = disp}));
          GenRecoveryBlockForLastInsn();
          GenRaw<x86_64::PinsrqXRegRegImm>(xmm.machine_reg(), elem, lane);
          break;
      }
      builder_.GenSetSimd<16>(GetVRegOffset(reg), xmm.machine_reg());
    }
  }

  if (args.postindex) {
    // Writeback preserves the original (un-TBI-masked) top byte, so re-read
    // the base register rather than reusing the masked access address.
    Register reread_base = (args.rn == 31) ? GetSp() : GetReg(args.rn);
    Register new_base = Copy(reread_base);
    if (args.rm == 31) {
      // Immediate post-index: total bytes accessed = num_regs * esize.
      new_base = std::get<0>(
          GenInPlace<x86_64::AddqRegImm>(new_base, static_cast<int32_t>(args.num_regs) * esize));
    } else {
      Register rm_val = GetReg(args.rm);
      new_base = std::get<0>(GenInPlace<x86_64::AddqRegReg>(new_base, rm_val));
    }
    if (args.rn == 31) {
      SetSp(new_base);
    } else {
      SetReg(args.rn, new_base);
    }
  }
}

// Vn, or its low half with the inactive upper lanes zero: a conversion of
// arbitrary bits there would raise exceptions.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::GetVRegVector(uint8_t reg, bool q) {
  FpRegister x = AllocTempSimdReg();
  if (q) {
    builder_.GenGetSimd<16>(x.machine_reg(), GetVRegOffset(reg));
  } else {
    FpRegister low = GetVRegScalar(reg, /*is_double=*/true);
    GenRaw<x86_64::MovqXRegXReg>(x.machine_reg(), low.machine_reg());
  }
  return x;
}

// Four lanes with the same bits.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitSplat32(uint32_t bits) {
  FpRegister x = AllocTempSimdReg();
  Register gp = std::get<0>(Gen<x86_64::MovlRegImm>(static_cast<int32_t>(bits)));
  GenRaw<x86_64::MovdXRegReg>(x.machine_reg(), gp);
  GenRaw<x86_64::PshufdXRegXRegImm>(x.machine_reg(), x.machine_reg(), int8_t{0});
  return x;
}

// Four FP32 lanes to int32, truncating. CVTTPS2DQ returns INT32_MIN for a NaN and
// for anything out of range, Arm 0 and the nearest value in range. INT32_MIN is
// already right for negative overflow. Flip its bits for positive overflow and
// clear the result for NaNs of either sign.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitFcvtzsLanes(FpRegister input) {
  auto high = CopySimd(input).machine_reg();
  auto nan = CopySimd(input).machine_reg();
  auto x = input.machine_reg();
  GenRaw<x86_64::PcmpgtdXRegXReg>(high, EmitSplat32(0x4effffff).machine_reg());
  GenRaw<x86_64::CmpunordpsXRegXReg>(nan, x);
  GenRaw<x86_64::Cvttps2dqXRegXReg>(x, x)->set_has_side_effects();
  GenRaw<x86_64::PxorXRegXReg>(x, high);
  GenRaw<x86_64::PandnXRegXReg>(nan, x);
  return FpRegister{nan};
}

// Replace invalid lanes with quiet NaNs before scaling and rounding.
// CVTT reports IOC for those lanes and does not lose other lanes' IXC.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitFcvtzuLanes(
    FpRegister input, FcvtRound mode, unsigned fbits) {
  using Table = FcvtLaneFactors;
  auto base = std::get<0>(Gen<x86_64::MovqRegImm>(
      reinterpret_cast<uintptr_t>(&GetFcvtLaneFactors(fbits, mode))));
  auto load = [&](int32_t disp) {
    return std::get<0>(Gen<x86_64::MovdqaXRegOp>({.base = base, .disp = disp}));
  };
  auto x = input.machine_reg();
  auto zero = load(offsetof(Table, lower));
  // An unordered comparison is false and selects 0 for both NaN signs.
  if (mode == FcvtRound::kNearest || mode == FcvtRound::kDown) {
    GenRaw<x86_64::CmplepsXRegXReg>(zero, x);
  } else {
    GenRaw<x86_64::CmpltpsXRegXReg>(zero, x);
  }
  GenRaw<x86_64::PcmpeqdXRegXReg>(zero, AllocZeroedSimdReg().machine_reg());
  auto upper = load(offsetof(Table, upper));
  auto high = CopySimd(FpRegister{upper}).machine_reg();
  GenRaw<x86_64::CmplepsXRegXReg>(high, x);
  auto offset = load(offsetof(Table, split));
  GenRaw<x86_64::CmplepsXRegXReg>(offset, x);
  GenRaw<x86_64::PandXRegXReg>(offset, upper);
  GenRaw<x86_64::PorXRegXReg>(x, zero);
  GenRaw<x86_64::PorXRegXReg>(x, high);
  // x - 2^(32-fbits) is exact on [2^(31-fbits), 2^(32-fbits)).
  // The signed conversion then gives the desired bits directly.
  GenRaw<x86_64::SubpsXRegXReg>(x, offset);
  if (fbits) GenRaw<x86_64::MulpsXRegXReg>(x, load(offsetof(Table, scale)));
  if (mode != FcvtRound::kZero) {
    GenRaw<x86_64::RoundpsXRegXRegImm>(x, x, FcvtRoundImm(mode))->set_has_side_effects();
  }
  GenRaw<x86_64::Cvttps2dqXRegXReg>(x, x)->set_has_side_effects();
  GenRaw<x86_64::PorXRegXReg>(x, high);
  GenRaw<x86_64::PandnXRegXReg>(zero, x);
  return FpRegister{zero};
}

// The caller clears inactive lanes and flushes subnormals before checking
// the unsigned lower bound, including negative inputs rounded toward -inf.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitFcvtIntegerLanes(
    FpRegister input, bool is_unsigned, FcvtRound mode, unsigned fbits) {
  if (is_unsigned) return EmitFcvtzuLanes(input, mode, fbits);
  const auto x = input.machine_reg();
  if (fbits) {
    // Mark positive overflow before scaling and keep the negative
    // product within -2^32. CVTT handles [-2^32, -2^31) directly.
    using Table = FcvtLaneFactors;
    auto base = std::get<0>(Gen<x86_64::MovqRegImm>(
        reinterpret_cast<uintptr_t>(&GetFcvtLaneFactors(fbits, mode))));
    auto load = [&](int32_t disp) {
      return std::get<0>(Gen<x86_64::MovdqaXRegOp>({.base = base, .disp = disp}));
    };
    auto high = load(offsetof(Table, split));
    auto low = CopySimd(input).machine_reg();
    auto nan = CopySimd(input).machine_reg();
    GenRaw<x86_64::CmplepsXRegXReg>(high, x);
    GenRaw<x86_64::CmpltpsXRegXReg>(low, load(offsetof(Table, opposite)));
    GenRaw<x86_64::CmpunordpsXRegXReg>(nan, x);
    GenRaw<x86_64::PorXRegXReg>(low, high);
    GenRaw<x86_64::PorXRegXReg>(x, low);
    GenRaw<x86_64::MulpsXRegXReg>(x, load(offsetof(Table, scale)));
    GenRaw<x86_64::Cvttps2dqXRegXReg>(x, x)->set_has_side_effects();
    GenRaw<x86_64::PxorXRegXReg>(x, high);
    GenRaw<x86_64::PandnXRegXReg>(nan, x);
    return FpRegister{nan};
  }
  if (mode != FcvtRound::kZero) {
    GenRaw<x86_64::RoundpsXRegXRegImm>(x, x, FcvtRoundImm(mode))->set_has_side_effects();
  }
  return EmitFcvtzsLanes(input);
}

// Four uint32 lanes to FP32. CVTDQ2PS takes them as signed, which is right up to
// INT32_MAX. Larger lanes get a second chance out of line: both 16-bit halves
// convert exactly, and only their sum rounds.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitUcvtfLanes(FpRegister x) {
  FpRegister result = AllocTempSimdReg();
  GenRaw<x86_64::Cvtdq2psXRegXReg>(result.machine_reg(), x.machine_reg());
  Register signs = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(x.machine_reg()));
  Register flags = std::get<0>(Gen<x86_64::TestlRegReg>(signs, signs));
  EmitCold(x86_64::Assembler::Condition::kNotZero, flags, [&] {
    FpRegister low = AllocTempSimdReg();
    FpRegister high = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(low.machine_reg(), x.machine_reg());
    GenRaw<x86_64::PslldXRegImm>(low.machine_reg(), int8_t{16});
    GenRaw<x86_64::PsrldXRegImm>(low.machine_reg(), int8_t{16});
    GenRaw<x86_64::MovdqaXRegXReg>(high.machine_reg(), x.machine_reg());
    GenRaw<x86_64::PsrldXRegImm>(high.machine_reg(), int8_t{16});
    GenRaw<x86_64::Cvtdq2psXRegXReg>(low.machine_reg(), low.machine_reg());
    GenRaw<x86_64::Cvtdq2psXRegXReg>(high.machine_reg(), high.machine_reg());
    GenRaw<x86_64::MulpsXRegXReg>(high.machine_reg(), EmitSplat32(0x47800000).machine_reg());  // 2^16
    GenRaw<x86_64::AddpsXRegXReg>(high.machine_reg(), low.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), high.machine_reg());
  });
  return result;
}

// Heavy-tier mirror of the register-domain-pure AdvSIMD two-reg-misc opcodes
// the lite translator already lowers: REV16, CNT, NOT/RBIT, NEG, ABS. All are
// packed SSE sequences with no host FLAGS and no memory operand beyond the
// guest v[] load/store, so they map straight onto the MachineIR builder the
// same way AdvSimdThreeSame does. Every other opcode bails to the lite tier
// (UndefinedReturningVoid) — emit NOTHING before a bail. Q=0 upper-half zeroing
// is handled by SetVRegFull. The lowerings match lite_translator.h exactly.
void HeavyOptimizerFrontend::AdvSimdTwoRegMiscLowering(const Decoder::AdvSimdTwoRegMiscArgs& args) {
  if (!success()) {
    return;
  }
  const int32_t vn_off = GetVRegOffset(args.rn);

  // Compare all active wide lanes before and after narrowing. An unequal
  // dword leaves a zero movemask bit; borrowing from 15 sets FPSR.QC.
  auto set_qc_if_changed = [&](FpRegister before, FpRegister after) {
    GenRaw<x86_64::PcmpeqdXRegXReg>(before.machine_reg(), after.machine_reg());
    EmitExactQc(before, /*full=*/true);
  };

  switch (args.opcode) {
    case Decoder::AdvSimdTwoRegMiscOpcode::kBfcvtn: {
      if (args.size != 0b10) {
        UndefinedReturningVoid();
        return;
      }
      const auto form = args.q ? BfcvtForm::kHigh : BfcvtForm::kLow;
      EmitBfcvt(PackBfcvtArgs(args.rd, args.rn, form));
      return;
    }

    // REV16 V.<T>, V.<T> (size=00 only): reverse byte order within each 16-bit
    // lane via (Vn << 8) | (Vn >> 8) per halfword. PSLLW/PSRLW shift the 16-bit
    // lanes; OR recombines the swapped bytes without a PSHUFB mask table.
    case Decoder::AdvSimdTwoRegMiscOpcode::kRev16: {
      if (args.size != 0b00) {
        UndefinedReturningVoid();
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      FpRegister xt = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      GenRaw<x86_64::MovdqaXRegXReg>(xt.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), int8_t{8});
      GenRaw<x86_64::PsrlwXRegImm>(xt.machine_reg(), int8_t{8});
      GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), xt.machine_reg());
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // REV64 V.<T>, V.<T> (U=0): reverse element order within each 64-bit
    // doubleword. size=00 byte-reverse via PSHUFB + a materialized per-lane
    // byte-index mask; size=01 halfword-reverse via PSHUFLW then PSHUFHW
    // (imm=0x1B reverses the four words in each 64-bit half); size=10
    // word-reverse via PSHUFD (imm=0xB1 swaps the two 32-bit words in each
    // 64-bit half). The Q=0 forms shuffle both halves and let SetVRegFull
    // discard the upper 64. size=11 is reserved and bails.
    case Decoder::AdvSimdTwoRegMiscOpcode::kRev64: {
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      switch (args.size) {
        case 0b00: {
          FpRegister xmask = AllocTempSimdReg();
          Register mlo = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0001020304050607LL}));
          GenRaw<x86_64::MovqXRegReg>(xmask.machine_reg(), mlo);
          Register mhi = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x08090A0B0C0D0E0FLL}));
          GenRaw<x86_64::PinsrqXRegRegImm>(xmask.machine_reg(), mhi, int8_t{1});
          GenRaw<x86_64::PshufbXRegXReg>(xn.machine_reg(), xmask.machine_reg());
          break;
        }
        case 0b01:
          GenRaw<x86_64::PshuflwXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0x1B});
          GenRaw<x86_64::PshufhwXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0x1B});
          break;
        case 0b10:
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xn.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xB1));
          break;
        default:  // 0b11 reserved
          UndefinedReturningVoid();
          return;
      }
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // REV32 V.<T>, V.<T> (U=1): reverse element order within each 32-bit
    // word. size=00 byte-reverse via PSHUFB + mask; size=01 halfword-swap
    // via PSHUFLW then PSHUFHW (imm=0xB1 swaps the two words in each 32-bit
    // lane). size>=10 is reserved for REV32 and bails.
    case Decoder::AdvSimdTwoRegMiscOpcode::kRev32: {
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      switch (args.size) {
        case 0b00: {
          FpRegister xmask = AllocTempSimdReg();
          Register mlo = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0405060700010203LL}));
          GenRaw<x86_64::MovqXRegReg>(xmask.machine_reg(), mlo);
          Register mhi = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0C0D0E0F08090A0BLL}));
          GenRaw<x86_64::PinsrqXRegRegImm>(xmask.machine_reg(), mhi, int8_t{1});
          GenRaw<x86_64::PshufbXRegXReg>(xn.machine_reg(), xmask.machine_reg());
          break;
        }
        case 0b01:
          GenRaw<x86_64::PshuflwXRegXRegImm>(
              xn.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xB1));
          GenRaw<x86_64::PshufhwXRegXRegImm>(
              xn.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xB1));
          break;
        default:  // size >= 0b10 reserved
          UndefinedReturningVoid();
          return;
      }
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // CNT V.16B / V.8B (size=00): per-byte population count via the
    // Mula-Wojcik nibble-LUT (two PSHUFB lookups on the low/high nibbles,
    // summed with PADDB). Table = popcount-per-nibble; mask = 0x0F broadcast.
    case Decoder::AdvSimdTwoRegMiscOpcode::kCnt: {
      if (args.size != 0b00) {
        UndefinedReturningVoid();
        return;
      }
      FpRegister xtable_lo = AllocTempSimdReg();
      FpRegister xtable_hi = AllocTempSimdReg();
      FpRegister xmask = AllocTempSimdReg();
      FpRegister xn = AllocTempSimdReg();
      FpRegister xt_hi = AllocTempSimdReg();
      // Build the popcount nibble table {0,1,1,2,...,4} into xtable_lo.
      Register tlo = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0302020102010100LL}));
      GenRaw<x86_64::MovqXRegReg>(xtable_lo.machine_reg(), tlo);
      Register thi = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0403030203020201LL}));
      GenRaw<x86_64::PinsrqXRegRegImm>(xtable_lo.machine_reg(), thi, int8_t{1});
      // PSHUFB is destructive; keep a second copy of the table.
      GenRaw<x86_64::MovdqaXRegXReg>(xtable_hi.machine_reg(), xtable_lo.machine_reg());
      // Build the 0x0F low-nibble mask, broadcast to all 16 bytes.
      Register mlo = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0F0F0F0F0F0F0F0FLL}));
      GenRaw<x86_64::MovqXRegReg>(xmask.machine_reg(), mlo);
      GenRaw<x86_64::PunpcklqdqXRegXReg>(xmask.machine_reg(), xmask.machine_reg());
      // Split Vn into low and high nibbles.
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      GenRaw<x86_64::MovdqaXRegXReg>(xt_hi.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PsrlwXRegImm>(xt_hi.machine_reg(), int8_t{4});
      GenRaw<x86_64::PandXRegXReg>(xt_hi.machine_reg(), xmask.machine_reg());
      GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xmask.machine_reg());
      // Vd = PSHUFB(table, low_nibbles) + PSHUFB(table, high_nibbles).
      GenRaw<x86_64::PshufbXRegXReg>(xtable_lo.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PshufbXRegXReg>(xtable_hi.machine_reg(), xt_hi.machine_reg());
      GenRaw<x86_64::PaddbXRegXReg>(xtable_lo.machine_reg(), xtable_hi.machine_reg());
      SetVRegFull(args.rd, xtable_lo, args.q);
      return;
    }

    // NOT V.16B / V.8B (size=00): per-lane bitwise complement Vd = ~Vn.
    // RBIT V.16B / V.8B (size=01): per-byte bit reversal via two PSHUFB
    // nibble-LUTs (reverse_bits(b) = (reverse4(L)<<4) | reverse4(H)), the two
    // results occupying disjoint nibble positions and combined with POR.
    case Decoder::AdvSimdTwoRegMiscOpcode::kNot: {
      if (args.size == 0b00) {
        FpRegister xn = AllocTempSimdReg();
        FpRegister allones = AllocZeroedSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        GenRaw<x86_64::PcmpeqdXRegXReg>(allones.machine_reg(), allones.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), allones.machine_reg());
        SetVRegFull(args.rd, xn, args.q);
        return;
      }
      if (args.size == 0b01) {
        FpRegister xlow_table = AllocTempSimdReg();
        FpRegister xhigh_table = AllocTempSimdReg();
        FpRegister xmask = AllocTempSimdReg();
        FpRegister xn = AllocTempSimdReg();
        FpRegister xn_hi = AllocTempSimdReg();
        // low_table[i]  = reverse4(i)       (result in low nibble)
        Register lt_lo = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0E060A020C040800LL}));
        GenRaw<x86_64::MovqXRegReg>(xlow_table.machine_reg(), lt_lo);
        Register lt_hi = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0F070B030D050901LL}));
        GenRaw<x86_64::PinsrqXRegRegImm>(xlow_table.machine_reg(), lt_hi, int8_t{1});
        // high_table[i] = reverse4(i) << 4  (result in high nibble)
        Register ht_lo =
            std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(0xE060A020C0408000ULL)));
        GenRaw<x86_64::MovqXRegReg>(xhigh_table.machine_reg(), ht_lo);
        Register ht_hi =
            std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(0xF070B030D0509010ULL)));
        GenRaw<x86_64::PinsrqXRegRegImm>(xhigh_table.machine_reg(), ht_hi, int8_t{1});
        // Build the 0x0F broadcast mask.
        Register mlo = std::get<0>(Gen<x86_64::MovqRegImm>(int64_t{0x0F0F0F0F0F0F0F0FLL}));
        GenRaw<x86_64::MovqXRegReg>(xmask.machine_reg(), mlo);
        GenRaw<x86_64::PunpcklqdqXRegXReg>(xmask.machine_reg(), xmask.machine_reg());
        // t_lo = low nibbles, t_hi = high nibbles.
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        GenRaw<x86_64::MovdqaXRegXReg>(xn_hi.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsrlwXRegImm>(xn_hi.machine_reg(), int8_t{4});
        GenRaw<x86_64::PandXRegXReg>(xn_hi.machine_reg(), xmask.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xmask.machine_reg());
        // Vd = PSHUFB(high_table, t_lo) | PSHUFB(low_table, t_hi).
        GenRaw<x86_64::PshufbXRegXReg>(xhigh_table.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PshufbXRegXReg>(xlow_table.machine_reg(), xn_hi.machine_reg());
        GenRaw<x86_64::PorXRegXReg>(xhigh_table.machine_reg(), xlow_table.machine_reg());
        SetVRegFull(args.rd, xhigh_table, args.q);
        return;
      }
      UndefinedReturningVoid();
      return;
    }

    // NEG V.<T>, V.<T>: per-lane integer negation Vd = 0 - Vn (PSUBB/W/D/Q).
    // size=11 with Q=0 (.1D) is reserved and bails.
    case Decoder::AdvSimdTwoRegMiscOpcode::kNeg: {
      if (args.size == 0b11 && !args.q) {
        UndefinedReturningVoid();
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      FpRegister xz = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PsubbXRegXReg>(xz.machine_reg(), xn.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PsubwXRegXReg>(xz.machine_reg(), xn.machine_reg());
          break;
        case 0b10:
          GenRaw<x86_64::PsubdXRegXReg>(xz.machine_reg(), xn.machine_reg());
          break;
        default:  // 0b11 (.2D, Q=1)
          GenRaw<x86_64::PsubqXRegXReg>(xz.machine_reg(), xn.machine_reg());
          break;
      }
      SetVRegFull(args.rd, xz, args.q);
      return;
    }

    // PABS keeps INT_MIN unchanged, as required by non-saturating ABS.
    case Decoder::AdvSimdTwoRegMiscOpcode::kAbs: {
      if (args.size != 0b11 && host_platform::kHasSSSE3) {
        FpRegister src = AllocTempSimdReg();
        builder_.GenGetSimd<16>(src.machine_reg(), vn_off);
        auto reg = src.machine_reg();
        switch (args.size) {
          case 0: GenRaw<x86_64::PabsbXRegXReg>(reg, reg); break;
          case 1: GenRaw<x86_64::PabswXRegXReg>(reg, reg); break;
          case 2: GenRaw<x86_64::PabsdXRegXReg>(reg, reg); break;
        }
        SetVRegFull(args.rd, src, args.q);
        return;
      }
      // .2D (size=0b11) uses PCMPGTQ for the sign mask; gate on SSE4.2.
      if (args.size == 0b11 && !host_platform::kHasSSE4_2) {
        UndefinedReturningVoid();
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      FpRegister mask = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PcmpgtbXRegXReg>(mask.machine_reg(), xn.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PcmpgtwXRegXReg>(mask.machine_reg(), xn.machine_reg());
          break;
        case 0b10:
          GenRaw<x86_64::PcmpgtdXRegXReg>(mask.machine_reg(), xn.machine_reg());
          break;
        default:  // 0b11 (.2D)
          GenRaw<x86_64::PcmpgtqXRegXReg>(mask.machine_reg(), xn.machine_reg());
          break;
      }
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), mask.machine_reg());
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PsubbXRegXReg>(xn.machine_reg(), mask.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PsubwXRegXReg>(xn.machine_reg(), mask.machine_reg());
          break;
        case 0b10:
          GenRaw<x86_64::PsubdXRegXReg>(xn.machine_reg(), mask.machine_reg());
          break;
        default:  // 0b11 (.2D)
          GenRaw<x86_64::PsubqXRegXReg>(xn.machine_reg(), mask.machine_reg());
          break;
      }
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // CMEQ Vd.<T>, Vn.<T>, #0 — per-lane integer compare-equal against zero.
    // PCMPEQ{B,W,D,Q} against a zeroed register.
    case Decoder::AdvSimdTwoRegMiscOpcode::kCmeqZero: {
      if (args.is_fp16) {
        // FP16 FCMEQ Vd,Vn,#0.0 — per-16-bit-lane FP compare vs +0.0. (Without this,
        // the integer PCMPEQB path below miscompiles FP16: e.g. -0.0h=0x8000 must give
        // 0xFFFF but a byte compare gives 0x00FF.) Widen -> Cmpeqps vs +0.0 -> PACKSSDW.
        if (!host_platform::kHasF16C) { UndefinedReturningVoid(); return; }
        FpRegister lo = no_fp_register, hi = no_fp_register;
        EmitWidenHalfVec(vn_off, args.q, &lo, &hi);
        FpRegister z = AllocZeroedSimdReg();  // +0.0 per lane; Cmpeqps leaves src z intact
        GenRaw<x86_64::CmpeqpsXRegXReg>(lo.machine_reg(), z.machine_reg());
        if (args.q) {
          GenRaw<x86_64::CmpeqpsXRegXReg>(hi.machine_reg(), z.machine_reg());
          GenRaw<x86_64::PackssdwXRegXReg>(lo.machine_reg(), hi.machine_reg());
          SetVRegFull(args.rd, lo, true);
        } else {
          GenRaw<x86_64::PackssdwXRegXReg>(lo.machine_reg(), lo.machine_reg());
          SetVRegFull(args.rd, lo, false);
        }
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      FpRegister xz = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PcmpeqbXRegXReg>(xn.machine_reg(), xz.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PcmpeqwXRegXReg>(xn.machine_reg(), xz.machine_reg());
          break;
        case 0b10:
          GenRaw<x86_64::PcmpeqdXRegXReg>(xn.machine_reg(), xz.machine_reg());
          break;
        default:  // 0b11 (.2D): PCMPEQQ (SSE4.1).
          GenRaw<x86_64::PcmpeqqXRegXReg>(xn.machine_reg(), xz.machine_reg());
          break;
      }
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // CMGT/CMGE/CMLE/CMLT Vd.<T>, Vn.<T>, #0 — per-lane signed integer
    // compare against zero. CMGT/CMLE compute (Vn > 0) via PCMPGT(Vn, 0);
    // CMGE/CMLT compute (0 > Vn) via PCMPGT(0, Vn). CMGE = NOT(0 > Vn) and
    // CMLE = NOT(Vn > 0), inverted with XOR against all-ones. size=11 (.2D)
    // needs PCMPGTQ (not allowlisted) and bails; FP16 lanes bail too.
    case Decoder::AdvSimdTwoRegMiscOpcode::kCmgtZero:
    case Decoder::AdvSimdTwoRegMiscOpcode::kCmgeZero:
    case Decoder::AdvSimdTwoRegMiscOpcode::kCmleZero:
    case Decoder::AdvSimdTwoRegMiscOpcode::kCmltZero: {
      if (args.is_fp16) {
        // FP16 FCMGT/FCMGE/FCMLT/FCMLE Vd,Vn,#0.0 — per-16-bit-lane FP compare vs +0.0.
        //   FCMGT#0: Vn>0  <=> 0<Vn   -> Cmpltps(z, Vn)   [mask in z]
        //   FCMGE#0: Vn>=0 <=> 0<=Vn  -> Cmpleps(z, Vn)   [mask in z]
        //   FCMLT#0: Vn<0             -> Cmpltps(Vn, z)   [mask in Vn]
        //   FCMLE#0: Vn<=0            -> Cmpleps(Vn, z)   [mask in Vn]
        // Ordered SSE predicates return 0 for NaN (ARM unordered-is-false). PACKSSDW
        // narrows the FP32 mask to 16-bit lanes. Heavy is a correct superset here (lite
        // bails these to the interpreter).
        if (!host_platform::kHasF16C) { UndefinedReturningVoid(); return; }
        using Op = Decoder::AdvSimdTwoRegMiscOpcode;
        FpRegister lo = no_fp_register, hi = no_fp_register;
        EmitWidenHalfVec(vn_off, args.q, &lo, &hi);
        // Uses a fresh zero per half (the gt/ge forms clobber the zero reg).
        auto cmp = [&](FpRegister v) -> FpRegister {
          FpRegister z = AllocZeroedSimdReg();
          switch (args.opcode) {
            case Op::kCmgtZero:
              GenRaw<x86_64::CmpltpsXRegXReg>(z.machine_reg(), v.machine_reg());
              return z;
            case Op::kCmgeZero:
              GenRaw<x86_64::CmplepsXRegXReg>(z.machine_reg(), v.machine_reg());
              return z;
            case Op::kCmltZero:
              GenRaw<x86_64::CmpltpsXRegXReg>(v.machine_reg(), z.machine_reg());
              return v;
            default:  // kCmleZero
              GenRaw<x86_64::CmplepsXRegXReg>(v.machine_reg(), z.machine_reg());
              return v;
          }
        };
        FpRegister rlo = cmp(lo);
        if (args.q) {
          FpRegister rhi = cmp(hi);
          GenRaw<x86_64::PackssdwXRegXReg>(rlo.machine_reg(), rhi.machine_reg());
          SetVRegFull(args.rd, rlo, true);
        } else {
          GenRaw<x86_64::PackssdwXRegXReg>(rlo.machine_reg(), rlo.machine_reg());
          SetVRegFull(args.rd, rlo, false);
        }
        return;
      }
      // .2D (size=0b11) uses PCMPGTQ; gate on SSE4.2.
      if (args.size == 0b11 && !host_platform::kHasSSE4_2) {
        UndefinedReturningVoid();
        return;
      }
      const bool n_gt_z =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kCmgtZero) ||
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kCmleZero);
      const bool invert =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kCmgeZero) ||
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kCmleZero);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xz = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      // For (Vn > 0) the result lands in xn; for (0 > Vn) it lands in xz.
      FpRegister res = n_gt_z ? xn : xz;
      FpRegister a = n_gt_z ? xn : xz;
      FpRegister b = n_gt_z ? xz : xn;
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PcmpgtbXRegXReg>(a.machine_reg(), b.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PcmpgtwXRegXReg>(a.machine_reg(), b.machine_reg());
          break;
        case 0b10:
          GenRaw<x86_64::PcmpgtdXRegXReg>(a.machine_reg(), b.machine_reg());
          break;
        default:  // 0b11 (.2D)
          GenRaw<x86_64::PcmpgtqXRegXReg>(a.machine_reg(), b.machine_reg());
          break;
      }
      if (invert) {
        FpRegister ones = AllocOnesSimdReg();
        GenRaw<x86_64::PxorXRegXReg>(res.machine_reg(), ones.machine_reg());
      }
      SetVRegFull(args.rd, res, args.q);
      return;
    }

    // FCMEQ/FCMGT/FCMGE/FCMLT/FCMLE Vd.<T>, Vn.<T>, #0.0 — per-lane FP compare
    // against zero (.2S/.4S FP32, .2D FP64). Mirrors lite_translator.h's
    // non-FP16 path: SSE legacy CMP{EQ,LT,LE}P{S,D} are ordered — they write
    // FALSE (zero) on any NaN operand, matching ARM's unordered-is-false rule.
    // Result lane is all-ones on TRUE, zero on FALSE.
    //   FCMEQ: Vn == 0 -> CMPEQP* xn, xz            (result in xn)
    //   FCMLT: Vn <  0 -> CMPLTP* xn, xz            (result in xn)
    //   FCMLE: Vn <= 0 -> CMPLEP* xn, xz            (result in xn)
    //   FCMGT: Vn >  0 <=> 0 < Vn -> CMPLTP* xz, xn (result in xz)
    //   FCMGE: Vn >= 0 <=> 0 <= Vn -> CMPLEP* xz, xn (result in xz)
    // size encodes bit23:bit22; FP forms always have bit23=1 -> size&0b10.
    // .2D (size=0b11) needs Q=1 (.1D reserved). FP16 lives in a different
    // encoding slot and bails to lite (interpreter handles it).
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcmeqZero:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcmgtZero:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcmgeZero:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcmleZero:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcmltZero: {
      if (args.is_fp16 || (args.size & 0b10) == 0) {
        UndefinedReturningVoid();
        return;
      }
      const bool is_double = (args.size == 0b11);
      if (is_double && !args.q) {  // .1D reserved
        UndefinedReturningVoid();
        return;
      }
      DeferFpCheck(is_double ? FpCheckKind::kInputD : FpCheckKind::kInputS,
                   args.rd,
                   args.rn,
                   args.rn,
                   is_double || !args.q ? 2 : 4);
      FpRegister xn = GetVRegVector(args.rn, args.q);
      FpRegister xz = AllocZeroedSimdReg();
      using Op = Decoder::AdvSimdTwoRegMiscOpcode;
      FpRegister res = xn;
      switch (args.opcode) {
        case Op::kFcmeqZero:
          if (is_double)
            GenRaw<x86_64::CmpeqpdXRegXReg>(xn.machine_reg(), xz.machine_reg())->set_has_side_effects();
          else
            GenRaw<x86_64::CmpeqpsXRegXReg>(xn.machine_reg(), xz.machine_reg())->set_has_side_effects();
          break;
        case Op::kFcmltZero:
          if (is_double)
            GenRaw<x86_64::CmpltpdXRegXReg>(xn.machine_reg(), xz.machine_reg())->set_has_side_effects();
          else
            GenRaw<x86_64::CmpltpsXRegXReg>(xn.machine_reg(), xz.machine_reg())->set_has_side_effects();
          break;
        case Op::kFcmleZero:
          if (is_double)
            GenRaw<x86_64::CmplepdXRegXReg>(xn.machine_reg(), xz.machine_reg())->set_has_side_effects();
          else
            GenRaw<x86_64::CmplepsXRegXReg>(xn.machine_reg(), xz.machine_reg())->set_has_side_effects();
          break;
        case Op::kFcmgtZero:
          // Vn > 0 <=> 0 < Vn; mask lands in xz.
          if (is_double)
            GenRaw<x86_64::CmpltpdXRegXReg>(xz.machine_reg(), xn.machine_reg())->set_has_side_effects();
          else
            GenRaw<x86_64::CmpltpsXRegXReg>(xz.machine_reg(), xn.machine_reg())->set_has_side_effects();
          res = xz;
          break;
        case Op::kFcmgeZero:
          // Vn >= 0 <=> 0 <= Vn; mask lands in xz.
          if (is_double)
            GenRaw<x86_64::CmplepdXRegXReg>(xz.machine_reg(), xn.machine_reg())->set_has_side_effects();
          else
            GenRaw<x86_64::CmplepsXRegXReg>(xz.machine_reg(), xn.machine_reg())->set_has_side_effects();
          res = xz;
          break;
        default:
          UndefinedReturningVoid();
          return;
      }
      // The inactive lanes compare zero with zero.
      const bool strict = args.opcode == Op::kFcmgtZero || args.opcode == Op::kFcmltZero;
      SetVRegFull(args.rd, res, args.q || strict);
      return;
    }

    // XTN/XTN2 discard the upper half of each lane without affecting FPSR.QC.
    // SetVRegNarrow consumes only the low 64 bits of the shuffle result.
    case Decoder::AdvSimdTwoRegMiscOpcode::kXtn: {
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (args.size == 0b00 || args.size == 0b01) {
        if (host_platform::kHasSSSE3) {
          // Gather bytes {0,2,...,14} or halfwords {0,2,4,6} directly.
          Register indices = std::get<0>(Gen<x86_64::MovqRegImm>(
              args.size == 0b00 ? int64_t{0x0e0c0a0806040200LL} : int64_t{0x0d0c090805040100LL}));
          FpRegister mask = AllocTempSimdReg();
          GenRaw<x86_64::MovqXRegReg>(mask.machine_reg(), indices);
          GenRaw<x86_64::PshufbXRegXReg>(xn.machine_reg(), mask.machine_reg());
        } else {
          // SSE2: sign-extend the low half so signed packing cannot saturate.
          if (args.size == 0b00) {
            GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), int8_t{8});
            GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), int8_t{8});
            GenRaw<x86_64::PacksswbXRegXReg>(xn.machine_reg(), xn.machine_reg());
          } else {
            GenRaw<x86_64::PslldXRegImm>(xn.machine_reg(), int8_t{16});
            GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{16});
            GenRaw<x86_64::PackssdwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          }
        }
      } else if (args.size == 0b10) {
        GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0b00001000});
      } else {  // size=11 reserved
        UndefinedReturningVoid();
        return;
      }
      SetVRegNarrow(args.rd, xn, args.q);
      return;
    }

    // SHLL/SHLL2 Vd.<Ta>, Vn.<Tb>, #<esize> — shift-left-long: zero-extend each
    // narrow lane, then shift left by the source element width (8/16/32). Q=0
    // widens Vn's low 8 bytes; Q=1 (SHLL2) the high 8 bytes (PSRLDQ brings them
    // low first). The widened result always fills all 128 bits, so it is stored
    // full regardless of Q. size=11 is unallocated and bails. Mirrors lite kShll.
    case Decoder::AdvSimdTwoRegMiscOpcode::kShll: {
      if (args.size > 0b10) {
        UndefinedReturningVoid();
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (args.q) {
        GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
      }
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), int8_t{8});
          break;
        case 0b01:
          GenRaw<x86_64::PmovzxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PslldXRegImm>(xn.machine_reg(), int8_t{16});
          break;
        default:  // 0b10
          GenRaw<x86_64::PmovzxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PsllqXRegImm>(xn.machine_reg(), int8_t{32});
          break;
      }
      SetVRegFull(args.rd, xn, /*q=*/true);
      return;
    }

    // SQXTN/UQXTN/SQXTUN Vd.<Tb>, Vn.<Ta> — saturating extract narrow. Same
    // dst-width and Q layout as XTN; the pack flavour differs by saturation:
    //   SQXTN  signed->signed    : PACKSSWB / PACKSSDW
    //   SQXTUN signed->unsigned  : PACKUSWB / PACKUSDW
    //   UQXTN  unsigned->unsigned : PMINUW/PMINUD clamp to the unsigned dst max
    //                               (keeps values in the positive signed range
    //                               so the following PACKUS is exact), then
    //                               PACKUSWB / PACKUSDW.
    // size=00 (8H->8B) and size=01 (4S->4H) use the x86 narrowing packs.
    // size=10 (.2D->.2S) has no 64->32 x86 pack, so each 64-bit lane is
    // clamped into the destination range with PCMPGTQ/PCMPEQQ (SSE4.2/4.1)
    // masked blends and the two low dwords gathered with PSHUFD — a bit-exact
    // mirror of lite kSqxtn/kUqxtn/kSqxtun's size=10 path. size=11 is reserved.
    case Decoder::AdvSimdTwoRegMiscOpcode::kSqxtn:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUqxtn:
    case Decoder::AdvSimdTwoRegMiscOpcode::kSqxtun: {
      const auto opc = args.opcode;
      if (args.size == 0b10) {
        FpRegister x = AllocTempSimdReg();
        builder_.GenGetSimd<16>(x.machine_reg(), vn_off);
        // Broadcast a 64-bit constant into both lanes.
        auto set_const = [&](FpRegister r, int64_t v) {
          Register gp = std::get<0>(Gen<x86_64::MovqRegImm>(v));
          GenRaw<x86_64::MovqXRegReg>(r.machine_reg(), gp);
          GenRaw<x86_64::PunpcklqdqXRegXReg>(r.machine_reg(), r.machine_reg());
        };
        // x = (x & ~mask) | (val & mask), via x ^= (x ^ val) & mask.
        auto blend = [&](FpRegister val, FpRegister mask) {
          FpRegister t = AllocTempSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(t.machine_reg(), x.machine_reg());
          GenRaw<x86_64::PxorXRegXReg>(t.machine_reg(), val.machine_reg());
          GenRaw<x86_64::PandXRegXReg>(t.machine_reg(), mask.machine_reg());
          GenRaw<x86_64::PxorXRegXReg>(x.machine_reg(), t.machine_reg());
        };
        if (opc == Decoder::AdvSimdTwoRegMiscOpcode::kSqxtn) {
          FpRegister c = AllocTempSimdReg();
          FpRegister m = AllocTempSimdReg();
          set_const(c, int64_t{0x000000007FFFFFFFLL});  // INT32_MAX
          GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), x.machine_reg());
          GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), c.machine_reg());  // x > MAX
          blend(c, m);
          set_const(c, static_cast<int64_t>(0xFFFFFFFF80000000ULL));  // INT32_MIN
          GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), c.machine_reg());
          GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), x.machine_reg());  // x < MIN
          blend(c, m);
        } else if (opc == Decoder::AdvSimdTwoRegMiscOpcode::kSqxtun) {
          FpRegister c = AllocTempSimdReg();
          FpRegister m = AllocTempSimdReg();
          set_const(c, int64_t{0x00000000FFFFFFFFLL});  // UINT32_MAX
          GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), x.machine_reg());
          GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), c.machine_reg());  // x > UMAX
          blend(c, m);
          FpRegister z = AllocZeroedSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), z.machine_reg());
          GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), x.machine_reg());  // x < 0
          GenRaw<x86_64::PandnXRegXReg>(m.machine_reg(), x.machine_reg());    // neg -> 0
          GenRaw<x86_64::MovdqaXRegXReg>(x.machine_reg(), m.machine_reg());
        } else {  // kUqxtn: unsigned uint64 -> clamp to UINT32_MAX
          FpRegister c = AllocTempSimdReg();
          FpRegister m = AllocTempSimdReg();
          set_const(c, int64_t{0x00000000FFFFFFFFLL});  // UINT32_MAX
          GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), x.machine_reg());
          GenRaw<x86_64::PsrlqXRegImm>(m.machine_reg(), int8_t{32});  // high 32 bits
          FpRegister z = AllocZeroedSimdReg();
          GenRaw<x86_64::PcmpeqqXRegXReg>(m.machine_reg(), z.machine_reg());  // high32==0
          FpRegister t = AllocTempSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(t.machine_reg(), x.machine_reg());
          GenRaw<x86_64::PxorXRegXReg>(t.machine_reg(), c.machine_reg());
          GenRaw<x86_64::PandnXRegXReg>(m.machine_reg(), t.machine_reg());
          GenRaw<x86_64::PxorXRegXReg>(x.machine_reg(), m.machine_reg());
        }
        FpRegister original = AllocTempSimdReg();
        builder_.GenGetSimd<16>(original.machine_reg(), vn_off);
        set_qc_if_changed(original, x);
        GenRaw<x86_64::PshufdXRegXRegImm>(x.machine_reg(), x.machine_reg(), int8_t{0b00001000});
        SetVRegNarrow(args.rd, x, args.q);
        return;
      }
      if (args.size != 0b00 && args.size != 0b01) {  // size=11 reserved
        UndefinedReturningVoid();
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      FpRegister xz = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (opc == Decoder::AdvSimdTwoRegMiscOpcode::kUqxtn) {
        FpRegister xm = AllocTempSimdReg();
        Register mlo = std::get<0>(Gen<x86_64::MovqRegImm>(
            args.size == 0b00 ? int64_t{0x00FF00FF00FF00FFLL}
                              : int64_t{0x0000FFFF0000FFFFLL}));
        GenRaw<x86_64::MovqXRegReg>(xm.machine_reg(), mlo);
        GenRaw<x86_64::PunpcklqdqXRegXReg>(xm.machine_reg(), xm.machine_reg());
        if (args.size == 0b00) {
          GenRaw<x86_64::PminuwXRegXReg>(xn.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xz.machine_reg());
        } else {
          GenRaw<x86_64::PminudXRegXReg>(xn.machine_reg(), xm.machine_reg());
          GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xz.machine_reg());
        }
      } else if (opc == Decoder::AdvSimdTwoRegMiscOpcode::kSqxtun) {
        if (args.size == 0b00) {
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xz.machine_reg());
        } else {
          GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xz.machine_reg());
        }
      } else {  // kSqxtn
        if (args.size == 0b00) {
          GenRaw<x86_64::PacksswbXRegXReg>(xn.machine_reg(), xz.machine_reg());
        } else {
          GenRaw<x86_64::PackssdwXRegXReg>(xn.machine_reg(), xz.machine_reg());
        }
      }
      // Re-extend the low half for the exactness check. Keep the SSE2 fallback.
      FpRegister restored = CopySimd(xn);
      const bool signed_result = opc == Decoder::AdvSimdTwoRegMiscOpcode::kSqxtn;
      if (host_platform::kHasSSE4_1) {
        WidenIntegerLanes({restored}, args.size, /*high=*/false, signed_result);
      } else if (args.size == 0b00) {
        if (signed_result) {
          GenRaw<x86_64::PcmpgtbXRegXReg>(xz.machine_reg(), xn.machine_reg());
        }
        GenRaw<x86_64::PunpcklbwXRegXReg>(restored.machine_reg(), xz.machine_reg());
      } else {
        if (signed_result) {
          GenRaw<x86_64::PcmpgtwXRegXReg>(xz.machine_reg(), xn.machine_reg());
        }
        GenRaw<x86_64::PunpcklwdXRegXReg>(restored.machine_reg(), xz.machine_reg());
      }
      FpRegister original = AllocTempSimdReg();
      builder_.GenGetSimd<16>(original.machine_reg(), vn_off);
      set_qc_if_changed(original, restored);
      SetVRegNarrow(args.rd, xn, args.q);
      return;
    }

    // SUQADD / USQADD Vd.<T>, Vn.<T> — per-lane saturating accumulate of
    // mixed signedness:
    //   SUQADD Vd, Vn: Vd[i] = SignedSat( int(Vd[i]) + uint(Vn[i]) )
    //   USQADD Vd, Vn: Vd[i] = UnsignedSat( uint(Vd[i]) + int(Vn[i]) )
    // x86 has no mixed-sign saturating add, but an N-bit signed plus an N-bit
    // unsigned always fits in N+1 bits, so widen each operand with its own
    // signedness, add in the wider lane, and narrow with the pack matching the
    // destination signedness (PACKUS* for USQADD, PACKSS* for SUQADD — PACKUS
    // clamps negatives to 0 and over-range to max = UnsignedSat exactly).
    // Mirrors the branchless lite kSuqadd/kUsqadd byte/halfword path. size=10
    // (.2S/.4S) widens the 32-bit lanes to 64-bit (PMOVSXDQ/PMOVZXDQ), adds
    // in PADDQ, and clamps each 64-bit sum to the int32/uint32 range with
    // PCMPGTQ blends (the same masked-blend idiom as the kSqxtn size=10 arm),
    // then gathers the low dwords (PSHUFD/PUNPCKLQDQ). size=11 (.1D/.2D) needs
    // 65-bit saturation and bails to lite.
    case Decoder::AdvSimdTwoRegMiscOpcode::kSuqadd:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUsqadd: {
      const bool usqadd = (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kUsqadd);
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      if (args.size == 0b00 || args.size == 0b01) {
        FpRegister xd = AllocTempSimdReg();
        FpRegister xn = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        // Widen the low 8 bytes of `r` in place with the given signedness.
        auto widen_lo = [&](FpRegister r, bool is_signed) {
          if (args.size == 0b00) {
            if (is_signed) {
              GenRaw<x86_64::PmovsxbwXRegXReg>(r.machine_reg(), r.machine_reg());
            } else {
              GenRaw<x86_64::PmovzxbwXRegXReg>(r.machine_reg(), r.machine_reg());
            }
          } else {
            if (is_signed) {
              GenRaw<x86_64::PmovsxwdXRegXReg>(r.machine_reg(), r.machine_reg());
            } else {
              GenRaw<x86_64::PmovzxwdXRegXReg>(r.machine_reg(), r.machine_reg());
            }
          }
        };
        auto add_wide = [&](FpRegister a, FpRegister b) {
          if (args.size == 0b00) {
            GenRaw<x86_64::PaddwXRegXReg>(a.machine_reg(), b.machine_reg());
          } else {
            GenRaw<x86_64::PadddXRegXReg>(a.machine_reg(), b.machine_reg());
          }
        };
        // Vd carries the destination flavour (SUQADD signed / USQADD unsigned);
        // Vn carries the opposite signedness.
        FpRegister dlo = AllocTempSimdReg();
        FpRegister nlo = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(dlo.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(nlo.machine_reg(), xn.machine_reg());
        widen_lo(dlo, /*is_signed=*/!usqadd);
        widen_lo(nlo, /*is_signed=*/usqadd);
        add_wide(dlo, nlo);  // dlo = widened lane sums (low half)
        FpRegister hi = args.q ? AllocTempSimdReg() : AllocZeroedSimdReg();
        if (args.q) {
          GenRaw<x86_64::PsrldqXRegImm>(xd.machine_reg(), int8_t{8});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
          FpRegister nhi = AllocTempSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(hi.machine_reg(), xd.machine_reg());
          GenRaw<x86_64::MovdqaXRegXReg>(nhi.machine_reg(), xn.machine_reg());
          widen_lo(hi, /*is_signed=*/!usqadd);
          widen_lo(nhi, /*is_signed=*/usqadd);
          add_wide(hi, nhi);  // hi = widened lane sums (high half)
        }
        GenRaw<x86_64::MovdqaXRegXReg>(xd.machine_reg(), dlo.machine_reg());
        // Narrow with the destination-signedness saturating pack.
        if (args.size == 0b00) {
          if (usqadd) {
            GenRaw<x86_64::PackuswbXRegXReg>(dlo.machine_reg(), hi.machine_reg());
          } else {
            GenRaw<x86_64::PacksswbXRegXReg>(dlo.machine_reg(), hi.machine_reg());
          }
        } else {
          if (usqadd) {
            GenRaw<x86_64::PackusdwXRegXReg>(dlo.machine_reg(), hi.machine_reg());
          } else {
            GenRaw<x86_64::PackssdwXRegXReg>(dlo.machine_reg(), hi.machine_reg());
          }
        }
        GenRaw<x86_64::MovdqaXRegXReg>(xn.machine_reg(), dlo.machine_reg());
        widen_lo(xn, /*is_signed=*/!usqadd);
        set_qc_if_changed(xd, xn);
        if (args.q) {
          GenRaw<x86_64::MovdqaXRegXReg>(xn.machine_reg(), dlo.machine_reg());
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
          widen_lo(xn, /*is_signed=*/!usqadd);
          set_qc_if_changed(hi, xn);
        }
        SetVRegFull(args.rd, dlo, args.q);
        return;
      }
      if (args.size == 0b10) {
        FpRegister xd = AllocTempSimdReg();
        FpRegister xn = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        const int64_t hi_bound = usqadd ? int64_t{0x00000000FFFFFFFFLL}   // UINT32_MAX
                                        : int64_t{0x000000007FFFFFFFLL};  // INT32_MAX
        const int64_t lo_bound = usqadd
                                     ? int64_t{0}
                                     : static_cast<int64_t>(0xFFFFFFFF80000000ULL);  // INT32_MIN
        auto set_const = [&](FpRegister r, int64_t v) {
          Register gp = std::get<0>(Gen<x86_64::MovqRegImm>(v));
          GenRaw<x86_64::MovqXRegReg>(r.machine_reg(), gp);
          GenRaw<x86_64::PunpcklqdqXRegXReg>(r.machine_reg(), r.machine_reg());
        };
        // dst = (mask ? val : dst) via dst ^= (dst ^ val) & mask.
        auto blend = [&](FpRegister dst, FpRegister val, FpRegister mask) {
          FpRegister t = AllocTempSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(t.machine_reg(), dst.machine_reg());
          GenRaw<x86_64::PxorXRegXReg>(t.machine_reg(), val.machine_reg());
          GenRaw<x86_64::PandXRegXReg>(t.machine_reg(), mask.machine_reg());
          GenRaw<x86_64::PxorXRegXReg>(dst.machine_reg(), t.machine_reg());
        };
        // Widen the low 2 dwords of (d,n) to 64-bit lanes, add, clamp to the
        // destination range, and gather the two clamped low dwords into the
        // low 64 bits (PSHUFD 0b00001000). Consumes d and n; returns d.
        auto process_half = [&](FpRegister d, FpRegister n) -> FpRegister {
          if (usqadd) {
            GenRaw<x86_64::PmovzxdqXRegXReg>(d.machine_reg(), d.machine_reg());
            GenRaw<x86_64::PmovsxdqXRegXReg>(n.machine_reg(), n.machine_reg());
          } else {
            GenRaw<x86_64::PmovsxdqXRegXReg>(d.machine_reg(), d.machine_reg());
            GenRaw<x86_64::PmovzxdqXRegXReg>(n.machine_reg(), n.machine_reg());
          }
          GenRaw<x86_64::PaddqXRegXReg>(d.machine_reg(), n.machine_reg());
          GenRaw<x86_64::MovdqaXRegXReg>(n.machine_reg(), d.machine_reg());  // unclamped sums
          FpRegister c = AllocTempSimdReg();
          FpRegister m = AllocTempSimdReg();
          // clamp above: where d > hi_bound, take hi_bound.
          set_const(c, hi_bound);
          GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), d.machine_reg());
          GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), c.machine_reg());
          blend(d, c, m);
          // clamp below: where lo_bound > d, take lo_bound.
          set_const(c, lo_bound);
          GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), c.machine_reg());
          GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), d.machine_reg());
          blend(d, c, m);
          set_qc_if_changed(n, d);
          GenRaw<x86_64::PshufdXRegXRegImm>(d.machine_reg(), d.machine_reg(), int8_t{0b00001000});
          return d;
        };
        if (args.q) {
          FpRegister xdh = AllocTempSimdReg();
          FpRegister xnh = AllocTempSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(xdh.machine_reg(), xd.machine_reg());
          GenRaw<x86_64::MovdqaXRegXReg>(xnh.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PsrldqXRegImm>(xdh.machine_reg(), int8_t{8});
          GenRaw<x86_64::PsrldqXRegImm>(xnh.machine_reg(), int8_t{8});
          FpRegister lo = process_half(xd, xn);
          FpRegister hi = process_half(xdh, xnh);
          GenRaw<x86_64::PunpcklqdqXRegXReg>(lo.machine_reg(), hi.machine_reg());
          SetVRegFull(args.rd, lo, /*q=*/true);
        } else {
          FpRegister lo = process_half(xd, xn);
          SetVRegFull(args.rd, lo, /*q=*/false);
        }
        return;
      }
      UndefinedReturningVoid();  // size=11 (.1D/.2D): 65-bit saturation, bail to lite
      return;
    }

    // CLZ / CLS V.<T>, V.<T> — per-lane count-leading-zeros / count-leading-
    // sign-bits. size=00 .8B/.16B (N=8), size=01 .4H/.8H (N=16), size=10
    // .2S/.4S (N=32); size=11 reserved. Mirrors lite kClz/kCls but uses LZCNT
    // (branchless: LZCNT_32(0)==32) instead of the lite tier's BSR + zero
    // branch. Each lane is scalarized: PEXTR{b,w,d} zero-extends the element
    // into a GP reg, LZCNTL counts leading zeros over 32 bits, and SUBL folds
    // the width correction — CLZ_N = LZCNT_32(x) - (32-N). CLS first maps
    // negative lanes to ~x (vector PCMPGT sign mask + PXOR, exactly the lite
    // preprocess) so CLS = CLZ_N(y) - 1 = LZCNT_32(y) - (33-N); the y==0 lane
    // (all-same-bits input) then yields N-1 with no branch. Bails to lite if
    // the host lacks LZCNT.
    case Decoder::AdvSimdTwoRegMiscOpcode::kClz:
    case Decoder::AdvSimdTwoRegMiscOpcode::kCls: {
      if (args.size == 0b11 || !host_platform::kHasLZCNT) {
        UndefinedReturningVoid();
        return;
      }
      const bool is_cls = (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kCls);
      const int lane_bits = 8 << args.size;             // 8, 16, 32
      const int bytes_per_lane = 1 << args.size;        // 1, 2, 4
      const int lanes_per_vec = (args.q ? 16 : 8) / bytes_per_lane;
      // CLZ_N = LZCNT_32 - (32-lane_bits); CLS subtracts one more.
      const int32_t correction =
          static_cast<int32_t>(32 - lane_bits) + (is_cls ? 1 : 0);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xd = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (is_cls) {
        // y = (x < 0) ? ~x : x per lane: xsign = (0 > xn) all-ones mask, then
        // xn ^= xsign collapses negative lanes to ~x, positive lanes unchanged.
        FpRegister xsign = AllocZeroedSimdReg();
        switch (args.size) {
          case 0b00:
            GenRaw<x86_64::PcmpgtbXRegXReg>(xsign.machine_reg(), xn.machine_reg());
            break;
          case 0b01:
            GenRaw<x86_64::PcmpgtwXRegXReg>(xsign.machine_reg(), xn.machine_reg());
            break;
          default:  // 0b10
            GenRaw<x86_64::PcmpgtdXRegXReg>(xsign.machine_reg(), xn.machine_reg());
            break;
        }
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xsign.machine_reg());
      }
      for (int i = 0; i < lanes_per_vec; ++i) {
        Register lane;
        switch (args.size) {
          case 0b00:
            lane = std::get<0>(
                Gen<x86_64::PextrbRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(i)));
            break;
          case 0b01:
            lane = std::get<0>(
                Gen<x86_64::PextrwRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(i)));
            break;
          default:  // 0b10
            lane = std::get<0>(
                Gen<x86_64::PextrdRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(i)));
            break;
        }
        Register cnt = std::get<0>(Gen<x86_64::LzcntlRegReg>(lane));
        if (correction != 0) {
          cnt = std::get<0>(GenInPlace<x86_64::SublRegImm>(cnt, correction));
        }
        switch (args.size) {
          case 0b00:
            GenRaw<x86_64::PinsrbXRegRegImm>(xd.machine_reg(), cnt, static_cast<int8_t>(i));
            break;
          case 0b01:
            GenRaw<x86_64::PinsrwXRegRegImm>(xd.machine_reg(), cnt, static_cast<int8_t>(i));
            break;
          default:  // 0b10
            GenRaw<x86_64::PinsrdXRegRegImm>(xd.machine_reg(), cnt, static_cast<int8_t>(i));
            break;
        }
      }
      SetVRegFull(args.rd, xd, args.q);
      return;
    }

    // ADDV Vd, Vn.<T> — sum all source lanes; the single esize-wide result
    // is written to Vd's low lane with every other byte of Vd zeroed. Mirrors
    // the validated lite lowering: PSADBW (byte), cascading PHADDW (halfword)
    // and PHADDD (word) reductions, then a PSLLDQ/PSRLDQ shuttle keeps only
    // the low result lane. size=10 Q=0 (.2S) is reserved; size=11 bails.
    case Decoder::AdvSimdTwoRegMiscOpcode::kAddv: {
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      switch (args.size) {
        case 0b00: {
          FpRegister xz = AllocZeroedSimdReg();
          // xn := [sum(bytes 0..7), 0..., sum(bytes 8..15), 0...] (16-bit
          // sums in qword-lane positions).
          GenRaw<x86_64::PsadbwXRegXReg>(xn.machine_reg(), xz.machine_reg());
          if (args.q) {
            // .16B: fold the high-qword sum into the low qword.
            FpRegister xt = AllocTempSimdReg();
            GenRaw<x86_64::PshufdXRegXRegImm>(
                xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xEE));
            GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xt.machine_reg());
          }
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{15});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{15});
          break;
        }
        case 0b01: {
          // .4H: 2 cascading PHADDW; .8H: 3.
          GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          if (args.q) {
            GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          }
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{14});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{14});
          break;
        }
        case 0b10: {
          if (!args.q) {  // .2S reserved for ADDV.
            UndefinedReturningVoid();
            return;
          }
          // .4S: 2 cascading PHADDD.
          GenRaw<x86_64::PhadddXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PhadddXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{12});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{12});
          break;
        }
        default:
          UndefinedReturningVoid();
          return;
      }
      builder_.GenSetSimd<16>(vd_off, xn.machine_reg());
      return;
    }

    // SADDLV / UADDLV Vd, Vn.<T> — across-lanes long sum. Each source element
    // is widened to 2*esize before summing; the single 2*esize-wide result is
    // written to Vd's low lane with all other bytes zeroed. Mirrors the
    // validated lite lowering. UADDLV at .8B/.16B reuses the PSADBW byte-sum;
    // SADDLV and all halfword/word inputs widen first via PMOVSX/PMOVZX, then
    // reduce with PHADDW/PHADDD (or PADDQ folds for the .4S->D case).
    case Decoder::AdvSimdTwoRegMiscOpcode::kSaddlv:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUaddlv: {
      const bool is_signed =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSaddlv);
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      switch (args.size) {
        case 0b00: {
          // Bytes -> 16-bit sum.
          if (!is_signed) {
            FpRegister xz = AllocZeroedSimdReg();
            GenRaw<x86_64::PsadbwXRegXReg>(xn.machine_reg(), xz.machine_reg());
            if (args.q) {
              FpRegister xt = AllocTempSimdReg();
              GenRaw<x86_64::PshufdXRegXRegImm>(
                  xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xEE));
              GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xt.machine_reg());
            }
          } else if (args.q) {
            // SADDLV .16B: widen low/high 8 bytes separately, lane-add, then
            // 3 PHADDW collapses.
            FpRegister xt = AllocTempSimdReg();
            GenRaw<x86_64::PmovsxbwXRegXReg>(xt.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
            GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xt.machine_reg());
            GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          } else {
            // SADDLV .8B: widen low 8 bytes; 3 PHADDW collapses.
            GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PhaddwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          }
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{14});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{14});
          break;
        }
        case 0b01: {
          // Halfwords -> 32-bit sum.
          if (args.q) {
            FpRegister xt = AllocTempSimdReg();
            if (is_signed) {
              GenRaw<x86_64::PmovsxwdXRegXReg>(xt.machine_reg(), xn.machine_reg());
              GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
              GenRaw<x86_64::PmovsxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
            } else {
              GenRaw<x86_64::PmovzxwdXRegXReg>(xt.machine_reg(), xn.machine_reg());
              GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
              GenRaw<x86_64::PmovzxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
            }
            GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xt.machine_reg());
            GenRaw<x86_64::PhadddXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PhadddXRegXReg>(xn.machine_reg(), xn.machine_reg());
          } else {
            if (is_signed) {
              GenRaw<x86_64::PmovsxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
            } else {
              GenRaw<x86_64::PmovzxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
            }
            GenRaw<x86_64::PhadddXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PhadddXRegXReg>(xn.machine_reg(), xn.machine_reg());
          }
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{12});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{12});
          break;
        }
        case 0b10: {
          if (!args.q) {  // .2S reserved.
            UndefinedReturningVoid();
            return;
          }
          // .4S -> 64-bit sum: widen 4 dwords -> 4 qwords across two regs,
          // lane-add, fold hi-qword to lo-qword.
          FpRegister xt = AllocTempSimdReg();
          if (is_signed) {
            GenRaw<x86_64::PmovsxdqXRegXReg>(xt.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
            GenRaw<x86_64::PmovsxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
          } else {
            GenRaw<x86_64::PmovzxdqXRegXReg>(xt.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
            GenRaw<x86_64::PmovzxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
          }
          GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xt.machine_reg());
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xEE));
          GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xt.machine_reg());
          GenRaw<x86_64::MovqXRegXReg>(xn.machine_reg(), xn.machine_reg());
          break;
        }
        default:
          UndefinedReturningVoid();
          return;
      }
      builder_.GenSetSimd<16>(vd_off, xn.machine_reg());
      return;
    }

    // SMAXV / SMINV / UMAXV / UMINV Vd, Vn.<T> — across-lanes integer
    // max/min reduce. Scan all source lanes; write the single scalar
    // max/min to Vd's low lane with all other bytes zeroed. The result
    // width equals esize (unlike SADDLV/UADDLV which widens to 2*esize).
    // Mirrors the validated lite lowering: for Q=0 the low qword is
    // replicated across both halves (PSHUFD 0x44) so the don't-care upper
    // half can't poison the reduction (max(x,x)=x is idempotent), then a
    // cascading PMAX/PMIN against a shuffle-of-xn halves the surviving lane
    // count each step; a final PSLLDQ/PSRLDQ shuttle keeps only the low lane.
    case Decoder::AdvSimdTwoRegMiscOpcode::kSmaxv:
    case Decoder::AdvSimdTwoRegMiscOpcode::kSminv:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUmaxv:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUminv: {
      const bool is_max =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSmaxv) ||
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kUmaxv);
      const bool is_signed =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSmaxv) ||
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSminv);
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xt = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (!args.q) {
        // Replicate low qword to high qword: { dw0, dw1, dw0, dw1 } via
        // _MM_SHUFFLE(1,0,1,0) = 0x44. Neutralizes the don't-care upper half.
        GenRaw<x86_64::PshufdXRegXRegImm>(
            xn.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x44));
      }
      auto EmitPmaxPmin = [&](unsigned width_bits) {
        switch (width_bits) {
          case 8:
            if (is_signed) {
              if (is_max)
                GenRaw<x86_64::PmaxsbXRegXReg>(xn.machine_reg(), xt.machine_reg());
              else
                GenRaw<x86_64::PminsbXRegXReg>(xn.machine_reg(), xt.machine_reg());
            } else {
              if (is_max)
                GenRaw<x86_64::PmaxubXRegXReg>(xn.machine_reg(), xt.machine_reg());
              else
                GenRaw<x86_64::PminubXRegXReg>(xn.machine_reg(), xt.machine_reg());
            }
            break;
          case 16:
            if (is_signed) {
              if (is_max)
                GenRaw<x86_64::PmaxswXRegXReg>(xn.machine_reg(), xt.machine_reg());
              else
                GenRaw<x86_64::PminswXRegXReg>(xn.machine_reg(), xt.machine_reg());
            } else {
              if (is_max)
                GenRaw<x86_64::PmaxuwXRegXReg>(xn.machine_reg(), xt.machine_reg());
              else
                GenRaw<x86_64::PminuwXRegXReg>(xn.machine_reg(), xt.machine_reg());
            }
            break;
          case 32:
            if (is_signed) {
              if (is_max)
                GenRaw<x86_64::PmaxsdXRegXReg>(xn.machine_reg(), xt.machine_reg());
              else
                GenRaw<x86_64::PminsdXRegXReg>(xn.machine_reg(), xt.machine_reg());
            } else {
              if (is_max)
                GenRaw<x86_64::PmaxudXRegXReg>(xn.machine_reg(), xt.machine_reg());
              else
                GenRaw<x86_64::PminudXRegXReg>(xn.machine_reg(), xt.machine_reg());
            }
            break;
        }
      };
      switch (args.size) {
        case 0b00: {
          // Bytes: 16 -> 8 -> 4 -> 2 -> 1 surviving lanes per step.
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x4E));
          EmitPmaxPmin(8);
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xB1));
          EmitPmaxPmin(8);
          GenRaw<x86_64::MovdqaXRegXReg>(xt.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PsrldqXRegImm>(xt.machine_reg(), int8_t{2});
          EmitPmaxPmin(8);
          GenRaw<x86_64::MovdqaXRegXReg>(xt.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PsrldqXRegImm>(xt.machine_reg(), int8_t{1});
          EmitPmaxPmin(8);
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{15});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{15});
          break;
        }
        case 0b01: {
          // Halfwords: 8 -> 4 -> 2 -> 1 surviving lanes per step.
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x4E));
          EmitPmaxPmin(16);
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xB1));
          EmitPmaxPmin(16);
          GenRaw<x86_64::MovdqaXRegXReg>(xt.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PsrldqXRegImm>(xt.machine_reg(), int8_t{2});
          EmitPmaxPmin(16);
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{14});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{14});
          break;
        }
        case 0b10: {
          if (!args.q) {  // .2S reserved.
            UndefinedReturningVoid();
            return;
          }
          // Dwords: 4 -> 2 -> 1 surviving lanes per step.
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x4E));
          EmitPmaxPmin(32);
          GenRaw<x86_64::PshufdXRegXRegImm>(
              xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xB1));
          EmitPmaxPmin(32);
          GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{12});
          GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{12});
          break;
        }
        default:
          UndefinedReturningVoid();
          return;
      }
      builder_.GenSetSimd<16>(vd_off, xn.machine_reg());
      return;
    }

    // FMAXV / FMINV / FMAXNMV / FMINNMV Sd, Vn.4S — floating-point across-lanes
    // reduction. Reduce the 4 FP32 lanes to a single scalar written to Sd's low
    // lane with the upper 96 bits zeroed. Two pairwise steps (PSHUFD 0x4E then
    // 0xB1) each fold lanes together through EmitNaNFreeFpMinMax, which mirrors the
    // interpreter FmaxScalar / FmaxnmScalar reduction. The Armv8.2 FP16 (.4H/.8H)
    //                        form is handled separately just below, through the
    //                        F16C round-trip.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFmaxv:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFminv:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFmaxnmv:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFminnmv: {
      // Armv8.2-FP16 across-lanes FMAXV/FMINV/FMAXNMV/FMINNMV Hd, Vn.4H (Q=0) /
      // Vn.8H (Q=1) via the F16C round-trip. Widen the halves to FP32, reduce
      // there, narrow the single surviving lane once. The round-trip is exact for
      // this family: FP16->FP32 is exact and order-preserving, min/max returns one
      // of its inputs unmodified, so the value narrowed at the end is a value that
      // arrived as an FP16 and round-trips bit-for-bit. NaN and the +-0 tie use the
      // same policy idioms as the FP16 vector pairwise path, in FP32 space, via
      // EmitFpPairwiseMinMaxF32Packed (NaN-propagating for FMAXV/FMINV, suppressing
      // for the NM forms, and sign = sign1 AND sign2 for max / OR for min when both
      // inputs are zero). Without F16C the region bails to lite->interp.
      if (args.is_fp16) {
        if (!host_platform::kHasF16C) {
          UndefinedReturningVoid();
          return;
        }
        const bool h_is_max =
            (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFmaxv) ||
            (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFmaxnmv);
        const bool h_is_nm =
            (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFmaxnmv) ||
            (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFminnmv);
        FpRegister lo = no_fp_register, hi = no_fp_register;
        EmitWidenHalfVec(vn_off, args.q, &lo, &hi);
        // .8H: lanes 4..7 fold elementwise into lanes 0..3 first (8 -> 4 FP32).
        // .4H: only the low group exists.
        FpRegister r =
            args.q ? EmitFpPairwiseMinMaxF32Packed(lo, hi, h_is_max, h_is_nm) : lo;
        // Two shuffle-and-combine steps leave the full reduction in lane 0:
        // PSHUFD 0x4E swaps the 64-bit halves (folds lanes 2,3 into 0,1), 0xB1
        // swaps adjacent dwords (folds lane 1 into lane 0).
        FpRegister t0 = AllocTempSimdReg();
        GenRaw<x86_64::PshufdXRegXRegImm>(
            t0.machine_reg(), r.machine_reg(), static_cast<int8_t>(0x4E));
        r = EmitFpPairwiseMinMaxF32Packed(r, t0, h_is_max, h_is_nm);
        FpRegister t1 = AllocTempSimdReg();
        GenRaw<x86_64::PshufdXRegXRegImm>(
            t1.machine_reg(), r.machine_reg(), static_cast<int8_t>(0xB1));
        r = EmitFpPairwiseMinMaxF32Packed(r, t1, h_is_max, h_is_nm);
        // Keep lane 0 and zero the other three FP32 lanes before narrowing, so the
        // scalar store writes Hd with bits[127:16] clear: VCVTPS2PH turns the three
        // +0.0 lanes into 0x0000 halves and SetVRegScalar zeroes everything above
        // the low 32 bits.
        GenRaw<x86_64::PslldqXRegImm>(r.machine_reg(), int8_t{12});
        GenRaw<x86_64::PsrldqXRegImm>(r.machine_reg(), int8_t{12});
        EmitNarrowF32ToHalfAndStore(args.rd, r);
        return;
      }
      const bool is_max =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFmaxv) ||
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFmaxnmv);
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xt = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      // Step 1: fold lanes {2,3} into {0,1}. PSHUFD 0x4E swaps the 64-bit halves.
      GenRaw<x86_64::PshufdXRegXRegImm>(
          xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0x4E));
      xn = EmitNaNFreeFpMinMax(xn, xt, is_max, /*is_double=*/false, /*is_scalar=*/false);
      // Step 2: fold lane 1 into lane 0. PSHUFD 0xB1 swaps adjacent dwords.
      GenRaw<x86_64::PshufdXRegXRegImm>(
          xt.machine_reg(), xn.machine_reg(), static_cast<int8_t>(0xB1));
      xn = EmitNaNFreeFpMinMax(xn, xt, is_max, /*is_double=*/false, /*is_scalar=*/false);
      // Keep only the low 32-bit result lane; zero the upper 96 bits.
      GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{12});
      GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{12});
      builder_.GenSetSimd<16>(vd_off, xn.machine_reg());
      return;
    }

    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtnsV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtnuV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtpsV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtpuV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtmsV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtmuV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtzsV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtzuV: {
      if (args.is_fp16 || (args.size & 1)) {
        UndefinedReturningVoid();
        return;
      }
      DeferLaneConversion(args.rd, args.rn, args.q ? 4 : 2, args.u, FcvtVectorRound(args.opcode));
      return;
    }

    // FCVTAS / FCVTAU V Vd.<T>, Vn.<T> (FP32 .2S/.4S) — floating-point
    // convert to integer, round-to-nearest ties-away-from-zero. x86 ROUNDPS
    // has no ties-away mode, so mirror the lite FRINTA trick
    // (kFcvtasV/kFcvtauV, FP32 path): per lane addend = copysign(0.5, x),
    // gated to 0 when |x| >= 2^23 (already integer), ADDPS, ROUNDPS imm=3
    // (trunc). Then the FCVTZS V (signed) / FCVTZU V (unsigned) saturation
    // fix-up. FP64 .2D / FP16 bail to lite.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtasV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtauV: {
      if (args.is_fp16 || (args.size & 1) == 1) {
        UndefinedReturningVoid();
        return;
      }
      const bool is_unsigned =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFcvtauV);
      // abs_bits and copysign are first written by a self-PCMPEQD (all-ones
      // idiom), so they need a defining write first (AllocZeroedSimdReg) to
      // satisfy lifetime analysis; half is first written by MovdXRegReg.
      FpRegister xn = AllocTempSimdReg();
      FpRegister copysign = AllocZeroedSimdReg();
      FpRegister half = AllocTempSimdReg();
      FpRegister abs_bits = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      // FRINTA dance (FP32 form).
      GenRaw<x86_64::PcmpeqdXRegXReg>(abs_bits.machine_reg(), abs_bits.machine_reg());
      GenRaw<x86_64::PsrldXRegImm>(abs_bits.machine_reg(), int8_t{1});         // 0x7FFFFFFF
      GenRaw<x86_64::PandXRegXReg>(abs_bits.machine_reg(), xn.machine_reg());  // |bits|
      GenRaw<x86_64::PcmpeqdXRegXReg>(copysign.machine_reg(), copysign.machine_reg());
      GenRaw<x86_64::PslldXRegImm>(copysign.machine_reg(), int8_t{31});        // 0x80000000
      GenRaw<x86_64::PandXRegXReg>(copysign.machine_reg(), xn.machine_reg());  // sign bit
      Register gp_half = std::get<0>(Gen<x86_64::MovlRegImm>(static_cast<int32_t>(0x3EFFFFFF)));  // pred(0.5): 0.5 rounds 0.4999.. up
      GenRaw<x86_64::MovdXRegReg>(half.machine_reg(), gp_half);
      GenRaw<x86_64::PshufdXRegXRegImm>(half.machine_reg(), half.machine_reg(), int8_t{0x00});
      GenRaw<x86_64::PorXRegXReg>(copysign.machine_reg(), half.machine_reg());  // sign|0.5
      Register gp_pow = std::get<0>(Gen<x86_64::MovlRegImm>(static_cast<int32_t>(0x4B000000)));  // 2^23
      GenRaw<x86_64::MovdXRegReg>(half.machine_reg(), gp_pow);
      GenRaw<x86_64::PshufdXRegXRegImm>(half.machine_reg(), half.machine_reg(), int8_t{0x00});
      GenRaw<x86_64::PcmpgtdXRegXReg>(half.machine_reg(),
                                      abs_bits.machine_reg());  // 1s where |x|<2^23
      GenRaw<x86_64::PandXRegXReg>(copysign.machine_reg(),
                                   half.machine_reg());  // zero addend if int
      GenRaw<x86_64::AddpsXRegXReg>(xn.machine_reg(), copysign.machine_reg());
      GenRaw<x86_64::RoundpsXRegXRegImm>(
          xn.machine_reg(), xn.machine_reg(), int8_t{0x03});  // trunc
      if (!is_unsigned) {
        // FCVTZS V .2S/.4S saturation fix-up.
        FpRegister x_dst = AllocTempSimdReg();
        FpRegister x_mask = AllocTempSimdReg();
        FpRegister x_eqmin = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(x_dst.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::Cvttps2dqXRegXReg>(x_dst.machine_reg(), x_dst.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(x_mask.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::CmpunordpsXRegXReg>(x_mask.machine_reg(), x_mask.machine_reg());
        GenRaw<x86_64::PandnXRegXReg>(x_mask.machine_reg(), x_dst.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(x_dst.machine_reg(), x_mask.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(x_mask.machine_reg(), x_mask.machine_reg());
        GenRaw<x86_64::PslldXRegImm>(x_mask.machine_reg(), int8_t{31});
        GenRaw<x86_64::MovdqaXRegXReg>(x_eqmin.machine_reg(), x_dst.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(x_eqmin.machine_reg(), x_mask.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(x_mask.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsradXRegImm>(x_mask.machine_reg(), int8_t{31});
        GenRaw<x86_64::PandnXRegXReg>(x_mask.machine_reg(), x_eqmin.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(x_dst.machine_reg(), x_mask.machine_reg());
        SetVRegFull(args.rd, x_dst, args.q);
      } else {
        // FCVTZU V .2S/.4S saturation fix-up (offset-by-2^31 trick).
        FpRegister x_dst = AllocTempSimdReg();
        FpRegister x_pow31 = AllocTempSimdReg();
        FpRegister x_needs_off = AllocTempSimdReg();
        FpRegister x_scratch = AllocZeroedSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(x_dst.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::MaxpsXRegXReg>(x_dst.machine_reg(), x_scratch.machine_reg());
        Register gp2 = std::get<0>(Gen<x86_64::MovlRegImm>(static_cast<int32_t>(0x4F000000)));
        GenRaw<x86_64::MovdXRegReg>(x_pow31.machine_reg(), gp2);
        GenRaw<x86_64::PshufdXRegXRegImm>(
            x_pow31.machine_reg(), x_pow31.machine_reg(), int8_t{0x00});
        GenRaw<x86_64::MovdqaXRegXReg>(x_needs_off.machine_reg(), x_pow31.machine_reg());
        GenRaw<x86_64::CmplepsXRegXReg>(x_needs_off.machine_reg(), x_dst.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(x_scratch.machine_reg(), x_pow31.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(x_scratch.machine_reg(), x_needs_off.machine_reg());
        GenRaw<x86_64::SubpsXRegXReg>(x_dst.machine_reg(), x_scratch.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(x_scratch.machine_reg(), x_pow31.machine_reg());
        GenRaw<x86_64::CmplepsXRegXReg>(x_scratch.machine_reg(), x_dst.machine_reg());
        GenRaw<x86_64::Cvttps2dqXRegXReg>(x_dst.machine_reg(), x_dst.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(x_pow31.machine_reg(), x_pow31.machine_reg());
        GenRaw<x86_64::PslldXRegImm>(x_pow31.machine_reg(), int8_t{31});
        GenRaw<x86_64::PandXRegXReg>(x_pow31.machine_reg(), x_needs_off.machine_reg());
        GenRaw<x86_64::PorXRegXReg>(x_dst.machine_reg(), x_pow31.machine_reg());
        GenRaw<x86_64::PorXRegXReg>(x_dst.machine_reg(), x_scratch.machine_reg());
        SetVRegFull(args.rd, x_dst, args.q);
      }
      return;
    }

    // SCVTF / UCVTF V Vd.<T>, Vn.<T> (FP32 .2S/.4S, FP64 .2D) — integer to
    // floating-point convert (the inverse direction of FCVTZS/FCVTZU V). x86 has
    // no packed conversion of 64-bit integers: convert each lane.
    case Decoder::AdvSimdTwoRegMiscOpcode::kScvtfV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUcvtfV: {
      const bool is_unsigned =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kUcvtfV);
      FpRegister xn = GetVRegVector(args.rn, args.q);
      if (args.is_fp16) {
        if (!host_platform::kHasF16C) {
          UndefinedReturningVoid();
          return;
        }
        // Widen to FP32 exactly, then round once under MXCSR.RC.
        auto convert = [&](FpRegister reg) {
          auto x = reg.machine_reg();
          if (is_unsigned) GenRaw<x86_64::PmovzxwdXRegXReg>(x, x);
          else GenRaw<x86_64::PmovsxwdXRegXReg>(x, x);
          GenRaw<x86_64::Cvtdq2psXRegXReg>(x, x);
          GenRaw<x86_64::Vcvtps2phXRegXRegImm>(x, x, int8_t{4});
        };
        if (args.q) {
          auto hi = AllocTempSimdReg();
          GenRaw<x86_64::PshufdXRegXRegImm>(hi.machine_reg(), xn.machine_reg(), int8_t{0x0e});
          convert(hi);
          convert(xn);
          GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), hi.machine_reg());
        } else {
          convert(xn);
        }
        SetVRegFull(args.rd, xn, args.q);
        return;
      }
      FpRegister result;
      if ((args.size & 1) == 1) {
        auto convert = [&](Register lane) {
          return is_unsigned ? EmitU64ToFp(lane, /*is_double=*/true)
                             : EmitIntToFp(lane, /*is_64bit=*/true, /*is_double=*/true);
        };
        result = convert(std::get<0>(Gen<x86_64::MovqRegXReg>(xn.machine_reg())));
        FpRegister high =
            convert(std::get<0>(Gen<x86_64::PextrqRegXRegImm>(xn.machine_reg(), int8_t{1})));
        GenRaw<x86_64::PunpcklqdqXRegXReg>(result.machine_reg(), high.machine_reg());
      } else if (is_unsigned) {
        result = EmitUcvtfLanes(xn);
      } else {
        result = AllocTempSimdReg();
        GenRaw<x86_64::Cvtdq2psXRegXReg>(result.machine_reg(), xn.machine_reg());
      }
      SetVRegFull(args.rd, result, /*q=*/true);
      return;
    }

    // Only FRINTX reports inexact. FRINTI also uses MXCSR.RC.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrintaV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrintnV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrintmV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrintpV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrintzV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrintxV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrintiV: {
      using Op = Decoder::AdvSimdTwoRegMiscOpcode;
      int8_t round_imm;
      switch (args.opcode) {
        case Op::kFrintnV: round_imm = 0x08; break;
        case Op::kFrintmV: round_imm = 0x09; break;
        case Op::kFrintpV: round_imm = 0x0A; break;
        case Op::kFrintzV: round_imm = 0x0B; break;
        case Op::kFrintxV: round_imm = 0x04; break;
        default: round_imm = 0x0C; break;  // FRINTI (unused for FRINTA)
      }
      auto round = [&](FpRegister value, bool is_double) {
        MachineReg x = value.machine_reg();
        if (args.opcode == Op::kFrintaV) {
          EmitFrinta(value, is_double);
        } else if (is_double) {
          GenRaw<x86_64::RoundpdXRegXRegImm>(x, x, round_imm)->set_has_side_effects();
        } else {
          GenRaw<x86_64::RoundpsXRegXRegImm>(x, x, round_imm)->set_has_side_effects();
        }
      };
      if (args.is_fp16) {
        if (!host_platform::kHasF16C) { UndefinedReturningVoid(); return; }
        FpRegister lo = no_fp_register, hi = no_fp_register;
        auto* done = args.opcode == Op::kFrintaV
                         ? nullptr
                         : GuardHalfFrint(args.rd, args.rn, args.q ? 8 : 4, round_imm);
        EmitWidenHalfVec(vn_off, args.q, &lo, &hi);
        round(lo, false);
        if (args.q) round(hi, false);
        EmitNarrowHalfVecAndStore(args.rd, lo, hi, args.q);
        FinishHalfFrint(done);
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (!args.q) {
        // Duplicate the active lanes before any floating-point operation.
        GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0x44});
      }
      round(xn, args.size & 1);
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // SADDLP / UADDLP / SADALP / UADALP Vd.<Ta>, Vn.<Tb> — pairwise long
    // add / add-accumulate. Each adjacent pair of esize-wide source lanes is
    // widened (sign/zero) to 2*esize and summed; SADALP/UADALP accumulate the
    // pairwise sums into the existing Vd. Split unsigned pairs with logical
    // shifts. Signed halfwords use PMADDWD with ones. For signed words, group
    // even and odd lanes before extending them to avoid a second unpack.
    case Decoder::AdvSimdTwoRegMiscOpcode::kSaddlp:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUaddlp:
    case Decoder::AdvSimdTwoRegMiscOpcode::kSadalp:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUadalp: {
      if (args.size == 0b11) {
        UndefinedReturningVoid();
        return;
      }
      const bool is_signed =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSaddlp) ||
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSadalp);
      const bool is_accum =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSadalp) ||
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kUadalp);
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xres = AllocTempSimdReg();
      FpRegister xtmp = (is_signed && args.size == 1) ? AllocZeroedSimdReg() : AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      const auto* pair_load = builder_.bb()->insn_list().back();
      switch (args.size) {
        case 0b00: {  // byte -> half
          if (is_signed) {
            GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsllwXRegImm>(xres.machine_reg(), int8_t{8});
            GenRaw<x86_64::PsrawXRegImm>(xres.machine_reg(), int8_t{8});
            GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsrawXRegImm>(xtmp.machine_reg(), int8_t{8});
            GenRaw<x86_64::PaddwXRegXReg>(xres.machine_reg(), xtmp.machine_reg());
          } else {
            GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsllwXRegImm>(xres.machine_reg(), int8_t{8});
            GenRaw<x86_64::PsrlwXRegImm>(xres.machine_reg(), int8_t{8});
            GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsrlwXRegImm>(xtmp.machine_reg(), int8_t{8});
            GenRaw<x86_64::PaddwXRegXReg>(xres.machine_reg(), xtmp.machine_reg());
          }
          break;
        }
        case 0b01: {  // half -> word
          if (is_signed) {
            GenRaw<x86_64::PcmpeqwXRegXReg>(xtmp.machine_reg(), xtmp.machine_reg());
            GenRaw<x86_64::PsrlwXRegImm>(xtmp.machine_reg(), int8_t{15});  // 0x0001
            GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PmaddwdXRegXReg>(xres.machine_reg(), xtmp.machine_reg());
          } else {
            GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PslldXRegImm>(xres.machine_reg(), int8_t{16});
            GenRaw<x86_64::PsrldXRegImm>(xres.machine_reg(), int8_t{16});
            GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsrldXRegImm>(xtmp.machine_reg(), int8_t{16});
            GenRaw<x86_64::PadddXRegXReg>(xres.machine_reg(), xtmp.machine_reg());
          }
          break;
        }
        case 0b10: {  // word -> dword
          if (is_signed) {
            GenRaw<x86_64::PshufdXRegXRegImm>(xres.machine_reg(), xn.machine_reg(), int8_t{0x08});
            GenRaw<x86_64::PshufdXRegXRegImm>(xtmp.machine_reg(), xn.machine_reg(), int8_t{0x0d});
            GenRaw<x86_64::PmovsxdqXRegXReg>(xres.machine_reg(), xres.machine_reg());
            GenRaw<x86_64::PmovsxdqXRegXReg>(xtmp.machine_reg(), xtmp.machine_reg());
            GenRaw<x86_64::PaddqXRegXReg>(xres.machine_reg(), xtmp.machine_reg());
          } else {
            GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsllqXRegImm>(xres.machine_reg(), int8_t{32});
            GenRaw<x86_64::PsrlqXRegImm>(xres.machine_reg(), int8_t{32});
            GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PsrlqXRegImm>(xtmp.machine_reg(), int8_t{32});
            GenRaw<x86_64::PaddqXRegXReg>(xres.machine_reg(), xtmp.machine_reg());
          }
          break;
        }
        default:
          UndefinedReturningVoid();
          return;
      }
      if (is_accum) {
        FpRegister xd = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
        switch (args.size) {
          case 0b00:
            GenRaw<x86_64::PaddwXRegXReg>(xres.machine_reg(), xd.machine_reg());
            break;
          case 0b01:
            GenRaw<x86_64::PadddXRegXReg>(xres.machine_reg(), xd.machine_reg());
            break;
          default:
            GenRaw<x86_64::PaddqXRegXReg>(xres.machine_reg(), xd.machine_reg());
            break;
        }
      }
      if (!args.q) {
        // mask_low64: zero the upper 64 bits (D-register semantics).
        GenRaw<x86_64::MovqXRegXReg>(xres.machine_reg(), xres.machine_reg());
      }
      builder_.GenSetSimd<16>(vd_off, xres.machine_reg());
      if (!is_accum && args.q && args.size == 1) {
        half_sums_.emplace(pair_load, PairOp{builder_.bb()->insn_list().back(), is_signed});
      }
      return;
    }

    // Vector FABS / FNEG (FP32 .2S/.4S size=10, FP64 .2D size=11). Pure bit
    // ops: FABS clears the sign bit (PAND 0x7FFF..), FNEG flips it (PXOR
    // 0x8000..). Broadcast mask via the ones>>1 (FABS) / ones<<{31,63} (FNEG)
    // idiom. FP16 and the reserved .1D bail to lite. Mirrors lite's kFabs/kFneg.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFabs:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFneg: {
      const bool is_fabs =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFabs);
      if (args.is_fp16) {
        // FP16 .4H/.8H FABS/FNEG: pure per-16-bit-lane bit op, no F16C. FABS clears
        // bit15 (AND 0x7FFF), FNEG flips it (XOR 0x8000). Broadcast the 16-bit mask via
        // the ones>>1 (FABS) / ones<<15 (FNEG) idiom. Mirrors lite's FP16 FABS/FNEG.
        FpRegister xn = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        FpRegister mask = AllocOnesSimdReg();
        if (is_fabs) {
          GenRaw<x86_64::PsrlwXRegImm>(mask.machine_reg(), int8_t{1});  // 0x7FFF/lane
          GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), mask.machine_reg());
        } else {
          GenRaw<x86_64::PsllwXRegImm>(mask.machine_reg(), int8_t{15});  // 0x8000/lane
          GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), mask.machine_reg());
        }
        SetVRegFull(args.rd, xn, args.q);
        return;
      }
      if (args.size != 0b10 && args.size != 0b11) { UndefinedReturningVoid(); return; }
      const bool is_double = (args.size & 1);
      if (is_double && !args.q) { UndefinedReturningVoid(); return; }
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      FpRegister mask = AllocOnesSimdReg();
      if (is_fabs) {
        if (is_double) {
          GenRaw<x86_64::PsrlqXRegImm>(mask.machine_reg(), int8_t{1});
        } else {
          GenRaw<x86_64::PsrldXRegImm>(mask.machine_reg(), int8_t{1});
        }
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), mask.machine_reg());
      } else {
        if (is_double) {
          GenRaw<x86_64::PsllqXRegImm>(mask.machine_reg(), int8_t{63});
        } else {
          GenRaw<x86_64::PslldXRegImm>(mask.machine_reg(), int8_t{31});
        }
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), mask.machine_reg());
      }
      // Q=0 (.2S) zeroes Vd[127:64] via SetVRegFull's D-form merge.
      SetVRegFull(args.rd, xn, args.q);
      return;
    }

    // Vector FSQRT (FP32 .2S/.4S size=10, FP64 .2D size=11) via SQRTPS/SQRTPD:
    // Handle FP16 separately in HalfSqrt.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFsqrtV: {
      if (args.size != 0b10 && args.size != 0b11) { UndefinedReturningVoid(); return; }
      const bool is_double = (args.size & 1);
      if (is_double && !args.q) { UndefinedReturningVoid(); return; }
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      FpRegister res = AllocTempSimdReg();
      if (is_double) {
        GenRaw<x86_64::SqrtpdXRegXReg>(res.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::SqrtpsXRegXReg>(res.machine_reg(), xn.machine_reg());
      }
      EmitDefaultNaNFix(res, xn, xn, is_double, /*is_scalar=*/false);
      // Q=0 (.2S) zeroes Vd[127:64] via SetVRegFull's D-form merge.
      SetVRegFull(args.rd, res, args.q);
      return;
    }

    // FCVTL / FCVTL2 Vd.2D, Vn.2S/4S (size=01): widen 2 FP32 -> 2 FP64 via
    // CVTPS2PD. FCVTL (Q=0) takes the low 2 S lanes; FCVTL2 (Q=1) the high 2
    // (PSRLDQ 8 brings them down first). The .2D result fills all 16 bytes, so
    // it is stored full-width regardless of Q. size=00 (.4H/.8H -> .4S) works
    // the same way through VCVTPH2PS and needs F16C. Mirrors lite's kFcvtl.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtl: {
      const bool from_half = args.size == 0b00;
      if ((!from_half && args.size != 0b01) || (from_half && !host_platform::kHasF16C)) {
        UndefinedReturningVoid();
        return;
      }
      if (from_half) {
        DeferFpCheck(args.q ? FpCheckKind::kHalfHigh : FpCheckKind::kHalfLow, args.rd, args.rn);
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (args.q) {
        GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
      }
      FpRegister res = AllocTempSimdReg();
      GenRaw<x86_64::Cvtps2pdXRegXReg>(res.machine_reg(), xn.machine_reg());
      builder_.GenSetSimd<16>(GetVRegOffset(args.rd), res.machine_reg());
      return;
    }

    // FCVTN / FCVTN2 Vd.2S/4S, Vn.2D (size=01): narrow 2 FP64 -> 2 FP32 via
    // CVTPD2PS (result in low 64, upper zeroed). FCVTN (Q=0) writes Vd's low 64
    // and zeroes the upper (full-width store: CVTPD2PS already zeroed it).
    // FCVTN2 (Q=1) merges into Vd's high 64, preserving the low 64. size=00
    // (.4S -> .4H/.8H) uses the same conversion as scalar FCVT Hd, Sn.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFcvtn: {
      if (args.size == 0) {
        EmitConvertToHalf(args.rd, args.rn, args.q ? half_convert::kVectorHigh : half_convert::kVector);
      } else if (args.size == 1) {
        auto source = GetVRegVector(args.rn, true);
        auto result = AllocTempSimdReg();
        GenRaw<x86_64::Cvtpd2psXRegXReg>(result.machine_reg(), source.machine_reg());
        SetVRegNarrow(args.rd, result, args.q);
      } else {
        UndefinedReturningVoid();
      }
      return;
    }

    // FRECPE / FRSQRTE Vd.2S/4S, Vn. The FP64 and FP16 forms bail to lite.
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrecpeV:
    case Decoder::AdvSimdTwoRegMiscOpcode::kFrsqrteV:
      if (args.is_fp16 || (args.size & 1) != 0) {
        UndefinedReturningVoid();
        return;
      }
      EmitFpEstimate(args.rd,
                     args.rn,
                     args.q ? 4 : 2,
                     args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kFrsqrteV);
      return;

    // SQABS / SQNEG Vd.<T>, Vn.<T> — per-lane saturating signed abs / negate,
    // size=00 .8B/.16B, 01 .4H/.8H, 10 .2S/.4S. INT_MIN_w is the only saturating
    // input (|INT_MIN| and -INT_MIN both overflow) and maps to INT_MAX_w.
    //   SQNEG: res = 0 - xn.
    //   SQABS: sign = PCMPGT(0, xn); res = (xn ^ sign) - sign.
    // Saturation as a branchless XOR: lanes where src==INT_MIN still hold
    // 0x80..0; PCMPEQ(src, INT_MIN) selects them and XOR flips 0x80..0->0x7F..F.
    // size=11 (.2D) needs PCMPGTQ/PCMPEQQ and bails to lite (mirrors lite and the
    // kAbs/kNeg boundary). Mirrors lite's kSqabs/kSqneg.
    case Decoder::AdvSimdTwoRegMiscOpcode::kSqabs:
    case Decoder::AdvSimdTwoRegMiscOpcode::kSqneg: {
      if (args.size == 0b11) { UndefinedReturningVoid(); return; }
      const bool is_neg =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kSqneg);
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      FpRegister xres = AllocZeroedSimdReg();
      if (is_neg) {
        // SQNEG: res = 0 - xn.
        switch (args.size) {
          case 0b00:
            GenRaw<x86_64::PsubbXRegXReg>(xres.machine_reg(), xn.machine_reg());
            break;
          case 0b01:
            GenRaw<x86_64::PsubwXRegXReg>(xres.machine_reg(), xn.machine_reg());
            break;
          default:
            GenRaw<x86_64::PsubdXRegXReg>(xres.machine_reg(), xn.machine_reg());
            break;
        }
      } else {
        // SQABS: sign = PCMPGT(0, xn); res = (xn ^ sign) - sign.
        FpRegister sign = AllocZeroedSimdReg();
        switch (args.size) {
          case 0b00:
            GenRaw<x86_64::PcmpgtbXRegXReg>(sign.machine_reg(), xn.machine_reg());
            break;
          case 0b01:
            GenRaw<x86_64::PcmpgtwXRegXReg>(sign.machine_reg(), xn.machine_reg());
            break;
          default:
            GenRaw<x86_64::PcmpgtdXRegXReg>(sign.machine_reg(), xn.machine_reg());
            break;
        }
        GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xres.machine_reg(), sign.machine_reg());
        switch (args.size) {
          case 0b00:
            GenRaw<x86_64::PsubbXRegXReg>(xres.machine_reg(), sign.machine_reg());
            break;
          case 0b01:
            GenRaw<x86_64::PsubwXRegXReg>(xres.machine_reg(), sign.machine_reg());
            break;
          default:
            GenRaw<x86_64::PsubdXRegXReg>(xres.machine_reg(), sign.machine_reg());
            break;
        }
      }
      // Broadcast INT_MIN_w (repeats every 32 bits at byte/half/word granularity).
      int32_t int_min_bcast;
      switch (args.size) {
        case 0b00: int_min_bcast = static_cast<int32_t>(0x80808080u); break;
        case 0b01: int_min_bcast = static_cast<int32_t>(0x80008000u); break;
        default:   int_min_bcast = static_cast<int32_t>(0x80000000u); break;
      }
      FpRegister xmin = AllocTempSimdReg();
      GenRaw<x86_64::MovdXRegReg>(
          xmin.machine_reg(), GetImm(static_cast<uint64_t>(static_cast<uint32_t>(int_min_bcast))));
      GenRaw<x86_64::PshufdXRegXRegImm>(xmin.machine_reg(), xmin.machine_reg(), int8_t{0x00});
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PcmpeqbXRegXReg>(xmin.machine_reg(), xn.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PcmpeqwXRegXReg>(xmin.machine_reg(), xn.machine_reg());
          break;
        default:
          GenRaw<x86_64::PcmpeqdXRegXReg>(xmin.machine_reg(), xn.machine_reg());
          break;
      }
      GenRaw<x86_64::PxorXRegXReg>(xres.machine_reg(), xmin.machine_reg());
      // Reuse the saturation mask. Byte/halfword lanes need dword equality
      // against zero so saturation in any lane of an active dword is seen.
      const bool mask_is_exact = args.size < 0b10;
      if (mask_is_exact) {
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(xmin.machine_reg(), xn.machine_reg());
      }
      const int32_t active = args.q ? 0b1111 : 0b0011;
      Register qc_mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xmin.machine_reg()));
      if (!args.q) {
        qc_mask = std::get<0>(GenInPlace<x86_64::AndlRegImm>(qc_mask, active));
      }
      if (mask_is_exact) {
        EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::SublRegImm>(qc_mask, active)));
      } else {
        EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::AddlRegImm>(qc_mask, int32_t{(1 << 27) - 1})));
      }
      // Q=0 zeroes Vd[127:64] via SetVRegFull's D-form merge.
      SetVRegFull(args.rd, xres, args.q);
      return;
    }

    // URECPE / URSQRTE Vd.<T>, Vn.<T> (.2S/.4S, 32-bit lanes only) — per-lane
    // unsigned integer reciprocal / reciprocal-sqrt estimate. The result is a pure
    // function of the 9-bit field (lane>>23)&0x1FF (saturation encoded in its high
    // bits), so extract that index per lane and load the precomputed estimate from a
    // 512-entry table (bit-exact vs the interpreter). Q=0 zeroes the upper 64 bits.
    // Mirrors lite_translator_simd_two_reg_misc.inc's kUrecpe/kUrsqrte.
    case Decoder::AdvSimdTwoRegMiscOpcode::kUrecpe:
    case Decoder::AdvSimdTwoRegMiscOpcode::kUrsqrte: {
      if (args.size != 0b10) {  // 32-bit lanes only
        UndefinedReturningVoid();
        return;
      }
      const bool is_rsqrt =
          (args.opcode == Decoder::AdvSimdTwoRegMiscOpcode::kUrsqrte);
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      FpRegister xres = AllocZeroedSimdReg();
      Register tbl = std::get<0>(Gen<x86_64::MovqRegImm>(
          reinterpret_cast<int64_t>(HeavyUnsignedEstimateTable(is_rsqrt))));
      const int lanes = args.q ? 4 : 2;
      for (int i = 0; i < lanes; ++i) {
        Register idx = std::get<0>(
            Gen<x86_64::PextrdRegXRegImm>(xn.machine_reg(), static_cast<int8_t>(i)));
        idx = std::get<0>(Gen<x86_64::ShrlRegImm>(idx, int8_t{23}));
        idx = std::get<0>(Gen<x86_64::AndlRegImm>(idx, int32_t{0x1FF}));
        Register val = std::get<0>(Gen<x86_64::MovlRegOp>(x86_64::MemoryOperand{
            .base = tbl, .index = idx, .scale = x86_64::Assembler::kTimesFour}));
        GenRaw<x86_64::PinsrdXRegRegImm>(xres.machine_reg(), val, static_cast<int8_t>(i));
      }
      // Q=0 (.2S) writes low 64, upper zeroed (xres started zeroed anyway).
      SetVRegFull(args.rd, xres, args.q);
      return;
    }

    default:
      UndefinedReturningVoid();
      return;
  }
}

// AdvSIMD scalar two-register misc.  The single-lane FP<->integer converts
// FCVTZS / FCVTZU (float->int, round toward zero) and SCVTF / UCVTF
// (int->float), all S form / FP32, are lowered here; every other scalar
// two-reg-misc opcode bails to lite via UndefinedReturningVoid.
//
// Lowering is a single-lane application of the corresponding vector .2S/.4S
// recipes in AdvSimdTwoRegMisc (kFcvtzsV / kFcvtzuV / kScvtfV / kUcvtfV).  The
// source is loaded full-width and scrubbed to lane 0 (PSLLDQ+PSRLDQ keep the
// low 32 bits and zero everything above), so lanes 1..3 become 0 and convert
// to 0.  This is required for correctness: SetVRegFull q=false writes the low
// 64 bits via MOVSD, so lane 1 (Vd[63:32]) survives — scrubbing forces it to
// 0 as the scalar S result requires (Vd[31:0]=result, Vd[127:32]=0).  For the
// int->float SCVTF/UCVTF forms the scrubbed lanes are integer 0, converting to
// +0.0f = 0x00000000, which is exactly the required zero fill.
//   * FCVTZS/FCVTZU/SCVTF/UCVTF with sz(bit0 of size)=0 (S/FP32): vector recipe.
//   * sz=1 (D / FP64) is branchy per-lane in lite -> bail.
//   * every other scalar two-reg-misc opcode -> bail.
void HeavyOptimizerFrontend::AdvSimdScalarTwoRegMisc(const Decoder::AdvSimdScalarTwoRegMiscArgs& args) {
  if (!success()) {
    return;
  }
  // Scalar saturating extract-narrow SQXTN/UQXTN/SQXTUN Vd.<Tb>, Vn.<Ta> —
  // single-lane collapse of the vector kSqxtn/kUqxtn/kSqxtun recipe (see
  // AdvSimdTwoRegMisc). size=00 (H->B), 01 (S->H), 10 (D->S); size=11 is
  // decoder-rejected. Scrub the source to lane 0 (keep the low 2<<size source
  // bytes, zero the rest) so the packed vector recipe processes only the
  // scalar element while lanes 1.. stay 0 (saturate(0)=0), then commit with
  // SetVRegNarrow q=false (MOVSD low-64, upper 64 zeroed) for the scalar
  // Vd[127:esize]=0 result. Mirrors interpreter kSqxtn/kUqxtn/kSqxtun.
  if (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqxtn ||
      args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kUqxtn ||
      args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqxtun) {
    const auto opc = args.opcode;
    const int32_t vn_off_narrow =
        GetVRegOffset(args.rn);
    FpRegister x = AllocTempSimdReg();
    builder_.GenGetSimd<16>(x.machine_reg(), vn_off_narrow);
    // Scrub to lane 0: keep the low (2<<size) source bytes, zero everything
    // above (PSLLDQ N + PSRLDQ N, N = 16 - src_bytes).
    const int8_t scrub = static_cast<int8_t>(16 - (2 << args.size));  // 14,12,8
    GenRaw<x86_64::PslldqXRegImm>(x.machine_reg(), scrub);
    GenRaw<x86_64::PsrldqXRegImm>(x.machine_reg(), scrub);
    if (args.size == 0b10) {
      // 64->32: no 64->32 x86 pack, so clamp each 64-bit lane into the
      // destination range with PCMPGTQ/PCMPEQQ masked blends and gather the
      // two low dwords with PSHUFD — bit-exact mirror of the vector size=10
      // path. The scrubbed lane 1 is 0 -> clamp(0)=0 -> gathered dword=0.
      auto set_const = [&](FpRegister r, int64_t v) {
        Register gp = std::get<0>(Gen<x86_64::MovqRegImm>(v));
        GenRaw<x86_64::MovqXRegReg>(r.machine_reg(), gp);
        GenRaw<x86_64::PunpcklqdqXRegXReg>(r.machine_reg(), r.machine_reg());
      };
      // x = (x & ~mask) | (val & mask), via x ^= (x ^ val) & mask.
      auto blend = [&](FpRegister val, FpRegister mask) {
        FpRegister t = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t.machine_reg(), x.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t.machine_reg(), val.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(t.machine_reg(), mask.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(x.machine_reg(), t.machine_reg());
      };
      if (opc == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqxtn) {
        FpRegister c = AllocTempSimdReg();
        FpRegister m = AllocTempSimdReg();
        set_const(c, int64_t{0x000000007FFFFFFFLL});  // INT32_MAX
        GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), x.machine_reg());
        GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), c.machine_reg());  // x > MAX
        blend(c, m);
        set_const(c, static_cast<int64_t>(0xFFFFFFFF80000000ULL));  // INT32_MIN
        GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), c.machine_reg());
        GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), x.machine_reg());  // x < MIN
        blend(c, m);
      } else if (opc == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqxtun) {
        FpRegister c = AllocTempSimdReg();
        FpRegister m = AllocTempSimdReg();
        set_const(c, int64_t{0x00000000FFFFFFFFLL});  // UINT32_MAX
        GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), x.machine_reg());
        GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), c.machine_reg());  // x > UMAX
        blend(c, m);
        FpRegister z = AllocZeroedSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), z.machine_reg());
        GenRaw<x86_64::PcmpgtqXRegXReg>(m.machine_reg(), x.machine_reg());  // x < 0
        GenRaw<x86_64::PandnXRegXReg>(m.machine_reg(), x.machine_reg());    // neg -> 0
        GenRaw<x86_64::MovdqaXRegXReg>(x.machine_reg(), m.machine_reg());
      } else {  // kUqxtn: unsigned uint64 -> clamp to UINT32_MAX
        FpRegister c = AllocTempSimdReg();
        FpRegister m = AllocTempSimdReg();
        set_const(c, int64_t{0x00000000FFFFFFFFLL});  // UINT32_MAX
        GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), x.machine_reg());
        GenRaw<x86_64::PsrlqXRegImm>(m.machine_reg(), int8_t{32});  // high 32 bits
        FpRegister z = AllocZeroedSimdReg();
        GenRaw<x86_64::PcmpeqqXRegXReg>(m.machine_reg(), z.machine_reg());  // high32==0
        FpRegister t = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t.machine_reg(), x.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t.machine_reg(), c.machine_reg());
        GenRaw<x86_64::PandnXRegXReg>(m.machine_reg(), t.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(x.machine_reg(), m.machine_reg());
      }
      GenRaw<x86_64::PshufdXRegXRegImm>(x.machine_reg(), x.machine_reg(), int8_t{0b00001000});
      SetVRegNarrow(args.rd, x, /*q=*/false);
      return;
    }
    // 8<-16 / 16<-32: x86 narrowing packs against a zeroed high source.
    FpRegister xz = AllocZeroedSimdReg();
    if (opc == Decoder::AdvSimdScalarTwoRegMiscOpcode::kUqxtn) {
      FpRegister xm = AllocTempSimdReg();
      Register mlo = std::get<0>(Gen<x86_64::MovqRegImm>(
          args.size == 0b00 ? int64_t{0x00FF00FF00FF00FFLL}
                            : int64_t{0x0000FFFF0000FFFFLL}));
      GenRaw<x86_64::MovqXRegReg>(xm.machine_reg(), mlo);
      GenRaw<x86_64::PunpcklqdqXRegXReg>(xm.machine_reg(), xm.machine_reg());
      if (args.size == 0b00) {
        GenRaw<x86_64::PminuwXRegXReg>(x.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PackuswbXRegXReg>(x.machine_reg(), xz.machine_reg());
      } else {
        GenRaw<x86_64::PminudXRegXReg>(x.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PackusdwXRegXReg>(x.machine_reg(), xz.machine_reg());
      }
    } else if (opc == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqxtun) {
      if (args.size == 0b00) {
        GenRaw<x86_64::PackuswbXRegXReg>(x.machine_reg(), xz.machine_reg());
      } else {
        GenRaw<x86_64::PackusdwXRegXReg>(x.machine_reg(), xz.machine_reg());
      }
    } else {  // kSqxtn
      if (args.size == 0b00) {
        GenRaw<x86_64::PacksswbXRegXReg>(x.machine_reg(), xz.machine_reg());
      } else {
        GenRaw<x86_64::PackssdwXRegXReg>(x.machine_reg(), xz.machine_reg());
      }
    }
    SetVRegNarrow(args.rd, x, /*q=*/false);
    return;
  }
  // Scalar SQABS/SQNEG Vd, Vn — single-lane saturating signed absolute
  // value / negate. Mirrors the vector kSqabs/kSqneg SSE recipe
  // (lite_translator.h) on a lane-0-scrubbed source: scrub Vn so lanes 1..
  // become the integer 0 (SQABS(0)=SQNEG(0)=0, never the saturating input),
  // apply the packed abs/neg + INT_MIN->INT_MAX saturation, then commit with
  // SetVRegFull q=false (MOVSD low-64, upper 64 zeroed). size=00/01/10
  // (B/H/S); size=11 (D) needs PCMPGTQ/PCMPEQQ 64-bit lanes and bails to lite
  // — the same boundary as the vector .2D form. Matches interpreter
  // AdvSimdScalarTwoRegMisc kSqabs/kSqneg.
  if (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqabs ||
      args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqneg) {
    if (args.size == 0b11) {
      UndefinedReturningVoid();  // D-width: bail to lite (64-bit-lane saturation).
      return;
    }
    const bool is_neg =
        (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kSqneg);
    const int32_t vn_off_sq =
        GetVRegOffset(args.rn);
    FpRegister xn = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off_sq);
    // Scrub to lane 0: keep the low (1<<size) bytes, zero everything above,
    // so lanes 1.. hold the integer 0.
    const int8_t scrub = static_cast<int8_t>(16 - (1 << args.size));  // 15,14,12
    GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), scrub);
    GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), scrub);
    FpRegister xres = AllocTempSimdReg();
    // xtmp is defined below by MovD (INT_MIN broadcast) — no self-op on a
    // fresh temp; the branches use AllocZeroedSimdReg for their zero source
    // to avoid the lifetime-analysis use-before-def on a self-PXOR.
    FpRegister xtmp = AllocTempSimdReg();
    if (is_neg) {
      // SQNEG: res = 0 - xn (packed).  xres starts at zero (copied from a
      // zeroed reg so the def is a MOVDQA, not a use-before-def self-PXOR).
      GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), AllocZeroedSimdReg().machine_reg());
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PsubbXRegXReg>(xres.machine_reg(), xn.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PsubwXRegXReg>(xres.machine_reg(), xn.machine_reg());
          break;
        default:
          GenRaw<x86_64::PsubdXRegXReg>(xres.machine_reg(), xn.machine_reg());
          break;
      }
    } else {
      // SQABS: sign = PCMPGT(0, xn); res = (xn ^ sign) - sign = |xn|.
      FpRegister xsign = AllocZeroedSimdReg();
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PcmpgtbXRegXReg>(xsign.machine_reg(), xn.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PcmpgtwXRegXReg>(xsign.machine_reg(), xn.machine_reg());
          break;
        default:
          GenRaw<x86_64::PcmpgtdXRegXReg>(xsign.machine_reg(), xn.machine_reg());
          break;
      }
      GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xres.machine_reg(), xsign.machine_reg());
      switch (args.size) {
        case 0b00:
          GenRaw<x86_64::PsubbXRegXReg>(xres.machine_reg(), xsign.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PsubwXRegXReg>(xres.machine_reg(), xsign.machine_reg());
          break;
        default:
          GenRaw<x86_64::PsubdXRegXReg>(xres.machine_reg(), xsign.machine_reg());
          break;
      }
    }
    // Saturation: INT_MIN lanes still hold INT_MIN (0x80..0) after abs/neg;
    // XOR with an all-1s mask on those lanes turns INT_MIN -> INT_MAX. A
    // 32-bit broadcast pattern covers all three widths (the INT_MIN bit
    // repeats every 32 bits at byte/half/word granularity). xtmp is dead
    // here (sign mask consumed for SQABS; never set for SQNEG).
    int32_t int_min_bcast;
    switch (args.size) {
      case 0b00: int_min_bcast = static_cast<int32_t>(0x80808080u); break;
      case 0b01: int_min_bcast = static_cast<int32_t>(0x80008000u); break;
      default:   int_min_bcast = static_cast<int32_t>(0x80000000u); break;
    }
    Register gp_min = std::get<0>(Gen<x86_64::MovlRegImm>(int_min_bcast));
    GenRaw<x86_64::MovdXRegReg>(xtmp.machine_reg(), gp_min);
    GenRaw<x86_64::PshufdXRegXRegImm>(xtmp.machine_reg(), xtmp.machine_reg(), int8_t{0x00});
    switch (args.size) {
      case 0b00:
        GenRaw<x86_64::PcmpeqbXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
        break;
      case 0b01:
        GenRaw<x86_64::PcmpeqwXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
        break;
      default:
        GenRaw<x86_64::PcmpeqdXRegXReg>(xtmp.machine_reg(), xn.machine_reg());
        break;
    }
    GenRaw<x86_64::PxorXRegXReg>(xres.machine_reg(), xtmp.machine_reg());
    // The scrubbed scalar saturation mask has bit 0 set iff lane 0 saturated.
    Register qc = std::get<0>(Gen<x86_64::MovdRegXReg>(xtmp.machine_reg()));
    EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::ShllRegImm>(qc, int8_t{27})));
    SetVRegFull(args.rd, xres, /*q=*/false);
    return;
  }
  if (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFcvtas ||
      args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFcvtau) {
    const bool wide = args.size == 1;
    const bool is_unsigned = args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFcvtau;
    SetVRegScalarFromGp(args.rd, EmitFcvtAway(args.rn, wide, wide, is_unsigned), wide);
    return;
  }
  const bool is_fcvtzs =
      (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFcvtzs);
  const bool is_fcvtzu =
      (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFcvtzu);
  const bool is_scvtf =
      (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kScvtf);
  const bool is_ucvtf =
      (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kUcvtf);
  // Scalar conversions have one active lane, including for S. Keep
  // integer results in the scalar path to avoid packed comparisons.
  const bool wide = (args.size & 1) != 0;
  if (is_fcvtzs || is_fcvtzu || (wide && (is_scvtf || is_ucvtf))) {
    Decoder::FpIntConvArgs fargs{};
    fargs.rd = args.rd;
    fargs.rn = args.rn;
    fargs.sf = wide;
    if (is_scvtf || is_ucvtf) {
      fargs.op = is_ucvtf ? uint8_t{0b011} : uint8_t{0b010};
      EmitScvtfUcvtf(fargs, /*is_double=*/true, /*fbits=*/0, /*src_from_simd=*/true);
    } else {
      fargs.op = is_fcvtzu ? uint8_t{0b001} : uint8_t{0b000};
      EmitFcvtInteger(fargs, wide, FcvtRound::kZero, /*fbits=*/0, /*dest_to_simd=*/true);
    }
    return;
  }
  const bool is_frsqrte = args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFrsqrte;
  if ((is_frsqrte || args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFrecpe) &&
      (args.size & 1) == 0) {
    EmitFpEstimate(args.rd, args.rn, /*lanes=*/1, is_frsqrte);
    return;
  }
  if ((!is_scvtf && !is_ucvtf) || wide) {
    UndefinedReturningVoid();
    return;
  }
  if (is_ucvtf) {
    // Zero-extended to 64 bits, the source converts as a signed integer.
    Decoder::FpIntConvArgs fargs{};
    fargs.rd = args.rd;
    fargs.rn = args.rn;
    fargs.op = 0b011;
    EmitScvtfUcvtf(fargs, /*is_double=*/false, /*fbits=*/0, /*src_from_simd=*/true);
    return;
  }
  // The other lanes hold zero, which converts to zero.
  FpRegister x = AllocTempSimdReg();
  EmitScalarToSimd(x, GetVRegScalar(args.rn, /*is_double=*/false), /*is_double=*/false);
  FpRegister result = AllocTempSimdReg();
  GenRaw<x86_64::Cvtdq2psXRegXReg>(result.machine_reg(), x.machine_reg());
  SetVRegFull(args.rd, result, /*q=*/true);
}

// AdvSIMD scalar three-same.  Only the saturating-doubling-multiply-high
// scalar forms (SQDMULH / SQRDMULH, H and S lanes) are lowered here; every
// other scalar three-same opcode bails to lite via UndefinedReturningVoid.
//
// Lowering is a single-lane application of the vector .4H/.8H and .2S/.4S
// SQDMULH/SQRDMULH recipes in AdvSimdThreeSame (opcode 0b10110).  The
// operands are loaded full-width and scrubbed to lane 0 (PSLLDQ+PSRLDQ keep
// the low 16 / 32 bits and zero everything above), so the packed recipe
// processes only the scalar lane while lanes 1.. stay 0 (a corner-free 0
// result).  SetVRegFull q=false then writes the scalar result with
// Vd[127:lane] = 0.
//   * size=01 (H): SQDMULH via PMULHW+PMULLW combine; SQRDMULH via PMULHRSW
//     (SSSE3); both with the INT16_MIN*INT16_MIN corner fixup.
//   * size=10 (S): two PMULDQ + PSLLQ double + optional 2^31 round + PSHUFD
//     0xDD lift + INT32_MIN*INT32_MIN corner fixup (SSE4.1).
//   * size=00/11 are unallocated for this opcode -> bail.
void HeavyOptimizerFrontend::AdvSimdScalarThreeSame(const Decoder::AdvSimdScalarThreeSameArgs& args) {
  if (!success()) {
    return;
  }
  using ScOp = Decoder::AdvSimdScalarThreeSameOpcode;
  // Scalar D-form integer ADD/SUB and compares (CMEQ/CMGT/CMGE/CMHI/CMHS/
  // CMTST). ARM restricts these to size=11 (D). Mirror of lite's D-form scalar
  // integer block: run the .2D packed op on lane 0 (the upper lane is computed
  // from Vn/Vm bits above 64 but discarded by the scalar upper-zero store) and
  // commit with SetVRegScalar(rd, x, /*is_double=*/true) — writes Vd[63:0],
  // zeroes Vd[127:64].
  //   ADD -> PADDQ, SUB -> PSUBQ                                     (SSE2)
  //   CMEQ -> PCMPEQQ ; CMTST -> PAND + PCMPEQQ-vs-0 + invert         (SSE4.1)
  //   CMGT -> PCMPGTQ ; CMGE -> !(PCMPGTQ(m,n)) ;
  //   CMHI/CMHS -> sign-bias(1<<63) + PCMPGTQ (+ invert for CMHS)     (SSE4.2)
  if (args.opcode == ScOp::kAdd || args.opcode == ScOp::kSub ||
      args.opcode == ScOp::kCmeq || args.opcode == ScOp::kCmtst ||
      args.opcode == ScOp::kCmgt || args.opcode == ScOp::kCmge ||
      args.opcode == ScOp::kCmhi || args.opcode == ScOp::kCmhs) {
    if (args.size != 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool needs_sse4_1 =
        (args.opcode == ScOp::kCmeq || args.opcode == ScOp::kCmtst);
    const bool needs_sse4_2 =
        (args.opcode == ScOp::kCmgt || args.opcode == ScOp::kCmge ||
         args.opcode == ScOp::kCmhi || args.opcode == ScOp::kCmhs);
    if ((needs_sse4_1 && !host_platform::kHasSSE4_1) ||
        (needs_sse4_2 && !host_platform::kHasSSE4_2)) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), GetVRegOffset(args.rn));
    builder_.GenGetSimd<16>(xm.machine_reg(), GetVRegOffset(args.rm));
    FpRegister res = xn;
    switch (args.opcode) {
      case ScOp::kAdd:
        GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      case ScOp::kSub:
        GenRaw<x86_64::PsubqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      case ScOp::kCmeq:
        GenRaw<x86_64::PcmpeqqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      case ScOp::kCmgt:
        GenRaw<x86_64::PcmpgtqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      case ScOp::kCmge: {
        // CMGE Vn,Vm == !(Vm > Vn): PCMPGTQ(xm,xn) then XOR all-ones.
        GenRaw<x86_64::PcmpgtqXRegXReg>(xm.machine_reg(), xn.machine_reg());
        FpRegister ones = AllocOnesSimdReg();
        GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), ones.machine_reg());
        res = xm;
        break;
      }
      case ScOp::kCmhi: {
        // Unsigned >: XOR the sign bit (1<<63) of both operands, then signed
        // PCMPGTQ(xn,xm) implements the unsigned compare.
        FpRegister sign = AllocZeroedSimdReg();
        GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
        GenRaw<x86_64::PsllqXRegImm>(sign.machine_reg(), int8_t{63});
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), sign.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), sign.machine_reg());
        GenRaw<x86_64::PcmpgtqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      }
      case ScOp::kCmhs: {
        // Unsigned >=: sign-bias, then !(xm > xn).
        FpRegister sign = AllocZeroedSimdReg();
        GenRaw<x86_64::PcmpeqdXRegXReg>(sign.machine_reg(), sign.machine_reg());
        GenRaw<x86_64::PsllqXRegImm>(sign.machine_reg(), int8_t{63});
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), sign.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), sign.machine_reg());
        GenRaw<x86_64::PcmpgtqXRegXReg>(xm.machine_reg(), xn.machine_reg());
        FpRegister ones = AllocOnesSimdReg();
        GenRaw<x86_64::PxorXRegXReg>(xm.machine_reg(), ones.machine_reg());
        res = xm;
        break;
      }
      case ScOp::kCmtst: {
        // (Vn & Vm) != 0 ? all-ones : 0. PAND, compare AND-vs-0, invert.
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), xm.machine_reg());
        FpRegister z = AllocZeroedSimdReg();
        GenRaw<x86_64::PcmpeqqXRegXReg>(xn.machine_reg(), z.machine_reg());
        // z already has a def, so self-PCMPEQD (build all-ones) is legal.
        GenRaw<x86_64::PcmpeqdXRegXReg>(z.machine_reg(), z.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), z.machine_reg());
        break;
      }
      default:
        UndefinedReturningVoid();
        return;
    }
    SetVRegScalar(args.rd, res, /*is_double=*/true);
    return;
  }

  // Scalar saturating add/sub SQADD/UQADD/SQSUB/UQSUB, widths B/H/S/D. Mirror of
  // the lite tier's D-form-and-BHS scalar saturating block: load Vn/Vm full,
  // scrub to lane 0 (keep the low (1<<size) bytes, zero the rest via PSLLDQ N +
  // PSRLDQ N) so lanes 1.. compute sat(0,0)=0, apply the per-width recipe, and
  // commit with SetVRegFull q=false (Vd[esize:]=0). The B/H/S scalar forms
  // still do not update QC.
  if (args.opcode == ScOp::kSqaddScalar || args.opcode == ScOp::kUqaddScalar ||
      args.opcode == ScOp::kSqsubScalar || args.opcode == ScOp::kUqsubScalar) {
    const bool is_add =
        (args.opcode == ScOp::kSqaddScalar || args.opcode == ScOp::kUqaddScalar);
    const bool is_unsigned =
        (args.opcode == ScOp::kUqaddScalar || args.opcode == ScOp::kUqsubScalar);
    // Host-feature gates: S unsigned needs PMAXUD/PMINUD (SSE4.1); D unsigned
    // needs PCMPGTQ (SSE4.2). B/H and S/D signed are SSE2-only.
    if (args.size == 0b10 && is_unsigned && !host_platform::kHasSSE4_1) {
      UndefinedReturningVoid();
      return;
    }
    if (args.size == 0b11 && is_unsigned && !host_platform::kHasSSE4_2) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), GetVRegOffset(args.rn));
    builder_.GenGetSimd<16>(xm.machine_reg(), GetVRegOffset(args.rm));
    // Scrub both operands to lane 0 (keep low (1<<size) bytes).
    const int8_t scrub = static_cast<int8_t>(16 - (1 << args.size));  // 15,14,12,8
    GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), scrub);
    GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), scrub);
    GenRaw<x86_64::PslldqXRegImm>(xm.machine_reg(), scrub);
    GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), scrub);
    if (args.size == 0b00) {  // B
      if (is_add && !is_unsigned)
        GenRaw<x86_64::PaddsbXRegXReg>(xn.machine_reg(), xm.machine_reg());
      else if (is_add && is_unsigned)
        GenRaw<x86_64::PaddusbXRegXReg>(xn.machine_reg(), xm.machine_reg());
      else if (!is_add && !is_unsigned)
        GenRaw<x86_64::PsubsbXRegXReg>(xn.machine_reg(), xm.machine_reg());
      else
        GenRaw<x86_64::PsubusbXRegXReg>(xn.machine_reg(), xm.machine_reg());
      SetVRegFull(args.rd, xn, /*q=*/false);
      return;
    }
    if (args.size == 0b01) {  // H
      if (is_add && !is_unsigned)
        GenRaw<x86_64::PaddswXRegXReg>(xn.machine_reg(), xm.machine_reg());
      else if (is_add && is_unsigned)
        GenRaw<x86_64::PadduswXRegXReg>(xn.machine_reg(), xm.machine_reg());
      else if (!is_add && !is_unsigned)
        GenRaw<x86_64::PsubswXRegXReg>(xn.machine_reg(), xm.machine_reg());
      else
        GenRaw<x86_64::PsubuswXRegXReg>(xn.machine_reg(), xm.machine_reg());
      SetVRegFull(args.rd, xn, /*q=*/false);
      return;
    }
    if (args.size == 0b10) {  // S (32-bit lane)
      if (is_add && !is_unsigned) {
        // SQADD 32: wrap-add + sign-bit XOR-blend saturation.
        FpRegister t_sum = AllocTempSimdReg();
        FpRegister t_ovf = AllocTempSimdReg();
        FpRegister t_sat = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_sum.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PadddXRegXReg>(t_sum.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(t_ovf.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_ovf.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(t_sat.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_sat.machine_reg(), t_sum.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(xm.machine_reg(), xm.machine_reg());  // -1
        GenRaw<x86_64::PxorXRegXReg>(t_ovf.machine_reg(), xm.machine_reg());  // ~(a^b)
        GenRaw<x86_64::PandXRegXReg>(t_ovf.machine_reg(), t_sat.machine_reg());
        GenRaw<x86_64::PsradXRegImm>(t_ovf.machine_reg(), int8_t{31});     // ovf mask
        GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{31});        // sign(a)
        GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), int8_t{1});         // 0x7FFFFFFF
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());  // sat
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_sum.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), t_ovf.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_sum.machine_reg());
      } else if (is_add && is_unsigned) {
        // UQADD 32: wrap-add + PMAXUD overflow detect.
        FpRegister t_a = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_a.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xm.machine_reg());  // sum
        GenRaw<x86_64::PmaxudXRegXReg>(t_a.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(t_a.machine_reg(), xn.machine_reg());  // -1 no ovf
        GenRaw<x86_64::PcmpeqdXRegXReg>(xm.machine_reg(), xm.machine_reg());   // -1
        GenRaw<x86_64::PxorXRegXReg>(t_a.machine_reg(), xm.machine_reg());     // -1 where ovf
        GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), t_a.machine_reg());
      } else if (!is_add && !is_unsigned) {
        // SQSUB 32: wrap-sub + sign-bit XOR-blend.
        FpRegister t_diff = AllocTempSimdReg();
        FpRegister t_ovf = AllocTempSimdReg();
        FpRegister t_sat = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_diff.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(t_diff.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(t_ovf.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_ovf.machine_reg(), xm.machine_reg());  // a^b
        GenRaw<x86_64::MovdqaXRegXReg>(t_sat.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(t_sat.machine_reg(), t_diff.machine_reg());  // a^diff
        GenRaw<x86_64::PandXRegXReg>(t_ovf.machine_reg(), t_sat.machine_reg());
        GenRaw<x86_64::PsradXRegImm>(t_ovf.machine_reg(), int8_t{31});
        GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), int8_t{31});  // sign(a)
        GenRaw<x86_64::PcmpeqdXRegXReg>(xm.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), int8_t{1});         // 0x7FFFFFFF
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());  // sat
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_diff.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), t_ovf.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), t_diff.machine_reg());
      } else {
        // UQSUB 32: (a>=b) ? a-b : 0, via PMINUD.
        FpRegister t_mask = AllocTempSimdReg();
        GenRaw<x86_64::MovdqaXRegXReg>(t_mask.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PminudXRegXReg>(t_mask.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PcmpeqdXRegXReg>(t_mask.machine_reg(), xm.machine_reg());  // -1 where a>=b
        GenRaw<x86_64::PsubdXRegXReg>(xn.machine_reg(), xm.machine_reg());
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), t_mask.machine_reg());
      }
      SetVRegFull(args.rd, xn, /*q=*/false);
      return;
    }
    // args.size == 0b11 (D, 64-bit lane). qword 1 = 0 after the scrub.
    SetVRegFull(args.rd, EmitSaturatingAddSub64(xn, xm, is_add, !is_unsigned), /*q=*/true);
    return;
  }

  // SSHL/USHL/SRSHL/URSHL scalar, D-form only (size=11; other sizes are the
  // vector encoding, decoder-rejected here). The lite tier lowers these with GPR
  // branches (>=64 -> 0, negative count -> opposite-direction shift); the heavy
  // tier is branchless single-BB, so this re-derives the same ARM semantics with
  // arithmetic sign/keep masks (SAR #63 -> 0/-1) and AND/OR/NOT blends. No CMOV.
  if (args.opcode == ScOp::kSshl || args.opcode == ScOp::kUshl ||
      args.opcode == ScOp::kSrshlScalar || args.opcode == ScOp::kUrshlScalar) {
    if (args.size != 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_signed =
        (args.opcode == ScOp::kSshl || args.opcode == ScOp::kSrshlScalar);
    const bool is_rounding =
        (args.opcode == ScOp::kSrshlScalar || args.opcode == ScOp::kUrshlScalar);
    // Load a = Vn[63:0] and the sign-extended int8 shift count.
    FpRegister xn = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), GetVRegOffset(args.rn));
    Register a = std::get<0>(Gen<x86_64::MovqRegXReg>(xn.machine_reg()));
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xm.machine_reg(), GetVRegOffset(args.rm));
    Register mraw = std::get<0>(Gen<x86_64::MovqRegXReg>(xm.machine_reg()));
    Register shx = std::get<0>(Gen<x86_64::ShlqRegImm>(mraw, int8_t{56}));
    Register sh = std::get<0>(Gen<x86_64::SarqRegImm>(shx, int8_t{56}));  // sign-ext int8
    // neg = (sh<0) ? -1 : 0 ; absh = |sh| ; keeplt64 = (absh<64) ? -1 : 0.
    Register neg = std::get<0>(Gen<x86_64::SarqRegImm>(sh, int8_t{63}));
    Register t = std::get<0>(Gen<x86_64::XorqRegReg>(sh, neg));
    Register absh = std::get<0>(Gen<x86_64::SubqRegReg>(t, neg));
    Register absm64 = std::get<0>(Gen<x86_64::SubqRegImm>(absh, int32_t{64}));
    Register keeplt64 = std::get<0>(Gen<x86_64::SarqRegImm>(absm64, int8_t{63}));
    // LEFT arm: a << (absh&63), zeroed when absh>=64.
    Register left = std::get<0>(Gen<x86_64::ShlqRegReg>(a, absh));
    left = std::get<0>(Gen<x86_64::AndqRegReg>(left, keeplt64));
    // RIGHT arm.
    Register right;
    if (!is_rounding) {
      // SSHL/USHL: plain shift; masking differs by signedness for n>=64.
      Register rmain = is_signed
          ? std::get<0>(Gen<x86_64::SarqRegReg>(a, absh))
          : std::get<0>(Gen<x86_64::ShrqRegReg>(a, absh));
      if (is_signed) {
        // n>=64 -> sign-broadcast; blend override with keeplt64.
        Register signb = std::get<0>(Gen<x86_64::SarqRegImm>(a, int8_t{63}));
        Register keep = std::get<0>(Gen<x86_64::AndqRegReg>(rmain, keeplt64));
        Register nk = std::get<0>(Gen<x86_64::NotqReg>(keeplt64));
        Register ov = std::get<0>(Gen<x86_64::AndqRegReg>(signb, nk));
        right = std::get<0>(Gen<x86_64::OrqRegReg>(keep, ov));
      } else {
        // n>=64 -> 0.
        right = std::get<0>(Gen<x86_64::AndqRegReg>(rmain, keeplt64));
      }
    } else {
      // URSHL/SRSHL: rounded right shift = (a >> n) + bit(n-1).
      Register rmain0 = is_signed
          ? std::get<0>(Gen<x86_64::SarqRegReg>(a, absh))
          : std::get<0>(Gen<x86_64::ShrqRegReg>(a, absh));
      Register rmain = std::get<0>(Gen<x86_64::AndqRegReg>(rmain0, keeplt64));  // 0 when absh>=64
      Register nm1 = std::get<0>(Gen<x86_64::SubqRegImm>(absh, int32_t{1}));    // n-1
      Register r0 = std::get<0>(Gen<x86_64::ShrqRegReg>(a, nm1));
      Register rbit = std::get<0>(Gen<x86_64::AndqRegImm>(r0, int32_t{1}));
      Register round;
      if (is_signed) {
        // SRSHL collapses n>=64 to 0 (round dropped too): keeplt64.
        round = std::get<0>(Gen<x86_64::AndqRegReg>(rbit, keeplt64));
      } else {
        // URSHL keeps bit63 at n==64: keep_round = (absh-1<64) ? -1 : 0.
        Register nm1m64 = std::get<0>(Gen<x86_64::SubqRegImm>(nm1, int32_t{64}));
        Register keepr = std::get<0>(Gen<x86_64::SarqRegImm>(nm1m64, int8_t{63}));
        round = std::get<0>(Gen<x86_64::AndqRegReg>(rbit, keepr));
      }
      right = std::get<0>(Gen<x86_64::AddqRegReg>(rmain, round));
    }
    // Direction blend: res = (right & neg) | (left & ~neg).
    Register rmask = std::get<0>(Gen<x86_64::AndqRegReg>(right, neg));
    Register nneg = std::get<0>(Gen<x86_64::NotqReg>(neg));
    Register lmask = std::get<0>(Gen<x86_64::AndqRegReg>(left, nneg));
    Register res = std::get<0>(Gen<x86_64::OrqRegReg>(rmask, lmask));
    SetVRegScalarFromGp(args.rd, res, /*is_double=*/true);
    return;
  }

  // Scalar FP three-same FABD/FMULX/FRECPS/FRSQRTS (S/D).
  if (args.opcode == ScOp::kFabd || args.opcode == ScOp::kFmulx ||
      args.opcode == ScOp::kFrecps || args.opcode == ScOp::kFrsqrts) {
    if (args.is_fp16) {
      UndefinedReturningVoid();
      return;
    }
    if ((args.opcode == ScOp::kFrecps || args.opcode == ScOp::kFrsqrts) &&
        !host_platform::kHasFMA) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_double = (args.size != 0);
    if (args.opcode == ScOp::kFrecps || args.opcode == ScOp::kFrsqrts) {
      if (args.opcode == ScOp::kFrecps) {
        DeferFpCheck(is_double ? FpCheckKind::kInputD : FpCheckKind::kInputS,
                     args.rd,
                     args.rn,
                     args.rm,
                     1);
      }
      FpRegister result = EmitFpStep(
          args.rn, args.rm, is_double, /*is_scalar=*/true, args.opcode == ScOp::kFrsqrts);
      if (args.opcode == ScOp::kFrecps) {
        // The scalar 2.0 memory load zeros the other lanes. The 231 FMA
        // preserves them and the NaN selection only changes lane zero.
        SetVRegFull(args.rd, result, true);
      } else {
        SetVRegScalar(args.rd, result, is_double);
      }
      return;
    }
    // Load Vn/Vm full into private temps; only lane 0 matters.
    FpRegister n = AllocTempSimdReg();
    FpRegister m = AllocTempSimdReg();
    builder_.GenGetSimd<16>(n.machine_reg(), GetVRegOffset(args.rn));
    builder_.GenGetSimd<16>(m.machine_reg(), GetVRegOffset(args.rm));

    if (args.opcode == ScOp::kFabd) {
      // |a - b|: SUBSS/SUBSD then AND with the non-sign mask.
      if (is_double)
        GenRaw<x86_64::SubsdXRegXReg>(n.machine_reg(), m.machine_reg());
      else
        GenRaw<x86_64::SubssXRegXReg>(n.machine_reg(), m.machine_reg());
      FpRegister mask = AllocTempSimdReg();
      if (is_double)
        GenRaw<x86_64::MovqXRegReg>(mask.machine_reg(), GetImm(uint64_t{0x7fff'ffff'ffff'ffff}));
      else
        GenRaw<x86_64::MovdXRegReg>(mask.machine_reg(), GetImm(uint64_t{0x7fff'ffff}));
      GenRaw<x86_64::PandXRegXReg>(n.machine_reg(), mask.machine_reg());
      SetVRegScalar(args.rd, n, is_double);
      return;
    }

    if (args.opcode == ScOp::kFmulx) {
      // FMUL, with (0*inf) lanes replaced by +-2.0 (sign = sign(a)^sign(b)).
      FpRegister mul = AllocTempSimdReg();
      FpRegister mul_unord = AllocTempSimdReg();
      FpRegister input_unord = AllocTempSimdReg();
      FpRegister two = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(mul.machine_reg(), n.machine_reg());
      if (is_double)
        GenRaw<x86_64::MulsdXRegXReg>(mul.machine_reg(), m.machine_reg());
      else
        GenRaw<x86_64::MulssXRegXReg>(mul.machine_reg(), m.machine_reg());
      GenRaw<x86_64::MovdqaXRegXReg>(mul_unord.machine_reg(), mul.machine_reg());
      if (is_double)
        GenRaw<x86_64::CmpunordpdXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
      else
        GenRaw<x86_64::CmpunordpsXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
      GenRaw<x86_64::MovdqaXRegXReg>(input_unord.machine_reg(), n.machine_reg());
      if (is_double)
        GenRaw<x86_64::CmpunordpdXRegXReg>(input_unord.machine_reg(), m.machine_reg());
      else
        GenRaw<x86_64::CmpunordpsXRegXReg>(input_unord.machine_reg(), m.machine_reg());
      // special = (NOT input_unord) AND mul_unord  (PANDN dst = ~dst & src).
      GenRaw<x86_64::PandnXRegXReg>(input_unord.machine_reg(), mul_unord.machine_reg());
      // two_signed = (a ^ b) & signmask | bits(+-2.0).  (n is free after mul.)
      GenRaw<x86_64::PxorXRegXReg>(n.machine_reg(), m.machine_reg());
      GenRaw<x86_64::PcmpeqdXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());  // -1
      if (is_double)
        GenRaw<x86_64::PsllqXRegImm>(mul_unord.machine_reg(), int8_t{63});
      else
        GenRaw<x86_64::PslldXRegImm>(mul_unord.machine_reg(), int8_t{31});
      GenRaw<x86_64::PandXRegXReg>(n.machine_reg(), mul_unord.machine_reg());
      if (is_double)
        GenRaw<x86_64::MovqXRegReg>(two.machine_reg(), GetImm(uint64_t{0x4000000000000000ULL}));
      else
        GenRaw<x86_64::MovdXRegReg>(two.machine_reg(), GetImm(uint64_t{0x40000000ULL}));
      GenRaw<x86_64::PorXRegXReg>(n.machine_reg(), two.machine_reg());
      // result = (mul & ~special) | (two & special).
      GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), n.machine_reg());
      GenRaw<x86_64::PandXRegXReg>(m.machine_reg(), input_unord.machine_reg());
      GenRaw<x86_64::PandnXRegXReg>(input_unord.machine_reg(), mul.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(input_unord.machine_reg(), m.machine_reg());
      SetVRegScalar(args.rd, input_unord, is_double);
      return;
    }

  }

  // SQRDMLAH/SQRDMLSH scalar. Keep the full signed product, including
  // INT32_MIN squared. Negate before rounding for the subtract form.
  if (args.opcode == ScOp::kSqrdmlahScalar || args.opcode == ScOp::kSqrdmlshScalar) {
    const bool half = args.size == 1;
    const int8_t shift = half ? 15 : 31;
    auto lane = [&](uint8_t reg) {
      FpRegister x = GetVRegScalar(reg, /*is_double=*/false);
      Register v = std::get<0>(Gen<x86_64::MovdRegXReg>(x.machine_reg()));
      return half ? std::get<0>(Gen<x86_64::MovsxwqRegReg>(v))
                  : std::get<0>(Gen<x86_64::MovsxlqRegReg>(v));
    };
    Register prod = std::get<0>(Gen<x86_64::ImulqRegReg>(lane(args.rn), lane(args.rm)));
    if (args.opcode == ScOp::kSqrdmlshScalar) {
      prod = std::get<0>(Gen<x86_64::SubqRegReg>(GetImm(0), prod));
    }
    prod = std::get<0>(GenInPlace<x86_64::AddqRegImm>(prod, int32_t{1} << (shift - 1)));
    prod = std::get<0>(GenInPlace<x86_64::SarqRegImm>(prod, shift));
    Register sum = std::get<0>(GenInPlace<x86_64::AddqRegReg>(prod, lane(args.rd)));

    // The sum needs at most one extra bit. Its top two bits differ exactly
    // when the result must saturate, including negative overflow.
    Register sign = std::get<0>(GenInPlace<x86_64::SarqRegImm>(Copy(sum), int8_t{63}));
    Register ov = std::get<0>(GenInPlace<x86_64::SarqRegImm>(Copy(sum), shift));
    ov = std::get<0>(GenInPlace<x86_64::XorqRegReg>(ov, sign));
    Register bound = std::get<0>(GenInPlace<x86_64::XorqRegReg>(
        sign, GetImm(half ? INT16_MAX : INT32_MAX)));
    Register flags = std::get<0>(Gen<x86_64::TestqRegReg>(ov, ov));
    GenRaw<x86_64::CmovqRegReg>(x86_64::Assembler::Condition::kNotZero, sum, bound, flags);
    EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::ShllRegImm>(ov, int8_t{27})));
    if (half) {
      sum = std::get<0>(GenInPlace<x86_64::AndlRegImm>(sum, int32_t{0xffff}));
    }
    SetVRegScalarFromGp(args.rd, sum, /*is_double=*/false);
    return;
  }

  if (args.opcode != Decoder::AdvSimdScalarThreeSameOpcode::kSqdmulhScalar &&
      args.opcode != Decoder::AdvSimdScalarThreeSameOpcode::kSqrdmulhScalar) {
    UndefinedReturningVoid();
    return;
  }
  if (args.size != 0b01 && args.size != 0b10) {
    UndefinedReturningVoid();
    return;
  }
  const bool is_round =
      (args.opcode == Decoder::AdvSimdScalarThreeSameOpcode::kSqrdmulhScalar);
  const int32_t vn_off =
      GetVRegOffset(args.rn);
  const int32_t vm_off =
      GetVRegOffset(args.rm);
  if (args.size == 0b01) {
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    // Scrub to lane 0: keep the low 16 bits, zero bytes [15:2].
    GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{14});
    GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{14});
    GenRaw<x86_64::PslldqXRegImm>(xm.machine_reg(), int8_t{14});
    GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{14});
    if (is_round) {
      if (!host_platform::kHasSSSE3) {
        UndefinedReturningVoid();
        return;
      }
      FpRegister xn_corner = AllocTempSimdReg();
      FpRegister xm_corner = AllocTempSimdReg();
      FpRegister x_min = AllocZeroedSimdReg();  // pre-defined: self-Pcmpeqw idiom
      GenRaw<x86_64::MovdqaXRegXReg>(xn_corner.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::MovdqaXRegXReg>(xm_corner.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PcmpeqwXRegXReg>(x_min.machine_reg(), x_min.machine_reg());
      GenRaw<x86_64::PsllwXRegImm>(x_min.machine_reg(), int8_t{15});  // INT16_MIN
      GenRaw<x86_64::PmulhrswXRegXReg>(xn.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PcmpeqwXRegXReg>(xn_corner.machine_reg(), x_min.machine_reg());
      GenRaw<x86_64::PcmpeqwXRegXReg>(xm_corner.machine_reg(), x_min.machine_reg());
      GenRaw<x86_64::PandXRegXReg>(xn_corner.machine_reg(), xm_corner.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xn_corner.machine_reg());
      SetVRegFull(args.rd, xn, /*q=*/false);
      return;
    }
    // SQDMULH .H via PMULHW + PMULLW combine + corner fixup (SSE2).
    FpRegister xn_lo = AllocTempSimdReg();
    FpRegister xn_corner = AllocTempSimdReg();
    FpRegister xm_corner = AllocTempSimdReg();
    FpRegister x_min = AllocZeroedSimdReg();  // pre-defined: self-Pcmpeqw idiom
    GenRaw<x86_64::MovdqaXRegXReg>(xn_corner.machine_reg(), xn.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(xm_corner.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(xn_lo.machine_reg(), xn.machine_reg());
    GenRaw<x86_64::PmullwXRegXReg>(xn_lo.machine_reg(), xm.machine_reg());  // low16(a*b)
    GenRaw<x86_64::PmulhwXRegXReg>(xn.machine_reg(), xm.machine_reg());     // high16(a*b)
    GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), int8_t{1});              // high<<1
    GenRaw<x86_64::PsrlwXRegImm>(xn_lo.machine_reg(), int8_t{15});          // low top bit
    GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), xn_lo.machine_reg());     // high16(2*a*b)
    GenRaw<x86_64::PcmpeqwXRegXReg>(x_min.machine_reg(), x_min.machine_reg());
    GenRaw<x86_64::PsllwXRegImm>(x_min.machine_reg(), int8_t{15});  // INT16_MIN
    GenRaw<x86_64::PcmpeqwXRegXReg>(xn_corner.machine_reg(), x_min.machine_reg());
    GenRaw<x86_64::PcmpeqwXRegXReg>(xm_corner.machine_reg(), x_min.machine_reg());
    GenRaw<x86_64::PandXRegXReg>(xn_corner.machine_reg(), xm_corner.machine_reg());
    GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xn_corner.machine_reg());
    SetVRegFull(args.rd, xn, /*q=*/false);
    return;
  }
  // size == 0b10 (S form): PMULDQ widen (SSE4.1) + PSLLQ double + optional
  // round + corner fixup; PSHUFD 0xDD lifts each product's upper 32 bits.
  if (!host_platform::kHasSSE4_1) {
    UndefinedReturningVoid();
    return;
  }
  FpRegister xn = AllocTempSimdReg();
  FpRegister xm = AllocTempSimdReg();
  FpRegister x_const = AllocZeroedSimdReg();  // pre-defined: self-Pcmpeqd idiom
  FpRegister corner = AllocTempSimdReg();
  FpRegister xp_lo = AllocTempSimdReg();
  FpRegister xp_hi = AllocTempSimdReg();
  FpRegister xm_hi = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
  builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
  // Scrub to lane 0: keep the low 32 bits, zero bytes [15:4].
  GenRaw<x86_64::PslldqXRegImm>(xn.machine_reg(), int8_t{12});
  GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{12});
  GenRaw<x86_64::PslldqXRegImm>(xm.machine_reg(), int8_t{12});
  GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{12});
  // x_const = INT32_MIN broadcast across 4 dwords.
  GenRaw<x86_64::PcmpeqdXRegXReg>(x_const.machine_reg(), x_const.machine_reg());
  GenRaw<x86_64::PslldXRegImm>(x_const.machine_reg(), int8_t{31});
  // Corner: lane 0 where Vn.s[0] == INT32_MIN AND Vm.s[0] == INT32_MIN.
  GenRaw<x86_64::MovdqaXRegXReg>(corner.machine_reg(), xn.machine_reg());
  GenRaw<x86_64::PcmpeqdXRegXReg>(corner.machine_reg(), x_const.machine_reg());
  GenRaw<x86_64::MovdqaXRegXReg>(xp_lo.machine_reg(), xm.machine_reg());
  GenRaw<x86_64::PcmpeqdXRegXReg>(xp_lo.machine_reg(), x_const.machine_reg());
  GenRaw<x86_64::PandXRegXReg>(corner.machine_reg(), xp_lo.machine_reg());
  // Two PMULDQs reconstruct the signed 32x32 -> 64 products (even lanes in
  // xp_lo, odd lanes in xp_hi).
  GenRaw<x86_64::MovdqaXRegXReg>(xp_lo.machine_reg(), xn.machine_reg());
  GenRaw<x86_64::PmuldqXRegXReg>(xp_lo.machine_reg(), xm.machine_reg());
  GenRaw<x86_64::MovdqaXRegXReg>(xp_hi.machine_reg(), xn.machine_reg());
  GenRaw<x86_64::PsrlqXRegImm>(xp_hi.machine_reg(), int8_t{32});
  GenRaw<x86_64::MovdqaXRegXReg>(xm_hi.machine_reg(), xm.machine_reg());
  GenRaw<x86_64::PsrlqXRegImm>(xm_hi.machine_reg(), int8_t{32});
  GenRaw<x86_64::PmuldqXRegXReg>(xp_hi.machine_reg(), xm_hi.machine_reg());
  // Double each 64-bit signed product.
  GenRaw<x86_64::PsllqXRegImm>(xp_lo.machine_reg(), int8_t{1});
  GenRaw<x86_64::PsllqXRegImm>(xp_hi.machine_reg(), int8_t{1});
  if (is_round) {
    // SQRDMULH: add rounding constant 2^31 = 0x80000000 per qword.
    GenRaw<x86_64::PcmpeqdXRegXReg>(x_const.machine_reg(), x_const.machine_reg());
    GenRaw<x86_64::PsllqXRegImm>(x_const.machine_reg(), int8_t{63});
    GenRaw<x86_64::PsrlqXRegImm>(x_const.machine_reg(), int8_t{32});
    GenRaw<x86_64::PaddqXRegXReg>(xp_lo.machine_reg(), x_const.machine_reg());
    GenRaw<x86_64::PaddqXRegXReg>(xp_hi.machine_reg(), x_const.machine_reg());
  }
  // Extract the upper 32 bits of each 64-bit lane and interleave.
  GenRaw<x86_64::PshufdXRegXRegImm>(
      xp_lo.machine_reg(), xp_lo.machine_reg(), static_cast<int8_t>(0xDD));
  GenRaw<x86_64::PshufdXRegXRegImm>(
      xp_hi.machine_reg(), xp_hi.machine_reg(), static_cast<int8_t>(0xDD));
  GenRaw<x86_64::PunpckldqXRegXReg>(xp_lo.machine_reg(), xp_hi.machine_reg());
  // Apply corner mask: INT32_MIN ^ 0xFFFFFFFF = INT32_MAX.
  GenRaw<x86_64::PxorXRegXReg>(xp_lo.machine_reg(), corner.machine_reg());
  SetVRegFull(args.rd, xp_lo, /*q=*/false);
}

HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitFpPairwiseMinMaxF32Packed(
    FpRegister xa, FpRegister xb, bool is_max, bool is_nm) {
  auto gen_min = [&](FpRegister d, FpRegister s) {
    GenRaw<x86_64::MinpsXRegXReg>(d.machine_reg(), s.machine_reg());
  };
  auto gen_max = [&](FpRegister d, FpRegister s) {
    GenRaw<x86_64::MaxpsXRegXReg>(d.machine_reg(), s.machine_reg());
  };
  auto gen_cmpeq0 = [&](FpRegister d, FpRegister z) {
    GenRaw<x86_64::CmpeqpsXRegXReg>(d.machine_reg(), z.machine_reg());
  };
  auto gen_cmpunord = [&](FpRegister d, FpRegister s) {
    GenRaw<x86_64::CmpunordpsXRegXReg>(d.machine_reg(), s.machine_reg());
  };
  // Corrective value for the +-0 tie: AND(a,b) for max, OR(a,b) for min.
  FpRegister corr = AllocTempSimdReg();
  GenRaw<x86_64::MovdqaXRegXReg>(corr.machine_reg(), xa.machine_reg());
  if (is_max)
    GenRaw<x86_64::PandXRegXReg>(corr.machine_reg(), xb.machine_reg());
  else
    GenRaw<x86_64::PorXRegXReg>(corr.machine_reg(), xb.machine_reg());
  // "both zero" mask (IEEE -0 == +0, so this catches both sign forms).
  FpRegister zero = AllocZeroedSimdReg();
  FpRegister eqa = AllocTempSimdReg();
  FpRegister eqb = AllocTempSimdReg();
  GenRaw<x86_64::MovdqaXRegXReg>(eqa.machine_reg(), xa.machine_reg());
  gen_cmpeq0(eqa, zero);
  GenRaw<x86_64::MovdqaXRegXReg>(eqb.machine_reg(), xb.machine_reg());
  gen_cmpeq0(eqb, zero);
  GenRaw<x86_64::PandXRegXReg>(eqa.machine_reg(), eqb.machine_reg());
  if (!is_nm) {
    // NaN-propagating: tmp = b; (Max|Min)(tmp,a); (Max|Min)(a,b); POR(a,tmp).
    FpRegister tmp = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(tmp.machine_reg(), xb.machine_reg());
    if (is_max) { gen_max(tmp, xa); gen_max(xa, xb); }
    else        { gen_min(tmp, xa); gen_min(xa, xb); }
    GenRaw<x86_64::PorXRegXReg>(xa.machine_reg(), tmp.machine_reg());
  } else {
    // NaN-suppressing: substitute each NaN lane with the other operand, then Max|Min.
    FpRegister ma = AllocTempSimdReg();
    FpRegister mb = AllocTempSimdReg();
    FpRegister sa = AllocTempSimdReg();
    FpRegister sb = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(ma.machine_reg(), xa.machine_reg());
    gen_cmpunord(ma, ma);
    GenRaw<x86_64::MovdqaXRegXReg>(mb.machine_reg(), xb.machine_reg());
    gen_cmpunord(mb, mb);
    GenRaw<x86_64::MovdqaXRegXReg>(sa.machine_reg(), ma.machine_reg());
    GenRaw<x86_64::PandXRegXReg>(sa.machine_reg(), xb.machine_reg());  // ma & b
    GenRaw<x86_64::MovdqaXRegXReg>(sb.machine_reg(), mb.machine_reg());
    GenRaw<x86_64::PandXRegXReg>(sb.machine_reg(), xa.machine_reg());   // mb & a
    GenRaw<x86_64::PandnXRegXReg>(ma.machine_reg(), xa.machine_reg());  // ~ma & a
    GenRaw<x86_64::PandnXRegXReg>(mb.machine_reg(), xb.machine_reg());  // ~mb & b
    GenRaw<x86_64::PorXRegXReg>(ma.machine_reg(), sa.machine_reg());    // a'
    GenRaw<x86_64::PorXRegXReg>(mb.machine_reg(), sb.machine_reg());    // b'
    if (is_max) gen_max(ma, mb); else gen_min(ma, mb);
    GenRaw<x86_64::MovdqaXRegXReg>(xa.machine_reg(), ma.machine_reg());
  }
  // +-0 blend: corr = (eqa & corr) | (~eqa & xa).
  GenRaw<x86_64::PandXRegXReg>(corr.machine_reg(), eqa.machine_reg());
  GenRaw<x86_64::PandnXRegXReg>(eqa.machine_reg(), xa.machine_reg());
  GenRaw<x86_64::PorXRegXReg>(corr.machine_reg(), eqa.machine_reg());
  return corr;
}

void HeavyOptimizerFrontend::AdvSimdScalarPairwise(const Decoder::AdvSimdScalarPairwiseArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::AdvSimdScalarPairwiseOpcode;
  // FP16 scalar pairwise min/max. HalfBinary handles FADDP H.
  if (args.is_fp16) {
    if (!host_platform::kHasF16C) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_max = (args.opcode == Op::kFmaxpScalar || args.opcode == Op::kFmaxnmpScalar);
    const bool is_min = (args.opcode == Op::kFminpScalar || args.opcode == Op::kFminnmpScalar);
    const bool is_nm = (args.opcode == Op::kFmaxnmpScalar || args.opcode == Op::kFminnmpScalar);
    if (!is_max && !is_min) {
      UndefinedReturningVoid();
      return;
    }
    // Widen Vn.h[0] -> xa lane 0, Vn.h[1] -> xb lane 0 (upper lanes +0.0).
    FpRegister lo = no_fp_register, hi = no_fp_register;
    EmitWidenHalfVec(GetVRegOffset(args.rn), /*q=*/false, &lo, &hi);  // lo = [h0,h1,h2,h3]
    FpRegister xa = AllocZeroedSimdReg();
    GenRaw<x86_64::MovssXRegXReg>(xa.machine_reg(), lo.machine_reg());  // [h0,+0,+0,+0]
    FpRegister t = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(t.machine_reg(), lo.machine_reg());
    GenRaw<x86_64::PshufdXRegXRegImm>(t.machine_reg(), t.machine_reg(), int8_t{0x01});
    FpRegister xb = AllocZeroedSimdReg();
    GenRaw<x86_64::MovssXRegXReg>(xb.machine_reg(), t.machine_reg());  // [h1,+0,+0,+0]
    FpRegister result = EmitFpPairwiseMinMaxF32Packed(xa, xb, is_max, is_nm);
    EmitNarrowF32ToHalfAndStore(args.rd, result);
    return;
  }
  const bool is_addp = (args.opcode == Op::kAddp);
  const bool is_faddp = (args.opcode == Op::kFaddpScalar);
  const bool is_fmax_family =
      (args.opcode == Op::kFmaxpScalar || args.opcode == Op::kFmaxnmpScalar);
  const bool is_fmin_family =
      (args.opcode == Op::kFminpScalar || args.opcode == Op::kFminnmpScalar);
  if (!is_addp && !is_faddp && !is_fmax_family && !is_fmin_family) {
    UndefinedReturningVoid();
    return;
  }
  // ADDP is D-form (64-bit); the FP forms pick S (size bit0=0) / D (bit0=1).
  const bool is_double = is_addp || ((args.size & 1) != 0);
  FpRegister xa = AllocTempSimdReg();
  FpRegister xb = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xa.machine_reg(), GetVRegOffset(args.rn));
  // xb = Vn lane 1 brought into lane 0. D/ADDP: qword1 via PSHUFD 0xEE; S:
  // dword1 via PSHUFD 0x01. Only lane 0 of xa/xb is consumed; upper-lane
  // garbage is discarded by SetVRegScalar.
  GenRaw<x86_64::PshufdXRegXRegImm>(
      xb.machine_reg(), xa.machine_reg(), is_double ? static_cast<int8_t>(0xEEu) : int8_t{0x01});

  FpRegister result = xa;
  if (is_addp) {
    GenRaw<x86_64::PaddqXRegXReg>(xa.machine_reg(), xb.machine_reg());
  } else if (is_faddp) {
    // Only the low add is part of this instruction. A packed add could
    // also raise exceptions for sNaNs in unused S lanes or for D[1]+D[1].
    if (is_double) {
      GenRaw<x86_64::AddsdXRegXReg>(xa.machine_reg(), xb.machine_reg());
    } else {
      GenRaw<x86_64::AddssXRegXReg>(xa.machine_reg(), xb.machine_reg());
    }
  } else {
    // FMAXP/FMINP/FMAXNMP/FMINNMP scalar, on lane 0.
    EmitScalarNaNGuard(xa, xb, is_double);
    result = EmitNaNFreeFpMinMax(xa, xb, is_fmax_family, is_double, /*is_scalar=*/true);
  }
  SetVRegScalar(args.rd, result, is_double);
}

// AdvSIMD shift-by-immediate (vector and scalar).  Mirrors the high-value
// subset of lite_translator.h::AdvSimdShiftByImm into the optimizing tier so
// NEON widening/shift loops (calculate_gnu_hash_neon and every SIMD widening
// expansion) stop bailing the heavy region wholesale to lite.  Covered here:
//   * USHLL / SSHLL (incl. UXTL/SXTL == #0) — 8B->8H / 4H->4S / 2S->2D
//     widening, both Q halves (long2 reads Vn[127:64]).
//   * SHL / USHR / SSHR at H/S/D lanes (esize 16/32/64).
//   * SSRA / USRA (shift-accumulate) at H/S/D lanes (USRA all three; SSRA
//     esize 16/32 only — SSRA .2D needs PSRAQ and bails).
//   * SLI / SRI (shift-and-insert) at H/S/D lanes (all three; PSLL/PSRL mask
//     round trip + shifted Vn + POR).
//   * SRSHR / URSHR / SRSRA / URSRA (rounding right shift + accumulate) at
//     H/S/D lanes (URSHR/URSRA all three; SRSHR/SRSRA esize 16/32 only —
//     signed .2D needs PSRAQ and bails). Round bit via a PSRL/PSLL/PSRL
//     bit-bracket, PADD, then (accumulate) PADD into Vd.
//   * SQSHL / UQSHL / SQSHLU (saturating shift left) at vector H/S lanes
//     (all three; UQSHL/SQSHLU also .2D via PSLLQ/PSRLQ/PCMPEQQ; SQSHL .2D
//     needs PSRAQ recovery and bails). Shift-left, recover via the inverse
//     shift, PCMPEQ-vs-source for a per-lane no-overflow mask, blend the
//     shifted value with the per-lane saturation limit.
// The byte-lane (.8B/.16B) SHL/USHR/SSHR/SSRA/USRA/SLI/SRI and rounding
// SRSHR/URSHR/SRSRA/URSRA forms are all lowered here (via the PMOVSX/PMOVZX-
// widen + word-shift + PACK recipe, and PSLLW/PSRLW + per-byte mask for
// SLI/SRI).  Everything else — byte-lane SATURATING shifts (SQSHL/UQSHL/
// SQSHLU), the signed .2D forms (SSHR/SSRA/SRSHR/SRSRA/SQSHL .2D, which need
// PSRAQ), scalar saturating B/H/S/D, and narrow / fixed-point conversions —
// calls Undefined() which sets success_=false and bails the region to lite
// (the lite tier already lowers those correctly; a heavy bail is
// correct-but-slow, acceptable for the rarer shift variants).
void HeavyOptimizerFrontend::AdvSimdShiftByImm(const Decoder::AdvSimdShiftImmArgs& args) {
  if (!success()) {
    return;
  }
  const uint8_t immh = args.immh;
  if (immh == 0) {
    UndefinedReturningVoid();
    return;
  }
  const int32_t vn_off =
      GetVRegOffset(args.rn);
  const uint16_t immh_immb = static_cast<uint16_t>((immh << 3) | args.immb);

  switch (args.opcode) {
    case Decoder::AdvSimdShiftImmOpcode::kUshll:
    case Decoder::AdvSimdShiftImmOpcode::kSshll: {
      // USHLL/SSHLL Vd.<wide>, Vn.<narrow>, #shift.  esize = 8 <<
      // highest-set-bit(immh); Q=1 ("long2") widens the upper 64 of Vn.
      // Left-shift is bit-identical signed/unsigned, so PSLL{W,D,Q} is
      // shared after the signed/unsigned widen.  Result is always a full
      // 128-bit register (SetVRegFull q=true).
      if (immh & 0b1000) {  // RESERVED for shift-left-long.
        UndefinedReturningVoid();
        return;
      }
      const bool is_signed =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSshll);
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      const uint8_t size = (immh & 4) ? 2 : (immh & 2) ? 1 : 0;
      WidenIntegerLanes({xn}, size, args.q, is_signed);
      const int8_t shift = static_cast<int8_t>(immh_immb - (8 << size));
      if (shift != 0) {
        switch (size) {
          case 0:
            GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), shift);
            break;
          case 1:
            GenRaw<x86_64::PslldXRegImm>(xn.machine_reg(), shift);
            break;
          case 2:
            GenRaw<x86_64::PsllqXRegImm>(xn.machine_reg(), shift);
            break;
        }
      }
      SetVRegFull(args.rd, xn, /*q=*/true);
      return;
    }
    // SCVTF / UCVTF / FCVTZS / FCVTZU (fixed-point) of S lanes: a plain conversion
    // of the value scaled by a power of two, which is exact. D lanes bail.
    case Decoder::AdvSimdShiftImmOpcode::kScvtfFixed:
    case Decoder::AdvSimdShiftImmOpcode::kUcvtfFixed:
    case Decoder::AdvSimdShiftImmOpcode::kFcvtzsFixed:
    case Decoder::AdvSimdShiftImmOpcode::kFcvtzuFixed: {
      if ((immh & 0b1100) != 0b0100) {
        UndefinedReturningVoid();
        return;
      }
      using Op = Decoder::AdvSimdShiftImmOpcode;
      const uint32_t fbits = 64 - immh_immb;
      if (args.opcode == Op::kFcvtzsFixed || args.opcode == Op::kFcvtzuFixed) {
        const int lanes = args.scalar ? 1 : (args.q ? 4 : 2);
        DeferLaneConversion(args.rd, args.rn, lanes,
                            args.opcode == Op::kFcvtzuFixed, FcvtRound::kZero, fbits);
        return;
      }
      FpRegister x;
      if (args.scalar) {
        x = AllocTempSimdReg();
        EmitScalarToSimd(x, GetVRegScalar(args.rn, /*is_double=*/false), /*is_double=*/false);
      } else {
        x = GetVRegVector(args.rn, args.q);
      }
      FpRegister result;
      if (args.opcode == Op::kUcvtfFixed) {
        result = EmitUcvtfLanes(x);
      } else {
        result = AllocTempSimdReg();
        GenRaw<x86_64::Cvtdq2psXRegXReg>(result.machine_reg(), x.machine_reg());
      }
      GenRaw<x86_64::MulpsXRegXReg>(result.machine_reg(),
                                    EmitSplat32((127 - fbits) << 23).machine_reg());
      SetVRegFull(args.rd, result, /*q=*/true);
      return;
    }
    case Decoder::AdvSimdShiftImmOpcode::kShl:
    case Decoder::AdvSimdShiftImmOpcode::kUshr:
    case Decoder::AdvSimdShiftImmOpcode::kSshr: {
      // esize from immh: bit3->64, bit2->32, bit1->16, bit0->8 (byte, no
      // x86 packed shift). SHL byte JITs here via PSLLW + per-byte AND
      // mask; SSHR/USHR byte still bail to lite (PMOVSX/PACKSS widen).
      if (immh == 0b0001) {  // byte lane
        if (args.opcode == Decoder::AdvSimdShiftImmOpcode::kShl) {
          // Byte SHL by n (n = immh:immb - 8, range 0..7). x86 has no
          // packed byte shift, so shift the 16-bit words left by n
          // (PSLLW), then AND each byte with (0xFF << n) & 0xFF to drop
          // the bits that spilled across the byte boundary from the
          // neighbouring low byte. Mirrors the lite byte-SHL lowering.
          const uint8_t n = static_cast<uint8_t>(immh_immb - 8);
          FpRegister xn = AllocTempSimdReg();
          builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
          GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), static_cast<int8_t>(n));
          const uint8_t mbyte = static_cast<uint8_t>((0xFFu << n) & 0xFFu);
          const uint64_t mword = 0x0101010101010101ULL * mbyte;
          FpRegister mask = AllocTempSimdReg();
          Register gm = std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(mword)));
          GenRaw<x86_64::MovqXRegReg>(mask.machine_reg(), gm);
          // Broadcast the low 64-bit mask to the high 64 bits.
          GenRaw<x86_64::PshufdXRegXRegImm>(mask.machine_reg(), mask.machine_reg(), int8_t{0x44});
          GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), mask.machine_reg());
          SetVRegFull(args.rd, xn, args.q);
          return;
        }
        // SSHR/USHR byte lane: SSE has no packed byte shift. Widen each
        // 64-bit half of Vn to 16-bit words (PMOVSXBW sign-extend for
        // SSHR, PMOVZXBW zero-extend for USHR), shift the words
        // (PSRAW/PSRLW), then narrow back to bytes (PACKSSWB/PACKUSWB).
        // byte_cnt = 2*8 - immh:immb in [1, 8]; at cnt==8 PSRAW on a
        // sign-extended byte yields byte-wide sign-fill and PSRLW yields
        // 0, matching ARM SSHR/USHR at shift==esize. Mirrors the lite
        // byte-form lowering (lite_translator.h::AdvSimdShiftByImm). The
        // PACK of both halves places low-lane bytes in Vd[63:0] and
        // high-lane bytes in Vd[127:64] for .16B; for .8B (q=0)
        // SetVRegFull zeroes Vd[127:64]. Scalar byte SSHR/USHR is not
        // ARM-encoded (scalar forms exist only at D) -> bail to lite.
        if (args.scalar) {
          UndefinedReturningVoid();
          return;
        }
        const bool is_signed_byte =
            (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSshr);
        const int8_t byte_cnt = static_cast<int8_t>(16 - immh_immb);
        FpRegister xn = AllocTempSimdReg();
        FpRegister xn_hi = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        GenRaw<x86_64::MovdqaXRegXReg>(xn_hi.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsrldqXRegImm>(xn_hi.machine_reg(), int8_t{8});
        if (is_signed_byte) {
          GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovsxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
          GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), byte_cnt);
          GenRaw<x86_64::PsrawXRegImm>(xn_hi.machine_reg(), byte_cnt);
          GenRaw<x86_64::PacksswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
        } else {
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), byte_cnt);
          GenRaw<x86_64::PsrlwXRegImm>(xn_hi.machine_reg(), byte_cnt);
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
        }
        SetVRegFull(args.rd, xn, args.q);
        return;
      }
      uint8_t esize_bits;
      if (immh & 0b1000) {
        esize_bits = 64;
      } else if (immh & 0b0100) {
        esize_bits = 32;
      } else {  // immh & 0b0010
        esize_bits = 16;
      }
      const bool is_left =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kShl);
      // SHL count = immh:immb - esize (0..esize-1); USHR/SSHR count =
      // 2*esize - immh:immb (1..esize).  PSLL/PSRL/PSRA saturate to
      // 0/sign-fill at count>=esize, matching ARM at the boundary.
      const uint8_t shift_count =
          is_left ? static_cast<uint8_t>(immh_immb - esize_bits)
                  : static_cast<uint8_t>(2 * esize_bits - immh_immb);
      const bool is_arith =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSshr);
      // SSHR .2D / scalar-D has no packed 64-bit arithmetic shift below
      // AVX-512 (PSRAQ). Emulate with the sign mask: sign = (0 > Vn) via
      // PCMPGTQ (SSE4.2), result = PSRLQ(Vn, n) | PSLLQ(sign, 64-n); at
      // n==64 the result is the sign mask itself (ARM's spec'd sign-fill).
      if (is_arith && esize_bits == 64) {
        if (!host_platform::kHasSSE4_2) {
          UndefinedReturningVoid();
          return;
        }
        FpRegister xv = AllocTempSimdReg();
        FpRegister sign = AllocZeroedSimdReg();
        builder_.GenGetSimd<16>(xv.machine_reg(), vn_off);
        GenRaw<x86_64::PcmpgtqXRegXReg>(sign.machine_reg(), xv.machine_reg());
        if (shift_count == 64) {
          SetVRegFull(args.rd, sign, args.q);
          return;
        }
        GenRaw<x86_64::PsrlqXRegImm>(xv.machine_reg(), static_cast<int8_t>(shift_count));
        GenRaw<x86_64::PsllqXRegImm>(sign.machine_reg(), static_cast<int8_t>(64 - shift_count));
        GenRaw<x86_64::PorXRegXReg>(xv.machine_reg(), sign.machine_reg());
        SetVRegFull(args.rd, xv, args.q);
        return;
      }
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      const int8_t cnt = static_cast<int8_t>(shift_count);
      if (is_left) {
        if (esize_bits == 16) {
          GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), cnt);
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PslldXRegImm>(xn.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsllqXRegImm>(xn.machine_reg(), cnt);
        }
      } else if (is_arith) {  // SSHR, esize 16 or 32
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), cnt);
        }
      } else {  // USHR
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), cnt);
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsrlqXRegImm>(xn.machine_reg(), cnt);
        }
      }
      // Q=0 (incl. scalar) forms zero Vd[127:64] via SetVRegFull.
      SetVRegFull(args.rd, xn, args.q);
      return;
    }
    case Decoder::AdvSimdShiftImmOpcode::kSsra:
    case Decoder::AdvSimdShiftImmOpcode::kUsra: {
      // Shift-accumulate: Vd<i> += (Vn<i> >>{arith,logical} shift) per lane.
      // Mirrors lite_translator.h::AdvSimdShiftByImm SSRA/USRA (H/S/D lanes):
      // shift the source, then PADD the packed result into Vd's current value.
      // Byte lane needs PMOVSX/PMOVZX widening + PACK (no x86 packed byte
      // shift); SSRA .2D needs PSRAQ (AVX-512F-VL). Both bail to lite, which
      // ships a widening / GPR fallback (correct-but-slow).
      if (immh == 0b0001) {  // byte lane
        // Byte SSRA/USRA (.16B/.8B): no packed byte shift on x86. Widen each
        // 64-bit half of Vn to 16-bit words (PMOVSXBW for the arith SSRA,
        // PMOVZXBW for the logical USRA), shift the words (PSRAW/PSRLW), narrow
        // back to bytes (PACKSSWB/PACKUSWB — the arith-shifted bytes stay in
        // int8 range so no saturation), then PADDB the shifted bytes into Vd
        // (native mod-256 wrap). Mirror of lite byte SSRA/USRA. cnt = 16 -
        // immh:immb in [1, 8]; at cnt==8 PSRAW sign-fills / PSRLW zeroes the
        // widened byte, matching ARM at shift==esize. Scalar B is not
        // ARM-encoded; bail defensively.
        if (args.scalar) {
          UndefinedReturningVoid();
          return;
        }
        const bool is_arith_byte =
            (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSsra);
        const int8_t byte_cnt = static_cast<int8_t>(16 - immh_immb);  // [1, 8]
        FpRegister xn = AllocTempSimdReg();
        FpRegister xn_hi = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        GenRaw<x86_64::MovdqaXRegXReg>(xn_hi.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsrldqXRegImm>(xn_hi.machine_reg(), int8_t{8});
        if (is_arith_byte) {
          GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovsxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
          GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), byte_cnt);
          GenRaw<x86_64::PsrawXRegImm>(xn_hi.machine_reg(), byte_cnt);
          GenRaw<x86_64::PacksswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
        } else {
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), byte_cnt);
          GenRaw<x86_64::PsrlwXRegImm>(xn_hi.machine_reg(), byte_cnt);
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
        }
        FpRegister xd = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xd.machine_reg(), GetVRegOffset(args.rd));
        GenRaw<x86_64::PaddbXRegXReg>(xd.machine_reg(), xn.machine_reg());
        // Q=0 (.8B) zeroes Vd[127:64] via SetVRegFull's D-form merge.
        SetVRegFull(args.rd, xd, args.q);
        return;
      }
      uint8_t esize_bits;
      if (immh & 0b1000) {
        esize_bits = 64;
      } else if (immh & 0b0100) {
        esize_bits = 32;
      } else {  // immh & 0b0010
        esize_bits = 16;
      }
      const bool is_arith =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSsra);
      if (is_arith && esize_bits == 64) {  // SSRA .2D / scalar-D: PSRAQ only.
        UndefinedReturningVoid();
        return;
      }
      // SSRA/USRA count = 2*esize - immh:immb, range [1, esize]. At the
      // esize boundary PSRL saturates to 0 (USRA: add 0 -> Vd unchanged) and
      // PSRA sign-fills (SSRA: add 0/-1 per lane) — both match ARM.
      const uint8_t shift_count =
          static_cast<uint8_t>(2 * esize_bits - immh_immb);
      const int8_t cnt = static_cast<int8_t>(shift_count);
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      // Load Vd's current value up front; rd==rn is safe because xn/xd are
      // independent temps and the writeback (SetVRegFull) happens last.
      builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
      if (is_arith) {  // SSRA, esize 16 or 32.
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), cnt);
          GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xn.machine_reg());
        } else {  // 32
          GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), cnt);
          GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xn.machine_reg());
        }
      } else {  // USRA, esize 16/32/64.
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), cnt);
          GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xn.machine_reg());
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), cnt);
          GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xn.machine_reg());
        } else {  // 64
          GenRaw<x86_64::PsrlqXRegImm>(xn.machine_reg(), cnt);
          GenRaw<x86_64::PaddqXRegXReg>(xd.machine_reg(), xn.machine_reg());
        }
      }
      // Q=0 (.4H/.2S, incl. scalar) zero Vd[127:64] via SetVRegFull's D-form
      // merge, discarding the accumulate's garbage in the upper lanes.
      SetVRegFull(args.rd, xd, args.q);
      return;
    }
    case Decoder::AdvSimdShiftImmOpcode::kSrshr:
    case Decoder::AdvSimdShiftImmOpcode::kUrshr:
    case Decoder::AdvSimdShiftImmOpcode::kSrsra:
    case Decoder::AdvSimdShiftImmOpcode::kUrsra: {
      // Rounding right shift (+ accumulate). Per lane:
      //   *RSHR Vd<i> = floor((Vn<i> + 2^(shift-1)) / 2^shift)
      //   *RSRA Vd<i> = Vd<i> + floor((Vn<i> + 2^(shift-1)) / 2^shift)
      // Mirrors lite_translator.h::AdvSimdShiftByImm rounding family (H/S/D
      // packed path): shift Vn right (arith for signed, logical for
      // unsigned) into xn, isolate bit (shift-1) of Vn as the +round term in
      // xr via a PSRL/PSLL/PSRL bit-bracket, PADD them, then (accumulate)
      // PADD into Vd. Byte lane (needs PMOVZXBW widening) and signed .2D
      // SRSHR/SRSRA (need PSRAQ, AVX-512F-VL only) bail to lite, which ships
      // a widening / GPR fallback (correct-but-slow).
      if (immh == 0b0001) {  // byte lane
        // Rounding right shift (+ accumulate) on bytes. No packed byte shift on
        // x86: widen each 64-bit half of Vn to 16-bit words (PMOVSXBW for the
        // signed SRSHR/SRSRA, PMOVZXBW for the unsigned URSHR/URSRA), compute
        // *RSHR(x,cnt) = (x >>{a,l} cnt) + ((x >> (cnt-1)) & 1) at word width,
        // and PACK{SS,US}WB back to bytes. For the accumulate forms (SRSRA/
        // URSRA) PADDB the rounded bytes into Vd (mod-256). cnt = 16 -
        // immh:immb in [1, 8]; at cnt==8 the shift sign-fills (signed) / zeroes
        // (unsigned) and the round bit is the MSB, matching ARM at
        // shift==esize. The signed arith-shifted byte stays in i8 range so
        // PACKSSWB never saturates. Mirror of the lite byte rounding forms.
        // Scalar B is not ARM-encoded (scalar forms exist only at D) -> bail.
        if (args.scalar) {
          UndefinedReturningVoid();
          return;
        }
        const bool is_signed_byte =
            (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSrshr ||
             args.opcode == Decoder::AdvSimdShiftImmOpcode::kSrsra);
        const bool is_accum_byte =
            (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSrsra ||
             args.opcode == Decoder::AdvSimdShiftImmOpcode::kUrsra);
        const int8_t cnt = static_cast<int8_t>(16 - immh_immb);        // [1, 8]
        const int8_t cnt_minus_1 = static_cast<int8_t>(cnt - 1);
        FpRegister xn = AllocTempSimdReg();
        FpRegister xn_hi = AllocTempSimdReg();
        FpRegister round = AllocTempSimdReg();
        FpRegister round_hi = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        GenRaw<x86_64::MovdqaXRegXReg>(xn_hi.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::PsrldqXRegImm>(xn_hi.machine_reg(), int8_t{8});
        if (is_signed_byte) {
          GenRaw<x86_64::PmovsxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovsxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
        } else {
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn.machine_reg(), xn.machine_reg());
          GenRaw<x86_64::PmovzxbwXRegXReg>(xn_hi.machine_reg(), xn_hi.machine_reg());
        }
        GenRaw<x86_64::MovdqaXRegXReg>(round.machine_reg(), xn.machine_reg());
        GenRaw<x86_64::MovdqaXRegXReg>(round_hi.machine_reg(), xn_hi.machine_reg());
        // Isolate bit (cnt-1) of each byte into bit 0 of each 16-bit word.
        GenRaw<x86_64::PsrlwXRegImm>(round.machine_reg(), cnt_minus_1);
        GenRaw<x86_64::PsrlwXRegImm>(round_hi.machine_reg(), cnt_minus_1);
        GenRaw<x86_64::PsllwXRegImm>(round.machine_reg(), int8_t{15});
        GenRaw<x86_64::PsllwXRegImm>(round_hi.machine_reg(), int8_t{15});
        GenRaw<x86_64::PsrlwXRegImm>(round.machine_reg(), int8_t{15});
        GenRaw<x86_64::PsrlwXRegImm>(round_hi.machine_reg(), int8_t{15});
        // Main shifted value: arith for signed, logical for unsigned.
        if (is_signed_byte) {
          GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), cnt);
          GenRaw<x86_64::PsrawXRegImm>(xn_hi.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), cnt);
          GenRaw<x86_64::PsrlwXRegImm>(xn_hi.machine_reg(), cnt);
        }
        GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), round.machine_reg());
        GenRaw<x86_64::PaddwXRegXReg>(xn_hi.machine_reg(), round_hi.machine_reg());
        if (is_signed_byte) {
          GenRaw<x86_64::PacksswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
        } else {
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn_hi.machine_reg());
        }
        FpRegister result = xn;
        if (is_accum_byte) {
          FpRegister xd = AllocTempSimdReg();
          builder_.GenGetSimd<16>(xd.machine_reg(), GetVRegOffset(args.rd));
          GenRaw<x86_64::PaddbXRegXReg>(xd.machine_reg(), xn.machine_reg());
          result = xd;
        }
        // Q=0 (.8B) zeroes Vd[127:64] via SetVRegFull's D-form merge.
        SetVRegFull(args.rd, result, args.q);
        return;
      }
      uint8_t esize_bits;
      if (immh & 0b1000) {
        esize_bits = 64;
      } else if (immh & 0b0100) {
        esize_bits = 32;
      } else {  // immh & 0b0010
        esize_bits = 16;
      }
      const bool is_signed =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSrshr ||
           args.opcode == Decoder::AdvSimdShiftImmOpcode::kSrsra);
      const bool is_accumulate =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSrsra ||
           args.opcode == Decoder::AdvSimdShiftImmOpcode::kUrsra);
      // Signed .2D needs PSRAQ (AVX-512F-VL) -> bail; lite's GPR fallback
      // ships each 64-bit lane through SARQ + round.
      if (is_signed && esize_bits == 64) {
        UndefinedReturningVoid();
        return;
      }
      // count = 2*esize - immh:immb, range [1, esize]. At count==esize PSRL
      // saturates to 0 and the round bit isolates the MSB, giving the
      // ARM-correct result (floor((x + 2^(esize-1)) / 2^esize) = MSB).
      const uint8_t shift_count =
          static_cast<uint8_t>(2 * esize_bits - immh_immb);
      const int8_t cnt = static_cast<int8_t>(shift_count);
      const int8_t cnt_minus_1 = static_cast<int8_t>(shift_count - 1);
      const int8_t esize_minus_1 = static_cast<int8_t>(esize_bits - 1);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xr = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      builder_.GenGetSimd<16>(xr.machine_reg(), vn_off);
      // Main shifted value in xn (arith for signed H/S, logical otherwise).
      if (esize_bits == 16) {
        if (is_signed) {
          GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), cnt);
        }
      } else if (esize_bits == 32) {
        if (is_signed) {
          GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), cnt);
        }
      } else {  // 64 (unsigned only; signed .2D bailed above)
        GenRaw<x86_64::PsrlqXRegImm>(xn.machine_reg(), cnt);
      }
      // Round bit in xr: isolate bit (shift-1) of Vn into bit 0 per lane via
      // PSRL(cnt-1) then a PSLL(esize-1)/PSRL(esize-1) bit-0 bracket.
      if (esize_bits == 16) {
        GenRaw<x86_64::PsrlwXRegImm>(xr.machine_reg(), cnt_minus_1);
        GenRaw<x86_64::PsllwXRegImm>(xr.machine_reg(), esize_minus_1);
        GenRaw<x86_64::PsrlwXRegImm>(xr.machine_reg(), esize_minus_1);
      } else if (esize_bits == 32) {
        GenRaw<x86_64::PsrldXRegImm>(xr.machine_reg(), cnt_minus_1);
        GenRaw<x86_64::PslldXRegImm>(xr.machine_reg(), esize_minus_1);
        GenRaw<x86_64::PsrldXRegImm>(xr.machine_reg(), esize_minus_1);
      } else {  // 64
        GenRaw<x86_64::PsrlqXRegImm>(xr.machine_reg(), cnt_minus_1);
        GenRaw<x86_64::PsllqXRegImm>(xr.machine_reg(), esize_minus_1);
        GenRaw<x86_64::PsrlqXRegImm>(xr.machine_reg(), esize_minus_1);
      }
      // shifted + round bit.
      if (esize_bits == 16) {
        GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xr.machine_reg());
      } else if (esize_bits == 32) {
        GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xr.machine_reg());
      } else {
        GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xr.machine_reg());
      }
      FpRegister result = xn;
      if (is_accumulate) {
        FpRegister xd = AllocTempSimdReg();
        const int32_t vd_off =
            GetVRegOffset(args.rd);
        // Load orig Vd before the writeback; rd==rn safe (independent temps).
        builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
        if (esize_bits == 16) {
          GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xn.machine_reg());
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xn.machine_reg());
        } else {
          GenRaw<x86_64::PaddqXRegXReg>(xd.machine_reg(), xn.machine_reg());
        }
        result = xd;
      }
      // Q=0 (.4H/.2S, incl. scalar D) zero Vd[127:64] via SetVRegFull.
      SetVRegFull(args.rd, result, args.q);
      return;
    }
    case Decoder::AdvSimdShiftImmOpcode::kSli:
    case Decoder::AdvSimdShiftImmOpcode::kSri: {
      // Shift-and-insert. SLI: Vd<i> = (Vn<i> << shift) with Vd's low `shift`
      // bits preserved. SRI: Vd<i> = USHR(Vn<i>, shift) with Vd's high
      // `shift` bits preserved. Mirrors lite_translator.h::AdvSimdShiftByImm
      // SLI/SRI (H/S/D lanes): clear Vd's inserted bits with a PSLL+PSRL (SLI)
      // or PSRL+PSLL (SRI) round trip, shift Vn into place, POR the two.
      if (immh == 0b0001) {  // byte lane
        // No packed byte shift on x86.  Word-shift Vn (PSLLW for SLI / PSRLW
        // for SRI), keep the shifted bits of each byte with a broadcast mask
        // (PAND), and merge the preserved Vd field via PANDN + POR.  Mirror of
        // the lite byte SLI/SRI lowering.  Scalar B is not ARM-encoded; bail.
        if (args.scalar) {
          UndefinedReturningVoid();
          return;
        }
        const bool is_sli_byte =
            (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSli);
        // SLI n = immh:immb - 8 in [0,7]; SRI cnt = 16 - immh:immb in [1,8].
        const uint8_t sh = is_sli_byte
                               ? static_cast<uint8_t>(immh_immb - 8)
                               : static_cast<uint8_t>(16 - immh_immb);
        // Bits taken from the SHIFTED source per byte:
        //   SLI keeps bits [sh,7]     -> (0xFF << sh) & 0xFF
        //   SRI keeps bits [0,7-sh]   -> 0xFF >> sh   (0 at sh==8: Vd unchanged)
        const uint8_t mbyte =
            is_sli_byte ? static_cast<uint8_t>((0xFFu << sh) & 0xFFu)
                        : static_cast<uint8_t>(0xFFu >> sh);
        const uint64_t mword = 0x0101010101010101ULL * mbyte;
        FpRegister xn = AllocTempSimdReg();
        FpRegister xd = AllocTempSimdReg();
        FpRegister mask = AllocTempSimdReg();
        builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
        builder_.GenGetSimd<16>(xd.machine_reg(), GetVRegOffset(args.rd));
        if (is_sli_byte) {
          if (sh != 0) {
            GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), static_cast<int8_t>(sh));
          }
        } else {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), static_cast<int8_t>(sh));
        }
        Register gm = std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(mword)));
        GenRaw<x86_64::MovqXRegReg>(mask.machine_reg(), gm);
        // Broadcast the low 64-bit mask to the high 64 bits.
        GenRaw<x86_64::PshufdXRegXRegImm>(mask.machine_reg(), mask.machine_reg(), int8_t{0x44});
        GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), mask.machine_reg());   // shifted bits
        GenRaw<x86_64::PandnXRegXReg>(mask.machine_reg(), xd.machine_reg());  // ~mask & Vd
        GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), mask.machine_reg());
        // Q=0 (.8B) zeroes Vd[127:64] via SetVRegFull's D-form merge.
        SetVRegFull(args.rd, xn, args.q);
        return;
      }
      uint8_t esize_bits;
      if (immh & 0b1000) {
        esize_bits = 64;
      } else if (immh & 0b0100) {
        esize_bits = 32;
      } else {  // immh & 0b0010
        esize_bits = 16;
      }
      const bool is_sli = (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSli);
      // SLI count = immh:immb - esize, range [0, esize-1].
      // SRI count = 2*esize - immh:immb, range [1, esize].
      const uint8_t shift_count =
          is_sli ? static_cast<uint8_t>(immh_immb - esize_bits)
                 : static_cast<uint8_t>(2 * esize_bits - immh_immb);
      const int8_t cnt = static_cast<int8_t>(shift_count);
      // inv = esize - shift is the width of Vd's preserved field. At the
      // boundaries the PSLL/PSRL round trip collapses to the ARM-correct
      // extreme: SLI count 0 -> inv==esize clears all of Vd (POR yields Vn);
      // SRI count==esize -> inv==0 preserves all of Vd and USHR gives 0.
      const int8_t inv = static_cast<int8_t>(esize_bits - shift_count);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      // Load Vd up front; rd==rn is safe because xn/xd are independent temps
      // and the writeback (SetVRegFull) happens last.
      const int32_t vd_off =
          GetVRegOffset(args.rd);
      builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
      if (is_sli) {
        // Vd = (Vd keep low `shift` bits) | (Vn << shift).
        if (esize_bits == 16) {
          GenRaw<x86_64::PsllwXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsrlwXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), cnt);
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PslldXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsrldXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PslldXRegImm>(xn.machine_reg(), cnt);
        } else {  // 64
          GenRaw<x86_64::PsllqXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsrlqXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsllqXRegImm>(xn.machine_reg(), cnt);
        }
      } else {
        // SRI: Vd = (Vd keep high `shift` bits) | USHR(Vn, shift).
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrlwXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsllwXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), cnt);
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PsrldXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PslldXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), cnt);
        } else {  // 64
          GenRaw<x86_64::PsrlqXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsllqXRegImm>(xd.machine_reg(), inv);
          GenRaw<x86_64::PsrlqXRegImm>(xn.machine_reg(), cnt);
        }
      }
      GenRaw<x86_64::PorXRegXReg>(xd.machine_reg(), xn.machine_reg());
      // Q=0 (.4H/.2S, incl. scalar D) zero Vd[127:64] via SetVRegFull.
      SetVRegFull(args.rd, xd, args.q);
      return;
    }
    case Decoder::AdvSimdShiftImmOpcode::kSqshl:
    case Decoder::AdvSimdShiftImmOpcode::kUqshl:
    case Decoder::AdvSimdShiftImmOpcode::kSqshlu: {
      // Saturating shift left by immediate. Per lane, shift Vn left by
      // `shift`; if the result overflows the element's saturating range,
      // replace it with the saturation limit. Mirrors
      // lite_translator.h::AdvSimdShiftByImm SQSHL/UQSHL/SQSHLU vector packed
      // pipeline (H/S lanes for all three; UQSHL/SQSHLU also .2D via
      // PSLLQ/PSRLQ/PCMPEQQ; SQSHL .2D needs PSRAQ recovery and bails).
      // Mechanism: shift-left into xs, recover with the inverse shift into xm,
      // PCMPEQ against the source to build a per-lane "no-overflow" mask,
      // blend the shifted value with the per-lane saturation target. SQSHLU
      // pre-zeros negative source lanes so the unsigned clamp yields the
      // architectural 0.
      //
      // Scalar B/H/S/D forms (args.scalar — saturating shift accepts any
      // non-zero immh) and byte-lane vector forms bail to lite, which has
      // full scalar + byte coverage (correct-but-slow).
      if (args.scalar || immh == 0b0001) {
        UndefinedReturningVoid();
        return;
      }
      uint8_t esize_bits;
      if (immh & 0b1000) {
        esize_bits = 64;
      } else if (immh & 0b0100) {
        esize_bits = 32;
      } else {  // immh & 0b0010
        esize_bits = 16;
      }
      const bool is_signed =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqshl);
      const bool is_sqshlu =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqshlu);
      // SQSHL .2D needs PSRAQ (AVX-512F-VL) for the signed back-shift
      // recovery -> bail; lite ships each 64-bit lane through a GPR fallback.
      if (is_signed && esize_bits == 64) {
        UndefinedReturningVoid();
        return;
      }
      // SQSHL/UQSHL/SQSHLU count = immh:immb - esize, range [0, esize-1].
      const uint8_t shift_count =
          static_cast<uint8_t>(immh_immb - esize_bits);
      const int8_t cnt = static_cast<int8_t>(shift_count);
      FpRegister xn = AllocTempSimdReg();
      FpRegister xs = AllocTempSimdReg();
      FpRegister xm = AllocTempSimdReg();
      // xt starts zeroed so its self-referencing PCMPEQ/PXOR idioms below
      // (all-ones / re-zero) read a defined register — the heavy tier's SSA
      // lifetime analysis rejects a use-before-def, unlike the lite tier's
      // physical registers.
      FpRegister xt = AllocZeroedSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);

      if (is_sqshlu) {
        // pos_xn = (Vn < 0) ? 0 : Vn. Pre-zero negative source lanes so the
        // unsigned clamp below yields the architectural 0. xt is already zero
        // (AllocZeroedSimdReg), so PCMPGT(xt, xn) yields the neg-lane mask.
        if (esize_bits == 16) {
          GenRaw<x86_64::PcmpgtwXRegXReg>(xt.machine_reg(), xn.machine_reg());
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PcmpgtdXRegXReg>(xt.machine_reg(), xn.machine_reg());
        } else {
          GenRaw<x86_64::PcmpgtqXRegXReg>(xt.machine_reg(), xn.machine_reg());
        }
        GenRaw<x86_64::MovdqaXRegXReg>(xs.machine_reg(), xt.machine_reg());
        GenRaw<x86_64::PandnXRegXReg>(xs.machine_reg(), xn.machine_reg());  // ~neg & xn
        GenRaw<x86_64::MovdqaXRegXReg>(xn.machine_reg(), xs.machine_reg());
      }

      // xs already holds pos_xn for SQSHLU.
      if (!is_sqshlu) {
        GenRaw<x86_64::MovdqaXRegXReg>(xs.machine_reg(), xn.machine_reg());
      }
      if (esize_bits == 16) {
        GenRaw<x86_64::PsllwXRegImm>(xs.machine_reg(), cnt);
      } else if (esize_bits == 32) {
        GenRaw<x86_64::PslldXRegImm>(xs.machine_reg(), cnt);
      } else {
        GenRaw<x86_64::PsllqXRegImm>(xs.machine_reg(), cnt);
      }
      // xm = recover(xs): arithmetic (signed) / logical (unsigned) shift-right
      // by the same count. If it reproduces the source, the shift did not
      // overflow that lane.
      GenRaw<x86_64::MovdqaXRegXReg>(xm.machine_reg(), xs.machine_reg());
      if (is_signed) {  // SQSHL, esize 16/32 (esize 64 bailed above).
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrawXRegImm>(xm.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsradXRegImm>(xm.machine_reg(), cnt);
        }
      } else {  // UQSHL / SQSHLU, esize 16/32/64.
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrlwXRegImm>(xm.machine_reg(), cnt);
        } else if (esize_bits == 32) {
          GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsrlqXRegImm>(xm.machine_reg(), cnt);
        }
      }
      // xm = eq_mask: per-lane all-ones where recover(shift) == source.
      if (esize_bits == 16) {
        GenRaw<x86_64::PcmpeqwXRegXReg>(xm.machine_reg(), xn.machine_reg());
      } else if (esize_bits == 32) {
        GenRaw<x86_64::PcmpeqdXRegXReg>(xm.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PcmpeqqXRegXReg>(xm.machine_reg(), xn.machine_reg());
      }

      // Check the existing exactness mask before the blend destroys it.
      if (shift_count != 0 || is_sqshlu) {
        FpRegister exact = xm;
        if (is_sqshlu) {
          // A negative original source saturates to zero, independently
          // of whether the shift of pos_xn fits.
          GenRaw<x86_64::PandnXRegXReg>(xt.machine_reg(), xm.machine_reg());
          exact = xt;
          if (esize_bits == 16) {
            // xn is dead on this unsigned-clamp path.
            GenRaw<x86_64::PcmpeqdXRegXReg>(xn.machine_reg(), xn.machine_reg());
            GenRaw<x86_64::PcmpeqdXRegXReg>(exact.machine_reg(), xn.machine_reg());
          }
        } else if (esize_bits == 16) {
          // Both halfword lanes of each dword must be exact.
          GenRaw<x86_64::PcmpeqdXRegXReg>(xt.machine_reg(), xt.machine_reg());
          GenRaw<x86_64::PcmpeqdXRegXReg>(xt.machine_reg(), xm.machine_reg());
          exact = xt;
        }
        const int32_t active = args.q ? 15 : 3;
        Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(exact.machine_reg()));
        if (!args.q) {
          mask = std::get<0>(GenInPlace<x86_64::AndlRegImm>(mask, active));
        }
        EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::SublRegImm>(mask, active)));
      }

      // Saturation target in xt.
      if (is_signed) {
        // SQSHL: sat = INT_MAX XOR neg_mask(xn). (esize 16/32 only.)
        GenRaw<x86_64::PxorXRegXReg>(xt.machine_reg(), xt.machine_reg());
        if (esize_bits == 16) {
          GenRaw<x86_64::PcmpgtwXRegXReg>(xt.machine_reg(), xn.machine_reg());
        } else {
          GenRaw<x86_64::PcmpgtdXRegXReg>(xt.machine_reg(), xn.machine_reg());
        }
        // xn is now free (its value was consumed by the eq_mask + neg_mask);
        // reuse it to hold INT_MAX = PSRL(all-ones, 1).
        GenRaw<x86_64::PcmpeqdXRegXReg>(xn.machine_reg(), xn.machine_reg());
        if (esize_bits == 16) {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), int8_t{1});
        } else {
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), int8_t{1});
        }
        GenRaw<x86_64::PxorXRegXReg>(xt.machine_reg(), xn.machine_reg());
      } else {
        // UQSHL / SQSHLU: sat = UINT_MAX (all-ones) per lane.
        GenRaw<x86_64::PcmpeqdXRegXReg>(xt.machine_reg(), xt.machine_reg());
      }

      // Blend: result = (eq_mask & shifted) | (~eq_mask & sat).
      GenRaw<x86_64::PandXRegXReg>(xs.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PandnXRegXReg>(xm.machine_reg(), xt.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(xs.machine_reg(), xm.machine_reg());
      // Q=0 (.4H/.2S) zero Vd[127:64] via SetVRegFull's D-form merge.
      SetVRegFull(args.rd, xs, args.q);
      return;
    }
    case Decoder::AdvSimdShiftImmOpcode::kShrn:
    case Decoder::AdvSimdShiftImmOpcode::kRshrn: {
      // SHRN/RSHRN Vd.<narrow>, Vn.<wide>, #shift — shift-right narrow.
      // RSHRN adds a wrapping bias before the logical right shift.
      // Keep the low half of each shifted lane without saturation.
      if (immh & 0b1000) {  // RESERVED for narrowing shifts.
        UndefinedReturningVoid();
        return;
      }
      uint8_t src_bits;
      if (immh & 0b0100) {
        src_bits = 64;
      } else if (immh & 0b0010) {
        src_bits = 32;
      } else {  // immh == 0b0001
        src_bits = 16;
      }
      const uint8_t narrow_rshift = static_cast<uint8_t>(src_bits - immh_immb);
      const bool is_rounding =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kRshrn);
      const int8_t cnt = static_cast<int8_t>(narrow_rshift);
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      if (is_rounding) {
        // Broadcast the per-lane rounding constant (1 << (rshift-1)) across
        // every src-width lane, then add. Wrap-on-overflow is benign — the
        // shift range [1, dst_bits] keeps the add's carry inside the low
        // half the narrow keeps; any wrap at bit src_bits is dropped anyway.
        const uint64_t round_lane = uint64_t{1} << (narrow_rshift - 1);
        uint64_t round_pattern;
        if (src_bits == 16) {
          round_pattern = round_lane * uint64_t{0x0001000100010001ULL};
        } else if (src_bits == 32) {
          round_pattern = round_lane * uint64_t{0x0000000100000001ULL};
        } else {
          round_pattern = round_lane;
        }
        FpRegister xround = AllocTempSimdReg();
        Register gr = std::get<0>(
            Gen<x86_64::MovqRegImm>(static_cast<int64_t>(round_pattern)));
        GenRaw<x86_64::MovqXRegReg>(xround.machine_reg(), gr);
        GenRaw<x86_64::PinsrqXRegRegImm>(xround.machine_reg(), gr, int8_t{1});
        if (src_bits == 16) {
          GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xround.machine_reg());
        } else if (src_bits == 32) {
          GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xround.machine_reg());
        } else {
          GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xround.machine_reg());
        }
      }
      // Logical right shift by cnt (in [1, dst_bits] <= src_bits/2), so the
      // high bits the narrow discards never reach the kept low half — SHRN's
      // untyped shift is bit-identical to a logical shift here.
      if (src_bits == 16) {
        GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), cnt);
      } else if (src_bits == 32) {
        GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), cnt);
      } else {
        GenRaw<x86_64::PsrlqXRegImm>(xn.machine_reg(), cnt);
      }
      // Only the low half is used. Shifting by the destination width leaves
      // every lane in range even after a wrapping rounding add.
      if (src_bits == 64) {
        GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), int8_t{0x08});
      } else if (narrow_rshift == src_bits / 2 &&
                 (src_bits == 16 || host_platform::kHasSSE4_1)) {
        if (src_bits == 16) {
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn.machine_reg());
        } else {
          GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xn.machine_reg());
        }
      } else {
        // Shorter shifts must truncate, even when saturation would differ.
        Register indices = std::get<0>(Gen<x86_64::MovqRegImm>(
            src_bits == 16 ? int64_t{0x0e0c0a0806040200LL} : int64_t{0x0d0c090805040100LL}));
        FpRegister mask = AllocTempSimdReg();
        GenRaw<x86_64::MovqXRegReg>(mask.machine_reg(), indices);
        GenRaw<x86_64::PshufbXRegXReg>(xn.machine_reg(), mask.machine_reg());
      }
      SetVRegNarrow(args.rd, xn, args.q);
      return;
    }
    case Decoder::AdvSimdShiftImmOpcode::kSqshrn:
    case Decoder::AdvSimdShiftImmOpcode::kUqshrn:
    case Decoder::AdvSimdShiftImmOpcode::kSqshrun:
    case Decoder::AdvSimdShiftImmOpcode::kSqrshrn:
    case Decoder::AdvSimdShiftImmOpcode::kUqrshrn:
    case Decoder::AdvSimdShiftImmOpcode::kSqrshrun: {
      // (Rounding and non-rounding) saturating shift-right narrow (vector,
      // 16/32-bit source). Round and shift before packing the low half.
      // Rounding bias:
      //   SQRSHRN: signed-saturating pre-add of (1<<(shift-1)) — PADDSW for
      //     src16, PMINSD-preclamp+PADDD for src32 (no integer PADDSD).
      //   UQRSHRN: unsigned-saturating pre-add — PADDUSW for src16,
      //     PMINUD-preclamp+PADDD for src32.
      //   SQRSHRUN: the carry-bit identity (x+(1<<(s-1)))>>s == (x>>s) +
      //     bit(s-1 of x) for arithmetic >> — compute the carry pre-shift
      //     (PSLL then PSRL to bit 0), add it after the shift; avoids a
      //     premature signed saturation that would drop 1 LSB at the boundary.
      // src=64 needs PSRAQ (AVX-512F-VL) for the signed shift and a manual
      // hi32-nonzero rewrite for the unsigned clamp; UQRSHRN src=64 needs a
      // saturating PADDQ — all of which the lite tier also bails, so bail
      // here.  The scalar forms fall to lite via the bail below.
      if (immh & 0b1000) {  // RESERVED for narrowing shifts.
        UndefinedReturningVoid();
        return;
      }
      if (args.scalar) {  // Scalar saturating narrow -> lite handles it.
        UndefinedReturningVoid();
        return;
      }
      uint8_t src_bits;
      if (immh & 0b0100) {
        src_bits = 64;
      } else if (immh & 0b0010) {
        src_bits = 32;
      } else {  // immh == 0b0001
        src_bits = 16;
      }
      if (src_bits == 64) {  // needs PSRAQ / manual clamp -> bail to lite.
        UndefinedReturningVoid();
        return;
      }
      const bool is_rounding =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqrshrn) ||
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kUqrshrn) ||
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqrshrun);
      const bool is_saturating_signed =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqshrn) ||
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqrshrn);
      const bool is_saturating_unsigned =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kUqshrn) ||
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kUqrshrn);
      const bool is_signed_to_unsigned =
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqshrun) ||
          (args.opcode == Decoder::AdvSimdShiftImmOpcode::kSqrshrun);
      if (!host_platform::kHasSSE4_1) {
        UndefinedReturningVoid();
        return;
      }
      // Signed source (SQSHRN/SQSHRUN + rounding) uses an arithmetic right
      // shift; unsigned source (UQSHRN/UQRSHRN) uses a logical right shift.
      const bool uses_signed_shift =
          is_saturating_signed || is_signed_to_unsigned;
      const uint8_t narrow_rshift = static_cast<uint8_t>(src_bits - immh_immb);
      const int8_t cnt = static_cast<int8_t>(narrow_rshift);

      // Materialize a broadcast constant (`pattern` in both qwords) into a
      // fresh SIMD reg — the rounding bias and the clamp bounds need this.
      auto broadcast = [&](uint64_t pattern) -> FpRegister {
        FpRegister x = AllocTempSimdReg();
        Register gr =
            std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(pattern)));
        GenRaw<x86_64::MovqXRegReg>(x.machine_reg(), gr);
        GenRaw<x86_64::PinsrqXRegRegImm>(x.machine_reg(), gr, int8_t{1});
        return x;
      };

      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);

      // A pre-clamped rounding add can hide saturation when shifting by
      // the destination width. Add the carry after the shift in that case.
      const bool use_carry = is_signed_to_unsigned || narrow_rshift == src_bits / 2;
      FpRegister xcarry;
      if (is_rounding) {
        const uint64_t round_lane = uint64_t{1} << (narrow_rshift - 1);
        const uint64_t round_pattern =
            (src_bits == 16) ? round_lane * uint64_t{0x0001000100010001ULL}
                             : round_lane * uint64_t{0x0000000100000001ULL};
        if (is_saturating_unsigned && !use_carry) {
          FpRegister xround = broadcast(round_pattern);
          if (src_bits == 16) {
            // PADDUSW: unsigned-saturating word add (SSE2).
            GenRaw<x86_64::PadduswXRegXReg>(xn.machine_reg(), xround.machine_reg());
          } else {
            // No unsigned-saturating PADDUSD in baseline SSE; pre-clamp xn to
            // (0xFFFFFFFF - round_lane) so the plain PADDD cannot overflow
            // past UINT32_MAX. Lanes hitting the pre-clamp settle at exactly
            // UINT32_MAX, which the post-shift PMINUD then narrows correctly.
            const uint32_t clamp_lane =
                0xFFFFFFFFu - static_cast<uint32_t>(round_lane);
            const uint64_t clamp_pattern =
                (uint64_t{clamp_lane} << 32) | uint64_t{clamp_lane};
            FpRegister xclamp = broadcast(clamp_pattern);
            GenRaw<x86_64::PminudXRegXReg>(xn.machine_reg(), xclamp.machine_reg());
            GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xround.machine_reg());
          }
        } else if (use_carry) {
          // Rounding carry-bit identity: isolate bit (cnt-1) of each lane into
          // bit 0 (shift it to the top, then logically back). No wide add ->
          // no premature saturation.
          xcarry = AllocTempSimdReg();
          GenRaw<x86_64::MovdqaXRegXReg>(xcarry.machine_reg(), xn.machine_reg());
          if (src_bits == 16) {
            GenRaw<x86_64::PsllwXRegImm>(xcarry.machine_reg(),
                                         static_cast<int8_t>(16 - narrow_rshift));
            GenRaw<x86_64::PsrlwXRegImm>(xcarry.machine_reg(), int8_t{15});
          } else {
            GenRaw<x86_64::PslldXRegImm>(xcarry.machine_reg(),
                                         static_cast<int8_t>(32 - narrow_rshift));
            GenRaw<x86_64::PsrldXRegImm>(xcarry.machine_reg(), int8_t{31});
          }
        } else {  // SQRSHRN (signed->signed).
          FpRegister xround = broadcast(round_pattern);
          if (src_bits == 16) {
            // PADDSW: signed-saturating word add (SSE2).
            GenRaw<x86_64::PaddswXRegXReg>(xn.machine_reg(), xround.machine_reg());
          } else {
            // No integer PADDSD in baseline SSE; pre-clamp xn to
            // (0x7FFFFFFF - round_lane) so the plain PADDD cannot overflow
            // positively. The round constant is positive, so no negative
            // underflow is possible. Lanes hitting the pre-clamp settle at
            // exactly INT32_MAX after the add, which the post-shift
            // PMINSD-vs-signed-max then drives to the saturated dst value.
            const uint32_t clamp_lane =
                0x7FFFFFFFu - static_cast<uint32_t>(round_lane);
            const uint64_t clamp_pattern =
                (uint64_t{clamp_lane} << 32) | uint64_t{clamp_lane};
            FpRegister xclamp = broadcast(clamp_pattern);
            GenRaw<x86_64::PminsdXRegXReg>(xn.machine_reg(), xclamp.machine_reg());
            GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xround.machine_reg());
          }
        }
      }

      if (uses_signed_shift) {
        if (src_bits == 16) {
          GenRaw<x86_64::PsrawXRegImm>(xn.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsradXRegImm>(xn.machine_reg(), cnt);
        }
      } else {
        if (src_bits == 16) {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), cnt);
        } else {
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), cnt);
        }
      }

      if (is_rounding && use_carry) {
        // Add the pre-shift rounding carry. Post-shift magnitudes
        // are small (|x>>cnt| <= INT*_MAX>>1), so a plain PADD cannot overflow
        // before the unsigned clamp below.
        if (src_bits == 16) {
          GenRaw<x86_64::PaddwXRegXReg>(xn.machine_reg(), xcarry.machine_reg());
        } else {
          GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xcarry.machine_reg());
        }
      }

      // PACKUS treats the wide input as signed. Every valid UQ(R)SHRN
      // shifts right by at least one, so the sign bit is already clear.
      // SQ(R)SHRUN retains negative inputs for PACKUS to clamp to zero.
      // Without rounding, a full narrowing shift of unchanged signedness fits.
      const bool check_qc = is_rounding || is_signed_to_unsigned || narrow_rshift < src_bits / 2;
      FpRegister wide = AllocTempSimdReg();
      if (check_qc) {
        GenRaw<x86_64::MovdqaXRegXReg>(wide.machine_reg(), xn.machine_reg());
      }
      if (src_bits == 16) {
        if (is_saturating_signed) {
          GenRaw<x86_64::PacksswbXRegXReg>(xn.machine_reg(), xn.machine_reg());
        } else {
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn.machine_reg());
        }
      } else if (is_saturating_signed) {
        GenRaw<x86_64::PackssdwXRegXReg>(xn.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xn.machine_reg());
      }
      if (check_qc) {
        // Re-expand the packed result. Comparing whole dwords covers all
        // eight halfwords too. A mask below 15 sets bit 27 after subtraction.
        FpRegister exact = AllocTempSimdReg();
        if (src_bits == 16) {
          if (is_saturating_signed) {
            GenRaw<x86_64::PmovsxbwXRegXReg>(exact.machine_reg(), xn.machine_reg());
          } else {
            GenRaw<x86_64::PmovzxbwXRegXReg>(exact.machine_reg(), xn.machine_reg());
          }
        } else if (is_saturating_signed) {
          GenRaw<x86_64::PmovsxwdXRegXReg>(exact.machine_reg(), xn.machine_reg());
        } else {
          GenRaw<x86_64::PmovzxwdXRegXReg>(exact.machine_reg(), xn.machine_reg());
        }
        GenRaw<x86_64::PcmpeqdXRegXReg>(exact.machine_reg(), wide.machine_reg());
        Register bits = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(exact.machine_reg()));
        EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::SublRegImm>(bits, int32_t{15})));
      }
      SetVRegNarrow(args.rd, xn, args.q);
      return;
    }
    default:
      UndefinedReturningVoid();
      return;
  }
}

// Broadcast lane `index` of xm (16-bit lanes when is_halfword, else 32-bit)
// across every lane: PSRLDQ 8 for a high halfword lane, then PSHUFLW + PSHUFD
// for halfwords, or one PSHUFD for words.
void HeavyOptimizerFrontend::EmitBroadcastVmLane(FpRegister xm, bool is_halfword, uint8_t index) {
  const uint8_t i = index & 0b11;
  const int8_t imm = static_cast<int8_t>((i << 6) | (i << 4) | (i << 2) | i);
  if (is_halfword) {
    if (index >= 4) {
      GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{8});
    }
    GenRaw<x86_64::PshuflwXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), imm);
    GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), int8_t{0x44});
  } else {
    GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), imm);
  }
}

// Heavy-tier mirror of lite_translator.h::AdvSimdVecXIndexedElement's
// integer MUL/MLA/MLS by-element block (halfword .4h/.8h size=01, word
// .2s/.4s size=10):
//   MUL: Vd = Vn * broadcast(Vm.lane[index])
//   MLA: Vd = Vd + Vn * broadcast(Vm.lane[index])
//   MLS: Vd = Vd - Vn * broadcast(Vm.lane[index])
// No saturation, no widening — the bottom esize bits of each host product
// match the architectural result modulo 2^esize. Broadcast is Pshuflw+Pshufd
// (halfword; Psrldq 8 first if index>=4) or Pshufd (word). Q=0 upper-64
// discard via SetVRegFull(rd, res, q). SQDMULH/SQRDMULH by element share
// EmitSqdmulhVec with the three-same form. All other by-element opcodes still
// bail to the lite tier — emit NOTHING before a bail.
void HeavyOptimizerFrontend::AdvSimdVecXIndexedElement(const Decoder::AdvSimdVecXIdxArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::AdvSimdVecXIdxOpcode;

  // SQDMULL/SQDMLAL/SQDMLSL by element (size=01: .4h/.8h -> .4s; size=10:
  // .2s/.4s -> .2d). Signed saturating doubling widening multiply, and the
  // accumulate/subtract siblings. Heavy-tier mirror of lite_translator.h's
  // saturating-doubling by-element arms, structured exactly like the
  // AdvSimdThreeDiff SQDMULL heavy arm above; the only differences are
  //   (a) Vm is the broadcast of Vm.lane[index], not an element-wise source;
  //   (b) Q ("2") selects the upper half of Vn ONLY (Vm is index-selected,
  //       so it is not "2"-shifted).
  //   doubled = SignedSat(2 * sext(Vn.sel[i]) * sext(Vm.lane[index]))
  //   SQDMULL : Vd[i]  = doubled
  //   SQDMLAL : Vd[i]  = SignedSat(Vd[i] + doubled)
  //   SQDMLSL : Vd[i]  = SignedSat(Vd[i] - doubled)
  // The 16x16 (32x32) product fits exactly in int32 (int64), so
  // PMULLD/PMOVSXWD (PMULDQ/PMOVSXDQ) reconstruct it losslessly. The lone
  // saturation corner is Vn.lane == Vm.lane == INT_MIN, where the product is
  // exactly 2^30 (2^62); detect it by PCMPEQ against that product and blend
  // SMAX over the corner lanes. Widening forms fill 128 bits regardless of Q
  // -> SetVRegFull q=true. The accumulate stage reuses the signed-saturating
  // add/sub (a^P)&(a^res) sign-bit overflow idiom from the three-diff arm.
  //
  // Verified encodings (aarch64-linux-gnu-as -march=armv8.2-a):
  //   sqdmull  v0.4s, v1.4h, v2.h[0] = 0x0F42B020
  //   sqdmull2 v0.4s, v1.8h, v2.h[7] = 0x4F72B820
  //   sqdmlal  v0.4s, v1.4h, v2.h[1] = 0x0F523020
  //   sqdmlsl2 v0.4s, v1.8h, v2.h[5] = 0x4F527820
  //   sqdmull  v0.2d, v1.2s, v2.s[0] = 0x0F82B020
  //   sqdmlal2 v0.2d, v1.4s, v2.s[3] = 0x4FA23820
  if (args.opcode == Op::kSqdmullIdx || args.opcode == Op::kSqdmlalIdx ||
      args.opcode == Op::kSqdmlslIdx) {
    if (args.size != 0b01 && args.size != 0b10) {
      UndefinedReturningVoid();
      return;
    }
    const bool is_acc = (args.opcode != Op::kSqdmullIdx);
    const bool is_sub = (args.opcode == Op::kSqdmlslIdx);
    const int32_t vn_o =
        GetVRegOffset(args.rn);
    const int32_t vm_o =
        GetVRegOffset(args.rm);
    const int32_t vd_o =
        GetVRegOffset(args.rd);

    // Materialize a broadcast constant (`pattern` in both qwords).
    auto broadcast = [&](uint64_t pattern) -> FpRegister {
      FpRegister x = AllocTempSimdReg();
      Register gr =
          std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(pattern)));
      GenRaw<x86_64::MovqXRegReg>(x.machine_reg(), gr);
      GenRaw<x86_64::PinsrqXRegRegImm>(x.machine_reg(), gr, int8_t{1});
      return x;
    };

    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_o);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_o);
    // Q=1 ("2") selects Vn's upper 64 bits; Vm stays index-selected.
    if (args.q) {
      GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{8});
    }
    // Broadcast Vm.lane[index] across every source lane.
    if (args.size == 0b01) {
      if (args.index >= 4) {
        GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{8});
      }
      const uint8_t i = args.index & 0b11;
      const int8_t imm = static_cast<int8_t>((i << 6) | (i << 4) | (i << 2) | i);
      GenRaw<x86_64::PshuflwXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), imm);
      GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), int8_t{0x44});
    } else {  // size == 0b10
      const uint8_t i = args.index & 0b11;
      const int8_t imm = static_cast<int8_t>((i << 6) | (i << 4) | (i << 2) | i);
      GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), imm);
    }

    // Compute the doubled, saturated product P into xP.
    Register product_qc;
    FpRegister xP = broadcast(args.size == 0b01 ? uint64_t{0x4000000040000000ULL}
                                                : uint64_t{0x4000000000000000ULL});
    if (args.size == 0b01) {
      GenRaw<x86_64::PmovsxwdXRegXReg>(xn.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PmovsxwdXRegXReg>(xm.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PmulldXRegXReg>(xn.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PcmpeqdXRegXReg>(xP.machine_reg(), xn.machine_reg());
      product_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xP.machine_reg()));
      GenRaw<x86_64::PadddXRegXReg>(xn.machine_reg(), xn.machine_reg());  // double
      FpRegister xsat = broadcast(uint64_t{0x7FFFFFFF7FFFFFFFULL});
      GenRaw<x86_64::PandXRegXReg>(xsat.machine_reg(), xP.machine_reg());
      GenRaw<x86_64::PandnXRegXReg>(xP.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(xP.machine_reg(), xsat.machine_reg());
    } else {  // size == 0b10
      GenRaw<x86_64::PmovsxdqXRegXReg>(xn.machine_reg(), xn.machine_reg());
      // xm is already index-broadcast (all dwords equal); PMULDQ reads dword
      // positions 0 and 2, so no widen of xm is needed.
      GenRaw<x86_64::PmuldqXRegXReg>(xn.machine_reg(), xm.machine_reg());
      GenRaw<x86_64::PcmpeqqXRegXReg>(xP.machine_reg(), xn.machine_reg());
      product_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xP.machine_reg()));
      GenRaw<x86_64::PaddqXRegXReg>(xn.machine_reg(), xn.machine_reg());  // double
      FpRegister xsat = broadcast(uint64_t{0x7FFFFFFFFFFFFFFFULL});
      GenRaw<x86_64::PandXRegXReg>(xsat.machine_reg(), xP.machine_reg());
      GenRaw<x86_64::PandnXRegXReg>(xP.machine_reg(), xn.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(xP.machine_reg(), xsat.machine_reg());
    }

    auto set_qc = [&](Register bits) {
      EmitOrFpsrQc(std::get<0>(GenInPlace<x86_64::AddlRegImm>(bits, int32_t{(1 << 27) - 1})));
    };
    if (!is_acc) {
      set_qc(product_qc);
      SetVRegFull(args.rd, xP, /*q=*/true);
      return;
    }

    // Signed saturating accumulate: result = SignedSat(Vd +/- P). a = Vd.
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_o);
    FpRegister xres = AllocTempSimdReg();
    FpRegister xof = AllocTempSimdReg();
    FpRegister xtmp = AllocTempSimdReg();
    if (args.size == 0b01) {
      if (is_sub) {
        GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PsubdXRegXReg>(xres.machine_reg(), xP.machine_reg());  // diff = a - P
        GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xP.machine_reg());  // a ^ P
        GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // a ^ diff
        GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
      } else {
        GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PadddXRegXReg>(xres.machine_reg(), xP.machine_reg());  // sum = a + P
        GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xres.machine_reg());  // a ^ sum
        GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xP.machine_reg());
        GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // P ^ sum
        GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
      }
      GenRaw<x86_64::PsradXRegImm>(xof.machine_reg(), int8_t{31});  // overflow lanes
      // Either the doubled product or the accumulation can saturate.
      Register acc_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xof.machine_reg()));
      set_qc(std::get<0>(GenInPlace<x86_64::OrlRegReg>(product_qc, acc_qc)));
      GenRaw<x86_64::PsradXRegImm>(xd.machine_reg(), int8_t{31});   // a's sign (0 / -1)
      FpRegister xmaxc = broadcast(uint64_t{0x7FFFFFFF7FFFFFFFULL});
      GenRaw<x86_64::PxorXRegXReg>(xd.machine_reg(),
                                   xmaxc.machine_reg());                  // sat = (a>>31)^INT32_MAX
      GenRaw<x86_64::PandXRegXReg>(xd.machine_reg(), xof.machine_reg());  // sat in overflow lanes
      GenRaw<x86_64::PandnXRegXReg>(xof.machine_reg(),
                                    xres.machine_reg());  // result in non-overflow
      GenRaw<x86_64::PorXRegXReg>(xd.machine_reg(), xof.machine_reg());
      SetVRegFull(args.rd, xd, /*q=*/true);
      return;
    }
    // size == 0b10 accumulate (64-bit signed saturating).
    FpRegister xzero = AllocZeroedSimdReg();
    if (is_sub) {
      GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PsubqXRegXReg>(xres.machine_reg(), xP.machine_reg());  // diff = a - P
      GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xP.machine_reg());  // a ^ P
      GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // a ^ diff
      GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
    } else {
      GenRaw<x86_64::MovdqaXRegXReg>(xres.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PaddqXRegXReg>(xres.machine_reg(), xP.machine_reg());  // sum = a + P
      GenRaw<x86_64::MovdqaXRegXReg>(xof.machine_reg(), xd.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xof.machine_reg(), xres.machine_reg());  // a ^ sum
      GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xP.machine_reg());
      GenRaw<x86_64::PxorXRegXReg>(xtmp.machine_reg(), xres.machine_reg());  // P ^ sum
      GenRaw<x86_64::PandXRegXReg>(xof.machine_reg(), xtmp.machine_reg());
    }
    // overflow_mask (xtmp) = all-ones per qword where xof < 0 (sign set).
    GenRaw<x86_64::MovdqaXRegXReg>(xtmp.machine_reg(), xzero.machine_reg());
    GenRaw<x86_64::PcmpgtqXRegXReg>(xtmp.machine_reg(), xof.machine_reg());
    // Either the doubled product or the accumulation can saturate.
    Register acc_qc = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(xtmp.machine_reg()));
    set_qc(std::get<0>(GenInPlace<x86_64::OrlRegReg>(product_qc, acc_qc)));
    // sat = sign(a) ^ INT64_MAX  (INT64_MIN if a<0, else INT64_MAX).
    GenRaw<x86_64::PcmpgtqXRegXReg>(xzero.machine_reg(), xd.machine_reg());  // all-ones where a<0
    FpRegister xmaxc = broadcast(uint64_t{0x7FFFFFFFFFFFFFFFULL});
    GenRaw<x86_64::PxorXRegXReg>(xzero.machine_reg(), xmaxc.machine_reg());  // xzero = sat value
    GenRaw<x86_64::PandXRegXReg>(xzero.machine_reg(), xtmp.machine_reg());  // sat in overflow lanes
    GenRaw<x86_64::PandnXRegXReg>(xtmp.machine_reg(),
                                  xres.machine_reg());  // result in non-overflow
    GenRaw<x86_64::PorXRegXReg>(xzero.machine_reg(), xtmp.machine_reg());
    SetVRegFull(args.rd, xzero, /*q=*/true);
    return;
  }

  // Widening MUL/MAC by element: SMULL/UMULL/SMLAL/UMLAL/SMLSL/UMLSL.
  // Heavy-tier mirror of lite_translator.h's widening by-element arms
  // (size=01: .4h/.8h -> .4s; size=10: .2s/.4s -> .2d). The destination is
  // always 128-bit regardless of Q — widening forms do NOT zero the upper
  // half, so SetVRegFull(rd, res, /*q=*/true) stores the full register.
  //   *MULL : Vd  = widen(Vn.selected) * widen(broadcast(Vm.lane[index]))
  //   *MLAL : Vd += widen(Vn.selected) * widen(broadcast(Vm.lane[index]))
  //   *MLSL : Vd -= widen(Vn.selected) * widen(broadcast(Vm.lane[index]))
  // Q=0 selects the low source half (Vn bytes 0..7); Q=1 selects the high
  // half (Vn bytes 8..15). Use signed word pairs for signed 16-bit inputs,
  // zero extension and PMULLD for unsigned 16-bit inputs, and PMULDQ or
  // PMULUDQ for 32-bit inputs.
  //
  // Verified encodings (ARM ARM C7.2):
  //   smull  v0.4s, v1.4h, v2.h[0] = 0x0F42A020
  //   umull  v0.4s, v1.4h, v2.h[0] = 0x2F42A020
  //   smlal  v0.4s, v1.4h, v2.h[0] = 0x0F422020
  //   smlsl  v0.4s, v1.4h, v2.h[0] = 0x0F426020
  //   smull  v0.2d, v1.2s, v2.s[0] = 0x0F82A020
  //   umlal  v0.2d, v1.2s, v2.s[0] = 0x2F822020
  if (args.opcode == Op::kSmullIdx || args.opcode == Op::kUmullIdx ||
      args.opcode == Op::kSmlalIdx || args.opcode == Op::kUmlalIdx ||
      args.opcode == Op::kSmlslIdx || args.opcode == Op::kUmlslIdx) {
    if (args.size != 0b01 && args.size != 0b10) {
      UndefinedReturningVoid();
      return;
    }
    const bool w_signed = (args.opcode == Op::kSmullIdx ||
                           args.opcode == Op::kSmlalIdx ||
                           args.opcode == Op::kSmlslIdx);
    const bool w_accum = (args.opcode == Op::kSmlalIdx ||
                          args.opcode == Op::kUmlalIdx ||
                          args.opcode == Op::kSmlslIdx ||
                          args.opcode == Op::kUmlslIdx);
    const bool w_sub = (args.opcode == Op::kSmlslIdx ||
                        args.opcode == Op::kUmlslIdx);

    const int32_t w_vn_off = GetVRegOffset(args.rn);
    const int32_t w_vm_off = GetVRegOffset(args.rm);
    const int32_t w_vd_off = GetVRegOffset(args.rd);

    FpRegister wm = AllocTempSimdReg();
    FpRegister wn = AllocTempSimdReg();
    builder_.GenGetSimd<16>(wm.machine_reg(), w_vm_off);
    builder_.GenGetSimd<16>(wn.machine_reg(), w_vn_off);
    if (args.size == 0b01) {
      if (w_signed) {
        // Duplicate each selected Vn halfword. Broadcast the dword containing
        // Vm[index], shifting its neighbor out so one factor in each pair
        // is zero. PMADDWD then gives four exact signed 16x16 products, even
        // for -32768 * -32768. The discarded product cannot overflow the sum.
        if (args.q) {
          GenRaw<x86_64::PunpckhwdXRegXReg>(wn.machine_reg(), wn.machine_reg());
        } else {
          GenRaw<x86_64::PunpcklwdXRegXReg>(wn.machine_reg(), wn.machine_reg());
        }
        const int8_t lane = static_cast<int8_t>((args.index >> 1) * 0x55);
        GenRaw<x86_64::PshufdXRegXRegImm>(wm.machine_reg(), wm.machine_reg(), lane);
        if (args.index & 1) {
          GenRaw<x86_64::PsrldXRegImm>(wm.machine_reg(), int8_t{16});
        } else {
          GenRaw<x86_64::PslldXRegImm>(wm.machine_reg(), int8_t{16});
        }
        GenRaw<x86_64::PmaddwdXRegXReg>(wn.machine_reg(), wm.machine_reg());
      } else {
        if (args.q) {
          GenRaw<x86_64::PsrldqXRegImm>(wn.machine_reg(), int8_t{8});
        }
        if (args.index >= 4) {
          GenRaw<x86_64::PsrldqXRegImm>(wm.machine_reg(), int8_t{8});
        }
        const int8_t imm = static_cast<int8_t>((args.index & 3) * 0x55);
        GenRaw<x86_64::PshuflwXRegXRegImm>(wm.machine_reg(), wm.machine_reg(), imm);
        GenRaw<x86_64::PmovzxwdXRegXReg>(wm.machine_reg(), wm.machine_reg());
        GenRaw<x86_64::PmovzxwdXRegXReg>(wn.machine_reg(), wn.machine_reg());
        GenRaw<x86_64::PmulldXRegXReg>(wn.machine_reg(), wm.machine_reg());
      }
      FpRegister w_result = wn;
      if (w_accum) {
        FpRegister wd = AllocTempSimdReg();
        builder_.GenGetSimd<16>(wd.machine_reg(), w_vd_off);
        if (w_sub) {
          GenRaw<x86_64::PsubdXRegXReg>(wd.machine_reg(), wn.machine_reg());
        } else {
          GenRaw<x86_64::PadddXRegXReg>(wd.machine_reg(), wn.machine_reg());
        }
        w_result = wd;
      }
      SetVRegFull(args.rd, w_result, /*q=*/true);
      return;
    }

    // size=10: word sources -> .2d. Broadcast Vm.s[index] across all 4 dword
    // lanes; PMULDQ/PMULUDQ read dword positions 0 and 2, so the broadcast
    // suffices. Shuffle Vn's selected pair to the two even positions.
    {
      const uint8_t i = args.index & 0b11;
      const int8_t imm = static_cast<int8_t>((i << 6) | (i << 4) | (i << 2) | i);
      GenRaw<x86_64::PshufdXRegXRegImm>(wm.machine_reg(), wm.machine_reg(), imm);
    }
    GenRaw<x86_64::PshufdXRegXRegImm>(
        wn.machine_reg(), wn.machine_reg(), static_cast<int8_t>(args.q ? 0xfa : 0x50));
    if (w_signed) {
      GenRaw<x86_64::PmuldqXRegXReg>(wn.machine_reg(), wm.machine_reg());
    } else {
      GenRaw<x86_64::PmuludqXRegXReg>(wn.machine_reg(), wm.machine_reg());
    }
    FpRegister w_result = wn;
    if (w_accum) {
      FpRegister wd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(wd.machine_reg(), w_vd_off);
      if (w_sub) {
        GenRaw<x86_64::PsubqXRegXReg>(wd.machine_reg(), wn.machine_reg());
      } else {
        GenRaw<x86_64::PaddqXRegXReg>(wd.machine_reg(), wn.machine_reg());
      }
      w_result = wd;
    }
    SetVRegFull(args.rd, w_result, /*q=*/true);
    return;
  }

  // FP by-element FMUL/FMLA/FMLS (.2S/.4S FP32 size=10, .2D FP64 size=11).
  // Heavy-tier mirror of lite_translator.h's vector FP by-element FP32/FP64
  // arm (the FMUL/FMLA/FMLS half of it): broadcast Vm.lane[index] across all
  // lanes with PSHUFD, then packed multiply (FMUL) or packed fused
  // multiply-accumulate (FMLA/FMLS, single rounding via VFMADD231P/VFNMADD231P
  // -- the same 231 RMW form and one-rounding guarantee as the three-same
  // FMLA/FMLS heavy arm above).
  //   FMUL:  Vd = Vn * broadcast(Vm.lane[index])
  //   FMULX: FMUL except (+/-0 * +/-inf) lanes return +/-2.0 (sign =
  //          sign(a) XOR sign(b)) instead of NaN -- the saturation blend
  //          lifted from lite_translator.h below.
  //   FMLA: Vd = Vd + Vn * broadcast(Vm.lane[index])   (fused, one rounding)
  //   FMLS: Vd = Vd - Vn * broadcast(Vm.lane[index])   (fused, one rounding)
  // Q=0 (.2S) zeroes Vd[127:64] via SetVRegFull's D-form merge. FP16
  // (size=00, an F16C round-trip absent from the heavy Gen inputs) still
  // bails to lite -- emit NOTHING before the bail. FMLA/FMLS require host
  // FMA; bail if absent (FMULX does not).
  //
  // Verified encodings (aarch64-linux-gnu-as -march=armv8.2-a):
  //   fmul  v0.2s, v1.2s, v2.s[0] = 0x0F829020
  //   fmul  v0.4s, v1.4s, v2.s[3] = 0x4FA29820
  //   fmla  v0.4s, v1.4s, v2.s[1] = 0x4FA21020
  //   fmls  v0.2d, v1.2d, v2.d[1] = 0x4FC25820
  //   fmla  v5.2d, v5.2d, v3.d[0] = 0x4FC310A5 (rd==rn)
  //   fmulx v0.2s, v1.2s, v2.s[0] = 0x2F829020 (U=1)
  //   fmulx v0.2d, v1.2d, v2.d[1] = 0x6FC29820
  if (args.opcode == Op::kFmul || args.opcode == Op::kFmulx ||
      args.opcode == Op::kFmla || args.opcode == Op::kFmls) {
    if (args.size != 0b10 && args.size != 0b11) {
      UndefinedReturningVoid();
      return;
    }
    const bool fp_is_double = (args.size == 0b11);
    const bool needs_fma = (args.opcode == Op::kFmla || args.opcode == Op::kFmls);
    if (needs_fma && !host_platform::kHasFMA) {
      UndefinedReturningVoid();
      return;
    }
    const int32_t fp_vn_off =
        GetVRegOffset(args.rn);
    const int32_t fp_vm_off =
        GetVRegOffset(args.rm);
    const int32_t fp_vd_off =
        GetVRegOffset(args.rd);

    FpRegister fxn = AllocTempSimdReg();
    FpRegister fxm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(fxn.machine_reg(), fp_vn_off);
    builder_.GenGetSimd<16>(fxm.machine_reg(), fp_vm_off);

    // Broadcast Vm.lane[index] across all lanes.
    if (fp_is_double) {
      // FP64: index 0 -> 0x44 (copies low qword), index 1 -> 0xEE (high qword).
      const int8_t imm =
          (args.index == 0) ? int8_t{0x44} : int8_t{static_cast<int8_t>(0xEEu)};
      GenRaw<x86_64::PshufdXRegXRegImm>(fxm.machine_reg(), fxm.machine_reg(), imm);
    } else {
      const uint8_t i = args.index & 0b11;
      const int8_t imm = static_cast<int8_t>((i << 6) | (i << 4) | (i << 2) | i);
      GenRaw<x86_64::PshufdXRegXRegImm>(fxm.machine_reg(), fxm.machine_reg(), imm);
    }

    FpRegister fp_result = fxn;
    if (args.opcode == Op::kFmul) {
      if (fp_is_double) {
        GenRaw<x86_64::MulpdXRegXReg>(fxn.machine_reg(), fxm.machine_reg());
      } else {
        GenRaw<x86_64::MulpsXRegXReg>(fxn.machine_reg(), fxm.machine_reg());
      }
    } else if (args.opcode == Op::kFmulx) {
      // FMULX = FMUL except (+/-0 * +/-inf) lanes return +/-2.0 (sign =
      // sign(a) XOR sign(broadcast_b)).  Line-by-line lift of
      // lite_translator.h's by-element FMULX saturation blend on top of the
      // already-broadcast Vm lane (fxm):
      //   mul         = a * broadcast_b
      //   mul_unord   = cmpunord(mul, mul)        (-1/lane if mul is NaN)
      //   input_unord = cmpunord(a, broadcast_b)  (-1/lane if a or b NaN)
      //   special     = mul_unord AND NOT input_unord  (exactly +-0*+-inf)
      //   two_signed  = ((a XOR broadcast_b) AND sign_mask) OR bits(+2.0)
      //   result      = (mul AND NOT special) OR (two_signed AND special)
      FpRegister mul = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(mul.machine_reg(), fxn.machine_reg());
      if (fp_is_double) {
        GenRaw<x86_64::MulpdXRegXReg>(mul.machine_reg(), fxm.machine_reg());
      } else {
        GenRaw<x86_64::MulpsXRegXReg>(mul.machine_reg(), fxm.machine_reg());
      }
      // mul_unord = cmpunord(mul, mul).
      FpRegister mul_unord = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(mul_unord.machine_reg(), mul.machine_reg());
      if (fp_is_double) {
        GenRaw<x86_64::CmpunordpdXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
      } else {
        GenRaw<x86_64::CmpunordpsXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
      }
      // special = input_unord = cmpunord(a, broadcast_b), then
      // special = mul_unord AND NOT input_unord (Pandn writes (NOT dst) AND src).
      FpRegister special = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(special.machine_reg(), fxn.machine_reg());
      if (fp_is_double) {
        GenRaw<x86_64::CmpunordpdXRegXReg>(special.machine_reg(), fxm.machine_reg());
      } else {
        GenRaw<x86_64::CmpunordpsXRegXReg>(special.machine_reg(), fxm.machine_reg());
      }
      GenRaw<x86_64::PandnXRegXReg>(special.machine_reg(), mul_unord.machine_reg());
      // two_signed: reuse fxn as (a XOR broadcast_b); reuse mul_unord as the
      // per-lane sign mask (all-ones << 31/63).  Bitwise XOR == XORPS/XORPD.
      GenRaw<x86_64::PxorXRegXReg>(fxn.machine_reg(), fxm.machine_reg());
      GenRaw<x86_64::PcmpeqdXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
      if (fp_is_double) {
        GenRaw<x86_64::PsllqXRegImm>(mul_unord.machine_reg(), int8_t{63});
      } else {
        GenRaw<x86_64::PslldXRegImm>(mul_unord.machine_reg(), int8_t{31});
      }
      GenRaw<x86_64::PandXRegXReg>(fxn.machine_reg(), mul_unord.machine_reg());
      // Broadcast bits of +2.0 into all lanes (FP64: 0x4000000000000000 per
      // qword; FP32: 0x40000000 per dword = 0x4000000040000000 per qword).
      FpRegister two = AllocTempSimdReg();
      {
        const uint64_t pat = fp_is_double ? uint64_t{0x4000000000000000ULL}
                                          : uint64_t{0x4000000040000000ULL};
        Register gr =
            std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(pat)));
        GenRaw<x86_64::MovqXRegReg>(two.machine_reg(), gr);
        GenRaw<x86_64::PinsrqXRegRegImm>(two.machine_reg(), gr, int8_t{1});
      }
      GenRaw<x86_64::PorXRegXReg>(fxn.machine_reg(), two.machine_reg());
      // fxn now holds +/-2.0 per lane.  Blend:
      //   result = (mul AND NOT special) OR (+/-2.0 AND special).
      GenRaw<x86_64::PandXRegXReg>(fxn.machine_reg(), special.machine_reg());
      GenRaw<x86_64::PandnXRegXReg>(special.machine_reg(), mul.machine_reg());
      GenRaw<x86_64::PorXRegXReg>(special.machine_reg(), fxn.machine_reg());
      fp_result = special;
    } else {
      FpRegister fxd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(fxd.machine_reg(), fp_vd_off);
      if (args.opcode == Op::kFmla) {
        if (fp_is_double) {
          GenRaw<x86_64::Vfmadd231pdXRegXRegXReg>(
              fxd.machine_reg(), fxn.machine_reg(), fxm.machine_reg());
        } else {
          GenRaw<x86_64::Vfmadd231psXRegXRegXReg>(
              fxd.machine_reg(), fxn.machine_reg(), fxm.machine_reg());
        }
      } else {
        // FMLS: Vd = Vd + (-Vn)*Vm -- single fused rounding.
        if (fp_is_double) {
          GenRaw<x86_64::Vfnmadd231pdXRegXRegXReg>(
              fxd.machine_reg(), fxn.machine_reg(), fxm.machine_reg());
        } else if (args.q) {
          EmitFmaFlush(args.rd, fxd, fxn, fxm, kFmls4S);
        } else {
          GenRaw<x86_64::Vfnmadd231psXRegXRegXReg>(
              fxd.machine_reg(), fxn.machine_reg(), fxm.machine_reg());
        }
      }
      fp_result = fxd;
    }
    SetVRegFull(args.rd, fp_result, args.q);
    return;
  }

  // SQDMULH/SQRDMULH by element (size=01 .4h/.8h, size=10 .2s/.4s): the
  // three-same recipe (EmitSqdmulhVec) against the broadcast of Vm.lane[index].
  if (args.opcode == Op::kSqdmulhIdx || args.opcode == Op::kSqrdmulhIdx) {
    const bool is_round = (args.opcode == Op::kSqrdmulhIdx);
    if (!SqdmulhVecSupported(args.size, is_round)) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), GetVRegOffset(args.rn));
    builder_.GenGetSimd<16>(xm.machine_reg(), GetVRegOffset(args.rm));
    EmitBroadcastVmLane(xm, args.size == 0b01, args.index);
    SetVRegFull(args.rd, EmitSqdmulhVec(xn, xm, args.size, is_round, args.q), args.q);
    return;
  }

  if (args.opcode != Op::kMul && args.opcode != Op::kMla &&
      args.opcode != Op::kMls) {
    UndefinedReturningVoid();
    return;
  }
  if (args.size != 0b01 && args.size != 0b10) {
    UndefinedReturningVoid();
    return;
  }
  const bool is_halfword = (args.size == 0b01);

  const int32_t vn_off = GetVRegOffset(args.rn);
  const int32_t vm_off = GetVRegOffset(args.rm);
  const int32_t vd_off = GetVRegOffset(args.rd);

  FpRegister xn = AllocTempSimdReg();
  FpRegister xm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
  builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);

  EmitBroadcastVmLane(xm, is_halfword, args.index);

  FpRegister result = xn;
  if (args.opcode == Op::kMul) {
    if (is_halfword) {
      GenRaw<x86_64::PmullwXRegXReg>(xn.machine_reg(), xm.machine_reg());
    } else {
      GenRaw<x86_64::PmulldXRegXReg>(xn.machine_reg(), xm.machine_reg());
    }
  } else {
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
    if (is_halfword) {
      GenRaw<x86_64::PmullwXRegXReg>(xn.machine_reg(), xm.machine_reg());
    } else {
      GenRaw<x86_64::PmulldXRegXReg>(xn.machine_reg(), xm.machine_reg());
    }
    if (args.opcode == Op::kMla) {
      if (is_halfword) {
        GenRaw<x86_64::PaddwXRegXReg>(xd.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PadddXRegXReg>(xd.machine_reg(), xn.machine_reg());
      }
    } else {
      if (is_halfword) {
        GenRaw<x86_64::PsubwXRegXReg>(xd.machine_reg(), xn.machine_reg());
      } else {
        GenRaw<x86_64::PsubdXRegXReg>(xd.machine_reg(), xn.machine_reg());
      }
    }
    result = xd;
  }

  SetVRegFull(args.rd, result, args.q);
}

void HeavyOptimizerFrontend::AdvSimdScalarXIndexedElement(const Decoder::AdvSimdScalarXIdxArgs& args) {
  if (!success()) {
    return;
  }
  using Op = Decoder::AdvSimdScalarXIdxOpcode;
  // Scalar by-element FP FMUL/FMULX/FMLA/FMLS (size=10 FP32, size=11 FP64).
  // Heavy-tier mirror of the vector FP by-element arm restricted to lane 0:
  // broadcast Vm.lane[index], multiply / fused multiply-accumulate on lane 0,
  // and commit via SetVRegScalar (zeroing Vd above the result lane). FP16
  // (size=00, F16C round-trip) and the saturating scalar-by-element forms
  // (SQDMULH/SQRDMULH/SQDMULL/SQRDMLAH/SQRDMLSH) bail to lite — emit NOTHING
  // before a bail. FMLA/FMLS require host FMA (FMULX does not).
  if (args.opcode != Op::kFmul && args.opcode != Op::kFmulx &&
      args.opcode != Op::kFmla && args.opcode != Op::kFmls) {
    UndefinedReturningVoid();
    return;
  }
  if (args.size != 0b10 && args.size != 0b11) {
    UndefinedReturningVoid();
    return;
  }
  const bool is_double = (args.size == 0b11);
  const bool needs_fma = (args.opcode == Op::kFmla || args.opcode == Op::kFmls);
  if (needs_fma && !host_platform::kHasFMA) {
    UndefinedReturningVoid();
    return;
  }
  FpRegister xn = AllocTempSimdReg();
  FpRegister xm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), GetVRegOffset(args.rn));
  builder_.GenGetSimd<16>(xm.machine_reg(), GetVRegOffset(args.rm));
  // Broadcast Vm.lane[index] across all lanes.
  if (is_double) {
    const int8_t imm =
        (args.index == 0) ? int8_t{0x44} : int8_t{static_cast<int8_t>(0xEEu)};
    GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), imm);
  } else {
    const uint8_t i = args.index & 0b11;
    const int8_t imm = static_cast<int8_t>((i << 6) | (i << 4) | (i << 2) | i);
    GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), imm);
  }
  FpRegister result = xn;
  if (args.opcode == Op::kFmul) {
    if (is_double)
      GenRaw<x86_64::MulpdXRegXReg>(xn.machine_reg(), xm.machine_reg());
    else
      GenRaw<x86_64::MulpsXRegXReg>(xn.machine_reg(), xm.machine_reg());
  } else if (args.opcode == Op::kFmulx) {
    // FMULX = FMUL except (+/-0 * +/-inf) lanes return +/-2.0 (sign =
    // sign(a) XOR sign(b)). Line-by-line lift of the vector by-element FMULX
    // saturation blend on top of the already-broadcast Vm lane (xm).
    FpRegister mul = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(mul.machine_reg(), xn.machine_reg());
    if (is_double)
      GenRaw<x86_64::MulpdXRegXReg>(mul.machine_reg(), xm.machine_reg());
    else
      GenRaw<x86_64::MulpsXRegXReg>(mul.machine_reg(), xm.machine_reg());
    FpRegister mul_unord = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(mul_unord.machine_reg(), mul.machine_reg());
    if (is_double)
      GenRaw<x86_64::CmpunordpdXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
    else
      GenRaw<x86_64::CmpunordpsXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
    FpRegister special = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(special.machine_reg(), xn.machine_reg());
    if (is_double)
      GenRaw<x86_64::CmpunordpdXRegXReg>(special.machine_reg(), xm.machine_reg());
    else
      GenRaw<x86_64::CmpunordpsXRegXReg>(special.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PandnXRegXReg>(special.machine_reg(), mul_unord.machine_reg());
    // two_signed: reuse xn as (a XOR b); reuse mul_unord as the sign mask.
    GenRaw<x86_64::PxorXRegXReg>(xn.machine_reg(), xm.machine_reg());
    GenRaw<x86_64::PcmpeqdXRegXReg>(mul_unord.machine_reg(), mul_unord.machine_reg());
    if (is_double)
      GenRaw<x86_64::PsllqXRegImm>(mul_unord.machine_reg(), int8_t{63});
    else
      GenRaw<x86_64::PslldXRegImm>(mul_unord.machine_reg(), int8_t{31});
    GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), mul_unord.machine_reg());
    FpRegister two = AllocTempSimdReg();
    {
      const uint64_t pat = is_double ? uint64_t{0x4000000000000000ULL}
                                     : uint64_t{0x4000000040000000ULL};
      Register gr = std::get<0>(Gen<x86_64::MovqRegImm>(static_cast<int64_t>(pat)));
      GenRaw<x86_64::MovqXRegReg>(two.machine_reg(), gr);
      GenRaw<x86_64::PinsrqXRegRegImm>(two.machine_reg(), gr, int8_t{1});
    }
    GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), two.machine_reg());
    // Blend: result = (mul AND NOT special) OR (+/-2.0 AND special).
    GenRaw<x86_64::PandXRegXReg>(xn.machine_reg(), special.machine_reg());
    GenRaw<x86_64::PandnXRegXReg>(special.machine_reg(), mul.machine_reg());
    GenRaw<x86_64::PorXRegXReg>(special.machine_reg(), xn.machine_reg());
    result = special;
  } else {
    FpRegister xd = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xd.machine_reg(), GetVRegOffset(args.rd));
    if (args.opcode == Op::kFmla) {
      if (is_double)
        GenRaw<x86_64::Vfmadd231pdXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
      else
        GenRaw<x86_64::Vfmadd231psXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
    } else {  // FMLS: Vd = Vd + (-Vn)*Vm, single fused rounding.
      if (is_double)
        GenRaw<x86_64::Vfnmadd231pdXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
      else
        GenRaw<x86_64::Vfnmadd231psXRegXRegXReg>(
            xd.machine_reg(), xn.machine_reg(), xm.machine_reg());
    }
    result = xd;
  }
  SetVRegScalar(args.rd, result, is_double);
}

// EXT Vd.<T>, Vn.<T>, Vm.<T>, #index — extract a vector from the byte-wise
// concatenation Vm:Vn (Vn is the low half) starting at byte `index`. Mirrors
// lite_translator.h::AdvSimdExtract: for the 8-byte form (Q=0) PUNPCKLQDQ
// packs Vn.low64 into bytes 0..7 and Vm.low64 into bytes 8..15 so a single
// PSRLDQ walks a contiguous 16-byte window; the 16-byte form (Q=1) is PALIGNR,
// or PSHUFD if it rotates the 32-bit lanes of one register. The
// index-out-of-range cases (imm4[3]=1 for Q=0, index>=16 for Q=1) are
// UNDEFINED and bail, matching the lite tier.
void HeavyOptimizerFrontend::AdvSimdExtract(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t index, bool q) {
  if (!success()) {
    return;
  }
  const int32_t vn_off = GetVRegOffset(rn);
  const int32_t vm_off = GetVRegOffset(rm);
  if (!q) {
    // 64-bit form: 8-byte window, index 0..7 (imm4[3] set is UNDEFINED).
    if (index >= 8) {
      UndefinedReturningVoid();
      return;
    }
    FpRegister xn = AllocTempSimdReg();
    FpRegister xm = AllocTempSimdReg();
    builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
    builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
    // Concatenate Vn.low64 (bytes 0..7) with Vm.low64 (bytes 8..15); the
    // upper 64 of Vn/Vm never participate in the Q=0 window.
    GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
    if (index != 0) {
      GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), static_cast<int8_t>(index));
    }
    // The wanted 8-byte window sits in the low 64 bits; SetVRegFull(q=false)
    // zero-extends the upper 64.
    SetVRegFull(rd, xn, /*q=*/false);
    return;
  }
  // 128-bit form: 16-byte window, index 0..15.
  FpRegister xn = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
  if (index == 0) {
    SetVRegFull(rd, xn, /*q=*/true);
    return;
  }
  if (index >= 16) {
    UndefinedReturningVoid();
    return;
  }
  if (rn == rm && index % 4 == 0) {
    // Two copies of the lane numbers 3, 2, 1, 0.
    const int lanes = 0b11'10'01'00'11'10'01'00 >> (index / 2);
    GenRaw<x86_64::PshufdXRegXRegImm>(
        xn.machine_reg(), xn.machine_reg(), static_cast<int8_t>(lanes));
    SetVRegFull(rd, xn, /*q=*/true);
    return;
  }
  FpRegister xm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);
  if (host_platform::kHasAVX) {
    // Keep both halves live. Sliding windows often reuse this pair at
    // several offsets. A separate destination avoids copying Vm each time.
    FpRegister result{std::get<0>(Gen<x86_64::VpalignrXRegXRegXRegImm>(
        xm.machine_reg(), xn.machine_reg(), static_cast<int8_t>(index)))};
    SetVRegFull(rd, result, /*q=*/true);
    return;
  }
  if (host_platform::kHasSSSE3) {
    GenRaw<x86_64::PalignrXRegXRegImm>(
        xm.machine_reg(), xn.machine_reg(), static_cast<int8_t>(index));
    SetVRegFull(rd, xm, /*q=*/true);
    return;
  }
  // result = (Vn >> index bytes) | (Vm << (16-index) bytes).
  GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), static_cast<int8_t>(index));
  GenRaw<x86_64::PslldqXRegImm>(xm.machine_reg(), static_cast<int8_t>(16 - index));
  GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), xm.machine_reg());
  SetVRegFull(rd, xn, /*q=*/true);
}

// ZIP1/ZIP2, UZP1/UZP2, TRN1/TRN2 vector permute — heavy-tier mirror of
// lite_translator.h::AdvSimdPermute. Register-domain-pure, straight-line SSE:
//   ZIP  -> PUNPCKL/H{bw,wd,dq,qdq} (interleave lower/upper halves)
//   UZP  -> PACKUSWB/PACKUSDW (byte/halfword) or SHUFPS (word); .2D == ZIP.2D
//   TRN  -> PSHUFB + POR with materialized per-byte masks (byte/halfword) or
//           PSHUFD + PUNPCKLDQ (word); .2D == ZIP.2D
// opcode (3 bits, from Decoder::DecodeAdvSimd): 001=UZP1 010=TRN1 011=ZIP1
// 101=UZP2 110=TRN2 111=ZIP2 (same encoding the lite tier consumes).
// SetVRegFull(q=false) zeroes Vd[127:64], so no manual upper-zero tail is
// needed (unlike the lite path). Q=0 .2D is reserved and bails; unknown
// opcodes bail. The emulator host always has SSE4.1 (matching the sibling
// USHLL/widening handlers, which use PACKUSDW/PMOVZX unguarded), so the
// UZP .8H PACKUSDW form is not host-gated here.
void HeavyOptimizerFrontend::AdvSimdPermute(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t size, uint8_t opcode, bool q) {
  if (!success()) {
    return;
  }
  const bool is_zip = (opcode == 0b011 || opcode == 0b111);
  const bool is_uzp = (opcode == 0b001 || opcode == 0b101);
  const bool is_trn = (opcode == 0b010 || opcode == 0b110);
  if (!is_zip && !is_uzp && !is_trn) {
    UndefinedReturningVoid();
    return;
  }
  if (size > 0b11) {
    UndefinedReturningVoid();
    return;
  }
  // Q=0 .2D is reserved by the ARM ARM (encoding restricted).
  if (!q && size == 0b11) {
    UndefinedReturningVoid();
    return;
  }
  const int32_t vn_off = GetVRegOffset(rn);
  const int32_t vm_off = GetVRegOffset(rm);
  FpRegister xn = AllocTempSimdReg();
  FpRegister xm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
  builder_.GenGetSimd<16>(xm.machine_reg(), vm_off);

  if (is_zip) {
    const bool is_zip2 = (opcode == 0b111);
    if (!q && is_zip2) {
      // Shift each source right by 4 bytes so the (originally upper-half)
      // bytes 4..7 land at positions 0..3; PUNPCKL then picks them up.
      GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{4});
      GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{4});
    }
    if (q && is_zip2) {
      switch (size) {
        case 0b00:
          GenRaw<x86_64::PunpckhbwXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PunpckhwdXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
        case 0b10:
          GenRaw<x86_64::PunpckhdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
        case 0b11:
          GenRaw<x86_64::PunpckhqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
      }
    } else {
      switch (size) {
        case 0b00:
          GenRaw<x86_64::PunpcklbwXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
        case 0b01:
          GenRaw<x86_64::PunpcklwdXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
        case 0b10:
          GenRaw<x86_64::PunpckldqXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
        case 0b11:
          GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
          break;
      }
    }
  } else if (is_uzp) {
    const bool is_uzp2 = (opcode == 0b101);
    if (!q) {
      // Combine the lower 8 bytes of Vn and Vm into xn = [vn_lo | vm_lo] so
      // subsequent PACKUS/SHUFPS consumes a single source; the Q=0 tail then
      // discards the duplicated high half.
      GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
    }
    switch (size) {
      case 0b00: {  // .16B (q=1) or .8B (q=0). PACKUSWB.
        if (is_uzp2) {
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), int8_t{8});
        } else {
          GenRaw<x86_64::PsllwXRegImm>(xn.machine_reg(), int8_t{8});
          GenRaw<x86_64::PsrlwXRegImm>(xn.machine_reg(), int8_t{8});
        }
        if (q) {
          if (is_uzp2) {
            GenRaw<x86_64::PsrlwXRegImm>(xm.machine_reg(), int8_t{8});
          } else {
            GenRaw<x86_64::PsllwXRegImm>(xm.machine_reg(), int8_t{8});
            GenRaw<x86_64::PsrlwXRegImm>(xm.machine_reg(), int8_t{8});
          }
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PackuswbXRegXReg>(xn.machine_reg(), xn.machine_reg());
        }
        break;
      }
      case 0b01: {  // .8H (q=1) or .4H (q=0). PACKUSDW (SSE4.1).
        if (is_uzp2) {
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), int8_t{16});
        } else {
          GenRaw<x86_64::PslldXRegImm>(xn.machine_reg(), int8_t{16});
          GenRaw<x86_64::PsrldXRegImm>(xn.machine_reg(), int8_t{16});
        }
        if (q) {
          if (is_uzp2) {
            GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), int8_t{16});
          } else {
            GenRaw<x86_64::PslldXRegImm>(xm.machine_reg(), int8_t{16});
            GenRaw<x86_64::PsrldXRegImm>(xm.machine_reg(), int8_t{16});
          }
          GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PackusdwXRegXReg>(xn.machine_reg(), xn.machine_reg());
        }
        break;
      }
      case 0b10: {  // .4S (q=1) or .2S (q=0). SHUFPS.
        const int8_t imm =
            is_uzp2 ? static_cast<int8_t>(0xDD) : static_cast<int8_t>(0x88);
        if (q) {
          GenRaw<x86_64::ShufpsXRegXRegImm>(xn.machine_reg(), xm.machine_reg(), imm);
        } else {
          // xn already holds [vn_lo | vm_lo] from PUNPCKLQDQ above.
          GenRaw<x86_64::ShufpsXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), imm);
        }
        break;
      }
      case 0b11: {  // .2D (q=1 only; q=0 caught above).
        // UZP1.2D == ZIP1.2D, UZP2.2D == ZIP2.2D (2-lane coincidence).
        if (is_uzp2) {
          GenRaw<x86_64::PunpckhqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
      }
    }
  } else {  // is_trn
    const bool is_trn2 = (opcode == 0b110);
    switch (size) {
      case 0b00:
      case 0b01: {
        // .16B/.8B and .8H/.4H use PSHUFB + POR with precomputed per-byte
        // masks (0x80 mask byte renders as 0 in PSHUFB). mask_n picks the
        // wanted Vn bytes into even output positions; mask_m picks Vm bytes
        // into odd positions; POR combines. Q=0 forms reuse the Q=1 masks —
        // the shared Q=0 upper-zero (SetVRegFull) discards bytes 8..15.
        int64_t mask_n_lo, mask_n_hi, mask_m_lo, mask_m_hi;
        if (size == 0b00) {
          if (is_trn2) {
            mask_n_lo = static_cast<int64_t>(0x8007800580038001LL);
            mask_n_hi = static_cast<int64_t>(0x800F800D800B8009LL);
            mask_m_lo = static_cast<int64_t>(0x0780058003800180LL);
            mask_m_hi = static_cast<int64_t>(0x0F800D800B800980LL);
          } else {
            mask_n_lo = static_cast<int64_t>(0x8006800480028000LL);
            mask_n_hi = static_cast<int64_t>(0x800E800C800A8008LL);
            mask_m_lo = static_cast<int64_t>(0x0680048002800080LL);
            mask_m_hi = static_cast<int64_t>(0x0E800C800A800880LL);
          }
        } else {  // size == 0b01: halfword granularity.
          if (is_trn2) {
            mask_n_lo = static_cast<int64_t>(0x8080070680800302LL);
            mask_n_hi = static_cast<int64_t>(0x80800F0E80800B0ALL);
            mask_m_lo = static_cast<int64_t>(0x0706808003028080LL);
            mask_m_hi = static_cast<int64_t>(0x0F0E80800B0A8080LL);
          } else {
            mask_n_lo = static_cast<int64_t>(0x8080050480800100LL);
            mask_n_hi = static_cast<int64_t>(0x80800D0C80800908LL);
            mask_m_lo = static_cast<int64_t>(0x0504808001008080LL);
            mask_m_hi = static_cast<int64_t>(0x0D0C808009088080LL);
          }
        }
        FpRegister mask_n = AllocTempSimdReg();
        FpRegister mask_m = AllocTempSimdReg();
        GenRaw<x86_64::MovqXRegReg>(mask_n.machine_reg(), GetImm(static_cast<uint64_t>(mask_n_lo)));
        GenRaw<x86_64::PinsrqXRegRegImm>(
            mask_n.machine_reg(), GetImm(static_cast<uint64_t>(mask_n_hi)), int8_t{1});
        GenRaw<x86_64::MovqXRegReg>(mask_m.machine_reg(), GetImm(static_cast<uint64_t>(mask_m_lo)));
        GenRaw<x86_64::PinsrqXRegRegImm>(
            mask_m.machine_reg(), GetImm(static_cast<uint64_t>(mask_m_hi)), int8_t{1});
        GenRaw<x86_64::PshufbXRegXReg>(xn.machine_reg(), mask_n.machine_reg());
        GenRaw<x86_64::PshufbXRegXReg>(xm.machine_reg(), mask_m.machine_reg());
        GenRaw<x86_64::PorXRegXReg>(xn.machine_reg(), xm.machine_reg());
        break;
      }
      case 0b10: {  // .4S (q=1) or .2S (q=0).
        if (!q) {
          // TRN1.2S == ZIP1.2S = [s1[0], s2[0]]; TRN2.2S == ZIP2.2S =
          // [s1[1], s2[1]] (PSRLDQ-4 prelude pulls lane 1 down to 0).
          if (is_trn2) {
            GenRaw<x86_64::PsrldqXRegImm>(xn.machine_reg(), int8_t{4});
            GenRaw<x86_64::PsrldqXRegImm>(xm.machine_reg(), int8_t{4});
          }
          GenRaw<x86_64::PunpckldqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          // PSHUFD imm 0x88 (even) / 0xDD (odd) collapses each source's
          // wanted dwords into both halves; PUNPCKLDQ interleaves the lows:
          //   res = [s1[0], s2[0], s1[2], s2[2]] = TRN1.4S (0x88), etc.
          const int8_t imm = is_trn2 ? static_cast<int8_t>(0xDD)
                                     : static_cast<int8_t>(0x88);
          GenRaw<x86_64::PshufdXRegXRegImm>(xn.machine_reg(), xn.machine_reg(), imm);
          GenRaw<x86_64::PshufdXRegXRegImm>(xm.machine_reg(), xm.machine_reg(), imm);
          GenRaw<x86_64::PunpckldqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
      }
      case 0b11: {  // .2D (q=1 only; q=0 caught above).
        // TRN1.2D == ZIP1.2D, TRN2.2D == ZIP2.2D (2-lane coincidence).
        if (is_trn2) {
          GenRaw<x86_64::PunpckhqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        } else {
          GenRaw<x86_64::PunpcklqdqXRegXReg>(xn.machine_reg(), xm.machine_reg());
        }
        break;
      }
    }
  }

  SetVRegFull(rd, xn, q);
}

void HeavyOptimizerFrontend::AdvSimdTableLookup(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t len, uint8_t op, bool q) {
  if (!success()) {
    return;
  }
  // Saturating +0x70 preserves the low nibble for indices 0..15 and sets
  // PSHUFB's zero bit for every other byte, including 0xff. Subtracting
  // 16 modulo 256 per table wraps earlier hits into the miss range.
  const auto idx = AllocTempSimdReg().machine_reg();
  const auto bias = AllocTempSimdReg().machine_reg();
  const auto step = AllocTempSimdReg().machine_reg();
  const auto mask = AllocTempSimdReg().machine_reg();
  const auto part = AllocTempSimdReg().machine_reg();
  const auto acc = AllocTempSimdReg();
  auto broadcast = [&](auto dst, uint8_t byte) {
    GenRaw<x86_64::MovqXRegReg>(dst, GetImm(uint64_t{0x0101010101010101ULL} * byte));
    GenRaw<x86_64::PunpcklqdqXRegXReg>(dst, dst);
  };
  builder_.GenGetSimd<16>(idx, GetVRegOffset(rm));
  if (op) {
    // TBX preserves Vd only where the original index exceeds the last byte.
    broadcast(mask, 16 * (len + 1) - 1);
    GenRaw<x86_64::PminubXRegXReg>(mask, idx);
    GenRaw<x86_64::PcmpeqbXRegXReg>(mask, idx);
    builder_.GenGetSimd<16>(part, GetVRegOffset(rd));
    GenRaw<x86_64::PandnXRegXReg>(mask, part);
    GenRaw<x86_64::MovdqaXRegXReg>(acc.machine_reg(), mask);
  }
  broadcast(bias, 0x70);
  if (len) {
    broadcast(step, 16);
  }
  for (uint8_t r = 0; r <= len; ++r) {
    if (r) {
      GenRaw<x86_64::PsubbXRegXReg>(idx, step);
    }
    const auto selector = r == len ? idx : mask;
    if (r != len) {
      GenRaw<x86_64::MovdqaXRegXReg>(mask, idx);
    }
    GenRaw<x86_64::PaddusbXRegXReg>(selector, bias);
    const auto dst = (op || r) ? part : acc.machine_reg();
    builder_.GenGetSimd<16>(dst, GetVRegOffset((rn + r) & 31));
    GenRaw<x86_64::PshufbXRegXReg>(dst, selector);
    if (op || r) {
      GenRaw<x86_64::PorXRegXReg>(acc.machine_reg(), part);
    }
  }
  SetVRegFull(rd, acc, q);
}

// AdvSIMD load/store multiple structures. Wave 1 covers the NON-interleaved
// contiguous form (LD1/ST1 with 1..4 registers): a plain bulk transfer of
// num_regs consecutive 16-byte (Q=1) or 8-byte (Q=0) vectors between guest
// memory [Xn{, offset}] and V[rt .. rt+num_regs-1], with optional post-index
// writeback (immediate = num_regs*vec_bytes, or register Xm). Each memory
// access is the unaligned MOVDQU/MOVSD form wrapped in a recovery block so a
// host fault reaches the guest signal handler; the 16-byte-aligned V[] slots
// use GenGetSimd/GenSetSimd (MOVDQA). The Q=0 load uses MOVSD reg<-mem, which
// zero-extends the upper 64 bits (D-register semantics). The interleaved
// LD2/LD3/LD4 / ST2/ST3/ST4 move the same whole chunks and de-/interleave
// them in XMM registers with PSHUFB (below). Same results as
// lite_translator.h::AdvSimdMultiStruct, which moves the interleaved forms
// element by element.
void HeavyOptimizerFrontend::AdvSimdMultiStruct(uint8_t rt,
                                                uint8_t rn,
                                                uint8_t num_regs,
                                                uint8_t size,
                                                bool q,
                                                bool is_store,
                                                bool postindex,
                                                uint8_t rm,
                                                bool is_interleaved) {
  if (!success()) {
    return;
  }
  const int32_t vec_bytes = q ? 16 : 8;

  // De-interleaving LD2/LD3/LD4 / interleaving ST2/ST3/ST4 (multiple-structure
  // form): memory holds num_regs * (vec_bytes/esize) elements laid out
  // structure-major, element e in memory belonging to register (e % num_regs),
  // lane (e / num_regs). The guest memory moves as whole 16-byte chunks
  // (MOVDQU, or MOVSD for an 8-byte tail, each with a recovery block), and
  // PSHUFB with the GetStructPermuteMasks masks moves the bytes between chunks
  // and registers; POR combines the parts. A load writes no V register until
  // every chunk is read, and a store reads every V register before it writes.
  // The v[] register accesses stay full-width (GenGetSimd<16>/GenSetSimd<16>)
  // so the optimizer's 16-byte store/load forwarding on a v[] slot is never
  // split by a narrow sub-lane access (see the UMOV/INS-element note above).
  // Exact for every (num_regs, esize, Q) combo.
  if (is_interleaved) {
    if (num_regs < 2 || num_regs > 4) {
      UndefinedReturningVoid();
      return;
    }
    if (size > 3) {
      UndefinedReturningVoid();
      return;
    }
    const int total_bytes = StructTotalBytes(num_regs, q);
    const int num_chunks = (total_bytes + 15) / 16;
    const auto& masks = GetStructPermuteMasks(is_store, num_regs, size, q);

    Register ibase_orig = (rn == 31) ? GetSp() : GetReg(rn);
    Register ibase = ApplyTbi(ibase_orig);

    // Returns `src` permuted by mask (r, j), or nullopt when the mask moves no
    // byte. `src` itself is kept.
    auto permute = [&](FpRegister src, int r, int j) -> std::optional<FpRegister> {
      const auto& mask = masks[r * kStructMaxChunks + j];
      if (!mask.used) {
        return std::nullopt;
      }
      FpRegister part = AllocTempSimdReg();
      GenRaw<x86_64::MovdqaXRegXReg>(part.machine_reg(), src.machine_reg());
      Register mask_addr = GetImm(reinterpret_cast<uint64_t>(mask.bytes));
      FpRegister xmask{std::get<0>(Gen<x86_64::MovdqaXRegOp>({.base = mask_addr, .disp = 0}))};
      GenRaw<x86_64::PshufbXRegXReg>(part.machine_reg(), xmask.machine_reg());
      return part;
    };
    auto combine = [&](std::optional<FpRegister>& acc, std::optional<FpRegister> part) {
      if (!part) {
        return;
      }
      if (!acc) {
        acc = part;
      } else {
        GenRaw<x86_64::PorXRegXReg>(acc->machine_reg(), part->machine_reg());
      }
    };

    if (is_store) {
      FpRegister vregs[kStructMaxRegs];
      for (uint8_t r = 0; r < num_regs; r++) {
        vregs[r] = AllocTempSimdReg();
        builder_.GenGetSimd<16>(vregs[r].machine_reg(), GetVRegOffset((rt + r) & 31));
      }
      for (int j = 0; j < num_chunks; j++) {
        std::optional<FpRegister> chunk;
        for (uint8_t r = 0; r < num_regs; r++) {
          combine(chunk, permute(vregs[r], r, j));
        }
        CHECK(chunk.has_value());
        const int32_t mem_off = 16 * j;
        if (total_bytes - mem_off >= 16) {
          GenRaw<x86_64::MovdquOpXReg>({.base = ibase, .disp = mem_off}, chunk->machine_reg());
        } else {
          GenRaw<x86_64::MovsdOpXReg>({.base = ibase, .disp = mem_off}, chunk->machine_reg());
        }
        GenRecoveryBlockForLastInsn();
      }
    } else {
      FpRegister chunks[kStructMaxChunks];
      for (int j = 0; j < num_chunks; j++) {
        const int32_t mem_off = 16 * j;
        // MOVSD reg<-mem loads the 8-byte tail and zeroes the upper half.
        chunks[j] =
            total_bytes - mem_off >= 16
                ? FpRegister{std::get<0>(
                      Gen<x86_64::MovdquXRegOp>({.base = ibase, .disp = mem_off}))}
                : FpRegister{std::get<0>(
                      Gen<x86_64::MovsdXRegOp>({.base = ibase, .disp = mem_off}))};
        GenRecoveryBlockForLastInsn();
      }
      for (uint8_t r = 0; r < num_regs; r++) {
        std::optional<FpRegister> value;
        for (int j = 0; j < num_chunks; j++) {
          combine(value, permute(chunks[j], r, j));
        }
        CHECK(value.has_value());
        builder_.GenSetSimd<16>(GetVRegOffset((rt + r) & 31), value->machine_reg());
      }
    }

    if (postindex) {
      // Writeback preserves the original (un-TBI-masked) top byte, so re-read
      // the base register rather than reusing the masked access address.
      Register reread_base = (rn == 31) ? GetSp() : GetReg(rn);
      Register new_base = Copy(reread_base);
      if (rm == 31) {
        new_base = std::get<0>(
            GenInPlace<x86_64::AddqRegImm>(new_base, static_cast<int32_t>(num_regs) * vec_bytes));
      } else {
        Register rm_val = GetReg(rm);
        new_base = std::get<0>(GenInPlace<x86_64::AddqRegReg>(new_base, rm_val));
      }
      if (rn == 31) {
        SetSp(new_base);
      } else {
        SetReg(rn, new_base);
      }
    }
    return;
  }

  if (num_regs < 1 || num_regs > 4) {
    UndefinedReturningVoid();
    return;
  }

  Register base_orig = (rn == 31) ? GetSp() : GetReg(rn);
  Register base = ApplyTbi(base_orig);

  for (uint8_t r = 0; r < num_regs; r++) {
    const uint8_t vreg = (rt + r) & 31;
    const int32_t vt_off = GetVRegOffset(vreg);
    const int32_t mem_off = static_cast<int32_t>(r) * vec_bytes;
    if (is_store) {
      FpRegister xmm = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xmm.machine_reg(), vt_off);
      if (q) {
        GenRaw<x86_64::MovdquOpXReg>({.base = base, .disp = mem_off}, xmm.machine_reg());
      } else {
        // Q=0: store the low 64 bits of V[vreg].
        GenRaw<x86_64::MovsdOpXReg>({.base = base, .disp = mem_off}, xmm.machine_reg());
      }
      GenRecoveryBlockForLastInsn();
    } else {
      FpRegister xmm =
          q ? FpRegister{std::get<0>(
                  Gen<x86_64::MovdquXRegOp>({.base = base, .disp = mem_off}))}
            // Q=0: MOVSD reg<-mem loads 8 bytes and zero-extends the upper 64.
            : FpRegister{std::get<0>(
                  Gen<x86_64::MovsdXRegOp>({.base = base, .disp = mem_off}))};
      GenRecoveryBlockForLastInsn();
      builder_.GenSetSimd<16>(vt_off, xmm.machine_reg());
    }
  }

  if (postindex) {
    // Writeback preserves the original (un-TBI-masked) top byte, so re-read the
    // base register rather than reusing the masked address used for the access.
    Register reread_base = (rn == 31) ? GetSp() : GetReg(rn);
    Register new_base = Copy(reread_base);
    if (rm == 31) {
      // Immediate post-index: total bytes accessed = num_regs * vec_bytes.
      new_base = std::get<0>(
          GenInPlace<x86_64::AddqRegImm>(new_base, static_cast<int32_t>(num_regs) * vec_bytes));
    } else {
      Register rm_val = GetReg(rm);
      new_base = std::get<0>(GenInPlace<x86_64::AddqRegReg>(new_base, rm_val));
    }
    if (rn == 31) {
      SetSp(new_base);
    } else {
      SetReg(rn, new_base);
    }
  }
}

// SHA512SU0/SU1: a sigma of FIPS 180-4 per qword. SHA512H/H2 bail.
void HeavyOptimizerFrontend::Sha512(Decoder::Sha512Op op, uint8_t rd, uint8_t rn, uint8_t rm) {
  const bool su0 = op == Decoder::Sha512Op::kSha512su0;
  if (!su0 && op != Decoder::Sha512Op::kSha512su1) {
    UndefinedReturningVoid();
    return;
  }
  FpRegister d = AllocTempSimdReg();
  FpRegister x = AllocTempSimdReg();
  builder_.GenGetSimd<16>(d.machine_reg(), GetVRegOffset(rd));
  if (su0) {
    // {Vd[1], Vn[0]}
    FpRegister n = AllocTempSimdReg();
    builder_.GenGetSimd<16>(n.machine_reg(), GetVRegOffset(rn));
    GenRaw<x86_64::MovdqaXRegXReg>(x.machine_reg(), d.machine_reg());
    GenRaw<x86_64::ShufpdXRegXRegImm>(x.machine_reg(), n.machine_reg(), int8_t{1});
  } else {
    builder_.GenGetSimd<16>(x.machine_reg(), GetVRegOffset(rn));
  }
  auto ror = [&](int8_t count) {
    FpRegister right = AllocTempSimdReg();
    FpRegister left = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(right.machine_reg(), x.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(left.machine_reg(), x.machine_reg());
    GenRaw<x86_64::PsrlqXRegImm>(right.machine_reg(), count);
    GenRaw<x86_64::PsllqXRegImm>(left.machine_reg(), static_cast<int8_t>(64 - count));
    GenRaw<x86_64::PorXRegXReg>(right.machine_reg(), left.machine_reg());
    return right;
  };
  FpRegister sigma = ror(su0 ? 1 : 19);
  GenRaw<x86_64::PxorXRegXReg>(sigma.machine_reg(), ror(su0 ? 8 : 61).machine_reg());
  GenRaw<x86_64::PsrlqXRegImm>(x.machine_reg(), su0 ? int8_t{7} : int8_t{6});
  GenRaw<x86_64::PxorXRegXReg>(sigma.machine_reg(), x.machine_reg());
  GenRaw<x86_64::PaddqXRegXReg>(d.machine_reg(), sigma.machine_reg());
  if (!su0) {
    FpRegister m = AllocTempSimdReg();
    builder_.GenGetSimd<16>(m.machine_reg(), GetVRegOffset(rm));
    GenRaw<x86_64::PaddqXRegXReg>(d.machine_reg(), m.machine_reg());
  }
  builder_.GenSetSimd<16>(GetVRegOffset(rd), d.machine_reg());
}

// SHA3: EOR3, BCAX, RAX1, XAR.
void HeavyOptimizerFrontend::Eor3(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
  if (!success()) return;
  FpRegister n = AllocTempSimdReg();
  FpRegister m = AllocTempSimdReg();
  FpRegister a = AllocTempSimdReg();
  builder_.GenGetSimd<16>(n.machine_reg(), GetVRegOffset(rn));
  builder_.GenGetSimd<16>(m.machine_reg(), GetVRegOffset(rm));
  builder_.GenGetSimd<16>(a.machine_reg(), GetVRegOffset(ra));
  GenRaw<x86_64::PxorXRegXReg>(n.machine_reg(), m.machine_reg());
  GenRaw<x86_64::PxorXRegXReg>(n.machine_reg(), a.machine_reg());
  builder_.GenSetSimd<16>(GetVRegOffset(rd), n.machine_reg());
}

void HeavyOptimizerFrontend::Bcax(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
  if (!success()) return;
  FpRegister n = AllocTempSimdReg();
  FpRegister m = AllocTempSimdReg();
  FpRegister a = AllocTempSimdReg();
  builder_.GenGetSimd<16>(n.machine_reg(), GetVRegOffset(rn));
  builder_.GenGetSimd<16>(m.machine_reg(), GetVRegOffset(rm));
  builder_.GenGetSimd<16>(a.machine_reg(), GetVRegOffset(ra));
  GenRaw<x86_64::PandnXRegXReg>(a.machine_reg(), m.machine_reg());
  GenRaw<x86_64::PxorXRegXReg>(n.machine_reg(), a.machine_reg());
  builder_.GenSetSimd<16>(GetVRegOffset(rd), n.machine_reg());
}

void HeavyOptimizerFrontend::Rax1(uint8_t rd, uint8_t rn, uint8_t rm) {
  if (!success()) return;
  FpRegister n = AllocTempSimdReg();
  FpRegister m = AllocTempSimdReg();
  FpRegister wrap = AllocTempSimdReg();
  builder_.GenGetSimd<16>(n.machine_reg(), GetVRegOffset(rn));
  builder_.GenGetSimd<16>(m.machine_reg(), GetVRegOffset(rm));
  GenRaw<x86_64::MovdqaXRegXReg>(wrap.machine_reg(), m.machine_reg());
  GenRaw<x86_64::PsllqXRegImm>(m.machine_reg(), int8_t{1});
  GenRaw<x86_64::PsrlqXRegImm>(wrap.machine_reg(), int8_t{63});
  GenRaw<x86_64::PorXRegXReg>(m.machine_reg(), wrap.machine_reg());
  GenRaw<x86_64::PxorXRegXReg>(n.machine_reg(), m.machine_reg());
  builder_.GenSetSimd<16>(GetVRegOffset(rd), n.machine_reg());
}

void HeavyOptimizerFrontend::Xar(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t imm6) {
  if (!success()) return;
  FpRegister n = AllocTempSimdReg();
  FpRegister m = AllocTempSimdReg();
  builder_.GenGetSimd<16>(n.machine_reg(), GetVRegOffset(rn));
  builder_.GenGetSimd<16>(m.machine_reg(), GetVRegOffset(rm));
  GenRaw<x86_64::PxorXRegXReg>(n.machine_reg(), m.machine_reg());
  if (imm6 != 0) {
    GenRaw<x86_64::MovdqaXRegXReg>(m.machine_reg(), n.machine_reg());
    GenRaw<x86_64::PsrlqXRegImm>(n.machine_reg(), static_cast<int8_t>(imm6));
    GenRaw<x86_64::PsllqXRegImm>(m.machine_reg(), static_cast<int8_t>(64 - imm6));
    GenRaw<x86_64::PorXRegXReg>(n.machine_reg(), m.machine_reg());
  }
  builder_.GenSetSimd<16>(GetVRegOffset(rd), n.machine_reg());
}

void HeavyOptimizerFrontend::Sm4e(uint8_t rd, uint8_t rn) {
  UndefinedReturningVoid();
  UNUSED_ARGS(rd, rn);
}

void HeavyOptimizerFrontend::Sm4ekey(uint8_t rd, uint8_t rn, uint8_t rm) {
  UndefinedReturningVoid();
  UNUSED_ARGS(rd, rn, rm);
}

void HeavyOptimizerFrontend::Sm3ss1(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
  UndefinedReturningVoid();
  UNUSED_ARGS(rd, rn, rm, ra);
}

void HeavyOptimizerFrontend::Sm3tt(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t imm2, uint8_t op) {
  UndefinedReturningVoid();
  UNUSED_ARGS(rd, rn, rm, imm2, op);
}

void HeavyOptimizerFrontend::Sm3partw1(uint8_t rd, uint8_t rn, uint8_t rm) {
  UndefinedReturningVoid();
  UNUSED_ARGS(rd, rn, rm);
}

void HeavyOptimizerFrontend::Sm3partw2(uint8_t rd, uint8_t rn, uint8_t rm) {
  UndefinedReturningVoid();
  UNUSED_ARGS(rd, rn, rm);
}

// AESE/AESD/AESMC/AESIMC via host AES-NI (mirrors lite_translator_crypto.inc):
//   AESE  Vd = AESENCLAST(Vd^Vn, 0)   AESD   Vd = AESDECLAST(Vd^Vn, 0)
//   AESMC Vd = AESENC(AESDECLAST(Vn, 0), 0)   (standalone MixColumns identity)
//   AESIMC Vd = AESIMC(Vn)
// An AESMC right after the AESE that wrote its Vn makes a full round: AESENC(Vd^Vn, 0), where Vd
// and Vn are the operands of the AESE. AESD and AESIMC pair up as AESDEC.
// opcode: 00=AESE, 01=AESD, 10=AESMC, 11=AESIMC. Bail to lite if no host AES-NI.
void HeavyOptimizerFrontend::CryptoAes(uint8_t rd, uint8_t rn, uint8_t opcode) {
  if (!success()) {
    return;
  }
  if (!host_platform::kHasAES) {
    UndefinedReturningVoid();
    return;
  }
  const int32_t vd_off = GetVRegOffset(rd);
  const int32_t vn_off = GetVRegOffset(rn);
  FpRegister zero = AllocZeroedSimdReg();  // zero round key / round constant
  FpRegister result;
  if (opcode >= 0b10 && aes_round_.next_pc == GetInsnAddr() && aes_round_.vreg == rn &&
      aes_round_.opcode == opcode - 0b10) {
    MachineReg input = aes_round_.input.machine_reg();
    result = FpRegister{opcode == 0b10
                            ? std::get<0>(Gen<x86_64::AesencXRegXReg>(input, zero.machine_reg()))
                            : std::get<0>(Gen<x86_64::AesdecXRegXReg>(input, zero.machine_reg()))};
    no_entry_.insert(GetInsnAddr());
    builder_.GenSetSimd<16>(vd_off, result.machine_reg());
    return;
  }
  switch (opcode) {
    case 0b00:      // AESE
    case 0b01: {    // AESD
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xd.machine_reg(), vd_off);
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      GenRaw<x86_64::PxorXRegXReg>(xd.machine_reg(), xn.machine_reg());
      result = FpRegister{
          opcode == 0b00
              ? std::get<0>(Gen<x86_64::AesenclastXRegXReg>(xd.machine_reg(), zero.machine_reg()))
              : std::get<0>(Gen<x86_64::AesdeclastXRegXReg>(xd.machine_reg(), zero.machine_reg()))};
      aes_round_ = {.next_pc = GetInsnAddr() + 4, .opcode = opcode, .vreg = rd, .input = xd};
      break;
    }
    case 0b10: {    // AESMC = AESENC(AESDECLAST(Vn, 0), 0)
      FpRegister xd = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xd.machine_reg(), vn_off);
      GenRaw<x86_64::AesdeclastXRegXReg>(xd.machine_reg(), zero.machine_reg());
      GenRaw<x86_64::AesencXRegXReg>(xd.machine_reg(), zero.machine_reg());
      result = xd;
      break;
    }
    default: {      // 0b11 AESIMC = AESIMC(Vn)
      FpRegister xn = AllocTempSimdReg();
      builder_.GenGetSimd<16>(xn.machine_reg(), vn_off);
      result = FpRegister{std::get<0>(Gen<x86_64::AesimcXRegXReg>(xn.machine_reg()))};
      break;
    }
  }
  builder_.GenSetSimd<16>(vd_off, result.machine_reg());
}

// SHA-256 helpers shared by CryptoSha3Reg (SHA256H/H2/SU1) and CryptoSha2Reg
// (SHA256SU0). The math mirrors the interpreter's CryptoSha3Reg/CryptoSha2Reg
// exactly (it is the differential oracle); the only cleverness is expressing
// the FIPS-180-4 choose/majority without a NOT (absent from the backend LIR):
//   ch(e,f,g)  = g ^ (e & (f ^ g))
//   maj(a,b,c) = (a & b) ^ (c & (a ^ b))
// and ROL(x,n) as ROR(x, 32-n) (only RORL is in the LIR).
//
// Lane words are moved between the V-register XMMs and GP virtual registers
// with PEXTRD/PINSRD, so every V-register access stays 128-bit wide -- a
// sub-lane 32-bit memory write would risk the width-blind guest-context cache
// forwarding it to a later 128-bit read (the bcrypt-corruption class).
//
// These are common in real apps (TLS/QUIC record auth runs SHA-256 in a
// per-packet loop); bailing fragments that loop into per-instruction
// interpreter round-trips, so lowering it keeps the region -- and the second
// gear -- intact.
//
// The message-schedule updates (SHA1SU0/SU1, SHA256SU0/SU1) work on all four
// lanes at once, so they stay in the XMM domain: the lane shifts are byte
// shifts (PSLLDQ/PSRLDQ) or SHUFPS, the rotates are PSLLD/PSRLD pairs, and
// no lane crosses into a GP register. Only the round functions, which are
// serial over the lanes, take the PEXTRD/PINSRD path.
struct HeavyOptimizerFrontend::Sha256Ops {
  HeavyOptimizerFrontend* self;

  // SSA Gen<> auto-copies the use_def first operand, so each returns a fresh
  // register and leaves the inputs intact.
  Register Rotr(Register v, int8_t n) {
    return std::get<0>(self->Gen<x86_64::RorlRegImm>(v, n));
  }
  Register Xor(Register a, Register b) {
    return std::get<0>(self->Gen<x86_64::XorlRegReg>(a, b));
  }
  Register And(Register a, Register b) {
    return std::get<0>(self->Gen<x86_64::AndlRegReg>(a, b));
  }
  Register Add(Register a, Register b) {
    return std::get<0>(self->Gen<x86_64::AddlRegReg>(a, b));
  }
  Register BigSigma0(Register x) { return Xor(Xor(Rotr(x, 2), Rotr(x, 13)), Rotr(x, 22)); }
  Register BigSigma1(Register x) { return Xor(Xor(Rotr(x, 6), Rotr(x, 11)), Rotr(x, 25)); }
  Register Ch(Register e, Register f, Register g) { return Xor(g, And(e, Xor(f, g))); }
  Register Maj(Register a, Register b, Register c) { return Xor(And(a, b), And(c, Xor(a, b))); }

  Register Lane(FpRegister x, int8_t lane) {
    return std::get<0>(self->Gen<x86_64::PextrdRegXRegImm>(x.machine_reg(), lane));
  }
  // Lane-parallel XMM forms; each returns a fresh register.
  FpRegister VShl(FpRegister x, int8_t n) {
    return FpRegister{std::get<0>(self->Gen<x86_64::PslldXRegImm>(x.machine_reg(), n))};
  }
  FpRegister VShr(FpRegister x, int8_t n) {
    return FpRegister{std::get<0>(self->Gen<x86_64::PsrldXRegImm>(x.machine_reg(), n))};
  }
  // Whole-register shifts by `n` bytes towards lane 3 (up) or lane 0 (down).
  FpRegister VBytesUp(FpRegister x, int8_t n) {
    return FpRegister{std::get<0>(self->Gen<x86_64::PslldqXRegImm>(x.machine_reg(), n))};
  }
  FpRegister VBytesDown(FpRegister x, int8_t n) {
    return FpRegister{std::get<0>(self->Gen<x86_64::PsrldqXRegImm>(x.machine_reg(), n))};
  }
  FpRegister VXor(FpRegister a, FpRegister b) {
    return FpRegister{
        std::get<0>(self->Gen<x86_64::PxorXRegXReg>(a.machine_reg(), b.machine_reg()))};
  }
  FpRegister VAdd(FpRegister a, FpRegister b) {
    return FpRegister{
        std::get<0>(self->Gen<x86_64::PadddXRegXReg>(a.machine_reg(), b.machine_reg()))};
  }
  // The two shifted halves of a rotate share no bits, so XOR joins them.
  FpRegister VRotr(FpRegister x, int8_t n) {
    return VXor(VShr(x, n), VShl(x, static_cast<int8_t>(32 - n)));
  }
  FpRegister VLittleSigma0(FpRegister x) {
    return VXor(VXor(VRotr(x, 7), VRotr(x, 18)), VShr(x, 3));
  }
  FpRegister VLittleSigma1(FpRegister x) {
    return VXor(VXor(VRotr(x, 17), VRotr(x, 19)), VShr(x, 10));
  }

  // The forms below are for hosts with SHA-NI (host_platform::kHasSHA).
  template <template <typename> typename Insn>
  FpRegister Binary(FpRegister a, FpRegister b) {
    return FpRegister{std::get<0>(self->Gen<Insn>(a.machine_reg(), b.machine_reg()))};
  }
  FpRegister Permute(FpRegister x, int8_t imm) {
    return FpRegister{std::get<0>(self->Gen<x86_64::PshufdXRegXRegImm>(x.machine_reg(), imm))};
  }
  FpRegister Reverse(FpRegister x) { return Permute(x, 0b00'01'10'11); }
  // {x1,x0,y1,y0} and {x3,x2,y3,y2}. They turn Arm's SHA-256 state {e,f,g,h}, {a,b,c,d} into the
  // host's {f,e,b,a}, {h,g,d,c}, and that into {e,f,g,h}, {a,b,c,d}.
  FpRegister SwapLow(FpRegister x, FpRegister y) {
    return FpRegister{std::get<0>(self->Gen<x86_64::ShufpsXRegXRegImm>(
        x.machine_reg(), y.machine_reg(), int8_t{0b00'01'00'01}))};
  }
  FpRegister SwapHigh(FpRegister x, FpRegister y) {
    return FpRegister{std::get<0>(self->Gen<x86_64::ShufpsXRegXRegImm>(
        x.machine_reg(), y.machine_reg(), static_cast<int8_t>(0b10'11'10'11)))};
  }
  // Two rounds, with W+K in lanes 0 and 1 of wk. Returns the next {f,e,b,a}; the next {h,g,d,c}
  // is the current {f,e,b,a}.
  FpRegister TwoRounds(FpRegister hgdc, FpRegister feba, FpRegister wk) {
    return FpRegister{std::get<0>(self->Gen<x86_64::Sha256rnds2XRegXRegReg>(
        hgdc.machine_reg(), feba.machine_reg(), wk.machine_reg()))};
  }

  FpRegister Pack(Register w0, Register w1, Register w2, Register w3) {
    FpRegister x = self->AllocTempSimdReg();
    self->GenRaw<x86_64::MovdXRegReg>(x.machine_reg(), w0);
    self->GenRaw<x86_64::PinsrdXRegRegImm>(x.machine_reg(), w1, int8_t{1});
    self->GenRaw<x86_64::PinsrdXRegRegImm>(x.machine_reg(), w2, int8_t{2});
    self->GenRaw<x86_64::PinsrdXRegRegImm>(x.machine_reg(), w3, int8_t{3});
    return x;
  }
};

// SHA256H overwrites {a,b,c,d}, which SHA256H2 needs too. So there is a MOV before SHA256H, right
// before it or some vector operations earlier, and SHA256H uses either register of that MOV.
std::optional<HeavyOptimizerFrontend::VectorMove> HeavyOptimizerFrontend::FindVectorMoveOf(
    uint8_t vreg) {
  constexpr GuestAddr kMaxDistance = 4 * 4;
  uint32_t written = 0;
  for (GuestAddr pc = GetInsnAddr(); pc > start_pc_ && GetInsnAddr() - pc < kMaxDistance;) {
    pc -= 4;
    if (!FindInsnPosition(pc)->first) {
      break;  // Not part of the region.
    }
    const uint32_t insn = *static_cast<const uint32_t*>(GetInsnPtr(pc));
    const uint8_t dst = insn & 31;
    const uint8_t src = insn >> 5 & 31;
    // MOV Vd.16B, Vn.16B is ORR with twice the same source.
    if ((insn & 0xFFE0FC00) == 0x4EA01C00 && (insn >> 16 & 31) == src &&
        (dst == vreg || src == vreg)) {
      if (dst == src || (written & (1u << dst | 1u << src))) return std::nullopt;
      return VectorMove{pc, dst, src};
    }
    // SIMD and FP data processing writes no other V register than Vd.
    if ((insn & 0x0E000000) != 0x0E000000) return std::nullopt;
    written |= 1u << dst;
  }
  return std::nullopt;
}

void HeavyOptimizerFrontend::MayReuseShaState(int part, uint8_t vreg1, uint8_t vreg2) {
  if (sha_rounds_.put && sha_rounds_.vregs[0] == vreg1 && sha_rounds_.vregs[1] == vreg2) {
    sha_reuses_.push_back({.shuffle = builder_.bb()->insn_list().back(),
                           .state = sha_rounds_.state[part].machine_reg(),
                           .put = sha_rounds_.put,
                           .vreg_offsets = {GetVRegOffset(vreg1), GetVRegOffset(vreg2)}});
  }
}

// Replaces a shuffle by a copy of the state it would rebuild if nothing else can have written the
// V registers in between: going back from the shuffle, every block has a single predecessor and
// no instruction may write them, up to the one that did. Runs once ResolveJumps has split the
// blocks at the targets of jumps.
void HeavyOptimizerFrontend::ReuseShaStates() {
  if (sha_reuses_.empty()) {
    return;
  }
  auto* ir = builder_.ir();
  auto may_write = [ir](const MachineInsn* insn, const ShaReuse& reuse) {
    if (insn->opcode() == kMachineOpCallImm) return true;
    if (ir->IsCPUStateGet(insn)) return false;
    if (ir->IsCPUStatePut(insn)) {
      // No access is wider than a V register.
      constexpr int32_t kSize = 16;
      const int32_t disp = x86_64::AsMachineInsnX86_64(insn)->disp();
      return std::any_of(std::begin(reuse.vreg_offsets),
                         std::end(reuse.vreg_offsets),
                         [disp](int32_t off) { return disp < off + kSize && off < disp + kSize; });
    }
    for (int i = 0; i < insn->NumRegOperands(); ++i) {
      if (insn->RegAt(i) == x86_64::kMachineRegRBP) return true;
    }
    return false;
  };
  auto is_unchanged =
      [&](const ShaReuse& reuse, const MachineBasicBlock* bb, MachineInsnList::const_iterator it) {
        // Between two groups of rounds there are a few loads, each of which ends a block.
        for (int blocks = 0; blocks < 8; ++blocks) {
          while (it != bb->insn_list().begin()) {
            const MachineInsn* insn = *--it;
            if (insn == reuse.put) return true;
            if (may_write(insn, reuse)) return false;
          }
          if (bb->in_edges().size() != 1) return false;
          bb = bb->in_edges()[0]->src();
          it = bb->insn_list().end();
        }
        return false;
      };
  for (auto* bb : ir->bb_list()) {
    for (auto it = bb->insn_list().begin(); it != bb->insn_list().end(); ++it) {
      auto reuse = std::find_if(sha_reuses_.begin(), sha_reuses_.end(), [&](const ShaReuse& r) {
        return r.shuffle == *it;
      });
      if (reuse != sha_reuses_.end() && is_unchanged(*reuse, bb, it)) {
        *it = ir->NewInsn<berberis::Copy>((*it)->RegAt(0), reuse->state, &x86_64::kXmmReg);
      }
    }
  }
}

void HeavyOptimizerFrontend::CryptoSha3Reg(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t opcode) {
  if (!success()) {
    return;
  }
  if (opcode > 0b110) {
    UndefinedReturningVoid();
    return;
  }
  Sha256Ops op{this};
  FpRegister qd = AllocTempSimdReg();
  FpRegister vn = AllocTempSimdReg();
  FpRegister vm = AllocTempSimdReg();
  builder_.GenGetSimd<16>(qd.machine_reg(), GetVRegOffset(rd));
  builder_.GenGetSimd<16>(vn.machine_reg(), GetVRegOffset(rn));
  builder_.GenGetSimd<16>(vm.machine_reg(), GetVRegOffset(rm));

  if (opcode <= 0b010 && host_platform::kHasSHA) {
    // SHA1C (000) / SHA1P (001) / SHA1M (010) are SHA1RNDS4 with the lanes reversed. It takes the
    // choice of f together with its round constant K, which Vm already contains, and e added to
    // the word of the first round.
    static constexpr uint32_t kRoundConstants[] = {0x5A827999, 0x6ED9EBA1, 0x8F1BBCDC};
    FpRegister minus_k = AllocTempSimdReg();
    GenRaw<x86_64::MovdXRegReg>(minus_k.machine_reg(), GetImm(-kRoundConstants[opcode]));
    // Add e last: it comes out of earlier rounds, the rest is ready long before.
    FpRegister w = op.VAdd(op.VAdd(op.Reverse(vm), op.Permute(minus_k, 0)), op.VBytesUp(vn, 12));
    FpRegister dcba = op.Reverse(qd);
    MayReuseShaState(0, rd, rd);
    dcba = FpRegister{std::get<0>(Gen<x86_64::Sha1rnds4XRegXRegImm>(
        dcba.machine_reg(), w.machine_reg(), static_cast<int8_t>(opcode)))};
    SetVRegFull(rd, op.Reverse(dcba), /*q=*/true);
    sha_rounds_ = {.vregs = {rd, rd},
                   .state = {dcba, no_fp_register},
                   .put = builder_.bb()->insn_list().back()};
    return;
  }
  if (opcode <= 0b010) {
    // SHA1C (000) / SHA1P (001) / SHA1M (010): four SHA-1 rounds.
    // {a,b,c,d} = Vd lanes, e = Sn (Vn lane 0), w[j] = Vm lanes. Per round:
    //   f = Ch/Parity/Maj of (b,c,d);  t = ROL(a,5) + f + e + w[j];
    //   e=d; d=c; c=ROL(b,30); b=a; a=t.   ROL(x,n) == ROR(x,32-n).
    Register a = op.Lane(qd, 0), b = op.Lane(qd, 1), c = op.Lane(qd, 2), d = op.Lane(qd, 3);
    Register e = op.Lane(vn, 0);
    Register w[4] = {op.Lane(vm, 0), op.Lane(vm, 1), op.Lane(vm, 2), op.Lane(vm, 3)};
    for (int j = 0; j < 4; j++) {
      Register f;
      if (opcode == 0b000) {
        f = op.Ch(b, c, d);
      } else if (opcode == 0b001) {
        f = op.Xor(op.Xor(b, c), d);
      } else {
        f = op.Maj(b, c, d);
      }
      Register t = op.Add(op.Add(op.Add(op.Rotr(a, 27), f), e), w[j]);
      e = d;
      d = c;
      c = op.Rotr(b, 2);
      b = a;
      a = t;
    }
    SetVRegFull(rd, op.Pack(a, b, c, d), /*q=*/true);
    return;
  }
  if (opcode == 0b011) {
    // SHA1SU0: message-schedule update, part 1 —
    //   t0 = d2^d0^m0; t1 = d3^d1^m1; t2 = n0^d2^m2; t3 = n1^d3^m3,
    // i.e. {d2,d3,n0,n1} ^ d ^ m. SHUFPS 0x4E takes lanes 2,3 of its
    // destination (d) and lanes 0,1 of its source (n).
    FpRegister mid{std::get<0>(
        Gen<x86_64::ShufpsXRegXRegImm>(qd.machine_reg(), vn.machine_reg(), int8_t{0x4E}))};
    SetVRegFull(rd, op.VXor(op.VXor(mid, qd), vm), /*q=*/true);
    return;
  }

  if (opcode == 0b110) {
    // SHA256SU1: nd0 = d0 + σ1(m2) + n1; nd1 = d1 + σ1(m3) + n2;
    //            nd2 = d2 + σ1(nd0) + n3; nd3 = d3 + σ1(nd1) + m0.
    // With t = d + {n1,n2,n3,m0}, two half steps, using σ1(0) == 0 for the
    // zero lanes the byte shifts bring in:
    //   lo = t + σ1({m2,m3,0,0})    = {nd0, nd1, t2, t3};
    //   nd = lo + σ1({0,0,nd0,nd1}) = {nd0, nd1, nd2, nd3}.
    // SHA256MSG2 does both steps.
    if (host_platform::kHasSHA) {
      FpRegister n1n2n3m0{std::get<0>(
          Gen<x86_64::PalignrXRegXRegImm>(vm.machine_reg(), vn.machine_reg(), int8_t{4}))};
      SetVRegFull(rd, op.Binary<x86_64::Sha256msg2XRegXReg>(op.VAdd(n1n2n3m0, qd), vm), /*q=*/true);
      return;
    }
    FpRegister t = op.VAdd(qd, op.VXor(op.VBytesDown(vn, 4), op.VBytesUp(vm, 12)));
    FpRegister lo = op.VAdd(t, op.VLittleSigma1(op.VBytesDown(vm, 8)));
    SetVRegFull(rd, op.VAdd(lo, op.VLittleSigma1(op.VBytesUp(lo, 8))), /*q=*/true);
    return;
  }

  // SHA256H (100): X = Vd, Y = Vn; SHA256H2 (101): X = Vn, Y = Vd.
  FpRegister xreg = (opcode == 0b100) ? qd : vn;
  FpRegister yreg = (opcode == 0b100) ? vn : qd;
  if (host_platform::kHasSHA) {
    if (opcode == 0b101 && sha_rounds_.next_pc == GetInsnAddr() && sha_rounds_.old_abcd == rn &&
        sha_rounds_.vregs[1] == rd && sha_rounds_.wk == rm) {
      // The SHA256H did these rounds already, provided that the MOV ran before it.
      for (GuestAddr pc = sha_rounds_.move_pc + 4; pc <= GetInsnAddr(); pc += 4) {
        no_entry_.insert(pc);
      }
      SetVRegFull(rd, op.SwapLow(sha_rounds_.state[0], sha_rounds_.state[1]), /*q=*/true);
      sha_rounds_.put = builder_.bb()->insn_list().back();
      return;
    }
    std::optional<VectorMove> move;
    if (opcode == 0b100 && rn != rd && rm != rd) move = FindVectorMoveOf(rd);
    FpRegister feba = op.SwapLow(yreg, xreg);
    // SHA-1 rounds leave another state, for a single register. So never match two equal ones.
    const bool may_reuse = move && move->src != rn;
    if (may_reuse) MayReuseShaState(0, move->src, rn);
    FpRegister hgdc = op.SwapHigh(yreg, xreg);
    if (may_reuse) MayReuseShaState(1, move->src, rn);
    FpRegister mid = op.TwoRounds(hgdc, feba, vm);
    FpRegister last = op.TwoRounds(feba, mid, op.Permute(vm, 0b01'00'11'10));
    SetVRegFull(rd, (opcode == 0b100) ? op.SwapHigh(last, mid) : op.SwapLow(last, mid), /*q=*/true);
    sha_rounds_ = {};
    if (move) {
      sha_rounds_ = {.move_pc = move->pc,
                     .next_pc = GetInsnAddr() + 4,
                     .old_abcd = rd == move->dst ? move->src : move->dst,
                     .wk = rm,
                     .vregs = {rd, rn},
                     .state = {last, mid},
                     .put = nullptr};
    }
    return;
  }
  Register x0 = op.Lane(xreg, 0), x1 = op.Lane(xreg, 1), x2 = op.Lane(xreg, 2),
           x3 = op.Lane(xreg, 3);
  Register y0 = op.Lane(yreg, 0), y1 = op.Lane(yreg, 1), y2 = op.Lane(yreg, 2),
           y3 = op.Lane(yreg, 3);
  Register w[4] = {op.Lane(vm, 0), op.Lane(vm, 1), op.Lane(vm, 2), op.Lane(vm, 3)};
  for (int e = 0; e < 4; e++) {
    Register chs = op.Ch(y0, y1, y2);
    Register maj = op.Maj(x0, x1, x2);
    Register t = op.Add(op.Add(op.Add(y3, op.BigSigma1(y0)), chs), w[e]);
    Register new_x3 = op.Add(t, x3);
    Register new_y3 = op.Add(op.Add(t, op.BigSigma0(x0)), maj);
    // Rotate: x = {new_y3, x0, x1, x2}, y = {new_x3, y0, y1, y2}.
    x3 = x2; x2 = x1; x1 = x0; x0 = new_y3;
    y3 = y2; y2 = y1; y1 = y0; y0 = new_x3;
  }
  FpRegister result = (opcode == 0b100) ? op.Pack(x0, x1, x2, x3) : op.Pack(y0, y1, y2, y3);
  SetVRegFull(rd, result, /*q=*/true);
}

void HeavyOptimizerFrontend::CryptoSha2Reg(uint8_t rd, uint8_t rn, uint8_t opcode) {
  if (!success()) {
    return;
  }
  if (opcode > 0b10) {
    UndefinedReturningVoid();
    return;
  }
  Sha256Ops op{this};
  FpRegister qd = AllocTempSimdReg();
  FpRegister vn = AllocTempSimdReg();
  builder_.GenGetSimd<16>(qd.machine_reg(), GetVRegOffset(rd));
  builder_.GenGetSimd<16>(vn.machine_reg(), GetVRegOffset(rn));
  if (opcode == 0b00) {
    // SHA1H: Sd = ROL(Sn, 30), upper 96 bits zeroed (MOVD zero-extends).
    if (host_platform::kHasSHA) {
      // The rounds before and after it are vector operations: stay there.
      SetVRegFull(rd, op.VBytesDown(op.VRotr(op.VBytesUp(vn, 12), 2), 12), /*q=*/true);
      return;
    }
    Register r = op.Rotr(op.Lane(vn, 0), 2);
    FpRegister res = AllocTempSimdReg();
    GenRaw<x86_64::MovdXRegReg>(res.machine_reg(), r);
    SetVRegFull(rd, res, /*q=*/true);
    return;
  }
  if (opcode == 0b01) {
    // SHA1SU1: message-schedule update, part 2 —
    //   t_i   = ROL(d_i ^ n_{i+1}, 1) for i = 0..2;
    //   t3    = ROL(d3 ^ t0, 1)        (t0 is the already-rotated word).
    // r = ROL(d ^ {n1,n2,n3,0}, 1) gives t0..t2 and r3 = ROL(d3, 1). A rotate
    // distributes over XOR, so t3 = r3 ^ ROL(t0, 1): move r0 up to lane 3
    // (zeros elsewhere), rotate it, and XOR it in.
    // SHA1MSG2 is the same with the lanes reversed.
    if (host_platform::kHasSHA) {
      SetVRegFull(rd,
                  op.Reverse(op.Binary<x86_64::Sha1msg2XRegXReg>(op.Reverse(qd), op.Reverse(vn))),
                  /*q=*/true);
      return;
    }
    FpRegister r = op.VRotr(op.VXor(qd, op.VBytesDown(vn, 4)), 31);
    SetVRegFull(rd, op.VXor(r, op.VRotr(op.VBytesUp(r, 12), 31)), /*q=*/true);
    return;
  }
  // SHA256SU0: out_i = d_i + σ0(d_{i+1}), with d_4 taken from Vn[0]:
  // out = d + σ0({d1,d2,d3,n0}).
  if (host_platform::kHasSHA) {
    SetVRegFull(rd, op.Binary<x86_64::Sha256msg1XRegXReg>(qd, vn), /*q=*/true);
    return;
  }
  FpRegister next = op.VXor(op.VBytesDown(qd, 4), op.VBytesUp(vn, 12));
  SetVRegFull(rd, op.VAdd(qd, op.VLittleSigma0(next)), /*q=*/true);
}

// The address of a register-offset load/store:
//   base + extend(offset_reg) << shift_amount
// The extend applies the correct 32->64 widening (UXTW zero-extends, SXTW
// sign-extends, LSL/UXTX/SXTX use the full 64-bit value), mirroring
// lite_translator.h::ApplyOffsetExtend. The memory operand itself adds the base
// and shifts by 0-3 (every access but a 128-bit Q one), without touching its
// registers or the flags. If the top byte must be cleared, a LEA does that and
// the operand is the masked sum.
x86_64::MemoryOperand HeavyOptimizerFrontend::RegOffsetAddress(Register base,
                                                               Register offset_reg,
                                                               uint8_t extend_type,
                                                               uint8_t shift_amount) {
  x86_64::MemoryOperand address{.base = base, .index = offset_reg};
  if (extend_type == 0b010) {  // UXTW: zero-extend the low 32 bits (a 32-bit mov zero-extends).
    address.index = std::get<0>(Gen<x86_64::MovlRegReg>(offset_reg));
  } else if (extend_type == 0b110) {  // SXTW: sign-extend the low 32 bits to 64.
    address.index = std::get<0>(Gen<x86_64::MovsxlqRegReg>(offset_reg));
  }
  if (shift_amount <= 3) {
    address.scale = static_cast<x86_64::Assembler::ScaleFactor>(shift_amount);
  } else {
    address.index = std::get<0>(GenInPlace<x86_64::ShlqRegImm>(
        Copy(address.index), static_cast<int8_t>(shift_amount)));
  }
  const bool is_index_32bit = extend_type == 0b010 || extend_type == 0b110;
  if (assume_untagged_addresses_) {
    return address;
  }
  if (address_bounds_) {
    switch (address_bounds_->PrepareIndexedAccess(is_index_32bit, shift_amount)) {
      case AddressBounds::IndexedAccess::kCheckBase:
        CheckTag(base, GetInsnAddr());
        return address;
      case AddressBounds::IndexedAccess::kDirect:
        return address;
      case AddressBounds::IndexedAccess::kMaskSum:
        break;
    }
  }
  return {.base = ClearTopByte(std::get<0>(Gen<x86_64::LeaqRegOp>(address)))};
}

Register HeavyOptimizerFrontend::EmitLeaBaseIndex(Register base,
                                                  Register index,
                                                  uint8_t shift_amount) {
  CHECK_LE(shift_amount, 3);
  return std::get<0>(Gen<x86_64::LeaqRegOp>(x86_64::MemoryOperand{
      .base = base,
      .index = index,
      .scale = static_cast<x86_64::Assembler::ScaleFactor>(shift_amount)}));
}

// Emit `src` shifted by a constant amount (LSL/LSR/ASR/ROR) into a fresh
// register, mirroring lite_translator.h::EmitShift. A 32-bit shift uses the
// l-suffix forms (which zero-extend the result, matching ARM64 W-write
// semantics). When shift_amount == 0 this is just a width-correct copy.
Register HeavyOptimizerFrontend::EmitShiftImm(Register src,
                                              Decoder::ShiftType shift_type,
                                              uint8_t shift_amount,
                                              bool is_64bit) {
  if (is_64bit) {
    Register dst = Copy(src);
    if (shift_amount == 0) {
      return dst;
    }
    int8_t amt = static_cast<int8_t>(shift_amount);
    switch (shift_type) {
      case Decoder::ShiftType::kLsl:
        return std::get<0>(GenInPlace<x86_64::ShlqRegImm>(dst, amt));
      case Decoder::ShiftType::kLsr:
        return std::get<0>(GenInPlace<x86_64::ShrqRegImm>(dst, amt));
      case Decoder::ShiftType::kAsr:
        return std::get<0>(GenInPlace<x86_64::SarqRegImm>(dst, amt));
      case Decoder::ShiftType::kRor:
        return std::get<0>(GenInPlace<x86_64::RorqRegImm>(dst, amt));
    }
    return dst;
  }
  if (shift_amount == 0) {
    return std::get<0>(Gen<x86_64::MovlRegReg>(src));
  }
  Register dst = CopyForWrite32(src);
  int8_t amt = static_cast<int8_t>(shift_amount);
  switch (shift_type) {
    case Decoder::ShiftType::kLsl:
      return std::get<0>(GenInPlace<x86_64::ShllRegImm>(dst, amt));
    case Decoder::ShiftType::kLsr:
      return std::get<0>(GenInPlace<x86_64::ShrlRegImm>(dst, amt));
    case Decoder::ShiftType::kAsr:
      return std::get<0>(GenInPlace<x86_64::SarlRegImm>(dst, amt));
    case Decoder::ShiftType::kRor:
      return std::get<0>(GenInPlace<x86_64::RorlRegImm>(dst, amt));
  }
  return dst;
}

// Write the scalar `value` (in lane 0) to guest V[reg] and ZERO the upper
// bytes, matching ARM scalar-FP write semantics (a later vector read of the
// same register must see a clean zero-extended value).
//
// The whole 16-byte slot is written with ONE aligned MOVDQA store of a
// fully-formed XMM (lane 0 = the scalar, lanes above zero). A single store —
// rather than a zero-store followed by a partial MOVSS/MOVSD — is required
// because RemoveLocalGuestContextAccesses keys dead-store elimination on the
// store displacement alone (not its width): a later MOVSD to the same v[reg]
// offset would otherwise erase a preceding 16-byte zero-store and leave the
// upper 8 bytes stale. MOVQ clears the high half on a D write. For S, MOVSS
// preserves the destination's upper lanes and still needs a zeroed XMM.
void HeavyOptimizerFrontend::SetVRegScalar(uint8_t reg, FpRegister value, bool is_double) {
  if (!success()) {
    return;
  }
  const int32_t off = GetVRegOffset(reg);
  FpRegister merged = AllocTempSimdReg();
  EmitScalarToSimd(merged, value, is_double);
  GenRaw<x86_64::MovdqaOpXReg>({.base = x86_64::kMachineRegRBP, .disp = off}, merged.machine_reg());
}

// dst = the scalar in lane 0 of value, all other bits zero.
void HeavyOptimizerFrontend::EmitScalarToSimd(FpRegister dst, FpRegister value, bool is_double) {
  if (is_double) {
    GenRaw<x86_64::MovqXRegXReg>(dst.machine_reg(), value.machine_reg());
    return;
  }
  builder_.Gen<PseudoDefReg>(dst.machine_reg(), kMeta<&x86_64::kXmmReg>);
  GenRaw<x86_64::PxorXRegXReg>(dst.machine_reg(), dst.machine_reg());
  GenRaw<x86_64::MovssXRegXReg>(dst.machine_reg(), value.machine_reg());
}

// Write a scalar value held in a GP register (low 4 bytes for S, low 8 for D)
// to guest V[reg], zeroing the upper bytes. Same single-MOVDQA-store rationale
// as SetVRegScalar: both GP-to-XMM moves zero all bits above lane 0.
void HeavyOptimizerFrontend::SetVRegScalarFromGp(uint8_t reg, Register value, bool is_double) {
  if (!success()) {
    return;
  }
  const int32_t off = GetVRegOffset(reg);
  FpRegister merged = AllocTempSimdReg();
  if (is_double) {
    // MOVQ xmm, r64 zero-extends into the XMM (upper 64 cleared).
    GenRaw<x86_64::MovqXRegReg>(merged.machine_reg(), value);
  } else {
    // MOVD xmm, r32 zero-extends into the XMM (upper 96 cleared).
    GenRaw<x86_64::MovdXRegReg>(merged.machine_reg(), value);
  }
  GenRaw<x86_64::MovdqaOpXReg>({.base = x86_64::kMachineRegRBP, .disp = off}, merged.machine_reg());
}

// Write a full or D-form vector result to guest V[reg]. For the Q-form
// (q == true) all 128 bits of `value` are committed. For the D-form
// (q == false) the upper 64 bits MUST be zeroed (ARM64 writes of a 64-bit
// vector clear the rest of the register). MOVQ copies the low 64 bits and
// clears the upper half in one instruction, without a zero temporary. Both
// paths use ONE 16-byte MOVDQA store at the v[reg] displacement, matching the
// single-store discipline of SetVRegScalar so RemoveLocalGuestContextAccesses
// forwards and dead-store-eliminates correctly (it keys on the store
// displacement, not its width).
void HeavyOptimizerFrontend::SetVRegFull(uint8_t reg, FpRegister value, bool q) {
  if (!success()) {
    return;
  }
  const int32_t off = GetVRegOffset(reg);
  if (q) {
    builder_.GenSetSimd<16>(off, value.machine_reg());
    return;
  }
  FpRegister merged = AllocTempSimdReg();
  GenRaw<x86_64::MovqXRegXReg>(merged.machine_reg(), value.machine_reg());
  builder_.GenSetSimd<16>(off, merged.machine_reg());
}

void HeavyOptimizerFrontend::EmitIntegerToHalf(uint8_t rd, uint8_t rn, uint32_t options) {
  auto operands = std::tuple{x86_64::kMachineRegRBP, rn == 31 ? GetImm(0) : GetReg(rn), options};
  auto [call, result] = builder_.GenCallImm(&half_convert::FromInteger, GetFlagsRegister(), operands);
  SetVRegScalarFromGp(rd, result[0], /*is_double=*/false);
}

// Keep the usual FP32 conversion in generated code. VCVTPS2PH with
// immediate 4 follows MXCSR.RC. FP64 must round directly to half.
void HeavyOptimizerFrontend::EmitConvertToHalf(uint8_t rd, uint8_t rn, half_convert::Kind kind) {
  using namespace half_convert;
  const auto src = GetVRegVector(rn, true);
  FpRegister result = AllocTempSimdReg();
  if (kind == kDouble || !host_platform::kHasF16C) {
    using Vector = float __attribute__((vector_size(16), may_alias));
    auto convert = +[](ThreadState* state, uint32_t op, Vector v) -> uint64_t {
      return Narrow(state, static_cast<Kind>(op), std::bit_cast<__uint128_t>(v));
    };
    auto operands =
        std::tuple{x86_64::kMachineRegRBP, static_cast<uint32_t>(kind), src.machine_reg()};
    auto [call, output] = builder_.GenCallImm(convert, GetFlagsRegister(), operands);
    GenRaw<x86_64::MovqXRegReg>(result.machine_reg(), output[0]);
  } else {
    FpRegister active = src;
    if (kind == kSingle) {
      active = AllocZeroedSimdReg();
      GenRaw<x86_64::MovssXRegXReg>(active.machine_reg(), src.machine_reg());
    }
    // Match abs(x) in [0x387fc000, 0x38800000) using bits 30:14.
    auto check = AllocTempSimdReg().machine_reg();
    GenRaw<x86_64::MovdqaXRegXReg>(check, active.machine_reg());
    GenRaw<x86_64::PslldXRegImm>(check, int8_t{1});
    GenRaw<x86_64::PsrldXRegImm>(check, int8_t{15});
    GenRaw<x86_64::PcmpeqdXRegXReg>(check, EmitSplat32(kBoundary).machine_reg());
    Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(check));
    Register control = std::get<0>(Gen<x86_64::MovlRegOp>(
        {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}));
    control = std::get<0>(GenInPlace<x86_64::AndlRegImm>(control, int32_t{kSpecialControl}));
    auto flags = std::get<1>(GenInPlace<x86_64::OrlRegReg>(mask, control));
    EmitCold(x86_64::Assembler::Condition::kNotZero, flags, [&] {
      // FZ changes subnormal inputs only, and DN NaNs only. VCVTPS2PH ignores
      // MXCSR.FTZ. So code that sets them stays in the region, too, unless a
      // lane is subnormal, infinite or a NaN. The interpreter takes those, the
      // guarded interval and AHP. A call here would keep the loop optimizer
      // off the whole loop, although this block is cold.
      auto twice = CopySimd(active).machine_reg();
      GenRaw<x86_64::PslldXRegImm>(twice, int8_t{1});
      auto special = CopySimd(FpRegister{twice}).machine_reg();
      GenRaw<x86_64::PsrldXRegImm>(special, int8_t{24});
      GenRaw<x86_64::PcmpeqdXRegXReg>(special, EmitSplat32(255).machine_reg());
      // 2 * abs(x) in [1, 0x00ffffff], as a signed comparison. Zero becomes INT32_MAX.
      GenRaw<x86_64::PadddXRegXReg>(twice, EmitSplat32(0x7fffffff).machine_reg());
      auto subnormal = EmitSplat32(0x80ffffff).machine_reg();
      GenRaw<x86_64::PcmpgtdXRegXReg>(subnormal, twice);
      GenRaw<x86_64::PorXRegXReg>(special, subnormal);
      Register lanes = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(special));
      // `mask` has the guarded lanes in bits 3:0 and the FPCR bits above.
      mask = std::get<0>(GenInPlace<x86_64::AndlRegImm>(mask, int32_t{kAhp | 15}));
      EmitInterpretExit(x86_64::Assembler::Condition::kNotZero,
                        std::get<1>(GenInPlace<x86_64::OrlRegReg>(lanes, mask)));
    });
    GenRaw<x86_64::Vcvtps2phXRegXRegImm>(result.machine_reg(), active.machine_reg(), int8_t{4});
  }
  SetVRegNarrow(rd, result, kind == kVectorHigh);
}

// Q=0 clears Vd.high. Q=1 joins the old Vd.low and the narrowed result
// with one PUNPCKLQDQ, ignoring both inputs' upper halves.
void HeavyOptimizerFrontend::SetVRegNarrow(uint8_t rd, FpRegister narrowed, bool q) {
  if (!success()) {
    return;
  }
  if (!q) {
    SetVRegFull(rd, narrowed, /*q=*/false);
    return;
  }
  FpRegister xd = AllocTempSimdReg();
  builder_.GenGetSimd<16>(xd.machine_reg(), GetVRegOffset(rd));
  GenRaw<x86_64::PunpcklqdqXRegXReg>(xd.machine_reg(), narrowed.machine_reg());
  SetVRegFull(rd, xd, /*q=*/true);
}

// AdvSIMDExpandImm (ARM ARM): the 128-bit MOVI/MVNI/FMOV(vector) immediate as
// a pure function of (op, cmode, abc, defgh, q). Identical to
// lite_translator.h::ExpandSimdModifiedImmJit; uses the VFPExpandImm helpers
// above for the FMOV (cmode=1111) forms.
__uint128_t HeavyOptimizerFrontend::ExpandSimdModifiedImmJit(uint8_t op, uint8_t cmode, uint8_t abc,
                                                             uint8_t defgh, bool q) {
  uint8_t imm8 = (abc << 5) | defgh;
  uint64_t imm64 = 0;
  if (op == 0) {
    switch (cmode >> 1) {
      case 0b000: imm64 = uint64_t{imm8} | (uint64_t{imm8} << 32); break;
      case 0b001: imm64 = (uint64_t{imm8} << 8) | (uint64_t{imm8} << 40); break;
      case 0b010: imm64 = (uint64_t{imm8} << 16) | (uint64_t{imm8} << 48); break;
      case 0b011: imm64 = (uint64_t{imm8} << 24) | (uint64_t{imm8} << 56); break;
      case 0b100: for (int i = 0; i < 4; i++) imm64 |= uint64_t{imm8} << (i * 16); break;
      case 0b101: for (int i = 0; i < 4; i++) imm64 |= uint64_t{imm8} << (i * 16 + 8); break;
      case 0b110:
        if (!(cmode & 1)) {
          uint32_t v = (uint32_t{imm8} << 8) | 0xFF;
          imm64 = uint64_t{v} | (uint64_t{v} << 32);
        } else {
          uint32_t v = (uint32_t{imm8} << 16) | 0xFFFF;
          imm64 = uint64_t{v} | (uint64_t{v} << 32);
        }
        break;
      case 0b111:
        if (!(cmode & 1)) {
          for (int i = 0; i < 8; i++) imm64 |= uint64_t{imm8} << (i * 8);
        } else {
          uint32_t f = VFPExpandImm32(imm8);
          imm64 = uint64_t{f} | (uint64_t{f} << 32);
        }
        break;
    }
  } else {
    if (cmode == 0b1110) {
      for (int i = 0; i < 8; i++)
        if (imm8 & (1 << i)) imm64 |= 0xFFULL << (i * 8);
    } else if (cmode == 0b1111) {
      imm64 = VFPExpandImm64(imm8);
    } else {
      return ~ExpandSimdModifiedImmJit(0, cmode, abc, defgh, q);
    }
  }
  __uint128_t result = static_cast<__uint128_t>(imm64);
  if (q) result |= static_cast<__uint128_t>(imm64) << 64;
  return result;
}

Register HeavyOptimizerFrontend::TestNaNMask(SimdReg nan_mask, int bytes) {
  if (bytes == 16) {
    // CMPUNORD produces all ones or zero per lane. A double contributes
    // two identical sign bits, so MOVMSKPS tests either shape in one move.
    Register bits = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(nan_mask.machine_reg()));
    return std::get<0>(Gen<x86_64::TestlRegReg>(bits, bits));
  }
  Register low = std::get<0>(Gen<x86_64::MovqRegXReg>(nan_mask.machine_reg()));
  if (bytes == 4) return std::get<0>(Gen<x86_64::TestlRegReg>(low, low));
  return std::get<0>(Gen<x86_64::TestqRegReg>(low, low));
}

std::pair<HeavyOptimizerFrontend::FpRegister, HeavyOptimizerFrontend::FpRegister>
HeavyOptimizerFrontend::FpNaNGuardSources(uint8_t rn, uint8_t rm, bool is_double, int lanes) {
  if (!success()) {
    return {no_fp_register, no_fp_register};
  }
  if (lanes == 1) {
    FpRegister n = GetVRegScalar(rn, is_double);
    FpRegister m = rm == rn ? n : GetVRegScalar(rm, is_double);
    EmitScalarNaNGuard(n, m, is_double);
    return {n, m};
  }
  // An inactive lane must not raise the invalid flag for a signalling NaN.
  const int bytes = lanes * (is_double ? 8 : 4);
  FpRegister n = GetVRegVector(rn, /*q=*/bytes == 16);
  FpRegister m = rm == rn ? n : GetVRegVector(rm, /*q=*/bytes == 16);
  // One comparison is unordered if either operand is a NaN.
  FpRegister mask = CopySimd(n);
  if (is_double) {
    GenRaw<x86_64::CmpunordpdXRegXReg>(mask.machine_reg(), m.machine_reg());
  } else {
    GenRaw<x86_64::CmpunordpsXRegXReg>(mask.machine_reg(), m.machine_reg());
  }
  EmitInterpretExit(x86_64::Assembler::Condition::kNotZero, TestNaNMask(mask, bytes));
  return {n, m};
}

void HeavyOptimizerFrontend::EmitScalarNaNGuard(FpRegister n, FpRegister m, bool is_double) {
  Register flags =
      is_double ? std::get<0>(Gen<x86_64::UcomisdXRegXReg>(n.machine_reg(), m.machine_reg()))
                : std::get<0>(Gen<x86_64::UcomissXRegXReg>(n.machine_reg(), m.machine_reg()));
  EmitInterpretExit(x86_64::Assembler::Condition::kParityEven, flags);
}

void HeavyOptimizerFrontend::EmitInterpretExit(x86_64::Assembler::Condition cond,
                                               Register flags,
                                               GuestAddr target) {
  auto* ir = builder_.ir();
  auto* cur_bb = builder_.bb();
  MachineBasicBlock* exit_bb = ir->NewBasicBlock();
  MachineBasicBlock* cont_bb = ir->NewBasicBlock();
  exit_bb->MarkAsCold();
  if (cur_bb->IsCold()) {
    cont_bb->MarkAsCold();
  }
  ir->AddEdge(cur_bb, exit_bb);
  ir->AddEdge(cur_bb, cont_bb);
  builder_.Gen<CondBranch>(cond, exit_bb, cont_bb, flags);
  builder_.StartBasicBlock(exit_bb);
  builder_.Gen<Jump>(target, Jump::Kind::kInterpret);
  builder_.StartBasicBlock(cont_bb);
}

void HeavyOptimizerFrontend::EmitDefaultNaNFix(FpRegister value,
                                               FpRegister n,
                                               FpRegister m,
                                               bool is_double,
                                               bool is_scalar) {
  // dst = all ones in the lanes (or in lane 0) where dst or src is a NaN.
  auto compare_unordered = [&](MachineReg dst, MachineReg src) {
    if (is_scalar) {
      is_double ? (void)GenRaw<x86_64::CmpunordsdXRegXReg>(dst, src)
                : (void)GenRaw<x86_64::CmpunordssXRegXReg>(dst, src);
    } else {
      is_double ? (void)GenRaw<x86_64::CmpunordpdXRegXReg>(dst, src)
                : (void)GenRaw<x86_64::CmpunordpsXRegXReg>(dst, src);
    }
  };
  MachineReg result = value.machine_reg();
  auto nan = x86_64::Assembler::Condition::kNotZero;
  Register flags;
  if (is_scalar) {
    flags = is_double ? std::get<0>(Gen<x86_64::UcomisdXRegXReg>(result, result))
                      : std::get<0>(Gen<x86_64::UcomissXRegXReg>(result, result));
    nan = x86_64::Assembler::Condition::kParityEven;
  } else {
    FpRegister mask = AllocTempSimdReg();
    GenRaw<x86_64::MovdqaXRegXReg>(mask.machine_reg(), result);
    compare_unordered(mask.machine_reg(), result);
    flags = TestNaNMask(mask, 16);
  }
  EmitCold(nan, flags, [&] {
    // A NaN operand has given its payload and sign to the result. Any other NaN is x86's
    // default NaN (FP32 0xFFC00000, FP64 0xFFF8000000000000). Arm's has the sign clear.
    MachineReg from_operand = AllocTempSimdReg().machine_reg();
    MachineReg is_nan = AllocTempSimdReg().machine_reg();
    GenRaw<x86_64::MovdqaXRegXReg>(from_operand, n.machine_reg());
    compare_unordered(from_operand, m.machine_reg());
    GenRaw<x86_64::MovdqaXRegXReg>(is_nan, result);
    compare_unordered(is_nan, result);
    GenRaw<x86_64::PandnXRegXReg>(from_operand, is_nan);
    MachineReg sign = from_operand;
    if (is_double) {
      GenRaw<x86_64::PsllqXRegImm>(sign, int8_t{63});
    } else {
      GenRaw<x86_64::PslldXRegImm>(sign, int8_t{31});
    }
    GenRaw<x86_64::PandnXRegXReg>(sign, result);
    GenRaw<x86_64::MovdqaXRegXReg>(result, sign);
  });
}

// FRECPE / FRSQRTE of 1, 2 or 4 FP32 lanes. x86's estimates are not Arm's, so
// look the results up. Zeros and infinities have an out-of-line path. Any other
// operand without a normal result (subnormal, too large, NaN, or negative for
// FRSQRTE) leaves the region for the interpreter.
void HeavyOptimizerFrontend::EmitFpEstimate(uint8_t rd, uint8_t rn, int lanes, bool is_rsqrt) {
  if (!success()) {
    return;
  }
  const FpEstimateTable& table = is_rsqrt ? kFrsqrteTable : kFrecpeTable;
  const auto address = reinterpret_cast<uintptr_t>(&table);
  Register base = GetImm(address);
  auto constant = [&](const FpEstimateTable::Lanes& lanes) {
    return x86_64::MemoryOperand{
        .base = base,
        .disp = static_cast<int32_t>(reinterpret_cast<uintptr_t>(&lanes) - address)};
  };
  auto copy = [&](MachineReg src) {
    MachineReg dst = AllocTempSimdReg().machine_reg();
    GenRaw<x86_64::MovdqaXRegXReg>(dst, src);
    return dst;
  };

  // Fill inactive lanes with active ones, so that they take no other path.
  MachineReg x = AllocTempSimdReg().machine_reg();
  builder_.GenGetSimd<16>(x, GetVRegOffset(rn));
  if (lanes != 4) {
    GenRaw<x86_64::PshufdXRegXRegImm>(
        x, x, static_cast<int8_t>(lanes == 1 ? 0b00'00'00'00 : 0b01'00'01'00));
  }
  MachineReg magnitude = x;
  if (!is_rsqrt) {
    magnitude = copy(x);
    GenRaw<x86_64::PandXRegOp>(magnitude, constant(table.magnitude));
  }

  // in_range = (magnitude - first <= range)
  MachineReg offset = copy(magnitude);
  GenRaw<x86_64::PsubdXRegOp>(offset, constant(table.first));
  MachineReg in_range = copy(offset);
  GenRaw<x86_64::PminudXRegOp>(in_range, constant(table.range));
  GenRaw<x86_64::PcmpeqdXRegXReg>(in_range, offset);

  MachineReg indices = copy(x);
  GenRaw<x86_64::PslldXRegImm>(indices, static_cast<int8_t>(is_rsqrt ? 8 : 9));
  GenRaw<x86_64::PsrldXRegImm>(indices, static_cast<int8_t>(is_rsqrt ? 23 : 24));
  FpRegister result = AllocTempSimdReg();
  for (int lane = 0; lane < lanes; lane++) {
    Register index = std::get<0>(
        Gen<x86_64::PextrdRegXRegImm>(indices, static_cast<int8_t>(lane)));
    x86_64::MemoryOperand entry{
        .base = base, .index = index, .scale = x86_64::Assembler::kTimesFour};
    if (lane == 0) {
      GenRaw<x86_64::MovdXRegOp>(result.machine_reg(), entry);
    } else {
      GenRaw<x86_64::PinsrdXRegOpImm>(result.machine_reg(), entry, static_cast<int8_t>(lane));
    }
  }
  MachineReg exponent = copy(magnitude);
  if (is_rsqrt) {
    GenRaw<x86_64::PsrldXRegImm>(exponent, int8_t{1});
  }
  GenRaw<x86_64::PandXRegOp>(exponent, constant(table.exponent));
  GenRaw<x86_64::PsubdXRegXReg>(result.machine_reg(), exponent);
  if (!is_rsqrt) {
    MachineReg sign = copy(x);
    GenRaw<x86_64::PxorXRegXReg>(sign, magnitude);
    GenRaw<x86_64::PorXRegXReg>(result.machine_reg(), sign);
  }

  Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(in_range));
  Register flags = std::get<0>(Gen<x86_64::CmplRegImm>(mask, 0xf));
  EmitCold(x86_64::Assembler::Condition::kNotEqual, flags, [&] {
    // is_special = zero of either sign, or an infinity (FRSQRTE: only +Inf)
    MachineReg is_special = copy(x);
    GenRaw<x86_64::PandXRegOp>(is_special, constant(table.magnitude));
    GenRaw<x86_64::PcmpeqdXRegXReg>(is_special, AllocZeroedSimdReg().machine_reg());
    MachineReg is_infinity = copy(magnitude);
    GenRaw<x86_64::PcmpeqdXRegOp>(is_infinity, constant(table.exponent));
    GenRaw<x86_64::PorXRegXReg>(is_special, is_infinity);
    GenRaw<x86_64::PorXRegXReg>(in_range, is_special);
    Register mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(in_range));
    Register flags = std::get<0>(Gen<x86_64::CmplRegImm>(mask, 0xf));
    EmitInterpretExit(x86_64::Assembler::Condition::kNotEqual, flags);

    // 1 / x is exact for them and raises Divide-by-Zero for a zero, as Arm does.
    // The other lanes divide 1 by 1.
    MachineReg divisor = copy(is_special);
    GenRaw<x86_64::PandnXRegOp>(divisor, constant(table.one));
    MachineReg special = copy(x);
    GenRaw<x86_64::PandXRegXReg>(special, is_special);
    GenRaw<x86_64::PorXRegXReg>(divisor, special);
    MachineReg quotient = AllocTempSimdReg().machine_reg();
    GenRaw<x86_64::MovdqaXRegOp>(quotient, constant(table.one));
    GenRaw<x86_64::DivpsXRegXReg>(quotient, divisor);
    GenRaw<x86_64::PandXRegXReg>(quotient, is_special);
    GenRaw<x86_64::PandnXRegXReg>(is_special, result.machine_reg());
    GenRaw<x86_64::PorXRegXReg>(quotient, is_special);
    GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), quotient);
  });

  if (lanes == 1) {
    SetVRegScalar(rd, result, /*is_double=*/false);
  } else {
    SetVRegFull(rd, result, /*q=*/lanes == 4);
  }
}

// FRECPS: 2 - n * m, FRSQRTS: (3 - n * m) / 2. Round only the final result.
// Zero times infinity gives 2 or 1.5 without raising invalid.
HeavyOptimizerFrontend::FpRegister HeavyOptimizerFrontend::EmitFpStep(uint8_t rn,
                                                                      uint8_t rm,
                                                                      bool is_double,
                                                                      bool is_scalar,
                                                                      bool is_rsqrt,
                                                                      bool q) {
  const int active = is_scalar ? 1 : (is_double || !q ? 2 : 4);
  const void* table = is_double ? (is_rsqrt ? static_cast<const void*>(&kFrsqrtsTable<double>)
                                            : &kFrecpsTable<double>)
                                : (is_rsqrt ? static_cast<const void*>(&kFrsqrtsTable<float>)
                                            : &kFrecpsTable<float>);
  Register base = GetImm(reinterpret_cast<uintptr_t>(table));
  // The tables for both types have the same layout.
  using Table = FpStepTable<float>;
  auto constant = [&](size_t offset, bool packed = false) {
    MachineReg value = AllocTempSimdReg().machine_reg();
    const x86_64::MemoryOperand lanes{.base = base, .disp = static_cast<int32_t>(offset)};
    if (!is_scalar || packed) {
      GenRaw<x86_64::MovdqaXRegOp>(value, lanes);
    } else if (is_double) {
      GenRaw<x86_64::MovsdXRegOp>(value, lanes);
    } else {
      GenRaw<x86_64::MovssXRegOp>(value, lanes);
    }
    return value;
  };
  // dst = all ones in the lanes where dst or src is a NaN.
  auto compare_unordered = [&](MachineReg dst, MachineReg src) {
    is_double ? (void)GenRaw<x86_64::CmpunordpdXRegXReg>(dst, src)
              : (void)GenRaw<x86_64::CmpunordpsXRegXReg>(dst, src);
  };
  // dst = mask ? value : dst. Changes mask and value.
  auto select = [&](MachineReg dst, MachineReg mask, MachineReg value) {
    // Each double-precision mask has identical bits in both dwords.
    if (host_platform::kHasAVX) {
      GenRaw<x86_64::VblendvpsXRegXRegXRegXReg>(dst, dst, value, mask);
      return;
    }
    GenRaw<x86_64::PandXRegXReg>(value, mask);
    GenRaw<x86_64::PandnXRegXReg>(mask, dst);
    GenRaw<x86_64::PorXRegXReg>(mask, value);
    GenRaw<x86_64::MovdqaXRegXReg>(dst, mask);
  };

  // FRECPS classifies only active exponents. Keep the full sources available
  // for forwarding until the path that needs floating-point operands.
  const bool full = q || !is_rsqrt;
  MachineReg n = GetVRegVector(rn, full).machine_reg();
  MachineReg m = GetVRegVector(rm, full).machine_reg();
  if (is_rsqrt) {
    MachineReg result = constant(offsetof(Table, minuend));
    // Handle NaNs, infinities and subnormals in the interpreter before
    // the FMA can raise an exception (notably for 0 * infinity). Adding
    // one exponent unit to |x| makes non-finites negative as signed bits.
    // Subnormals fall strictly between one and two units; keep zeros fast.
    MachineReg unit = constant(offsetof(Table, exponent_unit));
    auto exceptional = [&](MachineReg x) {
      MachineReg biased = AllocTempSimdReg().machine_reg();
      GenRaw<x86_64::MovdqaXRegXReg>(biased, x);
      if (is_double) {
        GenRaw<x86_64::PsllqXRegImm>(biased, int8_t{1});
        GenRaw<x86_64::PsrlqXRegImm>(biased, int8_t{1});
      } else {
        GenRaw<x86_64::PslldXRegImm>(biased, int8_t{1});
        GenRaw<x86_64::PsrldXRegImm>(biased, int8_t{1});
      }
      GenRaw<x86_64::PadddXRegXReg>(biased, unit);
      MachineReg mask = AllocTempSimdReg().machine_reg();
      GenRaw<x86_64::MovdqaXRegXReg>(mask, unit);
      GenRaw<x86_64::PadddXRegXReg>(mask, unit);
      GenRaw<x86_64::PcmpgtdXRegXReg>(mask, biased);
      if (is_double) {
        GenRaw<x86_64::PcmpeqqXRegXReg>(biased, unit);
      } else {
        GenRaw<x86_64::PcmpeqdXRegXReg>(biased, unit);
      }
      GenRaw<x86_64::PandnXRegXReg>(biased, mask);
      return biased;
    };
    MachineReg suspect = exceptional(n);
    if (rn != rm) GenRaw<x86_64::PorXRegXReg>(suspect, exceptional(m));
    // MOVMSKPD observes only the high dword of each double.
    Register mask = is_double ? std::get<0>(Gen<x86_64::MovmskpdRegXReg>(suspect))
                              : std::get<0>(Gen<x86_64::MovmskpsRegXReg>(suspect));
    int lanes = is_scalar ? 1 : (is_double || !q ? 2 : 4);
    Register flags = std::get<0>(Gen<x86_64::TestlRegImm>(mask, (1 << lanes) - 1));
    EmitInterpretExit(x86_64::Assembler::Condition::kNotZero, flags);

    // The top exponent bit of (e + 1) selects finite |n| >= 1. Subtract
    // one exponent unit from n and 3 in these lanes, and change the
    // final scale from 0.5 to 1. For doubles only the high dword changes.
    MachineReg shift = AllocTempSimdReg().machine_reg();
    GenRaw<x86_64::MovdqaXRegXReg>(shift, n);
    GenRaw<x86_64::PadddXRegXReg>(shift, unit);
    GenRaw<x86_64::PsrldXRegImm>(shift, is_double ? int8_t{10} : int8_t{7});
    GenRaw<x86_64::PandXRegXReg>(shift, unit);
    GenRaw<x86_64::PsubdXRegXReg>(n, shift);
    GenRaw<x86_64::PsubdXRegXReg>(result, shift);
    MachineReg half = constant(offsetof(Table, half));
    GenRaw<x86_64::PadddXRegXReg>(half, shift);
    if (is_scalar) {
      is_double ? (void)GenRaw<x86_64::Vfnmadd231sdXRegXRegXReg>(result, n, m)
                : (void)GenRaw<x86_64::Vfnmadd231ssXRegXRegXReg>(result, n, m);
    } else {
      is_double ? (void)GenRaw<x86_64::Vfnmadd231pdXRegXRegXReg>(result, n, m)
                : (void)GenRaw<x86_64::Vfnmadd231psXRegXRegXReg>(result, n, m);
    }
    // Cancellation near 3 cannot produce a nonzero subnormal difference.
    if (is_scalar) {
      is_double ? (void)GenRaw<x86_64::MulsdXRegXReg>(result, half)
                : (void)GenRaw<x86_64::MulssXRegXReg>(result, half);
    } else {
      is_double ? (void)GenRaw<x86_64::MulpdXRegXReg>(result, half)
                : (void)GenRaw<x86_64::MulpsXRegXReg>(result, half);
    }
    return FpRegister{result};
  }

  auto subtract_product = [&](MachineReg result, MachineReg n, MachineReg m) {
    if (is_scalar) {
      if (is_double) GenRaw<x86_64::Vfnmadd231sdXRegXRegXReg>(result, n, m)->set_has_side_effects();
      else GenRaw<x86_64::Vfnmadd231ssXRegXRegXReg>(result, n, m)->set_has_side_effects();
    } else {
      if (is_double) GenRaw<x86_64::Vfnmadd231pdXRegXRegXReg>(result, n, m)->set_has_side_effects();
      else GenRaw<x86_64::Vfnmadd231psXRegXRegXReg>(result, n, m)->set_has_side_effects();
    }
  };
  // A separate multiply to detect 0 * infinity would itself raise IOC
  // or lose precision. Classify the original exponents before the FMA.
  const bool pack = rn != rm && (is_scalar || !q);
  auto suspect = CopySimd(FpRegister{n}).machine_reg();
  if (pack) {
    if (is_scalar && !is_double) GenRaw<x86_64::PunpckldqXRegXReg>(suspect, m);
    else GenRaw<x86_64::PunpcklqdqXRegXReg>(suspect, m);
  }
  // MOVMSK reads only the top halfword of each lane. Shift out its sign:
  // non-finites start at 0xff00 (S) or 0xffe0 (D). Subtracting the bias
  // with unsigned saturation leaves bit 15 set exactly for these values.
  // Combine full vectors before loading the bias to save a live register.
  GenRaw<x86_64::PsllwXRegImm>(suspect, int8_t{1});
  const bool full_pair = rn != rm && !pack;
  if (full_pair && host_platform::kHasSSE4_1) {
    auto second = CopySimd(FpRegister{m}).machine_reg();
    GenRaw<x86_64::PsllwXRegImm>(second, int8_t{1});
    GenRaw<x86_64::PmaxuwXRegXReg>(suspect, second);
  }
  auto bias = constant(offsetof(Table, nonfinite_bias), /*packed=*/true);
  GenRaw<x86_64::PsubuswXRegXReg>(suspect, bias);
  if (full_pair && !host_platform::kHasSSE4_1) {
    auto second = CopySimd(FpRegister{m}).machine_reg();
    GenRaw<x86_64::PsllwXRegImm>(second, int8_t{1});
    GenRaw<x86_64::PsubuswXRegXReg>(second, bias);
    GenRaw<x86_64::PorXRegXReg>(suspect, second);
  }
  Register mask = is_double ? std::get<0>(Gen<x86_64::MovmskpdRegXReg>(suspect))
                            : std::get<0>(Gen<x86_64::MovmskpsRegXReg>(suspect));
  // Load the minuend after the exponent temporaries die, before either FMA.
  MachineReg result = constant(offsetof(Table, minuend));
  int tested = pack ? 2 * active : active;
  Register flags = std::get<0>(Gen<x86_64::TestlRegImm>(mask, (1 << tested) - 1));
  auto* ir = builder_.ir();
  auto* hot = ir->NewBasicBlock();
  auto* cold = ir->NewBasicBlock();
  auto* done = ir->NewBasicBlock();
  cold->MarkAsCold();
  ir->AddEdge(builder_.bb(), cold);
  ir->AddEdge(builder_.bb(), hot);
  using Cond = x86_64::Assembler::Condition;
  builder_.Gen<CondBranch>(Cond::kNotZero, cold, hot, flags);

  auto active_lanes = [&](MachineReg x) {
    auto clean = AllocTempSimdReg();
    // A .2S operand has the same active width as a scalar double.
    EmitScalarToSimd(clean, FpRegister{x}, !is_scalar || is_double);
    return clean.machine_reg();
  };

  builder_.StartBasicBlock(hot);
  if (!is_scalar && !q) {
    MachineReg a = active_lanes(n);
    subtract_product(result, a, rn == rm ? a : active_lanes(m));
  } else {
    subtract_product(result, n, m);
  }
  ir->AddEdge(hot, done);
  builder_.Gen<berberis::Branch>(done);

  builder_.StartBasicBlock(cold);
  if (is_scalar || !q) {
    // The comparisons are packed, even for scalar instructions.
    n = active_lanes(n);
    m = rn == rm ? n : active_lanes(m);
  }
  auto clear_if_zero = [&](MachineReg x, MachineReg other) {
    auto z = AllocZeroedSimdReg().machine_reg();
    if (is_double) GenRaw<x86_64::CmpeqpdXRegXReg>(z, other);
    else GenRaw<x86_64::CmpeqpsXRegXReg>(z, other);
    GenRaw<x86_64::PandnXRegXReg>(z, x);
    return z;
  };
  // A zero input makes the product zero even with an infinity. A NaN
  // operand still takes precedence and will replace that lane below.
  subtract_product(result, clear_if_zero(n, m), clear_if_zero(m, n));
  MachineReg nan_n = CopySimd(FpRegister{n}).machine_reg();
  MachineReg nan_m = CopySimd(FpRegister{m}).machine_reg();
  compare_unordered(nan_n, n);
  compare_unordered(nan_m, m);

  // Keep both DN alternatives and their join out of the finite path.
  // A conditional edge directly into the join would need a spill block.
  auto* canonical = ir->NewBasicBlock();
  auto* propagate = ir->NewBasicBlock();
  auto* replace = ir->NewBasicBlock();
  canonical->MarkAsCold();
  propagate->MarkAsCold();
  replace->MarkAsCold();
  auto payload = AllocTempSimdReg().machine_reg();
  auto dn = TestFpcr(1 << 25);
  ir->AddEdge(builder_.bb(), canonical);
  ir->AddEdge(builder_.bb(), propagate);
  builder_.Gen<CondBranch>(Cond::kNotZero, canonical, propagate, dn);

  builder_.StartBasicBlock(canonical);
  GenRaw<x86_64::MovdqaXRegXReg>(payload, constant(offsetof(Table, nan)));
  ir->AddEdge(canonical, replace);
  builder_.Gen<berberis::Branch>(replace);

  // FRECPS processes {-n, m}. Prefer the first NaN unless it is
  // quiet and the second is signaling.
  builder_.StartBasicBlock(propagate);
  auto quiet = constant(offsetof(Table, exponent_unit));
  GenRaw<x86_64::PsrldXRegImm>(quiet, int8_t{1});
  auto take_n = CopySimd(FpRegister{m}).machine_reg();
  GenRaw<x86_64::PandnXRegXReg>(take_n, n);
  GenRaw<x86_64::PandXRegXReg>(take_n, quiet);
  GenRaw<x86_64::PandXRegXReg>(take_n, nan_m);
  auto zero = AllocZeroedSimdReg().machine_reg();
  if (is_double) GenRaw<x86_64::PcmpeqqXRegXReg>(take_n, zero);
  else GenRaw<x86_64::PcmpeqdXRegXReg>(take_n, zero);
  GenRaw<x86_64::PandXRegXReg>(take_n, nan_n);
  auto negated = AllocOnesSimdReg().machine_reg();
  if (is_double) GenRaw<x86_64::PsllqXRegImm>(negated, int8_t{63});
  else GenRaw<x86_64::PslldXRegImm>(negated, int8_t{31});
  GenRaw<x86_64::PxorXRegXReg>(negated, n);
  GenRaw<x86_64::MovdqaXRegXReg>(payload, m);
  select(payload, take_n, negated);
  GenRaw<x86_64::PorXRegXReg>(payload, quiet);
  ir->AddEdge(propagate, replace);
  builder_.Gen<berberis::Branch>(replace);

  builder_.StartBasicBlock(replace);
  GenRaw<x86_64::PorXRegXReg>(nan_n, nan_m);
  select(result, nan_n, payload);
  ir->AddEdge(builder_.bb(), done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(done);
  return FpRegister{result};
}

static int FpLanes(bool q, bool is_double) { return q ? (is_double ? 2 : 4) : (is_double ? 1 : 2); }

// Match HalfBinary in the lite translator. Keep ordinary lanes in the
// generated region and call the exact implementation for exceptional inputs.
void HeavyOptimizerFrontend::HalfBinary(HalfBinaryArgs args) {
  if (!success()) return;
  using B = HalfBinaryArgs;
  using Vector = float __attribute__((vector_size(16), may_alias));
  using Lanes = half_arithmetic::BinaryLanes;
  const auto n = GetVRegVector(args.rn, true);
  const auto m = args.rn == args.rm ? n : GetVRegVector(args.rm, true);
  auto result = AllocTempSimdReg();
  auto exact = [&] {
    auto compute = +[](ThreadState* state, uint32_t packed, Vector x, Vector y) -> Vector {
      return std::bit_cast<Vector>(half_arithmetic::ApplyBinary(state,
                                                               std::bit_cast<B>(packed),
                                                               std::bit_cast<Lanes>(x),
                                                               std::bit_cast<Lanes>(y)));
    };
    auto [call, values] = builder_.GenCallImm(
        compute,
        GetFlagsRegister(),
        std::tuple{
            x86_64::kMachineRegRBP, std::bit_cast<uint32_t>(args), n.machine_reg(), m.machine_reg()});
    GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), values[0]);
  };
  if (!host_platform::kHasF16C) {
    exact();
    return SetVRegFull(args.rd, result, true);
  }
  const bool pair = args.op == B::kPairAdd;
  const bool wide = args.lanes == 8;
  const bool scalar = args.lanes == 1;
  auto mask = AllocZeroedSimdReg().machine_reg();
  auto load = [&](FpRegister src, bool high, bool indexed, bool divisor, bool rotate = false) {
    MachineReg v = CopySimd(src).machine_reg();
    int start = indexed ? args.index - 1 : high ? 4 : 0;
    if (start >= 4) GenRaw<x86_64::PsrldqXRegImm>(v, int8_t{8});
    if (scalar || indexed) {
      GenRaw<x86_64::PshuflwXRegXRegImm>(v, v, static_cast<int8_t>(pair ? 0x44 : (start & 3) * 0x55));
    }
    if (rotate) {
      GenRaw<x86_64::PshuflwXRegXRegImm>(v, v, static_cast<int8_t>(0xb1));
      const auto sign = EmitSplat32(args.rot == 1 ? 0x8000u : 0x80000000u);
      GenRaw<x86_64::PxorXRegXReg>(v, sign.machine_reg());
    }
    GenRaw<x86_64::Vcvtph2psXRegXReg>(v, v);
    MachineReg bits = CopySimd(FpRegister{v}).machine_reg();
    GenRaw<x86_64::PslldXRegImm>(bits, int8_t{1});
    GenRaw<x86_64::PmaxudXRegXReg>(mask, bits);
    if (divisor) {
      GenRaw<x86_64::PcmpeqdXRegXReg>(bits, AllocZeroedSimdReg().machine_reg());
      GenRaw<x86_64::PorXRegXReg>(mask, bits);
    }
    return v;
  };
  MachineReg a = load(n, false, false, false);
  MachineReg b = load(m, false, args.index, args.op == B::kDiv, args.rot);
  MachineReg c, d;
  if (wide) {
    c = load(n, true, false, false);
    d = load(m, true, args.index, args.op == B::kDiv, args.rot);
    if (pair) std::swap(b, c);
  }
  auto* ir = builder_.ir();
  auto* slow = ir->NewBasicBlock();
  slow->MarkAsCold();
  auto guard = [&](MachineReg flags) {
    auto* fast = ir->NewBasicBlock();
    ir->AddEdge(builder_.bb(), slow);
    ir->AddEdge(builder_.bb(), fast);
    builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, slow, fast, flags);
    builder_.StartBasicBlock(fast);
  };
  GenRaw<x86_64::PsrldXRegImm>(mask, int8_t{24});
  GenRaw<x86_64::PcmpeqdXRegXReg>(mask, EmitSplat32(255).machine_reg());
  auto special = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(mask));
  auto fpcr = std::get<0>(Gen<x86_64::MovlRegOp>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}));
  fpcr = std::get<0>(GenInPlace<x86_64::AndlRegImm>(fpcr, int32_t{half_arithmetic::kFz16}));
  guard(std::get<1>(GenInPlace<x86_64::OrlRegReg>(special, fpcr)));
  auto compute = [&](MachineReg x, MachineReg y) {
    switch (args.op) {
      case B::kPairAdd: GenRaw<x86_64::HaddpsXRegXReg>(x, y); break;
      case B::kAdd: GenRaw<x86_64::AddpsXRegXReg>(x, y); break;
      case B::kAbsDiff:
      case B::kSub: GenRaw<x86_64::SubpsXRegXReg>(x, y); break;
      case B::kDiv: GenRaw<x86_64::DivpsXRegXReg>(x, y); break;
      default: GenRaw<x86_64::MulpsXRegXReg>(x, y); break;
    }
  };
  compute(a, b);
  if (wide) compute(c, d);
  if (args.op != B::kAdd && args.op != B::kSub && args.op != B::kAbsDiff && !pair) {
    auto bound = EmitSplat32(half_convert::kBoundary).machine_reg();
    auto boundary = [&](MachineReg x) {
      MachineReg bits = CopySimd(FpRegister{x}).machine_reg();
      GenRaw<x86_64::PslldXRegImm>(bits, int8_t{1});
      GenRaw<x86_64::PsrldXRegImm>(bits, int8_t{15});
      GenRaw<x86_64::PcmpeqdXRegXReg>(bits, bound);
      return bits;
    };
    MachineReg tiny = boundary(a);
    if (wide) GenRaw<x86_64::PorXRegXReg>(tiny, boundary(c));
    auto bits = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(tiny));
    guard(std::get<0>(Gen<x86_64::TestlRegReg>(bits, bits)));
  }
  GenRaw<x86_64::Vcvtps2phXRegXRegImm>(result.machine_reg(), a, int8_t{4});
  if (wide) {
    GenRaw<x86_64::Vcvtps2phXRegXRegImm>(c, c, int8_t{4});
    GenRaw<x86_64::PunpcklqdqXRegXReg>(result.machine_reg(), c);
  }
  if (args.op == B::kAbsDiff) {
    GenRaw<x86_64::PandXRegXReg>(result.machine_reg(), EmitSplat32(0x7fff7fff).machine_reg());
  }
  if (scalar) {
    MachineReg lane = AllocOnesSimdReg().machine_reg();
    GenRaw<x86_64::PsrldqXRegImm>(lane, int8_t{14});
    GenRaw<x86_64::PandXRegXReg>(result.machine_reg(), lane);
    if (args.op == B::kNegMul) {
      GenRaw<x86_64::PsllwXRegImm>(lane, int8_t{15});
      GenRaw<x86_64::PxorXRegXReg>(result.machine_reg(), lane);
    }
  }
  auto* done = ir->NewBasicBlock();
  ir->AddEdge(builder_.bb(), done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(slow);
  exact();
  ir->AddEdge(slow, done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(done);
  SetVRegFull(args.rd, result, true);
}

void HeavyOptimizerFrontend::HalfFixed(HalfFixedArgs args) {
  if (!success()) return;
  const auto src = GetVRegScalar(args.rn, /*is_double=*/false);
  auto bits = std::get<0>(Gen<x86_64::PextrwRegXRegImm>(src.machine_reg(), int8_t{0}));
  auto operands = std::tuple{x86_64::kMachineRegRBP, bits, std::bit_cast<uint32_t>(args)};
  auto [call, result] = builder_.GenCallImm(&half_convert::ConvertFixed, GetFlagsRegister(), operands);
  SetVRegScalarFromGp(args.rd, result[0], /*is_double=*/false);
}

void HeavyOptimizerFrontend::Fcvtxn(uint8_t rd, uint8_t rn, bool scalar, bool high) {
  if (!success()) return;
  using namespace fcvtxn;
  const auto src = GetVRegVector(rn, true);
  auto value = CopySimd(src).machine_reg();
  if (scalar) GenRaw<x86_64::MovqXRegXReg>(value, value);
  auto exponent = AllocTempSimdReg().machine_reg();
  GenRaw<x86_64::PshufdXRegXRegImm>(exponent, value, static_cast<int8_t>(scalar ? 0x55 : 0xdd));
  GenRaw<x86_64::PslldXRegImm>(exponent, int8_t{1});
  GenRaw<x86_64::PsrldXRegImm>(exponent, int8_t{21});
  GenRaw<x86_64::PadddXRegXReg>(exponent, EmitSplat32(0x80000000u - kFirst).machine_reg());
  GenRaw<x86_64::PcmpgtdXRegXReg>(exponent, EmitSplat32(0x80000000u + kLast - kFirst).machine_reg());
  auto mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(exponent));
  auto flags = std::get<0>(Gen<x86_64::TestlRegReg>(mask, mask));
  auto* ir = builder_.ir();
  auto* slow = ir->NewBasicBlock();
  auto* fast = ir->NewBasicBlock();
  auto* done = ir->NewBasicBlock();
  slow->MarkAsCold();
  ir->AddEdge(builder_.bb(), slow);
  ir->AddEdge(builder_.bb(), fast);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, slow, fast, flags);

  builder_.StartBasicBlock(fast);
  auto out = AllocTempSimdReg();
  auto exact = AllocTempSimdReg().machine_reg();
  auto one = EmitSplat32(1).machine_reg();
  // Match Lite: undo rounding away from zero, then jam the discarded bits.
  GenRaw<x86_64::Cvtpd2psXRegXReg>(out.machine_reg(), value);
  GenRaw<x86_64::Cvtps2pdXRegXReg>(exact, out.machine_reg());
  GenRaw<x86_64::CmpeqpdXRegXReg>(exact, value);
  GenRaw<x86_64::PshufdXRegXRegImm>(exact, exact, int8_t{8});
  GenRaw<x86_64::PsrlqXRegImm>(value, int8_t{29});
  GenRaw<x86_64::PshufdXRegXRegImm>(value, value, int8_t{8});
  GenRaw<x86_64::PxorXRegXReg>(value, out.machine_reg());
  GenRaw<x86_64::PandXRegXReg>(value, one);
  GenRaw<x86_64::PsubdXRegXReg>(out.machine_reg(), value);
  GenRaw<x86_64::PandnXRegXReg>(exact, one);
  GenRaw<x86_64::PorXRegXReg>(out.machine_reg(), exact);
  ir->AddEdge(fast, done);
  builder_.Gen<berberis::Branch>(done);

  builder_.StartBasicBlock(slow);
  using Vector = float __attribute__((vector_size(16), may_alias));
  auto compute = +[](ThreadState* state, uint32_t mode, Vector x) -> uint64_t {
    return Apply(state, static_cast<Form>(mode), std::bit_cast<__uint128_t>(x));
  };
  const auto form = scalar ? kScalar : high ? kHigh : kLow;
  auto operands = std::tuple{x86_64::kMachineRegRBP, static_cast<uint32_t>(form), src.machine_reg()};
  auto [call, result] = builder_.GenCallImm(compute, GetFlagsRegister(), operands);
  GenRaw<x86_64::MovqXRegReg>(out.machine_reg(), result[0]);
  ir->AddEdge(slow, done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(done);
  SetVRegNarrow(rd, out, high);
}

void HeavyOptimizerFrontend::HalfMinMax(HalfMinMaxArgs args) {
  if (!success()) return;
  const auto n = GetVRegVector(args.rn, args.lanes == 8);
  const auto m = args.rn == args.rm ? n : GetVRegVector(args.rm, args.lanes == 8);
  auto result = AllocTempSimdReg();
  auto exact = [&] {
    using Vector = float __attribute__((vector_size(16), may_alias));
    auto compute = +[](ThreadState* state, uint32_t packed, Vector x, Vector y) -> Vector {
      return std::bit_cast<Vector>(HalfMinMaxResult(state,
                                                   std::bit_cast<HalfMinMaxArgs>(packed),
                                                   std::bit_cast<HalfLanes>(x),
                                                   std::bit_cast<HalfLanes>(y)));
    };
    auto [call, values] = builder_.GenCallImm(
        compute,
        GetFlagsRegister(),
        std::tuple{
            x86_64::kMachineRegRBP, std::bit_cast<uint32_t>(args), n.machine_reg(), m.machine_reg()});
    GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), values[0]);
  };
  if (!args.propagate_nan) {
    exact();
    return SetVRegFull(args.rd, result, true);
  }
  auto load = [&](FpRegister src, int8_t lane) {
    if (args.lanes > 2) return CopySimd(src).machine_reg();
    auto value = std::get<0>(Gen<x86_64::PextrwRegXRegImm>(src.machine_reg(), lane));
    return std::get<0>(Gen<x86_64::MovdXRegReg>(value));
  };
  MachineReg a = load(n, 0);
  MachineReg b = load(m, args.lanes == 2 ? 1 : 0);
  auto mag = EmitSplat32(0x7fff7fff).machine_reg();
  auto t = CopySimd(FpRegister{a}).machine_reg();
  auto u = CopySimd(FpRegister{b}).machine_reg();
  GenRaw<x86_64::PandXRegXReg>(t, mag);
  GenRaw<x86_64::PandXRegXReg>(u, mag);
  GenRaw<x86_64::PmaxswXRegXReg>(t, u);
  GenRaw<x86_64::PcmpgtwXRegXReg>(t, EmitSplat32(0x7c007c00).machine_reg());
  // MOVMSKPS sees only the high word, so fold the low-word flags into it.
  u = CopySimd(FpRegister{t}).machine_reg();
  GenRaw<x86_64::PslldXRegImm>(u, int8_t{16});
  GenRaw<x86_64::PorXRegXReg>(t, u);
  auto mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(t));
  auto flags = std::get<0>(Gen<x86_64::TestlRegReg>(mask, mask));
  auto* ir = builder_.ir();
  auto* slow = ir->NewBasicBlock();
  slow->MarkAsCold();
  auto* fast = ir->NewBasicBlock();
  ir->AddEdge(builder_.bb(), slow);
  ir->AddEdge(builder_.bb(), fast);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, slow, fast, flags);
  builder_.StartBasicBlock(fast);
  if (args.form == HalfMinMaxArgs::kPairwise) {
    if (args.lanes == 4) {
      GenRaw<x86_64::PunpcklqdqXRegXReg>(a, b);
      b = AllocZeroedSimdReg().machine_reg();
    }
    t = CopySimd(FpRegister{a}).machine_reg();
    u = CopySimd(FpRegister{b}).machine_reg();
    GenRaw<x86_64::PslldXRegImm>(a, int8_t{16});
    GenRaw<x86_64::PslldXRegImm>(b, int8_t{16});
    GenRaw<x86_64::PsradXRegImm>(a, int8_t{16});
    GenRaw<x86_64::PsradXRegImm>(b, int8_t{16});
    GenRaw<x86_64::PackssdwXRegXReg>(a, b);
    GenRaw<x86_64::PsradXRegImm>(t, int8_t{16});
    GenRaw<x86_64::PsradXRegImm>(u, int8_t{16});
    GenRaw<x86_64::PackssdwXRegXReg>(t, u);
    b = t;
  }
  // Reverse the negative magnitudes to use signed word order (-0 < +0).
  auto flip = [&](MachineReg x) {
    auto sign = CopySimd(FpRegister{x}).machine_reg();
    GenRaw<x86_64::PsrawXRegImm>(sign, int8_t{15});
    GenRaw<x86_64::PandXRegXReg>(sign, mag);
    GenRaw<x86_64::PxorXRegXReg>(x, sign);
  };
  flip(a);
  flip(b);
  if (args.is_min) GenRaw<x86_64::PminswXRegXReg>(a, b);
  else GenRaw<x86_64::PmaxswXRegXReg>(a, b);
  flip(a);

  // FZ16 is monotone even at signed zero. Flush just the winning value.
  Register limit = std::get<0>(Gen<x86_64::MovlRegOp>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}));
  limit = std::get<0>(GenInPlace<x86_64::AndlRegImm>(limit, int32_t{half_compare::kFz16}));
  limit = std::get<0>(GenInPlace<x86_64::ShrlRegImm>(limit, int8_t{9}));
  t = std::get<0>(Gen<x86_64::MovdXRegReg>(limit));
  GenRaw<x86_64::PshuflwXRegXRegImm>(t, t, int8_t{0});
  GenRaw<x86_64::PunpcklqdqXRegXReg>(t, t);
  GenRaw<x86_64::PandXRegXReg>(mag, a);
  GenRaw<x86_64::PcmpgtwXRegXReg>(t, mag);
  GenRaw<x86_64::PandXRegXReg>(t, mag);
  GenRaw<x86_64::PxorXRegXReg>(a, t);
  GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), a);
  auto* done = ir->NewBasicBlock();
  ir->AddEdge(builder_.bb(), done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(slow);
  exact();
  ir->AddEdge(slow, done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(done);
  SetVRegFull(args.rd, result, true);
}

void HeavyOptimizerFrontend::FpDataProc2(const Decoder::FpDataProc2Args& args) {
  if (args.ftype > 0b01) return FpDataProc2Lowering(args);
  if (args.opcode >= 0b0100 && args.opcode <= 0b0111) {  // FMAX, FMIN, FMAXNM, FMINNM
    FpNaNGuardSources(args.rn, args.rm, args.ftype == 0b01, 1);
  }
  FpDataProc2Lowering(args);
}

void HeavyOptimizerFrontend::HalfComplex(HalfComplexArgs args) {
  if (!success()) return;
  auto load = [&](unsigned r) { return GetVRegVector(r, true).machine_reg(); };
  auto [call, result] = builder_.GenCallImm(
      &HalfComplexLanes,
      GetFlagsRegister(),
      std::tuple{x86_64::kMachineRegRBP, std::bit_cast<uint32_t>(args),
                 load(args.rn), load(args.rm), load(args.rd)},
      "HalfComplexLanes");
  SetVRegFull(args.rd, FpRegister{result[0]}, true);
}

// For a normalized half root in [1, 2), a half midpoint squared has
// an odd numerator over 2^22. Its distance from the scaled half input
// is at least 2^-22, so the root is more than half a binary32 ulp from
// the midpoint. Directed rounding composes when both stages use the same RC.
MachineBasicBlock* HeavyOptimizerFrontend::GuardHalfFrint(
    uint8_t rd, uint8_t rn, unsigned lanes, int8_t imm) {
  using namespace half_arithmetic;
  if (imm != kMinus && imm != kPlus && imm != kExact && imm != kCurrent) return nullptr;
  auto fpcr = std::get<0>(Gen<x86_64::MovlRegOp>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}));
  auto flags = std::get<0>(Gen<x86_64::TestlRegImm>(fpcr, int32_t{kFrintControl}));
  auto* ir = builder_.ir();
  auto* fast = ir->NewBasicBlock();
  auto* slow = ir->NewBasicBlock();
  auto* done = ir->NewBasicBlock();
  slow->MarkAsCold();
  ir->AddEdge(builder_.bb(), slow);
  ir->AddEdge(builder_.bb(), fast);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, slow, fast, flags);
  builder_.StartBasicBlock(slow);
  using Vector = float __attribute__((vector_size(16), may_alias));
  auto compute = +[](ThreadState* state, uint32_t args, Vector value) -> Vector {
    return std::bit_cast<Vector>(ApplyFrint(state, args, std::bit_cast<FrintLanes>(value)));
  };
  auto operands = std::tuple{x86_64::kMachineRegRBP, lanes | (imm << 4),
                             GetVRegVector(rn, true).machine_reg()};
  auto [call, result] = builder_.GenCallImm(compute, GetFlagsRegister(), operands);
  builder_.GenSetSimd<16>(GetVRegOffset(rd), result[0]);
  ir->AddEdge(slow, done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(fast);
  return done;
}

void HeavyOptimizerFrontend::FinishHalfFrint(MachineBasicBlock* done) {
  if (!done) return;
  builder_.ir()->AddEdge(builder_.bb(), done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(done);
}

void HeavyOptimizerFrontend::HalfSqrt(uint8_t rd, uint8_t rn, uint8_t lanes) {
  if (!success()) return;
  const auto src = GetVRegVector(rn, true);
  auto result = AllocTempSimdReg();
  auto exact = [&] {
    using Vector = float __attribute__((vector_size(16), may_alias));
    auto compute = +[](ThreadState* state, uint32_t count, Vector value) -> Vector {
      return std::bit_cast<Vector>(half_arithmetic::ApplySqrt(
          state, count, std::bit_cast<half_arithmetic::SqrtLanes>(value)));
    };
    auto [call, out] = builder_.GenCallImm(
        compute, GetFlagsRegister(),
        std::tuple{x86_64::kMachineRegRBP, static_cast<uint32_t>(lanes), src.machine_reg()});
    GenRaw<x86_64::MovdqaXRegXReg>(result.machine_reg(), out[0]);
  };
  if (!host_platform::kHasF16C) {
    exact();
    return SetVRegFull(rd, result, true);
  }
  auto lo = CopySimd(src).machine_reg();
  if (lanes == 1) {
    GenRaw<x86_64::PslldqXRegImm>(lo, int8_t{14});
    GenRaw<x86_64::PsrldqXRegImm>(lo, int8_t{14});
  }
  GenRaw<x86_64::Vcvtph2psXRegXReg>(lo, lo);
  MachineReg hi;
  MachineReg signs = lo;
  if (lanes == 8) {
    hi = CopySimd(src).machine_reg();
    GenRaw<x86_64::PsrldqXRegImm>(hi, int8_t{8});
    GenRaw<x86_64::Vcvtph2psXRegXReg>(hi, hi);
    signs = CopySimd(FpRegister{lo}).machine_reg();
    GenRaw<x86_64::PorXRegXReg>(signs, hi);
  }
  auto mask = std::get<0>(Gen<x86_64::MovmskpsRegXReg>(signs));
  auto fpcr = std::get<0>(Gen<x86_64::MovlRegOp>(
      {.base = x86_64::kMachineRegRBP, .disp = offsetof(ThreadState, cpu.cached_fpcr)}));
  fpcr = std::get<0>(GenInPlace<x86_64::AndlRegImm>(fpcr, int32_t{half_arithmetic::kSqrtControl}));
  auto flags = std::get<1>(GenInPlace<x86_64::OrlRegReg>(mask, fpcr));
  auto* ir = builder_.ir();
  auto* fast = ir->NewBasicBlock();
  auto* slow = ir->NewBasicBlock();
  auto* done = ir->NewBasicBlock();
  slow->MarkAsCold();
  ir->AddEdge(builder_.bb(), slow);
  ir->AddEdge(builder_.bb(), fast);
  builder_.Gen<CondBranch>(x86_64::Assembler::Condition::kNotZero, slow, fast, flags);
  builder_.StartBasicBlock(fast);
  GenRaw<x86_64::SqrtpsXRegXReg>(lo, lo);
  GenRaw<x86_64::Vcvtps2phXRegXRegImm>(result.machine_reg(), lo, int8_t{4});
  if (lanes == 8) {
    GenRaw<x86_64::SqrtpsXRegXReg>(hi, hi);
    GenRaw<x86_64::Vcvtps2phXRegXRegImm>(hi, hi, int8_t{4});
    GenRaw<x86_64::PunpcklqdqXRegXReg>(result.machine_reg(), hi);
  }
  ir->AddEdge(fast, done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(slow);
  exact();
  ir->AddEdge(slow, done);
  builder_.Gen<berberis::Branch>(done);
  builder_.StartBasicBlock(done);
  SetVRegFull(rd, result, true);
}

void HeavyOptimizerFrontend::HalfStep(HalfStepArgs args) {
  if (!success()) return;
  const auto n = GetVRegVector(args.rn, true);
  const auto m = args.rn == args.rm ? n : GetVRegVector(args.rm, true);
  auto [call, result] = builder_.GenCallImm(
      &HalfStepLanes,
      GetFlagsRegister(),
      std::tuple{x86_64::kMachineRegRBP, std::bit_cast<uint32_t>(args),
                 n.machine_reg(), m.machine_reg()},
      "HalfStepLanes");
  SetVRegFull(args.rd, FpRegister{result[0]}, true);
}

void HeavyOptimizerFrontend::HalfFma(HalfFmaArgs args) {
  if (!success()) return;
  const auto n = GetVRegVector(args.rn, true);
  const auto m = args.rn == args.rm ? n : GetVRegVector(args.rm, true);
  const auto a = args.ra == args.rn ? n : args.ra == args.rm ? m : GetVRegVector(args.ra, true);
  auto [call, result] = builder_.GenCallImm(
      &FusedHalfLanes,
      GetFlagsRegister(),
      std::tuple{x86_64::kMachineRegRBP, std::bit_cast<uint32_t>(args),
                 n.machine_reg(), m.machine_reg(), a.machine_reg()},
      "FusedHalfLanes");
  SetVRegFull(args.rd, FpRegister{result[0]}, true);
}

void HeavyOptimizerFrontend::HalfCompareMask(HalfMaskArgs args) {
  if (!success()) return;
  const auto n = GetVRegVector(args.rn, true);
  const auto m = args.rn == args.rm ? n : GetVRegVector(args.rm, true);
  auto [call, result] = builder_.GenCallImm(
      &CompareHalfLanes,
      GetFlagsRegister(),
      std::tuple{x86_64::kMachineRegRBP, std::bit_cast<uint32_t>(args),
                 n.machine_reg(), m.machine_reg()},
      "CompareHalfLanes");
  SetVRegFull(args.rd, FpRegister{result[0]}, true);
}

void HeavyOptimizerFrontend::AdvSimdThreeSame(const Decoder::AdvSimdThreeSameArgs& args) {
  using O = Decoder::AdvSimdThreeSameOpcode;
  const O op = args.opcode;
  const bool min_max = op == O::kFmaxV || op == O::kFminV || op == O::kFmaxnmV ||
                       op == O::kFminnmV || op == O::kFmaxpV || op == O::kFminpV ||
                       op == O::kFmaxnmpV || op == O::kFminnmpV;
  FpRegister n = no_fp_register, m = no_fp_register;
  if (min_max && !args.is_fp16) {
    const bool is_double = args.size & 1;
    std::tie(n, m) =
        FpNaNGuardSources(args.rn, args.rm, is_double, FpLanes(args.q, is_double));
  }
  AdvSimdThreeSameLowering(args, n, m);
}

void HeavyOptimizerFrontend::AdvSimdTwoRegMisc(const Decoder::AdvSimdTwoRegMiscArgs& args) {
  using O = Decoder::AdvSimdTwoRegMiscOpcode;
  const bool across_min_max = args.opcode == O::kFmaxv || args.opcode == O::kFminv ||
                             args.opcode == O::kFmaxnmv || args.opcode == O::kFminnmv;
  if (across_min_max && !args.is_fp16) {
    FpNaNGuardSources(args.rn, args.rn, /*is_double=*/false, 4);  // .4S
  }
  AdvSimdTwoRegMiscLowering(args);
}

}  // namespace berberis
