/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SERVICE_LIMITS_H
#define XPP_SERVICE_LIMITS_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/sync/semaphore.h>
#include <xpp/sys/mutex.h>
#include <xpp/task/state.h>

#include <x/base/event.h>

namespace xpp {
namespace _ {

inline uint64_t service_now_ns() noexcept {
  return xTestClockNowNs(xEventLoopTestClock(xEventLoopCurrent()));
}

class ServiceRate {
  struct Window {
    uint64_t reset = 0;
    size_t   used  = 0;
  };

public:
  ServiceRate(size_t count, uint64_t ms) : m_count(count), m_ms(ms) {}

  bool admit() {
    auto       window = m_window.lock();
    const auto now    = service_now_ns();
    if (now >= window->reset) {
      window->reset = deadline_after(now, m_ms);
      window->used  = 0;
    }
    if (window->used == m_count) return false;
    ++window->used;
    return true;
  }

private:
  size_t             m_count;
  uint64_t           m_ms;
  sys::Mutex<Window> m_window;
};

class ServiceCircuit {
  struct State {
    uint64_t generation = 1;
    uint64_t reopen_at  = 0;
    size_t   failures   = 0;
    bool     probing    = false;
  };

public:
  ServiceCircuit(size_t failures, uint64_t ms) : m_failures(failures), m_ms(ms) {}

  bool blocked() {
    auto state = m_state.lock();
    return blocked(*state);
  }

  // A zero ticket rejects the attempt. After cooldown just one probe can
  // enter, even when callers arrive on different workers.
  uint64_t enter() {
    auto state = m_state.lock();
    if (blocked(*state)) return 0;
    state->probing = state->failures == m_failures;
    return state->generation;
  }

  enum class Outcome {
    Success,
    Failure,
    Abandoned
  };

  void leave(uint64_t ticket, Outcome outcome) {
    auto state = m_state.lock();
    // Late completions from before a trip must not heal a new generation.
    if (ticket != state->generation) return;
    const bool probe = state->probing;
    state->probing   = false;
    if (outcome == Outcome::Abandoned) return;
    if (outcome == Outcome::Success) {
      state->failures = 0;
    } else if (probe || ++state->failures == m_failures) {
      state->reopen_at = deadline_after(service_now_ns(), m_ms);
      if (++state->generation == 0) ++state->generation;
    }
  }

private:
  bool blocked(const State &state) const {
    return state.probing || (state.failures == m_failures && service_now_ns() < state.reopen_at);
  }

  size_t            m_failures;
  uint64_t          m_ms;
  sys::Mutex<State> m_state;
};

// Published configurations are immutable. Reconfiguring a copy replaces
// only the selected limit, preserving the other shared admission pools.
struct ServiceLimits {
  Option<sync::Semaphore>     slots;
  Option<size_t>              max_waiters;
  uint64_t                    timeout_ms = UINT64_MAX;
  Option<Arc<ServiceRate>>    rate;
  Option<Arc<ServiceCircuit>> circuit;
};

using ServiceConfig = Option<Arc<ServiceLimits>>;

template <class Derived> class ServiceBuilder {
public:
  /// Share this many running attempts. By default callers wait in FIFO order.
  Derived &concurrency_limit(size_t count) {
    edit().slots = sync::Semaphore(count);
    return self();
  }

  /// Bound the FIFO behind the concurrency limit. Reject excess calls.
  Derived &buffer(size_t capacity) {
    edit().max_waiters = capacity;
    return self();
  }

  /// Reject immediately when busy unless an explicit buffer still has room.
  Derived &load_shed() {
    if (!m_config || !m_config.as_deref()->max_waiters) buffer(0);
    return self();
  }

  /// One deadline from first poll, including all waits and retry attempts.
  Derived &timeout(uint64_t ms) {
    edit().timeout_ms = ms;
    return self();
  }

  /// Allow count starts in a fixed window beginning at the first attempt.
  Derived &rate_limit(size_t count, uint64_t window_ms) {
    if (!count || !window_ms)
      XPP_THROW_AS(std::invalid_argument, "rate_limit needs a positive count and window");
    edit().rate = Arc<ServiceRate>::make(count, window_ms);
    return self();
  }

  /// Trip after consecutive failed attempts, then allow one recovery probe.
  Derived &circuit_breaker(size_t failures, uint64_t cooldown_ms) {
    if (!failures)
      XPP_THROW_AS(std::invalid_argument, "circuit_breaker needs a positive failure count");
    edit().circuit = Arc<ServiceCircuit>::make(failures, cooldown_ms);
    return self();
  }

protected:
  explicit ServiceBuilder(ServiceConfig config = none) : m_config(std::move(config)) {}
  ServiceConfig m_config;

private:
  Derived &self() {
    return static_cast<Derived &>(*this);
  }

  ServiceLimits &edit() {
    m_config =
      m_config ? Arc<ServiceLimits>::make(*m_config.as_deref()) : Arc<ServiceLimits>::make();
    return *m_config.as_deref();
  }
};

} // namespace _
} // namespace xpp

#endif // XPP_SERVICE_LIMITS_H
