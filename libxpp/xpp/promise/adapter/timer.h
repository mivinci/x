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
#include <new>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/own.h>
#include <xpp/promise/adapter/core.h>
#include <xpp/promise/allocator.h>
#include <xpp/promise/error.h>

#include <x/base/event.h>

namespace xpp {

namespace _ {
struct TimerDeadline {
  uint64_t ns;
};
} // namespace _

/* ── TimerAdapter ────────────────────────────────────────────────── */

class TimerAdapter {
public:
  TimerAdapter(PromiseResolver<void> &&resolver, uint64_t ms)
      : TimerAdapter(std::move(resolver), ms, false) {}

  TimerAdapter(PromiseResolver<void> &&resolver, _::TimerDeadline deadline)
      : TimerAdapter(std::move(resolver), deadline.ns, true) {}

  ~TimerAdapter() {
    if (m_handle) xTimerStop(m_handle);
  }

  TimerAdapter(const TimerAdapter &)            = delete;
  TimerAdapter &operator=(const TimerAdapter &) = delete;
  TimerAdapter(TimerAdapter &&)                 = delete;
  TimerAdapter &operator=(TimerAdapter &&)      = delete;

private:
  using Resolver = PromiseResolver<void>;
  using Pending  = Own<Resolver, _::SignalAllocator>;

  TimerAdapter(Resolver &&resolver, uint64_t time, bool absolute) {
    auto memory = _::SignalAllocator{}.allocate(Layout::of<Resolver>());
    if (!memory) {
      resolver.reject(AsyncError::OutOfMemory);
      return;
    }
    Pending pending(::new (memory.unwrap().data()) Resolver(std::move(resolver)));
    m_handle = absolute ? xTimerStartManagedAt(&fire, pending.get(), &cancel, time)
                        : xTimerStartManaged(&fire, pending.get(), &cancel, time, 0);
    if (m_handle)
      pending.release();
    else
      pending->reject(_::submission_failure("xTimerStart failed"));
  }

  static void fire(void *arg) {
    Pending resolver(static_cast<Resolver *>(arg));
    resolver->resolve();
  }
  static void cancel(void *arg) {
    Pending resolver(static_cast<Resolver *>(arg));
    if (resolver->is_pending()) resolver->reject(AsyncError::Cancelled);
  }

  xTimer m_handle = nullptr;
};

} // namespace xpp

#endif // XPP_PROMISE_ADAPTER_TIMER_H
