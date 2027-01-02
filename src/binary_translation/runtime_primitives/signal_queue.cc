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

#include "berberis/runtime_primitives/signal_queue.h"

#include <atomic>
#include <bit>
#include <new>

#include "berberis/base/forever_pool.h"

namespace berberis {

siginfo_t* SignalQueue::AllocSignal() {
  // The pool returns raw storage, including nodes recycled after a fatal
  // signal. Construct the optional before anyone can inspect this node.
  // region digitalis
  // And si_code, see IsFault.
  // auto* node = new (ForeverPool<Node>::Alloc()) Node;
  auto* node = new (ForeverPool<Node>::Alloc()) Node{};
  // endregion
  return &node->info;
}

std::optional<ucontext_t>* SignalQueue::GetUcontext(siginfo_t* info) {
  Node* node = std::bit_cast<Node*>(info);
  return &(node->ucontext);
}

void SignalQueue::EnqueueSignal(siginfo_t* info, const ucontext_t* ucontext) {
  Node* node = std::bit_cast<Node*>(info);
  if (ucontext) {
    node->ucontext = *ucontext;
  }
  Node* produced = produced_.load(std::memory_order_relaxed);
  do {
    node->next = produced;
  } while (!produced_.compare_exchange_weak(produced, node, std::memory_order_release));
}

siginfo_t* SignalQueue::DequeueSignalUnsafe() {
  // Pick everything produced so far.
  Node* produced = produced_.exchange(nullptr, std::memory_order_acquire);

  // Put in front of consumed.
  if (produced) {
    Node* last = produced;
    while (last->next) {
      last = last->next;
    }
    last->next = consumed_;
    consumed_ = produced;
  }

  if (!consumed_) {
    return nullptr;
  }

  // region digitalis
  auto priority = [](const Node* node) { return IsFault(node->info) ? 0 : node->info.si_signo; };
  // endregion
  // Consumed is in reverse order of arrival.
  Node** best_p = &consumed_;
  for (Node** curr_p = &consumed_->next; *curr_p; curr_p = &(*curr_p)->next) {
    // As the list is in reverse order, use '<=' to get last match.
    // region digitalis
    // if ((*curr_p)->info.si_signo <= (*best_p)->info.si_signo) {
    if (priority(*curr_p) <= priority(*best_p)) {
      // endregion
      best_p = curr_p;
    }
  }

  Node* best = *best_p;
  *best_p = best->next;

  return &best->info;
}

// region digitalis
bool SignalQueue::IsFault(const siginfo_t& info) {
  switch (info.si_signo) {
    case SIGILL:
    case SIGTRAP:
    case SIGBUS:
    case SIGFPE:
    case SIGSEGV:
    case SIGSYS:
      return info.si_code > SI_USER;
    default:
      return false;
  }
}
// endregion

void SignalQueue::FreeSignal(siginfo_t* info) {
  ForeverPool<Node>::Free(std::bit_cast<Node*>(info));
}

}  // namespace berberis
