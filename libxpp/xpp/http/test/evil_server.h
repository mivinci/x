/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * evil_server.h — xpp::http::test::EvilServer: fault-injection test peer.
 *
 * Layer 2 of the three-layer HTTP testing model: behaviors a
 * well-formed server cannot produce (a server that lies about
 * Content-Length and truncates the body — the wiremock Fault family).
 *
 * Raw TCP (no HTTP library) — the whole point is malformed framing.
 * Construction starts listening on 127.0.0.1:0; RAII destructor closes.
 *
 * Test-only. NOT part of any public umbrella.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_HTTP_TEST_EVIL_SERVER_H
#define XPP_HTTP_TEST_EVIL_SERVER_H

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <new>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/bytes.h>
#include <xpp/net/addr.h>
#include <xpp/own.h>
#include <xpp/scheduler.h>
#include <xpp/vec.h>

#include <x/base/event.h>
#include <x/base/list.h>
#include <x/base/socket.h>
#include <x/net/tcp.h>

namespace xpp {
namespace http {
namespace test {

/**
 * @brief Preset malicious response.
 */
struct EvilSpec {
  /// The full body — used ONLY to declare Content-Length.
  Bytes body;
  /// Actually send only the first N bytes, then hard-close.
  /// Must be < body.size() to have any effect.
  size_t send_only = 0;
};

/**
 * @brief Fault-injection HTTP peer (raw TCP).
 *
 * Accepts a connection, reads the request (discarded), then writes a
 * response declaring the FULL Content-Length but sending only
 * `send_only` bytes before closing the connection — simulating a
 * mid-body disconnect. The client under test must surface this as a
 * transport error, not a truncated EOF.
 *
 * @code
 *   EvilSpec spec;
 *   Vec<uint8_t> data;
 *   data.resize(1024 * 1024, 'z');
 *   spec.body = Bytes::from(std::move(data));
 *   spec.send_only = 64 * 1024;
 *   test::EvilServer evil(std::move(spec));
 *   auto r = client.get(test::url_for(evil.port())).await();
 *   ASSERT_TRUE(r.is_ok());
 *   EXPECT_TRUE(r.unwrap().bytes().await().is_err());
 * @endcode
 */
class EvilServer {
public:
  EvilServer()                                  = default;
  EvilServer(EvilServer &&) noexcept            = default;
  EvilServer &operator=(EvilServer &&) noexcept = default;
  EvilServer(const EvilServer &)                = delete;
  EvilServer &operator=(const EvilServer &)     = delete;

  explicit EvilServer(EvilSpec spec) : m_state(xpp::_::new_object<State>(spec)) {}

  /** @brief The kernel-assigned port, or zero after close or move. */
  uint16_t port() const noexcept {
    return m_state ? m_state->port : 0;
  }

  /** @brief Close the listener and all accepted connections. Idempotent. */
  void close() {
    m_state.reset();
  }

private:
  struct Connection : xList {
    Connection(xTcpConn conn, const Vec<char> &response) : conn(conn), response(response) {}

    ~Connection() {
      xListDel(this);
      xTcpConnClose(conn);
    }

    // Return false on completion or error. Dispatch releases the connection
    // once, even if a single notification contains both readiness bits.
    bool advance(xSocket sock, xEventMask mask) {
      if (!writing) {
        if (!(mask & xEvent_Read)) return true;
        const auto n = xTcpConnRecv(conn, request + used, sizeof(request) - used);
        if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
        if (!n) return false;
        used += static_cast<size_t>(n);
        const char end[] = "\r\n\r\n";
        if (std::search(request, request + used, end, end + 4) == request + used)
          return used < sizeof(request);
        if (xSocketSetMask(sock, xEvent_Write) != xErrno_Ok) return false;
        writing = true;
      } else if (!(mask & xEvent_Write)) {
        return true;
      }

      const auto n = xTcpConnSend(conn, response.data() + sent, response.len() - sent);
      if (n < 0) return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
      sent += static_cast<size_t>(n);
      return n > 0 && sent < response.len();
    }

    xTcpConn         conn;
    const Vec<char> &response;
    char             request[8192];
    size_t           used    = 0;
    size_t           sent    = 0;
    bool             writing = false;
  };

  // Both the listener callback and the loop borrow this stable address.
  // All peers read the same immutable reply and keep independent offsets.
  struct State : xpp::_::LoopTask {
    explicit State(const EvilSpec &spec) : loop(xEventLoopCurrent()) {
      XPP_ASSERT(loop, "EvilServer requires a WaitScope");
      const auto &owner = xpp::_::LoopState::get(loop);
      XPP_ASSERT(!owner->stopping(), "EvilServer requires a running loop");
      xListInit(&connections);
      char         header[128];
      int          n      = std::snprintf(header, sizeof(header),
                                          "HTTP/1.1 200 OK\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n",
                                          spec.body.size());
      const size_t len    = static_cast<size_t>(n);
      const size_t actual = std::min(spec.send_only, spec.body.size());
      XPP_ASSERT(n > 0 && len < sizeof(header) &&
                   actual <= std::numeric_limits<size_t>::max() - len,
                 "EvilServer: invalid response length");
      response.resize(len + actual, 0);
      std::memcpy(response.data(), header, len);
      if (actual) std::memcpy(response.data() + len, spec.body.data(), actual);

      listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, on_accept, this);
      XPP_ASSERT(listener, "EvilServer: xTcpListenerCreate failed");
      auto address = net::sockname(xSocketFd(xTcpListenerSocket(listener)));
      XPP_ASSERT(address && address.unwrap().port(), "EvilServer: getsockname failed");
      port   = address.unwrap().port();
      cancel = [](LoopTask *task) { static_cast<State *>(task)->close(); };
      owner->track(this);
    }

    ~State() {
      close();
    }

    void close() {
      if (!listener) return;
      xListDel(this);
      const bool rebind = loop != xEventLoopCurrent();
      if (rebind) xEventLoopEnter(loop);
      xTcpListenerDestroy(listener);
      listener = nullptr;
      port     = 0;
      while (!xListEmpty(&connections)) {
        Own<Connection> peer(static_cast<Connection *>(connections.next));
      }
      if (rebind) xEventLoopLeave();
    }

    xEventLoop   loop;
    xTcpListener listener = nullptr;
    uint16_t     port     = 0;
    xList        connections;
    Vec<char>    response;
  };

  static void on_accept(xTcpListener, xTcpConn conn, const struct sockaddr *, socklen_t,
                        void *arg) {
    auto           *state = static_cast<State *>(arg);
    Own<Connection> peer(new (std::nothrow) Connection(conn, state->response));
    if (!peer) return xTcpConnClose(conn);
    xListAddTail(&state->connections, peer.get());
    auto sock = xTcpConnSocket(conn);
    if (xSocketSetCallback(sock, on_event, peer.get()) != xErrno_Ok ||
        xSocketSetMask(sock, xEvent_Read) != xErrno_Ok)
      return;
    peer.release(); // The list owns it until completion or shutdown.
  }

  static void on_event(xSocket sock, xEventMask mask, void *arg) {
    Own<Connection> peer(static_cast<Connection *>(arg));
    if (peer->advance(sock, mask)) peer.release();
  }

  Own<State> m_state;
};

} // namespace test
} // namespace http
} // namespace xpp

#endif // XPP_HTTP_TEST_EVIL_SERVER_H
