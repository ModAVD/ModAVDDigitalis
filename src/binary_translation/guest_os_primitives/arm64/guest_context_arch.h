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

#ifndef BERBERIS_GUEST_OS_PRIMITIVES_ARM64_GUEST_CONTEXT_ARCH_H_
#define BERBERIS_GUEST_OS_PRIMITIVES_ARM64_GUEST_CONTEXT_ARCH_H_

#include <signal.h>  // stack_t
#if defined(__x86_64__)
#include <xmmintrin.h>
#endif

#include <cstdint>
#include <cstring>  // memcpy

#include "berberis/base/checks.h"
#include "berberis/base/struct_check.h"
#include "berberis/guest_os_primitives/guest_signal.h"  // Guest_sigset_t
#include "berberis/guest_state/guest_state.h"

namespace berberis {

class GuestContext {
 public:
  GuestContext() = default;
  GuestContext(const GuestContext&) = delete;
  GuestContext& operator=(const GuestContext&) = delete;

  void Save(const CPUState* cpu) {
    // Save everything.
    cpu_ = *cpu;
    // The arithmetic exception flags are still in MXCSR.
    cpu_.emulated_fpsr |= GetHostFpsrFlags();
#if defined(__x86_64__)
    mxcsr_ = _mm_getcsr();
#endif

    // Save context.
    memset(&ctx_, 0, sizeof(ctx_));
    // x0-x30
    static_assert(sizeof(cpu->x) == sizeof(ctx_.uc_mcontext.regs));
    memcpy(ctx_.uc_mcontext.regs, cpu->x, sizeof(ctx_.uc_mcontext.regs));
    ctx_.uc_mcontext.sp = cpu->sp;
    ctx_.uc_mcontext.pc = cpu->insn_addr;
    // PSTATE has N, Z, C and V in bits 31-28.
    ctx_.uc_mcontext.pstate = (cpu->flags & CPUState::kFlagNegative ? 1u << 31 : 0) |
                              (cpu->flags & CPUState::kFlagZero ? 1u << 30 : 0) |
                              (cpu->flags & CPUState::kFlagCarry ? 1u << 29 : 0) |
                              (cpu->flags & CPUState::kFlagOverflow ? 1u << 28 : 0);

    // Per the Linux arm64 ABI, FPSIMD state is delivered to the guest signal
    // handler as a chained _aarch64_ctx block at the start of
    // uc_mcontext.__reserved. A handler that walks this chain expects:
    //   {magic=FPSIMD_MAGIC=0x46508001, size=528}  followed by fpsr|fpcr|vregs
    //   {magic=0, size=0}                           NULL terminator
    // The trailing zero terminator is already in place because the memset
    // above zeroed all of __reserved before we write the FPSIMD block.
    static_assert(sizeof(Guest_fpsimd_context) <= sizeof(ctx_.uc_mcontext.__reserved));
    auto* fpsimd =
        reinterpret_cast<Guest_fpsimd_context*>(ctx_.uc_mcontext.__reserved);
    fpsimd->head.magic = FPSIMD_MAGIC;
    fpsimd->head.size = sizeof(Guest_fpsimd_context);
    // FPSR bit layout (ARM ARM C5.2.8): bits[31:27]=N,Z,C,V,QC; bit[7]=IDC;
    // bit[4]=IXC; etc. Bionic-built handlers reading uc_mcontext FPSIMD see
    // QC (saturation) — populated when SIMD ops saturate — as well as IDC
    // for the emulated input-denormal flag.
    fpsimd->fpsr = cpu_.emulated_fpsr;
    fpsimd->fpcr = cpu->cached_fpcr;
    static_assert(sizeof(cpu->v) == sizeof(fpsimd->vregs));
    memcpy(fpsimd->vregs, cpu->v, sizeof(fpsimd->vregs));
  }

  void SetSignalMask(const HostSigset& mask) { ConvertToSmallSigset(mask, &ctx_.uc_sigmask); }
  void GetSignalMask(HostSigset* mask) const { ConvertToBigSigset(ctx_.uc_sigmask, mask); }

  void SetSigAltStack(const stack_t& stack) { ctx_.uc_stack = stack; }
  const stack_t& GetSigAltStack() const { return ctx_.uc_stack; }

  // The guest gets a copy of ptr() to size(), and Load is all there is later. So put what else
  // Restore needs into it: behind the empty record at which readers of __reserved stop. This does not
  // make the frame larger, unlike a place outside of the ucontext. And it is some 2.7 KB below the
  // interrupted SP, in case a handler pushes something there for the code it returns to.
  void SaveHostPart() {
    HostPart part{};
    part.magic = kHostPartMagic;
#if defined(__x86_64__)
    part.mxcsr = mxcsr_;
#endif
    part.cpu = cpu_;
    memcpy(&ctx_.uc_mcontext.__reserved[kHostPartOffset], &part, sizeof(part));
  }

  // Whether the ucontext in a signal frame has what SaveHostPart adds.
  static bool HasHostPart(const void* ucontext) {
    const auto* ctx = static_cast<const Guest_ucontext*>(ucontext);
    uint64_t magic;  // The first field of HostPart.
    memcpy(&magic, &ctx->uc_mcontext.__reserved[kHostPartOffset], sizeof(magic));
    return magic == kHostPartMagic;
  }

  // Takes a ucontext back from the guest, for Restore. A handler may have replaced it by one of its
  // own. If that has no host part, everything the guest does not see stays as it is in cpu now.
  void Load(const void* ucontext, const CPUState* cpu) {
    Save(cpu);
    memcpy(&ctx_, ucontext, sizeof(ctx_));
    HostPart part;
    memcpy(&part, &ctx_.uc_mcontext.__reserved[kHostPartOffset], sizeof(part));
    if (part.magic == kHostPartMagic) {
      cpu_ = part.cpu;
#if defined(__x86_64__)
      // The guest can write here. Reserved bits would fault, and FP instructions never raise SIGFPE.
      mxcsr_ = (part.mxcsr & 0xffffu) | _MM_MASK_MASK;
#endif
    }
  }

  // Whether rt_sigreturn would accept what is in __reserved: records one behind the other up to an
  // empty one, exactly one of them with the FPSIMD state, and none that the guest cannot know. See
  // parse_user_sigframe and restore_fpsimd_context in the kernel's arch/arm64/kernel/signal.c.
  bool IsValid() const { return FindFpsimd() != nullptr; }

  void Restore(CPUState* cpu) const {
    // Restore everything.
    *cpu = cpu_;

    // Overwrite from context.
    memcpy(cpu->x, ctx_.uc_mcontext.regs, sizeof(ctx_.uc_mcontext.regs));
    cpu->sp = ctx_.uc_mcontext.sp;
    cpu->insn_addr = ctx_.uc_mcontext.pc;
    const uint64_t pstate = ctx_.uc_mcontext.pstate;
    cpu->flags = (pstate & 1u << 31 ? CPUState::kFlagNegative : 0) |
                 (pstate & 1u << 30 ? CPUState::kFlagZero : 0) |
                 (pstate & 1u << 29 ? CPUState::kFlagCarry : 0) |
                 (pstate & 1u << 28 ? CPUState::kFlagOverflow : 0);
    // As the ERET of the kernel does. cpu_ has the reservation of the interrupted code, but
    // others may have written since, and its reservation_version is lost.
    cpu->reservation_address = 0;

    // Restore FPSIMD from its record in __reserved.
    // If the guest handler clobbered it, we leave cpu->v / fpsr / fpcr at the
    // values copied from cpu_. See IsValid.
    const auto* fpsimd = FindFpsimd();
    if (fpsimd != nullptr) {
      memcpy(cpu->v, fpsimd->vregs, sizeof(fpsimd->vregs));
      cpu->emulated_fpsr = fpsimd->fpsr;
      cpu->cached_fpcr = fpsimd->fpcr;
    }
#if defined(__x86_64__)
    // The handler had its own FP environment. Go back to the interrupted one and apply what the
    // handler changed in the context. MXCSR need not match FPCR: host code may have been
    // interrupted, too. Only the rounding mode and FZ of FPCR have a counterpart in it.
    const uint32_t changed = cpu->cached_fpcr ^ cpu_.cached_fpcr;
    constexpr uint32_t kFtzDaz = 1u << 15 | 1u << 6;
    const uint32_t mask = ((changed & (3u << 22)) ? _MM_ROUND_MASK : 0) |
                          ((changed & (1u << 24)) ? kFtzDaz : 0);
    uint32_t mxcsr = (mxcsr_ & ~mask) | (HostMxcsrWithGuestFpcr(mxcsr_, cpu->cached_fpcr) & mask);
    // Save merged pending host flags into FPSR. Only flags cleared by the handler must also
    // disappear from MXCSR, or the next FPSR read would bring them back. DE has no guest bit.
    const uint32_t cleared = cpu_.emulated_fpsr & ~cpu->emulated_fpsr;
    mxcsr &= ~((cleared & 1u) | ((cleared & 0x1eu) << 1));
    _mm_setcsr(mxcsr);
#endif
  }

  void* ptr() { return &ctx_; }
  size_t size() const { return sizeof(ctx_); }

 private:
  static constexpr uint32_t FPSIMD_MAGIC = 0x46508001;
  static constexpr uint32_t ESR_MAGIC = 0x45535201;

  // See bionic/libc/kernel/uapi/asm-arm64/asm/sigcontext.h
  struct Guest_sigcontext {
    uint64_t fault_address;
    uint64_t regs[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t pstate;
    // 128 bytes for future expansion.
    uint8_t __reserved[4096] __attribute__((aligned(16)));
  };

  // Header for extended context blocks in __reserved area.
  struct Guest_aarch64_ctx {
    uint32_t magic;
    uint32_t size;
  };

  // FPSIMD context that appears in __reserved area.
  struct Guest_fpsimd_context {
    struct Guest_aarch64_ctx head;
    uint32_t fpsr;
    uint32_t fpcr;
    __uint128_t vregs[32];
  };

  // See bionic/libc/kernel/uapi/asm-arm64/asm/ucontext.h
  struct Guest_ucontext {
    uint64_t uc_flags;
    Guest_ucontext* uc_link;
    // We assume guest stack_t is compatible with host (see RunGuestSyscall___NR_sigaltstack).
    stack_t uc_stack;
    Guest_sigset_t uc_sigmask;
    uint8_t __linux_unused[1024 / 8 - sizeof(Guest_sigset_t)];
    Guest_sigcontext uc_mcontext;
  };

  // §L2 box (1) audit: lock the byte layout to bionic's arm64 ABI so future
  // edits cannot silently drift. Offsets/sizes are in bits (CHAR_BIT * bytes)
  // because that is the macro contract. References:
  //   bionic/libc/kernel/uapi/asm-arm64/asm/sigcontext.h (struct sigcontext)
  //   bionic/libc/include/sys/ucontext.h                  (struct ucontext)
  // Guest_sigcontext: 31× uint64 GPRs at offset 8B + sp@256B + pc@264B +
  // pstate@272B + 8B implicit padding (because __reserved has __aligned__(16)
  // and offset 280 is not 16-aligned) + __reserved[4096]@288B = 4384 bytes.
  CHECK_STRUCT_LAYOUT(Guest_sigcontext, 35072, 128);
  CHECK_FIELD_LAYOUT(Guest_sigcontext, fault_address, 0, 64);
  CHECK_FIELD_LAYOUT(Guest_sigcontext, regs, 64, 1984);
  CHECK_FIELD_LAYOUT(Guest_sigcontext, sp, 2048, 64);
  CHECK_FIELD_LAYOUT(Guest_sigcontext, pc, 2112, 64);
  CHECK_FIELD_LAYOUT(Guest_sigcontext, pstate, 2176, 64);
  CHECK_FIELD_LAYOUT(Guest_sigcontext, __reserved, 2304, 32768);

  // Guest_fpsimd_context: 8B _aarch64_ctx head + fpsr(4) + fpcr(4) +
  // 32× __uint128_t vregs(@16B aligned) = 528 bytes.
  CHECK_STRUCT_LAYOUT(Guest_fpsimd_context, 4224, 128);
  CHECK_FIELD_LAYOUT(Guest_fpsimd_context, head, 0, 64);
  CHECK_FIELD_LAYOUT(Guest_fpsimd_context, fpsr, 64, 32);
  CHECK_FIELD_LAYOUT(Guest_fpsimd_context, fpcr, 96, 32);
  CHECK_FIELD_LAYOUT(Guest_fpsimd_context, vregs, 128, 4096);

  // Guest_ucontext: uc_flags@0 + uc_link@8 + uc_stack@16 + uc_sigmask@40 +
  // __linux_unused@48 (120B) + uc_mcontext@176 (8B implicit padding pushes
  // the 16B-aligned uc_mcontext from offset 168 to 176). Total 4560 bytes.
  CHECK_STRUCT_LAYOUT(Guest_ucontext, 36480, 128);
  CHECK_FIELD_LAYOUT(Guest_ucontext, uc_flags, 0, 64);
  CHECK_FIELD_LAYOUT(Guest_ucontext, uc_link, 64, 64);
  CHECK_FIELD_LAYOUT(Guest_ucontext, uc_stack, 128, 192);
  CHECK_FIELD_LAYOUT(Guest_ucontext, uc_sigmask, 320, 64);
  CHECK_FIELD_LAYOUT(Guest_ucontext, uc_mcontext, 1408, 35072);

  static constexpr uint64_t kHostPartMagic = 0x74726150'74736f48;
  struct HostPart {
    uint64_t magic;
    uint32_t mxcsr;
    CPUState cpu;
  };
  // Behind the FPSIMD context and the empty record, aligned to 16.
  static constexpr size_t kHostPartOffset =
      (sizeof(Guest_fpsimd_context) + sizeof(Guest_aarch64_ctx) + 15) / 16 * 16;
  static_assert(kHostPartOffset + sizeof(HostPart) <= sizeof(Guest_sigcontext::__reserved));

  // nullptr if the context is not valid.
  const Guest_fpsimd_context* FindFpsimd() const {
    const uint8_t* reserved = ctx_.uc_mcontext.__reserved;
    constexpr size_t kSize = sizeof(ctx_.uc_mcontext.__reserved);
    const Guest_fpsimd_context* fpsimd = nullptr;
    size_t offset = 0;
    while (offset % 16 == 0 && offset + sizeof(Guest_aarch64_ctx) <= kSize) {
      const auto* head = reinterpret_cast<const Guest_aarch64_ctx*>(reserved + offset);
      if (head->magic == 0) {
        return head->size == 0 ? fpsimd : nullptr;
      }
      if (head->size < sizeof(*head) || head->size > kSize - offset) {
        return nullptr;
      }
      if (head->magic == FPSIMD_MAGIC) {
        if (fpsimd != nullptr || head->size != sizeof(*fpsimd)) {
          return nullptr;
        }
        fpsimd = reinterpret_cast<const Guest_fpsimd_context*>(head);
      } else if (head->magic != ESR_MAGIC) {
        return nullptr;
      }
      offset += head->size;
    }
    return nullptr;
  }

  Guest_ucontext ctx_;
  CPUState cpu_;
#if defined(__x86_64__)
  uint32_t mxcsr_;
#endif
};

}  // namespace berberis

#endif  // BERBERIS_GUEST_OS_PRIMITIVES_ARM64_GUEST_CONTEXT_ARCH_H_
