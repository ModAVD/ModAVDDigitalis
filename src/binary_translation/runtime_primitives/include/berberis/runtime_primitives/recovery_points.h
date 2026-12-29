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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_RECOVERY_POINTS_H_
#define BERBERIS_RUNTIME_PRIMITIVES_RECOVERY_POINTS_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>

#include "berberis/base/arena_alloc.h"
#include "berberis/base/arena_vector.h"
#include "berberis/runtime_primitives/host_code.h"

namespace berberis {

// The recovery points of all code in a code pool. There are several per region and hardly any is
// ever looked up: appending is what has to be fast.
class RecoveryPoints {
 public:
  // Replaces a recovery point with the same address.
  void Add(HostCodeAddr fault_addr, HostCodeAddr recovery_addr) {
    const HostCodeAddr recovery_base = recovery_addr & ~kOffsetMask;
    if (runs_.empty() || fault_addr <= runs_.back().last_fault) [[unlikely]] {
      // A new monotone run. A later copy of the same fault address wins.
      runs_.push_back({fault_addr, fault_addr, windows_.size(), windows_.size() + 1, false});
      windows_.push_back({fault_addr, recovery_base, points_.size()});
    } else {
      auto& run = runs_.back();
      if (run.wide) [[unlikely]] {
        run.last_fault = fault_addr;
        ++run.end;
        wide_points_.Add(fault_addr, recovery_addr);
        return;
      }
      if (fault_addr - windows_.back().first_fault > kOffsetMask ||
          recovery_base != windows_.back().recovery_base) [[unlikely]] {
        // If windows are consistently sparse, keep the remainder of this
        // monotone sequence full-width instead of growing an index per point.
        const size_t window_count = run.end - run.begin;
        if (window_count >= 32 &&
            window_count > (points_.size() - windows_[run.begin].begin) / 32) {
          const size_t begin = wide_points_.size();
          runs_.push_back({fault_addr, fault_addr, begin, begin + 1, true});
          wide_points_.Add(fault_addr, recovery_addr);
          return;
        }
        ++run.end;
        windows_.push_back({fault_addr, recovery_base, points_.size()});
      }
      run.last_fault = fault_addr;
    }
    points_.Add(static_cast<uint16_t>(fault_addr - windows_.back().first_fault),
                static_cast<uint16_t>(recovery_addr & kOffsetMask));
  }

  // Returns the recovery address, or 0. Newer runs take precedence.
  [[nodiscard]] uintptr_t Find(uintptr_t fault_addr) const {
    for (auto run = runs_.rbegin(); run != runs_.rend(); ++run) {
      if (fault_addr < run->first_fault || fault_addr > run->last_fault) {
        continue;
      }
      if (run->wide) {
        if (const auto* point = wide_points_.Find(run->begin, run->end, fault_addr)) {
          return point->recovery;
        }
        continue;
      }
      // Every window begins with its first fault. The bounds above ensure
      // upper_bound cannot return the first iterator.
      const auto after = std::upper_bound(
          windows_.begin() + run->begin,
          windows_.begin() + run->end,
          fault_addr,
          [](uintptr_t addr, const Window& window) { return addr < window.first_fault; });
      const auto& window = *(after - 1);
      const uintptr_t offset = fault_addr - window.first_fault;
      if (offset > kOffsetMask) {
        continue;
      }
      const size_t limit = after == windows_.end() ? points_.size() : after->begin;
      if (const auto* point = points_.Find(window.begin, limit, offset)) {
        return window.recovery_base | point->recovery;
      }
    }
    return 0;
  }

 private:
  static constexpr HostCodeAddr kOffsetMask = UINT16_MAX;
  // A single append-only sequence per width. One directory entry per 4 KiB
  // of data. Neither growing the directory nor a new run copies past points.
  template <class Address>
  class Points {
   public:
    struct Point {
      Address fault;
      Address recovery;
    };

    explicit Points(Arena* arena) : chunks_(arena) {}

    size_t size() const { return size_; }

    void Add(Address fault, Address recovery) {
      const size_t index = size_ % kPerChunk;
      if (index == 0) [[unlikely]] {
        auto* arena = chunks_.get_allocator().arena();
        chunks_.push_back(NewArrayInArena<Point>(arena, kPerChunk));
      }
      chunks_.back()[index] = {fault, recovery};
      ++size_;
    }

    // Keys in this slice are strictly increasing.
    const Point* Find(size_t begin, size_t end, uintptr_t fault) const {
      while (begin < end) {
        const size_t mid = begin + (end - begin) / 2;
        const Point& p = chunks_[mid / kPerChunk][mid % kPerChunk];
        if (p.fault == fault) {
          return &p;
        }
        if (p.fault < fault) {
          begin = mid + 1;
        } else {
          end = mid;
        }
      }
      return nullptr;
    }

   private:
    static constexpr size_t kPerChunk = 4096 / sizeof(Point);
    size_t size_ = 0;
    ArenaVector<Point*> chunks_;
  };
  // Offsets have separate bases. No locality or ordering is assumed between
  // an instruction and its recovery target.
  struct Window {
    HostCodeAddr first_fault;
    HostCodeAddr recovery_base;
    size_t begin;
  };
  struct Run {
    HostCodeAddr first_fault;
    HostCodeAddr last_fault;
    size_t begin;
    size_t end;  // Half-open span of windows, or full-width points if wide.
    bool wide;
  };

  // Never use malloc here. A guest fork can leave its locks held by other threads.
  Arena arena_;
  Points<uint16_t> points_{&arena_};
  Points<HostCodeAddr> wide_points_{&arena_};
  ArenaVector<Window> windows_{&arena_};
  ArenaVector<Run> runs_{&arena_};
};

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_RECOVERY_POINTS_H_
