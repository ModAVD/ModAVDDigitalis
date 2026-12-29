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

#ifndef BERBERIS_RUNTIME_PRIMITIVES_SPINNING_MUTEX_H_
#define BERBERIS_RUNTIME_PRIMITIVES_SPINNING_MUTEX_H_

#include <mutex>

namespace berberis {

// A mutex for sections that are much shorter than the tens of microseconds it takes to sleep and
// get woken up, most of all in a virtual machine: tries for a while before it sleeps.
class SpinningMutex {
 public:
  SpinningMutex() = default;
  SpinningMutex(const SpinningMutex&) = delete;
  SpinningMutex& operator=(const SpinningMutex&) = delete;

  void lock() {
    for (int i = 0; i < kNumTries; i++) {
      if (mutex_.try_lock()) {
        return;
      }
#if defined(__i386__) || defined(__x86_64__)
      __builtin_ia32_pause();
#endif
    }
    mutex_.lock();
  }

  void unlock() { mutex_.unlock(); }

 private:
  static constexpr int kNumTries = 100;

  std::mutex mutex_;
};

}  // namespace berberis

#endif  // BERBERIS_RUNTIME_PRIMITIVES_SPINNING_MUTEX_H_
