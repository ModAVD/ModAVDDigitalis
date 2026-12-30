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

#ifndef BERBERIS_DECODER_ARM64_SEMANTICS_PLAYER_H_
#define BERBERIS_DECODER_ARM64_SEMANTICS_PLAYER_H_

#include "berberis/decoder/arm64/decoder.h"

namespace berberis {

// The two JITs pass a decoded instruction in a single 32-bit immediate.
// A scalar pairwise instruction is a reduction of two input lanes.
struct HalfMinMaxArgs {
  enum Form : uint8_t { kElementwise, kPairwise, kReduce };
  uint8_t rd;
  uint8_t rn;
  uint8_t rm;
  uint8_t lanes : 4;
  uint8_t is_min : 1;
  Form form : 2;
  uint8_t propagate_nan : 1;
};
static_assert(sizeof(HalfMinMaxArgs) == sizeof(uint32_t));

// FP16 binary arithmetic. The optional index selects a lane of Vm.8H.
struct HalfBinaryArgs {
  enum Op : uint32_t { kMul, kDiv, kAdd, kSub, kNegMul, kMulX, kAbsDiff, kPairAdd };
  uint32_t rd : 5;
  uint32_t rn : 5;
  uint32_t rm : 5;
  uint32_t lanes : 4;
  uint32_t index : 4;  // zero for unindexed, otherwise lane + 1
  Op op : 3;
  uint32_t rot : 2 = 0;  // FCADD rotates Vm by 1 or 3 quarter turns.
  uint32_t reserved : 4 = 0;
};
static_assert(sizeof(HalfBinaryArgs) == sizeof(uint32_t));

// One immediate describes scalar, vector and indexed half-precision FMAs.
// An index of 8 means use the corresponding lane rather than a broadcast.
struct HalfFmaArgs {
  static constexpr uint8_t kByLane = 8;
  uint32_t rd : 5;
  uint32_t rn : 5;
  uint32_t rm : 5;
  uint32_t ra : 5;
  uint32_t lanes : 4;
  uint32_t index : 4;
  uint32_t negate_n : 1;
  uint32_t negate_a : 1;
  uint32_t reserved : 2 = 0;
};
static_assert(sizeof(HalfFmaArgs) == sizeof(uint32_t));

struct HalfFixedArgs {
  uint8_t rd;
  uint8_t rn;
  uint8_t fbits;
  uint8_t is_unsigned : 1;
  uint8_t to_integer : 1;
  uint8_t reserved : 6 = 0;
};
static_assert(sizeof(HalfFixedArgs) == sizeof(uint32_t));

// Decoded half comparisons produce one all-ones or all-zero mask per lane.
// Both JITs can pass the descriptor as one immediate.
struct HalfMaskArgs {
  enum Predicate : uint8_t { kEq, kGe, kGt, kLe, kLt, kAbsGe, kAbsGt };
  uint8_t rd;
  uint8_t rn;
  uint8_t rm;
  uint8_t lanes : 4;
  Predicate predicate : 3;
  uint8_t zero : 1;
};
static_assert(sizeof(HalfMaskArgs) == sizeof(uint32_t));

struct HalfComplexArgs {
  uint32_t rd : 5;
  uint32_t rn : 5;
  uint32_t rm : 5;
  uint32_t lanes : 4;
  uint32_t rot : 2;    // Quarter turns.
  uint32_t index : 3;  // Zero for vector, otherwise complex pair index + 1.
  uint32_t reserved : 8 = 0;
};
static_assert(sizeof(HalfComplexArgs) == sizeof(uint32_t));

struct HalfStepArgs {
  uint8_t rd;
  uint8_t rn;
  uint8_t rm;
  uint8_t lanes : 7;
  uint8_t rsqrt : 1;
};
static_assert(sizeof(HalfStepArgs) == sizeof(uint32_t));

// This class expresses the semantics of ARM64 instructions by calling a sequence of
// SemanticsListener callbacks.
template <class SemanticsListener>
class SemanticsPlayer {
 public:
  using Decoder = Decoder<SemanticsPlayer>;
  using Register = typename SemanticsListener::Register;

  explicit SemanticsPlayer(SemanticsListener* listener) : listener_(listener) {}

  // Decoder's InsnConsumer implementation.

  void AddSubImm(const typename Decoder::AddSubImmArgs& args) {
    // Rn=31 means SP for ADD/SUB (immediate).
    Register src = GetRegOrSp(args.src);
    if constexpr (requires { listener_->CompareImm(args.is_64bit, src, args.imm); }) {
      // CMN #k has the same NZCV as CMP #-k for nonzero ARM immediates.
      // The negated imm12 (optionally shifted by 12) fits a signed imm32.
      // CMN #0 clears carry, whereas CMP #0 always sets it.
      if (args.set_flags && args.dst == 31 && (args.is_sub || args.imm != 0)) {
        listener_->CompareImm(args.is_64bit, src, args.is_sub ? args.imm : 0u - args.imm);
        return;
      }
    }
    Register result = listener_->AddSubImm(args.is_sub, args.set_flags, args.is_64bit,
                                           src, args.imm);
    if (args.set_flags) {
      // When S is set, Rd=31 means ZR (write to nowhere), flags are the real output.
      SetRegOrIgnore(args.dst, result);
    } else {
      // When S is not set, Rd=31 means SP.
      SetRegOrSp(args.dst, result);
    }
  }

  // Both operands use ZR for register 31, unlike the adjacent tagged adds.
  void UnsignedMinMaxImm(const typename Decoder::UnsignedMinMaxImmArgs& args) {
    Register src = GetRegOrZero(args.src);
    Register result = listener_->UnsignedMinMaxImm(args.is_64bit, args.is_min, src, args.imm);
    SetRegOrIgnore(args.dst, result);
  }

  // ADDG/SUBG (add/subtract immediate, with tags).
  // Rn/Rd = 31 mean SP (not ZR). The listener does the address + tag-nibble
  // arithmetic on the value; the player handles the SP read/write.
  void AddSubImmTags(const typename Decoder::AddSubImmTagsArgs& args) {
    Register src = GetRegOrSp(args.src);
    Register result = listener_->AddSubImmTags(args.is_sub, src, args.uimm6, args.uimm4);
    SetRegOrSp(args.dst, result);
  }

  void LogicalImm(const typename Decoder::LogicalImmArgs& args) {
    Register src = GetRegOrZero(args.src);
    if constexpr (requires { listener_->TestBits(args.is_64bit, src, args.imm); }) {
      if (args.opcode == Decoder::LogicalImmOpcode::kAnds && args.dst == 31) {
        listener_->TestBits(args.is_64bit, src, args.imm);
        return;
      }
    }
    Register result = listener_->LogicalImm(args.opcode, args.is_64bit, src, args.imm);
    if (args.opcode == Decoder::LogicalImmOpcode::kAnds) {
      // ANDS: Rd=31 means ZR (write flags only).
      SetRegOrIgnore(args.dst, result);
    } else {
      // AND/ORR/EOR: Rd=31 means SP.
      SetRegOrSp(args.dst, result);
    }
  }

  void MoveWide(const typename Decoder::MoveWideArgs& args) {
    if (args.opcode == Decoder::MoveWideOpcode::kMovk) {
      // MOVK: keep other bits of the destination register, insert 16-bit immediate.
      Register current = (args.dst != 31) ? listener_->GetReg(args.dst) : listener_->GetImm(0);
      Register result = listener_->MoveWideKeep(current, args.imm, args.shift, args.is_64bit);
      SetRegOrIgnore(args.dst, result);
    } else {
      Register result = listener_->MoveWide(args.opcode, args.is_64bit, args.imm, args.shift);
      SetRegOrIgnore(args.dst, result);
    }
  }

  void PcRelAddr(const typename Decoder::PcRelAddrArgs& args) {
    Register result = listener_->PcRelAddr(args.is_adrp, args.offset);
    SetRegOrIgnore(args.dst, result);
  }

  // LDR/LDRSW (literal) — PC-relative integer load. The listener
  // computes the target address from `(insn_addr + offset)` and reads
  // `size` bytes; LDRSW sign-extends 32→64. PRFM literal is decoded as
  // Nop() upstream, so this handler is reached only for the load forms.
  void LoadLiteral(const typename Decoder::LoadLiteralArgs& args) {
    Register result = listener_->LoadLiteral(args.size, args.is_signed, args.offset);
    SetRegOrIgnore(args.rt, result);
  }

  void Bitfield(const typename Decoder::BitfieldArgs& args) {
    Register src = GetRegOrZero(args.src);
    // Only BFM merges with the old destination; the others ignore dst_val.
    Register dst_val = (args.opcode == Decoder::BitfieldOpcode::kBfm) ? GetRegOrZero(args.dst) : src;
    Register result = listener_->Bitfield(args.opcode, args.is_64bit, dst_val, src,
                                          args.immr, args.imms);
    SetRegOrIgnore(args.dst, result);
  }

  void BranchImm(const typename Decoder::BranchImmArgs& args) {
    if (args.is_link) {
      // BL: save return address in X30.
      Register ret_addr = listener_->GetImm(listener_->GetInsnAddr() + 4);
      listener_->SetReg(30, ret_addr);
    }
    listener_->Branch(args.offset);
  }

  void BranchCond(const typename Decoder::BranchCondArgs& args) {
    listener_->BranchCond(args.cond, args.offset);
  }

  void BranchReg(const typename Decoder::BranchRegArgs& args) {
    Register target = GetRegOrZero(args.src);
    if (args.is_link) {
      // BLR: save return address in X30.
      // snapshot target before overwriting X30.
      // For BLR X30 (or any BLR Xn where Xn maps to the same host register as
      // X30), SetReg(30, ret_addr) would clobber the host register that still
      // holds the original branch target. Copy target to a fresh temp first so
      // ExitRegionIndirect jumps to the correct address.
      if (args.src == 30) {
        target = listener_->Copy(target);
      }
      Register ret_addr = listener_->GetImm(listener_->GetInsnAddr() + 4);
      listener_->SetReg(30, ret_addr);
    }
    listener_->BranchRegister(target, args.is_link);
  }

  void CompareAndBranch(const typename Decoder::CompareAndBranchArgs& args) {
    Register src = GetRegOrZero(args.src);
    listener_->CompareAndBranch(args.is_nonzero, args.is_64bit, src, args.offset);
  }

  void CmpBranch(const typename Decoder::CmpBranchArgs& args) {
    Register lhs = GetRegOrZero(args.rt);
    Register rhs = args.immediate ? listener_->GetImm(args.operand) : GetRegOrZero(args.operand);
    if (args.width < 32) {
      // CBB and CBH compare the low byte or halfword of both registers.
      using C = typename Decoder::Condition;
      using B = typename Decoder::BitfieldOpcode;
      const auto extend = args.cond == C::kGt || args.cond == C::kGe ? B::kSbfm : B::kUbfm;
      lhs = listener_->Bitfield(extend, false, lhs, lhs, 0, args.width - 1);
      rhs = listener_->Bitfield(extend, false, rhs, rhs, 0, args.width - 1);
    }
    listener_->CmpBranch(args.cond, args.width == 64, lhs, rhs, args.offset);
  }

  void TestAndBranch(const typename Decoder::TestAndBranchArgs& args) {
    Register src = GetRegOrZero(args.src);
    listener_->TestAndBranch(args.is_nonzero, src, args.bit, args.offset);
  }

  void LoadStoreImm(const typename Decoder::LoadStoreImmArgs& args) {
    // Rn=31 means SP for load/store.
    Register base = GetRegOrSp(args.rn);
    if (args.is_store) {
      Register data = GetRegOrZero(args.rt);
      listener_->Store(args.size, base, args.offset, data);
    } else {
      Register result = listener_->Load(args.size, args.is_signed, args.is_64bit_target,
                                        base, args.offset);
      SetRegOrIgnore(args.rt, result);
    }
  }

  void LoadStoreImmPreIndex(const typename Decoder::LoadStoreImmArgs& args) {
    Register base = GetRegOrSp(args.rn);
    Register new_base = listener_->AddImm(base, args.offset);
    if (args.is_store) {
      Register data = GetRegOrZero(args.rt);
      listener_->Store(args.size, new_base, 0, data);
    } else {
      Register result = listener_->Load(args.size, args.is_signed, args.is_64bit_target,
                                        new_base, 0);
      SetRegOrIgnore(args.rt, result);
    }
    // Write back the new base address.
    SetRegOrSp(args.rn, new_base);
  }

  void LoadStoreImmPostIndex(const typename Decoder::LoadStoreImmArgs& args) {
    Register base = GetRegOrSp(args.rn);
    if (args.is_store) {
      Register data = GetRegOrZero(args.rt);
      listener_->Store(args.size, base, 0, data);
    } else {
      Register result = listener_->Load(args.size, args.is_signed, args.is_64bit_target,
                                        base, 0);
      SetRegOrIgnore(args.rt, result);
    }
    // Write back base + offset.
    Register new_base = listener_->AddImm(base, args.offset);
    SetRegOrSp(args.rn, new_base);
  }

  void LoadStorePair(const typename Decoder::LoadStorePairArgs& args) {
    Register base = GetRegOrSp(args.rn);

    // The pre-index form writes the sum back, so compute it. The listener adds
    // the offset of the signed-offset form to both addresses.
    Register addr = base;
    int32_t offset = 0;
    if (args.is_preindex) {
      addr = listener_->AddImm(base, args.offset);
    } else if (!args.is_postindex) {
      offset = args.offset;
    }

    uint8_t scale = (args.size == Decoder::LoadStoreSize::k64bit) ? 8 : 4;

    if (args.is_store) {
      Register data1 = GetRegOrZero(args.rt1);
      Register data2 = GetRegOrZero(args.rt2);
      listener_->StorePair(args.size, addr, offset, data1, data2, scale);
    } else {
      listener_->LoadPair(args.size, addr, offset, args.rt1, args.rt2, scale, args.is_signed);
    }

    // Write back for pre-index and post-index.
    if (args.is_preindex) {
      SetRegOrSp(args.rn, addr);
    } else if (args.is_postindex) {
      Register new_base = listener_->AddImm(base, args.offset);
      SetRegOrSp(args.rn, new_base);
    }
  }

  void LoadStoreReg(const typename Decoder::LoadStoreRegArgs& args) {
    Register base = GetRegOrSp(args.rn);
    Register offset_reg = GetRegOrZero(args.rm);

    // Forward extend_type so the handler can apply
    // the correct 32->64 extension (UXTW vs SXTW vs LSL/SXTX) before
    // shift+add. Previously this collapsed to LSL and corrupted the
    // address whenever the offset W register had nonzero upper half or
    // SXTW was actually requested.
    if (args.is_store) {
      Register data = GetRegOrZero(args.rt);
      listener_->StoreReg(args.size, base, offset_reg, args.extend_type,
                          args.shift_amount, data);
    } else {
      Register result = listener_->LoadReg(args.size, args.is_signed, args.is_64bit_target,
                                           base, offset_reg, args.extend_type,
                                           args.shift_amount);
      SetRegOrIgnore(args.rt, result);
    }
  }

  void Svc(const typename Decoder::SvcArgs& args) {
    listener_->Svc(args.imm);
  }

  // BRK breakpoint (delivers SIGTRAP to the guest).
  void Brk(uint16_t imm) {
    listener_->Brk(imm);
  }

  // Linux EL0 treats HLT as an illegal instruction, not a breakpoint.
  void Hlt(uint16_t /*imm*/) { listener_->Undefined(); }

  void Mrs(const typename Decoder::MrsArgs& args) {
    Register result = listener_->Mrs(args.sysreg);
    SetRegOrIgnore(args.dst, result);
  }

  void Msr(const typename Decoder::MsrArgs& args) {
    Register src = GetRegOrZero(args.src);
    listener_->Msr(args.sysreg, src);
  }

  void LogicalShiftedReg(const typename Decoder::LogicalShiftedRegArgs& args) {
    if constexpr (requires { listener_->MoveRegister(uint8_t{}, uint8_t{}, bool{}); }) {
      if (args.opcode == Decoder::LogicalShiftedRegOpcode::kOrr && args.src1 == 31 &&
          !args.invert && args.shift_type == Decoder::ShiftType::kLsl && args.shift_amount == 0) {
        if (args.dst != 31) {
          listener_->MoveRegister(args.dst, args.src2, args.is_64bit);
        }
        return;
      }
    }
    Register src1 = GetRegOrZero(args.src1);
    Register src2 = GetRegOrZero(args.src2);
    if constexpr (requires {
                    listener_->TestShiftedReg(args.is_64bit, src1, src2, args.shift_type,
                                              args.shift_amount);
                  }) {
      if (args.opcode == Decoder::LogicalShiftedRegOpcode::kAnds && args.dst == 31 &&
          !args.invert) {
        listener_->TestShiftedReg(args.is_64bit, src1, src2, args.shift_type, args.shift_amount);
        return;
      }
    }
    Register result = listener_->LogicalShiftedReg(args.opcode, args.is_64bit, args.invert,
                                                   src1, src2, args.shift_type,
                                                   args.shift_amount);
    SetRegOrIgnore(args.dst, result);
  }

  void AddSubShiftedReg(const typename Decoder::AddSubShiftedRegArgs& args) {
    Register src1 = GetRegOrZero(args.src1);
    Register src2 = GetRegOrZero(args.src2);
    if constexpr (requires { listener_->CompareReg(args.is_64bit, src1, src2); }) {
      if (args.is_sub && args.set_flags && args.dst == 31 && args.shift_amount == 0 &&
          args.shift_type != Decoder::ShiftType::kRor) {
        listener_->CompareReg(args.is_64bit, src1, src2);
        return;
      }
    }
    Register result = listener_->AddSubShiftedReg(args.is_sub, args.set_flags, args.is_64bit,
                                                  src1, src2, args.shift_type,
                                                  args.shift_amount);
    // Unlike the immediate/extended-register forms, the shifted-register form
    // never writes SP: Rd is the ZR form for both flag-setting and plain ops.
    SetRegOrIgnore(args.dst, result);
  }

  void AddSubExtendedReg(const typename Decoder::AddSubExtendedRegArgs& args) {
    Register src1 = GetRegOrSp(args.src1);
    Register src2 = GetRegOrZero(args.src2);
    Register result = listener_->AddSubExtendedReg(args.is_sub, args.set_flags, args.is_64bit,
                                                   src1, src2, args.extend_type,
                                                   args.shift_amount);
    if (args.set_flags) {
      SetRegOrIgnore(args.dst, result);
    } else {
      SetRegOrSp(args.dst, result);
    }
  }

  void ConditionalSelect(const typename Decoder::ConditionalSelectArgs& args) {
    Register src1 = GetRegOrZero(args.src1);
    Register src2 = GetRegOrZero(args.src2);
    Register result = listener_->ConditionalSelect(args.opcode, args.is_64bit,
                                                   src1, src2, args.cond);
    SetRegOrIgnore(args.dst, result);
  }

  void DataProc2Src(const typename Decoder::DataProc2SrcArgs& args) {
    Register src1 = GetRegOrZero(args.src1);
    Register src2 = GetRegOrZero(args.src2);
    Register result = listener_->DataProc2Src(args.opcode, args.is_64bit, src1, src2);
    SetRegOrIgnore(args.dst, result);
  }

  void DataProc3Src(const typename Decoder::DataProc3SrcArgs& args) {
    Register src1 = GetRegOrZero(args.src1);
    Register src2 = GetRegOrZero(args.src2);
    // MUL/SMULL/UMULL are the respective add forms with Ra == ZR.
    if constexpr (requires { listener_->MultiplyNoAccumulator(args.opcode, args.is_64bit,
                                                               src1, src2); }) {
      using Op = typename Decoder::DataProc3SrcOpcode;
      if (args.src3 == 31 &&
          (args.opcode == Op::kMadd ||
           (args.is_64bit && (args.opcode == Op::kSmaddl || args.opcode == Op::kUmaddl)))) {
        Register product = listener_->MultiplyNoAccumulator(args.opcode, args.is_64bit, src1, src2);
        SetRegOrIgnore(args.dst, product);
        return;
      }
    }
    Register src3 = GetRegOrZero(args.src3);
    Register result = listener_->DataProc3Src(args.opcode, args.is_64bit, src1, src2, src3);
    SetRegOrIgnore(args.dst, result);
  }

  void Nop() { listener_->Nop(); }

  // DMB/DSB full barrier (SY/ISH/...): a StoreLoad fence the host must honor.
  void DataMemoryBarrier(bool cpus_only) { listener_->DataMemoryBarrier(cpus_only); }

  // DMB/DSB of stores only (ST/ISHST/...).
  void StoreStoreBarrier() { listener_->StoreStoreBarrier(); }
  void Clrex() { listener_->Clrex(); }

  void Isb() { listener_->Isb(); }

  // IC IVAU, Xt — invalidate the translation cache for the modified code line.
  void IcIvau(uint8_t rt) { listener_->IcIvau(rt); }

  void Undefined() { listener_->Undefined(); }

  // MTE DP-2src: IRG / GMI / SUBP / SUBPS. The listener owns the full
  // SP/XZR semantics + (for SUBPS) NZCV update, because those rules
  // differ between the four opcodes (e.g., IRG dst can be SP, the others
  // cannot). The pass-through here avoids having to expose all four
  // GetReg* / SetReg* variants from this template.
  void MteDataProc(const typename Decoder::MteDataProcArgs& args) {
    listener_->MteDataProc(args);
  }

  // MTE load/store memory tags. The listener owns SP/XZR rules + address
  // arithmetic + writeback because each opcode has slightly different
  // semantics and the SemanticsPlayer would otherwise need to expose four
  // variants (offset / pre / post / no-writeback) for one rare family.
  void MteLoadStore(const typename Decoder::MteLoadStoreArgs& args) {
    listener_->MteLoadStore(args);
  }

  // AdvSIMD complex floating-point (Armv8.3-FCMA): FCADD / FCMLA.
  // The listener owns the per-rot lane shuffling (FCADD's "rotate operand2
  // by ±90°" and FCMLA's four-rot table) since exposing every variant via
  // GetSimd*/SetSimd* would mean four method shapes on this template.
  void AdvSimdFcma(const typename Decoder::FcmaArgs& args) {
    // Do not send overlapping FP8 encodings to half arithmetic. Their
    // earlier decoder and tier behavior stays separate from this change.
    if (args.u && args.size == 1) {
      const unsigned lanes = args.q ? 8u : 4u;
      if (args.opcode == Decoder::FcmaOpcode::kFcadd) {
        return listener_->HalfBinary(
            {args.rd, args.rn, args.rm, lanes, 0, HalfBinaryArgs::kAdd, args.rot * 2u + 1u});
      }
      return listener_->HalfComplex({args.rd, args.rn, args.rm, lanes, args.rot, 0});
    }
    listener_->AdvSimdFcma(args);
  }

  // indexed FCMLA
  // AdvSIMD complex floating-point by element (Armv8.3-FCMA): FCMLA-idx.
  // The listener owns broadcasting a single complex pair from Vm[index]
  // across every output pair; expressing the per-index broadcast through
  // GetSimd*/SetSimd* would require a separate by-element lane shape that
  // no other player path needs.
  void AdvSimdFcmaIdx(const typename Decoder::FcmaIdxArgs& args) {
    if (args.size == 1) {
      return listener_->HalfComplex(
          {args.rd, args.rn, args.rm, args.q ? 8u : 4u, args.rot, args.index + 1u});
    }
    listener_->AdvSimdFcmaIdx(args);
  }

  void Fhm(const typename Decoder::FhmArgs& args) { listener_->Fhm(args); }

  // AdvSIMD BFloat16 three-same-extra (Armv8.6-BF16): BFDOT / BFMMLA.
  // The listener owns BF16-to-FP32 widening and the 2x4 * 4x2 matrix
  // iteration pattern because doing that through GetSimd*/SetSimd* would
  // force two distinct lane-layout templates onto this player.
  void AdvSimdBf16ThreeSame(const typename Decoder::Bf16ThreeSameArgs& args) {
    listener_->AdvSimdBf16ThreeSame(args);
  }

  // hello-dotprod
  // AdvSIMD integer dot product (Armv8.4-DotProd): SDOT / UDOT, vector
  // and by-element forms.  Lane layout (4 bytes packed per 32-bit lane)
  // and the per-form indexed broadcast belong in the listener since
  // expressing them through GetSimd*/SetSimd* would mean per-byte lane
  // accessors that no other player path needs.
  void AdvSimdDotProduct(const typename Decoder::DotProductArgs& args) {
    listener_->AdvSimdDotProduct(args);
  }

  // I8MM matrix multiply-accumulate (SMMLA/UMMLA/USMMLA).
  void AdvSimdMatMul(const typename Decoder::MatMulArgs& args) {
    listener_->AdvSimdMatMul(args);
  }

  void SimdModifiedImm(const typename Decoder::SimdModifiedImmArgs& args) {
    listener_->SimdModifiedImm(args);
  }

  void SimdLoadStoreImm(const typename Decoder::SimdLoadStoreImmArgs& args) {
    Register base = GetRegOrSp(args.rn);
    listener_->SimdLoadStoreImm(args, base);
  }

  // LDR (literal) — SIMD/FP form. The listener computes the address
  // from (insn_addr + offset) and loads `size` bytes into V[rt]
  // (32-bit S / 64-bit D / 128-bit Q), zero-extending the upper bits.
  void SimdLoadLiteral(const typename Decoder::SimdLoadLiteralArgs& args) {
    listener_->SimdLoadLiteral(args);
  }

  void SimdLoadStoreImmPreIndex(const typename Decoder::SimdLoadStoreImmArgs& args) {
    Register base = GetRegOrSp(args.rn);
    Register new_base = listener_->AddImm(base, args.offset);
    listener_->SimdLoadStoreImm(
        {.rt = args.rt, .rn = args.rn, .offset = 0, .size = args.size, .is_store = args.is_store},
        new_base);
    SetRegOrSp(args.rn, new_base);
  }

  void SimdLoadStoreImmPostIndex(const typename Decoder::SimdLoadStoreImmArgs& args) {
    Register base = GetRegOrSp(args.rn);
    listener_->SimdLoadStoreImm(
        {.rt = args.rt, .rn = args.rn, .offset = 0, .size = args.size, .is_store = args.is_store},
        base);
    Register new_base = listener_->AddImm(base, args.offset);
    SetRegOrSp(args.rn, new_base);
  }

  void SimdLoadStorePair(const typename Decoder::SimdLoadStorePairArgs& args) {
    Register base = GetRegOrSp(args.rn);

    // As in LoadStorePair.
    Register addr = base;
    int32_t offset = 0;
    if (args.is_preindex) {
      addr = listener_->AddImm(base, args.offset);
    } else if (!args.is_postindex) {
      offset = args.offset;
    }

    listener_->SimdLoadStorePair(args, addr, offset);

    if (args.is_preindex) {
      SetRegOrSp(args.rn, addr);
    } else if (args.is_postindex) {
      Register new_base = listener_->AddImm(base, args.offset);
      SetRegOrSp(args.rn, new_base);
    }
  }

  void SimdLoadStoreReg(const typename Decoder::SimdLoadStoreRegArgs& args) {
    Register base = GetRegOrSp(args.rn);
    Register offset_reg = GetRegOrZero(args.rm);
    listener_->SimdLoadStoreReg(args, base, offset_reg);
  }

  void FpIntConversion(const typename Decoder::FpIntConvArgs& args) {
    listener_->FpIntConversion(args);
  }

  void FpMovImmediate(uint8_t rd, uint8_t imm8, uint8_t ftype) {
    listener_->FpMovImmediate(rd, imm8, ftype);
  }

  void FpDataProc3(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra,
                   uint8_t ftype, bool o1, bool o0) {
    if (ftype == 0b11) {
      return listener_->HalfFma({rd, rn, rm, ra, 1, HalfFmaArgs::kByLane, o0 != o1, o1});
    }
    listener_->FpDataProc3(rd, rn, rm, ra, ftype, o1, o0);
  }

  void FpCondSelect(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ftype,
                    typename Decoder::Condition cond) {
    listener_->FpCondSelect(rd, rn, rm, ftype, cond);
  }

  void FpFixedPointConversion(const typename Decoder::FpFixedPointArgs& args) {
    listener_->FpFixedPointConversion(args);
  }

  void AdvSimdCopy(const typename Decoder::AdvSimdCopyArgs& args) {
    listener_->AdvSimdCopy(args);
  }

  void AdvSimdThreeSame(const typename Decoder::AdvSimdThreeSameArgs& args) {
    using O = typename Decoder::AdvSimdThreeSameOpcode;
    if (args.is_fp16) {
      const auto op = args.opcode;
      using B = HalfBinaryArgs;
      auto binary = [&](B::Op operation) {
        listener_->HalfBinary({args.rd, args.rn, args.rm, args.q ? 8u : 4u, 0, operation});
      };
      switch (op) {
        case O::kFaddV: return binary(B::kAdd);
        case O::kFsubV: return binary(B::kSub);
        case O::kFmulV: return binary(B::kMul);
        case O::kFmulxV: return binary(B::kMulX);
        case O::kFdivV: return binary(B::kDiv);
        case O::kFabdV: return binary(B::kAbsDiff);
        case O::kFaddpV: return binary(B::kPairAdd);
        default: break;
      }
      if (op == O::kFmlaV || op == O::kFmlsV) {
        return listener_->HalfFma({args.rd, args.rn, args.rm, args.rd,
                                   args.q ? 8u : 4u, HalfFmaArgs::kByLane, op == O::kFmlsV, 0});
      }
      auto minmax = [&](bool is_min, bool pair, bool propagate_nan) {
        listener_->HalfMinMax({args.rd, args.rn, args.rm, static_cast<uint8_t>(args.q ? 8 : 4),
                               is_min, pair ? HalfMinMaxArgs::kPairwise : HalfMinMaxArgs::kElementwise,
                               propagate_nan});
      };
      switch (op) {
        case O::kFmaxV: return minmax(false, false, true);
        case O::kFminV: return minmax(true, false, true);
        case O::kFmaxpV: return minmax(false, true, true);
        case O::kFminpV: return minmax(true, true, true);
        case O::kFmaxnmV: return minmax(false, false, false);
        case O::kFminnmV: return minmax(true, false, false);
        case O::kFmaxnmpV: return minmax(false, true, false);
        case O::kFminnmpV: return minmax(true, true, false);
        default: break;
      }
      auto emit = [&](HalfMaskArgs::Predicate predicate) {
        listener_->HalfCompareMask(
            {args.rd, args.rn, args.rm, static_cast<uint8_t>(args.q ? 8 : 4), predicate, false});
      };
      switch (args.opcode) {
        case O::kFrecpsV:
        case O::kFrsqrtsV:
          return listener_->HalfStep({args.rd, args.rn, args.rm,
                                      static_cast<uint8_t>(args.q ? 8 : 4), op == O::kFrsqrtsV});
        case O::kFcmeqV: return emit(HalfMaskArgs::kEq);
        case O::kFcmgtV: return emit(HalfMaskArgs::kGt);
        case O::kFcmgeV: return emit(HalfMaskArgs::kGe);
        case O::kFacgeV: return emit(HalfMaskArgs::kAbsGe);
        case O::kFacgtV: return emit(HalfMaskArgs::kAbsGt);
        default: break;
      }
    }
    listener_->AdvSimdThreeSame(args);
  }

  void AdvSimdThreeDiff(const typename Decoder::AdvSimdThreeDiffArgs& args) {
    listener_->AdvSimdThreeDiff(args);
  }

  void AdvSimdExtract(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t index, bool q) {
    listener_->AdvSimdExtract(rd, rn, rm, index, q);
  }

  void AdvSimdPermute(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t size,
                      uint8_t opcode, bool q) {
    listener_->AdvSimdPermute(rd, rn, rm, size, opcode, q);
  }

  void AdvSimdTableLookup(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t len,
                          uint8_t op, bool q) {
    listener_->AdvSimdTableLookup(rd, rn, rm, len, op, q);
  }

  void Sha512(typename Decoder::Sha512Op op, uint8_t rd, uint8_t rn,
              uint8_t rm) {
    listener_->Sha512(op, rd, rn, rm);
  }

  // SHA3 (FEAT_SHA3).
  void Eor3(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    listener_->Eor3(rd, rn, rm, ra);
  }
  void Bcax(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    listener_->Bcax(rd, rn, rm, ra);
  }
  void Rax1(uint8_t rd, uint8_t rn, uint8_t rm) {
    listener_->Rax1(rd, rn, rm);
  }
  void Xar(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t imm6) {
    listener_->Xar(rd, rn, rm, imm6);
  }

  // SM4 (FEAT_SM4).
  void Sm4e(uint8_t rd, uint8_t rn) {
    listener_->Sm4e(rd, rn);
  }
  void Sm4ekey(uint8_t rd, uint8_t rn, uint8_t rm) {
    listener_->Sm4ekey(rd, rn, rm);
  }

  // SM3 (FEAT_SM3).
  void Sm3ss1(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra) {
    listener_->Sm3ss1(rd, rn, rm, ra);
  }
  void Sm3tt(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t imm2, uint8_t op) {
    listener_->Sm3tt(rd, rn, rm, imm2, op);
  }
  void Sm3partw1(uint8_t rd, uint8_t rn, uint8_t rm) {
    listener_->Sm3partw1(rd, rn, rm);
  }
  void Sm3partw2(uint8_t rd, uint8_t rn, uint8_t rm) {
    listener_->Sm3partw2(rd, rn, rm);
  }

  void CryptoAes(uint8_t rd, uint8_t rn, uint8_t opcode) {
    listener_->CryptoAes(rd, rn, opcode);
  }

  void CryptoSha3Reg(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t opcode) {
    listener_->CryptoSha3Reg(rd, rn, rm, opcode);
  }
  void CryptoSha2Reg(uint8_t rd, uint8_t rn, uint8_t opcode) {
    listener_->CryptoSha2Reg(rd, rn, opcode);
  }

  void AdvSimdMultiStruct(uint8_t rt, uint8_t rn, uint8_t num_regs, uint8_t size,
                          bool q, bool is_store, bool postindex, uint8_t rm,
                          bool is_interleaved) {
    listener_->AdvSimdMultiStruct(rt, rn, num_regs, size, q, is_store, postindex, rm,
                                  is_interleaved);
  }

  void AdvSimdSingleStruct(const typename Decoder::AdvSimdSingleStructArgs& args) {
    listener_->AdvSimdSingleStruct(args);
  }

  void Rmif(uint8_t rn, uint8_t shift, uint8_t mask) {
    if (mask != 0) {
      listener_->Rmif(GetRegOrZero(rn), shift, mask);
    }
  }

  void AddSubWithCarry(uint8_t rd, uint8_t rn, uint8_t rm, bool is_64bit, bool is_sub, bool set_flags) {
    Register src1 = GetRegOrZero(rn);
    Register src2 = GetRegOrZero(rm);
    Register result = listener_->AddSubWithCarry(src1, src2, is_64bit, is_sub, set_flags);
    SetRegOrIgnore(rd, result);
  }

  void DataProc1Src(uint8_t rd, uint8_t rn, uint8_t opcode2, bool is_64bit) {
    Register src = GetRegOrZero(rn);
    Register result = listener_->DataProc1Src(src, opcode2, is_64bit);
    SetRegOrIgnore(rd, result);
  }

  void Extr(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t lsb, bool is_64bit) {
    Register src_n = GetRegOrZero(rn);
    Register src_m = GetRegOrZero(rm);
    Register result = listener_->Extr(src_n, src_m, lsb, is_64bit);
    SetRegOrIgnore(rd, result);
  }

  void ConditionalCompare(const typename Decoder::ConditionalCompareArgs& args) {
    Register rn = GetRegOrZero(args.rn);
    Register rm = args.is_imm ? listener_->GetImm(args.rm_or_imm) : GetRegOrZero(args.rm_or_imm);
    listener_->ConditionalCompare(args.is_neg, args.is_64bit, rn, rm, args.cond, args.nzcv);
  }

  void LoadStoreExclusive(const typename Decoder::LoadStoreExclusiveArgs& args) {
    Register base = GetRegOrSp(args.rn);
    if (args.offset != 0) {
      base = listener_->AddImm(base, args.offset);
    }
    listener_->LoadStoreExclusive(args, base);
  }

  void FpDataProc1(const typename Decoder::FpDataProc1Args& args) {
    if (args.ftype == 0b11 && args.opcode == 0b000011) {
      return listener_->HalfSqrt(args.rd, args.rn, 1);
    }
    listener_->FpDataProc1(args);
  }

  void FpDataProc2(const typename Decoder::FpDataProc2Args& args) {
    if (args.ftype == 0b11 && args.opcode >= 4 && args.opcode <= 7) {
      return listener_->HalfMinMax({args.rd, args.rn, args.rm, 1, (args.opcode & 1u) != 0,
                                    HalfMinMaxArgs::kElementwise, args.opcode < 6});
    }
    if (args.ftype == 0b11 && (args.opcode < 4 || args.opcode == 8)) {
      // Opcodes 0..3 are FMUL, FDIV, FADD and FSUB in that order.
      const auto op = args.opcode == 8 ? HalfBinaryArgs::kNegMul
                                       : static_cast<HalfBinaryArgs::Op>(args.opcode);
      return listener_->HalfBinary({args.rd, args.rn, args.rm, 1, 0, op});
    }
    listener_->FpDataProc2(args);
  }

  void FpCompare(const typename Decoder::FpCompareArgs& args) {
    listener_->FpCompare(args);
  }

  void FpConditionalCompare(const typename Decoder::FpConditionalCompareArgs& args) {
    listener_->FpConditionalCompare(args);
  }

  void AdvSimdTwoRegMisc(const typename Decoder::AdvSimdTwoRegMiscArgs& args) {
    using O = typename Decoder::AdvSimdTwoRegMiscOpcode;
    if (args.is_fp16 && args.opcode == O::kFsqrtV) {
      return listener_->HalfSqrt(args.rd, args.rn, args.q ? 8 : 4);
    }
    if (args.is_fp16 && (args.opcode == O::kFmaxnmv || args.opcode == O::kFminnmv)) {
      return listener_->HalfMinMax(
          {args.rd, args.rn, args.rn, static_cast<uint8_t>(args.q ? 8 : 4),
           args.opcode == O::kFminnmv, HalfMinMaxArgs::kReduce, false});
    }
    if (args.is_fp16) {
      auto emit = [&](HalfMaskArgs::Predicate predicate) {
        listener_->HalfCompareMask(
            {args.rd, args.rn, args.rn, static_cast<uint8_t>(args.q ? 8 : 4), predicate, true});
      };
      switch (args.opcode) {
        case O::kCmeqZero: return emit(HalfMaskArgs::kEq);
        case O::kCmgtZero: return emit(HalfMaskArgs::kGt);
        case O::kCmgeZero: return emit(HalfMaskArgs::kGe);
        case O::kCmleZero: return emit(HalfMaskArgs::kLe);
        case O::kCmltZero: return emit(HalfMaskArgs::kLt);
        default: break;
      }
    }
    if (args.opcode == O::kFcvtxn) {
      return listener_->Fcvtxn(args.rd, args.rn, /*scalar=*/false, args.q);
    }
    listener_->AdvSimdTwoRegMisc(args);
  }

  void AdvSimdScalarTwoRegMisc(const typename Decoder::AdvSimdScalarTwoRegMiscArgs& args) {
    if (args.is_fp16) {
      using O = typename Decoder::AdvSimdScalarTwoRegMiscOpcode;
      auto emit = [&](HalfMaskArgs::Predicate predicate) {
        listener_->HalfCompareMask(
            {args.rd, args.rn, args.rn, 1, predicate, true});
      };
      switch (args.opcode) {
        case O::kFcmeqZero: return emit(HalfMaskArgs::kEq);
        case O::kFcmgtZero: return emit(HalfMaskArgs::kGt);
        case O::kFcmgeZero: return emit(HalfMaskArgs::kGe);
        case O::kFcmleZero: return emit(HalfMaskArgs::kLe);
        case O::kFcmltZero: return emit(HalfMaskArgs::kLt);
        default: break;
      }
    }
    if (args.opcode == Decoder::AdvSimdScalarTwoRegMiscOpcode::kFcvtxn) {
      return listener_->Fcvtxn(args.rd, args.rn, /*scalar=*/true, /*high=*/false);
    }
    listener_->AdvSimdScalarTwoRegMisc(args);
  }

  void AdvSimdScalarThreeSame(const typename Decoder::AdvSimdScalarThreeSameArgs& args) {
    if (args.is_fp16) {
      using O = typename Decoder::AdvSimdScalarThreeSameOpcode;
      auto emit = [&](HalfMaskArgs::Predicate predicate) {
        listener_->HalfCompareMask(
            {args.rd, args.rn, args.rm, 1, predicate, false});
      };
      switch (args.opcode) {
        case O::kFabd:
          return listener_->HalfBinary({args.rd, args.rn, args.rm, 1, 0, HalfBinaryArgs::kAbsDiff});
        case O::kFmulx:
          return listener_->HalfBinary({args.rd, args.rn, args.rm, 1, 0, HalfBinaryArgs::kMulX});
        case O::kFrecps:
        case O::kFrsqrts:
          return listener_->HalfStep({args.rd, args.rn, args.rm, 1, args.opcode == O::kFrsqrts});
        case O::kFcmeq: return emit(HalfMaskArgs::kEq);
        case O::kFcmgt: return emit(HalfMaskArgs::kGt);
        case O::kFcmge: return emit(HalfMaskArgs::kGe);
        case O::kFacge: return emit(HalfMaskArgs::kAbsGe);
        case O::kFacgt: return emit(HalfMaskArgs::kAbsGt);
        default: break;
      }
    }
    listener_->AdvSimdScalarThreeSame(args);
  }

  void AdvSimdScalarPairwise(const typename Decoder::AdvSimdScalarPairwiseArgs& args) {
    using O = typename Decoder::AdvSimdScalarPairwiseOpcode;
    const bool propagate = args.opcode == O::kFmaxpScalar || args.opcode == O::kFminpScalar;
    if (args.is_fp16 && (propagate || args.opcode == O::kFmaxnmpScalar ||
                         args.opcode == O::kFminnmpScalar)) {
      return listener_->HalfMinMax({args.rd, args.rn, args.rn, 2,
                                    args.opcode == O::kFminpScalar || args.opcode == O::kFminnmpScalar,
                                    HalfMinMaxArgs::kReduce, propagate});
    }
    if (args.is_fp16 && args.opcode == O::kFaddpScalar) {
      return listener_->HalfBinary({args.rd, args.rn, args.rn, 1, 0, HalfBinaryArgs::kPairAdd});
    }
    listener_->AdvSimdScalarPairwise(args);
  }

  void AdvSimdShiftByImm(const typename Decoder::AdvSimdShiftImmArgs& args) {
    if (args.scalar && (args.immh == 2 || args.immh == 3)) {
      using Op = typename Decoder::AdvSimdShiftImmOpcode;
      const bool to_integer = args.opcode == Op::kFcvtzsFixed || args.opcode == Op::kFcvtzuFixed;
      if (to_integer || args.opcode == Op::kScvtfFixed || args.opcode == Op::kUcvtfFixed) {
        const auto fbits = static_cast<uint8_t>(32 - ((args.immh << 3) | args.immb));
        return listener_->HalfFixed({args.rd, args.rn, fbits, args.u, to_integer});
      }
    }
    listener_->AdvSimdShiftByImm(args);
  }

  void AdvSimdVecXIndexedElement(const typename Decoder::AdvSimdVecXIdxArgs& args) {
    using O = typename Decoder::AdvSimdVecXIdxOpcode;
    if (args.size == 0 && (args.opcode == O::kFmul || args.opcode == O::kFmulx)) {
      return listener_->HalfBinary({args.rd, args.rn, args.rm, args.q ? 8u : 4u, args.index + 1u,
                                    args.opcode == O::kFmul ? HalfBinaryArgs::kMul : HalfBinaryArgs::kMulX});
    }
    if (args.size == 0 && (args.opcode == O::kFmla || args.opcode == O::kFmls)) {
      return listener_->HalfFma({args.rd, args.rn, args.rm, args.rd,
                                 args.q ? 8u : 4u, args.index, args.opcode == O::kFmls, 0});
    }
    listener_->AdvSimdVecXIndexedElement(args);
  }

  void AdvSimdScalarXIndexedElement(const typename Decoder::AdvSimdScalarXIdxArgs& args) {
    using O = typename Decoder::AdvSimdScalarXIdxOpcode;
    if (args.size == 0 && (args.opcode == O::kFmul || args.opcode == O::kFmulx)) {
      return listener_->HalfBinary({args.rd, args.rn, args.rm, 1, args.index + 1u,
                                    args.opcode == O::kFmul ? HalfBinaryArgs::kMul : HalfBinaryArgs::kMulX});
    }
    if (args.size == 0 && (args.opcode == O::kFmla || args.opcode == O::kFmls)) {
      return listener_->HalfFma({args.rd, args.rn, args.rm, args.rd,
                                 1, args.index, args.opcode == O::kFmls, 0});
    }
    listener_->AdvSimdScalarXIndexedElement(args);
  }

 private:
  // ARM64: register 31 as zero register.
  Register GetRegOrZero(uint8_t reg) {
    return reg == 31 ? listener_->GetImm(0) : listener_->GetReg(reg);
  }

  // ARM64: register 31 as stack pointer.
  Register GetRegOrSp(uint8_t reg) {
    return reg == 31 ? listener_->GetSp() : listener_->GetReg(reg);
  }

  // ARM64: register 31 as zero register (writes to reg 31 are discarded).
  void SetRegOrIgnore(uint8_t reg, Register value) {
    if (reg != 31) {
      listener_->SetReg(reg, value);
    }
  }

  // ARM64: register 31 as stack pointer.
  void SetRegOrSp(uint8_t reg, Register value) {
    if (reg == 31) {
      listener_->SetSp(value);
    } else {
      listener_->SetReg(reg, value);
    }
  }

  SemanticsListener* listener_;
};

}  // namespace berberis

#endif  // BERBERIS_DECODER_ARM64_SEMANTICS_PLAYER_H_
