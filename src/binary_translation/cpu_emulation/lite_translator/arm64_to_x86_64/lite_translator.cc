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

#include "lite_translator.h"

#include <bit>
#include <cstddef>
#include <cstdint>
#include <utility>

#include "berberis/base/checks.h"
#include "berberis/base/macros.h"
#include "berberis/base/config_globals.h"
#include "berberis/code_gen_lib/code_gen_lib.h"
#include "berberis/runtime_primitives/indirect_call_profile.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/runtime_primitives/platform.h"

namespace berberis {

using Register = LiteTranslator::Register;
using Condition = LiteTranslator::Condition;

//
// Region exit methods.
//

// Process two S lanes at a time as exact binary64 products. Both pairs
// are checked before narrowing: a single exceptional lane takes the slow
// path with all inputs (even an aliased multiplier) still intact.
void LiteTranslator::EmitFmaVectorSingle(uint32_t args) {
  const unsigned rd = args & 31;
  const unsigned rn = (args >> 5) & 31;
  const unsigned rm = (args >> 10) & 31;
  const unsigned lane = (args >> 22) & 3;
  const bool four = ((args >> 24) & 3) == 2;
  const bool indexed = args & (1u << 26);
  const bool subtract = args & (1u << 20);
  auto first = AllocTempSimdReg();
  auto second = AllocTempSimdReg();
  auto n = AllocTempSimdReg();
  auto m = AllocTempSimdReg();
  auto test = AllocTempSimdReg();
  auto constant = AllocTempSimdReg();
  if (!success()) return;
  auto* slow = as_.MakeLabel();
  auto* resume = as_.MakeLabel();
  fma_slow_paths_.push_back({slow, resume, args, CaptureCallerSavedRegs()});
  as_.Movl(as_.rax, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
  as_.Testl(as_.rax, int32_t{1 << 24});
  as_.Jcc(Condition::kNotZero, *slow);

  // CVTPS2PD reads exactly the low 64 bits. For .2S, never convert
  // the unused upper half: it may contain signalling NaNs.
  if (indexed) {
    as_.Movss(m, {.base = as_.rbp, .disp = VRegOffset(rm) + static_cast<int32_t>(lane * 4)});
    as_.Pshufd(m, m, int8_t{0});
    as_.Cvtps2pd(m, m);
  }
  auto pair = [&](SimdRegister acc, int32_t offset) {
    as_.Cvtps2pd(n, {.base = as_.rbp, .disp = VRegOffset(rn) + offset});
    if (!indexed) {
      as_.Cvtps2pd(m, {.base = as_.rbp, .disp = VRegOffset(rm) + offset});
    }
    as_.Mulpd(n, m);
    as_.Cvtps2pd(acc, {.base = as_.rbp, .disp = VRegOffset(rd) + offset});
    if (subtract)
      as_.Subpd(acc, n);
    else
      as_.Addpd(acc, n);
  };
  pair(first, 0);
  if (four) pair(second, 8);

  // Group the low and high words of each sum respectively. For .2S
  // duplicate the two active lanes for the integer tests only.
  as_.Movdqa(n, first);
  as_.Shufps(n, four ? second : first, static_cast<int8_t>(0x88));
  as_.Movdqa(m, first);
  as_.Shufps(m, four ? second : first, static_cast<int8_t>(0xdd));
  // A midpoint is a 1 followed by 28 zeroes in the low 29 bits.
  as_.Pslld(n, int8_t{3});
  as_.Pcmpeqd(constant, constant);
  as_.Pslld(constant, int8_t{31});
  as_.Pcmpeqd(n, constant);

  // Exponents 898..1150 (and exact zero) are safe to narrow.
  // Subtract 898 and toggle the sign bit for an unsigned comparison.
  // Any nonzero sum of three finite binary32 operands is a normal double.
  as_.Pslld(m, int8_t{1});
  as_.Psrld(m, int8_t{21});
  as_.Pxor(test, test);
  as_.Pcmpeqd(test, m);
  auto splat = [&](uint32_t value) {
    as_.Movl(as_.rax, static_cast<int32_t>(value));
    as_.Movd(constant, as_.rax);
    as_.Pshufd(constant, constant, int8_t{0});
  };
  splat(0x80000000u - 898);
  as_.Paddd(m, constant);
  splat(0x80000000u + 1150 - 898);
  as_.Pcmpgtd(m, constant);
  as_.Pandn(test, m);
  as_.Por(test, n);
  as_.Movmskps(as_.rax, test);
  as_.Testl(as_.rax, as_.rax);
  as_.Jcc(Condition::kNotZero, *slow);

  as_.Cvtpd2ps(first, first);
  if (four) {
    as_.Cvtpd2ps(second, second);
    as_.Punpcklqdq(first, second);
  }
  StoreVReg(rd, first);
  as_.Bind(resume);
}

// A binary32 product always fits exactly in binary64. With round-to-nearest,
// narrowing its binary64 sum is safe for normal binary32 results except at a
// binary32 midpoint. With directed rounding, rounding twice in the same
// direction is exact. Route ties and exceptional cases through the full
// implementation before modifying any input. Zero from exact cancellation
// needs no adjustment (including the sign under directed rounding).
void LiteTranslator::EmitFmaSingle(uint32_t args) {
  if (host_platform::kHasFMA) {
    EmitFmaSingleHost(args);
    return;
  }
  const unsigned size = (args >> 24) & 3;
  const bool negate_addend = args & (1u << 21);
  if (size != 0) {
    EmitFmaVectorSingle(args);
    return;
  }
  if (negate_addend) {
    CallFmaSingle(args, CaptureCallerSavedRegs());
    return;
  }

  const unsigned rd = args & 31;
  const unsigned rn = (args >> 5) & 31;
  const unsigned rm = (args >> 10) & 31;
  const unsigned ra = (args >> 15) & 31;
  const unsigned rm_lane = (args >> 22) & 3;
  const bool subtract = args & (1u << 20);

  auto n = AllocTempSimdReg();
  auto m = AllocTempSimdReg();
  auto a = AllocTempSimdReg();
  auto bits = AllocTempReg();
  if (!success()) return;
  auto* slow = as_.MakeLabel();
  auto* resume = as_.MakeLabel();
  auto* narrow = as_.MakeLabel();
  fma_slow_paths_.push_back({slow, resume, args, CaptureCallerSavedRegs()});

  // Consume at most one forwarded low lane, before changing any XMM.
  // Aliased operands still have their original values in ThreadState.
  SimdRegister forwarded = no_simd_register;
  if (CanForwardFp(rn, 16))
    forwarded = n;
  else if (rm_lane == 0 && CanForwardFp(rm, 16))
    forwarded = m;
  else if (CanForwardFp(ra, 16))
    forwarded = a;

  // DAZ discards inputs silently. Let the helper set IDC, handle
  // underflow before rounding and preserve sticky flags under FPCR.FZ.
  as_.Movl(as_.rax, {.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr)});
  as_.Testl(as_.rax, int32_t{1 << 24});
  as_.Jcc(Condition::kNotZero, *slow);

  if (forwarded != no_simd_register) as_.Cvtss2sd(forwarded, ForwardedFp());
  if (forwarded != n) as_.Cvtss2sd(n, {.base = as_.rbp, .disp = VRegOffset(rn)});
  if (rn == rm && rm_lane == 0) {
    as_.Mulsd(n, n);
  } else {
    if (forwarded != m) {
      as_.Cvtss2sd(m,
                   {.base = as_.rbp, .disp = VRegOffset(rm) + static_cast<int32_t>(rm_lane * 4)});
    }
    as_.Mulsd(n, m);
  }
  if (forwarded != a) as_.Cvtss2sd(a, {.base = as_.rbp, .disp = VRegOffset(ra)});
  if (subtract)
    as_.Subsd(a, n);
  else
    as_.Addsd(a, n);

  // 53 - 24 = 29 discarded bits. At a midpoint these are 1 followed
  // by 28 zeroes. Also check that the exponent fits a normal single.
  as_.Movq(bits, a);
  as_.Movl(as_.rax, bits);
  as_.Andl(as_.rax, int32_t{0x1fffffff});
  as_.Cmpl(as_.rax, int32_t{0x10000000});
  as_.Jcc(Condition::kZero, *slow);
  as_.Shlq(bits, int8_t{1});
  as_.Jcc(Condition::kZero, *narrow);
  as_.Shrq(bits, int8_t{53});
  // Also exclude the smallest normal exponent. A negative residual
  // at its lower boundary may need to raise underflow before rounding.
  as_.Subl(bits, int32_t{1023 - 125});
  as_.Cmpl(bits, int32_t{127 + 125});
  as_.Jcc(Condition::kAbove, *slow);
  as_.Bind(narrow);
  as_.Pxor(m, m);
  as_.Cvtsd2ss(m, a);
  StoreFpResult(rd, m, 4, fma_slow_paths_.size());
  as_.Bind(resume);
}

namespace {

// 2 * bits - 1 - 2 * FLT_MIN is at most kFmaPlainMax for a normal result above FLT_MIN or an
// infinity, and kFmaZero for a zero. The vector test has only a signed compare: flip the top bit.
constexpr uint32_t kFmaBias = 2 * 0x0080'0000u + 1;
constexpr uint32_t kFmaPlainMax = 2 * 0x7f80'0000u - kFmaBias;
constexpr uint32_t kFmaZero = 0u - kFmaBias;
constexpr uint32_t kFmaVectorBias = 0x8000'0000u - kFmaBias;
constexpr uint32_t kFmaVectorMax = kFmaPlainMax ^ 0x8000'0000u;
alignas(16) constexpr uint32_t kFmaVectorTest[] = {
    kFmaVectorBias, kFmaVectorBias, kFmaVectorBias, kFmaVectorBias,
    kFmaVectorMax,  kFmaVectorMax,  kFmaVectorMax,  kFmaVectorMax};

}  // namespace

// FMA3 rounds once, in the mode MXCSR takes from FPCR.RMode, so its result and flags are Arm's
// except when the result is
// - a NaN: Arm chooses and signs NaNs differently, and signals Inf * 0 + QNaN;
// - nonzero and at most the smallest normal: Arm detects tininess before rounding, x86 after it.
// Those leave for the helper, before anything the instruction reads has changed. The trial has
// raised only flags that Arm raises as well. FPCR.FZ is the helper's too: it records IDC and
// flushes before rounding. One comparison finds the special results; it also finds zeros, which
// are right as they are, so the out-of-line code sends those back.
void LiteTranslator::EmitFmaSingleHost(uint32_t args) {
  const unsigned rd = args & 31;
  const unsigned rn = (args >> 5) & 31;
  const unsigned rm = (args >> 10) & 31;
  const unsigned ra = (args >> 15) & 31;
  const bool subtract = args & (1u << 20);
  const bool negate_addend = args & (1u << 21);
  const unsigned lane = (args >> 22) & 3;
  const unsigned size = (args >> 24) & 3;
  const bool indexed = args & (1u << 26);
  const bool scalar = size == 0;
  const unsigned bytes = scalar ? 4 : size * 8;

  auto a = AllocTempSimdReg();
  auto n = AllocTempSimdReg();
  auto m = AllocTempSimdReg();
  auto t = scalar ? no_simd_register : AllocTempSimdReg();
  if (!success()) return;

  // At most one source can still be in the register the previous instruction left it in. The
  // addend keeps its upper lanes, so there they have to be zero. A wider Vn or Vm would only
  // matter for .2S, whose unused lanes must not raise flags.
  const unsigned source_bytes = scalar ? 16 : bytes;
  auto* forwarded = CanForwardFp(ra, bytes)                              ? &a
                    : CanForwardFp(rn, source_bytes)                     ? &n
                    : !indexed && lane == 0 && CanForwardFp(rm, source_bytes) ? &m
                                                                         : nullptr;
  if (forwarded != nullptr) {
    const auto value = ForwardedFp();
    // Rename the temporaries instead of copying when one of them has it.
    auto* holder = value == a ? &a : value == n ? &n : value == m ? &m : value == t ? &t : nullptr;
    if (holder != nullptr) {
      std::swap(*holder, *forwarded);
    } else {
      as_.Movaps(*forwarded, value);
    }
  }

  auto* suspect = as_.MakeLabel();
  auto* helper = as_.MakeLabel();
  auto* store = as_.MakeLabel();
  auto* resume = as_.MakeLabel();
  const int32_t fz_byte = offsetof(ThreadState, cpu.cached_fpcr) + 3;
  as_.Testb({.base = as_.rbp, .disp = fz_byte}, int8_t{1});
  as_.Jcc(Condition::kNotZero, *helper);

  auto load = [&](SimdRegister dst, unsigned v, unsigned offset, unsigned width) {
    const Assembler::Operand from{.base = as_.rbp,
                                  .disp = VRegOffset(v) + static_cast<int32_t>(offset)};
    if (width == 4) {
      as_.Movss(dst, from);
    } else if (width == 8) {
      as_.Movsd(dst, from);
    } else {
      as_.Movdqu(dst, from);
    }
  };
  if (forwarded != &a) load(a, ra, 0, bytes);
  if (forwarded != &n) load(n, rn, 0, bytes);
  // Only full vectors can consume all four lanes from the context. Keep
  // narrow loads zero-extending so unused lanes cannot raise FP exceptions.
  const bool memory_m = !indexed && bytes == 16 && forwarded != &m;
  const Assembler::Operand vm{.base = as_.rbp,
                              .disp = VRegOffset(rm) + static_cast<int32_t>(lane * 4)};
  if (indexed && bytes == 16) {
    as_.Vbroadcastss(m, vm);
  } else if (indexed) {
    load(m, rm, lane * 4, 4);
    as_.Pshufd(m, m, int8_t{0b01'01'00'00});
  } else if (!memory_m && forwarded != &m) {
    load(m, rm, lane * 4, bytes);
  }
  if (scalar) {
    if (!subtract && !negate_addend) {
      as_.Vfmadd231ss(a, n, m);
    } else if (!negate_addend) {
      as_.Vfnmadd231ss(a, n, m);
    } else if (subtract) {
      as_.Vfnmsub231ss(a, n, m);
    } else {
      as_.Vfmsub231ss(a, n, m);
    }
    as_.Movd(as_.rax, a);
    as_.Leal(as_.rax,
             {.base = as_.rax,
              .index = as_.rax,
              .scale = Assembler::kTimesOne,
              .disp = static_cast<int32_t>(0u - kFmaBias)});
    as_.Cmpl(as_.rax, static_cast<int32_t>(kFmaPlainMax));
    as_.Jcc(Condition::kAbove, *suspect);
  } else {
    if (memory_m) {
      if (subtract) {
        as_.Vfnmadd231ps(a, n, vm);
      } else {
        as_.Vfmadd231ps(a, n, vm);
      }
    } else if (subtract) {
      as_.Vfnmadd231ps(a, n, m);
      // 0 - 0 * 0 is -0 when rounding down.
      if (bytes == 8) MaskLow64(a);
    } else {
      as_.Vfmadd231ps(a, n, m);
    }
    as_.Vpaddd(t, a, a);
    as_.Movq(as_.rax, reinterpret_cast<int64_t>(kFmaVectorTest));
    as_.Paddd(t, {.base = as_.rax});
    as_.Pcmpgtd(t, {.base = as_.rax, .disp = 16});
    as_.Movmskps(as_.rax, t);
    as_.Testl(as_.rax, bytes == 16 ? int32_t{0b1111} : int32_t{0b0011});
    as_.Jcc(Condition::kNotZero, *suspect);
  }
  as_.Bind(store);
  fma_slow_paths_.push_back({helper, resume, args, CaptureCallerSavedRegs()});
  auto& path = fma_slow_paths_.back();
  path.suspect = suspect;
  path.store = store;
  path.result = a;
  path.scratch = n;
  path.zero = m;
  path.special = t;
  StoreFpResult(rd, a, bytes, fma_slow_paths_.size());
  as_.Bind(resume);
}

// Out-of-line part of EmitFmaSingleHost: go back if the special results were only zeros.
void LiteTranslator::EmitFmaSuspect(const FmaSlowPath& path) {
  as_.Bind(path.suspect);
  if (path.special == no_simd_register) {
    as_.Cmpl(as_.rax, static_cast<int32_t>(kFmaZero));
  } else {
    as_.Vpaddd(path.scratch, path.result, path.result);
    as_.Pxor(path.zero, path.zero);
    as_.Pcmpeqd(path.scratch, path.zero);
    as_.Pandn(path.scratch, path.special);
    as_.Movmskps(as_.rax, path.scratch);
    as_.Testl(as_.rax, ((path.args >> 24) & 3) == 2 ? int32_t{0b1111} : int32_t{0b0011});
  }
  as_.Jcc(Condition::kEqual, *path.store);
}

// A later instruction may promote a different temporary to the same guest
// register. Record the physical caller-saved registers at the FMA, including
// read-only inputs, before deferring the helper call to the end of the region.
LiteTranslator::CallerSavedRegs LiteTranslator::CaptureCallerSavedRegs() {
  CallerSavedRegs saved;
  for (uint32_t left = gp_maintainer_.mapped(); left != 0; left &= left - 1) {
    Register reg = gp_maintainer_.GetMapped(std::countr_zero(left));
    if (reg != as_.rbx && reg != as_.r12 && reg != as_.r13 && reg != as_.r14 && reg != as_.r15) {
      saved.set(reg.GetPhysicalIndex());
    }
  }
  return saved;
}

void LiteTranslator::CallFmaSingle(uint32_t args, CallerSavedRegs saved) {
  CallFpHelper(RunFmaSingle, args, saved);
}

void LiteTranslator::EmitFpEstimate(uint32_t args) {
  CallFpHelper(RunFpEstimate, args, CaptureCallerSavedRegs());
}

void LiteTranslator::CallFpHelper(void (*helper)(ThreadState*, uint32_t),
                                  uint32_t args,
                                  CallerSavedRegs saved) {
  for (auto reg : kAllocatableRegisters<Register>) {
    if (saved.test(reg.GetPhysicalIndex())) as_.Push(reg);
  }
  // RSP is aligned for a SysV call at JIT entry.
  const int32_t padding = (saved.count() & 1) ? 8 : 0;
  if (padding != 0) as_.Subq(as_.rsp, padding);
  as_.Movq(as_.rdi, as_.rbp);
  as_.Movl(as_.rsi, static_cast<int32_t>(args));
  as_.Call(reinterpret_cast<const void*>(helper));
  if (padding != 0) as_.Addq(as_.rsp, padding);
  for (unsigned i = GpRegAllocator::kNumRegister; i-- > 0;) {
    const auto reg = kAllocatableRegisters<Register>[i];
    if (saved.test(reg.GetPhysicalIndex())) as_.Pop(reg);
  }
}

void LiteTranslator::ExitGeneratedCode(GuestAddr target) {
  StoreMappedRegs();
  as_.Movq(as_.rax, target);
  EmitExitGeneratedCode(&as_, as_.rax);
}

void LiteTranslator::Svc(uint16_t imm) {
  UNUSED(imm);
  // Translate the syscall inline rather than bailing to the interpreter. A
  // success_=false bail would end the region BEFORE the SVC, mark the SVC PC
  // kInterpreted, and route every syscall through a dispatcher round-trip plus
  // an interpreter batch — costly on the hot path since real apps issue
  // syscalls constantly (futex, ioctl, binder, IO).
  //
  // RunGuestSyscall reads and writes the guest register file in ThreadState
  // directly (x8 = number, x0-x5 = args, x0 = result) and may run a guest
  // signal handler, so flush the mapped guest registers first, exactly as a
  // region exit does. EmitSyscall then stamps
  // insn_addr, calls RunGuestSyscall, and direct-dispatches to pc+4, so this
  // ends the region (like Branch). It does NOT exit to the SVC's own PC, which
  // is what made an earlier attempt loop forever.
  StoreMappedRegs();
  is_region_end_reached_ = true;
  EmitSyscall(&as_, GetInsnAddr());
}

void LiteTranslator::PendingStlrFence() {
  EmitPendingFenceIfNeeded(&as_);
}

// IC IVAU, Xt: invalidate the translation cache for self-modified code. Code that
// has just been unpacked is cleared line by line, so avoid the way through the
// interpreter. But end the region: the code behind may be what has changed, or
// what another thread has changed and told this one about.
void LiteTranslator::IcIvau(uint8_t rt) {
  if (rt == 31) return;
  Register addr = GetReg(rt);
  if (!success()) return;
  StoreMappedRegs();
  is_region_end_reached_ = true;
  // RSP is aligned for a SysV call at JIT entry.
  as_.Movq(as_.rdi, addr);
  // It takes locks. HandleHostSignal must not look for recovery code meanwhile, which takes others.
  constexpr Assembler::Operand kResidence{.base = Assembler::rbp,
                                          .disp = offsetof(ThreadState, residence)};
  as_.Movb(kResidence, int8_t{kOutsideGeneratedCode});
  as_.Call(reinterpret_cast<const void*>(RunIcIvau));
  as_.Movb(kResidence, int8_t{kInsideGeneratedCode});
  ExitRegionWithStoredRegs(GetInsnAddr() + 4);
}

// The hot path is a straight line of IEEE widenings. Each side path starts
// at the first mode test and resumes after the last full register store.
void LiteTranslator::EmitFcvtFromHalf(HalfDest kind, uint8_t rd, uint8_t rn) {
  auto scratch = AllocTempReg();
  auto x = AllocTempSimdReg();
  auto mask = AllocTempSimdReg();
  auto constant = AllocTempSimdReg();
  if (!success()) return;

  // Temp mappings are released after every guest instruction. Only share
  // a path if all four registers have just been reserved again and nothing
  // was emitted since the preceding conversion.
  auto* path = half_widen_paths_.empty() ? nullptr : &half_widen_paths_.back();
  if (!path || path->next_pc != pc_ || path->end_offset != as_.pc() ||
      path->count == path->ops.size() || path->scratch != scratch || path->x != x ||
      path->mask != mask || path->constant != constant) {
    auto* entry = as_.MakeLabel();
    as_.Testb({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr) + 3},
              int8_t{(half_convert::kAhp | half_convert::kDn) >> 24});
    as_.Jcc(Condition::kNotZero, *entry);
    half_widen_paths_.push_back({entry, nullptr, scratch, x, mask, constant, 0, 0, 0, {}});
    path = &half_widen_paths_.back();
  }

  HalfWiden op{kind, rd, rn};
  path->ops[path->count++] = op;
  EmitHalfWiden(*path, op, HalfMode::kIeee);
  path->resume = as_.MakeLabel();
  as_.Bind(path->resume);
  path->next_pc = pc_ + 4;
  path->end_offset = as_.pc();
}

void LiteTranslator::EmitHalfWiden(const HalfWidenPath& path, HalfWiden op, HalfMode mode) {
  auto x = path.x;
  auto mask = path.mask;
  // Read in guest order, including when an earlier result is a later source.
  const bool scalar = op.kind == HalfDest::kSingle || op.kind == HalfDest::kDouble;
  const Assembler::Operand src{.base = as_.rbp,
                               .disp = VRegOffset(op.rn) + (op.kind == HalfDest::kHigh ? 8 : 0)};
  if (scalar) {
    as_.Pxor(x, x);
    as_.Pinsrw(x, src, int8_t{0});
  }
  if (mode == HalfMode::kAlternative) {
    // Shift exponents 16..31 down to 8..23 before F16C, then restore
    // those eight units. The low halfwords widen exactly even with FZ16.
    if (!scalar) as_.Movq(x, src);
    as_.Movdqa(mask, x);
    as_.Pand(mask, path.constant);
    as_.Psrlw(mask, int8_t{1});
    as_.Psubw(x, mask);
    as_.Vcvtph2ps(x, x);
    as_.Punpcklwd(mask, mask);
    as_.Pslld(mask, int8_t{13});
    as_.Paddd(x, mask);
  } else {
    if (scalar) as_.Vcvtph2ps(x, x);
    else as_.Vcvtph2ps(x, src);
    if (mode == HalfMode::kDefaultNan) {
      // Preserve the invalid exception raised by converting an sNaN.
      as_.Movdqa(mask, x);
      as_.Cmpunordps(mask, x);
      if (host_platform::kHasAVX) {
        as_.Vblendvps(x, x, path.constant, mask);
      } else {
        as_.Pxor(x, path.constant);
        as_.Pandn(mask, x);
        as_.Pxor(mask, path.constant);
        as_.Movdqa(x, mask);
      }
    }
  }
  if (op.kind == HalfDest::kDouble) as_.Cvtps2pd(x, x);  // Lane 1 is +0.
  StoreVReg(op.rd, x);
}

void LiteTranslator::EmitHalfWidenSlowPath(const HalfWidenPath& path) {
  using Masks = half_convert::WidenMasks;
  auto* alt = as_.MakeLabel();
  as_.Bind(path.entry);
  as_.Movq(path.scratch, reinterpret_cast<intptr_t>(&half_convert::kWidenMasks));
  as_.Testb({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr) + 3},
            int8_t{half_convert::kAhp >> 24});
  as_.Jcc(Condition::kNotZero, *alt);
  auto emit = [&](HalfMode mode, int32_t offset) {
    as_.Movdqa(path.constant, {.base = path.scratch, .disp = offset});
    for (size_t i = 0; i < path.count; ++i) EmitHalfWiden(path, path.ops[i], mode);
    as_.Jmp(*path.resume);
  };
  emit(HalfMode::kDefaultNan, offsetof(Masks, nan));
  as_.Bind(alt);
  emit(HalfMode::kAlternative, offsetof(Masks, high_bit));
}

// Lite has no interior entries. Consecutive unconditional comparisons of
// the same shape can share one check, including a scalar pair separated by
// an integer select. Read the original operands from ThreadState and end
// the group before a comparison needs an earlier result.
void LiteTranslator::CheckFpCompareInputs(uint8_t rn,
                                           uint8_t rm,
                                           std::optional<uint8_t> rd,
                                           SimdRegister n,
                                           SimdRegister m,
                                           bool is_double,
                                           int lanes) {
  // The SSE2 double check allocates another temporary during emission.
  if (is_double && !host_platform::kHasSSE4_2) {
    RecordFpInputDenormals(n, rn == rm ? n : m, true, lanes);
    return;
  }
  uint32_t inputs = (1u << rn) | (1u << rm);
  auto* path = compare_idc_paths_.empty() ? nullptr : &compare_idc_paths_.back();
  if (!path || path->next_pc != pc_ || path->count == 8 ||
      path->is_double != is_double || path->lanes != lanes || (path->written & inputs)) {
    auto mask = AllocTempReg();
    auto x = AllocTempSimdReg();
    auto bias = AllocTempSimdReg();
    auto any = AllocTempSimdReg();
    if (!success()) return;
    auto* entry = as_.MakeLabel();
    auto* resume = as_.MakeLabel();
    as_.Testb({.base = as_.rbp, .disp = offsetof(ThreadState, cpu.cached_fpcr) + 3}, int8_t{1});
    as_.Jcc(Condition::kNotZero, *entry);
    as_.Bind(resume);
    compare_idc_paths_.push_back({entry, resume, mask, x, bias, any, is_double, lanes});
    path = &compare_idc_paths_.back();
  }
  path->next_pc = pc_ + 4;
  path->crossed_select = false;
  ++path->count;
  path->sources |= inputs;
  if (rd) path->written |= 1u << *rd;
}

void LiteTranslator::EmitCompareIdcPath(const CompareIdcPath& path) {
  as_.Bind(path.entry);
  const Assembler::Operand fpsr{.base = as_.rbp, .disp = offsetof(ThreadState, cpu.emulated_fpsr)};
  as_.Testb(fpsr, int8_t{-128});
  as_.Jcc(Condition::kNotZero, *path.resume);
  LoadFpSubnormalBias(path.bias, path.mask, path.is_double);
  auto sources = path.sources;
  auto take = [&] {
    int reg = std::countr_zero(sources);
    sources &= sources - 1;
    return reg;
  };
  const bool pack = path.lanes * (path.is_double ? 8 : 4) <= 8 && !std::has_single_bit(sources);
  bool first = true;
  while (sources) {
    int rn = take();
    LoadVReg(path.x, rn);
    if (pack) {
      // For an odd count, repeat the last active source.
      int rm = sources ? take() : rn;
      const Assembler::Operand other{.base = as_.rbp, .disp = VRegOffset(rm)};
      if (!path.is_double && path.lanes == 1) as_.Punpckldq(path.x, other);
      else as_.Punpcklqdq(path.x, other);
    }
    FpSubnormalMask(path.x, path.bias, path.mask, path.is_double);
    if (first) as_.Movdqa(path.any, path.x);
    else as_.Por(path.any, path.x);
    first = false;
  }
  if (path.is_double) as_.Movmskpd(path.mask, path.any);
  else as_.Movmskps(path.mask, path.any);
  const int lanes = pack ? 2 * path.lanes : path.lanes;
  as_.Testl(path.mask, (1 << lanes) - 1);
  as_.Jcc(Condition::kZero, *path.resume);
  as_.Orl(fpsr, int32_t{1 << 7});
  as_.Jmp(*path.resume);
}

void LiteTranslator::EmitRecoveryExits() {
  // Later instructions can rename guest registers.
  // Emit each exit using the mappings captured at that instruction.
  for (const auto& exit : recovery_exits_) {
    as_.Bind(exit.label);
    if (exit.locked_monitor != no_register) {
      as_.Movb(MonitorEntry(exit.locked_monitor), int8_t{0});
    }
    StoreMappedRegs(exit.modified);
      if (exit.interpret) {
      EmitInterpretInsn(&as_, exit.pc);
    } else {
      as_.Movq(as_.rax, exit.pc);
      EmitExitGeneratedCode(&as_, as_.rax);
    }
  }
  recovery_exits_.clear();
  for (const auto& fix : nan_sign_fixes_) {
    as_.Bind(fix.label);
    const int32_t v = VRegOffset(fix.v);
    // t1 = lanes equal to x86's default NaN (FP32 0xFFC00000, FP64 0xFFF8000000000000).
    as_.Pcmpeqd(fix.t1, fix.t1);
    if (fix.is_double) {
      as_.Psllq(fix.t1, int8_t{51});
      as_.Pcmpeqd(fix.t1, {.base = as_.rbp, .disp = v});
      as_.Pshufd(fix.t2, fix.t1, static_cast<int8_t>(0b10'11'00'01));  // both dwords of a lane must match
      as_.Pand(fix.t1, fix.t2);
      as_.Psllq(fix.t1, int8_t{63});
    } else {
      as_.Pslld(fix.t1, int8_t{22});
      as_.Pcmpeqd(fix.t1, {.base = as_.rbp, .disp = v});
      as_.Pslld(fix.t1, int8_t{31});
    }
    as_.Pandn(fix.t1, {.base = as_.rbp, .disp = v});  // their sign cleared: Arm's default NaN
    as_.Movdqu({.base = as_.rbp, .disp = v}, fix.t1);
    as_.Jmp(*fix.resume);
  }
  nan_sign_fixes_.clear();
  for (const auto& path : fma_slow_paths_) {
    if (path.suspect != nullptr) EmitFmaSuspect(path);
    as_.Bind(path.entry);
    CallFmaSingle(path.args, path.saved);
    if (path.reload != no_simd_register) LoadVReg(path.reload, path.args & 31);
    as_.Jmp(*path.resume);
  }
  fma_slow_paths_.clear();

  for (const auto& path : half_widen_paths_) EmitHalfWidenSlowPath(path);
  half_widen_paths_.clear();

  for (const auto& path : compare_idc_paths_) EmitCompareIdcPath(path);
  compare_idc_paths_.clear();

  for (const auto& path : ccmp_cold_paths_) {
    as_.Bind(path.entry);
    // RAX is reserved (not a guest mapping or a temporary), exactly as in
    // the inline immediate path. Always produce subtraction-style EFLAGS.
    EmitSetHostNzcvImmediate(0, /*invert_carry=*/true);
    as_.Jmp(*path.resume);
  }
  ccmp_cold_paths_.clear();
}

void LiteTranslator::FpNaNGuardSources(uint8_t rn, uint8_t rm, bool is_double, int lanes) {
  SimdRegister any = AllocTempSimdReg();
  SimdRegister x = AllocTempSimdReg();
  Register mask = AllocTempReg();
  if (!success()) return;
  // One comparison finds the NaNs of both sources. An inactive lane must not
  // raise the invalid flag for a signalling NaN.
  LoadFpBinary(any, x, rn, rm, lanes * (is_double ? 8 : 4));
  if (is_double) {
    as_.Cmpunordpd(any, x);
  } else {
    as_.Cmpunordps(any, x);
  }
  if (is_double) {
    as_.Movmskpd(mask, any);
  } else {
    as_.Movmskps(mask, any);
  }
  as_.Testl(mask, (1 << lanes) - 1);
  Assembler::Label* exit = as_.MakeLabel();
  as_.Jcc(Assembler::Condition::kNotZero, *exit);
  AddRecoveryExit(exit, /*interpret=*/true);
  FreeTempRegs();
}

void LiteTranslator::FpNaNGuardResult(uint8_t rd, bool is_double) {
  if (!success()) return;
  // Only a freshly committed scalar has zeroes outside the inspected
  // lane. UCOMIS is a quiet NaN test like CMPUNORD, without destroying
  // the value or reloading a just-stored guest register.
  if (last_fp_.guest == rd && last_fp_.next_pc == pc_ + 4 && last_fp_.end_offset == as_.pc() &&
      last_fp_.bytes == (is_double ? 8u : 4u) && !last_fp_.fma_path) {
    const auto value = last_fp_.xmm;
    auto scratch = no_simd_register;
    if (is_double) {
      // FSQRT can inherit a different temporary from the previous producer.
      scratch = AllocTempSimdReg();
      if (scratch == value) scratch = AllocTempSimdReg();
      if (!success()) return;
      as_.Ucomisd(value, value);
    } else {
      as_.Ucomiss(value, value);
    }
    auto* fix = as_.MakeLabel();
    auto* resume = as_.MakeLabel();
    as_.Jcc(Condition::kParityEven, *fix);
    as_.Bind(resume);
    // The stub leaves its corrected result in t1 and in Vd. Both paths
    // therefore agree on the register forwarded to the next instruction.
    nan_sign_fixes_.push_back({fix, resume, value, scratch, rd, is_double});
    last_fp_.end_offset = as_.pc();
    return;
  }
  SimdRegister x = AllocTempSimdReg();
  SimdRegister t2 = AllocTempSimdReg();  // for the stub only
  Register mask = AllocTempReg();
  if (!success()) return;
  LoadVReg(x, rd);
  if (is_double) {
    as_.Cmpunordpd(x, x);
    as_.Movmskpd(mask, x);
  } else {
    as_.Cmpunordps(x, x);
    as_.Movmskps(mask, x);
  }
  as_.Testl(mask, mask);
  Assembler::Label* fix = as_.MakeLabel();
  Assembler::Label* resume = as_.MakeLabel();
  as_.Jcc(Assembler::Condition::kNotZero, *fix);
  as_.Bind(resume);
  nan_sign_fixes_.push_back({fix, resume, x, t2, rd, is_double});
}

void LiteTranslator::ExitRegion(GuestAddr target) {
  StoreMappedRegs();
  ExitRegionWithStoredRegs(target);
}

void LiteTranslator::ExitRegionWithStoredRegs(GuestAddr target) {
  if (params_.allow_dispatch) {
    // Every loop has a backward or an indirect transfer, so checking those is enough.
    EmitDirectDispatch(&as_, target, /* check_pending_signals */ target <= GetInsnAddr());
  } else {
    as_.Movq(as_.rax, target);
    EmitExitGeneratedCode(&as_, as_.rax);
  }
}

void LiteTranslator::EmitLoopHead(const LoopEntryState& state) {
  CHECK(loop_head_ == nullptr);
  for (uint32_t left = state.mapped; left != 0; left &= left - 1) {
    const int i = std::countr_zero(left);
    // The first pass held all these mappings at once, at its end, with no
    // temps live, so the pool fits them here too.
    auto [mapped_reg, is_new_mapping] = GetMappedRegisterOrMap(i);
    CHECK(success());
    CHECK(is_new_mapping);
    int32_t offset = offsetof(ThreadState, cpu.x[0]) + i * 8;
    as_.Movq(mapped_reg, {.base = Assembler::rbp, .disp = offset});
    if ((state.modified >> i) & 1) {
      gp_maintainer_.NoticeModified(i);
    }
  }
  loop_head_ = as_.MakeLabel();
  as_.Bind(loop_head_);
}

void LiteTranslator::ExitRegionOrLoop(GuestAddr target) {
  if (params_.allow_in_region_loops && target == start_pc_) {
    saw_self_back_edge_ = true;
    if (loop_head_ != nullptr && !mapped_after_loop_head_) {
      // Same check as the dispatch's (EmitDirectDispatch): with a signal
      // pending, fall through to the region exit, which returns to the
      // dispatcher to handle it.
      const int32_t offset = offsetof(ThreadState, pending_signals_status);
      as_.Cmpb({.base = Assembler::rbp, .disp = offset}, kPendingSignalsPresent);
      as_.Jcc(Condition::kNotEqual, *loop_head_);
    }
  }
  ExitRegion(target);
}

void LiteTranslator::ExitRegionIndirect(Register target, bool is_link) {
  StoreMappedRegs();
  // Dispatch copies the guest PC to RAX and can reuse target for the lookup.
  if (!params_.allow_dispatch) {
    EmitExitGeneratedCode(&as_, target);
    return;
  }
  if (is_link && !IsConfigFlagSet(kOptimizedInterRegionABI) &&
      !IsConfigFlagSet(kDisableLinkJumpsBetweenRegions)) {
    if (params_.enable_self_profiling && params_.indirect_call_profile_out) {
      auto*& profile = *params_.indirect_call_profile_out;
      if (!profile) {
        profile = AllocateIndirectCallProfile(GetInsnAddr());
      }
      if (profile && profile->branch_pc == GetInsnAddr()) {
        EmitProfiledIndirectDispatch(&as_, target, profile);
        return;
      }
    } else if (params_.indirect_call_profile) {
      auto [first, second] = params_.indirect_call_profile->PredictionsAt(GetInsnAddr());
      if (first) {
        EmitPredictedIndirectDispatch(&as_, target, first, second);
        return;
      }
    }
  }
  EmitIndirectDispatch(&as_, target);
}

//
// BranchCond: evaluate ARM64 condition code from stored NZCV flags.
//
// ARM64 NZCV flags are stored in ThreadState.cpu.flags as a uint16_t.
// On x86_64 host, the bit positions are:
//   N = bit 15 (CPUState::kFlagNegative)
//   Z = bit 14 (CPUState::kFlagZero)
//   C = bit 8  (CPUState::kFlagCarry)
//   V = bit 0  (CPUState::kFlagOverflow)
//
void LiteTranslator::BranchCond(Decoder::Condition cond, int32_t offset) {
  Assembler::Label* cont = as_.MakeLabel();

  // Jump over the branch-taken path (to cont) when the condition is not
  // satisfied. EmitJumpIfCondNotMet tests cpu.flags in memory directly.
  EmitJumpIfCondNotMet(cond, *cont);

  // Both paths leave with the flags in EFLAGS, if that is where they are.
  Nzcv fall_through = nzcv_;
  if (IsFpNzcv()) {
    nzcv_.outcomes &= FpOutcomes(cond);
    fall_through.outcomes &= static_cast<uint8_t>(~FpOutcomes(cond));
  }

  // forward branch extension with back-edge detection
  GuestAddr target = GetInsnAddr() + offset;
  if (HasHostNzcv() && !(target == start_pc_ && IsNzcvDeadAt(target))) {
    StoreHostNzcv();
  }
  nzcv_ = {};
  if (offset <= 0) {
    // Backward branch (or self-loop): end region to prevent infinite loops.
    is_region_end_reached_ = true;
  }
  // Taken path: exit to the branch target, or loop to the region start.
  ExitRegionOrLoop(target);
  // Fall-through: continue translating if forward branch (is_region_end_reached_ not set).
  as_.Bind(cont);
  nzcv_ = fall_through;
  if (is_region_end_reached_) {
    if (HasHostNzcv()) StoreHostNzcv();
    nzcv_ = {};
    ExitRegion(GetInsnAddr() + 4);
  }
}

//
// CCMP/CCMN: Conditional Compare.
// If condition is true: compare rn with rm (CMP or CMN) and set NZCV flags.
// If condition is false: set NZCV flags to the immediate nzcv value.
//
void LiteTranslator::ConditionalCompare(bool is_neg, bool is_64bit, Register rn, Register rm,
                                         Decoder::Condition cond, uint8_t nzcv) {
  // We need to evaluate the condition from the current flags, then either
  // do a CMP/CMN (updating flags) or set flags to the nzcv immediate.
  //
  // A word-wise string comparison (also used in Android's libc) keeps
  // comparing equal words until it finds a NUL. Its 64-bit CCMP ..., #0, EQ is
  // followed by a backward B.EQ. Lay out the condition-met CMP inline
  // without the extra unconditional jump over the immediate-flags case.
  // The lookahead changes only layout, never the meaning of either path.
  // Restrict it to the observed idiom; e.g. do not penalize conditional
  // compares used for boolean OR chains.
  bool loop_compare = false;
  if (!is_neg && is_64bit && cond == Decoder::Condition::kEq && nzcv == 0 &&
      params_.end_pc - GetInsnAddr() >= 2 * sizeof(uint32_t)) {
    const uint32_t next = GuestInsnAt(GetInsnAddr() + sizeof(uint32_t));
    loop_compare = (next & 0xFF80'001F) == 0x5480'0000;  // negative B.EQ
  }
  if (loop_compare) {
    auto* cold = as_.MakeLabel();
    auto* resume = as_.MakeLabel();
    ccmp_cold_paths_.push_back({cold, resume});
    EmitJumpIfCondNotMet(cond, *cold);
    as_.Cmpq(rn, rm);
    as_.Bind(resume);
    SetHostNzcv(NzcvKind::kSub);
    return;
  }

  Assembler::Label* cond_false = as_.MakeLabel();
  Assembler::Label* done = as_.MakeLabel();

  // Evaluate condition — jump to cond_false if NOT met (shared with
  // BranchCond / CSEL).
  EmitJumpIfCondNotMet(cond, *cond_false);

  // Condition is true: perform CMP (is_neg=false) or CMN (is_neg=true).
  // CMN is non-destructive (it only sets NZCV from rn+rm), but x86 has no
  // non-destructive add, so the sum must go to a scratch register — never into
  // rn. With register mapping enabled, rn is the live x86 register for the
  // guest source register, so adding into it would silently corrupt that guest
  // register for the rest of the JIT region (CMP's Cmpq is genuinely
  // non-destructive, so only the CMN path is affected). ADD sets the same
  // EFLAGS regardless of where the result lands, so the scratch copy preserves
  // the flag semantics.
  if (is_64bit) {
    if (is_neg) {
      Register tmp_cmn = AllocTempReg();
      as_.Movq(tmp_cmn, rn);
      as_.Addq(tmp_cmn, rm);  // CMN: add into scratch, only flags matter
    } else {
      as_.Cmpq(rn, rm);  // CMP: subtract and check flags
    }
  } else {
    if (is_neg) {
      Register tmp_cmn = AllocTempReg();
      as_.Movl(tmp_cmn, rn);
      as_.Addl(tmp_cmn, rm);
    } else {
      as_.Cmpl(rn, rm);
    }
  }
  as_.Jmp(*done);

  // Condition is false: set NZCV to the immediate value. Either way the
  // result is in EFLAGS.
  as_.Bind(cond_false);
  SetHostNzcv(is_neg ? NzcvKind::kAdd : NzcvKind::kSub);
  EmitSetHostNzcv(nzcv);
  as_.Bind(done);
}

}  // namespace berberis
