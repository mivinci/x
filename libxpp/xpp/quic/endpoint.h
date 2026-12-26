/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_ENDPOINT_H
#define XPP_QUIC_ENDPOINT_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/io/utils.h>
#include <xpp/net/addr.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/promise/core.h>
#include <xpp/promise/node.h>
#include <xpp/promise/waker.h>
#include <xpp/quic/connection.h>
#include <xpp/quic/owner.h>
#include <xpp/quic/session.h>
#include <xpp/quic/stream.h>
#include <xpp/result.h>
#include <xpp/scheduler.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>

#include <x/base/error.h>
#include <x/base/list.h>
#include <x/quic/quic.h>

namespace xpp {
namespace quic {

using Options = xQuicOptions;

namespace _ {

struct DialRequest : Request {
  DialRequest(const char *host, uint16_t port, const char *name)
      : host(host), port(port), name(xpp::_::optional_c_string(name)) {}

  CString              host;
  uint16_t             port;
  Option<CString>      name;
  Option<Ref<Session>> session;
};

struct Socket final : Resident<Socket, xQuicEndpoint> {
  // Allow as many bytes on their way to the loop as C may queue itself.
  explicit Socket(const Options &options)
      : staging_limit(options.send_buffer ? options.send_buffer : 1024 * 1024) {
    xListInit(&dialing);
  }

  static void observe(xQuicEndpoint endpoint, xQuicNotifyFunc fn, void *arg) {
    xQuicEndpointSetNotify(endpoint, fn, arg);
  }
  static void destroy(xQuicEndpoint endpoint) {
    xQuicEndpointDestroy(endpoint);
  }

  void opened() {
    port = xQuicEndpointPort(handle);
  }
  bool finished() const {
    return down;
  }
  void abandon() {
    Option<Ref<Session>> unclaimed;
    Lock                 lock(gate);
    unclaimed = std::move(incoming[0].ready);
  }
  void snapshot() {}

  // C reports the closure to every session before it returns. Let those
  // callbacks, and whatever they wake, in without holding this gate.
  void commands(Lock &lock) {
    if (!closing) return;
    closing  = false;
    down     = true;
    auto raw = handle;
    lock.unlock();
    xQuicEndpointClose(raw);
    lock.lock();
  }

  void serve(Lock &lock, unsigned events) {
    if (!dead()) commands(lock);
    if (events & xQuicEvent_Closed) down = true;
    if (!handle) return;
    auto  accepting = incoming[0].advance(*this, xQuicDirection_Bidi, events);
    xList settled;
    xListInit(&settled);
    while (!xListEmpty(&dialing)) {
      auto &request = *static_cast<DialRequest *>(static_cast<Request *>(dialing.next));
      if (!dead()) {
        XPP_TRY {
          request.status = dial(request);
        }
        XPP_CATCH(...) {
          request.status = xErrno_NoMemory;
        }
        request.done = true;
      }
      xListDel(&request);
      xListAddTail(&settled, &request);
    }
    lock.unlock();
    notify(std::move(accepting));
    lock.lock();
    wake_all(lock, settled);
  }

  Ref<Session> wrap(xQuicConn raw) {
    return adopt<Session>(raw, staging_limit);
  }

  xErrno next(xQuicDirection, xQuicConn *out) {
    return xQuicEndpointAccept(handle, out);
  }

  xErrno dial(DialRequest &request) {
    xQuicConn raw    = nullptr;
    auto      result = xQuicEndpointConnect(handle, request.host.c_str(), request.port,
                                            xpp::_::c_str(request.name), &raw);
    if (!result) request.session = wrap(raw);
    return result;
  }

  Option<Error> terminal(const PromiseContext &cx, xErrno result) {
    {
      Lock lock(gate);
      if (closed) return none;
    }
    if (result == xErrno_Cancelled) return cx.cancel();
    return error(result);
  }

  void close() {
    Lock lock(gate);
    if (closed || !handle) return;
    closed = closing = true;
    if (owner->is_owner())
      commands(lock);
    else
      post();
  }

  const size_t    staging_limit;
  Intake<Session> incoming[1];
  xList           dialing;
  uint16_t        port = 0;

private:
  bool closed  = false; // by the application
  bool closing = false; // on another thread, not yet applied
  bool down    = false; // C has no more events for this endpoint
};

struct Connect final : xpp::_::PromiseNode<Result<Connection>>, DialRequest {
  Connect(const Ref<Socket> &socket, const char *host, uint16_t port, const char *name)
      : DialRequest(host, port, name), socket(socket) {}

  ~Connect() {
    detach();
  }

  void detach() {
    Option<PromiseWaker> dropped[2];
    {
      Lock lock(socket->state->gate);
      dropped[0] = this->unlink();
    }
    if (!this->session) return;
    auto &state = *this->session.as_deref()->state;
    Lock  lock(state.gate);
    dropped[1] = state.connecting.detach(this);
  }

  Option<Result<Connection>> poll(const PromiseContext &cx) override {
    if (!started && !start(cx)) return none;
    if (this->status == xErrno_Cancelled) return cx.cancel();
    if (this->status) return Result<Connection>(err, error(this->status));
    auto &state = *this->session.as_deref()->state;
    if (!state.reach(cx)) return none;
    xErrno handshake;
    auto   attempt = [&](bool here) {
      if (here) state.snapshot();
      handshake = state.status == xErrno_Again && state.dead() ? xErrno_Cancelled : state.status;
      return handshake != xErrno_Again;
    };
    // The handshake runs by itself. A wake is all this needs from the loop.
    if (!settle(state, cx, attempt, [&](PromiseWaker waker, bool) {
          return state.park(state.connecting, this, std::move(waker), false);
        }))
      return none;
    detach();
    if (handshake == xErrno_Cancelled) return cx.cancel();
    if (handshake) return Result<Connection>(err, state.error_of(handshake));
    return Result<Connection>(ok, Connection(this->session.take()));
  }

  bool start(const PromiseContext &cx) {
    auto &state = *socket->state;
    if (!state.reach(cx)) return false;
    auto attempt = [&](bool here) {
      if (this->done) return true;
      if (!here && !state.dead()) return false;
      this->status = here ? state.dial(*this) : xErrno_Cancelled;
      return true;
    };
    started = settle(state, cx, attempt, [&](PromiseWaker waker, bool remote) {
      return state.park(state.dialing, *this, std::move(waker), remote);
    });
    return started;
  }

  Ref<Socket> socket;
  bool        started = false;
};

} // namespace _

/// One UDP socket. TLS configuration and ALPN are copied by bind.
///
/// client() and server() pin the socket, and every session and stream on it,
/// to the loop they are called on. That loop runs the protocol until the last
/// of these handles is gone. Handles, promises and incoming streams can then
/// be used and dropped on any thread. Raw xQuic handles stay on the loop.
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
    return m_socket ? m_socket->state->port : 0;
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
    if (!m_socket) XPP_THROW_AS(std::logic_error, "QUIC endpoint was moved");
    return xpp::_::make_stream<Result<Connection>, _::Incoming<Connection, _::Socket>>(
      m_socket, xQuicDirection_Bidi);
  }

  void close() const {
    if (m_socket) m_socket->state->close();
  }

private:
  explicit Endpoint(_::Ref<_::Socket> socket) : m_socket(std::move(socket)) {}

  static Result<Endpoint> bind(const char *host, uint16_t port, xQuicRole role,
                               const net::TlsConfig &tls, const Options &options) {
    xQuicEndpoint raw    = nullptr;
    auto          status = xQuicEndpointBind(host, port, role, tls.raw(), &options, &raw);
    if (status) return err(_::error(status));
    return ok(Endpoint(_::adopt<_::Socket>(raw, options)));
  }

  _::Ref<_::Socket> m_socket;
};

} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_ENDPOINT_H
