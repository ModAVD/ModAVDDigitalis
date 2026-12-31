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

#include "berberis/interpreter/arm64/interpreter.h"

#include <array>
#include <bit>
#include <cmath>
#include <cstring>
#include <optional>
#include <utility>

#include "berberis/base/config.h"
#include "berberis/decoder/arm64/decoder.h"
#include "berberis/decoder/arm64/exclusive_sequence.h"
#include "berberis/decoder/arm64/semantics_player.h"
#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/guest_state/guest_state_opaque.h"
#include "berberis/runtime_library/runtime_library.h"
#include "berberis/runtime_primitives/translation_cache.h"

#include "../faulty_memory_accesses.h"

#include "interpreter.h"

namespace berberis {

void InitInterpreter() {
  AddFaultyMemoryAccessRecoveryCode();
}

void InterpretInsn(ThreadState* state) {
  GuestAddr pc = state->cpu.insn_addr;
  Interpreter interpreter(state);
  SemanticsPlayer sem_player(&interpreter);
  Decoder decoder(&sem_player);
  uint8_t insn_len = decoder.Decode(ToHostAddr<const uint16_t>(pc));
  interpreter.FinalizeInsn(insn_len);
}

#if defined(__x86_64__)
// Do not use host libm for infinities: some software fmaf implementations
// evaluate an infinity subtraction when testing for a rounding correction.
// It raises invalid even for an exact infinite result.
float Interpreter::SpecialFmaSingle(float n, float m, float a) {
  constexpr uint32_t kSign = 0x8000'0000u;
  constexpr uint32_t kInf = 0x7f80'0000u;
  constexpr uint32_t kQuiet = 0x0040'0000u;
  constexpr uint32_t kDefault = kInf | kQuiet;
  const auto x = std::bit_cast<uint32_t>(n);
  const auto y = std::bit_cast<uint32_t>(m);
  const auto z = std::bit_cast<uint32_t>(a);
  const auto fpcr = state_->cpu.cached_fpcr;
  auto zero = [fpcr](uint32_t v) {
    return (v & ~kSign) < ((fpcr & (1u << 24)) ? 0x0080'0000u : 1u);
  };
  auto nan = [&](uint32_t v, bool invalid) {
    if (invalid) state_->cpu.emulated_fpsr |= 1u;
    return std::bit_cast<float>((fpcr & (1u << 25)) ? kDefault : v | kQuiet);
  };
  // Process signalling NaNs first, then inf * 0 (even with a quiet
  // NaN addend), then quiet NaNs in addend, first, second order.
  for (auto u : {z, x, y}) {
    if ((u & ~kSign) > kInf && !(u & kQuiet)) return nan(u, true);
  }
  const bool inf_x = (x & ~kSign) == kInf;
  const bool inf_y = (y & ~kSign) == kInf;
  if ((inf_x && zero(y)) || (inf_y && zero(x))) return nan(kDefault, true);
  for (auto u : {z, x, y}) {
    if ((u & ~kSign) > kInf) return nan(u, false);
  }
  if (!inf_x && !inf_y) return a;
  const uint32_t product = kInf | ((x ^ y) & kSign);
  if ((product ^ z) == kSign) return nan(kDefault, true);
  return std::bit_cast<float>(product);
}

float Interpreter::FiniteFmaSingle(float n, float m, float a) {
  const uint32_t fpcr = state_->cpu.cached_fpcr;
  auto& fpsr = state_->cpu.emulated_fpsr;
  // The product has at most 48 significant bits. Even the smallest
  // nonzero product (2^-298) and the largest sum fit in normal binary64.
  const double product = static_cast<double>(n) * static_cast<double>(m);
  const double addend = static_cast<double>(a);
  constexpr uint32_t kFlush = 1u << 24;
  constexpr uint32_t kUnderflow = 1u << 3;
  auto flush = [&](double value) {
    fpsr |= kUnderflow;
    return std::signbit(value) ? -0.0f : 0.0f;
  };
  // FZ flushes a tiny exact result before rounding. An inexact ADDSD
  // would already set IXC, even when the rounded double is normal.
  // Only the smallest normal addend binade can do this: a zero addend
  // is exact, and cancellation below 2^-126 with |a| >= 2^-125 is exact
  // by Sterbenz. For a smaller opposite product, compare it with the
  // exact excess of |a| over 2^-126, in units of 2^-149.
  const auto a_bits = std::bit_cast<uint32_t>(a);
  if ((fpcr & kFlush) && (a_bits & 0x7f80'0000u) == 0x0080'0000u &&
      std::signbit(product) != std::signbit(addend) && std::fabs(product) < 0x1p-126 &&
      std::fabs(product) > (a_bits & 0x007f'ffffu) * 0x1p-149) {
    return flush(addend);
  }
  double sum = product;
  // Honor the active MXCSR and its sticky flags. Android's software fmaf
  // can consult the x87 control word, which guest MSR FPCR does not update.
  asm volatile("addsd %1, %0" : "+x"(sum) : "x"(addend));
  auto bits = std::bit_cast<uint64_t>(sum);
  constexpr uint64_t kMinNormal = uint64_t{1023 - 126} << 52;
  const uint64_t magnitude = bits & 0x7fff'ffff'ffff'ffffULL;
  // Directed rounding twice in the same direction is exact. Under RN,
  // only a midpoint needs correction for a normal binary32 result. For
  // tiny results in *all* modes, also preserve inexactness when the
  // rounded sum happens to be an exact subnormal. The conversion must
  // still signal underflow. An even low bit lets us move one double ulp
  // toward the exact result without crossing a single-precision grid point.
  const bool midpoint = (bits & 0x1fff'ffffu) == 0x1000'0000u;
  const bool tiny = magnitude != 0 && magnitude <= kMinNormal;
  if (tiny || (midpoint && !(fpcr & (3u << 22)))) {
    if (magnitude < kMinNormal && (fpcr & kFlush)) {
      return flush(sum);
    }
    if (!(bits & 1)) {
      double hi = product;
      double lo = addend;
      if (std::fabs(hi) < std::fabs(lo)) std::swap(hi, lo);
      // FastTwoSum recovers the exact residual. Round to odd by stepping
      // one binary64 ulp toward the exact value only for an inexact sum.
      // The correction is integer-only and does not raise extra FP flags.
      const double error = lo - (sum - hi);
      if (error != 0.0) {
        if ((bits ^ std::bit_cast<uint64_t>(error)) >> 63) {
          --bits;
        } else {
          ++bits;
        }
        sum = std::bit_cast<double>(bits);
      }
    }
    // AArch64 detects tininess before rounding. In the open interval
    // (largest subnormal, smallest normal), x86 can round to a normal
    // without raising underflow. The corrected sum preserves this boundary.
    constexpr auto kMaxSubnormal = std::bit_cast<uint64_t>(0x1p-126 - 0x1p-149);
    const auto corrected = bits & 0x7fff'ffff'ffff'ffffULL;
    if (corrected > kMaxSubnormal && corrected < kMinNormal) fpsr |= kUnderflow;
  }
  float result;
  asm volatile("cvtsd2ss %1, %0" : "=x"(result) : "x"(sum));
  return result;
}

// Called before the hardware FMA: a tentative rounded result would
// already have set IXC. Retain the original host instruction on special
// inputs, including unrelated NaNs in another lane of a vector.
FmaVector FmaFlush(ThreadState* state, uint32_t kind, FmaVector a, FmaVector n, FmaVector m) {
  Interpreter fp(state);
  if (kind == kFnmsubD) {
    auto low = [](FmaVector x) { return std::bit_cast<double>(static_cast<uint64_t>(
        std::bit_cast<__uint128_t>(x))); };
    double d = low(a), x = low(n), y = low(m);
    if (std::isfinite(x) && std::isfinite(y)) {
      d = fp.FcmlaDouble(-d, x, y);
    } else {
      asm volatile("vfmsub231sd %2, %1, %0" : "+x"(d) : "x"(x), "x"(y));
    }
    return std::bit_cast<FmaVector>(__uint128_t{std::bit_cast<uint64_t>(d)});
  }
  const bool vector = kind == kFmls4S;
  FmaVector result{};
  for (int i = 0; i < (vector ? 4 : 1); ++i) {
    float d = a[i], x = n[i], y = m[i];
    if (std::isfinite(d) && std::isfinite(x) && std::isfinite(y)) {
      d = fp.FiniteFmaSingle(vector ? -x : x, y, vector ? d : -d);
    } else if (vector) {
      asm volatile("vfnmadd231ss %2, %1, %0" : "+x"(d) : "x"(x), "x"(y));
    } else {
      asm volatile("vfmsub231ss %2, %1, %0" : "+x"(d) : "x"(x), "x"(y));
    }
    result[i] = d;
  }
  return result;
}

void RunFnmsubDoubleFlush(ThreadState* state, uint32_t args) {
  auto load = [&](unsigned reg) { return std::bit_cast<FmaVector>(state->cpu.v[reg & 31]); };
  auto result = FmaFlush(state, kFnmsubD, load(args >> 15), load(args >> 5), load(args >> 10));
  state->cpu.v[args & 31] = std::bit_cast<__uint128_t>(result);
}
#endif

void RunFmaSingle(ThreadState* state, uint32_t args) {
  Interpreter interpreter(state);
  const unsigned rd = args & 31;
  const unsigned rn = (args >> 5) & 31;
  const unsigned rm = (args >> 10) & 31;
  const unsigned ra = (args >> 15) & 31;
  const bool negate_product = args & (1u << 20);
  const bool negate_addend = args & (1u << 21);
  const unsigned rm_lane = (args >> 22) & 3;
  const unsigned size = (args >> 24) & 3;
  const bool broadcast = args & (1u << 26);

  auto load = [&](unsigned reg, unsigned lane) {
    float value;
    std::memcpy(&value, reinterpret_cast<const uint8_t*>(&state->cpu.v[reg]) + lane * 4, 4);
    return value;
  };
  auto compute = [&](unsigned lane, unsigned m_lane) {
    const float n = load(rn, lane);
    const float m = load(rm, m_lane);
    const float a = load(ra, lane);
    const float lhs = negate_product ? -n : n;
    const float addend = negate_addend ? -a : a;
    return interpreter.FpMulAdd(addend, lhs, m);
  };

  // No general decoder, PC update or cache lookup. Keep the scalar path
  // free of lane loops, and read all aliased inputs before replacing Vd.
  if (size == 0) {
    state->cpu.v[rd] = std::bit_cast<uint32_t>(compute(0, rm_lane));
    return;
  }
  float result[4] = {};
  const unsigned lanes = size == 1 ? 2 : 4;
  for (unsigned i = 0; i < lanes; ++i) {
    result[i] = compute(i, broadcast ? rm_lane : i);
  }
  std::memcpy(&state->cpu.v[rd], result, sizeof(result));
}

namespace {

// Standard BF16 (FPCR.EBF == 0) always flushes subnormals, uses the
// default NaN, and leaves FPSR alone. Integer arithmetic keeps these rules
// independent of the guest's current MXCSR rounding and exception flags.
constexpr uint32_t kBfSign = 0x8000'0000u;
constexpr uint32_t kBfInf = 0x7f80'0000u;
constexpr uint32_t kBfNaN = 0x7fc0'0000u;

uint32_t BfMul(uint16_t x, uint16_t y) {
  const uint32_t sign = (static_cast<uint32_t>(x ^ y) << 16) & kBfSign;
  const int ex = (x >> 7) & 255;
  const int ey = (y >> 7) & 255;
  if (ex == 255 || ey == 255) {
    if ((x & 0x7fff) > 0x7f80 || (y & 0x7fff) > 0x7f80 || !ex || !ey) return kBfNaN;
    return sign | kBfInf;
  }
  if (!ex || !ey) return sign;
  // Both operands have eight significant bits. The unflushed product
  // fits exactly in binary32, with its leading bit at position 14 or 15.
  const uint32_t product = (128 + (x & 127)) * (128 + (y & 127));
  const int carry = product >> 15;
  const int exp = ex + ey - 127 + carry;
  if (exp < 1) return sign;
  if (exp >= 255) return sign | kBfInf;
  return sign | (exp << 23) | ((product << (9 - carry)) & 0x007f'ffffu);
}

uint32_t BfAdd(uint32_t x, uint32_t y) {
  if ((x & ~kBfSign) < (y & ~kBfSign)) std::swap(x, y);
  const uint32_t sign = x & kBfSign;
  const bool subtract = (x ^ y) & kBfSign;
  x &= ~kBfSign;
  y &= ~kBfSign;
  if (x >= kBfInf) {
    if (x > kBfInf || (subtract && y == kBfInf)) return kBfNaN;
    return sign | kBfInf;
  }
  const int ex = x >> 23;
  const int ey = y >> 23;
  if (!ex) return subtract ? 0 : sign;
  if (!ey) return sign | x;
  if (subtract && x == y) return 0;

  // Keep the full smaller operand across cancellation. Beyond 32 places
  // only its direction matters, including a borrow below an exact power of two.
  auto significand = [](uint32_t v) -> uint64_t {
    return uint64_t{(v & 0x007f'ffffu) | 0x0080'0000u} << 32;
  };
  const uint64_t a = significand(x);
  const uint64_t b = ex - ey > 32 ? 1 : significand(y) >> (ex - ey);
  const uint64_t sum = subtract ? a - b : a + b;
  const int shift = 63 - std::countl_zero(sum) - 23;
  const int exp = ex + shift - 32;
  if (exp < 1) return sign;
  if (exp >= 255) return sign | kBfInf;
  // Round to odd: truncate and force the low bit on any discarded tail.
  const uint32_t fraction = (sum >> shift) & 0x007f'ffffu;
  const bool inexact = (sum & ((uint64_t{1} << shift) - 1)) != 0;
  return sign | (exp << 23) | fraction | inexact;
}

}  // namespace

FcmlaVector AccumulateFcmla(ThreadState* state,
                            uint32_t args,
                            FcmlaVector vd,
                            FcmlaVector vn,
                            FcmlaVector vm) {
  Interpreter interpreter(state);
  auto compute = [&]<typename F>() {
    using Lanes = std::array<F, 16 / sizeof(F)>;
    auto d = std::bit_cast<Lanes>(vd);
    const auto n = std::bit_cast<Lanes>(vn);
    const auto m = std::bit_cast<Lanes>(vm);
    const unsigned selector = args >> 19;
    const unsigned count = (args & (1u << 17) ? 16 : 8) / sizeof(F);
    Lanes out{};
    for (unsigned i = 0; i < count; i += 2) {
      const unsigned j = selector ? (selector - 1) * 2 : i;
      interpreter.FcmlaPair((args >> 15) & 3, n[i], n[i + 1], m[j], m[j + 1],
                            d[i], d[i + 1], out[i], out[i + 1]);
    }
    return std::bit_cast<FcmlaVector>(out);
  };
  return args & (1u << 18) ? compute.template operator()<double>()
                           : compute.template operator()<float>();
}

void RunFcmla(ThreadState* state, uint32_t args) {
  auto& v = state->cpu.v;
  auto& vd = v[args & 31];
  vd = std::bit_cast<__uint128_t>(AccumulateFcmla(state, args,
      std::bit_cast<FcmlaVector>(vd),
      std::bit_cast<FcmlaVector>(v[(args >> 5) & 31]),
      std::bit_cast<FcmlaVector>(v[(args >> 10) & 31])));
}

FhmVector AccumulateFhm(ThreadState* state,
                        uint32_t packed,
                        FhmVector vd,
                        FhmVector vn,
                        FhmVector vm) {
  const auto args = std::bit_cast<Interpreter::Decoder::FhmArgs>(packed);
  const auto n = std::bit_cast<std::array<uint16_t, 8>>(vn);
  const auto m = std::bit_cast<std::array<uint16_t, 8>>(vm);
  const bool fz16 = state->cpu.cached_fpcr & (1u << 19);
  auto widen = [fz16](uint16_t h) {
    // Flush half inputs without IDC. Keep the NaN payload and signaling
    // bit intact until the FP32 fused operation selects a result.
    if (fz16 && (h & 0x7c00) == 0) h &= 0x8000;
    return Interpreter::FpHalfToSingle(h);
  };
  Interpreter interpreter(state);
  FhmVector result{};
  for (unsigned i = 0; i < args.lanes; ++i) {
    // The upper half begins at H[2] for .2S and H[4] for .4S.
    // An indexed Vm always uses the full register independently of Q.
    const unsigned j = args.upper ? args.lanes + i : i;
    const float x = widen(n[j] ^ (args.subtract ? 0x8000 : 0));
    const float y = widen(m[args.index ? args.index - 1 : j]);
    result[i] = interpreter.FpMulAdd(vd[i], x, y);
  }
  return result;
}

void RunFhm(ThreadState* state, uint32_t packed) {
  const auto args = std::bit_cast<Interpreter::Decoder::FhmArgs>(packed);
  auto load = [state](unsigned r) { return std::bit_cast<FhmVector>(state->cpu.v[r]); };
  state->cpu.v[args.rd] = std::bit_cast<__uint128_t>(
      AccumulateFhm(state, packed, load(args.rd), load(args.rn), load(args.rm)));
}

Bf16Vector AccumulateBf16(ThreadState* state,
                          uint32_t args,
                          Bf16Vector vd,
                          Bf16Vector vn,
                          Bf16Vector vm) {
  using Op = Interpreter::Decoder::Bf16ThreeSameOpcode;
  const auto op = static_cast<Op>((args >> 15) & 7);
  const unsigned index = (args >> 18) & 7;
  const unsigned lanes = (args & (1u << 21)) ? 4 : 2;
  const auto n = std::bit_cast<std::array<uint16_t, 8>>(vn);
  const auto m = std::bit_cast<std::array<uint16_t, 8>>(vm);
  if (op == Op::kBfdot || op == Op::kBfdotIdx || op == Op::kBfmmla) {
    auto dot = [&](uint32_t acc, unsigned x, unsigned y) {
      const uint32_t pair = BfAdd(BfMul(n[x], m[y]), BfMul(n[x + 1], m[y + 1]));
      return BfAdd(acc, pair);
    };
    const auto d = std::bit_cast<std::array<uint32_t, 4>>(vd);
    std::array<uint32_t, 4> result{};
    if (op == Op::kBfmmla) {
      // Vn holds two rows and Vm holds two columns. Each output element
      // accumulates two adjacent pairs in order, with a rounding after each.
      for (unsigned i = 0; i < 4; ++i) {
        const unsigned x = 4 * (i / 2);
        const unsigned y = 4 * (i % 2);
        result[i] = dot(dot(d[i], x, y), x + 2, y + 2);
      }
    } else {
      for (unsigned i = 0; i < lanes; ++i) {
        result[i] = dot(d[i], 2 * i, op == Op::kBfdotIdx ? 2 * index : 2 * i);
      }
    }
    return std::bit_cast<Bf16Vector>(result);
  }

  // BFMLAL uses ordinary FP32 fused multiply-add, including FPCR and FPSR.
  Interpreter interpreter(state);
  const unsigned top = op == Op::kBfmlaltVec || op == Op::kBfmlaltIdx;
  const bool indexed = op == Op::kBfmlalbIdx || op == Op::kBfmlaltIdx;
  for (unsigned i = 0; i < 4; ++i) {
    const unsigned j = 2 * i + top;
    const float x = Interpreter::Bf16ToFloat(n[j]);
    const float y = Interpreter::Bf16ToFloat(m[indexed ? index : j]);
    vd[i] = interpreter.FpMulAdd(vd[i], x, y);
  }
  return vd;
}

void RunBf16Accumulate(ThreadState* state, uint32_t args) {
  auto& v = state->cpu.v;
  const unsigned rd = args & 31;
  const unsigned rn = (args >> 5) & 31;
  const unsigned rm = (args >> 10) & 31;
  v[rd] = std::bit_cast<__uint128_t>(AccumulateBf16(state,
                                                   args,
                                                   std::bit_cast<Bf16Vector>(v[rd]),
                                                   std::bit_cast<Bf16Vector>(v[rn]),
                                                   std::bit_cast<Bf16Vector>(v[rm])));
}

void RunFpEstimate(ThreadState* state, uint32_t args) {
  Interpreter interpreter(state);
  const unsigned rd = args & 31;
  const unsigned rn = (args >> 5) & 31;
  const bool rsqrt = args & (1u << 10);
  const unsigned esize = args & (1u << 11) ? 8 : 4;
  const unsigned size = (args >> 12) & 3;
  const unsigned bytes = size == 0 ? esize : size * 8;

  // Read all of Vn before replacing Vd, and clear Vd above the result.
  const __uint128_t src = state->cpu.v[rn];
  __uint128_t result = 0;
  for (unsigned offset = 0; offset < bytes; offset += esize) {
    uint64_t lane = 0;
    std::memcpy(&lane, reinterpret_cast<const uint8_t*>(&src) + offset, esize);
    lane = interpreter.FpEstimate(lane, esize * 8, rsqrt);
    std::memcpy(reinterpret_cast<uint8_t*>(&result) + offset, &lane, esize);
  }
  state->cpu.v[rd] = result;
}

void RunIcIvau(GuestAddr addr) {
  constexpr GuestAddr kCacheLine = 64;  // As CTR_EL0 says.
  // Pointers to the heap are tagged. Code runs at the address without the tag.
  const GuestAddr line = Interpreter::ApplyTbi(addr) & ~(kCacheLine - 1);
  InvalidateGuestRange(line, line + kCacheLine);
}

namespace {

// If there is a load-exclusive at pc, and up to its store-exclusive only instructions that use
// nothing but registers, returns how many instructions further the store-exclusive is. Otherwise 0.
unsigned FindSimpleExclusive(GuestAddr pc) {
  const auto* insns = ToHostAddr<const uint32_t>(pc);
  if (!IsLoadExclusive(insns[0])) return 0;
  return FindExclusiveCounterpart(insns[0], [&](unsigned distance) -> std::optional<uint32_t> {
    // The next page may not be readable or executable.
    if (pc / config::kGuestPageSize != (pc + distance * 4) / config::kGuestPageSize) {
      return std::nullopt;
    }
    return insns[distance];
  });
}
}  // namespace

void InterpretBatch(ThreadState* state, int max_insns, TranslationCache* cache) {
  // Create interpreter/decoder ONCE and reuse across instructions.
  // This eliminates per-instruction construction overhead (~60% of cost).
  Interpreter interpreter(state);
  SemanticsPlayer sem_player(&interpreter);
  Decoder decoder(&sem_player);

  for (int i = 0; i < max_insns; i++) {
    GuestAddr pc = state->cpu.insn_addr;
    if (pc == 0 || ArePendingSignalsPresent(*state)) break;

    const auto run_insn = [&] {
      interpreter.Reset();
      uint8_t insn_len = decoder.Decode(ToHostAddr<const uint16_t>(state->cpu.insn_addr));
      interpreter.FinalizeInsn(insn_len);
    };
    if (const unsigned distance = FindSimpleExclusive(pc)) {
      // Up to and including the store-exclusive, unless a branch leaves before.
      interpreter.set_runs_simple_exclusive(true);
      for (GuestAddr next = pc; next <= pc + distance * 4 && state->cpu.insn_addr == next;
           next += 4) {
        run_insn();
        if (interpreter.HasException()) break;
      }
      interpreter.set_runs_simple_exclusive(false);
    } else {
      run_insn();
    }

    // If a memory fault occurred, HandleHostSignal queued it as pending.
    // Break so ExecuteGuest can deliver the signal to the guest handler.
    if (interpreter.HasException()) {
      break;
    }

    // Only stay for code that is known to need the interpreter, or that another
    // thread is translating right now. A PC nobody has translated yet must leave
    // too: only the dispatcher translates it, so running on here would keep the
    // rest of a hot loop in the interpreter for good.
    GuestAddr new_pc = state->cpu.insn_addr;
    if (new_pc == 0) break;
    auto code = cache->PeekHostCode(new_pc);
    if (code != kEntryInterpret && code != kEntryTranslating) {
      break;
    }
  }
}

}  // namespace berberis
