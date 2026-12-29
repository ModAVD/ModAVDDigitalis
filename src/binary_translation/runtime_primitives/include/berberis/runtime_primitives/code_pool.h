/*
 * Copyright (C) 2023 The Android Open Source Project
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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_CODE_POOL_H_
#define BERBERIS_RUNTIME_PRIMITIVES_CODE_POOL_H_

#include <algorithm>
#include <bit>
// region digitalis
#include <unistd.h>
// endregion

#include <cstdint>
#include <mutex>
#include <type_traits>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/arena_alloc.h"
#include "berberis/base/bit_util.h"
#include "berberis/base/config_globals.h"
#include "berberis/base/exec_region.h"
#include "berberis/base/tracing.h"
#include "berberis/runtime_primitives/exec_region_anonymous.h"
#include "berberis/runtime_primitives/host_code.h"
#include "berberis/runtime_primitives/recovery_points.h"

#if defined(__BIONIC__)
#include "berberis/runtime_primitives/exec_region_elf_backed.h"
#endif

namespace berberis {

// Code pool is an arena used to store fragments of generated code.
// Thread-safe. Consists of several shards, so that threads which add code at the same time do not
// wait for each other: each takes the first shard that is free. As long as one thread at a time
// adds code, all of it goes to one place.
// TODO(b/232598137): Consider freeing allocated regions.
template <typename ExecRegionFactory>
class CodePool {
 public:
  CodePool() = default;

  // Not copyable or movable
  CodePool(const CodePool&) = delete;
  CodePool& operator=(const CodePool&) = delete;
  CodePool(CodePool&&) = delete;
  CodePool& operator=(CodePool&&) = delete;

  // Once this returns, FindRecoveryCode knows the code.
  [[nodiscard]] HostCodeAddr Add(MachineCode* code) {
    {
      Shard& shard = LockShard();
      std::lock_guard<std::mutex> lock(shard.mutex, std::adopt_lock);
      if (HostCodeAddr addr = shard.Add(code); addr != kNullHostCodeAddr) {
        return addr;
      }
    }
    // The host has no room for another region, but one of the others may have some left.
    for (Shard& shard : shards_) {
      std::lock_guard<std::mutex> lock(shard.mutex);
      if (shard.HasRoom(code->install_size())) {
        return shard.Add(code);
      }
    }
    return kNullHostCodeAddr;
  }

  [[nodiscard]] uintptr_t FindRecoveryCode(uintptr_t fault_addr) const {
    for (const Shard& shard : shards_) {
      std::lock_guard<std::mutex> lock(shard.mutex);
      if (uintptr_t recovery_addr = shard.recovery_points.Find(fault_addr)) {
        return recovery_addr;
      }
    }
    return 0;
  }

  // Makes the following code go to new regions. Only for a process without other threads.
  void ResetExecRegion() {
    for (Shard& shard : shards_) {
      shard.ResetExecRegion();
    }
  }

  // See TranslationCache::LockForFork.
  void LockForFork() {
    for (Shard& shard : shards_) {
      shard.mutex.lock();
    }
  }
  void UnlockAfterFork() {
    for (Shard& shard : shards_) {
      shard.mutex.unlock();
    }
  }

 private:
  struct alignas(64) Shard {
    [[nodiscard]] HostCodeAddr Add(MachineCode* code) {
      // region digitalis
      // Fork safety. The executable region is a MAP_SHARED memfd, so it is shared
      // with every process forked from this one. The guest-clone path resets exec
      // regions in the child (ResetCurrentGuestThreadAfterFork -> ResetAllExecRegions),
      // but a host/framework-initiated fork -- in particular the Android zygote
      // (and Chromium's app-zygote) forking renderer processes -- does not go
      // through that path, so the child keeps sharing the parent's region. Multiple
      // renderer siblings then translate into the SAME shared offsets (each starts
      // from the parent's current_address) and overwrite each other's code, so a
      // later dispatch jumps into corrupted/mid-instruction bytes and crashes
      // (observed as Chromium renderers dying with SIGSEGV/SIGILL "NO-RECOVERY").
      // Detect the fork lazily on the first install after the pid changes and give
      // this process a fresh private region. Parent translations stay valid: their
      // executable alias remains mapped read-only and their recovery points
      // (inherited copy-on-write) still resolve.
      pid_t cur_pid = getpid();
      if (cur_pid != owner_pid) {
        ResetExecRegion();
        owner_pid = cur_pid;
      }
      // endregion

      uint32_t size = code->install_size();

      // Align region start on 64-byte cache line to facilite more stable instruction fetch
      // performance on benchmarks. Region start is always a branch target, so this also ensures
      // 16-bytes alignment for branch targets recommended by Intel.
      // TODO(b/200327919): Try only doing this for heavy-optimized code to avoid extra gaps between
      // lite-translated regions.
      current_address = AlignUp(current_address, 64);

      // Note that pointer arithmetic on nullptr is undefined behavior.
      if (current_address == nullptr || exec.end() < current_address + size) {
        // region digitalis
        // A failed exec-region allocation must not kill the guest app: the
        // interpreter can always run the region. Return the null code address so
        // the caller installs an interpreted entry instead. Keep the old region
        // attached (current_address still points into it) so previously
        // installed code stays valid and a later Add can retry.
        if (!TryReplaceExecRegion(size)) {
          return kNullHostCodeAddr;
        }
        // endregion
      }

      const uint8_t* result = current_address;
      current_address += size;

      // Allocate memory in larger steps. On a page fault the kernel maps all pages around it that
      // are there, so executing new code does not fault for each page.
      constexpr size_t kPopulateStep = 32 * 1024;
      if (current_address > populated_end) {
        const uint8_t* end = std::min(AlignUp(current_address, kPopulateStep), exec.end());
        exec.Populate(populated_end, end - populated_end);
        populated_end = end;
      }

      code->Install(&exec, result, [this](uintptr_t fault_addr, uintptr_t recovery_addr) {
        recovery_points.Add(AsHostCodeAddr(AsHostCode(fault_addr)),
                            AsHostCodeAddr(AsHostCode(recovery_addr)));
      });

      if (IsConfigFlagSet(kPrintCodePoolSize)) {
        TRACE("Code pool %p: new size %zu", this, detached_size + (current_address - exec.begin()));
      }

      return AsHostCodeAddr(result);
    }

    // Whether Add would do without a new region.
    [[nodiscard]] bool HasRoom(uint32_t size) const {
      return current_address != nullptr && owner_pid == getpid() &&
             AlignUp(current_address, 64) + size <= exec.end();
    }

    // The next Add gets a new region.
    void ResetExecRegion() {
      detached_size += exec.size();
      exec.Detach();
      exec = ExecRegion{};
      current_address = nullptr;
      populated_end = nullptr;
    }

    // region digitalis
    // Returns false and leaves the shard untouched when the host cannot provide a new executable
    // region (memory pressure). See the call site in Add().
    [[nodiscard]] bool TryReplaceExecRegion(uint32_t size) {
      const uint32_t want = std::max(size, ExecRegionFactory::kExecRegionSize);
      ExecRegion fresh;
      if constexpr (HasTryCreate<ExecRegionFactory>::value) {
        fresh = ExecRegionFactory::TryCreate(want);
      } else {
        fresh = ExecRegionFactory::Create(want);
      }
      if (fresh.begin() == nullptr) {
        return false;
      }
      ResetExecRegion();
      exec = std::move(fresh);
      current_address = exec.begin();
      populated_end = exec.begin();
      return true;
    }
    // endregion

    mutable std::mutex mutex;
    ExecRegion exec;
    const uint8_t* current_address = nullptr;
    const uint8_t* populated_end = nullptr;
    RecoveryPoints recovery_points;
    size_t detached_size = 0;
    // region digitalis
    // The pid that owns the current exec region. A mismatch on Add() means this
    // process forked since the region was created; see the fork-safety note there.
    pid_t owner_pid = getpid();
    // endregion
  };

  // region digitalis
  // Detects a factory that offers a non-fatal TryCreate. Factories without one
  // (test mocks, the ELF-backed prebuilt region) keep using Create.
  template <typename F, typename = void>
  struct HasTryCreate : std::false_type {};
  template <typename F>
  struct HasTryCreate<F, std::void_t<decltype(F::TryCreate(std::size_t{}))>> : std::true_type {};
  // endregion

  [[nodiscard]] Shard& LockShard() {
    for (Shard& shard : shards_) {
      if (shard.mutex.try_lock()) {
        return shard;
      }
    }
    shards_[0].mutex.lock();
    return shards_[0];
  }

  static constexpr size_t kNumShards = 8;

  Shard shards_[kNumShards];
};

// Stored data for generated code.
class DataPool {
 public:
  // Returns default data pool.
  static DataPool* GetInstance();

  DataPool() = default;

  template <typename T>
  T* Add(const T& v) {
    return std::bit_cast<T*>(AddRaw(&v, sizeof(T)));
  }

  void* AddRaw(const void* ptr, uint32_t size);

 private:
  Arena arena_;
  std::mutex mutex_;
};

// Resets exec regions for all CodePools
void ResetAllExecRegions();

// The same as CodePool::LockForFork and UnlockAfterFork, for all CodePools.
void LockAllCodePoolsForFork();
void UnlockAllCodePoolsAfterFork();

// Returns default code pool.
[[nodiscard]] CodePool<ExecRegionAnonymousFactory>* GetDefaultCodePoolInstance();
// Use cold code pool to avoid interleaving cold code with hot code, as it induces more cache and
// TLB misses (see go/ndkt-two-gear-overhead).
[[nodiscard]] CodePool<ExecRegionAnonymousFactory>* GetColdCodePoolInstance();

#if defined(__BIONIC__)
[[nodiscard]] CodePool<ExecRegionElfBackedFactory>* GetFunctionWrapperCodePoolInstance();
#else
[[nodiscard]] CodePool<ExecRegionAnonymousFactory>* GetFunctionWrapperCodePoolInstance();
#endif

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_CODE_POOL_H_
