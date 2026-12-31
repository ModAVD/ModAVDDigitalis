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
// Family: scalar floating-point.
// Methods:
//   FpCondSelect, FpFixedPointConversion, FpDataProc3, FpMovImmediate,
//   FpIntConversion

  // FCSEL Sd|Dd|Hd, Sn|Dn|Hn, Sm|Dm|Hm, cond.
  //   if ConditionHolds(cond) then result = V[rn] else result = V[rm];
  //   V[rd] = ZeroExtend(result, 128);
  // ftype: 00 = S (FP32), 01 = D (FP64), 11 = H (FP16).  Encoding 10 is
  // reserved on ARM64 -- bail to the interpreter for safety.
  //
  // The chosen value is loaded into an XMM with the high lanes zero-
  // extended: MOVSS / MOVSD do this naturally; for FP16 the register is
  // first cleared with PXOR before PINSRW.  A 128-bit MOVDQU then writes
  // V[rd], matching the interpreter's `state_->cpu.v[rd] = 0` followed
  // by a sized partial copy.
  //
  void FpCondSelect(uint8_t rd, uint8_t rn, uint8_t rm,
                    uint8_t ftype, Decoder::Condition cond) {
    if (ftype != 0b00 && ftype != 0b01 && ftype != 0b11) {
      success_ = false;
      return;
    }

    SimdRegister xmm = AllocTempSimdReg();
    if (!success()) { return; }

    const int32_t v_rn_off = VRegOffset(rn);
    const int32_t v_rm_off = VRegOffset(rm);
    const int32_t v_rd_off = VRegOffset(rd);

    auto load_fp = [&](int32_t off) {
      switch (ftype) {
        case 0b00:
          as_.Movss(xmm, {.base = Assembler::rbp, .disp = off});
          break;
        case 0b01:
          as_.Movsd(xmm, {.base = Assembler::rbp, .disp = off});
          break;
        case 0b11:
          as_.Pxor(xmm, xmm);
          as_.Pinsrw(xmm, {.base = Assembler::rbp, .disp = off}, int8_t{0});
          break;
      }
    };

    // Default: V[rm], replaced by V[rn] if the condition holds.
    load_fp(v_rm_off);
    Assembler::Label* done = as_.MakeLabel();
    EmitJumpIfCondNotMet(cond, *done);
    load_fp(v_rn_off);
    as_.Bind(done);
    as_.Movdqu({.base = Assembler::rbp, .disp = v_rd_off}, xmm);
  }

  void EmitIntegerToHalf(uint8_t rd, uint8_t rn, uint32_t options) {
    // RunInteger reads Xn from ThreadState. A previous instruction may
    // still hold the latest value in a mapped register.
    if (rn != 31 && IsRegMappingEnabled() && gp_maintainer_.IsMapped(rn)) {
      const int32_t off = offsetof(ThreadState, cpu.x[0]) + rn * 8;
      as_.Movq({.base = as_.rbp, .disp = off}, gp_maintainer_.GetMapped(rn));
    }
    CallFpHelper(half_convert::RunInteger,
                 rd | (rn << 5) | (options << 10), CaptureCallerSavedRegs());
  }

  // FP <-> fixed-point conversion (GPR↔FPR, FpFixedPoint encoding family).
  //
  //   SCVTF / UCVTF: signed/unsigned integer in Wn/Xn → FP in Sd/Dd,
  //                  divided by 2^fbits.
  //   FCVTZS / FCVTZU: FP in Sn/Dn → signed/unsigned integer in Wd/Xd,
  //                    multiplied by 2^fbits, truncated toward zero,
  //                    ARM-saturated on NaN / overflow / negative.
  //
  // Integer to half uses a single integer rounding. For FP to integer
  // the range check precedes scaling, so overflow never raises OFC.
  void FpFixedPointConversion(const Decoder::FpFixedPointArgs& args) {
    using Op = Decoder::FpFixedPointOp;
    const uint8_t fbits = args.fbits;
    if (fbits == 0 || fbits > (args.sf ? 64u : 32u)) {
      success_ = false;
      return;
    }
    if (args.ftype == 0b11 && (args.op == Op::kScvtf || args.op == Op::kUcvtf)) {
      EmitIntegerToHalf(args.rd, args.rn,
                        half_convert::IntegerOptions(args.sf, args.op == Op::kUcvtf, fbits));
      return;
    }
    if (args.ftype != 0b00 && args.ftype != 0b01) {
      success_ = false;
      return;
    }

    // ------------------------------------------------------------------
    // SCVTF / UCVTF: integer in GP → FP in Vd, /2^fbits.
    // ------------------------------------------------------------------
    if (args.op == Op::kScvtf || args.op == Op::kUcvtf) {
      const bool is_unsigned = (args.op == Op::kUcvtf);
      SimdRegister xmm = AllocTempSimdReg();
      SimdRegister xscale = AllocTempSimdReg();
      if (!success()) { return; }
      int32_t dst_off = VRegOffset(args.rd);
      as_.Pxor(xmm, xmm);
      // Pre-store the zeroed xmm; rn=31 (XZR/WZR) drops out here with a
      // zero FP result naturally, no further work needed.
      if (args.rn < 31) {
        Register gp_val = GetReg(args.rn);
        if (is_unsigned && args.sf) {
          // sf=1 UCVTF: uint64 source.  Bit-63 may be set; branch on
          // sign bit, take direct CVTSI2SDQ/SSQ for values < 2^63;
          // halve / round-to-odd / convert / double-back for >= 2^63
          // to preserve single-rounding (mirror of the existing
          // FpIntConversion UCVTF lowering at lines 3299-3328).
          Register tmp = AllocTempReg();
          if (tmp == no_register) { success_ = false; return; }
          as_.Movq(tmp, gp_val);
          Assembler::Label* neg_path = as_.MakeLabel();
          Assembler::Label* done = as_.MakeLabel();
          as_.Testq(tmp, tmp);
          as_.Jcc(Assembler::Condition::kNegative, *neg_path);
          if (args.ftype == 0b00) as_.Cvtsi2ssq(xmm, tmp);
          else as_.Cvtsi2sdq(xmm, tmp);
          as_.Jmp(*done);
          as_.Bind(neg_path);
          Register low_bit = AllocTempReg();
          if (low_bit == no_register) { success_ = false; return; }
          as_.Movq(low_bit, tmp);
          as_.Andq(low_bit, static_cast<int32_t>(1));
          as_.Shrq(tmp, static_cast<int8_t>(1));
          as_.Orq(tmp, low_bit);
          if (args.ftype == 0b00) {
            as_.Cvtsi2ssq(xmm, tmp);
            as_.Addss(xmm, xmm);
          } else {
            as_.Cvtsi2sdq(xmm, tmp);
            as_.Addsd(xmm, xmm);
          }
          as_.Bind(done);
        } else if (is_unsigned) {
          // sf=0 UCVTF: uint32 source.  Zero-extend via Movl then
          // signed-Q convert (value ≤ UINT32_MAX < INT64_MAX so exact).
          Register tmp = AllocTempReg();
          if (tmp == no_register) { success_ = false; return; }
          as_.Movl(tmp, gp_val);
          if (args.ftype == 0b00) as_.Cvtsi2ssq(xmm, tmp);
          else as_.Cvtsi2sdq(xmm, tmp);
        } else if (args.sf) {
          // sf=1 SCVTF: int64 source.
          if (args.ftype == 0b00) as_.Cvtsi2ssq(xmm, gp_val);
          else as_.Cvtsi2sdq(xmm, gp_val);
        } else {
          // sf=0 SCVTF: int32 source.  CVTSI2{SS,SD}L sign-extends.
          if (args.ftype == 0b00) as_.Cvtsi2ssl(xmm, gp_val);
          else as_.Cvtsi2sdl(xmm, gp_val);
        }
      }
      // Multiply by 2^-fbits.  Power-of-2 multiply is exact.
      Register gp_scale = AllocTempReg();
      if (gp_scale == no_register) { success_ = false; return; }
      if (args.ftype == 0b00) {
        const uint32_t scale_bits =
            static_cast<uint32_t>(127u - fbits) << 23;
        as_.Movl(gp_scale, static_cast<int32_t>(scale_bits));
        as_.Movd(xscale, gp_scale);
        as_.Mulss(xmm, xscale);
      } else {
        const uint64_t scale_bits =
            static_cast<uint64_t>(1023u - fbits) << 52;
        as_.Movq(gp_scale, static_cast<int64_t>(scale_bits));
        as_.Movq(xscale, gp_scale);
        as_.Mulsd(xmm, xscale);
      }
      as_.Movdqu({.base = Assembler::rbp, .disp = dst_off}, xmm);
      return;
    }

    EmitFcvtInteger(args.rd, args.rn, args.ftype == 1, args.sf, args.op == Op::kFcvtzu,
                    FcvtRound::kZero, fbits);
  }

  // Only let in-range inputs reach MUL and ROUND. Once a host exception
  // is sticky we cannot tell it apart from a flag raised by an earlier lane.
  // The same scalar conversion handles GP, scalar SIMD and the two D lanes.
  void EmitFcvtInteger(unsigned rd,
                       unsigned rn,
                       bool is_double,
                       bool wide,
                       bool is_unsigned,
                       FcvtRound mode,
                       unsigned fbits,
                       bool simd = false,
                       bool pair = false) {
    const auto limits = GetFcvtLimits(is_double, wide, is_unsigned, mode, fbits);
    const bool cross_half = is_unsigned && wide && is_double && !fbits;
    const unsigned fraction = is_double ? 52 : 23;
    const unsigned bias = is_double ? 1023 : 127;
    const uint64_t max = (wide ? UINT64_MAX : uint64_t{UINT32_MAX}) >> !is_unsigned;
    const uint64_t min = is_unsigned ? 0 : max + 1;
    const Assembler::Operand fpsr{.base = as_.rbp, .disp = offsetof(ThreadState, cpu.emulated_fpsr)};
    Register result = AllocTempReg();
    Register raw = AllocTempReg();
    Register magnitude = AllocTempReg();
    Register limit = AllocTempReg();
    SimdRegister x = AllocTempSimdReg();
    SimdRegister factor = AllocTempSimdReg();
    if (!success()) return;

    auto load = [&](Register dst, uint64_t bits) {
      if (is_double) as_.Movq(dst, static_cast<int64_t>(bits));
      else as_.Movl(dst, static_cast<int32_t>(bits));
    };
    for (int lane = 0; lane < (pair ? 2 : 1); ++lane) {
      const Assembler::Operand src{.base = as_.rbp, .disp = VRegOffset(rn) + lane * 8};
      auto* normal = as_.MakeLabel();
      auto* invalid = as_.MakeLabel();
      auto* done = as_.MakeLabel();
      auto* special = as_.MakeLabel();
      auto* direct = as_.MakeLabel();
      // One unsigned comparison covers normal inputs in the direct
      // range. Keep the raw high-word load independent of the FP load.
      const int32_t first = is_double ? 0x00100000 : 0x00800000;
      as_.Movl(result, {.base = as_.rbp, .disp = VRegOffset(rn) + lane * 8 + (is_double ? 4 : 0)});
      if (is_double) as_.Movsd(x, src);
      else as_.Movss(x, src);
      if (!is_unsigned) as_.Andl(result, int32_t{0x7fffffff});
      as_.Subl(result, first);
      as_.Cmpl(result, limits.DirectEnd(is_double, is_unsigned && wide && !cross_half) - first);
      as_.Jcc(Condition::kAboveEqual, *special);
      as_.Bind(direct);
      if (cross_half) {
        // All doubles in [2^63, 2^64) are integral. Subtracting 2^64
        // is exact there and produces the signed value with the same
        // bits, even when a stream crosses 2^63 on every conversion.
        alignas(16) static constexpr uint64_t kBounds[] = {
            0x43e0000000000000ULL, 0, 0x43f0000000000000ULL, 0};
        as_.Movq(limit, reinterpret_cast<intptr_t>(kBounds));
        as_.Movq(factor, {.base = limit, .disp = 0});
        as_.Cmplesd(factor, x);
        as_.Pand(factor, {.base = limit, .disp = 16});
        as_.Subsd(x, factor);
      }
      if (fbits) {
        load(limit, uint64_t{bias + fbits} << fraction);
        if (is_double) {
          as_.Movq(factor, limit);
          as_.Mulsd(x, factor);
        } else {
          as_.Movd(factor, limit);
          as_.Mulss(x, factor);
        }
      }
      if (mode != FcvtRound::kZero) {
        if (is_double) as_.Roundsd(x, x, FcvtRoundImm(mode));
        else as_.Roundss(x, x, FcvtRoundImm(mode));
      }
      if (wide || is_unsigned) {
        if (is_double) as_.Cvttsd2siq(result, x);
        else as_.Cvttss2siq(result, x);
      } else {
        if (is_double) as_.Cvttsd2sil(result, x);
        else as_.Cvttss2sil(result, x);
      }
      as_.Jmp(*done);

      as_.Bind(special);
      // Doubling the encoding drops the sign into CF. Compare magnitudes
      // (also doubled) as unsigned integers, including for either NaN sign.
      load(limit, limits.positive * 2);
      load(result, limits.negative * 2);
      if (is_double) {
        as_.Movq(raw, x);
        as_.Movq(magnitude, raw);
        as_.Addq(magnitude, magnitude);
      } else {
        as_.Movd(raw, x);
        as_.Movl(magnitude, raw);
        as_.Addl(magnitude, magnitude);
      }
      as_.Cmovq(Condition::kBelow, limit, result);
      load(result, uint64_t{2} << fraction);
      as_.Cmpq(magnitude, result);
      as_.Jcc(Condition::kAboveEqual, *normal);
      as_.Xorl(result, result);
      as_.Testq(magnitude, magnitude);
      as_.Jcc(Condition::kZero, *done);  // Both signed zeros.
      as_.Movl(result, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
      as_.Testl(result, int32_t{1 << 24});
      as_.Jcc(Condition::kZero, *normal);
      as_.Orl(fpsr, int32_t{1 << 7});  // IDC, even when DAZ consumes the input.
      as_.Xorl(result, result);
      as_.Jmp(*done);

      as_.Bind(normal);
      as_.Cmpq(magnitude, limit);
      as_.Jcc(Condition::kAboveEqual, *invalid);
      if (is_unsigned && wide && !cross_half) {
        load(limit, uint64_t{bias + 63 - fbits} << (fraction + 1));
        as_.Cmpq(magnitude, limit);
        as_.Jcc(Condition::kBelow, *direct);
        // A valid high unsigned X has scaled exponent 63, no fraction
        // below the units bit, and the implicit leading one at bit 63.
        as_.Movq(result, raw);
        as_.Shlq(result, static_cast<int8_t>(63 - fraction));
        as_.Btsq(result, int8_t{63});
        as_.Jmp(*done);
      } else {
        as_.Jmp(*direct);
      }
      as_.Bind(invalid);
      as_.Orl(fpsr, int32_t{1});  // IOC only, even for fractional overflow.
      as_.Movq(result, static_cast<int64_t>(max));
      as_.Movq(limit, static_cast<int64_t>(min));
      if (is_double) as_.Testq(raw, raw);
      else as_.Testl(raw, raw);
      as_.Cmovq(Condition::kNegative, result, limit);
      load(limit, is_double ? 0xffe0000000000000ULL : 0xff000000ULL);
      as_.Xorl(raw, raw);
      as_.Cmpq(magnitude, limit);
      as_.Cmovq(Condition::kAbove, result, raw);  // NaN -> 0.

      as_.Bind(done);
      if (pair) {
        // A write to lane zero cannot overwrite the second input.
        as_.Movq({.base = as_.rbp, .disp = VRegOffset(rd) + lane * 8}, result);
      } else if (simd) {
        if (wide) as_.Movq(x, result);
        else as_.Movd(x, result);
        StoreVReg(rd, x);
      } else if (rd != 31) {
        SetRegNoRename(rd, result);
      }
    }
  }

  // The comparison and conversion masks are per lane. In particular a
  // saturating lane must not suppress IXC from another lane.
  void EmitFcvtIntegerLanes(unsigned rd,
                            unsigned rn,
                            bool q,
                            bool is_unsigned,
                            FcvtRound mode,
                            unsigned fbits) {
    SimdRegister x = AllocTempSimdReg();
    SimdRegister high = AllocTempSimdReg();
    SimdRegister zero = AllocTempSimdReg();
    SimdRegister offset = AllocTempSimdReg();
    SimdRegister factor = AllocTempSimdReg();
    Register scratch = AllocTempReg();
    if (!success()) return;
    if (q) LoadVReg(x, rn);
    else as_.Movq(x, {.base = as_.rbp, .disp = VRegOffset(rn)});

    // DAZ cannot set IDC. Detect 0 < |x| < min_normal from the original
    // bits and clear those lanes before comparing against the lower bound.
    auto* normal = as_.MakeLabel();
    as_.Movl(scratch, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
    as_.Testl(scratch, int32_t{1 << 24});
    as_.Jcc(Condition::kZero, *normal);
    as_.Movdqa(high, x);
    as_.Pslld(high, int8_t{1});
    as_.Movq(scratch, reinterpret_cast<intptr_t>(&kFcvtSubnormalTest));
    as_.Paddd(high, {.base = scratch, .disp = offsetof(FcvtSubnormalTest, bias)});
    as_.Movdqa(zero, {.base = scratch, .disp = offsetof(FcvtSubnormalTest, end)});
    as_.Pcmpgtd(zero, high);
    as_.Movmskps(scratch, zero);
    as_.Addl(scratch, int32_t{127});  // 0..15 nonzero carries into IDC.
    as_.Andl(scratch, int32_t{1 << 7});
    as_.Orl({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.emulated_fpsr)}, scratch);
    as_.Pandn(zero, x);
    as_.Movdqa(x, zero);
    as_.Bind(normal);

    using Table = FcvtLaneFactors;
    const auto& factors = GetFcvtLaneFactors(fbits, mode);
    as_.Movq(scratch, reinterpret_cast<intptr_t>(&factors));
    auto load = [&](SimdRegister dst, int32_t disp) {
      as_.Movdqa(dst, {.base = scratch, .disp = disp});
    };
    if (is_unsigned) {
      // Invalid lanes become quiet NaNs before any arithmetic. CVTT
      // raises IOC for them. An unordered lower comparison selects 0.
      load(zero, offsetof(Table, lower));
      if (mode == FcvtRound::kNearest || mode == FcvtRound::kDown) as_.Cmpleps(zero, x);
      else as_.Cmpltps(zero, x);
      as_.Pxor(factor, factor);
      as_.Pcmpeqd(zero, factor);
      load(high, offsetof(Table, upper));
      as_.Movdqa(factor, high);
      as_.Cmpleps(high, x);
      load(offset, offsetof(Table, split));
      as_.Cmpleps(offset, x);
      as_.Pand(offset, factor);
      as_.Por(x, zero);
      as_.Por(x, high);
      // Subtracting 2^32 (before scaling) is exact on the upper half
      // and gives the signed representative with the desired low bits.
      as_.Subps(x, offset);
    } else {
      load(high, offsetof(Table, split));
      as_.Cmpleps(high, x);
      as_.Movdqa(zero, x);
      as_.Cmpunordps(zero, x);
      if (fbits) {
        // Limit the product to +/-2^32, preserving NaNs as source 2.
        load(factor, offsetof(Table, upper));
        load(offset, offsetof(Table, opposite));
        as_.Minps(factor, x);
        as_.Maxps(offset, factor);
        as_.Movdqa(x, offset);
      }
    }
    if (fbits) {
      load(factor, offsetof(Table, scale));
      as_.Mulps(x, factor);
    }
    if (mode != FcvtRound::kZero) as_.Roundps(x, x, FcvtRoundImm(mode));
    as_.Cvttps2dq(x, x);
    if (is_unsigned) as_.Por(x, high);
    else as_.Pxor(x, high);  // CVTT's INT_MIN -> INT_MAX on positive overflow.
    as_.Pandn(zero, x);
    StoreVReg(rd, zero);
  }

  // FP data-processing (3 source): FMADD, FMSUB, FNMADD, FNMSUB at S/D.
  //
  //   FMADD  (o1=0, o0=0) : Rd = Ra + Rn*Rm
  //   FMSUB  (o1=0, o0=1) : Rd = Ra - Rn*Rm
  //   FNMADD (o1=1, o0=0) : Rd = -(Ra + Rn*Rm)
  //   FNMSUB (o1=1, o0=1) : Rd = Rn*Rm - Ra
  //
  // The ARM ARM specifies the single multiply-add is computed without
  // intermediate rounding (one rounding for the whole fused operation).
  // x86 FMA3 (VFMADD231SS/SD and friends) has the same semantic, so this is
  // the preferred JIT lowering. Without FMA3, call a fused helper for S
  // while keeping the rest of the region translated. A MUL+ADD pair
  // would double-round.
  //
  // Mapping to x86 FMA231 form (dest = src1*src2 ± dest, ± from mnemonic;
  // load Ra into the dest slot, Rn into src1, Rm into src2):
  //   FMADD  -> Vfmadd231(ss|sd)  : Ra +  Rn*Rm
  //   FMSUB  -> Vfnmadd231(ss|sd) : Ra + -(Rn*Rm)  = Ra - Rn*Rm
  //   FNMADD -> Vfnmsub231(ss|sd) : -(Rn*Rm) - Ra  = -(Ra + Rn*Rm)
  //   FNMSUB -> Vfmsub231(ss|sd)  :  Rn*Rm - Ra
  //
  // FP16 goes through HalfFma. Single precision uses the fused helper.
  void FpDataProc3(uint8_t rd, uint8_t rn, uint8_t rm, uint8_t ra,
                   uint8_t ftype, bool o1, bool o0) {
    if (ftype == 0b00) {
      EmitFmaSingle(PackFmaSingleArgs(rd, rn, rm, ra, o0 != o1, o1));
      return;
    }
    if (ftype != 0b01 || !host_platform::kHasFMA) {
      success_ = false;
      return;
    }
    const int32_t src_n_off = VRegOffset(rn);
    const int32_t src_m_off = VRegOffset(rm);
    const int32_t src_a_off = VRegOffset(ra);

    SimdRegister xmm_n = AllocTempSimdReg();
    if (!success()) { return; }
    SimdRegister xmm_m = AllocTempSimdReg();
    if (!success()) { return; }
    SimdRegister xmm_a = AllocTempSimdReg();
    if (!success()) { return; }

    // One source may still be in the register of the previous result.
    SimdRegister* forwarded = CanForwardFp(ra, 8)    ? &xmm_a
                              : CanForwardFp(rn, 16) ? &xmm_n
                              : CanForwardFp(rm, 16) ? &xmm_m
                                                     : nullptr;
    if (forwarded != nullptr) {
      const SimdRegister value = ForwardedFp();
      SimdRegister* holder = value == xmm_a   ? &xmm_a
                             : value == xmm_n ? &xmm_n
                             : value == xmm_m ? &xmm_m
                                              : nullptr;
      if (holder != nullptr) {
        std::swap(*holder, *forwarded);
      } else {
        as_.Movaps(*forwarded, value);
      }
    }
    if (forwarded != &xmm_n) as_.Movsd(xmm_n, {.base = Assembler::rbp, .disp = src_n_off});
    if (forwarded != &xmm_m) as_.Movsd(xmm_m, {.base = Assembler::rbp, .disp = src_m_off});
    if (forwarded != &xmm_a) as_.Movsd(xmm_a, {.base = Assembler::rbp, .disp = src_a_off});

    if (!o1 && !o0) {
      as_.Vfmadd231sd(xmm_a, xmm_n, xmm_m);
    } else if (!o1 && o0) {
      as_.Vfnmadd231sd(xmm_a, xmm_n, xmm_m);
    } else if (o1 && !o0) {
      as_.Vfnmsub231sd(xmm_a, xmm_n, xmm_m);
    } else {
      auto* fast = as_.MakeLabel();
      auto* done = as_.MakeLabel();
      as_.Testb({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr) + 3}, int8_t{1});
      as_.Jcc(Condition::kZero, *fast);
      as_.Movl(as_.rax, {.base = as_.rbp, .disp = src_a_off + 4});
      as_.Testl(as_.rax, int32_t{kFmaDoubleLarge});
      as_.Jcc(Condition::kNotZero, *fast);
      CallFpHelper(RunFnmsubDoubleFlush,
                   PackFmaSingleArgs(rd, rn, rm, ra, false, true),
                   CaptureCallerSavedRegs());
      as_.Movsd(xmm_a, {.base = as_.rbp, .disp = VRegOffset(rd)});
      as_.Jmp(*done);
      as_.Bind(fast);
      as_.Vfmsub231sd(xmm_a, xmm_n, xmm_m);
      as_.Bind(done);
    }
    StoreFpResult(rd, xmm_a, 8);
  }

  // FMOV (scalar, immediate): JIT - load a FP constant into SIMD register
  void FpMovImmediate(uint8_t rd, uint8_t imm8, uint8_t ftype) {
    SimdRegister xmm = AllocTempSimdReg();
    Register tmp = AllocTempReg();
    if (!success()) { return; }

    if (ftype == 0b00) {
      // Single-precision: expand imm8 to 32-bit float
      uint32_t sign = (imm8 >> 7) & 1;
      uint32_t exp6 = (imm8 >> 6) & 1;
      uint32_t exp_top = exp6 ? 0 : 1;
      uint32_t exp_rep = exp6 ? 0b11111 : 0b00000;
      uint32_t exp_low = (imm8 >> 4) & 0b11;
      uint32_t exp = (exp_top << 7) | (exp_rep << 2) | exp_low;
      uint32_t frac = (imm8 & 0xF) << 19;
      uint32_t imm32 = (sign << 31) | (exp << 23) | frac;
      as_.Movl(tmp, imm32);
      as_.Movd(xmm, tmp);
      StoreFpResult(rd, xmm, 4);
    } else if (ftype == 0b01) {
      // Double-precision: expand imm8 to 64-bit double
      uint64_t sign = (imm8 >> 7) & 1;
      uint64_t exp6 = (imm8 >> 6) & 1;
      uint64_t exp_top = exp6 ? 0 : 1;
      uint64_t exp_rep = exp6 ? 0xFF : 0x00;
      uint64_t exp_low = (imm8 >> 4) & 0b11;
      uint64_t exp = (exp_top << 10) | (exp_rep << 2) | exp_low;
      uint64_t frac = static_cast<uint64_t>(imm8 & 0xF) << 48;
      uint64_t imm64 = (sign << 63) | (exp << 52) | frac;
      as_.Movq(tmp, imm64);
      as_.Movq(xmm, tmp);
      StoreFpResult(rd, xmm, 8);
    } else {
      success_ = false;  // fallback for half-precision
    }
  }

  // FCVTAS/FCVTAU of an S or D input, see GetFcvtAwayRange. `helper` handles
  // everything outside of that range but zeros. It must leave the result in the
  // register it is given, which is the one returned here.
  template <typename Helper>
  Register EmitFcvtAway(unsigned rn, bool is_double, bool wide, bool is_unsigned, Helper helper) {
    SimdRegister value = AllocTempSimdReg();
    Register result = AllocTempReg();
    if (!success()) return result;
    const FcvtAwayRange range = GetFcvtAwayRange(is_double, wide, is_unsigned);
    const int32_t offset = VRegOffset(rn);
    auto* special = as_.MakeLabel();
    auto* done = as_.MakeLabel();
    as_.Movl(result, {.base = as_.rbp, .disp = offset + (is_double ? 4 : 0)});
    if (!is_unsigned) as_.Andl(result, int32_t{0x7fffffff});
    as_.Subl(result, range.first);
    as_.Cmpl(result, range.size);
    as_.Jcc(Condition::kAboveEqual, *special);
    if (is_double) {
      as_.Movsd(value, {.base = as_.rbp, .disp = offset});
      as_.Cvttsd2siq(as_.rax, value);
      as_.Addsd(value, value);
      as_.Cvttsd2siq(result, value);
    } else {
      as_.Movss(value, {.base = as_.rbp, .disp = offset});
      as_.Cvttss2siq(as_.rax, value);
      as_.Addss(value, value);
      as_.Cvttss2siq(result, value);
    }
    if (wide) {
      as_.Subq(result, as_.rax);
    } else {
      as_.Subl(result, as_.rax);
    }
    as_.Jmp(*done);

    // Doubling the bits drops the sign, and leaves the result for a zero.
    as_.Bind(special);
    if (is_double) {
      as_.Movq(result, {.base = as_.rbp, .disp = offset});
      as_.Addq(result, result);
    } else {
      as_.Movl(result, {.base = as_.rbp, .disp = offset});
      as_.Addl(result, result);
    }
    as_.Jcc(Condition::kZero, *done);
    helper(result);
    as_.Bind(done);
    return result;
  }

  void FpIntConversion(const Decoder::FpIntConvArgs& args) {
    // JIT support for FMOV GP↔FP conversions
    uint8_t rmode = args.rmode;
    uint8_t opcode = args.op;

    if (args.ftype == 0b11 && args.rmode == 0 && (args.op == 0b010 || args.op == 0b011)) {
      EmitIntegerToHalf(args.rd, args.rn, half_convert::IntegerOptions(args.sf, args.op == 0b011, 0));
      return;
    }
    // FMOV GP → FP: opcode=0b111, rmode=0b00
    if (rmode == 0b00 && opcode == 0b111) {
      SimdRegister xmm = AllocTempSimdReg();
      if (!success()) { return; }
      // One full-width store: a wider read cannot be forwarded from two.
      if (args.rn == 31) {
        as_.Pxor(xmm, xmm);
      } else if (args.ftype == 0b11) {
        Register src = GetReg(args.rn);
        Register half = AllocTempReg();
        if (!success()) { return; }
        as_.Movzxwl(half, src);
        as_.Movd(xmm, half);
      } else if (args.ftype == 0b00) {
        as_.Movd(xmm, GetReg(args.rn));
      } else {
        as_.Movq(xmm, GetReg(args.rn));
      }
      if (!success()) { return; }
      StoreFpResult(args.rd, xmm, args.ftype == 0b11 ? 2 : args.ftype == 0b00 ? 4 : 8);
      return;
    }

    // FMOV FP → GP: opcode=0b110, rmode=0b00
    if (rmode == 0b00 && opcode == 0b110) {
      if (args.rd == 31) return;  // WZR/XZR
      Register tmp = AllocTempReg();
      if (!success()) { return; }
      int32_t vreg_offset = VRegOffset(args.rn);
      if (args.ftype == 0b11) {
        as_.Movzxwl(tmp, {.base = Assembler::rbp, .disp = vreg_offset});
      } else if (args.ftype == 0b00) {
        // FMOV Wd, Sn: 32-bit (zero-extend to 64)
        as_.Movl(tmp, {.base = Assembler::rbp, .disp = vreg_offset});
      } else {
        // FMOV Xd, Dn: 64-bit
        as_.Movq(tmp, {.base = Assembler::rbp, .disp = vreg_offset});
      }
      // Use SetReg to update the mapped register (not just ThreadState)
      SetRegNoRename(args.rd, tmp);
      return;
    }

    // FMOV Vd.D[1], Xn: opcode=0b111, rmode=0b01
    if (rmode == 0b01 && opcode == 0b111) {
      int32_t vreg_offset = VRegOffset(args.rd);
      if (args.rn < 31) {
        // Use GetReg to read the latest GP value (may be in a mapped register)
        Register gp_val = GetReg(args.rn);
        // Write to upper 64 bits (offset + 8)
        as_.Movq({.base = Assembler::rbp, .disp = vreg_offset + 8}, gp_val);
      } else {
        // XZR: write zero to upper 64 bits
        Register tmp = AllocTempReg();
        as_.Xorq(tmp, tmp);
        as_.Movq({.base = Assembler::rbp, .disp = vreg_offset + 8}, tmp);
      }
      return;
    }

    // FMOV Xd, Vn.D[1]: opcode=0b110, rmode=0b01
    if (rmode == 0b01 && opcode == 0b110 && args.rd < 31) {
      Register tmp = AllocTempReg();
      int32_t vreg_offset = VRegOffset(args.rn);
      // Read upper 64 bits (offset + 8)
      as_.Movq(tmp, {.base = Assembler::rbp, .disp = vreg_offset + 8});
      // Use SetReg to update the mapped register (not just ThreadState)
      SetRegNoRename(args.rd, tmp);
      return;
    }

    // SCVTF / UCVTF (scalar, integer→FP, rmode=00): Vd = (FP)(s|u)Wn/Xn.
    //
    //   rmode=00, opcode=010 -> SCVTF: signed Wn/Xn -> Sd/Dd
    //   rmode=00, opcode=011 -> UCVTF: unsigned Wn/Xn -> Sd/Dd
    //
    // x86 CVTSI2SS/SD always reads a signed source.  For SCVTF this matches
    // ARM directly: the L-variant takes a 32-bit source and sign-extends it
    // into the FP unit's signed conversion, the Q-variant takes a 64-bit
    // source.  For UCVTF with sf=0 (32-bit unsigned source) we zero-extend
    // the source into a 64-bit GPR via MOVL and then use CVTSI2SS/SD Q-form
    // — the value always fits in int64 so the signed convert is exact.
    // UCVTF with sf=1 (64-bit unsigned) splits at bit 63: if the source is
    // < 2^63 the direct Q-form is exact; otherwise we apply the textbook
    // "halve, round-to-odd, convert, double" fix-up.  The round-to-odd
    // halve (`v >> 1) | (v & 1)`) preserves enough information that the
    // subsequent round-to-nearest-even after doubling lands on the same
    // bit pattern clang emits for `static_cast<float|double>(uint64_t)`.
    if (rmode == 0b00 && (opcode == 0b010 || opcode == 0b011) &&
        (args.ftype == 0b00 || args.ftype == 0b01)) {
      const bool is_unsigned = (opcode == 0b011);
      SimdRegister xmm = AllocTempSimdReg();
      if (!success()) { return; }
      int32_t dst_off = VRegOffset(args.rd);
      as_.Pxor(xmm, xmm);
      if (args.rn < 31) {
        Register gp_val = GetReg(args.rn);
        if (is_unsigned && args.sf) {
          // sf=1, opcode=011: 64-bit unsigned.  Branch on the sign bit:
          // direct convert for values < 2^63, halve/convert/double for the
          // upper half.  Forward jumps keep the positive (fast) path
          // straight-line; only the >= 2^63 case takes the fix-up.
          Register tmp = AllocTempReg();
          if (tmp == no_register) { success_ = false; return; }
          as_.Movq(tmp, gp_val);
          Assembler::Label* neg_path = as_.MakeLabel();
          Assembler::Label* done = as_.MakeLabel();
          as_.Testq(tmp, tmp);
          as_.Jcc(Assembler::Condition::kNegative, *neg_path);
          if (args.ftype == 0b00) as_.Cvtsi2ssq(xmm, tmp);
          else as_.Cvtsi2sdq(xmm, tmp);
          as_.Jmp(*done);
          as_.Bind(neg_path);
          Register low_bit = AllocTempReg();
          if (low_bit == no_register) { success_ = false; return; }
          as_.Movq(low_bit, tmp);
          as_.Andq(low_bit, static_cast<int32_t>(1));  // round-to-odd LSB
          as_.Shrq(tmp, static_cast<int8_t>(1));       // logical halve
          as_.Orq(tmp, low_bit);                       // tmp = halve|LSB
          if (args.ftype == 0b00) {
            as_.Cvtsi2ssq(xmm, tmp);
            as_.Addss(xmm, xmm);                       // double back
          } else {
            as_.Cvtsi2sdq(xmm, tmp);
            as_.Addsd(xmm, xmm);                       // double back
          }
          as_.Bind(done);
        } else if (is_unsigned) {
          // sf=0, opcode=011: 32-bit unsigned.  Zero-extend via MOVL then
          // convert as signed 64-bit (value <= UINT32_MAX < INT64_MAX).
          Register tmp = AllocTempReg();
          as_.Movl(tmp, gp_val);  // 32-bit MOV zero-extends to 64
          if (args.ftype == 0b00) as_.Cvtsi2ssq(xmm, tmp);
          else as_.Cvtsi2sdq(xmm, tmp);
        } else if (args.sf) {
          // sf=1, opcode=010: 64-bit signed, direct Q-form.
          if (args.ftype == 0b00) as_.Cvtsi2ssq(xmm, gp_val);
          else as_.Cvtsi2sdq(xmm, gp_val);
        } else {
          // sf=0, opcode=010: 32-bit signed, L-form.  CVTSI2{SS,SD}L reads
          // the 32-bit subreg as int32 (sign-extends to the FP convert).
          if (args.ftype == 0b00) as_.Cvtsi2ssl(xmm, gp_val);
          else as_.Cvtsi2sdl(xmm, gp_val);
        }
      }
      // Legacy CVTSI2{SS,SD} leaves xmm[127:32]/xmm[127:64] unchanged; the
      // pre-PXOR guarantees those bits are zero, so the single MOVDQU below
      // writes the lane plus ARM's required zero-extension above it in one
      // shot.  rn=31 (XZR/WZR) falls through here too — xmm is still zero,
      // matching the (FP)(0) result.
      as_.Movdqu({.base = Assembler::rbp, .disp = dst_off}, xmm);
      return;
    }

    if (opcode <= 1 && args.ftype < 2) {
      EmitFcvtInteger(args.rd, args.rn, args.ftype == 1, args.sf, opcode == 1,
                      static_cast<FcvtRound>(rmode), /*fbits=*/0);
      return;
    }

    // FCVTAS/FCVTAU update FPSR even for WZR/XZR. The helper writes the
    // context, so refresh any live mapping of the destination afterwards.
    if (rmode == 0 && (opcode == 4 || opcode == 5) && args.ftype < 2) {
      Register result =
          EmitFcvtAway(args.rn, args.ftype == 1, args.sf, opcode == 5, [&](Register value) {
            CallFpHelper(RunFcvtAway, PackFcvtAwayArgs(args), CaptureCallerSavedRegs());
            if (args.rd != 31) {
              const int32_t offset = offsetof(ThreadState, cpu.x[0]) + args.rd * 8;
              as_.Movq(value, {.base = as_.rbp, .disp = offset});
            }
          });
      if (args.rd != 31) SetRegNoRename(args.rd, result);
      return;
    }
    if (rmode == 0 && (opcode == 4 || opcode == 5) && args.ftype == 3) {
      CallFpHelper(RunFcvtAway, PackFcvtAwayArgs(args), CaptureCallerSavedRegs());
      if (args.rd != 31 && IsRegMappingEnabled() && gp_maintainer_.IsMapped(args.rd)) {
        const Register dst = gp_maintainer_.GetMapped(args.rd);
        const int32_t offset = offsetof(ThreadState, cpu.x[0]) + args.rd * 8;
        as_.Movq(dst, {.base = Assembler::rbp, .disp = offset});
        known_addresses_[dst.GetPhysicalIndex()].reset();
      }
      return;
    }

    // FJCVTZS Wd, Dn: a signed conversion is sufficient for normal
    // inputs with |d| < 2^31. It also sets IXC on any discarded fraction.
    if (rmode == 0b11 && opcode == 0b110 && args.ftype == 0b01 && !args.sf) {
      SimdRegister value = AllocTempSimdReg();
      SimdRegister back = AllocTempSimdReg();
      Register result = AllocTempReg();
      if (!success()) return;

      auto* slow = as_.MakeLabel();
      auto* done = as_.MakeLabel();
      as_.Movsd(value, {.base = Assembler::rbp, .disp = VRegOffset(args.rn)});
      as_.Movq(result, value);
      as_.Shrq(result, int8_t{52});
      as_.Andl(result, int32_t{0x7ff});
      as_.Subl(result, int32_t{1});
      as_.Cmpl(result, int32_t{1023 + 31 - 1});
      as_.Jcc(Condition::kAboveEqual, *slow);

      as_.Cvttsd2sil(result, value);
      as_.Cvtsi2sdl(back, result);
      as_.Movl(as_.rax, int32_t{0});
      as_.Ucomisd(back, value);
      as_.Setcc(Condition::kEqual, as_.rax);
      as_.Shll(as_.rax, int8_t{14});  // Only Z may be set.
      as_.Movw({.base = Assembler::rbp, .disp = offsetof(ThreadState, cpu.flags)}, as_.rax);
      as_.Jmp(*done);

      // Handle signed zeros, subnormals, modular reduction and non-finite
      // values without host arithmetic setting unrelated sticky flags.
      as_.Bind(slow);
      CallFpHelper(RunFjcvtzs, args.rd | (args.rn << 5), CaptureCallerSavedRegs());
      if (args.rd != 31) {
        const int32_t offset = offsetof(ThreadState, cpu.x[0]) + args.rd * 8;
        as_.Movq(result, {.base = Assembler::rbp, .disp = offset});
      }
      as_.Bind(done);
      if (args.rd != 31) SetRegNoRename(args.rd, result);
      return;
    }

    Undefined();
  }

