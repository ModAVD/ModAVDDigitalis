/*
 * Copyright (C) 2014 The Android Open Source Project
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

//
// Generated machine code.

#ifndef BERBERIS_ASSEMBLER_MACHINE_CODE_H_
#define BERBERIS_ASSEMBLER_MACHINE_CODE_H_

#include <bit>
#include <cstdint>
#include <cstring>
#include <string>

#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_vector.h"
#include "berberis/base/bit_util.h"
#include "berberis/base/checks.h"
#include "berberis/base/forever_map.h"
#include "berberis/base/macros.h"  // DISALLOW_COPY_AND_ASSIGN

#if defined(__riscv)
#include <sys/cachectl.h>
#endif

namespace berberis {

enum class InstructionSize {
  // x86 assembly has 1 byte instructions.
  OneByte,
  // riscv and arm64 assembly have 4 bytes instructions.
  FourBytes,
};

enum class RelocationType {
  // Convert absolute address to PC-relative displacement.
  // Ensure displacement fits in 32-bit value.
  RelocAbsToDisp32,
  // Add recovery point and recovery code to global recovery code map.
  // TODO(eaeltsin): have recovery map for each region instead!
  RelocRecoveryPoint,
};

using RecoveryMap = ForeverMap<uintptr_t, uintptr_t>;

// Generated machine code for host architecture. Used by trampolines
// and JIT translator.
// NOTE: this class is not intended for concurrent usage by multiple threads.
class MachineCode {
 public:
  MachineCode() : relocations_(&arena_) {
    // The amount is chosen according to the performance of spec2000 benchmarks.
    Reserve(1024);
    relocations_.reserve(8);
  }

  Arena* arena() { return &arena_; }

  // Drops the code, to generate it anew. Labels of the old code must be gone.
  void Reset() {
    end_ = begin_;
    relocations_.clear();
  }

  // TODO(eaeltsin): this will include const pool size when supported.
  [[nodiscard]] uint32_t install_size() const { return code_offset(); }

  [[nodiscard]] uint32_t code_offset() const { return end_ - begin_; }

  template <typename T>
  [[nodiscard]] T* AddrAs(uint32_t offset) {
    return std::bit_cast<T*>(AddrOf(offset));
  }

  template <typename T>
  [[nodiscard]] const T* AddrAs(uint32_t offset) const {
    return std::bit_cast<const T*>(AddrOf(offset));
  }

  template <typename T>
  void Add(const T& v) {
    memcpy(Grow(sizeof(T)), &v, sizeof(T));
  }

  template <typename T>
  void AddSequence(const T* v, uint32_t count) {
    memcpy(Grow(sizeof(T) * count), v, sizeof(T) * count);
  }

  // Append adjacent fields with one capacity check and no padding.
  template <typename First, typename Second>
  void AddPair(First prefix, Second suffix) {
    uint8_t* out = Grow(sizeof(prefix) + sizeof(suffix));
    memcpy(out, &prefix, sizeof(prefix));
    memcpy(out + sizeof(prefix), &suffix, sizeof(suffix));
  }

  void AddU8(uint8_t v) { *Grow(1) = v; }

  void AsString(std::string* result, InstructionSize insn_size) const;

  void AddRelocation(uint32_t dst, RelocationType type, uint32_t pc, intptr_t data) {
    relocations_.push_back(Relocation{dst, type, pc, data});
  }

  // Install to executable memory. Calls add_recovery_point(fault_addr, recovery_addr) for each
  // recovery point, in the order in which the code was generated.
  template <typename ExecRegionType, typename AddRecoveryPoint>
  void Install(ExecRegionType* exec, const uint8_t* code, AddRecoveryPoint&& add_recovery_point) {
    PerformRelocations(code, add_recovery_point);
    exec->Write(code, AddrAs<uint8_t>(0), install_size());
#if defined(__riscv)
    __riscv_flush_icache((void*)code, (void*)(code + install_size()), 0);
#endif
  }

  template <typename ExecRegionType>
  void Install(ExecRegionType* exec, const uint8_t* code, RecoveryMap* recovery_map) {
    Install(exec, code, [recovery_map](uintptr_t fault_addr, uintptr_t recovery_addr) {
      (*recovery_map)[fault_addr] = recovery_addr;
    });
  }

  // Install to writable memory.
  void InstallUnsafe(uint8_t* code, RecoveryMap* recovery_map) {
    PerformRelocations(code, [recovery_map](uintptr_t fault_addr, uintptr_t recovery_addr) {
      (*recovery_map)[fault_addr] = recovery_addr;
    });
    memcpy(code, AddrAs<uint8_t>(0), install_size());
  }

  // Print generated code to stderr.
  void DumpCode(InstructionSize insn_size) const;

 private:
  struct Relocation {
    uint32_t dst;
    RelocationType type;
    uint32_t pc;
    intptr_t data;
  };
  using RelocationList = ArenaVector<Relocation>;

  [[nodiscard]] uint8_t* AddrOf(uint32_t offset) const {
    CHECK_LT(offset, code_offset());
    return begin_ + offset;
  }

  // Adds 'count' bytes, for the caller to fill in.
  uint8_t* Grow(uint32_t count) {
    if (static_cast<size_t>(limit_ - end_) < count) [[unlikely]] {
      Reserve(count);
    }
    uint8_t* bytes = end_;
    end_ += count;
    return bytes;
  }

  // Makes room for at least 'count' more bytes.
  void Reserve(uint32_t count);

  // Relocate the code, in assumption it is to be installed at address 'code'.
  template <typename AddRecoveryPoint>
  void PerformRelocations(const uint8_t* code, AddRecoveryPoint&& add_recovery_point) {
    for (const auto& rel : relocations_) {
      switch (rel.type) {
        case RelocationType::RelocAbsToDisp32: {
          intptr_t start = std::bit_cast<intptr_t>(code);
          intptr_t pc = start + rel.pc;
          intptr_t disp = rel.data - pc;
          CHECK(IsInRange<int32_t>(disp));
          *AddrAs<int32_t>(rel.dst) = disp;
          break;
        }
        case RelocationType::RelocRecoveryPoint: {
          uintptr_t start = std::bit_cast<uintptr_t>(code);
          add_recovery_point(start + rel.pc, start + rel.data);
          break;
        }
      }
    }
  }

  Arena arena_;
  // The code is in [begin_, end_), and there is room for more until limit_.
  uint8_t* begin_ = nullptr;
  uint8_t* end_ = nullptr;
  uint8_t* limit_ = nullptr;
  RelocationList relocations_;

  DISALLOW_COPY_AND_ASSIGN(MachineCode);
};

}  // namespace berberis

#endif  // BERBERIS_ASSEMBLER_MACHINE_CODE_H_
