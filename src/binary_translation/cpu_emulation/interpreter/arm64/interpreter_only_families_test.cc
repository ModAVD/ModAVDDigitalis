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

// Direct InterpretInsn golden-value coverage for interpreter-ONLY ARM64
// instruction families -- families the lite/heavy JIT bails on, so the
// JIT-vs-interpreter differential fuzzers (which use the interpreter as the
// oracle) structurally cannot exercise them. Each encoding is produced by the
// assembler (clang -target aarch64 + llvm-objdump); each golden is computed by
// an independent reference implementation of the ARM ARM semantics (integer
// reference math; struct-packed IEEE-754 for the FP families).
//
// Families: CRC32/CRC32C, TBL/TBX, ZIP/UZP/TRN permutes, across-lane
// reductions (ADDV/SMAXV/UMINV/FMAXV/...), pairwise (ADDP/SMAXP/FADDP,
// vector+scalar), SQDMULH/SQRDMULH, AES (AESE/AESD/AESMC/AESIMC), SHA-1/SHA-256,
// SHA-512, SM3, FCADD/FCMLA, SDOT/UDOT dot products, FCVTXN narrowing convert.

#include "gtest/gtest.h"

#include <array>
#include <cstdint>
#include <tuple>
#include <utility>

#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

#include "berberis/guest_state/guest_addr.h"
#include "berberis/guest_state/guest_state.h"
#include "berberis/interpreter/arm64/interpreter.h"

namespace berberis {
namespace {

// Interpreter-only test harness. Mirrors the InterpretInsn path used by the
// lite-translator exec tests: a zeroed ThreadState (value-initialized, so the
// TLS/CPUState block starts clean), write the 32-bit instruction word, point
// insn_addr at it, and single-step the interpreter.
class Arm64InterpreterOnlyTest : public ::testing::Test {
 protected:
  void Interpret(uint32_t insn) {
    insn_ = insn;
    state_.cpu.insn_addr = ToGuestAddr(&insn_);
    InterpretInsn(&state_);
  }

  void SetVReg(int idx, uint64_t lo, uint64_t hi) {
    state_.cpu.v[idx] =
        (static_cast<__uint128_t>(hi) << 64) | static_cast<__uint128_t>(lo);
  }

  std::pair<uint64_t, uint64_t> GetVReg(int idx) const {
    __uint128_t v = state_.cpu.v[idx];
    return {static_cast<uint64_t>(v), static_cast<uint64_t>(v >> 64)};
  }

  ThreadState state_{};
  uint32_t insn_ = 0;
};

#define EXPECT_VREG(idx, lo, hi)                 \
  do {                                           \
    auto vreg_pair = GetVReg(idx);               \
    EXPECT_EQ(vreg_pair.first, (lo));            \
    EXPECT_EQ(vreg_pair.second, (hi));           \
  } while (0)

#if defined(__x86_64__)
TEST_F(Arm64InterpreterOnlyTest, FcvtNearestEvenIgnoresCurrentRounding) {
  constexpr uint32_t kSticky = 1u << 27;
  const auto saved = _mm_getcsr();
  for (unsigned mode = 0; mode < 4; ++mode) {
    state_.cpu.cached_fpcr = mode << 22;
    state_.cpu.emulated_fpsr = kSticky;
    state_.cpu.v[1] = 0x3fc00000u;  // 1.5
    _mm_setcsr(HostMxcsrWithGuestFpcr(0x1f80, state_.cpu.cached_fpcr));
    Interpret(0x1e200020);  // fcvtns w0, s1
    EXPECT_EQ(state_.cpu.x[0], 2u);
    state_.cpu.v[1] = 0x4004000000000000ull;  // 2.5
    Interpret(0x9e610020);  // fcvtnu x0, d1
    EXPECT_EQ(state_.cpu.x[0], 2u);
    // In-place, inactive sNaNs and both signs of an exact tie.
    SetVReg(1, 0xc100be0041003e00ull, 0x7c017c017c017c01ull);
    Interpret(0x0e79a821);  // fcvtns v1.4h, v1.4h
    EXPECT_VREG(1, 0xfffefffe00020002ull, 0u);
    EXPECT_EQ(state_.cpu.emulated_fpsr | GetHostFpsrFlags(), kSticky | 16u);
  }
  _mm_setcsr(saved);
}
#endif

TEST_F(Arm64InterpreterOnlyTest, FcvtNearestEvenInvalidAndFlushedInputs) {
  state_.cpu.cached_fpcr = (1u << 19) | (1u << 24);
  state_.cpu.emulated_fpsr = 0;
  SetVReg(1, 0x8001000100008000ull, 0);
  Interpret(0x2e79a821);  // fcvtnu v1.4h, v1.4h
  EXPECT_VREG(1, 0u, 0u);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0u);
  SetVReg(1, 0x7f80000100000001ull, 0);
  Interpret(0x2e21a821);  // fcvtnu v1.2s, v1.2s
  EXPECT_VREG(1, 0u, 0u);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0x81u);
  state_.cpu.v[1] = 0x7bff;
  Interpret(0x0e79a821);  // fcvtns v1.4h, v1.4h
  EXPECT_VREG(1, 0x7fffu, 0u);
}

// (1 + 2^-12)^2 - 1 is 2^-11 + 2^-24. Rounding the product to
// binary32 before the subtraction would lose the last term.
TEST_F(Arm64InterpreterOnlyTest, FmaSingleIndexedFused) {
  for (bool subtract : {false, true}) {
    SetVReg(1, 0x3f800800u, 0);
    SetVReg(2, 0, 0x3f80080000000000ULL);
    const uint32_t acc = subtract ? 0x3f800000u : 0xbf800000u;
    const uint32_t expected = subtract ? 0xba000400u : 0x3a000400u;
    SetVReg(0, acc, ~uint64_t{0});
    Interpret(subtract ? 0x5fa25820u : 0x5fa21820u);  // FMLS/FMLA S0, S1, V2.S[3]
    EXPECT_VREG(0, expected, 0u);
    SetVReg(0, acc, ~uint64_t{0});
    RunFmaSingle(&state_, PackFmaSingleArgs(0, 1, 2, 0, subtract, false, 3));
    EXPECT_VREG(0, expected, 0u);
  }
}

#if defined(__x86_64__)
TEST_F(Arm64InterpreterOnlyTest, UcvtfDoubleRoundDown) {
  const auto saved = _mm_getcsr();
  state_.cpu.x[1] = 2u << 22;
  Interpret(0xd51b4401);  // msr fpcr, x1
  state_.cpu.x[2] = 1;
  Interpret(0xd51b4422);  // msr fpsr, x2
  state_.cpu.sp = 0x10000;
  state_.cpu.x[1] = 0;
  SetVReg(1, 0, 1);
  for (uint32_t insn : {0x9e630020u, 0x9e430020u, 0x1e438020u,  // X1 or W1, plain or scaled
                        0x7e61d820u, 0x7f40e420u}) {           // D1, plain or scaled
    SetVReg(0, ~0ULL, ~0ULL);
    Interpret(insn);
    EXPECT_VREG(0, 0u, 0u);
  }
  Interpret(0x6e61d820);  // ucvtf v0.2d, v1.2d
  EXPECT_VREG(0, 0u, 0x3ff0000000000000ULL);
  Interpret(0x6f40e420);  // ucvtf v0.2d, v1.2d, #64
  EXPECT_VREG(0, 0u, 0x3bf0000000000000ULL);
  Interpret(0x9e4303e0);  // ucvtf d0, xzr, #64
  EXPECT_VREG(0, 0u, 0u);
  Interpret(0x1e4383e0);  // ucvtf d0, wzr, #32
  EXPECT_VREG(0, 0u, 0u);
  Interpret(0xd53b4423);  // mrs x3, fpsr
  EXPECT_EQ(state_.cpu.x[3], 1u);
  state_.cpu.x[1] = UINT64_MAX;
  Interpret(0x9e630020);  // ucvtf d0, x1
  EXPECT_VREG(0, 0x43efffffffffffffULL, 0u);
  Interpret(0xd53b4423);
  EXPECT_EQ(state_.cpu.x[3], 0x11u);
  _mm_setcsr(saved);
}
#endif

TEST_F(Arm64InterpreterOnlyTest, FmaSingleAliasingAndWidth) {
  // FMLA V0.4S, V0.4S, V0.S[0]. Every lane must consume the original 2.
  SetVReg(0, 0x4040000040000000ULL, 0x40a0000040800000ULL);
  RunFmaSingle(&state_, PackFmaSingleArgs(0, 0, 0, 0, false, false, 0, 2, true));
  EXPECT_VREG(0, 0x4110000040c00000ULL, 0x4170000041400000ULL);
  // FMLS V0.2S, V0.2S, V0.2S. Inactive signaling NaNs must not raise IOC.
  SetVReg(0, 0x400000003f800000ULL, 0x7f8000017f800001ULL);
  RunFmaSingle(&state_, PackFmaSingleArgs(0, 0, 0, 0, true, false, 0, 1));
  EXPECT_VREG(0, 0xc000000000000000ULL, 0u);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0u);
}

TEST_F(Arm64InterpreterOnlyTest, FmaSingleZeroAndNaNs) {
  constexpr auto op = PackFmaSingleArgs(0, 1, 2, 3, false, false);
  SetVReg(1, 0x80000000u, 0);
  SetVReg(2, 0x3f800000u, 0);
  SetVReg(3, 0x80000000u, 0);
  RunFmaSingle(&state_, op);
  EXPECT_VREG(0, 0x80000000u, 0u);
  SetVReg(1, 0x7f800123u, 0);
  SetVReg(3, 0x7fc00456u, 0);
  state_.cpu.emulated_fpsr = 1u << 27;
  RunFmaSingle(&state_, op);
  EXPECT_VREG(0, 0x7fc00123u, 0u);
  EXPECT_EQ(state_.cpu.emulated_fpsr, (1u << 27) | 1u);
  state_.cpu.cached_fpcr = 1u << 25;
  RunFmaSingle(&state_, op);
  EXPECT_VREG(0, 0x7fc00000u, 0u);
}

#if defined(__x86_64__)
// A signaling second operand wins over a quiet first operand. Keep even payloads to catch
// accidental changes to the least significant bit when narrowing the result to half.
TEST_F(Arm64InterpreterOnlyTest, BinaryNaNSelectionAndNegation) {
  auto check = [&](uint32_t insn, uint64_t lo, uint64_t hi = 0, uint32_t fpsr = 1) {
    SCOPED_TRACE(insn);
    const auto saved = _mm_getcsr();
    Interpret(0xd51b443f);  // msr fpsr, xzr
    Interpret(insn);
    Interpret(0xd53b4420);  // mrs x0, fpsr
    _mm_setcsr(saved);
    EXPECT_VREG(0, lo, hi);
    EXPECT_EQ(state_.cpu.x[0], fpsr);
  };

  SetVReg(1, 0x7e127e127e127e12ULL, 0);
  SetVReg(2, 0xfc22fc22fc22fc22ULL, 0);
  // FMUL, FDIV, FADD, FSUB and FMUL by element, scalar H and vector .4H.
  for (auto insn : {0x1ee20820u, 0x1ee21820u, 0x1ee22820u, 0x1ee23820u, 0x5f029020u}) {
    check(insn, 0xfe22u);
  }
  for (auto insn : {0x2e421c20u, 0x2e423c20u, 0x0e421420u, 0x0ec21420u, 0x0f029020u}) {
    check(insn, 0xfe22fe22fe22fe22ULL);
  }
  check(0x1ee28820u, 0x7e22u);  // fnmul h0, h1, h2

  SetVReg(1, 0x7fc000127fc00012ULL, 0);
  SetVReg(2, 0xff800022u, 0);
  check(0x5f829020u, 0xffc00022u);             // fmul s0, s1, v2.s[0]
  check(0x0f829020u, 0xffc00022ffc00022ULL);  // fmul v0.2s, v1.2s, v2.s[0]
  check(0x1e228820u, 0x7fc00022u);             // fnmul s0, s1, s2

  constexpr uint64_t kQuiet = 0x7ff8000000000012ULL;
  constexpr uint64_t kSignaling = 0xfff0000000000022ULL;
  constexpr uint64_t kQuieted = 0xfff8000000000022ULL;
  SetVReg(1, kQuiet, kQuiet);
  SetVReg(2, kQuiet, kSignaling);
  check(0x5fc29820u, kQuieted);            // fmul d0, d1, v2.d[1]
  check(0x4fc29820u, kQuieted, kQuieted);  // fmul v0.2d, v1.2d, v2.d[1]
  SetVReg(2, kSignaling, 0);
  check(0x1e628820u, 0x7ff8000000000022ULL);  // fnmul d0, d1, d2
  SetVReg(2, kQuieted, 0);
  check(0x1e628820u, 0xfff8000000000012ULL, 0, 0);  // Two quiet NaNs: negate the first.
  state_.cpu.cached_fpcr = 1u << 25;
  check(0x1e628820u, 0xfff8000000000000ULL, 0, 0);  // DN: negate the default NaN.
}

TEST_F(Arm64InterpreterOnlyTest, DirectedHalfToInteger) {
  constexpr uint32_t kSticky = (1u << 27) | 2;
  constexpr uint32_t kFz16 = 1u << 19;
  constexpr uint32_t kIoc = 1;
  constexpr uint32_t kIxc = 1u << 4;
  struct Case {
    uint32_t word;
    uint16_t src;
    uint32_t fpcr;
    uint64_t expected;
    uint32_t flags;
  };
  static constexpr Case kCases[] = {
      // FCVTPS W0, H1 and FCVTPU X0, H1 ignore the current rounding direction.
      {0x1ee80020, 1, 3u << 22, 1, kIxc},
      {0x1ee80020, 1, kFz16, 0, 0},
      {0x1ee80020, 0xbc00, 0, UINT32_MAX, 0},
      {0x9ee90020, 0x8001, kFz16, 0, 0},
      {0x9ee90020, 0x8000, 0, 0, 0},
      {0x9ee90020, 0xb800, 0, 0, kIxc},
      {0x9ee90020, 0xfe01, 0, 0, kIoc},
      // FCVTZS W0, H1, #32. Flush the input before multiplying by 2^32.
      {0x1ed88020, 0x8001, kFz16, 0, 0},
      {0x1ed88020, 0x8001, 1u << 24, 0xffffff00, 0},
      {0x1ed88020, 0x3800, 0, INT32_MAX, kIoc},
      // FCVTZU and FCVTZS to X0 with the largest legal scale.
      {0x9ed90020, 1, kFz16, 0, 0},
      {0x9ed90020, 1, 0, uint64_t{1} << 40, 0},
      {0x9ed90020, 0x7bff, 0, UINT64_MAX, kIoc},
      {0x9ed80020, 0xb800, 0, uint64_t{1} << 63, 0},
      {0x1ed9fc20, 0x3400, 0, 0, kIxc},  // FCVTZU W0, H1, #1
  };
  for (auto c : kCases) {
    state_.cpu.cached_fpcr = c.fpcr;
    state_.cpu.emulated_fpsr = kSticky;
    state_.cpu.x[0] = UINT64_MAX;
    SetVReg(1, c.src, UINT64_MAX);
    Interpret(c.word);
    EXPECT_EQ(state_.cpu.x[0], c.expected);
    EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky | c.flags);
  }
  state_.cpu.emulated_fpsr = kSticky;
  SetVReg(1, 0x7c01, 0);
  Interpret(0x1ee9003f);  // FCVTPU WZR, H1 still signals invalid.
  EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky | kIoc);
}

TEST_F(Arm64InterpreterOnlyTest, FixedPointFromZeroRegister) {
  for (uint32_t insn : {0x1e0283e0u,   // SCVTF S0, WZR, #32
                        0x9e4203e0u,   // SCVTF D0, XZR, #64
                        0x1e0383e0u,   // UCVTF S0, WZR, #32
                        0x9e4303e0u}) {  // UCVTF D0, XZR, #64
    state_.cpu.sp = 0x1230;
    state_.cpu.emulated_fpsr = 0x91;
    SetVReg(0, UINT64_MAX, UINT64_MAX);
    Interpret(insn);
    EXPECT_VREG(0, 0ULL, 0ULL);
    EXPECT_EQ(state_.cpu.emulated_fpsr, 0x91u);
    EXPECT_EQ(state_.cpu.sp, 0x1230u);
  }
}

TEST_F(Arm64InterpreterOnlyTest, IntegerConversionFlagsAfterRounding) {
  constexpr uint32_t kSticky = (1u << 27) | 2;
  constexpr uint32_t kIoc = 1, kIxc = 16, kIdc = 128, kFz = 1u << 24;
  static constexpr struct {
    uint32_t word;
    uint64_t bits;
    uint32_t fpcr;
    uint64_t result;
    uint32_t flags;
  } cases[] = {
      {0x1e300020, 0xbfc00000, 1u << 22, 0xfffffffe, kIxc},  // FCVTMS W0, S1
      {0x1e310020, 0x80000001, 0, 0, kIoc},                  // FCVTMU rounds down to -1
      {0x1e310020, 0x80000001, kFz, 0, kIdc},
      {0x9e690020, 0xbfe8000000000000, 0, 0, kIxc},  // FCVTPU rounds up to 0
      {0x1e390020, 0xbf000000, 0, 0, kIxc},          // FCVTZU truncates to 0
      {0x1e390020, 0xbfc00000, 0, 0, kIoc},          // -1.5 is invalid, not inexact
      {0x1e610020, 0x41effffffff00000, 0, UINT32_MAX, kIoc},  // FCVTNU, tie at 2^32 - 0.5
      {0x9e180020, 0x5f800000, 0, INT64_MAX, kIoc},  // FCVTZS X0, S1, #64
      {0x9e590020, 0x7fefffffffffffff, 0, UINT64_MAX, kIoc},
  };
  for (auto c : cases) {
    state_.cpu.cached_fpcr = c.fpcr;
    state_.cpu.emulated_fpsr = kSticky;
    SetVReg(1, c.bits, UINT64_MAX);
    Interpret(c.word);
    EXPECT_EQ(state_.cpu.x[0], c.result);
    EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky | c.flags);
  }
  state_.cpu.emulated_fpsr = kSticky;
  SetVReg(1, 0x7fc00000, 0);
  Interpret(0x1e28003f);  // FCVTPS WZR, S1
  EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky | kIoc);
  state_.cpu.emulated_fpsr = kSticky;
  SetVReg(1, 0x7ff0000000000000, 0);
  Interpret(0x9e58003f);  // FCVTZS XZR, D1, #64
  EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky | kIoc);
}

TEST_F(Arm64InterpreterOnlyTest, VectorIntegerFlagsCombineOnlyActiveLanes) {
  SetVReg(1, 0x3fc00000bf000000, 0x7f8000017f800001);
  Interpret(0x2e21a821);  // FCVTNU V1.2S, V1.2S
  EXPECT_VREG(1, 0x0000000200000000ULL, 0ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0x10u);
  state_.cpu.emulated_fpsr = 0;
  SetVReg(1, 0x3fc00000bf000000, 0);
  Interpret(0x2e21b821);  // FCVTMU: inexact for 1.5, invalid for -0.5
  EXPECT_VREG(1, 0x0000000100000000ULL, 0ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0x11u);
  state_.cpu.emulated_fpsr = 0;
  SetVReg(1, 0x7f7fffff3f000000, UINT64_MAX);
  Interpret(0x2f20fc21);  // FCVTZU V1.2S, V1.2S, #32
  EXPECT_VREG(1, 0xffffffff80000000ULL, 0ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 1u);
}

TEST_F(Arm64InterpreterOnlyTest, FrecpsDoubleKeepsTinyProductUntilRounding) {
  constexpr uint64_t kMinNormal = uint64_t{1} << 52;
  constexpr uint64_t kSign = uint64_t{1} << 63;
  constexpr uint64_t kTwo = 0x4000000000000000ULL;
  constexpr uint32_t kSticky = (1u << 27) | 2;
  const auto saved = _mm_getcsr();
  for (uint32_t mode = 0; mode < 4; ++mode) {
    SCOPED_TRACE(mode);
    auto run = [&](uint32_t insn, uint64_t low, uint64_t high, uint32_t raised) {
      state_.cpu.x[0] = (1u << 24) | (mode << 22);
      Interpret(0xd51b4400);  // MSR FPCR, X0
      state_.cpu.x[0] = kSticky;
      Interpret(0xd51b4420);  // MSR FPSR, X0
      Interpret(insn);
      Interpret(0xd53b4420);  // MRS X0, FPSR
      EXPECT_VREG(0, low, high);
      EXPECT_EQ(state_.cpu.x[0], kSticky | raised);
    };
    // Both inputs are normal. Only the fused result rounds, with no UFC.
    const uint64_t below = mode >= 2 ? kTwo - 1 : kTwo;
    const uint64_t above = mode == 1 ? kTwo + 1 : kTwo;
    SetVReg(1, kMinNormal, kMinNormal);
    SetVReg(2, kMinNormal, kSign | kMinNormal);
    run(0x5e62fc40, below, 0, 0x10);      // FRECPS D0, D2, D2
    run(0x4e62fc20, below, above, 0x10);  // FRECPS V0.2D, V1.2D, V2.2D
    // With subnormal inputs FZ produces exact zeros before the operation.
    SetVReg(2, kMinNormal - 1, kSign | 1);
    run(0x4e62fc20, kTwo, kTwo, 0x80);
  }
  _mm_setcsr(saved);
}

TEST_F(Arm64InterpreterOnlyTest, WidenHalfQuietsSignalingNaNs) {
  state_.cpu.emulated_fpsr = 1u << 27;
  SetVReg(1, 0xfc01, UINT64_MAX);
  Interpret(0x1ee24021);  // FCVT S1, H1
  EXPECT_VREG(1, 0xffc02000ULL, 0ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, (1u << 27) | 1);
  state_.cpu.cached_fpcr = 1u << 25;
  state_.cpu.emulated_fpsr = 0;
  SetVReg(1, 0xfe01, UINT64_MAX);
  Interpret(0x1ee2c021);  // FCVT D1, H1
  EXPECT_VREG(1, 0x7ff8000000000000ULL, 0ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0u);
  state_.cpu.cached_fpcr = 1u << 19;
  SetVReg(1, 0x7c017c017c017c01, 0x3c00fe0100018001);
  Interpret(0x4e217821);  // FCVTL2, signaling NaNs are outside the selected half
  EXPECT_VREG(1, 0x33800000b3800000ULL, 0x3f800000ffc02000ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0u);
  state_.cpu.cached_fpcr = 1u << 26;
  SetVReg(1, 0x7fff00017c00fc01, 0);
  Interpret(0x0e217821);  // FCVTL with the alternative half format
  EXPECT_VREG(1, 0x47800000c7802000ULL, 0x47ffe00033800000ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, 0u);
}

TEST_F(Arm64InterpreterOnlyTest, DirectedHalfToIntegerVector) {
  constexpr uint32_t kSticky = 1u << 27;
  state_.cpu.cached_fpcr = 1u << 19;
  state_.cpu.emulated_fpsr = kSticky;
  SetVReg(1, 0x3c00800000018001, 0x7c017c017c017c01);
  Interpret(0x0e79b821);  // FCVTMS V1.4H, V1.4H
  EXPECT_VREG(1, 0x0001000000000000ULL, 0ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky);

  state_.cpu.cached_fpcr = 0;
  SetVReg(1, 0x7c00800100013c01, 0xbc007c017e00fc00);
  Interpret(0x4ef9a821);  // FCVTPS V1.8H, V1.8H
  EXPECT_VREG(1, 0x7fff000000010002ULL, 0xffff000000008000);
  EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky | 0x11);

  state_.cpu.cached_fpcr = 1u << 19;
  state_.cpu.emulated_fpsr = kSticky;
  SetVReg(1, 0x7bff800100010000, UINT64_MAX);
  Interpret(0x2ef9a822);  // FCVTPU V2.4H, V1.4H
  EXPECT_VREG(2, 0xffe0000000000000ULL, 0ULL);
  EXPECT_EQ(state_.cpu.emulated_fpsr, kSticky);
}

TEST_F(Arm64InterpreterOnlyTest, FpsrDenormalInputNeedsFlush) {
  // MXCSR.DE can be raised by CVTSS2SD when FZ is clear. Arm IDC
  // needs an actual input flush. An existing IDC is sticky.
  const auto saved = _mm_getcsr();
  state_.cpu.cached_fpcr = 0;
  for (uint32_t initial : {0u, 1u << 7}) {
    for (uint32_t mask = 0; mask < 64; ++mask) {
      state_.cpu.emulated_fpsr = initial;
      _mm_setcsr(0x1f80 | mask);
      Interpret(0xd53b4420);  // mrs x0, fpsr
      _mm_setcsr(saved);
      EXPECT_EQ(state_.cpu.x[0], initial | (mask & 1) | ((mask >> 1) & 0x1e));
    }
  }
}

// The interpreter can execute a whole instruction batch, including
// indexed vectors that have their own JIT lowering. Check its actual
// decoder path with an inactive signaling NaN above the low two lanes.
TEST_F(Arm64InterpreterOnlyTest, FmaSingleIndexedVectorFpcr) {
  for (auto op : {0x0f821020u, 0x0f825020u}) {  // FMLA/FMLS V0.2S, V1.2S, V2.S[0]
    SetVReg(0, 0x3f800000u, ~uint64_t{0});
    SetVReg(1, 0x7fc0123400000001ULL, 0x7f8000017f800001ULL);
    SetVReg(2, 0x3f800000u, 0);
    const auto saved = _mm_getcsr();
    state_.cpu.x[0] = (1u << 24) | (1u << 25);
    Interpret(0xd51b4400);  // MSR FPCR, X0
    state_.cpu.x[0] = 1u << 27;
    Interpret(0xd51b4420);  // MSR FPSR, X0
    Interpret(op);
    Interpret(0xd53b4420);  // MRS X0, FPSR
    _mm_setcsr(saved);
    EXPECT_VREG(0, 0x7fc000003f800000ULL, 0u);
    EXPECT_EQ(state_.cpu.x[0], (1u << 27) | (1u << 7));
  }
}

TEST_F(Arm64InterpreterOnlyTest, FmaSingleRoundingBoundariesAndStickyFlags) {
  constexpr uint32_t kQc = 1u << 27;
  constexpr uint32_t kInexact = 1u << 4;
  constexpr uint32_t kUnderflow = 1u << 3;
  constexpr uint32_t kOverflow = 1u << 2;
  auto check = [&](uint32_t fpcr,
                   uint32_t n,
                   uint32_t m,
                   uint32_t a,
                   uint32_t expected,
                   uint32_t exceptions) {
    SetVReg(1, n, 0);
    SetVReg(2, m, 0);
    SetVReg(3, a, 0);
    const auto saved = _mm_getcsr();
    state_.cpu.x[0] = fpcr;
    Interpret(0xd51b4400);  // msr fpcr, x0
    state_.cpu.x[0] = kQc;
    Interpret(0xd51b4420);  // msr fpsr, x0
    const auto before = _mm_getcsr();
    RunFmaSingle(&state_, PackFmaSingleArgs(1, 1, 2, 3, false, false));
    const auto after = _mm_getcsr();
    Interpret(0xd53b4420);  // mrs x0, fpsr
    _mm_setcsr(saved);
    EXPECT_VREG(1, expected, 0u);
    EXPECT_EQ(after & ~0x3fu, before & ~0x3fu);
    EXPECT_EQ(state_.cpu.x[0], kQc | exceptions);
  };

  // The exact product is halfway between adjacent floats. The tiny
  // addend moves it across the midpoint without changing its RN double.
  for (uint32_t mode = 0; mode < 4; ++mode) {
    SCOPED_TRACE(mode);
    const uint32_t fpcr = mode << 22;
    check(fpcr,
          0x3f800800,
          0x3f800800,
          0x1c800000,
          mode == 0 || mode == 1 ? 0x3f801001 : 0x3f801000,
          kInexact);
    check(fpcr, 0x3f800800, 0x3f800800, 0x9c800000, mode == 1 ? 0x3f801001 : 0x3f801000, kInexact);
    check(fpcr,
          0xbf800800,
          0x3f800800,
          0x9c800000,
          mode == 0 || mode == 2 ? 0xbf801001 : 0xbf801000,
          kInexact);
    check(fpcr, 0x3f800000, 0x3f800000, 0xbf800000, mode == 2 ? 0x80000000 : 0, 0);
  }
  // The product is 2^-150 - 2^-182. The subnormal midpoint has all
  // 29 low bits clear in binary64, unlike a normal binary32 midpoint.
  check(0, 0x1a000080, 0x19ffff00, 0x00400001, 0x00400001, kUnderflow | kInexact);
  check(0, 0x1a000080, 0x19ffff00, 0x80400001, 0x80400001, kUnderflow | kInexact);
  check(0, 0x00800000, 0x00800000, 0x00400000, 0x00400000, kUnderflow | kInexact);
  // A directed double addition can land on the smallest single exactly.
  check(2u << 22, 0x00800000, 0x00800000, 1, 1, kUnderflow | kInexact);
  check(3u << 22, 0x00800000, 0x00800000, 1, 1, kUnderflow | kInexact);
  check(1u << 22, 0x80800000, 0x00800000, 0x80000001, 0x80000001, kUnderflow | kInexact);
  check(0, 0x00800000, 0x3f000000, 0, 0x00400000, 0);
  check(0, 0x7f7fffff, 0x40000000, 0, 0x7f800000, kOverflow | kInexact);
  constexpr uint32_t kFz = 1u << 24;
  constexpr uint32_t kIdc = 1u << 7;
  constexpr uint32_t kIoc = 1u;
  check(kFz, 1, 0x3f800000, 0, 0, kIdc);
  for (uint32_t mode = 0; mode < 4; ++mode) {
    SCOPED_TRACE(mode);
    const uint32_t fpcr = kFz | (mode << 22);
    // Tiny before rounding, even if the binary64 sum would round up to
    // the smallest normal and raise inexact. FZ raises only UFC.
    check(fpcr, 0x00800000, 0x3f000000, 0, 0, kUnderflow);
    check(fpcr, 0x80800000, 0x00800000, 0x00800000, 0, kUnderflow);
    check(fpcr, 0x00800000, 0x00800000, 0x80800000, 0x80000000, kUnderflow);
    check(fpcr, 0x80800000, 0x34000001, 0x00800001, 0, kUnderflow);
    check(fpcr, 0x80800000, 0x34000000, 0x00800001, 0x00800000, 0);
    check(fpcr, 0x80800000, 0x3f800001, 0x00800000, 0x80000000, kUnderflow);
    check(fpcr, 0x80800000, 0x3f800000, 0x00800000, mode == 2 ? 0x80000000 : 0, 0);
  }
  check(0, 0x80800000, 0x00800000, 0x00800000, 0x00800000, kUnderflow | kInexact);
  // With FZ clear, a subnormal must not cause IDC, even through libm.
  check(0, 0x7f800000, 1, 0, 0x7f800000, 0);
  check(0, 0x80000001, 0x7f800000, 0, 0xff800000, 0);
  check(0, 0x7f800000, 0x3f800000, 1, 0x7f800000, 0);
  check(0, 0x7f800000, 1, 0x7fc00123, 0x7fc00123, 0);
  check(0, 0x7f800000, 1, 0x7f800123, 0x7fc00123, kIoc);
  check(kFz, 0x7f800000, 1, 0x7fc00123, 0x7fc00000, kIdc | kIoc);
  check(kFz, 0x7f800000, 1, 0x7f800123, 0x7fc00123, kIdc | kIoc);
}
#endif

// crc32b w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32b) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x00000000000000abULL;
    Interpret(0x1ac24020U);  // crc32b w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x000000001fc8b738ULL);
}

// crc32b w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32b_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x1ac24020U);  // crc32b w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32b w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32b_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0x00000000000000ffULL;
    Interpret(0x1ac24020U);  // crc32b w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000ffffffULL);
}

// crc32h w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32h) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x000000000000beefULL;
    Interpret(0x1ac24420U);  // crc32h w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000090d164a3ULL);
}

// crc32h w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32h_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x1ac24420U);  // crc32h w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32h w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32h_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0x000000000000ffffULL;
    Interpret(0x1ac24420U);  // crc32h w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x000000000000ffffULL);
}

// crc32w w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32w) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x00000000deadbeefULL;
    Interpret(0x1ac24820U);  // crc32w w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x00000000b537e7cdULL);
}

// crc32w w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32w_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x1ac24820U);  // crc32w w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32w w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32w_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0x00000000ffffffffULL;
    Interpret(0x1ac24820U);  // crc32w w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32x w0, w1, x2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32x) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x0123456789abcdefULL;
    Interpret(0x9ac24c20U);  // crc32x w0, w1, x2
    EXPECT_EQ(state_.cpu.x[0], 0x000000009b62eadfULL);
}

// crc32x w0, w1, x2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32x_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x9ac24c20U);  // crc32x w0, w1, x2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32x w0, w1, x2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32x_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0xffffffffffffffffULL;
    Interpret(0x9ac24c20U);  // crc32x w0, w1, x2
    EXPECT_EQ(state_.cpu.x[0], 0x00000000debb20e3ULL);
}

// crc32cb w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cb) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x00000000000000abULL;
    Interpret(0x1ac25020U);  // crc32cb w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x00000000c0912609ULL);
}

// crc32cb w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cb_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x1ac25020U);  // crc32cb w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32cb w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cb_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0x00000000000000ffULL;
    Interpret(0x1ac25020U);  // crc32cb w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000ffffffULL);
}

// crc32ch w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32ch) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x000000000000beefULL;
    Interpret(0x1ac25420U);  // crc32ch w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x00000000d78220dcULL);
}

// crc32ch w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32ch_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x1ac25420U);  // crc32ch w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32ch w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32ch_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0x000000000000ffffULL;
    Interpret(0x1ac25420U);  // crc32ch w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x000000000000ffffULL);
}

// crc32cw w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cw) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x00000000deadbeefULL;
    Interpret(0x1ac25820U);  // crc32cw w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x00000000f3ed4b20ULL);
}

// crc32cw w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cw_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x1ac25820U);  // crc32cw w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32cw w0, w1, w2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cw_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0x00000000ffffffffULL;
    Interpret(0x1ac25820U);  // crc32cw w0, w1, w2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32cx w0, w1, x2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cx) {
    state_.cpu.x[1] = 0x0000000012345678ULL;
    state_.cpu.x[2] = 0x0123456789abcdefULL;
    Interpret(0x9ac25c20U);  // crc32cx w0, w1, x2
    EXPECT_EQ(state_.cpu.x[0], 0x00000000a3d207beULL);
}

// crc32cx w0, w1, x2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cx_zero) {
    state_.cpu.x[1] = 0x0000000000000000ULL;
    state_.cpu.x[2] = 0x0000000000000000ULL;
    Interpret(0x9ac25c20U);  // crc32cx w0, w1, x2
    EXPECT_EQ(state_.cpu.x[0], 0x0000000000000000ULL);
}

// crc32cx w0, w1, x2
TEST_F(Arm64InterpreterOnlyTest, Crc32_crc32cx_ones) {
    state_.cpu.x[1] = 0x00000000ffffffffULL;
    state_.cpu.x[2] = 0xffffffffffffffffULL;
    Interpret(0x9ac25c20U);  // crc32cx w0, w1, x2
    EXPECT_EQ(state_.cpu.x[0], 0x00000000b798b438ULL);
}

// tbl v0.8b, {v1.16b}, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Tbl_1reg_8b) {
    SetVReg(1, 0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
    SetVReg(2, 0x0706050403020100ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x0e020020U);  // tbl v0.8b, {v1.16b}, v2.8b
    EXPECT_VREG(0, 0x1716151413121110ULL, 0x0000000000000000ULL);
}

// tbl v0.16b, {v1.16b}, v2.16b
TEST_F(Arm64InterpreterOnlyTest, Tbl_1reg_16b_oob) {
    SetVReg(1, 0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
    SetVReg(2, 0x0903ff11100f0500ULL, 0x070e0c0a08040201ULL);
    SetVReg(0, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaaaULL);
    Interpret(0x4e020020U);  // tbl v0.16b, {v1.16b}, v2.16b
    EXPECT_VREG(0, 0x19130000001f1510ULL, 0x171e1c1a18141211ULL);
}

// tbl v0.8b, {v1.16b, v2.16b}, v3.8b
TEST_F(Arm64InterpreterOnlyTest, Tbl_2reg_8b) {
    SetVReg(1, 0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
    SetVReg(2, 0x2726252423222120ULL, 0x2f2e2d2c2b2a2928ULL);
    SetVReg(3, 0x110f1405201f1000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x0e032020U);  // tbl v0.8b, {v1.16b, v2.16b}, v3.8b
    EXPECT_VREG(0, 0x211f2415002f2010ULL, 0x0000000000000000ULL);
}

// tbl v0.16b, {v1.16b, v2.16b, v3.16b}, v4.16b
TEST_F(Arm64InterpreterOnlyTest, Tbl_3reg_16b) {
    SetVReg(1, 0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
    SetVReg(2, 0x2726252423222120ULL, 0x2f2e2d2c2b2a2928ULL);
    SetVReg(3, 0x3736353433323130ULL, 0x3f3e3d3c3b3a3938ULL);
    SetVReg(4, 0x14280a302f201000ULL, 0x2107060504030201ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e044020U);  // tbl v0.16b, {v1.16b, v2.16b, v3.16b}, v4.16b
    EXPECT_VREG(0, 0x24381a003f302010ULL, 0x3117161514131211ULL);
}

// tbl v0.8b, {v1.16b, v2.16b, v3.16b, v4.16b}, v5.8b
TEST_F(Arm64InterpreterOnlyTest, Tbl_4reg_8b) {
    SetVReg(1, 0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
    SetVReg(2, 0x2726252423222120ULL, 0x2f2e2d2c2b2a2928ULL);
    SetVReg(3, 0x3736353433323130ULL, 0x3f3e3d3c3b3a3938ULL);
    SetVReg(4, 0x4746454443424140ULL, 0x4f4e4d4c4b4a4948ULL);
    SetVReg(5, 0x370a403f30201000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x0e056020U);  // tbl v0.8b, {v1.16b, v2.16b, v3.16b, v4.16b}, v5.8b
    EXPECT_VREG(0, 0x471a004f40302010ULL, 0x0000000000000000ULL);
}

// tbx v0.8b, {v1.16b}, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Tbx_1reg_8b_keep) {
    SetVReg(1, 0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
    SetVReg(2, 0x04ff030211100100ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x8786858483828180ULL, 0x8f8e8d8c8b8a8988ULL);
    Interpret(0x0e021020U);  // tbx v0.8b, {v1.16b}, v2.8b
    EXPECT_VREG(0, 0x1486131283821110ULL, 0x0000000000000000ULL);
}

// tbx v0.16b, {v1.16b, v2.16b}, v3.16b
TEST_F(Arm64InterpreterOnlyTest, Tbx_2reg_16b_keep) {
    SetVReg(1, 0x1716151413121110ULL, 0x1f1e1d1c1b1a1918ULL);
    SetVReg(2, 0x2726252423222120ULL, 0x2f2e2d2c2b2a2928ULL);
    SetVReg(3, 0x110f140521201f00ULL, 0xff07060504030201ULL);
    SetVReg(0, 0x9796959493929190ULL, 0x9f9e9d9c9b9a9998ULL);
    Interpret(0x4e033020U);  // tbx v0.16b, {v1.16b, v2.16b}, v3.16b
    EXPECT_VREG(0, 0x211f241593922f10ULL, 0x9f17161514131211ULL);
}

// zip1 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Perm_zip1_4s) {
    SetVReg(1, 0x2222222211111111ULL, 0x4444444433333333ULL);
    SetVReg(2, 0xbbbbbbbbaaaaaaaaULL, 0xddddddddccccccccULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e823820U);  // zip1 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0xaaaaaaaa11111111ULL, 0xbbbbbbbb22222222ULL);
}

// zip2 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Perm_zip2_4s) {
    SetVReg(1, 0x2222222211111111ULL, 0x4444444433333333ULL);
    SetVReg(2, 0xbbbbbbbbaaaaaaaaULL, 0xddddddddccccccccULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e827820U);  // zip2 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0xcccccccc33333333ULL, 0xdddddddd44444444ULL);
}

// uzp1 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Perm_uzp1_4s) {
    SetVReg(1, 0x2222222211111111ULL, 0x4444444433333333ULL);
    SetVReg(2, 0xbbbbbbbbaaaaaaaaULL, 0xddddddddccccccccULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e821820U);  // uzp1 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0x3333333311111111ULL, 0xccccccccaaaaaaaaULL);
}

// uzp2 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Perm_uzp2_4s) {
    SetVReg(1, 0x2222222211111111ULL, 0x4444444433333333ULL);
    SetVReg(2, 0xbbbbbbbbaaaaaaaaULL, 0xddddddddccccccccULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e825820U);  // uzp2 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0x4444444422222222ULL, 0xddddddddbbbbbbbbULL);
}

// trn1 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Perm_trn1_4s) {
    SetVReg(1, 0x2222222211111111ULL, 0x4444444433333333ULL);
    SetVReg(2, 0xbbbbbbbbaaaaaaaaULL, 0xddddddddccccccccULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e822820U);  // trn1 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0xaaaaaaaa11111111ULL, 0xcccccccc33333333ULL);
}

// trn2 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Perm_trn2_4s) {
    SetVReg(1, 0x2222222211111111ULL, 0x4444444433333333ULL);
    SetVReg(2, 0xbbbbbbbbaaaaaaaaULL, 0xddddddddccccccccULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e826820U);  // trn2 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0xbbbbbbbb22222222ULL, 0xdddddddd44444444ULL);
}

// zip1 v0.8b, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Perm_zip1_8b) {
    SetVReg(1, 0x0706050403020100ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x4746454443424140ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x0e023820U);  // zip1 v0.8b, v1.8b, v2.8b
    EXPECT_VREG(0, 0x4303420241014000ULL, 0x0000000000000000ULL);
}

// uzp1 v0.8b, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Perm_uzp1_8b) {
    SetVReg(1, 0x0706050403020100ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x4746454443424140ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x0e021820U);  // uzp1 v0.8b, v1.8b, v2.8b
    EXPECT_VREG(0, 0x4644424006040200ULL, 0x0000000000000000ULL);
}

// trn2 v0.8b, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Perm_trn2_8b) {
    SetVReg(1, 0x0706050403020100ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x4746454443424140ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x0e026820U);  // trn2 v0.8b, v1.8b, v2.8b
    EXPECT_VREG(0, 0x4707450543034101ULL, 0x0000000000000000ULL);
}

// addv b0, v1.8b
TEST_F(Arm64InterpreterOnlyTest, Addv_8b) {
    SetVReg(1, 0x0807060504030201ULL, 0x100f0e0d0c0b0a09ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x0e31b820U);  // addv b0, v1.8b
    EXPECT_VREG(0, 0x0000000000000024ULL, 0x0000000000000000ULL);
}

// addv b0, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Addv_16b) {
    SetVReg(1, 0x0807060504030201ULL, 0x100f0e0d0c0b0a09ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x4e31b820U);  // addv b0, v1.16b
    EXPECT_VREG(0, 0x0000000000000088ULL, 0x0000000000000000ULL);
}

// addv h0, v1.4h
TEST_F(Arm64InterpreterOnlyTest, Addv_4h) {
    SetVReg(1, 0x0400030002000100ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x0e71b820U);  // addv h0, v1.4h
    EXPECT_VREG(0, 0x0000000000000a00ULL, 0x0000000000000000ULL);
}

// addv s0, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Addv_4s) {
    SetVReg(1, 0x0000002000000010ULL, 0x0000004000000030ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x4eb1b820U);  // addv s0, v1.4s
    EXPECT_VREG(0, 0x00000000000000a0ULL, 0x0000000000000000ULL);
}

// smaxv b0, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Smaxv_16b) {
    SetVReg(1, 0x40302010fe01807fULL, 0x337e81ff00706050ULL);
    SetVReg(0, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaaaULL);
    Interpret(0x4e30a820U);  // smaxv b0, v1.16b
    EXPECT_VREG(0, 0x000000000000007fULL, 0x0000000000000000ULL);
}

// sminv b0, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Sminv_16b) {
    SetVReg(1, 0x40302010fe01807fULL, 0x337e81ff00706050ULL);
    SetVReg(0, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaaaULL);
    Interpret(0x4e31a820U);  // sminv b0, v1.16b
    EXPECT_VREG(0, 0x0000000000000080ULL, 0x0000000000000000ULL);
}

// umaxv b0, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Umaxv_16b) {
    SetVReg(1, 0x40302010fe01807fULL, 0x337e81ff00706050ULL);
    SetVReg(0, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaaaULL);
    Interpret(0x6e30a820U);  // umaxv b0, v1.16b
    EXPECT_VREG(0, 0x00000000000000ffULL, 0x0000000000000000ULL);
}

// uminv b0, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Uminv_16b) {
    SetVReg(1, 0x40302010fe01807fULL, 0x337e81ff00706050ULL);
    SetVReg(0, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaaaULL);
    Interpret(0x6e31a820U);  // uminv b0, v1.16b
    EXPECT_VREG(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
}

// smaxv s0, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Smaxv_4s) {
    SetVReg(1, 0xffffffff00000001ULL, 0x800000007fffffffULL);
    SetVReg(0, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaaaULL);
    Interpret(0x4eb0a820U);  // smaxv s0, v1.4s
    EXPECT_VREG(0, 0x000000007fffffffULL, 0x0000000000000000ULL);
}

// sminv s0, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Sminv_4s) {
    SetVReg(1, 0xffffffff00000001ULL, 0x800000007fffffffULL);
    SetVReg(0, 0xaaaaaaaaaaaaaaaaULL, 0xaaaaaaaaaaaaaaaaULL);
    Interpret(0x4eb1a820U);  // sminv s0, v1.4s
    EXPECT_VREG(0, 0x0000000080000000ULL, 0x0000000000000000ULL);
}

// fmaxv s0, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Fmaxv_4s) {
    SetVReg(1, 0xc000000040600000ULL, 0x3f80000040e80000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6e30f820U);  // fmaxv s0, v1.4s
    EXPECT_VREG(0, 0x0000000040e80000ULL, 0x0000000000000000ULL);
}

// fminv s0, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Fminv_4s) {
    SetVReg(1, 0xc000000040600000ULL, 0x3f80000040e80000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6eb0f820U);  // fminv s0, v1.4s
    EXPECT_VREG(0, 0x00000000c0000000ULL, 0x0000000000000000ULL);
}

// fmaxnmv s0, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Fmaxnmv_4s_nan) {
    SetVReg(1, 0x7fc000003fc00000ULL, 0xc040000041100000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6e30c820U);  // fmaxnmv s0, v1.4s
    EXPECT_VREG(0, 0x0000000041100000ULL, 0x0000000000000000ULL);
}

// fminnmv s0, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Fminnmv_4s_nan) {
    SetVReg(1, 0x7fc000003fc00000ULL, 0xc040000041100000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6eb0c820U);  // fminnmv s0, v1.4s
    EXPECT_VREG(0, 0x00000000c0400000ULL, 0x0000000000000000ULL);
}

// addp v0.16b, v1.16b, v2.16b
TEST_F(Arm64InterpreterOnlyTest, Addp_16b) {
    SetVReg(1, 0x0807060504030201ULL, 0x100f0e0d0c0b0a09ULL);
    SetVReg(2, 0x2827262524232221ULL, 0x302f2e2d2c2b2a29ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e22bc20U);  // addp v0.16b, v1.16b, v2.16b
    EXPECT_VREG(0, 0x1f1b17130f0b0703ULL, 0x5f5b57534f4b4743ULL);
}

// addp v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Addp_4s) {
    SetVReg(1, 0x000000140000000aULL, 0x000000280000001eULL);
    SetVReg(2, 0x0000000200000001ULL, 0x0000000400000003ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4ea2bc20U);  // addp v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0x000000460000001eULL, 0x0000000700000003ULL);
}

// addp d0, v1.2d
TEST_F(Arm64InterpreterOnlyTest, Addp_scalar_d) {
    SetVReg(1, 0x0000000100000002ULL, 0x0000000300000004ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5ef1b820U);  // addp d0, v1.2d
    EXPECT_VREG(0, 0x0000000400000006ULL, 0x0000000000000000ULL);
}

// smaxp v0.8b, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Smaxp_8b) {
    SetVReg(1, 0x66554433fe01807fULL, 0x0000000000000000ULL);
    SetVReg(2, 0xc040d030e020f010ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x0e22a420U);  // smaxp v0.8b, v1.8b, v2.8b
    EXPECT_VREG(0, 0x403020106644017fULL, 0x0000000000000000ULL);
}

// sminp v0.8b, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Sminp_8b) {
    SetVReg(1, 0x66554433fe01807fULL, 0x0000000000000000ULL);
    SetVReg(2, 0xc040d030e020f010ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x0e22ac20U);  // sminp v0.8b, v1.8b, v2.8b
    EXPECT_VREG(0, 0xc0d0e0f05533fe80ULL, 0x0000000000000000ULL);
}

// umaxp v0.8b, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Umaxp_8b) {
    SetVReg(1, 0x66554433fe01807fULL, 0x0000000000000000ULL);
    SetVReg(2, 0xc040d030e020f010ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x2e22a420U);  // umaxp v0.8b, v1.8b, v2.8b
    EXPECT_VREG(0, 0xc0d0e0f06644fe80ULL, 0x0000000000000000ULL);
}

// uminp v0.8b, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Uminp_8b) {
    SetVReg(1, 0x66554433fe01807fULL, 0x0000000000000000ULL);
    SetVReg(2, 0xc040d030e020f010ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x2e22ac20U);  // uminp v0.8b, v1.8b, v2.8b
    EXPECT_VREG(0, 0x403020105533017fULL, 0x0000000000000000ULL);
}

// faddp v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Faddp_4s) {
    SetVReg(1, 0x400000003f800000ULL, 0x4080000040400000ULL);
    SetVReg(2, 0x41a0000041200000ULL, 0x4220000041f00000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6e22d420U);  // faddp v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0x40e0000040400000ULL, 0x428c000041f00000ULL);
}

// faddp s0, v1.2s
TEST_F(Arm64InterpreterOnlyTest, Faddp_scalar_s) {
    SetVReg(1, 0x40c0000040a00000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x7e30d820U);  // faddp s0, v1.2s
    EXPECT_VREG(0, 0x0000000041300000ULL, 0x0000000000000000ULL);
}

// faddp d0, v1.2d
TEST_F(Arm64InterpreterOnlyTest, Faddp_scalar_d) {
    SetVReg(1, 0x3ff8000000000000ULL, 0x4004000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x7e70d820U);  // faddp d0, v1.2d
    EXPECT_VREG(0, 0x4010000000000000ULL, 0x0000000000000000ULL);
}

// sqdmulh v0.4h, v1.4h, v2.4h
TEST_F(Arm64InterpreterOnlyTest, Sqdmulh_4h) {
    SetVReg(1, 0x0800100020004000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x2000200040004000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x0e62b420U);  // sqdmulh v0.4h, v1.4h, v2.4h
    EXPECT_VREG(0, 0x0200040010002000ULL, 0x0000000000000000ULL);
}

// sqrdmulh v0.4h, v1.4h, v2.4h
TEST_F(Arm64InterpreterOnlyTest, Sqrdmulh_4h) {
    SetVReg(1, 0x0800100020004000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x2000200040004000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x2e62b420U);  // sqrdmulh v0.4h, v1.4h, v2.4h
    EXPECT_VREG(0, 0x0200040010002000ULL, 0x0000000000000000ULL);
}

// sqdmulh v0.4h, v1.4h, v2.4h
TEST_F(Arm64InterpreterOnlyTest, Sqdmulh_4h_sat) {
    SetVReg(1, 0x8000800080008000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x8000800080008000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x0e62b420U);  // sqdmulh v0.4h, v1.4h, v2.4h
    EXPECT_VREG(0, 0x7fff7fff7fff7fffULL, 0x0000000000000000ULL);
}

// sqdmulh v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sqdmulh_4s) {
    SetVReg(1, 0x7fffffff40000000ULL, 0x8000000000010000ULL);
    SetVReg(2, 0x7fffffff40000000ULL, 0x8000000000020000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4ea2b420U);  // sqdmulh v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0x7ffffffe20000000ULL, 0x7fffffff00000004ULL);
}

// sqdmulh h0, h1, h2
TEST_F(Arm64InterpreterOnlyTest, Sqdmulh_scalar_h) {
    SetVReg(1, 0x0000000000004000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x0000000000004000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5e62b420U);  // sqdmulh h0, h1, h2
    EXPECT_VREG(0, 0x0000000000002000ULL, 0x0000000000000000ULL);
}

// sqrdmulh s0, s1, s2
TEST_F(Arm64InterpreterOnlyTest, Sqrdmulh_scalar_s_sat) {
    SetVReg(1, 0x0000000080000000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x0000000080000000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x7ea2b420U);  // sqrdmulh s0, s1, s2
    // (2 * INT32_MIN * INT32_MIN + (1 << 31)) >> 32 == 1 << 31 -> saturates to INT32_MAX.
    EXPECT_VREG(0, 0x000000007fffffffULL, 0x0000000000000000ULL);
}

// Scalar by-element signed saturating doubling multiply. These encodings used
// to raise SIGILL (decoder Undefined); they now interpret.

// sqdmulh s0, s1, v2.s[0]: (2 * 2^30 * 2^30) >> 32 == 2^29.
TEST_F(Arm64InterpreterOnlyTest, SqdmulhScalarIdx_s) {
    SetVReg(1, 0x0000000040000000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x0000000040000000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5f82c020U);  // sqdmulh s0, s1, v2.s[0]
    EXPECT_VREG(0, 0x0000000020000000ULL, 0x0000000000000000ULL);
}

// sqdmulh s0, s1, v2.s[1]: selects lane 1 of Vm (lane 0 is zero, so a wrong
// lane would give 0). Proves the index math.
TEST_F(Arm64InterpreterOnlyTest, SqdmulhScalarIdx_s_lane1) {
    SetVReg(1, 0x0000000040000000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x4000000000000000ULL, 0x0000000000000000ULL);  // v2.s[1]=0x40000000
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5fa2c020U);  // sqdmulh s0, s1, v2.s[1]
    EXPECT_VREG(0, 0x0000000020000000ULL, 0x0000000000000000ULL);
}

// sqrdmulh s0, s1, v2.s[0] with INT32_MIN operands: rounded high half saturates.
TEST_F(Arm64InterpreterOnlyTest, SqrdmulhScalarIdx_s_sat) {
    SetVReg(1, 0x0000000080000000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x0000000080000000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5f82d020U);  // sqrdmulh s0, s1, v2.s[0]
    EXPECT_VREG(0, 0x000000007fffffffULL, 0x0000000000000000ULL);
}

// sqdmull d0, s1, v2.s[0]: widening 2*2^30*2^30 == 2^61 into the 64-bit lane.
TEST_F(Arm64InterpreterOnlyTest, SqdmullScalarIdx_s_to_d) {
    SetVReg(1, 0x0000000040000000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x0000000040000000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5f82b020U);  // sqdmull d0, s1, v2.s[0]
    EXPECT_VREG(0, 0x2000000000000000ULL, 0x0000000000000000ULL);
}

// sqdmull d0, s1, v2.s[0] with INT32_MIN operands: only (INT_MIN,INT_MIN)
// saturates, to INT64_MAX.
TEST_F(Arm64InterpreterOnlyTest, SqdmullScalarIdx_s_to_d_sat) {
    SetVReg(1, 0x0000000080000000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x0000000080000000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5f82b020U);  // sqdmull d0, s1, v2.s[0]
    EXPECT_VREG(0, 0x7fffffffffffffffULL, 0x0000000000000000ULL);
}

// sqdmulh h0, h1, v2.h[0]: H form, (2 * 2^14 * 2^14) >> 16 == 2^13.
TEST_F(Arm64InterpreterOnlyTest, SqdmulhScalarIdx_h) {
    SetVReg(1, 0x0000000000004000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x0000000000004000ULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5f42c020U);  // sqdmulh h0, h1, v2.h[0]
    EXPECT_VREG(0, 0x0000000000002000ULL, 0x0000000000000000ULL);
}

// sqdmull s0, h1, v2.h[3]: H->S widening with a high lane index.
TEST_F(Arm64InterpreterOnlyTest, SqdmullScalarIdx_h_to_s_lane3) {
    SetVReg(1, 0x0000000000004000ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x4000000000000000ULL, 0x0000000000000000ULL);  // v2.h[3]=0x4000
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5f72b020U);  // sqdmull s0, h1, v2.h[3]
    EXPECT_VREG(0, 0x0000000020000000ULL, 0x0000000000000000ULL);
}

// aese v0.16b, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Aese) {
    SetVReg(0, 0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL);
    SetVReg(1, 0x0f0f0f0f0f0f0f0fULL, 0x0f0f0f0f0f0f0f0fULL);
    Interpret(0x4e284820U);  // aese v0.16b, v1.16b
    EXPECT_VREG(0, 0xfe7c6f2b636b6776ULL, 0xf201ab7b30d777c5ULL);
}

// aesd v0.16b, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Aesd) {
    SetVReg(0, 0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL);
    SetVReg(1, 0x0f0f0f0f0f0f0f0fULL, 0x0f0f0f0f0f0f0f0fULL);
    Interpret(0x4e285820U);  // aesd v0.16b, v1.16b
    EXPECT_VREG(0, 0x3009d79ebf366afbULL, 0x8140a5d552f3a338ULL);
}

// aesmc v0.16b, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Aesmc) {
    SetVReg(1, 0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x4e286820U);  // aesmc v0.16b, v1.16b
    EXPECT_VREG(0, 0x0104030605000702ULL, 0x090c0b0e0d080f0aULL);
}

// aesimc v0.16b, v1.16b
TEST_F(Arm64InterpreterOnlyTest, Aesimc) {
    SetVReg(1, 0x0706050403020100ULL, 0x0f0e0d0c0b0a0908ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x4e287820U);  // aesimc v0.16b, v1.16b
    EXPECT_VREG(0, 0x090c0b0e0d080f0aULL, 0x0104030605000702ULL);
}

// sha1c q0, s1, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sha1C) {
    SetVReg(0, 0xefcdab8967452301ULL, 0x1032547698badcfeULL);
    SetVReg(1, 0x00000000c3d2e1f0ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x2222222211111111ULL, 0x4444444433333333ULL);
    Interpret(0x5e020020U);  // sha1c q0, s1, v2.4s
    EXPECT_VREG(0, 0x1caebb0f33e059c9ULL, 0xd590cc0a3dad9ec0ULL);
}

// sha1p q0, s1, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sha1P) {
    SetVReg(0, 0xefcdab8967452301ULL, 0x1032547698badcfeULL);
    SetVReg(1, 0x00000000c3d2e1f0ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x2222222211111111ULL, 0x4444444433333333ULL);
    Interpret(0x5e021020U);  // sha1p q0, s1, v2.4s
    EXPECT_VREG(0, 0xd4d79367dc17e052ULL, 0x89335d8b5403f45eULL);
}

// sha1m q0, s1, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sha1M) {
    SetVReg(0, 0xefcdab8967452301ULL, 0x1032547698badcfeULL);
    SetVReg(1, 0x00000000c3d2e1f0ULL, 0x0000000000000000ULL);
    SetVReg(2, 0x2222222211111111ULL, 0x4444444433333333ULL);
    Interpret(0x5e022020U);  // sha1m q0, s1, v2.4s
    EXPECT_VREG(0, 0xfd7e55a1c5943025ULL, 0xd590cc0a1dab79b9ULL);
}

// sha1h s0, s1
TEST_F(Arm64InterpreterOnlyTest, Sha1h) {
    SetVReg(1, 0x000000000000000fULL, 0x0000000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x5e280820U);  // sha1h s0, s1
    EXPECT_VREG(0, 0x00000000c0000003ULL, 0x0000000000000000ULL);
}

// sha1su0 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sha1su0) {
    SetVReg(0, 0x0000000200000001ULL, 0x0000000400000003ULL);
    SetVReg(1, 0x0000000600000005ULL, 0x0000000800000007ULL);
    SetVReg(2, 0x0000000a00000009ULL, 0x0000000c0000000bULL);
    Interpret(0x5e023020U);  // sha1su0 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0x0000000c0000000bULL, 0x0000000e0000000dULL);
}

// sha1su1 v0.4s, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Sha1su1) {
    SetVReg(0, 0x0000002000000010ULL, 0x0000004000000030ULL);
    SetVReg(1, 0x0000000200000001ULL, 0x0000000400000003ULL);
    Interpret(0x5e281820U);  // sha1su1 v0.4s, v1.4s
    EXPECT_VREG(0, 0x0000004600000024ULL, 0x000000c800000068ULL);
}

// sha256h q0, q1, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sha256h) {
    SetVReg(0, 0xbb67ae856a09e667ULL, 0xa54ff53a3c6ef372ULL);
    SetVReg(1, 0x9b05688c510e527fULL, 0x5be0cd191f83d9abULL);
    SetVReg(2, 0x71374491428a2f98ULL, 0xe9b5dba5b5c0fbcfULL);
    Interpret(0x5e024020U);  // sha256h q0, q1, v2.4s
    EXPECT_VREG(0, 0xf3dd6c3f0a24b1aaULL, 0xfc08884d7ad96290ULL);
}

// sha256h2 q0, q1, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sha256h2) {
    SetVReg(0, 0x59f111f13956c25bULL, 0xab1c5ed5923f82a4ULL);
    SetVReg(1, 0x71374491428a2f98ULL, 0xe9b5dba5b5c0fbcfULL);
    SetVReg(2, 0x71374491428a2f98ULL, 0xe9b5dba5b5c0fbcfULL);
    Interpret(0x5e025020U);  // sha256h2 q0, q1, v2.4s
    EXPECT_VREG(0, 0xf7631015aa1b0fb6ULL, 0xffb8c754578c546fULL);
}

// sha256su0 v0.4s, v1.4s
TEST_F(Arm64InterpreterOnlyTest, Sha256su0) {
    SetVReg(0, 0x89abcdef01234567ULL, 0xfeedfacedeadbeefULL);
    SetVReg(1, 0x000000000f0f0f0fULL, 0x0000000000000000ULL);
    Interpret(0x5e282820U);  // sha256su0 v0.4s, v1.4s
    EXPECT_VREG(0, 0x357ee8fa3e8111b3ULL, 0xdb2a370adb419a06ULL);
}

// sha256su1 v0.4s, v1.4s, v2.4s
TEST_F(Arm64InterpreterOnlyTest, Sha256su1) {
    SetVReg(0, 0x2222222211111111ULL, 0x4444444433333333ULL);
    SetVReg(1, 0xaaaaaaaa00000000ULL, 0xccccccccbbbbbbbbULL);
    SetVReg(2, 0x6666666655555555ULL, 0x8888888877777777ULL);
    Interpret(0x5e026020U);  // sha256su1 v0.4s, v1.4s, v2.4s
    EXPECT_VREG(0, 0x3355555411044443ULL, 0x99a5e42eaaadabb2ULL);
}

// fcadd v0.4s, v1.4s, v2.4s, #90
TEST_F(Arm64InterpreterOnlyTest, Fcadd_4s_90) {
    SetVReg(1, 0x400000003f800000ULL, 0x4080000040400000ULL);
    SetVReg(2, 0x41a0000041200000ULL, 0x4220000041f00000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6e82e420U);  // fcadd v0.4s, v1.4s, v2.4s, #90
    EXPECT_VREG(0, 0x41400000c1980000ULL, 0x42080000c2140000ULL);
}

// fcadd v0.4s, v1.4s, v2.4s, #270
TEST_F(Arm64InterpreterOnlyTest, Fcadd_4s_270) {
    SetVReg(1, 0x400000003f800000ULL, 0x4080000040400000ULL);
    SetVReg(2, 0x41a0000041200000ULL, 0x4220000041f00000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6e82f420U);  // fcadd v0.4s, v1.4s, v2.4s, #270
    EXPECT_VREG(0, 0xc100000041a80000ULL, 0xc1d00000422c0000ULL);
}

// fcadd v0.2d, v1.2d, v2.2d, #90
TEST_F(Arm64InterpreterOnlyTest, Fcadd_2d_90) {
    SetVReg(1, 0x3ff0000000000000ULL, 0x4000000000000000ULL);
    SetVReg(2, 0x4024000000000000ULL, 0x4034000000000000ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6ec2e420U);  // fcadd v0.2d, v1.2d, v2.2d, #90
    EXPECT_VREG(0, 0xc033000000000000ULL, 0x4028000000000000ULL);
}

// fcmla v0.4s, v1.4s, v2.4s, #0
TEST_F(Arm64InterpreterOnlyTest, Fcmla_4s_0) {
    SetVReg(0, 0x4348000042c80000ULL, 0x43c8000043960000ULL);
    SetVReg(1, 0x400000003f800000ULL, 0x4080000040400000ULL);
    SetVReg(2, 0x41a0000041200000ULL, 0x4220000041f00000ULL);
    Interpret(0x6e82c420U);  // fcmla v0.4s, v1.4s, v2.4s, #0
    EXPECT_VREG(0, 0x435c000042dc0000ULL, 0x4402000043c30000ULL);
}

// fcmla v0.4s, v1.4s, v2.4s, #90
TEST_F(Arm64InterpreterOnlyTest, Fcmla_4s_90) {
    SetVReg(0, 0x4348000042c80000ULL, 0x43c8000043960000ULL);
    SetVReg(1, 0x400000003f800000ULL, 0x4080000040400000ULL);
    SetVReg(2, 0x41a0000041200000ULL, 0x4220000041f00000ULL);
    Interpret(0x6e82cc20U);  // fcmla v0.4s, v1.4s, v2.4s, #90
    EXPECT_VREG(0, 0x435c000042700000ULL, 0x44020000430c0000ULL);
}

// fcmla v0.4s, v1.4s, v2.4s, #180
TEST_F(Arm64InterpreterOnlyTest, Fcmla_4s_180) {
    SetVReg(0, 0x4348000042c80000ULL, 0x43c8000043960000ULL);
    SetVReg(1, 0x400000003f800000ULL, 0x4080000040400000ULL);
    SetVReg(2, 0x41a0000041200000ULL, 0x4220000041f00000ULL);
    Interpret(0x6e82d420U);  // fcmla v0.4s, v1.4s, v2.4s, #180
    EXPECT_VREG(0, 0x4334000042b40000ULL, 0x438c000043520000ULL);
}

// fcmla v0.4s, v1.4s, v2.4s, #270
TEST_F(Arm64InterpreterOnlyTest, Fcmla_4s_270) {
    SetVReg(0, 0x4348000042c80000ULL, 0x43c8000043960000ULL);
    SetVReg(1, 0x400000003f800000ULL, 0x4080000040400000ULL);
    SetVReg(2, 0x41a0000041200000ULL, 0x4220000041f00000ULL);
    Interpret(0x6e82dc20U);  // fcmla v0.4s, v1.4s, v2.4s, #270
    EXPECT_VREG(0, 0x43340000430c0000ULL, 0x438c000043e60000ULL);
}

// sdot v0.4s, v1.16b, v2.16b
TEST_F(Arm64InterpreterOnlyTest, Sdot_4s) {
    SetVReg(1, 0x0807060504030201ULL, 0x281e140afcfdfeffULL);
    SetVReg(2, 0x0101010102020202ULL, 0x0303030301010101ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4e829420U);  // sdot v0.4s, v1.16b, v2.16b
    EXPECT_VREG(0, 0x0000001a00000014ULL, 0x0000012cfffffff6ULL);
}

// udot v0.4s, v1.16b, v2.16b
TEST_F(Arm64InterpreterOnlyTest, Udot_4s) {
    SetVReg(1, 0x0807060504030201ULL, 0x281e140afcfdfeffULL);
    SetVReg(2, 0x0101010102020202ULL, 0x0303030301010101ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x6e829420U);  // udot v0.4s, v1.16b, v2.16b
    EXPECT_VREG(0, 0x0000001a00000014ULL, 0x0000012c000003f6ULL);
}

// sdot v0.4s, v1.16b, v2.4b[1]
TEST_F(Arm64InterpreterOnlyTest, Sdot_idx_4s) {
    SetVReg(1, 0x0807060504030201ULL, 0x281e140afcfdfeffULL);
    SetVReg(2, 0x0101010102020202ULL, 0x0303030301010101ULL);
    SetVReg(0, 0x0000000000000000ULL, 0x0000000000000000ULL);
    Interpret(0x4fa2e020U);  // sdot v0.4s, v1.16b, v2.4b[1]
    EXPECT_VREG(0, 0x0000001a0000000aULL, 0x00000064fffffff6ULL);
}

// udot v0.2s, v1.8b, v2.8b
TEST_F(Arm64InterpreterOnlyTest, Udot_2s) {
    SetVReg(1, 0x0807060504030201ULL, 0x281e140afcfdfeffULL);
    SetVReg(2, 0x0101010102020202ULL, 0x0303030301010101ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x2e829420U);  // udot v0.2s, v1.8b, v2.8b
    // UDOT accumulates: each lane is 0xFFFFFFFF (preset) + dot, mod 2^32
    // (lane0: +0x14 -> 0x13, lane1: +0x1a -> 0x19); upper half zeroed (2S form).
    EXPECT_VREG(0, 0x0000001900000013ULL, 0x0000000000000000ULL);
}

// fcvtxn v0.2s, v1.2d
TEST_F(Arm64InterpreterOnlyTest, Fcvtxn_vector) {
    SetVReg(1, 0x3ff8000000000000ULL, 0xc002000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x2e616820U);  // fcvtxn v0.2s, v1.2d
    EXPECT_VREG(0, 0xc01000003fc00000ULL, 0x0000000000000000ULL);
}

// fcvtxn s0, d1
TEST_F(Arm64InterpreterOnlyTest, Fcvtxn_scalar) {
    SetVReg(1, 0x400e000000000000ULL, 0x4022000000000000ULL);
    SetVReg(0, 0xffffffffffffffffULL, 0xffffffffffffffffULL);
    Interpret(0x7e616820U);  // fcvtxn s0, d1
    EXPECT_VREG(0, 0x0000000040700000ULL, 0x0000000000000000ULL);
}

// --- SHA-512 and SM3 (single-block digests) --------------------------------
//
// Run the published one-block "abc" message through the instruction sequence
// that crypto libraries use, so that a wrong operand lane in any round or
// schedule instruction changes the digest.

// FIPS 180-4 example: SHA-512("abc").
TEST_F(Arm64InterpreterOnlyTest, Sha512Digest) {
  static const uint64_t kK[80] = {
      0x428a2f98d728ae22ULL, 0x7137449123ef65cdULL, 0xb5c0fbcfec4d3b2fULL, 0xe9b5dba58189dbbcULL,
      0x3956c25bf348b538ULL, 0x59f111f1b605d019ULL, 0x923f82a4af194f9bULL, 0xab1c5ed5da6d8118ULL,
      0xd807aa98a3030242ULL, 0x12835b0145706fbeULL, 0x243185be4ee4b28cULL, 0x550c7dc3d5ffb4e2ULL,
      0x72be5d74f27b896fULL, 0x80deb1fe3b1696b1ULL, 0x9bdc06a725c71235ULL, 0xc19bf174cf692694ULL,
      0xe49b69c19ef14ad2ULL, 0xefbe4786384f25e3ULL, 0x0fc19dc68b8cd5b5ULL, 0x240ca1cc77ac9c65ULL,
      0x2de92c6f592b0275ULL, 0x4a7484aa6ea6e483ULL, 0x5cb0a9dcbd41fbd4ULL, 0x76f988da831153b5ULL,
      0x983e5152ee66dfabULL, 0xa831c66d2db43210ULL, 0xb00327c898fb213fULL, 0xbf597fc7beef0ee4ULL,
      0xc6e00bf33da88fc2ULL, 0xd5a79147930aa725ULL, 0x06ca6351e003826fULL, 0x142929670a0e6e70ULL,
      0x27b70a8546d22ffcULL, 0x2e1b21385c26c926ULL, 0x4d2c6dfc5ac42aedULL, 0x53380d139d95b3dfULL,
      0x650a73548baf63deULL, 0x766a0abb3c77b2a8ULL, 0x81c2c92e47edaee6ULL, 0x92722c851482353bULL,
      0xa2bfe8a14cf10364ULL, 0xa81a664bbc423001ULL, 0xc24b8b70d0f89791ULL, 0xc76c51a30654be30ULL,
      0xd192e819d6ef5218ULL, 0xd69906245565a910ULL, 0xf40e35855771202aULL, 0x106aa07032bbd1b8ULL,
      0x19a4c116b8d2d0c8ULL, 0x1e376c085141ab53ULL, 0x2748774cdf8eeb99ULL, 0x34b0bcb5e19b48a8ULL,
      0x391c0cb3c5c95a63ULL, 0x4ed8aa4ae3418acbULL, 0x5b9cca4f7763e373ULL, 0x682e6ff3d6b2b8a3ULL,
      0x748f82ee5defb2fcULL, 0x78a5636f43172f60ULL, 0x84c87814a1f0ab72ULL, 0x8cc702081a6439ecULL,
      0x90befffa23631e28ULL, 0xa4506cebde82bde9ULL, 0xbef9a3f7b2c67915ULL, 0xc67178f2e372532bULL,
      0xca273eceea26619cULL, 0xd186b8c721c0c207ULL, 0xeada7dd6cde0eb1eULL, 0xf57d4f7fee6ed178ULL,
      0x06f067aa72176fbaULL, 0x0a637dc5a2c898a6ULL, 0x113f9804bef90daeULL, 0x1b710b35131c471bULL,
      0x28db77f523047d84ULL, 0x32caab7b40c72493ULL, 0x3c9ebe0a15c9bebcULL, 0x431d67c49c100d4cULL,
      0x4cc5d4becb3e42b6ULL, 0x597f299cfc657e2aULL, 0x5fcb6fab3ad6faecULL, 0x6c44198c4a475817ULL,
  };
  static const uint64_t kInit[8] = {
      0x6a09e667f3bcc908ULL, 0xbb67ae8584caa73bULL, 0x3c6ef372fe94f82bULL, 0xa54ff53a5f1d36f1ULL,
      0x510e527fade682d1ULL, 0x9b05688c2b3e6c1fULL, 0x1f83d9abfb41bd6bULL, 0x5be0cd19137e2179ULL,
  };
  static const uint64_t kDigest[8] = {
      0xddaf35a193617abaULL, 0xcc417349ae204131ULL, 0x12e6fa4e89a97ea2ULL, 0x0a9eeee64b55d39aULL,
      0x2192992a274fc1a8ULL, 0x36ba3c23a3feebbdULL, 0x454d4423643ce80eULL, 0x2a9ac94fa54ca49fULL,
  };
  uint64_t w[80] = {0x6162638000000000ULL};
  w[15] = 24;
  for (unsigned i = 16; i < 80; i += 2) {
    SetVReg(0, w[i - 16], w[i - 15]);
    SetVReg(1, w[i - 14], w[i - 13]);
    Interpret(0xcec08020u);  // sha512su0 v0.2d, v1.2d
    SetVReg(1, w[i - 2], w[i - 1]);
    SetVReg(2, w[i - 7], w[i - 6]);
    Interpret(0xce628820u);  // sha512su1 v0.2d, v1.2d, v2.2d
    std::tie(w[i], w[i + 1]) = GetVReg(0);
  }
  auto [a, b, c, d, e, f, g, h] = std::to_array(kInit);
  for (unsigned i = 0; i < 80; i += 2) {
    SetVReg(0, g + kK[i + 1] + w[i + 1], h + kK[i] + w[i]);
    SetVReg(1, f, g);
    SetVReg(2, d, e);
    Interpret(0xce628020u);  // sha512h q0, q1, v2.2d
    const auto t1 = GetVReg(0);
    SetVReg(1, c, d);
    SetVReg(2, a, b);
    Interpret(0xce628420u);  // sha512h2 q0, q1, v2.2d
    const auto t = GetVReg(0);
    h = f;
    g = e;
    f = d + t1.second;
    e = c + t1.first;
    d = b;
    c = a;
    b = t.second;
    a = t.first;
  }
  const uint64_t state[8] = {a, b, c, d, e, f, g, h};
  for (unsigned i = 0; i < 8; ++i) {
    EXPECT_EQ(state[i] + kInit[i], kDigest[i]) << i;
  }
}

// GB/T 32905-2016 example 1: SM3("abc").
TEST_F(Arm64InterpreterOnlyTest, Sm3Digest) {
  static const uint32_t kInit[8] = {0x7380166fu, 0x4914b2b9u, 0x172442d7u, 0xda8a0600u,
                                    0xa96f30bcu, 0x163138aau, 0xe38dee4du, 0xb0fb0e4eu};
  static const uint32_t kDigest[8] = {0x66c7f0f4u, 0x62eeedd9u, 0xd1f2d46bu, 0xdc10e4e2u,
                                      0x4167c487u, 0x5cf2f7a2u, 0x297da02bu, 0x8f4ba8e0u};
  auto set_words = [&](int reg, uint32_t w0, uint32_t w1, uint32_t w2, uint32_t w3) {
    SetVReg(reg, (uint64_t{w1} << 32) | w0, (uint64_t{w3} << 32) | w2);
  };
  uint32_t w[68] = {0x61626380u};
  w[15] = 24;
  for (unsigned i = 16; i < 68; i += 4) {
    set_words(0, w[i - 16], w[i - 15], w[i - 14], w[i - 13]);
    set_words(1, w[i - 9], w[i - 8], w[i - 7], w[i - 6]);
    set_words(2, w[i - 4], w[i - 3], w[i - 2], w[i - 1]);
    Interpret(0xce62c020u);  // sm3partw1 v0.4s, v1.4s, v2.4s
    set_words(1, w[i - 6], w[i - 5], w[i - 4], w[i - 3]);
    set_words(2, w[i - 13], w[i - 12], w[i - 11], w[i - 10]);
    Interpret(0xce62c420u);  // sm3partw2 v0.4s, v1.4s, v2.4s
    const auto [lo, hi] = GetVReg(0);
    w[i] = static_cast<uint32_t>(lo);
    w[i + 1] = static_cast<uint32_t>(lo >> 32);
    w[i + 2] = static_cast<uint32_t>(hi);
    w[i + 3] = static_cast<uint32_t>(hi >> 32);
  }
  set_words(0, kInit[3], kInit[2], kInit[1], kInit[0]);  // {d, c, b, a}
  set_words(1, kInit[7], kInit[6], kInit[5], kInit[4]);  // {h, g, f, e}
  for (unsigned j = 0; j < 64; ++j) {
    const bool late = j >= 16;
    const uint32_t k = late ? 0x7a879d8au : 0x79cc4519u;
    set_words(2, 0, 0, 0, (k << (j % 32)) | (k >> ((32 - j % 32) % 32)));
    Interpret(0xce410803u);  // sm3ss1 v3.4s, v0.4s, v1.4s, v2.4s
    const unsigned g = j & ~3u;
    set_words(4, w[g], w[g + 1], w[g + 2], w[g + 3]);
    set_words(5, w[g] ^ w[g + 4], w[g + 1] ^ w[g + 5], w[g + 2] ^ w[g + 6], w[g + 3] ^ w[g + 7]);
    const uint32_t lane = (j % 4) << 12;
    // sm3tt1a / sm3tt1b v0.4s, v3.4s, v5.s[lane]
    Interpret((late ? 0xce458460u : 0xce458060u) | lane);
    // sm3tt2a / sm3tt2b v1.4s, v3.4s, v4.s[lane]
    Interpret((late ? 0xce448c61u : 0xce448861u) | lane);
  }
  const auto [dc, ba] = GetVReg(0);
  const auto [hg, fe] = GetVReg(1);
  const uint64_t state[4] = {ba, dc, fe, hg};
  for (unsigned i = 0; i < 8; ++i) {
    const uint32_t word = static_cast<uint32_t>(state[i / 2] >> (i % 2 == 0 ? 32 : 0));
    EXPECT_EQ(word ^ kInit[i], kDigest[i]) << i;
  }
}

// --- Top-byte-ignore -------------------------------------------------------
//
// ARM64 ignores address bits [63:56] on access. Android's Scudo allocator
// relies on it: it tags heap pointers and dereferences the tagged value
// directly. x86_64 has no equivalent (such an address is not even canonical),
// so the interpreter must strip the tag exactly as LiteTranslator::ApplyTbi
// does — without it, the first Scudo allocation in any statically-linked
// binary faulted, and interpret-only could not run one at all.

TEST_F(Arm64InterpreterOnlyTest, LoadThroughTaggedPointerIgnoresTopByte) {
  uint64_t cell = 0x1122334455667788ULL;
  // Scudo's tag shape: bit 57 set in the top byte.
  uint64_t tagged = ToGuestAddr(&cell) | 0x0200'0000'0000'0000ULL;

  state_.cpu.x[1] = tagged;
  Interpret(0xf9400020);  // ldr x0, [x1]

  EXPECT_EQ(state_.cpu.x[0], 0x1122334455667788ULL);
}

TEST_F(Arm64InterpreterOnlyTest, StoreThroughTaggedPointerIgnoresTopByte) {
  uint64_t cell = 0;
  uint64_t tagged = ToGuestAddr(&cell) | 0xff00'0000'0000'0000ULL;  // all tag bits

  state_.cpu.x[0] = 0xdeadbeefcafef00dULL;
  state_.cpu.x[1] = tagged;
  Interpret(0xf9000020);  // str x0, [x1]

  EXPECT_EQ(cell, 0xdeadbeefcafef00dULL);
}

TEST_F(Arm64InterpreterOnlyTest, TaggedPointerValueSurvivesInRegister) {
  // The tag is stripped at address *use*, never written back to the register:
  // guest code computes with tagged pointers and expects to read the tag back.
  uint64_t cell = 0x4242424242424242ULL;
  uint64_t tagged = ToGuestAddr(&cell) | 0x0200'0000'0000'0000ULL;

  state_.cpu.x[1] = tagged;
  Interpret(0xf9400020);  // ldr x0, [x1]

  EXPECT_EQ(state_.cpu.x[1], tagged);
}

// MRS of the ID registers, as Linux emulates it for user space.
TEST_F(Arm64InterpreterOnlyTest, MrsIdRegisters) {
  const struct {
    uint32_t insn;
    uint64_t value;
  } kCases[] = {
      {0xd5380600, 0x211120},     // mrs x0, ID_AA64ISAR0_EL1
      {0xd5380620, 0},            // mrs x0, ID_AA64ISAR1_EL1
      {0xd5380400, 0x11},         // mrs x0, ID_AA64PFR0_EL1
      {0xd5380420, 0},            // mrs x0, ID_AA64PFR1_EL1
      {0xd5380700, 0},            // mrs x0, ID_AA64MMFR0_EL1
      {0xd53800a0, 1ULL << 31},   // mrs x0, MPIDR_EL1
      {0xd53800c0, 0},            // mrs x0, REVIDR_EL1
  };
  for (const auto& c : kCases) {
    state_.cpu.x[0] = 0xdeadbeef;
    Interpret(c.insn);
    EXPECT_EQ(state_.cpu.x[0], c.value) << std::hex << c.insn;
  }
}

}  // namespace
}  // namespace berberis
