/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * cancellation_token.h - xpp::sync::CancellationToken.
 *
 * A copyable, one-shot cancellation signal shared through Arc state.
 * Cancellation is idempotent and thread-safe. Waiters join an intrusive
 * list under a mutex. Cancellation detaches each waiter before waking it
 * outside the lock.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_SYNC_CANCELLATION_TOKEN_H
#define XPP_SYNC_CANCELLATION_TOKEN_H

#include <atomic>

#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/sys/internal.h>

#include <x/base/list.h>

namespace xpp {
namespace sync {

namespace _ {

struct CancellationState {
  CancellationState() {
    xListInit(&waiting);
  }

  sys::_::Mutex        mutex;
  sys::_::Atomic<bool> cancelled{false};
  xList                waiting;
};

struct CancellationNode final : xpp::_::PromiseNode<void>, xList {
  explicit CancellationNode(const Arc<CancellationState> &state) : state(state) {}

  ~CancellationNode() override {
    sys::_::Lock lock(state->mutex);
    if (waker) xListDel(this);
  }

  Option<Void> poll(const PromiseContext &cx) override {
    sys::_::Lock lock(state->mutex);
    if (state->cancelled.load(std::memory_order_relaxed)) return Void{};
    const auto &wake = cx.waker();
    if (!waker) xListAddTail(&state->waiting, this);
    waker = wake;
    return none;
  }

  Arc<CancellationState> state;
  Option<PromiseWaker>   waker; // present exactly while linked
};

} // namespace _

/**
 * @brief A shared, one-shot cancellation signal.
 *
 * Default construction creates an independent uncancelled signal. Copies
 * share the same signal, so cancelling one copy cancels every copy.
 */
class CancellationToken {
  using State = _::CancellationState;
  Arc<State> m_state;

public:
  CancellationToken() : m_state(Arc<State>::make()) {}

  /**
   * @brief Signal cancellation.
   *
   * Safe to call from any thread and idempotent. Every waiter registered
   * before cancellation can resume. A waiter racing with cancellation
   * either observes the flag on its next poll or is woken by this call.
   */
  void cancel() const {
    sys::_::Lock lock(m_state->mutex);
    if (m_state->cancelled.load(std::memory_order_relaxed)) return;
    m_state->cancelled.store(true, std::memory_order_release);
    // New polls now see the flag. Detach before waking so that dropping
    // any of the other waiters concurrently is safe.
    while (!xListEmpty(&m_state->waiting)) {
      auto *node = static_cast<_::CancellationNode *>(m_state->waiting.next);
      xListDel(node);
      auto wake = node->waker.take();
      lock.unlock();
      wake.unwrap().wake();
      lock.lock();
    }
  }

  /**
   * @brief Return whether cancellation has been signalled.
   */
  bool is_cancelled() const noexcept {
    return m_state->cancelled.load(std::memory_order_acquire);
  }

  /**
   * @brief Return a promise that resolves when cancellation is signalled.
   *
   * If the token is already cancelled, the returned promise is ready
   * immediately. A pending wait resolves when its next poll observes cancellation.
   * Dropping a pending wait leaves other waiters unaffected.
   */
  Promise<void> cancelled() const {
    if (is_cancelled()) return xpp::resolve();
    return Promise<void>(xpp::_::OwnPromiseNode<void>(
      xpp::_::promise::allocate<_::CancellationNode>(nullptr, m_state)));
  }
};

} // namespace sync
} // namespace xpp

#endif // XPP_SYNC_CANCELLATION_TOKEN_H
