/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SERVICE_BALANCE_H
#define XPP_SERVICE_BALANCE_H

#include <atomic>
#include <cstddef>
#include <utility>

#include <xpp/arc.h>
#include <xpp/panic.h>
#include <xpp/vec.h>

namespace xpp {

/// Copies share a fixed set of handlers and one cursor. Endpoints must
/// support concurrent calls. A service retains its dispatcher while a
/// returned promise can still borrow an endpoint.
template <class Handler> class RoundRobin {
  struct State {
    explicit State(Vec<Handler> handlers) : endpoints(std::move(handlers)) {}
    Vec<Handler>        endpoints;
    std::atomic<size_t> cursor{0};
  };

public:
  explicit RoundRobin(Vec<Handler> endpoints) : m_state(Arc<State>::make(std::move(endpoints))) {
    if (m_state->endpoints.empty())
      XPP_THROW_AS(std::invalid_argument, "round_robin requires at least one endpoint");
  }

  size_t size() const {
    return m_state->endpoints.len();
  }

  template <class... Args>
  auto operator()(Args &&...args) const
    -> decltype(std::declval<Handler &>()(std::forward<Args>(args)...)) {
    // Only ticket assignment needs atomicity. The endpoint list never moves.
    const auto ticket = m_state->cursor.fetch_add(1, std::memory_order_relaxed);
    return m_state->endpoints[ticket % size()](std::forward<Args>(args)...);
  }

private:
  Arc<State> m_state;
};

/// Dispatch one attempt per endpoint in order, including explicit retries.
template <class Handler> RoundRobin<Handler> round_robin(Vec<Handler> endpoints) {
  return RoundRobin<Handler>(std::move(endpoints));
}

} // namespace xpp

#endif // XPP_SERVICE_BALANCE_H
