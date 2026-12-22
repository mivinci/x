/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_H
#define XPP_QUIC_H

#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/utils.h>
#include <xpp/net/addr.h>
#include <xpp/net/tls.h>
#include <xpp/quic/stream.h>
#include <xpp/stream.h>
#include <xpp/sync/notify.h>

#include <x/quic/quic.h>

namespace xpp {
namespace quic {

using Options = xQuicOptions;

class Connection;

namespace _ {

inline Error failure(xQuicConn conn, xErrno status) {
  if (status == xErrno_Cancelled) throw TaskCancelled();
  if (conn) {
    auto detail = xQuicConnError(conn);
    if (detail.status) return detail;
  }
  return error(status);
}

struct Session {
  using Handle = xQuicStream;

  ~Session() {
    xQuicConnDestroy(handle);
  }

  void attach(xQuicConn conn) {
    // A connect promise can be constructed before entering its owner loop.
    loop   = xEventLoopCurrent();
    handle = conn;
    xQuicConnSetNotify(
      handle,
      [](void *arg, unsigned events) {
        auto &session = *static_cast<Session *>(arg);
        if (events & (xQuicEvent_Connected | xQuicEvent_Closed)) session.connecting.wake();
        if (events & (xQuicEvent_Readable | xQuicEvent_Closed)) {
          session.incoming[xQuicDirection_Bidi].wake();
          session.incoming[xQuicDirection_Uni].wake();
        }
        if (events & (xQuicEvent_Writable | xQuicEvent_Closed)) {
          try {
            session.opening.wake_all();
          } catch (...) {
            xpp::_::LoopDispatch::callback_failed();
          }
        }
      },
      this);
  }

  xErrno accept(xQuicDirection dir, Handle *out) const {
    return xQuicConnAccept(handle, dir, out);
  }

  Option<Error> terminal(xErrno status) const {
    auto why = failure(handle, status);
    if (why.kind == xQuicError_Application && !why.code) return none;
    return why;
  }

  xEventLoop        loop   = nullptr;
  xQuicConn         handle = nullptr;
  WaitSlot          connecting;
  sync::_::WaitList opening;
  WaitSlot          incoming[2];
};

struct Socket {
  using Handle = xQuicConn;

  ~Socket() {
    xQuicEndpointDestroy(handle);
  }

  xErrno accept(xQuicDirection, Handle *out) const {
    return xQuicEndpointAccept(handle, out);
  }

  Option<Error> terminal(xErrno status) const {
    if (closed) return none;
    return failure(nullptr, status);
  }

  xEventLoop    loop   = xEventLoopCurrent();
  xQuicEndpoint handle = nullptr;
  WaitSlot      incoming;
  bool          closed = false;
};

// Readiness never removes an item from the C queue. Only the next poll
// commits an accept, so dropping a woken next() leaves the item available.
template <class T, class Owner> struct Incoming final : xpp::_::StreamSource<Result<T>> {
  Incoming(Arc<Owner> owner, WaitSlot &slot, xQuicDirection direction = xQuicDirection_Bidi)
      : owner(std::move(owner)), slot(slot), direction(direction) {}
  ~Incoming() {
    detach();
  }

  void detach() noexcept override {
    slot.detach(this);
  }

  xpp::_::StreamStep<Result<T>> poll_next(const PromiseContext &cx,
                                          xpp::_::StreamBudget &budget) override {
    if (done) return Option<Result<T>>(none);
    slot.check(this);
    if (!budget.allow(cx)) return none;
    typename Owner::Handle raw    = nullptr;
    auto                   status = owner->accept(direction, &raw);
    if (status == xErrno_InvalidContext && !cx.require_loop(owner->loop)) return none;
    if (status == xErrno_Again) {
      slot.listen(this, cx);
      return none;
    }
    detach();
    if (!status) {
      budget.consumed();
      return Option<Result<T>>(Result<T>(ok, T(raw)));
    }
    done     = true;
    auto why = owner->terminal(status);
    if (!why) return Option<Result<T>>(none);
    budget.consumed();
    return Option<Result<T>>(Result<T>(err, why.unwrap()));
  }

  Arc<Owner>     owner;
  WaitSlot      &slot;
  xQuicDirection direction;
  bool           done = false;
};

struct Connect;

} // namespace _

/// A move-only authenticated session. Streams retain the shared UDP socket.
class Connection {
public:
  Connection(Connection &&) noexcept            = default;
  Connection &operator=(Connection &&) noexcept = default;
  Connection(const Connection &)                = delete;
  Connection &operator=(const Connection &)     = delete;

  Promise<Result<BiStream>> open_bi() const {
    return open<BiStream>(xQuicDirection_Bidi);
  }
  Promise<Result<SendStream>> open_uni() const {
    return open<SendStream>(xQuicDirection_Uni);
  }

  Stream<Result<BiStream>> incoming_bi() const {
    return incoming<BiStream>(xQuicDirection_Bidi);
  }
  Stream<Result<RecvStream>> incoming_uni() const {
    return incoming<RecvStream>(xQuicDirection_Uni);
  }

  /// The returned ALPN pointer is valid for the lifetime of this session.
  const char *alpn() const noexcept {
    return m_session ? xQuicConnAlpn(m_session->handle) : nullptr;
  }
  size_t buffered() const noexcept {
    return m_session ? xQuicConnBuffered(m_session->handle) : 0;
  }
  Error error() const noexcept {
    return m_session ? xQuicConnError(m_session->handle) : _::error(xErrno_InvalidState);
  }
  Result<void> close(uint64_t code = 0, const char *reason = nullptr) const {
    if (!m_session) return err(_::error(xErrno_InvalidState));
    auto status = xQuicConnClose(m_session->handle, code, reason);
    if (status) return err(_::error(status));
    return ok;
  }

private:
  friend struct _::Connect;
  template <class T, class Owner> friend struct _::Incoming;

  explicit Connection(Arc<_::Session> session) : m_session(std::move(session)) {}

  explicit Connection(xQuicConn handle) try : m_session(Arc<_::Session>::make()) {
    m_session->attach(handle);
  } catch (...) {
    xQuicConnDestroy(handle);
    throw;
  }

  template <class T> Promise<Result<T>> open(xQuicDirection dir) const {
    if (!m_session) return xpp::resolve(Result<T>(err, _::error(xErrno_InvalidState)));
    auto session = m_session;
    return sync::_::wait_for<Result<T>>(
      [session, dir](sync::_::WaitList::Listener &listener,
                     const PromiseContext        &cx) -> Option<Result<T>> {
        xQuicStream stream = nullptr;
        auto        status = xQuicConnOpen(session->handle, dir, &stream);
        if (status == xErrno_InvalidContext && !cx.require_loop(session->loop)) return none;
        if (status == xErrno_Again) {
          session->opening.listen(listener, cx);
          return none;
        }
        if (status) return Result<T>(err, _::failure(session->handle, status));
        return Result<T>(ok, T(stream));
      });
  }

  template <class T> Stream<Result<T>> incoming(xQuicDirection dir) const {
    if (!m_session) throw std::logic_error("QUIC connection was moved");
    return xpp::_::make_stream<Result<T>, _::Incoming<T, _::Session>>(
      m_session, m_session->incoming[dir], dir);
  }

  Arc<_::Session> m_session;
};

namespace _ {

struct Connect final : xpp::_::PromiseNode<Result<Connection>> {
  Connect(Arc<Socket> socket, const char *host, uint16_t port, const char *name)
      : socket(std::move(socket)), host(xpp::_::copy_c_string(host)), port(port),
        name(xpp::_::copy_c_string(name)) {}

  Option<Result<Connection>> poll(const PromiseContext &cx) override {
    if (!session->handle) {
      xQuicConn raw    = nullptr;
      auto      status = xQuicEndpointConnect(socket->handle, host.data(), port,
                                         name.empty() ? nullptr : name.data(), &raw);
      if (status == xErrno_InvalidContext && !cx.require_loop(socket->loop)) return none;
      if (status) return Result<Connection>(err, failure(nullptr, status));
      session->attach(raw);
    }
    auto status = xQuicConnStatus(session->handle);
    if (status == xErrno_InvalidContext && !cx.require_loop(socket->loop)) return none;
    if (status == xErrno_Again) {
      session->connecting.listen(this, cx);
      return none;
    }
    session->connecting.detach(this);
    if (status) return Result<Connection>(err, failure(session->handle, status));
    return Result<Connection>(ok, Connection(std::move(session)));
  }

  Arc<Socket>  socket;
  Arc<Session> session = Arc<Session>::make();
  Vec<char>    host;
  uint16_t     port;
  Vec<char>    name;
};

} // namespace _

/// One loop-bound UDP socket. TLS configuration and ALPN are copied by bind.
class Endpoint {
public:
  Endpoint(Endpoint &&) noexcept            = default;
  Endpoint &operator=(Endpoint &&) noexcept = default;
  Endpoint(const Endpoint &)                = delete;
  Endpoint &operator=(const Endpoint &)     = delete;

  static Result<Endpoint> client(const char *host, uint16_t port, const net::TlsConfig &tls,
                                 const Options &options = {}) {
    return bind(host, port, xQuicRole_Client, tls, options);
  }
  static Result<Endpoint> server(const char *host, uint16_t port, const net::TlsConfig &tls,
                                 const Options &options = {}) {
    return bind(host, port, xQuicRole_Server, tls, options);
  }

  uint16_t port() const noexcept {
    return m_socket ? xQuicEndpointPort(m_socket->handle) : 0;
  }

  /// The first poll starts a handshake. Cancelling it releases the session.
  Promise<Result<Connection>> connect(const char *ip, uint16_t port,
                                      const char *server_name = nullptr) const {
    if (!m_socket || !ip) return xpp::resolve(Result<Connection>(err, _::error(xErrno_InvalidArg)));
    return io::_::operation<Result<Connection>, _::Connect>(m_socket, ip, port, server_name);
  }
  Promise<Result<Connection>> connect(const net::SocketAddr &address,
                                      const char            *server_name = nullptr) const {
    net::_::IpText text;
    return connect(net::_::format_ip(text, address.ip()), address.port(), server_name);
  }

  Stream<Result<Connection>> incoming() const {
    if (!m_socket) throw std::logic_error("QUIC endpoint was moved");
    return xpp::_::make_stream<Result<Connection>, _::Incoming<Connection, _::Socket>>(
      m_socket, m_socket->incoming);
  }

  void close() const {
    if (m_socket && !m_socket->closed) {
      m_socket->closed = true;
      xQuicEndpointClose(m_socket->handle);
    }
  }

private:
  explicit Endpoint(Arc<_::Socket> socket) : m_socket(std::move(socket)) {}

  static Result<Endpoint> bind(const char *host, uint16_t port, xQuicRole role,
                               const net::TlsConfig &tls, const Options &options) {
    auto socket = Arc<_::Socket>::make();
    auto status = xQuicEndpointBind(host, port, role, tls.raw(), &options, &socket->handle);
    if (status) return err(_::error(status));
    xQuicEndpointSetNotify(
      socket->handle, [](void *arg, unsigned) { static_cast<_::Socket *>(arg)->incoming.wake(); },
      socket.get());
    return ok(Endpoint(std::move(socket)));
  }

  Arc<_::Socket> m_socket;
};

} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_H
