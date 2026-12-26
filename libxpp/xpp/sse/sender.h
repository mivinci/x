/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SSE_SENDER_H
#define XPP_SSE_SENDER_H

#include <cstddef>
#include <stdexcept>
#include <utility>

#include <xpp/http/response.h>
#include <xpp/panic.h>
#include <xpp/sse/event.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace sse {

struct Channel;

/// Each copy shares the bounded queue for one HTTP response.
class Sender {
  using Permit      = sync::mpsc::SendPermit<Bytes>;
  using Reservation = Result<Permit, sync::mpsc::ReserveError>;

public:
  /// Wait for capacity before encoding. A rejected reservation means the
  /// reader disconnected or the response has been closed.
  Promise<http::Result<void>> send(Event event) {
    return m_tx.reserve().then(Publish{m_tx, std::move(event), m_limit});
  }

  /// Ok(false) means the queue is full. The caller still owns the event.
  http::Result<bool> try_send(const Event &event) {
    auto permit = m_tx.try_reserve();
    if (!permit && permit.unwrap_err() == sync::mpsc::ReserveError::Full) return ok(false);
    auto result = publish(std::move(permit), event, m_limit);
    if (!result) return err(std::move(result).unwrap_err());
    return ok(true);
  }

  void close() {
    m_tx.close();
  }

private:
  friend Channel channel(size_t, size_t);
  Sender(sync::mpsc::Sender<Bytes> tx, size_t limit) : m_tx(std::move(tx)), m_limit(limit) {}

  static http::Result<void> publish(Reservation permit, const Event &event, size_t limit) {
    if (permit) {
      auto encoded = encode(event, limit);
      if (!encoded) return err(std::move(encoded).unwrap_err());
      if (permit.unwrap().send(std::move(encoded).unwrap())) return ok;
    }
    return err(
      http::Error(http::Error::Kind::Io, String::from_utf8("SSE response closed").unwrap()));
  }

  struct Publish {
    // A pending send keeps the final sender alive until admission or cancellation.
    sync::mpsc::Sender<Bytes> sender;
    Event                     event;
    size_t                    limit;
    http::Result<void>        operator()(Reservation permit) {
      // A completed node can stay alive inside all() or a continuation.
      // Release this send's queue ownership as soon as it has published.
      auto keep_alive = std::move(sender);
      auto value      = std::move(event);
      return publish(std::move(permit), value, limit);
    }
  };

  sync::mpsc::Sender<Bytes> m_tx;
  size_t                    m_limit;
};

struct Channel {
  Sender         sender;
  http::Response response;
};

/// Open a streaming response with a comment so the HTTP headers reach the
/// subscriber even when no application events have been published yet.
inline Channel channel(size_t capacity = 16, size_t max_event_bytes = 1024 * 1024) {
  if (!capacity || !max_event_bytes)
    XPP_THROW_AS(std::invalid_argument, "SSE limits must be positive");
  auto pipe = sync::mpsc::channel<Bytes>(capacity);
  auto body = http::Body::from_channel(std::move(pipe.second), {}, Arc<Option<http::Error>>::make(),
                                       Bytes::from(":\n\n"));
  auto response = http::Response::builder()
                    .header("Content-Type", "text/event-stream")
                    .header("Cache-Control", "no-cache")
                    .end_on_shutdown()
                    .body(std::move(body));
  return Channel{Sender(std::move(pipe.first), max_event_bytes), std::move(response)};
}

} // namespace sse
} // namespace xpp

#endif // XPP_SSE_SENDER_H
