/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_TRAILERS_H
#define XPP_HTTP_TRAILERS_H

#include <atomic>
#include <utility>

#include <xpp/arc.h>
#include <xpp/http/header.h>

namespace xpp {
namespace http {

/// Shared, write-once final fields. A streaming producer publishes its
/// trailers before closing the body channel. Readers can retain a copy
/// across threads and inspect the fields after a successful EOF.
class Trailers {
  struct State {
    std::atomic_flag  claimed = ATOMIC_FLAG_INIT;
    std::atomic<bool> ready{false};
    HeaderMap         fields;
  };

public:
  Trailers() : m_state(Arc<State>::make()) {}

  /// Only the first publisher can install fields.
  bool publish(HeaderMap fields) const {
    if (m_state->claimed.test_and_set(std::memory_order_relaxed)) return false;
    m_state->fields = std::move(fields);
    m_state->ready.store(true, std::memory_order_release);
    return true;
  }

  /// The returned fields stay immutable for the lifetime of this handle.
  const HeaderMap &get() const {
    return m_state->ready.load(std::memory_order_acquire) ? m_state->fields : empty();
  }

  static const HeaderMap &empty() {
    static const HeaderMap fields;
    return fields;
  }

private:
  Arc<State> m_state;
};

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_TRAILERS_H
