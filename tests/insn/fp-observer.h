// SPDX-License-Identifier: Apache-2.0
// Test-only, private Linux x86_64 runner. The Python parent owns this mailbox;
// guest operands and addresses never select a host write destination.
#pragma once
#include <cstdint>
#include <cstdlib>
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fp_observer {
constexpr uint64_t kMagic = 0x4650545241434531ULL;
constexpr size_t kSlots = 128;
struct Slot {
  uint64_t pc, hot_pc;
  uint64_t lite[2], heavy[2], interpreted;
};
struct Box {
  uint64_t magic, count, active;
  Slot slots[kSlots];
};
static_assert(sizeof(Box) == (3 + 7 * kSlots) * 8);

inline Box* OpenMailbox() {
  const char* name = std::getenv("DIGITALIS_INSN_FP_OBSERVER");
  if (!name) return nullptr;
  int fd = open(name, O_RDWR | O_CLOEXEC | O_NOFOLLOW);
  struct stat s{};
  if (fd < 0 || fstat(fd, &s) || !S_ISREG(s.st_mode) ||
      s.st_uid != getuid() || s.st_size != static_cast<off_t>(sizeof(Box))) std::abort();
  void* p = mmap(nullptr, sizeof(Box), PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  close(fd);
  if (p == MAP_FAILED) std::abort();
  auto* b = static_cast<Box*>(p);
  if (b->magic != kMagic || b->count > kSlots) std::abort();
  return b;
}

// Opened when the program is loaded, not on first use: translators must not initialize a
// function-local static, see Arm64TierCoverage.TranslatorsInitializeNoStatics.
inline Box* const g_mailbox = OpenMailbox();
inline Box* Mailbox() { return g_mailbox; }

inline void Interpreted(uint64_t pc) {
  auto* box = Mailbox();
  if (!box) return;
  auto active = *static_cast<volatile uint64_t*>(&box->active);
  if (active < box->count && box->slots[active].pc == pc) {
    ++box->slots[active].interpreted;
  }
}

// Prefix a *test* region with two MOV [absolute address], RAX stores. Both contain
// the same (unknown) value afterwards; no flags, stack, GPR, FP state or branch
// outcomes are changed. Only instrument the finitely many PCs in this ELF. A
// generated but unexecuted translation touches neither sentinel.
template <class MachineCode>
void RegionEntry(MachineCode* code, uint64_t pc, bool heavy) {
  auto* box = Mailbox();
  if (!box) return;
  for (size_t i = 0; i < box->count; ++i) {
    auto& slot = box->slots[i];
    if (slot.pc != pc && slot.hot_pc != pc) continue;
    auto& pair = heavy ? slot.heavy : slot.lite;
    for (auto& marker : pair) {
      code->template Add<uint8_t>(0x48);
      code->template Add<uint8_t>(0xa3);
      code->template Add<uint64_t>(reinterpret_cast<uintptr_t>(&marker));
    }
    return;
  }
}
}  // namespace fp_observer
