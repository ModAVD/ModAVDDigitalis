/*
 * Copyright (C) 2026 The Android Open Source Project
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

#include "gtest/gtest.h"

#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "berberis/assembler/machine_code.h"
#include "berberis/base/exec_region.h"
#include "berberis/runtime_primitives/code_pool.h"
#include "berberis/runtime_primitives/exec_region_anonymous.h"
#include "berberis/runtime_primitives/host_code.h"

namespace berberis {

namespace {

// Creates the first region only after another thread has got one.
class SlowExecRegionFactory {
 public:
  static constexpr uint32_t kExecRegionSize = 64 * 1024;
  static std::atomic<int> num_entered;

  static ExecRegion TryCreate(size_t size) {
    if (num_entered++ == 0) {
      for (int ms = 0; num_entered < 2 && ms < 10'000; ms++) {
        usleep(1000);
      }
      EXPECT_EQ(num_entered, 2);
    }
    return ExecRegionAnonymousFactory::TryCreate(size);
  }
  static ExecRegion Create(size_t size) { return TryCreate(size); }
};

std::atomic<int> SlowExecRegionFactory::num_entered{0};

TEST(CodePoolThreads, ThreadsDoNotWaitForEachOther) {
  static CodePool<SlowExecRegionFactory> code_pool;
  std::thread threads[2];
  for (auto& thread : threads) {
    thread = std::thread([] {
      MachineCode code;
      code.AddU8(0);
      EXPECT_NE(code_pool.Add(&code), kNullHostCodeAddr);
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
}

// The host has room for one region only.
class OneExecRegionFactory {
 public:
  static constexpr uint32_t kExecRegionSize = 1024 * 1024;
  static std::atomic<int> num_attempts;

  static ExecRegion TryCreate(size_t size) {
    return num_attempts++ == 0 ? ExecRegionAnonymousFactory::TryCreate(size) : ExecRegion{};
  }
  static ExecRegion Create(size_t size) { return TryCreate(size); }
};

std::atomic<int> OneExecRegionFactory::num_attempts{0};

TEST(CodePoolThreads, ThreadsShareTheOnlyRegion) {
  static CodePool<OneExecRegionFactory> code_pool;
  auto add = [] {
    MachineCode code;
    for (uint32_t i = 0; i < 64; i++) {
      code.Add(i);
    }
    return code_pool.Add(&code) != kNullHostCodeAddr;
  };
  constexpr int kPieces = OneExecRegionFactory::kExecRegionSize / (64 * sizeof(uint32_t));
  ASSERT_TRUE(add());
  std::atomic<int> num_added = 1;
  std::thread threads[4];
  for (auto& thread : threads) {
    thread = std::thread([&add, &num_added] {
      for (int i = 0; i < kPieces / 4; i++) {
        num_added += add();
      }
    });
  }
  for (auto& thread : threads) {
    thread.join();
  }
  EXPECT_EQ(num_added, kPieces);
}

// Small, so that they are replaced often.
class SmallExecRegionFactory {
 public:
  static constexpr uint32_t kExecRegionSize = 128 * 1024;
  static ExecRegion TryCreate(size_t size) { return ExecRegionAnonymousFactory::TryCreate(size); }
  static ExecRegion Create(size_t size) { return ExecRegionAnonymousFactory::Create(size); }
};

// Adds pieces of random code with recovery points, and checks what became of them.
class CodeAdder {
 public:
  CodeAdder(CodePool<SmallExecRegionFactory>* pool, uint32_t seed) : pool_(pool), rng_(seed) {}

  void Add() {
    Piece piece{.bytes = std::string(1 + rng_() % 700, char(rng_()))};
    MachineCode code;
    code.AddSequence(piece.bytes.data(), piece.bytes.size());
    for (uint32_t pc = rng_() % 100; pc < piece.bytes.size(); pc += 1 + rng_() % 100) {
      piece.recovery_points.emplace_back(pc, rng_() % piece.bytes.size());
      code.AddRelocation(
          0, RelocationType::RelocRecoveryPoint, pc, piece.recovery_points.back().second);
    }
    piece.addr = pool_->Add(&code);
    pieces_.push_back(std::move(piece));
    Check(pieces_.back());
  }

  void CheckAll() const {
    for (const Piece& piece : pieces_) {
      Check(piece);
    }
  }

  [[nodiscard]] uint32_t num_errors() const { return num_errors_; }

 private:
  struct Piece {
    HostCodeAddr addr;
    std::string bytes;
    std::vector<std::pair<uint32_t, uint32_t>> recovery_points;
  };

  void Check(const Piece& piece) const {
    if (piece.addr == kNullHostCodeAddr ||
        memcmp(AsHostCode(piece.addr), piece.bytes.data(), piece.bytes.size()) != 0) {
      num_errors_++;
      return;
    }
    for (auto [fault, recovery] : piece.recovery_points) {
      num_errors_ += pool_->FindRecoveryCode(piece.addr + fault) != piece.addr + recovery;
    }
  }

  CodePool<SmallExecRegionFactory>* pool_;
  std::mt19937 rng_;
  std::vector<Piece> pieces_;
  mutable uint32_t num_errors_ = 0;
};

TEST(CodePoolThreads, AddAndForkOnManyThreads) {
  static CodePool<SmallExecRegionFactory> code_pool;
  constexpr int kThreads = 10;  // More than shards.
  std::atomic<int> num_running = kThreads;
  std::thread threads[kThreads];
  for (int i = 0; i < kThreads; i++) {
    threads[i] = std::thread([i, &num_running] {
      CodeAdder adder(&code_pool, i);
      for (int k = 0; k < 2000; k++) {
        adder.Add();
      }
      num_running--;
      adder.CheckAll();
      EXPECT_EQ(adder.num_errors(), 0u);
    });
  }
  CodeAdder adder(&code_pool, kThreads);
  do {
    adder.Add();
    code_pool.LockForFork();
    pid_t pid = fork();
    code_pool.UnlockAfterFork();
    if (pid == 0) {
      signal(SIGALRM, SIG_DFL);
      alarm(10);
      for (int k = 0; k < 500; k++) {
        adder.Add();
      }
      // Also what is from before the fork.
      adder.CheckAll();
      _exit(adder.num_errors() == 0 ? 0 : 1);
    }
    ASSERT_NE(pid, -1);
    int status;
    ASSERT_EQ(waitpid(pid, &status, 0), pid);
    EXPECT_EQ(status, 0);
  } while (num_running != 0 && !HasFailure());
  for (auto& thread : threads) {
    thread.join();
  }
  adder.CheckAll();
  EXPECT_EQ(adder.num_errors(), 0u);
}

}  // namespace

}  // namespace berberis
