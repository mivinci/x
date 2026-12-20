/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_adapter_timer.h - TimerAdapter for Promise.
 *
 * The timer owns its resolver through fire or cancellation. A remote
 * adapter destructor can return before the loop processes its stop.
 *
 * Used by xpp::after(ms).
 *
 * C++11-compatible. Header-only.
 */
#ifndef XPP_PROMISE_ADAPTER_TIMER_H
#define XPP_PROMISE_ADAPTER_TIMER_H

#include <exception>
#include <memory>
#include <stdexcept>

#include <xpp/promise_adapter.h>

#include <x/base/event.h>

namespace xpp {

/* ── TimerAdapter ────────────────────────────────────────────────── */

class TimerAdapter {
public:
  TimerAdapter(PromiseResolver<void> &&resolver, uint64_t ms) {
    std::unique_ptr<Resolver> pending(new Resolver(std::move(resolver)));
    m_handle = xTimerStartManaged(&fire, pending.get(), &cancel, ms, 0);
    if (m_handle)
      pending.release();
    else
      pending->reject(std::make_exception_ptr(std::runtime_error("xTimerStart failed")));
  }

  ~TimerAdapter() {
    if (m_handle) xTimerStop(m_handle);
  }

  TimerAdapter(const TimerAdapter &)            = delete;
  TimerAdapter &operator=(const TimerAdapter &) = delete;
  TimerAdapter(TimerAdapter &&)                 = delete;
  TimerAdapter &operator=(TimerAdapter &&)      = delete;

private:
  using Resolver = PromiseResolver<void>;
  static void fire(void *arg) {
    std::unique_ptr<Resolver> resolver(static_cast<Resolver *>(arg));
    resolver->resolve();
  }
  static void cancel(void *arg) {
    std::unique_ptr<Resolver> resolver(static_cast<Resolver *>(arg));
    if (resolver->is_pending()) resolver->reject(std::make_exception_ptr(TaskCancelled()));
  }

  xTimer m_handle;
};

} // namespace xpp

#endif // XPP_PROMISE_ADAPTER_TIMER_H
