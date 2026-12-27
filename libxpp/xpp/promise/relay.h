/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_PROMISE_RELAY_H
#define XPP_PROMISE_RELAY_H

#include <atomic>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/promise/context.h>
#include <xpp/promise/waker.h>

namespace xpp {
namespace _ {

// An input may cache its first waker. Give it a stable relay that can
// outlive the operation without retaining the node or a detached waiter.
struct WaitRelay {
  struct Signal : AtomicPromiseWaker {
    std::atomic<bool> notified{false};
  };

  PromiseWaker wake;

  static PromiseWaker make_waker() {
    auto state      = WakeRef::make();
    state->wake_arg = new_object<Signal>();
    state->wake_cb  = [](void *arg) {
      auto *signal = static_cast<Signal *>(arg);
      signal->notified.store(true, std::memory_order_release);
      signal->wake();
    };
    state->wake_release = [](void *arg) { delete static_cast<Signal *>(arg); };
    return PromiseWaker(std::move(state));
  }

  Signal &destination() const {
    return *static_cast<Signal *>(wake.state()->wake_arg);
  }

  // Reuse the caller's context so that budgets, blocking-loop checks and
  // reschedule requests pass through nested waits. Install lazily.
  struct Scope final : PromiseContext::Route {
    Scope(const PromiseContext &cx, WaitRelay &relay, bool enabled = true)
        : context(cx), relay(relay), parent(cx.m_route), active(enabled) {
      if (!active) return;
      original        = std::move(cx.m_waker);
      context.m_route = this;
    }

    PromiseWaker install() override {
      if (!original) original = parent ? parent->install() : PromiseWaker::create();
      if (!relay.wake) relay.wake = make_waker();
      relay.destination().register_by_ref(original);
      return relay.wake;
    }

    ~Scope() {
      detach();
    }

    void detach() {
      if (!active) return;
      active          = false;
      context.m_route = parent;
      context.m_waker = std::move(original);
    }

    const PromiseContext  &context;
    WaitRelay             &relay;
    PromiseContext::Route *parent;
    PromiseWaker           original;
    bool                   active;
  };
};

} // namespace _
} // namespace xpp

#endif // XPP_PROMISE_RELAY_H
