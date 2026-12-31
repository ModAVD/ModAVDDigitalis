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

// Textual fragment of class LiteTranslator; included by lite_translator.h
// inside the class body. Not a standalone header -- no include guards on
// purpose (no #ifndef / #include / namespace). See lite_translator.h.
//
// Family: SIMD scalar two-register-misc.
// Methods:
//   AdvSimdScalarTwoRegMisc

  // Shift and round at source width before checking the destination range.
  void EmitScalarSaturatingNarrow(uint8_t rd,
                                  uint8_t rn,
                                  int src_bits,
                                  bool signed_src,
                                  bool signed_dst,
                                  int8_t shift,
                                  bool round) {
    // A value no wider than the destination needs no sign extension
    // when read as the double-width source of a following narrow.
    const unsigned bytes = src_bits / 16;
    const auto qc = PrepareScalarQc(rn, bytes);
    Register value = qc.value;
    Register limit = AllocTempReg();
    Register bound = AllocTempReg();
    SimdRegister dst = AllocTempSimdReg();
    if (!success()) return;
    const int32_t off = VRegOffset(rn);
    if (qc.reuse_value) {
      as_.Movl(value, value);
    } else if (src_bits == 64) {
      as_.Movq(value, {.base = Assembler::rbp, .disp = off});
    } else if (src_bits == 32) {
      if (signed_src) as_.Movsxlq(value, {.base = Assembler::rbp, .disp = off});
      else as_.Movl(value, {.base = Assembler::rbp, .disp = off});
    } else {
      if (signed_src) as_.Movsxwq(value, {.base = Assembler::rbp, .disp = off});
      else as_.Movzxwq(value, {.base = Assembler::rbp, .disp = off});
    }
    if (shift) {
      // Shift first, then add the last bit shifted out. This also preserves
      // the carry from rounding INT64_MAX or UINT64_MAX at shift 32.
      if (round) as_.Xorl(bound, bound);
      if (signed_src) as_.Sarq(value, shift);
      else as_.Shrq(value, shift);
      if (round) as_.Adcq(value, bound);
    }

    const int8_t bits = src_bits / 2;
    const int32_t high = static_cast<int32_t>((uint64_t{1} << (bits - signed_dst)) - 1);
    // At the full signed shift the minimum is representable. Only the
    // carry from rounding can make the positive end exceed INT_MAX.
    Condition saturated;
    if (signed_dst && shift == bits) {
      as_.Movl(limit, high);
      as_.Cmpq(value, high);
      saturated = Condition::kGreater;
    } else {
      if (signed_src) {
        as_.Movq(limit, value);
        as_.Sarq(limit, int8_t{63});
        as_.Xorl(limit, high);
      } else {
        as_.Movl(limit, high);
      }
      // Bias a signed destination to [0, 2^bits). For H/S sources
      // compare in a dword. A D source needs all 64 bits.
      if (bits < 32) {
        if (signed_dst) as_.Leal(bound, {.base = value, .disp = 1 << (bits - 1)});
        as_.Cmpl(signed_dst ? bound : value, (1 << bits) - 1);
        saturated = Condition::kAbove;
      } else {
        as_.Movq(bound, value);
        if (signed_dst) as_.Subq(bound, INT32_MIN);
        as_.Shrq(bound, bits);
        saturated = Condition::kNotZero;
      }
    }
    as_.Cmovl(saturated, value, limit);
    if (bits == 8) as_.Movzxbl(value, value);
    if (bits == 16) as_.Movzxwl(value, value);
    as_.Movd(dst, value);
    StoreVReg(rd, dst);
    CommitScalarQc(qc, saturated, rd, bytes);
  }

  //
  // AdvSimd scalar two-register-misc JIT dispatch.
  //
  // Covers the AdvSimd-class single-lane FP/integer conversions whose
  // destination is a vector register's bottom S/D lane with the upper
  // 96/64 bits zeroed:
  //
  //   SCVTF Sd, Sn / SCVTF Dd, Dn        signed   int → FP   (size&1: 0=S, 1=D)
  //   UCVTF Sd, Sn / UCVTF Dd, Dn        unsigned int → FP
  //   FCVTZS Sd, Sn / FCVTZS Dd, Dn      FP → signed   int, round toward zero
  //   FCVTZU Sd, Sn / FCVTZU Dd, Dn      FP → unsigned int, round toward zero
  //   FCVTAS Sd, Sn / FCVTAS Dd, Dn      FP → signed   int, round-to-nearest ties-away
  //   FCVTAU Sd, Sn / FCVTAU Dd, Dn      FP → unsigned int, round-to-nearest ties-away
  //   SQABS  Bd/Hd/Sd/Dd, Bn/Hn/Sn/Dn    signed saturating absolute value
  //   SQNEG  Bd/Hd/Sd/Dd, Bn/Hn/Sn/Dn    signed saturating negate
  //   SQXTN  Bd, Hn / Hd, Sn / Sd, Dn    signed saturating extract narrow
  //
  // FCVTAS and FCVTAU share the exact rounding helper with GPR conversions.
  // The remaining single-lane conversions mirror kFcvtzsV, kFcvtzuV,
  // kScvtfV and kUcvtfV. The differences are
  // that we work on the bottom lane directly (Movsd/Movss) and explicitly
  // zero Vd above the lane before writing the single-precision/double
  // result.  SQABS /
  // SQNEG share a GP-register lowering: sign-extend the source, NEG into
  // a paired temp; SQABS picks abs(x) via CMOVS, SQNEG unconditionally
  // uses the negated value; then CMP+CMOVZ saturates INT_MIN → INT_MAX
  // (the single saturating input case for both ops). SQXTN, SQXTUN and
  // UQXTN use the same clamp as the scalar narrowing shifts.
  void AdvSimdScalarTwoRegMisc(const Decoder::AdvSimdScalarTwoRegMiscArgs& args) {
    using Opcode = Decoder::AdvSimdScalarTwoRegMiscOpcode;

    const int32_t vn_off = VRegOffset(args.rn);
    const int32_t vd_off = VRegOffset(args.rd);

    switch (args.opcode) {
      case Opcode::kScvtf:
      case Opcode::kUcvtf: {
        // SCVTF / UCVTF: integer → FP, written to bottom S/D lane of Vd.
        const bool is_unsigned = (args.opcode == Opcode::kUcvtf);
        const bool is_double = ((args.size & 1) != 0);
        SimdRegister xmm = AllocTempSimdReg();
        SimdRegister xzero = AllocTempSimdReg();
        Register tmp = AllocTempReg();
        if (xmm == no_simd_register || xzero == no_simd_register ||
            tmp == no_register) {
          success_ = false; return;
        }
        as_.Pxor(xmm, xmm);  // clear xmm so legacy CVTSI2{SS,SD} writes a clean lane.
        if (is_double) {
          // 64-bit integer source.
          as_.Movq(tmp, {.base = Assembler::rbp, .disp = vn_off});
          if (!is_unsigned) {
            // SCVTF Dd, Dn: signed int64 → FP64.
            as_.Cvtsi2sdq(xmm, tmp);
          } else {
            // UCVTF Dd, Dn: u64 → FP64.  Halve-OR-LSB round-to-odd trick
            // for inputs with bit63 set (mirrors the scalar UCVTF Xd Dn
            // and vector UCVTF V .2D lowerings).
            Register low_bit = AllocTempReg();
            if (low_bit == no_register) { success_ = false; return; }
            Assembler::Label* neg_path = as_.MakeLabel();
            Assembler::Label* done = as_.MakeLabel();
            as_.Testq(tmp, tmp);
            as_.Jcc(Assembler::Condition::kNegative, *neg_path);
            as_.Cvtsi2sdq(xmm, tmp);
            as_.Jmp(*done);
            as_.Bind(neg_path);
            as_.Movq(low_bit, tmp);
            as_.Andq(low_bit, int32_t{1});
            as_.Shrq(tmp, int8_t{1});
            as_.Orq(tmp, low_bit);
            as_.Cvtsi2sdq(xmm, tmp);
            as_.Addsd(xmm, xmm);
            as_.Bind(done);
          }
        } else {
          // 32-bit integer source.
          if (!is_unsigned) {
            // SCVTF Sd, Sn: signed int32 → FP32.  Movl zero-extends, then
            // Cvtsi2ssl reads the 32-bit subreg as int32.
            as_.Movl(tmp, {.base = Assembler::rbp, .disp = vn_off});
            as_.Cvtsi2ssl(xmm, tmp);
          } else {
            // UCVTF Sd, Sn: u32 → FP32.  Zero-extend via Movl and convert as
            // signed int64 (value ≤ UINT32_MAX < INT64_MAX, no overflow).
            as_.Movl(tmp, {.base = Assembler::rbp, .disp = vn_off});
            as_.Cvtsi2ssq(xmm, tmp);
          }
        }
        // Zero Vd above the result lane, then write the scalar lane.
        as_.Pxor(xzero, xzero);
        as_.Movdqu({.base = Assembler::rbp, .disp = vd_off}, xzero);
        if (is_double) {
          as_.Movsd({.base = Assembler::rbp, .disp = vd_off}, xmm);
        } else {
          as_.Movss({.base = Assembler::rbp, .disp = vd_off}, xmm);
        }
        return;
      }

      case Opcode::kFcvtzs: {
        // FCVTZS Sd, Sn / FCVTZS Dd, Dn: FP → signed int, round toward zero.
        // Per-lane mirror of the kFcvtzsV vector path with single-lane store
        // (lane 0 of Vd, upper bytes zeroed).
        //
        // ARM saturation rules:
        //   NaN              -> 0
        //   positive overflow -> INT_MAX
        //   negative overflow -> INT_MIN (matches x86 cvtt indefinite)
        //   in-range          -> trunc toward zero
        const bool is_double = ((args.size & 1) != 0);
        SimdRegister xmm = AllocTempSimdReg();
        SimdRegister xzero = AllocTempSimdReg();
        Register tmp = AllocTempReg();
        Register sign_tmp = AllocTempReg();
        if (xmm == no_simd_register || xzero == no_simd_register ||
            tmp == no_register || sign_tmp == no_register) {
          success_ = false; return;
        }
        if (is_double) {
          as_.Movsd(xmm, {.base = Assembler::rbp, .disp = vn_off});
          as_.Cvttsd2siq(tmp, xmm);
        } else {
          as_.Movss(xmm, {.base = Assembler::rbp, .disp = vn_off});
          as_.Cvttss2sil(tmp, xmm);
        }
        Assembler::Label* nan_path = as_.MakeLabel();
        Assembler::Label* done = as_.MakeLabel();
        if (is_double) as_.Ucomisd(xmm, xmm);
        else as_.Ucomiss(xmm, xmm);
        as_.Jcc(Assembler::Condition::kParityEven, *nan_path);
        if (is_double) {
          as_.Movq(sign_tmp, xmm);
          as_.Testq(sign_tmp, sign_tmp);
        } else {
          as_.Movd(sign_tmp, xmm);
          as_.Testl(sign_tmp, sign_tmp);
        }
        as_.Jcc(Assembler::Condition::kNegative, *done);
        if (is_double) as_.Testq(tmp, tmp);
        else as_.Testl(tmp, tmp);
        as_.Jcc(Assembler::Condition::kPositiveOrZero, *done);
        if (is_double) as_.Movq(tmp, static_cast<int64_t>(INT64_MAX));
        else as_.Movl(tmp, int32_t{INT32_MAX});
        as_.Jmp(*done);
        as_.Bind(nan_path);
        if (is_double) as_.Xorq(tmp, tmp);
        else as_.Xorl(tmp, tmp);
        as_.Bind(done);
        // Zero Vd above the result lane, then write.
        as_.Pxor(xzero, xzero);
        as_.Movdqu({.base = Assembler::rbp, .disp = vd_off}, xzero);
        if (is_double) {
          as_.Movq({.base = Assembler::rbp, .disp = vd_off}, tmp);
        } else {
          as_.Movl({.base = Assembler::rbp, .disp = vd_off}, tmp);
        }
        return;
      }

      case Opcode::kFcvtzu: {
        // FCVTZU Sd, Sn / FCVTZU Dd, Dn: FP → unsigned int, round toward zero.
        // ARM saturation rules:
        //   NaN              -> 0
        //   FP < 0 (incl -0) -> 0
        //   FP > UMAX        -> UMAX
        //   in-range         -> trunc(FP) as unsigned
        //
        // FP32 → u32 path: cvtt-Q gives int64; valid u32 outputs have upper
        // 32 bits zero, so an upper-32 test classifies overflow.  FP64 → u64
        // path: cvtt-Q covers [0, 2^63); for [2^63, 2^64) use the
        // "subtract 2^63, cvtt, OR bit63" trick; FP ≥ 2^64 saturates to
        // UINT64_MAX.
        const bool is_double = ((args.size & 1) != 0);
        SimdRegister xmm = AllocTempSimdReg();
        SimdRegister xzero = AllocTempSimdReg();
        Register tmp = AllocTempReg();
        Register sign_tmp = AllocTempReg();
        if (xmm == no_simd_register || xzero == no_simd_register ||
            tmp == no_register || sign_tmp == no_register) {
          success_ = false; return;
        }
        if (is_double) {
          // FP64 → u64.
          SimdRegister bound_xmm = AllocTempSimdReg();
          SimdRegister bound2_xmm = AllocTempSimdReg();
          if (!success()) { return; }
          as_.Movsd(xmm, {.base = Assembler::rbp, .disp = vn_off});
          // 2^63, 2^64 constants in FP64.
          as_.Movq(tmp, int64_t{0x43E0000000000000LL});
          as_.Movq(bound_xmm, tmp);
          as_.Movq(tmp, int64_t{0x43F0000000000000LL});
          as_.Movq(bound2_xmm, tmp);

          Assembler::Label* zero_path = as_.MakeLabel();
          Assembler::Label* direct_path = as_.MakeLabel();
          Assembler::Label* sat_max = as_.MakeLabel();
          Assembler::Label* done = as_.MakeLabel();
          // NaN → 0.
          as_.Ucomisd(xmm, xmm);
          as_.Jcc(Assembler::Condition::kParityEven, *zero_path);
          // FP < 0 → 0 (sign bit set; -0.0 falls through to direct_path
          // where cvtt(-0.0)=0 is also correct).
          as_.Movq(sign_tmp, xmm);
          as_.Testq(sign_tmp, sign_tmp);
          as_.Jcc(Assembler::Condition::kNegative, *zero_path);
          // FP < 2^63 → direct cvttsd2siq is exact.
          as_.Ucomisd(xmm, bound_xmm);
          as_.Jcc(Assembler::Condition::kBelow, *direct_path);
          // FP ≥ 2^64 → saturate to UINT64_MAX.
          as_.Ucomisd(xmm, bound2_xmm);
          as_.Jcc(Assembler::Condition::kAboveEqual, *sat_max);
          // [2^63, 2^64): subtract 2^63, cvtt, OR bit63.
          as_.Subsd(xmm, bound_xmm);
          as_.Cvttsd2siq(tmp, xmm);
          as_.Btsq(tmp, int8_t{63});
          as_.Jmp(*done);
          as_.Bind(sat_max);
          as_.Movq(tmp, static_cast<int64_t>(-1));
          as_.Jmp(*done);
          as_.Bind(direct_path);
          as_.Cvttsd2siq(tmp, xmm);
          as_.Jmp(*done);
          as_.Bind(zero_path);
          as_.Xorq(tmp, tmp);
          as_.Bind(done);
        } else {
          // FP32 → u32 via cvtt-Q (int64), classify by upper-32 zero-ness.
          as_.Movss(xmm, {.base = Assembler::rbp, .disp = vn_off});
          Assembler::Label* zero_path = as_.MakeLabel();
          Assembler::Label* done = as_.MakeLabel();
          as_.Ucomiss(xmm, xmm);
          as_.Jcc(Assembler::Condition::kParityEven, *zero_path);
          // FP sign-bit check via raw bits.  -0.0 falls through; cvtt(-0.0)=0.
          as_.Movd(sign_tmp, xmm);
          as_.Testl(sign_tmp, sign_tmp);
          as_.Jcc(Assembler::Condition::kNegative, *zero_path);
          // cvtt-Q to int64; valid u32 outputs have upper-32 = 0.
          as_.Cvttss2siq(tmp, xmm);
          // sign_tmp = upper-32 of tmp; nonzero ⇒ overflow.
          as_.Movq(sign_tmp, tmp);
          as_.Shrq(sign_tmp, int8_t{32});
          as_.Testl(sign_tmp, sign_tmp);
          Assembler::Label* sat_max = as_.MakeLabel();
          as_.Jcc(Assembler::Condition::kNotZero, *sat_max);
          // tmp's bottom 32 bits already correct; truncate via Movl into
          // tmp (auto-zero-extends to 64).
          as_.Movl(tmp, tmp);
          as_.Jmp(*done);
          as_.Bind(sat_max);
          as_.Movl(tmp, int32_t{-1});  // 0xFFFFFFFF
          as_.Jmp(*done);
          as_.Bind(zero_path);
          as_.Xorl(tmp, tmp);
          as_.Bind(done);
        }
        as_.Pxor(xzero, xzero);
        as_.Movdqu({.base = Assembler::rbp, .disp = vd_off}, xzero);
        if (is_double) {
          as_.Movq({.base = Assembler::rbp, .disp = vd_off}, tmp);
        } else {
          as_.Movl({.base = Assembler::rbp, .disp = vd_off}, tmp);
        }
        return;
      }

      case Opcode::kFcvtas:
      case Opcode::kFcvtau: {
        const bool is_double = args.size == 1;
        const int32_t vd_off = VRegOffset(args.rd);
        const bool is_unsigned = args.opcode == Opcode::kFcvtau;
        Register result =
            EmitFcvtAway(args.rn, is_double, /*wide=*/is_double, is_unsigned, [&](Register value) {
              CallFpHelper(RunSimdFcvtAway, PackSimdFcvtAwayArgs(args), CaptureCallerSavedRegs());
              as_.Movq(value, {.base = as_.rbp, .disp = vd_off});
            });
        SimdRegister xmm = AllocTempSimdReg();
        if (!success()) return;
        // The upper half of a 32-bit result is zero.
        as_.Movq(xmm, result);
        StoreVReg(args.rd, xmm);
        return;
      }

      case Opcode::kSqabs:
      case Opcode::kSqneg: {
        // SQABS / SQNEG scalar: saturating signed absolute value / negate.
        // size: 00=B (8-bit), 01=H (16-bit), 10=S (32-bit), 11=D (64-bit).
        // Per-lane semantics (both share the saturation step):
        //   if src == INT_MIN_for_width -> INT_MAX_for_width (saturation)
        //   else if SQNEG               -> -src
        //   else (SQABS)                -> |src|
        // Result is written to lane 0 of Vd, upper bytes zeroed.  See
        // Interpreter::AdvSimdScalarTwoRegMisc::{kSqabs,kSqneg} for the
        // reference semantics (matched by the host exec tests below).
        //
        // Strategy: sign-extend src to int64, compute negated = -src in a
        // sibling temp.  SQABS picks abs(x) via CMOVS on the sign of src;
        // SQNEG unconditionally takes negated.  Then CMPQ src,INT_MIN_w +
        // CMOVZ saturates the single saturating input case to INT_MAX_w.
        // The intermediate result fits in int64 even for D-width because
        // |INT64_MIN| (and -INT64_MIN) both overflow to INT64_MIN (i.e.
        // stays in the "saturate" bucket selected by the CMP).
        const bool is_neg = (args.opcode == Opcode::kSqneg);
        const uint8_t sz = static_cast<uint8_t>(args.size & 0x3);
        int64_t int_min;
        int64_t int_max;
        switch (sz) {
          case 0: int_min = INT8_MIN;  int_max = INT8_MAX;  break;
          case 1: int_min = INT16_MIN; int_max = INT16_MAX; break;
          case 2: int_min = INT32_MIN; int_max = INT32_MAX; break;
          default:
            // sz == 3 (D-width).
            int_min = INT64_MIN; int_max = INT64_MAX; break;
        }
        Register src = AllocTempReg();
        Register negated = AllocTempReg();
        Register result = AllocTempReg();
        Register int_min_reg = AllocTempReg();
        Register int_max_reg = AllocTempReg();
        SimdRegister xzero = AllocTempSimdReg();
        if (src == no_register || negated == no_register ||
            result == no_register || int_min_reg == no_register ||
            int_max_reg == no_register || xzero == no_simd_register) {
          success_ = false; return;
        }
        // Load src, sign-extended to 64-bit.
        switch (sz) {
          case 0:
            as_.Movsxbq(src, {.base = Assembler::rbp, .disp = vn_off});
            break;
          case 1:
            as_.Movsxwq(src, {.base = Assembler::rbp, .disp = vn_off});
            break;
          case 2:
            as_.Movsxlq(src, {.base = Assembler::rbp, .disp = vn_off});
            break;
          default:
            as_.Movq(src, {.base = Assembler::rbp, .disp = vn_off});
            break;
        }
        // negated = -src.  Negq clobbers EFLAGS.
        as_.Movq(negated, src);
        as_.Negq(negated);
        if (is_neg) {
          // SQNEG: always take the negated value.
          as_.Movq(result, negated);
        } else {
          // SQABS: result starts as src; if src < 0, result = -src.  Testq
          // sets SF from src's sign bit.
          as_.Movq(result, src);
          as_.Testq(src, src);
          as_.Cmovq(Assembler::Condition::kNegative, result, negated);
        }
        // Saturation: if src == INT_MIN_for_width, result = INT_MAX_for_width.
        as_.Movq(int_min_reg, int_min);
        as_.Cmpq(src, int_min_reg);
        as_.Movq(int_max_reg, int_max);  // Movq imm does not touch EFLAGS.
        as_.Cmovq(Assembler::Condition::kZero, result, int_max_reg);
        // Reuse the original equality flags, preserved by MOV and CMOV.
        auto* exact = as_.MakeLabel();
        as_.Jcc(Assembler::Condition::kNotZero, *exact);
        SetFpsrQc();
        as_.Bind(exact);
        // Zero Vd, then store result at lane 0 at the right width.
        as_.Pxor(xzero, xzero);
        as_.Movdqu({.base = Assembler::rbp, .disp = vd_off}, xzero);
        switch (sz) {
          case 0:
            as_.Movb({.base = Assembler::rbp, .disp = vd_off}, result);
            break;
          case 1:
            as_.Movw({.base = Assembler::rbp, .disp = vd_off}, result);
            break;
          case 2:
            as_.Movl({.base = Assembler::rbp, .disp = vd_off}, result);
            break;
          default:
            as_.Movq({.base = Assembler::rbp, .disp = vd_off}, result);
            break;
        }
        return;
      }

      case Opcode::kUqxtn:
      case Opcode::kSqxtn:
      case Opcode::kSqxtun:
        if (args.size == 3) { success_ = false; return; }
        EmitScalarSaturatingNarrow(args.rd, args.rn, 16 << args.size,
                                   args.opcode != Opcode::kUqxtn,
                                   args.opcode == Opcode::kSqxtn,
                                   /*shift=*/0, /*round=*/false);
        return;

      case Opcode::kFrecpe:
      case Opcode::kFrsqrte:
        EmitFpEstimate(PackFpEstimateArgs(
            args.rd, args.rn, args.opcode == Opcode::kFrsqrte, args.size & 1, /*size=*/0));
        return;

      default:
        // All AdvSimdScalarTwoRegMisc constituents are JIT-emitted.  Any
        // remaining unhandled opcode bails to the interpreter for safety.
        success_ = false;
        return;
    }
  }

