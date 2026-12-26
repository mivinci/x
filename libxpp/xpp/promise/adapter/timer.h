/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise/adapter/timer.h - TimerAdapter for Promise.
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

#include <cstdint>
#include <exception>
#include <new>
#include <stdexcept>
#include <utility>

#include <xpp/own.h>
#include <xpp/promise/adapter/core.h>
#include <xpp/promise/error.h>
#include <xpp/timer.h>

#include <x/base/event.h>

namespace xpp {

/* ── TimerAdapter ────────────────────────────────────────────────── */

class TimerAdapter {
public:
  TimerAdapter(PromiseResolver<void> &&resolver, uint64_t ms) {
    Own<Resolver> pending(new (std::nothrow) Resolver(std::move(resolver)));
    if (!pending) {
      resolver.reject(AsyncError::OutOfMemory);
      return;
    }
    auto          result = _::start_managed_timer(&fire, std::move(pending), &cancel, ms, 0);
    if (result.is_ok())
      m_handle = result.unwrap();
    else
      result.unwrap_err()->reject(_::submission_failure("xTimerStart failed"));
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
    Own<Resolver> resolver(static_cast<Resolver *>(arg));
    resolver->resolve();
  }
  static void cancel(void *arg) {
    Own<Resolver> resolver(static_cast<Resolver *>(arg));
    if (resolver->is_pending()) resolver->reject(AsyncError::Cancelled);
  }

  xTimer m_handle = nullptr;
};

} // namespace xpp

#endif // XPP_PROMISE_ADAPTER_TIMER_H
