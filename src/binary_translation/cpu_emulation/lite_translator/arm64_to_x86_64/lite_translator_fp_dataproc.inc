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
// Family: scalar FP data-processing / compare / estimate tables.
// Methods:
//   FpDataProc1, EmitArmFpMinMax, FpDataProc2, FpCompare, FpConditionalCompare,
//   BuildUnsignedEstimateTable, UnsignedEstimateTable

  // Round to nearest even, then correct only ties rounded toward zero.
  // The residual x - r is exact. Subtract zero instead for identical lanes
  // (including infinities) to avoid inf - inf. An integer cannot equal 0.5.
  // Add a signed zero on other lanes so a rounded -0 stays negative.
  void EmitFrinta(SimdRegister x, bool is_double, SimdRegister hi = no_simd_register) {
    SimdRegister rounded = AllocTempSimdReg();
    SimdRegister sign = AllocTempSimdReg();
    SimdRegister tmp = AllocTempSimdReg();
    SimdRegister half = AllocTempSimdReg();
    Register bits = AllocTempReg();
    if (!success()) return;
    if (is_double) {
      as_.Movq(bits, int64_t{0x3fe0000000000000});
      as_.Movq(half, bits);
      as_.Pshufd(half, half, int8_t{0x44});
    } else {
      as_.Movl(bits, int32_t{0x3f000000});
      as_.Movd(half, bits);
      as_.Pshufd(half, half, int8_t{0});
    }
    auto round = [&](SimdRegister value) {
      as_.Pcmpeqd(sign, sign);
      as_.Movdqa(tmp, value);
      if (is_double) {
        as_.Psllq(sign, int8_t{63});
        as_.Roundpd(rounded, value, int8_t{0x08});
        as_.Pcmpeqq(tmp, rounded);
      } else {
        as_.Pslld(sign, int8_t{31});
        as_.Roundps(rounded, value, int8_t{0x08});
        as_.Pcmpeqd(tmp, rounded);
      }
      as_.Pand(sign, value);
      as_.Pandn(tmp, rounded);
      if (is_double) {
        as_.Subpd(value, tmp);
        as_.Pxor(value, sign);
        as_.Pcmpeqq(value, half);
      } else {
        as_.Subps(value, tmp);
        as_.Pxor(value, sign);
        as_.Pcmpeqd(value, half);
      }
      as_.Pand(value, half);
      as_.Por(value, sign);
      if (is_double) {
        as_.Addpd(value, value);
        as_.Addpd(value, rounded);
      } else {
        as_.Addps(value, value);
        as_.Addps(value, rounded);
      }
    };
    round(x);
    if (hi != no_simd_register) round(hi);
  }

  void EmitConvertToHalf(uint8_t rd, uint8_t rn, half_convert::Kind kind) {
    using namespace half_convert;
    const auto exact = [&] {
      CallFpHelper(half_convert::Run, rd | (rn << 5) | (kind << 10), CaptureCallerSavedRegs());
    };
    if (kind == kDouble || !host_platform::kHasF16C) return exact();

    auto* slow = as_.MakeLabel();
    auto* done = as_.MakeLabel();
    SimdRegister src = AllocTempSimdReg();
    SimdRegister check = AllocTempSimdReg();
    SimdRegister bound = AllocTempSimdReg();
    if (!success()) return;
    as_.Movl(as_.rax, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
    as_.Testl(as_.rax, int32_t{kSpecialControl});
    as_.Jcc(Condition::kNotZero, *slow);
    if (kind == kSingle) {
      as_.Movss(src, {.base = as_.rbp, .disp = VRegOffset(rn)});
    } else {
      as_.Movdqu(src, {.base = as_.rbp, .disp = VRegOffset(rn)});
    }
    // Arm detects tininess before rounding. Check bits 30:14 as in heavy.
    as_.Movdqa(check, src);
    as_.Pslld(check, int8_t{1});
    as_.Psrld(check, int8_t{15});
    as_.Movl(as_.rax, int32_t{kBoundary});
    as_.Movd(bound, as_.rax);
    as_.Pshufd(bound, bound, int8_t{0});
    as_.Pcmpeqd(check, bound);
    as_.Movmskps(as_.rax, check);
    as_.Testl(as_.rax, as_.rax);
    as_.Jcc(Condition::kNotZero, *slow);
    as_.Vcvtps2ph(src, src, int8_t{4});  // MXCSR.RC
    if (kind == kVectorHigh) {
      as_.Movq(check, {.base = as_.rbp, .disp = VRegOffset(rd)});
      as_.Punpcklqdq(check, src);
      src = check;
    }
    as_.Movdqu({.base = as_.rbp, .disp = VRegOffset(rd)}, src);
    as_.Jmp(*done);
    as_.Bind(slow);
    exact();
    as_.Bind(done);
  }

  // Match the heavy path: handle negative inputs and FZ16/DN in the
  // shared helper, and follow MXCSR.RC in both hardware rounding steps.
  void HalfSqrt(uint8_t rd, uint8_t rn, uint8_t lanes) {
    auto exact = [&] {
      CallFpHelper(half_arithmetic::RunSqrt, rd | (rn << 5) | (lanes << 10), CaptureCallerSavedRegs());
    };
    if (!host_platform::kHasF16C) return exact();
    auto* slow = as_.MakeLabel();
    auto* done = as_.MakeLabel();
    SimdRegister lo = AllocTempSimdReg();
    SimdRegister hi = AllocTempSimdReg();
    SimdRegister signs = AllocTempSimdReg();
    if (!success()) return;

    as_.Movl(as_.rax, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
    as_.Testl(as_.rax, int32_t{half_arithmetic::kSqrtControl});
    as_.Jcc(Condition::kNotZero, *slow);
    if (lanes == 1) {
      as_.Pxor(lo, lo);
      as_.Pinsrw(lo, {.base = as_.rbp, .disp = VRegOffset(rn)}, int8_t{0});
    } else {
      as_.Movq(lo, {.base = as_.rbp, .disp = VRegOffset(rn)});
    }
    as_.Vcvtph2ps(lo, lo);
    if (lanes == 8) {
      as_.Movq(hi, {.base = as_.rbp, .disp = VRegOffset(rn) + 8});
      as_.Vcvtph2ps(hi, hi);
      as_.Movdqa(signs, lo);
      as_.Por(signs, hi);
    }
    as_.Movmskps(as_.rax, lanes == 8 ? signs : lo);
    as_.Testl(as_.rax, as_.rax);
    as_.Jcc(Condition::kNotZero, *slow);
    as_.Sqrtps(lo, lo);
    as_.Vcvtps2ph(lo, lo, int8_t{4});
    if (lanes == 8) {
      as_.Sqrtps(hi, hi);
      as_.Vcvtps2ph(hi, hi, int8_t{4});
      as_.Punpcklqdq(lo, hi);
    }
    StoreVReg(rd, lo);
    as_.Jmp(*done);
    as_.Bind(slow);
    exact();
    as_.Bind(done);
  }

  // Widening with F16C cannot see FPCR.FZ16 or FPCR.DN. Handle
  // those controls before a subnormal can raise IXC in FRINTX.
  Assembler::Label* GuardHalfFrint(uint8_t rd, uint8_t rn, unsigned lanes, int8_t imm) {
    using namespace half_arithmetic;
    if (imm != kMinus && imm != kPlus && imm != kExact && imm != kCurrent) return nullptr;
    auto* fast = as_.MakeLabel();
    auto* done = as_.MakeLabel();
    as_.Movl(as_.rax, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
    as_.Testl(as_.rax, int32_t{kFrintControl});
    as_.Jcc(Condition::kZero, *fast);
    CallFpHelper(RunFrint, rd | (rn << 5) | (lanes << 10) | (imm << 14), CaptureCallerSavedRegs());
    as_.Jmp(*done);
    as_.Bind(fast);
    return done;
  }

  // FCVT and FCVTL widen half subnormals exactly even with FZ16.
  // The caller selects the four active halves, clearing unused lanes.
  void EmitFcvtFromHalf(SimdRegister x) {
    Register scratch = AllocTempReg();
    SimdRegister mask = AllocTempSimdReg();
    SimdRegister constant = host_platform::kHasAVX ? no_simd_register : AllocTempSimdReg();
    if (!success()) return;
    using Masks = half_convert::WidenMasks;
    auto* standard = as_.MakeLabel();
    auto* alternative = as_.MakeLabel();
    auto* done = as_.MakeLabel();
    const Assembler::Operand control{.base = as_.rbp,
                                     .disp = offsetof(ThreadState, cpu.cached_fpcr) + 3};
    as_.Testb(control, int8_t{(half_convert::kAhp | half_convert::kDn) >> 24});
    as_.Jcc(Condition::kZero, *standard);

    as_.Movq(scratch, reinterpret_cast<intptr_t>(&half_convert::kWidenMasks));
    as_.Testb(control, int8_t{half_convert::kAhp >> 24});
    as_.Jcc(Condition::kNotZero, *alternative);
    // Keep the invalid exception from converting a signaling NaN.
    as_.Vcvtph2ps(x, x);
    as_.Movdqa(mask, x);
    as_.Cmpunordps(mask, x);
    const Assembler::Operand nan{.base = scratch, .disp = offsetof(Masks, nan)};
    if (host_platform::kHasAVX) {
      as_.Vblendvps(x, x, nan, mask);
    } else {
      as_.Movdqa(constant, nan);
      as_.Pxor(x, constant);
      as_.Pandn(mask, x);
      as_.Pxor(mask, constant);
      as_.Movdqa(x, mask);
    }
    as_.Jmp(*done);

    as_.Bind(alternative);
    // Keep the upper half of the AHP exponent range finite for F16C.
    // Shift 16..31 down to 8..23 and restore those 8 units after widening.
    as_.Movdqa(mask, x);
    as_.Pand(mask, {.base = scratch, .disp = offsetof(Masks, high_bit)});
    as_.Psrlw(mask, int8_t{1});
    as_.Psubw(x, mask);
    as_.Vcvtph2ps(x, x);
    as_.Punpcklwd(mask, mask);  // The high copy of bit 13 shifts out.
    as_.Pslld(mask, int8_t{13});
    as_.Paddd(x, mask);
    as_.Jmp(*done);

    as_.Bind(standard);
    as_.Vcvtph2ps(x, x);
    as_.Bind(done);
  }

  void FpDataProc1Lowering(const Decoder::FpDataProc1Args& args) {
    // JIT path for FP one-source ops across FP16/FP32/FP64.
    //
    //   FMOV          : direct copy (no F16C).
    //   FABS / FNEG   : sign-bit clear / flip via GP register mask
    //                   (0x7FFF / 0x8000 for FP16, 0x7FFFFFFF / 0x80000000
    //                   for FP32, sign byte at +7 for FP64).
    //   FSQRT         : SQRTSS / SQRTSD at FP32/FP64. HalfSqrt handles FP16.
    //   FRINTN/M/P/Z/X/I :  ROUNDSS / ROUNDSD natively at FP32/FP64;
    //                   F16C round-trip with ROUNDSS at FP16.
    //   FRINTA        : see EmitFrinta.
    //   FCVT between precisions : interpreter (different dst layouts).
    //
    // ROUNDSS / ROUNDSD imm[3:0]:
    //   bit 3   : suppress the precision exception only
    //   bit 2   : 1 -> route rounding through MXCSR.RC, which MSR FPCR sets
    //             from FPCR.RMode
    //   bits[1:0] : rounding mode when bit 2 == 0:
    //     00 = RNE (FRINTN)
    //     01 = -inf (FRINTM)
    //     10 = +inf (FRINTP)
    //     11 = zero (FRINTZ)
    //   FRINTX uses current FPCR and signals Inexact -> imm 0x04.
    //   FRINTI uses current FPCR without raising Inexact -> imm 0x0C

    int32_t src_offset = VRegOffset(args.rn);
    int32_t dst_offset = VRegOffset(args.rd);

    if (args.ftype == 0b11) {
      // FP16 (half-precision) ops.
      if (args.opcode == 0b000000) {
        // FMOV Hd, Hn: zero dest, then copy 2 bytes via GP scratch.
        // No F16C dependency.
        SimdRegister xmm = AllocTempSimdReg();
        if (!success()) { return; }
        Register tmp = AllocTempReg();
        as_.Movzxwl(tmp, {.base = Assembler::rbp, .disp = src_offset});
        as_.Pxor(xmm, xmm);
        as_.Movdqu({.base = Assembler::rbp, .disp = dst_offset}, xmm);
        as_.Movw({.base = Assembler::rbp, .disp = dst_offset}, tmp);
        return;
      }

      if (args.opcode == 0b000001 || args.opcode == 0b000010) {
        // FABS / FNEG Hd, Hn: load 16 bits, mask/xor sign bit, store 2
        // bytes into a zero-filled dest.  No F16C dependency.
        SimdRegister xmm = AllocTempSimdReg();
        if (!success()) { return; }
        Register tmp = AllocTempReg();
        as_.Movzxwl(tmp, {.base = Assembler::rbp, .disp = src_offset});
        if (args.opcode == 0b000001) {
          as_.Andl(tmp, int32_t{0x00007FFF});  // FABS: clear sign bit
        } else {
          as_.Xorl(tmp, int32_t{0x00008000});  // FNEG: flip sign bit
        }
        as_.Pxor(xmm, xmm);
        as_.Movdqu({.base = Assembler::rbp, .disp = dst_offset}, xmm);
        as_.Movw({.base = Assembler::rbp, .disp = dst_offset}, tmp);
        return;
      }

      // FRINT* and FCVT-from-half need F16C; bail to interpreter
      // if absent.
      if (!host_platform::kHasF16C) { success_ = false; return; }

      // FCVT Sd, Hn (opcode=0b000100) and FCVT Dd, Hn (opcode=0b000101):
      // widen half->single via VCVTPH2PS, then optionally widen to double
      // via CVTSS2SD.  Result lives in lane 0 of a freshly-zeroed dst XMM,
      // so MOVDQU writes the AArch64 scalar layout [val_in_low_N, 0×rest]
      // verbatim.
      if (args.opcode == 0b000100 || args.opcode == 0b000101) {
        bool to_double = (args.opcode == 0b000101);
        SimdRegister xmm_src = AllocTempSimdReg();
        SimdRegister xmm_dst = AllocTempSimdReg();
        if (!success()) { return; }
        as_.Pxor(xmm_src, xmm_src);
        as_.Pinsrw(xmm_src, {.base = Assembler::rbp, .disp = src_offset},
                   int8_t{0});
        EmitFcvtFromHalf(xmm_src);
        if (!success()) return;
        if (to_double) {
          as_.Pxor(xmm_dst, xmm_dst);
          as_.Cvtss2sd(xmm_dst, xmm_src);  // single->double in lane 0; dst
                                           // upper 96 preserved (zero).
          as_.Movdqu({.base = Assembler::rbp, .disp = dst_offset}, xmm_dst);
        } else {
          // VCVTPH2PS already produced [single, 0, 0, 0] in xmm_src
          // because lanes 1..3 of the source halves were zero.
          as_.Movdqu({.base = Assembler::rbp, .disp = dst_offset}, xmm_src);
        }
        return;
      }

      int8_t round_imm = 0;
      switch (args.opcode) {
        case 0b001100: break;                       // FRINTA
        case 0b001000: round_imm = 0x08; break;     // FRINTN
        case 0b001001: round_imm = 0x0A; break;     // FRINTP
        case 0b001010: round_imm = 0x09; break;     // FRINTM
        case 0b001011: round_imm = 0x0B; break;     // FRINTZ
        case 0b001110: round_imm = 0x04; break;     // FRINTX
        case 0b001111: round_imm = 0x0C; break;     // FRINTI
        default:
          // Unknown FP16 unary opcode -> interpreter.
          success_ = false;
          return;
      }

      auto* done = GuardHalfFrint(args.rd, args.rn, 1, round_imm);
      SimdRegister xmm = AllocTempSimdReg();
      if (!success()) { return; }
      as_.Pxor(xmm, xmm);
      as_.Pinsrw(xmm, {.base = Assembler::rbp, .disp = src_offset}, int8_t{0});
      as_.Vcvtph2ps(xmm, xmm);
      if (args.opcode == 0b001100) {
        EmitFrinta(xmm, /*is_double=*/false);
        if (!success()) return;
      } else {
        as_.Roundss(xmm, xmm, round_imm);
      }
      as_.Vcvtps2ph(xmm, xmm, int8_t{0});
      as_.Movdqu({.base = Assembler::rbp, .disp = dst_offset}, xmm);
      if (done) as_.Bind(done);
      return;
    }

    // FP32 (ftype=00) and FP64 (ftype=01) paths.
    if (args.ftype != 0b00 && args.ftype != 0b01) { Undefined(); return; }
    bool is_double = (args.ftype == 0b01);

    // FMOV, FABS, FNEG: only bits move, no FP operation may see the value.
    if (args.opcode <= 0b000010) {
      SimdRegister xmm = AllocTempSimdReg();
      Register tmp = AllocTempReg();
      if (!success()) { return; }
      const Assembler::Operand src{.base = Assembler::rbp, .disp = src_offset};
      if (args.opcode == 0b000000) {
        if (is_double) {
          as_.Movsd(xmm, src);
        } else {
          as_.Movss(xmm, src);
        }
      } else if (is_double) {
        as_.Movq(tmp, src);
        if (args.opcode == 0b000001) {
          as_.Btrq(tmp, int8_t{63});  // FABS
        } else {
          as_.Btcq(tmp, int8_t{63});  // FNEG
        }
        as_.Movq(xmm, tmp);
      } else {
        as_.Movl(tmp, src);
        if (args.opcode == 0b000001) {
          as_.Andl(tmp, int32_t{0x7FFFFFFF});  // FABS
        } else {
          as_.Xorl(tmp, static_cast<int32_t>(0x80000000));  // FNEG
        }
        as_.Movd(xmm, tmp);
      }
      StoreFpResult(args.rd, xmm, is_double ? 8 : 4);
      return;
    }

    // FCVT between FP32 and FP64: zero a fresh dst XMM, then CVTSS2SD or
    // CVTSD2SS into lane 0.  Both ops preserve the upper 96 bits of the
    // destination, so the zero-then-convert sequence leaves
    // [val_in_low_N, 0×rest] which is the AArch64 scalar layout.
    if (!is_double && args.opcode == 0b000101) {
      // FCVT Dd, Sn — single -> double.  No F16C needed.
      SimdRegister xmm_src = AllocTempSimdReg();
      SimdRegister xmm_dst = AllocTempSimdReg();
      if (!success()) { return; }
      as_.Movss(xmm_src, {.base = Assembler::rbp, .disp = src_offset});
      as_.Pxor(xmm_dst, xmm_dst);
      as_.Cvtss2sd(xmm_dst, xmm_src);
      as_.Movdqu({.base = Assembler::rbp, .disp = dst_offset}, xmm_dst);
      return;
    }
    if (is_double && args.opcode == 0b000100) {
      // FCVT Sd, Dn — double -> single.  No F16C needed.
      SimdRegister xmm_src = AllocTempSimdReg();
      SimdRegister xmm_dst = AllocTempSimdReg();
      if (!success()) { return; }
      as_.Movsd(xmm_src, {.base = Assembler::rbp, .disp = src_offset});
      as_.Pxor(xmm_dst, xmm_dst);
      as_.Cvtsd2ss(xmm_dst, xmm_src);
      as_.Movdqu({.base = Assembler::rbp, .disp = dst_offset}, xmm_dst);
      return;
    }
    if (args.opcode == 0b000111) {
      EmitConvertToHalf(args.rd, args.rn, is_double ? half_convert::kDouble : half_convert::kSingle);
      return;
    }

    if (args.opcode == 0b001100) {  // FRINTA
      SimdRegister x = AllocTempSimdReg();
      if (!success()) return;
      if (is_double) {
        as_.Movsd(x, {.base = Assembler::rbp, .disp = src_offset});
      } else {
        as_.Movss(x, {.base = Assembler::rbp, .disp = src_offset});
      }
      EmitFrinta(x, is_double);
      if (success()) StoreFpResult(args.rd, x, is_double ? 8 : 4);
      return;
    }

    if (args.opcode == 0b000110 && is_double) {
      CallFpHelper(RunBfcvt, PackBfcvtArgs(args.rd, args.rn, BfcvtForm::kScalar),
                   CaptureCallerSavedRegs());
      return;
    }

    // FSQRT and FRINT*: SIMD lowering via SQRTSS/SQRTSD / ROUNDSS/ROUNDSD.
    int8_t round_imm = 0;
    bool is_sqrt = false;
    switch (args.opcode) {
      case 0b000011: is_sqrt = true; break;       // FSQRT
      case 0b001000: round_imm = 0x08; break;     // FRINTN
      case 0b001001: round_imm = 0x0A; break;     // FRINTP
      case 0b001010: round_imm = 0x09; break;     // FRINTM
      case 0b001011: round_imm = 0x0B; break;     // FRINTZ
      case 0b001110: round_imm = 0x04; break;     // FRINTX
      case 0b001111: round_imm = 0x0C; break;     // FRINTI
      default:
        // Unknown FP unary opcode -> interpreter.
        success_ = false;
        return;
    }

    SimdRegister xmm_val = AllocTempSimdReg();
    if (!success()) { return; }
    const unsigned bytes = is_double ? 8 : 4;
    if (CanForwardFp(args.rn, bytes)) {
      xmm_val = ForwardedFp();
    } else if (is_double) {
      as_.Movsd(xmm_val, {.base = Assembler::rbp, .disp = src_offset});
    } else {
      as_.Movss(xmm_val, {.base = Assembler::rbp, .disp = src_offset});
    }
    // A forwarded scalar and a memory MOVSS/MOVSD both clear the upper
    // bytes. SQRT and ROUND preserve them; commit once after the operation.
    if (is_double) {
      if (is_sqrt) {
        as_.Sqrtsd(xmm_val, xmm_val);
      } else {
        as_.Roundsd(xmm_val, xmm_val, round_imm);
      }
    } else {
      if (is_sqrt) {
        as_.Sqrtss(xmm_val, xmm_val);
      } else {
        as_.Roundss(xmm_val, xmm_val, round_imm);
      }
    }
    StoreFpResult(args.rd, xmm_val, bytes);
  }

  // ARM FMAX/FMIN/FMAXNM/FMINNM on every FP32 (or FP64) lane of `n` and `m`,
  // none of them a NaN, leaving the result in `n` (`t` is clobbered). x86
  // returns the second operand for zeros of either sign, so do it both ways
  // round: Arm's maximum is +0 if any of them is, its minimum -0 if any is.
  void EmitNaNFreeFpMinMax(SimdRegister n,
                           SimdRegister m,
                           SimdRegister t,
                           bool is_max,
                           bool is_double) {
    as_.Movdqa(t, m);
    if (is_max) {
      if (is_double) {
        as_.Maxpd(t, n);
        as_.Maxpd(n, m);
      } else {
        as_.Maxps(t, n);
        as_.Maxps(n, m);
      }
      as_.Pand(n, t);
    } else {
      if (is_double) {
        as_.Minpd(t, n);
        as_.Minpd(n, m);
      } else {
        as_.Minps(t, n);
        as_.Minps(n, m);
      }
      as_.Por(n, t);
    }
  }

  // ARM FMAX/FMIN/FMAXNM/FMINNM on every FP32 lane of `xn` and `xm`, leaving
  // the result in `xn` (`xm` is clobbered). Returns false when a
  // temporary register is unavailable (success() is then false). Only
  // for the scalar FP16 forms, which are not behind the NaN guard.
  bool EmitArmFpMinMax(SimdRegister xn,
                       SimdRegister xm,
                       bool is_max,
                       bool is_nm) {
    // ARM FMAX/FMAXNM are computed as -FMIN(-a,-b). x86 MAXPS/MINPS return
    // the SECOND source on a +-0 tie (OR-of-signs), which is correct only
    // for FMIN (most-negative). Negating inputs+output makes FMAX reuse the
    // FMIN lowering and get ARM's AND-of-signs (most-positive) for the +-0
    // tie; because the negation is applied twice, a propagated-NaN's sign
    // is preserved too. FMIN/FMINNM are already correct, so no negation.
    SimdRegister sign_mask = no_simd_register;
    if (is_max) {
      sign_mask = AllocTempSimdReg();
      if (sign_mask == no_simd_register) { success_ = false; return false; }
      as_.Pcmpeqd(sign_mask, sign_mask);
      as_.Pslld(sign_mask, static_cast<int8_t>(31));
      as_.Pxor(xn, sign_mask);
      as_.Pxor(xm, sign_mask);
    }
    auto cmpunord = [&](SimdRegister dst, SimdRegister src) {
      as_.Cmpunordps(dst, src);
    };
    // Always FMIN now (FMAX reaches here with negated operands).
    auto minmax = [&](SimdRegister dst, SimdRegister src) {
      as_.Minps(dst, src);
    };
    if (!is_nm) {
      // FMAX / FMIN — NaN-propagating: minab|minba|OR.
      SimdRegister tmp = AllocTempSimdReg();
      if (!success()) { return false; }
      as_.Movdqa(tmp, xm);
      minmax(tmp, xn);
      minmax(xn, xm);
      as_.Por(xn, tmp);
    } else {
      // FMAXNM / FMINNM — substitute NaN-lanes with the other operand,
      // then min/max.
      SimdRegister t_mask_a = AllocTempSimdReg();
      SimdRegister t_mask_b = AllocTempSimdReg();
      SimdRegister t_an_sub = AllocTempSimdReg();
      SimdRegister t_bn_sub = AllocTempSimdReg();
      if (!success()) { return false; }
      as_.Movdqa(t_mask_a, xn);
      cmpunord(t_mask_a, t_mask_a);   // 1s where a is NaN
      as_.Movdqa(t_mask_b, xm);
      cmpunord(t_mask_b, t_mask_b);   // 1s where b is NaN
      as_.Movdqa(t_an_sub, t_mask_a);
      as_.Pand(t_an_sub, xm);          // mask_a & b
      as_.Movdqa(t_bn_sub, t_mask_b);
      as_.Pand(t_bn_sub, xn);          // mask_b & a
      as_.Pandn(t_mask_a, xn);         // ~mask_a & a
      as_.Pandn(t_mask_b, xm);         // ~mask_b & b
      as_.Por(t_mask_a, t_an_sub);     // a' in t_mask_a
      as_.Por(t_mask_b, t_bn_sub);     // b' in t_mask_b
      // minab|minba|OR so the +-0 tie gets OR-of-signs (most-negative,
      // ARM's FMINNM rule), not x86's "return 2nd source on tie". The
      // operands are NaN-free here (NaN lanes were substituted above).
      SimdRegister t_nm = AllocTempSimdReg();
      if (!success()) { return false; }
      as_.Movdqa(t_nm, t_mask_b);
      minmax(t_nm, t_mask_a);          // min(b', a')
      minmax(t_mask_a, t_mask_b);      // min(a', b')
      as_.Por(t_mask_a, t_nm);
      as_.Movdqa(xn, t_mask_a);
    }
    // Negate the FMIN result back to obtain FMAX = -FMIN(-a,-b).
    if (is_max) as_.Pxor(xn, sign_mask);
    return true;
  }

  // Packed F16C path for binary half arithmetic. Replicate scalar inputs
  // before widening so inactive lanes cannot raise an exception.
  void HalfBinary(HalfBinaryArgs args) {
    using B = HalfBinaryArgs;
    const auto exact = [&] {
      CallFpHelper(half_arithmetic::RunBinary, std::bit_cast<uint32_t>(args), CaptureCallerSavedRegs());
    };
    if (!host_platform::kHasF16C) return exact();
    auto* slow = as_.MakeLabel();
    auto* done = as_.MakeLabel();
    const bool pair = args.op == B::kPairAdd;
    const bool wide = args.lanes == 8;
    const bool scalar = args.lanes == 1;
    SimdRegister a = AllocTempSimdReg();
    SimdRegister b = AllocTempSimdReg();
    SimdRegister c = AllocTempSimdReg();
    SimdRegister d = AllocTempSimdReg();
    SimdRegister t = AllocTempSimdReg();
    SimdRegister mask = AllocTempSimdReg();
    if (!success()) return;
    as_.Movl(as_.rax, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
    as_.Testl(as_.rax, int32_t{half_arithmetic::kFz16});
    as_.Jcc(Condition::kNotZero, *slow);
    auto splat = [&](uint32_t bits) {
      as_.Movl(as_.rax, static_cast<int32_t>(bits));
      as_.Movd(t, as_.rax);
      as_.Pshufd(t, t, int8_t{0});
    };
    auto load = [&](SimdRegister v, uint8_t reg, bool high, bool indexed, bool divisor, bool rotate = false) {
      int start = indexed ? args.index - 1 : high ? 4 : 0;
      as_.Movq(v, {.base = as_.rbp, .disp = VRegOffset(reg) + (start & 4) * 2});
      if (scalar || indexed) {
        as_.Pshuflw(v, v, static_cast<int8_t>(pair ? 0x44 : (start & 3) * 0x55));
      }
      if (rotate) {
        as_.Pshuflw(v, v, static_cast<int8_t>(0xb1));
        splat(args.rot == 1 ? 0x8000u : 0x80000000u);
        as_.Pxor(v, t);
      }
      as_.Vcvtph2ps(v, v);
      // Maximize the signless magnitudes, keeping the exponent in bits 31:24.
      as_.Movdqa(t, v);
      as_.Pslld(t, int8_t{1});
      as_.Pmaxud(mask, t);
      if (divisor) {
        SimdRegister zero = AllocTempSimdReg();
        if (!success()) return;
        as_.Pxor(zero, zero);
        as_.Pcmpeqd(t, zero);
        as_.Por(mask, t);
      }
    };
    as_.Pxor(mask, mask);
    load(a, args.rn, false, false, false);
    load(b, args.rm, false, args.index, args.op == B::kDiv, args.rot);
    if (wide) {
      load(c, args.rn, true, false, false);
      load(d, args.rm, true, args.index, args.op == B::kDiv, args.rot);
      if (pair) std::swap(b, c);
    }
    if (!success()) return;
    auto check = [&] {
      as_.Movmskps(as_.rax, mask);
      as_.Testl(as_.rax, as_.rax);
      as_.Jcc(Condition::kNotZero, *slow);
    };
    as_.Psrld(mask, int8_t{24});
    splat(255);
    as_.Pcmpeqd(mask, t);
    check();
    auto compute = [&](SimdRegister x, SimdRegister y) {
      switch (args.op) {
        case B::kPairAdd: as_.Haddps(x, y); break;
        case B::kAdd: as_.Addps(x, y); break;
        case B::kAbsDiff:
        case B::kSub: as_.Subps(x, y); break;
        case B::kDiv: as_.Divps(x, y); break;
        default: as_.Mulps(x, y); break;
      }
    };
    compute(a, b);
    if (wide) compute(c, d);
    // Add/subtract are exact for tiny half results. For multiply and
    // divide guard the tininess-before-rounding boundary as in FCVT.
    if (args.op != B::kAdd && args.op != B::kSub && args.op != B::kAbsDiff && !pair) {
      splat(half_convert::kBoundary);
      auto boundary = [&](SimdRegister bits, SimdRegister x) {
        as_.Movdqa(bits, x);
        as_.Pslld(bits, int8_t{1});
        as_.Psrld(bits, int8_t{15});
        as_.Pcmpeqd(bits, t);
      };
      boundary(mask, a);
      if (wide) {
        boundary(d, c);
        as_.Por(mask, d);
      }
      check();
    }
    as_.Vcvtps2ph(a, a, int8_t{4});
    if (wide) {
      as_.Vcvtps2ph(c, c, int8_t{4});
      as_.Punpcklqdq(a, c);
    }
    if (args.op == B::kAbsDiff) {
      splat(0x7fff7fff);
      as_.Pand(a, t);
    }
    if (scalar) {
      as_.Pcmpeqd(t, t);
      as_.Psrldq(t, int8_t{14});
      as_.Pand(a, t);
      if (args.op == B::kNegMul) {
        as_.Psllw(t, int8_t{15});
        as_.Pxor(a, t);
      }
    }
    as_.Movdqu({.base = as_.rbp, .disp = VRegOffset(args.rd)}, a);
    as_.Jmp(*done);
    as_.Bind(slow);
    exact();
    as_.Bind(done);
  }

  // HalfBinary and HalfMinMax handle valid half operations before this lowering.
  void FpDataProc2Lowering(const Decoder::FpDataProc2Args& args) {
    // Only handle single (ftype=00), double (ftype=01), and half (ftype=11).
    if (args.ftype == 0b10) { Undefined(); return; }
    if (args.ftype == 0b11 && !host_platform::kHasF16C) { success_ = false; return; }
    bool is_double = (args.ftype == 0b01);
    bool is_half = (args.ftype == 0b11);

    int32_t src_n_off = VRegOffset(args.rn);
    int32_t src_m_off = VRegOffset(args.rm);
    int32_t dst_off = VRegOffset(args.rd);

    SimdRegister xmm_n = AllocTempSimdReg();
    if (!success()) { return; }
    SimdRegister xmm_m = AllocTempSimdReg();
    if (!success()) { return; }

    // Load operands.
    if (is_half) {
      as_.Pxor(xmm_n, xmm_n);
      as_.Pinsrw(xmm_n, {.base = Assembler::rbp, .disp = src_n_off}, int8_t{0});
      as_.Vcvtph2ps(xmm_n, xmm_n);
      as_.Pxor(xmm_m, xmm_m);
      as_.Pinsrw(xmm_m, {.base = Assembler::rbp, .disp = src_m_off}, int8_t{0});
      as_.Vcvtph2ps(xmm_m, xmm_m);
    } else {
      LoadFpBinary(xmm_n, xmm_m, args.rn, args.rm, is_double ? 8 : 4);
    }

    // Perform operation: result in xmm_n. FP16 reuses the SS form because the
    // value already lives as binary32 in lane 0.
    switch (args.opcode) {
      case 0b0000:  // FMUL
        if (is_double) as_.Mulsd(xmm_n, xmm_m);
        else as_.Mulss(xmm_n, xmm_m);
        break;
      case 0b0001:  // FDIV
        if (is_double) as_.Divsd(xmm_n, xmm_m);
        else as_.Divss(xmm_n, xmm_m);
        break;
      case 0b0010:  // FADD
        if (is_double) as_.Addsd(xmm_n, xmm_m);
        else as_.Addss(xmm_n, xmm_m);
        break;
      case 0b0011:  // FSUB
        if (is_double) as_.Subsd(xmm_n, xmm_m);
        else as_.Subss(xmm_n, xmm_m);
        break;
      // scalar FMAX / FMIN / FMAXNM / FMINNM run the packed sequence. Both
      // inputs have +0 in every unused lane, so min/max preserves +0 there,
      // including for H, the only form not behind the NaN guard.
      case 0b0100:    // FMAX
      case 0b0101:    // FMIN
      case 0b0110:    // FMAXNM
      case 0b0111: {  // FMINNM
        const bool is_max = args.opcode == 0b0100 || args.opcode == 0b0110;
        if (is_half) {
          if (!EmitArmFpMinMax(xmm_n, xmm_m, is_max, /*is_nm=*/args.opcode >= 0b0110)) return;
          break;
        }
        SimdRegister t = AllocTempSimdReg();
        if (!success()) { return; }
        EmitNaNFreeFpMinMax(xmm_n, xmm_m, t, is_max, is_double);
        break;
      }
      case 0b1000: {  // FNMUL: -(n * m)
        SimdRegister sign_xmm = AllocTempSimdReg();
        if (!success()) { return; }
        if (is_double) {
          as_.Mulsd(xmm_n, xmm_m);
          Register sign_gpr = AllocTempReg();
          as_.Movq(sign_gpr, int64_t{static_cast<int64_t>(0x8000000000000000ULL)});
          as_.Movq(sign_xmm, sign_gpr);
          as_.Xorpd(xmm_n, sign_xmm);
        } else {
          as_.Mulss(xmm_n, xmm_m);
          Register sign_gpr = AllocTempReg();
          as_.Movl(sign_gpr, int32_t{static_cast<int32_t>(0x80000000U)});
          as_.Movd(sign_xmm, sign_gpr);
          as_.Xorps(xmm_n, sign_xmm);
        }
        break;
      }
      default:
        // Any other opcode (reserved / future) — fall back to interpreter.
        Undefined();
        return;
    }

    if (is_half) {
      // Narrow FP32 result -> FP16 with RNE (imm=0). VCVTPS2PH zeroes the upper
      // 64 bits of the XMM dest; lanes 1-3 of the FP32 are zero so the FP16
      // lanes 1-3 are also zero. Storing all 128 bits gives the correct guest
      // register layout: result in low 16, rest zero.
      as_.Vcvtps2ph(xmm_n, xmm_n, int8_t{0});
      as_.Movdqu({.base = Assembler::rbp, .disp = dst_off}, xmm_n);
      return;
    }

    // Memory MOVSS/MOVSD clear unused bytes. The scalar operations
    // preserve them, and FNMUL flips only the low lane's sign.
    StoreFpResult(args.rd, xmm_n, is_double ? 8 : 4);
  }

  // COMIS signals on any NaN, UCOMIS only on a signaling NaN. Both set the same flags.
  void EmitFpCompare(SimdRegister n, SimdRegister m, bool is_double, bool signal_nans) {
    if (signal_nans) {
      if (is_double) as_.Comisd(n, m);
      else as_.Comiss(n, m);
    } else {
      if (is_double) as_.Ucomisd(n, m);
      else as_.Ucomiss(n, m);
    }
  }

  // Only the low half is active. Flush before widening without changing
  // either source register. Both zero signs compare equal.
  void LoadHalfCompareInputs(SimdRegister n, SimdRegister m,
                             int32_t n_off, int32_t m_off, bool with_zero) {
    Register limit = AllocTempReg();
    Register bits = AllocTempReg();
    Register zero = AllocTempReg();
    if (!success()) return;
    as_.Movl(limit, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
    as_.Andl(limit, int32_t{half_compare::kFz16});
    as_.Shrl(limit, int8_t{9});  // 0x0400 (smallest normal half) or 0.
    as_.Xorl(zero, zero);
    auto load = [&](SimdRegister dst, int32_t offset) {
      as_.Movzxwl(bits, {.base = as_.rbp, .disp = offset});
      as_.Movl(as_.rax, bits);
      as_.Andl(as_.rax, int32_t{0x7fff});
      as_.Cmpl(as_.rax, limit);
      as_.Cmovq(Condition::kBelow, bits, zero);
      as_.Movd(dst, bits);
      as_.Vcvtph2ps(dst, dst);
    };
    load(n, n_off);
    if (with_zero) as_.Pxor(m, m);
    else load(m, m_off);
  }

  void LoadFpSubnormalBias(SimdRegister bias, Register tmp, bool is_double) {
    if (is_double && !host_platform::kHasSSE4_2) return;
    as_.Movq(tmp, reinterpret_cast<intptr_t>(FpSubnormalBias(is_double)));
    as_.Movdqa(bias, {.base = tmp});
  }

  // Replace x with the subnormal mask. Only MOVMSKPD consumes the double
  // mask, so SSE2 can compare high dwords and use the bias register as scratch.
  void FpSubnormalMask(SimdRegister x, SimdRegister bias, Register tmp, bool is_double) {
    if (is_double && !host_platform::kHasSSE4_2) {
      SimdRegister test = AllocTempSimdReg();
      if (!success()) return;
      as_.Psllq(x, int8_t{1});
      as_.Psrlq(x, int8_t{1});
      as_.Pxor(bias, bias);
      as_.Pcmpeqd(bias, x);
      as_.Movdqa(test, bias);
      as_.Psllq(test, int8_t{32});
      as_.Pand(bias, test);
      as_.Movl(tmp, int32_t{0x00100000});
      as_.Movd(test, tmp);
      as_.Pshufd(test, test, int8_t{0});
      as_.Pcmpgtd(test, x);
      as_.Pandn(bias, test);
      as_.Movdqa(x, bias);
    } else if (is_double) {
      as_.Psllq(x, int8_t{1});
      as_.Paddq(x, bias);
      as_.Pcmpgtq(x, bias);
    } else {
      as_.Pslld(x, int8_t{1});
      as_.Paddd(x, bias);
      as_.Pcmpgtd(x, bias);
    }
  }

  void RecordFpDenormalMask(Register mask) {
    as_.Addl(mask, int32_t{127});  // A nonempty mask carries into IDC.
    as_.Andl(mask, int32_t{1 << 7});
    as_.Orl({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.emulated_fpsr)}, mask);
  }

  // DAZ flushes the inputs but leaves no IDC in MXCSR. Only the FZ
  // path needs this check. Skip it while IDC is already set.
  void RecordFpInputDenormals(SimdRegister n, SimdRegister m, bool is_double, int lanes) {
    Register mask = AllocTempReg();
    Register other = AllocTempReg();
    SimdRegister x = AllocTempSimdReg();
    SimdRegister bias = AllocTempSimdReg();
    if (!success()) return;
    auto* done = as_.MakeLabel();
    as_.Testb({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr) + 3}, int8_t{1});
    as_.Jcc(Condition::kZero, *done);
    as_.Testb({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.emulated_fpsr)}, int8_t{-128});
    as_.Jcc(Condition::kNotZero, *done);
    as_.Movdqa(x, n);
    const bool pack = n != m && lanes * (is_double ? 8 : 4) <= 8;
    if (pack) {
      if (!is_double && lanes == 1) as_.Punpckldq(x, m);
      else as_.Punpcklqdq(x, m);
      lanes *= 2;
    }
    LoadFpSubnormalBias(bias, mask, is_double);
    FpSubnormalMask(x, bias, mask, is_double);
    if (!success()) return;
    if (is_double) as_.Movmskpd(mask, x);
    else as_.Movmskps(mask, x);
    if (n != m && !pack) {
      as_.Movdqa(x, m);
      FpSubnormalMask(x, bias, other, is_double);
      if (!success()) return;
      if (is_double) as_.Movmskpd(other, x);
      else as_.Movmskps(other, x);
      as_.Orl(mask, other);
    }
    as_.Testl(mask, (1 << lanes) - 1);
    as_.Jcc(Condition::kZero, *done);
    as_.Orl({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.emulated_fpsr)}, int32_t{1 << 7});
    as_.Bind(done);
  }

  void FpCompare(const Decoder::FpCompareArgs& args) {
    // FCMP Sn, Sm / FCMP Dn, Dm / FCMP Hn, Hm: compare and set NZCV flags.
    if (args.ftype == 0b10) { Undefined(); return; }
    if (args.ftype == 0b11 && !host_platform::kHasF16C) { success_ = false; return; }
    bool is_double = (args.ftype == 0b01);
    bool is_half = (args.ftype == 0b11);

    int32_t src_n_off = VRegOffset(args.rn);
    int32_t src_m_off = VRegOffset(args.rm);

    SimdRegister xmm_n = AllocTempSimdReg();
    if (!success()) { return; }
    SimdRegister xmm_m = AllocTempSimdReg();
    if (!success()) { return; }

    // With the operands swapped, some conditions become a single x86 one.
    const auto tested = NextTestedCondition(pc_ + 4);
    const bool swapped = tested && PrefersSwappedCompare(*tested);
    if (is_half) {
      LoadHalfCompareInputs(xmm_n, xmm_m, src_n_off, src_m_off, args.with_zero);
      if (!success()) return;
    } else {
      const unsigned bytes = is_double ? 8 : 4;
      if (args.with_zero) {
        if (CanForwardFp(args.rn, 16)) {
          const SimdRegister value = ForwardedFp();
          if (value == xmm_m) std::swap(xmm_n, xmm_m);
          if (value != xmm_n) as_.Movaps(xmm_n, value);
        } else if (is_double) {
          as_.Movsd(xmm_n, {.base = Assembler::rbp, .disp = src_n_off});
        } else {
          as_.Movss(xmm_n, {.base = Assembler::rbp, .disp = src_n_off});
        }
        as_.Pxor(xmm_m, xmm_m);
      } else {
        LoadFpBinary(xmm_n, xmm_m, args.rn, args.rm, bytes);
      }
    }
    if (!is_half) {
      RecordFpInputDenormals(xmm_n, args.with_zero ? xmm_n : xmm_m, is_double, 1);
      if (!success()) return;
    }
    if (swapped) std::swap(xmm_n, xmm_m);
    EmitFpCompare(xmm_n, xmm_m, is_double, args.signal_nans);

    // Both set ZF, PF and CF and clear SF and OF, which is not the integer layout.
    SetHostNzcv(swapped ? NzcvKind::kFpSwapped : NzcvKind::kFp);
  }

  // FCCMP / FCCMPE: compare as FCMP does if cond holds, else set NZCV to an
  // immediate.
  //
  // ftype 00 (S), 01 (D) and 11 (H, Armv8.2-FP16) are all encoded; 10 is
  // reserved.  FP16 widens both operands to FP32 via F16C, matching
  // FpCompare; without host F16C the region bails to the interpreter.
  void FpConditionalCompare(const Decoder::FpConditionalCompareArgs& args) {
    if (args.ftype == 0b10) { Undefined(); return; }
    if (args.ftype == 0b11 && !host_platform::kHasF16C) { success_ = false; return; }
    const bool is_double = (args.ftype == 0b01);
    const bool is_half = (args.ftype == 0b11);

    SimdRegister xmm_n = AllocTempSimdReg();
    if (!success()) { return; }
    SimdRegister xmm_m = AllocTempSimdReg();
    if (!success()) { return; }
    Register imm_reg = AllocTempReg();
    if (imm_reg == no_register) { success_ = false; return; }

    const int32_t src_n_off = VRegOffset(args.rn);
    const int32_t src_m_off = VRegOffset(args.rm);
    const int32_t flags_off = offsetof(ThreadState, cpu.flags);

    // ARM NZCV layout matches CPUState::kFlag{Negative,Zero,Carry,Overflow}:
    //   N = bit 15, Z = bit 14, C = bit 8, V = bit 0.
    const int32_t imm_flags =
        ((args.nzcv & 0b1000) ? CPUState::kFlagNegative : 0) |
        ((args.nzcv & 0b0100) ? CPUState::kFlagZero : 0) |
        ((args.nzcv & 0b0010) ? CPUState::kFlagCarry : 0) |
        ((args.nzcv & 0b0001) ? CPUState::kFlagOverflow : 0);

    // An arbitrary immediate is not always the outcome of a UCOMIS, so the
    // result of either path goes to memory. PrepareNzcv has stored the
    // incoming flags there as well.
    CHECK(!HasHostNzcv());
    Assembler::Label* done = as_.MakeLabel();
    Assembler::Label* not_met = as_.MakeLabel();
    EmitJumpIfCondNotMet(args.cond, *not_met);

    // The condition holds: compare.
    if (is_double) {
      as_.Movsd(xmm_n, {.base = Assembler::rbp, .disp = src_n_off});
      as_.Movsd(xmm_m, {.base = Assembler::rbp, .disp = src_m_off});
    } else if (is_half) {
      LoadHalfCompareInputs(xmm_n, xmm_m, src_n_off, src_m_off, /*with_zero=*/false);
      if (!success()) return;
    } else {
      as_.Movss(xmm_n, {.base = Assembler::rbp, .disp = src_n_off});
      as_.Movss(xmm_m, {.base = Assembler::rbp, .disp = src_m_off});
    }
    if (!is_half) {
      RecordFpInputDenormals(xmm_n, xmm_m, is_double, 1);
      if (!success()) return;
    }
    EmitFpCompare(xmm_n, xmm_m, is_double, args.signal_nans);
    SetHostNzcv(NzcvKind::kFp);
    StoreHostNzcv();
    nzcv_ = {};
    as_.Jmp(*done);

    as_.Bind(not_met);
    as_.Movl(imm_reg, imm_flags);
    as_.Movw({.base = Assembler::rbp, .disp = flags_off}, imm_reg);
    as_.Bind(done);
  }

  // URECPE / URSQRTE estimate tables. The result of these
  // unsigned integer reciprocal / reciprocal-sqrt estimates is a pure function
  // of the 9-bit field (a>>23)&0x1FF (the saturation condition — top bit clear
  // for URECPE, top two bits clear for URSQRTE — is encoded in that field's
  // high bits), so a 512-entry table per op lets the JIT do a per-lane lookup
  // that bit-matches the interpreter's UnsignedRecipEstimate/RSqrtEstimate.
  static constexpr std::array<uint32_t, 512> BuildUnsignedEstimateTable(bool is_rsqrt) {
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
  static const uint32_t* UnsignedEstimateTable(bool is_rsqrt) {
    static constexpr auto kRecpe = BuildUnsignedEstimateTable(false);
    static constexpr auto kRsqrte = BuildUnsignedEstimateTable(true);
    return (is_rsqrt ? kRsqrte : kRecpe).data();
  }

