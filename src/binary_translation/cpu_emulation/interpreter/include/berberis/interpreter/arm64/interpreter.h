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

#ifndef BERBERIS_INTERPRETER_ARM64_INTERPRETER_H_
#define BERBERIS_INTERPRETER_ARM64_INTERPRETER_H_

#include <cstdint>

#include "berberis/guest_state/guest_state.h"

namespace berberis { class TranslationCache; }

namespace berberis {

void InitInterpreter();
void InterpretInsn(ThreadState* state);
// A decoded S-precision multiply-add for JITs without host FMA. Size 0, 1,
// and 2 mean scalar, .2S, and .4S. Scalar and by-element forms select
// Vm[rm_lane]. For FMLA/FMLS the addend is Vd (ra == rd).
constexpr uint32_t PackFmaSingleArgs(uint8_t rd,
                                     uint8_t rn,
                                     uint8_t rm,
                                     uint8_t ra,
                                     bool negate_product,
                                     bool negate_addend,
                                     uint8_t rm_lane = 0,
                                     uint8_t size = 0,
                                     bool broadcast = false) {
  return rd | (rn << 5) | (rm << 10) | (ra << 15) | (negate_product << 20) | (negate_addend << 21) |
         (rm_lane << 22) | (size << 24) | (broadcast << 26);
}

// Only touches V registers and FP state. The caller tracks FP work as for
// an inline arithmetic operation and mirrors MXCSR on region exit.
void RunFmaSingle(ThreadState* state, uint32_t args);

// FZ detects a tiny result before rounding. With a normal addend of
// magnitude >= 2^-63 (S) or >= 2^-895 (D), a product close enough to
// cancel it has a least significant bit >= 2^-111 or >= 2^-1001. Both
// operands are then multiples of the minimum normal. Test the top 2 or
// 4 exponent bits to keep that common case in generated code.
constexpr uint32_t kFmaDoubleLarge = 0x78000000u;
using FmaVector = float __attribute__((vector_size(16)));
enum FmaFlushKind : uint32_t { kFnmsubS, kFnmsubD, kFmls4S };
FmaVector FmaFlush(ThreadState*, uint32_t, FmaVector, FmaVector, FmaVector);
void RunFnmsubDoubleFlush(ThreadState*, uint32_t);
// Runs the FNMSUB or FMLS .4S at insn_addr with FmaFlush and moves on to the next
// instruction. Returns false, and does nothing, if there is another instruction by now.
[[nodiscard]] bool RunFmaFlushInsn(ThreadState* state);

// A decoded FRECPE/FRSQRTE for JITs: x86's estimates are not Arm's. Size 0, 1, and 2 mean
// scalar, 64-bit vector, and 128-bit vector. The half-precision forms are not covered.
constexpr uint32_t PackFpEstimateArgs(uint8_t rd,
                                      uint8_t rn,
                                      bool rsqrt,
                                      bool is_double,
                                      uint8_t size) {
  return rd | (rn << 5) | (rsqrt << 10) | (is_double << 11) | (size << 12);
}

// Only touches V registers and FP state, like RunFmaSingle.
void RunFpEstimate(ThreadState* state, uint32_t args);

// FHM uses half-precision inputs and a single-precision accumulator.
using FhmVector = float __attribute__((vector_size(16)));
FhmVector AccumulateFhm(ThreadState* state,
                        uint32_t packed,
                        FhmVector vd,
                        FhmVector vn,
                        FhmVector vm);
void RunFhm(ThreadState* state, uint32_t packed);

// Pack decoded BFDOT, BFMMLA and BFMLAL operands for the JITs.
template <typename Args>
constexpr uint32_t PackBf16Args(const Args& args) {
  return args.rd | (args.rn << 5) | (args.rm << 10) |
         (static_cast<uint32_t>(args.opcode) << 15) | (args.index << 18) | (args.q << 21);
}

void RunBf16Accumulate(ThreadState* state, uint32_t args);

// The optimizing JIT keeps V registers in its IR. Pass them by value and
// use ThreadState only for FPCR/FPSR, never to read or overwrite cached Vd.
using Bf16Vector = float __attribute__((vector_size(16)));
Bf16Vector AccumulateBf16(ThreadState* state,
                          uint32_t args,
                          Bf16Vector vd,
                          Bf16Vector vn,
                          Bf16Vector vm);

// On hosts without FMA3 both JITs call the same pair operation as the
// interpreter. A zero selector means vector, 1 and 2 select Vm[0] and Vm[1].
template <typename Args>
constexpr uint32_t PackFcmlaArgs(const Args& args, unsigned selector = 0) {
  return args.rd | (args.rn << 5) | (args.rm << 10) | (args.rot << 15) |
         (args.q << 17) | ((args.size == 3) << 18) | (selector << 19);
}
using FcmlaVector = float __attribute__((vector_size(16)));
FcmlaVector AccumulateFcmla(ThreadState*, uint32_t, FcmlaVector, FcmlaVector, FcmlaVector);
void RunFcmla(ThreadState*, uint32_t);

// IC IVAU for JITs: drops the translations of a cache line. The caller must look up the code that
// follows in the translation cache.
void RunIcIvau(GuestAddr addr);

// Batch interpreter — reuses Interpreter/Decoder objects across instructions
// to eliminate per-instruction construction overhead (~3x faster).
void InterpretBatch(ThreadState* state, int max_insns, TranslationCache* cache);

}  // namespace berberis

#endif  // BERBERIS_INTERPRETER_ARM64_INTERPRETER_H_
