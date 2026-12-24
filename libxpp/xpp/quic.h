/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_H
#define XPP_QUIC_H

#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/utils.h>
#include <xpp/net/addr.h>
#include <xpp/net/tls.h>
#include <xpp/quic/owner.h>
#include <xpp/quic/stream.h>
#include <xpp/stream.h>
#include <xpp/vec.h>

#include <x/base/list.h>
#include <x/quic/quic.h>

namespace xpp {
namespace quic {

using Options = xQuicOptions;

class Connection;

namespace _ {

// Items the loop has accepted for a remote next(). Accepting removes an item
// from C, so it waits here if that next() is cancelled. Holds at most one.
template <class Item> struct Intake : WaitSlot {
  using Entry = Item;

  // Again if there is neither an item nor a terminal status.
  xErrno take(Option<Ref<Item>> &out) {
    if (ready) {
      out = ready.take();
      return xErrno_Ok;
    }
    auto result = status;
    status      = xErrno_Again;
    return result;
  }

  // The owner knows what its items share.
  template <class Owner> xErrno accept(Owner &owner, xQuicDirection dir, Option<Ref<Item>> &out) {
    if (ready) return take(out);
    typename Item::Handle raw    = nullptr;
    auto                  result = owner.next(dir, &raw);
    if (!result) out = owner.wrap(raw);
    return result;
  }

  template <class Owner>
  Option<PromiseWaker> advance(Owner &owner, xQuicDirection dir, unsigned events) {
    if (!active) return none;
    if (!remote || owner.dead()) {
      if (!(events & (xQuicEvent_Readable | xQuicEvent_Closed))) return none;
      return waker.take();
    }
    if (!ready && status == xErrno_Again) {
      try {
        status = accept(owner, dir, ready);
      } catch (...) {
        status = xErrno_NoMemory;
      }
      if (status == xErrno_Again) return none;
      if (!status) status = xErrno_Again;
    }
    return waker.take();
  }

  Option<Ref<Item>> ready;
  xErrno            status = xErrno_Again;
};

struct OpenRequest : Request {
  explicit OpenRequest(xQuicDirection direction) : direction(direction) {}

  xQuicDirection           direction;
  Option<Ref<StreamState>> stream;
};

struct Session final : Resident<Session, xQuicConn> {
  explicit Session(size_t staging_limit) : staging(Arc<Staging>::make(staging_limit)) {
    xListInit(&opening);
  }

  static void observe(xQuicConn conn, xQuicNotifyFunc fn, void *arg) {
    xQuicConnSetNotify(conn, fn, arg);
  }
  static void destroy(xQuicConn conn) {
    xQuicConnDestroy(conn);
  }

  void opened() {
    snapshot();
  }
  bool finished() const {
    auto status = xQuicConnStatus(handle);
    return status && status != xErrno_Again;
  }

  // Release unclaimed streams on the loop which owns them.
  void abandon() {
    Option<Ref<StreamState>> unclaimed[4];
    Lock                     lock(gate);
    for (int dir = 0; dir < 2; ++dir) {
      unclaimed[dir]     = std::move(spare[dir]);
      unclaimed[dir + 2] = std::move(incoming[dir].ready);
    }
    lock.unlock();
    for (auto &stream : unclaimed) {
      while (stream)
        stream = std::move(stream.as_deref()->state->spare);
    }
  }

  // Everything below needs the gate, except where noted.

  // Publish the state other threads see. Closed is always followed by a
  // notification, so a snapshot can lag behind C but never misses an end.
  void snapshot() {
    if (status && status != xErrno_Again) return;
    if (!alpn[0]) {
      auto *name = xQuicConnAlpn(handle);
      if (name) std::strncpy(alpn, name, sizeof(alpn) - 1);
    }
    auto current = xQuicConnStatus(handle);
    if (current == xErrno_InvalidContext) return;
    if (current && current != xErrno_Again) reason = xQuicConnError(handle);
    status = current;
  }

  void commands(Lock &) {
    if (!closing) return;
    closing = false;
    Binding binding(loop);
    xQuicConnClose(handle, close_code, close_reason);
  }

  void serve(Lock &lock, unsigned events) {
    if (!dead()) commands(lock);
    if (!events || (events & (xQuicEvent_Connected | xQuicEvent_Closed))) snapshot();
    Option<PromiseWaker> woken[3];
    if (events & (xQuicEvent_Connected | xQuicEvent_Closed)) woken[0] = connecting.waker.take();
    for (auto dir : {xQuicDirection_Bidi, xQuicDirection_Uni})
      woken[dir + 1] = incoming[dir].advance(*this, dir, events);
    xList settled;
    xListInit(&settled);
    advance_opening(settled, events);
    lock.unlock();
    for (auto &waker : woken)
      notify(waker.take());
    lock.lock();
    wake_all(lock, settled);
  }

  void advance_opening(xList &settled, unsigned events) {
    bool   blocked[2] = {};
    xList *item, *next;
    xListForEachSafe(item, next, &opening) {
      auto &request = *static_cast<OpenRequest *>(static_cast<Request *>(item));
      auto  dir     = request.direction;
      if (request.remote && !dead()) {
        if (blocked[dir]) continue;
        try {
          request.status = open(dir, request.stream);
        } catch (...) {
          request.status = xErrno_NoMemory;
        }
        if (request.status == xErrno_Again) {
          blocked[dir] = true;
          continue;
        }
        request.done = true;
      } else if (!(events & (xQuicEvent_Writable | xQuicEvent_Closed)) && !spare[dir]) {
        continue;
      }
      xListDel(item);
      xListAddTail(&settled, item);
    }
  }

  Ref<StreamState> wrap(xQuicStream raw) {
    return adopt<StreamState>(raw, staging);
  }

  xErrno next(xQuicDirection dir, xQuicStream *out) {
    return xQuicConnAccept(handle, dir, out);
  }

  xErrno open(xQuicDirection dir, Option<Ref<StreamState>> &out) {
    auto current = xQuicConnStatus(handle);
    if (current) return current;
    if (spare[dir]) {
      out        = spare[dir].take();
      spare[dir] = std::move(out.as_deref()->state->spare);
      return xErrno_Ok;
    }
    xQuicStream raw = nullptr;
    current         = xQuicConnOpen(handle, dir, &raw);
    if (!current) out = wrap(raw);
    return current;
  }

  // An open stream already used the peer's credit. Keep it for the next
  // open() instead of showing the peer an empty stream.
  void recycle(xQuicDirection dir, Option<Ref<StreamState>> &stream) {
    if (dead()) return;
    stream.as_deref()->state->spare = std::move(spare[dir]);
    spare[dir]                      = stream.take();
    if (!xListEmpty(&opening)) post();
  }

  // The rest takes the gate itself.

  Error error_of(xErrno fallback) {
    Lock lock(gate);
    auto detail = handle && owner->is_owner() ? xQuicConnError(handle) : reason;
    if (detail.status) return detail;
    if (fallback) return error(fallback);
    return dead() ? error(xErrno_Cancelled) : detail;
  }

  Error failure(xErrno result) {
    if (result == xErrno_Cancelled) throw TaskCancelled();
    return error_of(result);
  }

  Option<Error> terminal(xErrno result) {
    auto why = failure(result);
    if (why.kind == xQuicError_Application && !why.code) return none;
    return why;
  }

  size_t buffered() {
    Lock lock(gate);
    return handle ? xQuicConnBuffered(handle) : 0;
  }

  xErrno close(uint64_t code, const char *text) {
    Lock lock(gate);
    if (!handle) return xErrno_Cancelled;
    if (owner->is_owner()) {
      commands(lock);
      return xQuicConnClose(handle, code, text);
    }
    if (code > kMaxCode) return xErrno_InvalidArg;
    if (closed || (status && status != xErrno_Again)) return xErrno_Ok;
    if (dead()) return xErrno_Cancelled;
    size_t len = text ? std::strlen(text) : 0;
    if (len >= sizeof(close_reason)) return xErrno_InvalidArg;
    if (len) std::memcpy(close_reason, text, len);
    close_code = code;
    closing = closed = true;
    post();
    return xErrno_Ok;
  }

  const Arc<Staging>       staging;
  WaitSlot                 connecting;
  Intake<StreamState>      incoming[2];
  xList                    opening;
  Option<Ref<StreamState>> spare[2];
  xErrno                   status    = xErrno_Again;
  char                     alpn[256] = {}; // Fixed once connected.

private:
  Error    reason            = {};
  bool     closing           = false;
  bool     closed            = false;
  uint64_t close_code        = 0;
  char     close_reason[256] = {};
};

struct DialRequest : Request {
  DialRequest(const char *host, uint16_t port, const char *name)
      : host(xpp::_::copy_c_string(host)), port(port), name(xpp::_::copy_c_string(name)) {}

  Vec<char>            host;
  uint16_t             port;
  Vec<char>            name;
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
        try {
          request.status = dial(request);
        } catch (...) {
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
    auto      result = xQuicEndpointConnect(handle, request.host.data(), request.port,
                                       request.name.empty() ? nullptr : request.name.data(), &raw);
    if (!result) request.session = wrap(raw);
    return result;
  }

  Option<Error> terminal(xErrno result) {
    {
      Lock lock(gate);
      if (closed) return none;
    }
    if (result == xErrno_Cancelled) throw TaskCancelled();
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

// A dropped next() leaves its item for the following one, even when the
// loop had already accepted it.
template <class T, class Owner> struct Incoming final : xpp::_::StreamSource<Result<T>> {
  Incoming(Ref<Owner> owner, xQuicDirection direction)
      : owner(std::move(owner)), direction(direction) {}
  ~Incoming() {
    detach();
  }

  void detach() noexcept override {
    Option<PromiseWaker> dropped;
    Lock                 lock(owner->state->gate);
    dropped = owner->state->incoming[direction].detach(this);
  }

  xpp::_::StreamStep<Result<T>> poll_next(const PromiseContext &cx,
                                          xpp::_::StreamBudget &budget) override {
    if (done) return Option<Result<T>>(none);
    auto &state  = *owner->state;
    auto &intake = state.incoming[direction];
    {
      Lock lock(state.gate);
      intake.check(this);
    }
    if (!budget.allow(cx) || !state.reach(cx)) return none;
    using Item = typename std::remove_reference<decltype(intake)>::type::Entry;
    Option<Ref<Item>> item;
    xErrno            status  = xErrno_Again;
    auto              attempt = [&](bool here) {
      intake.check(this);
      if (state.dead())
        status = xErrno_Cancelled;
      else
        status = here ? intake.accept(state, direction, item) : intake.take(item);
      return status != xErrno_Again;
    };
    if (!settle(state, cx, attempt, [&](PromiseWaker waker, bool remote) {
          return state.park(intake, this, std::move(waker), remote);
        }))
      return none;
    detach();
    if (!status) {
      budget.consumed(cx);
      return Option<Result<T>>(Result<T>(ok, T(item.take())));
    }
    done     = true;
    auto why = state.terminal(status);
    if (!why) return Option<Result<T>>(none);
    budget.consumed(cx);
    return Option<Result<T>>(Result<T>(err, why.unwrap()));
  }

  Ref<Owner>     owner;
  xQuicDirection direction;
  bool           done = false;
};

template <class T> struct Open final : xpp::_::PromiseNode<Result<T>>, OpenRequest {
  Open(const Ref<Session> &session, xQuicDirection direction)
      : OpenRequest(direction), session(session) {}

  ~Open() {
    Option<PromiseWaker> dropped;
    auto                &state = *session->state;
    Lock                 lock(state.gate);
    dropped = this->unlink();
    if (this->stream) state.recycle(this->direction, this->stream);
  }

  Option<Result<T>> poll(const PromiseContext &cx) override {
    auto &state = *session->state;
    if (!state.reach(cx)) return none;
    auto attempt = [&](bool here) {
      if (this->done) return true;
      if (state.dead())
        this->status = xErrno_Cancelled;
      else if (!here)
        return false;
      else
        this->status = state.open(this->direction, this->stream);
      return this->status != xErrno_Again;
    };
    if (!settle(state, cx, attempt, [&](PromiseWaker waker, bool remote) {
          return state.park(state.opening, *this, std::move(waker), remote);
        }))
      return none;
    Option<PromiseWaker>     dropped;
    Option<Ref<StreamState>> opened;
    {
      Lock lock(state.gate);
      dropped = this->unlink();
      opened  = std::move(this->stream);
    }
    if (this->status) return Result<T>(err, state.failure(this->status));
    return Result<T>(ok, T(opened.take()));
  }

  Ref<Session> session;
};

struct Connect;

} // namespace _

/// A move-only authenticated session. Streams retain the shared UDP socket.
/// Like its streams it can move between workers with the task that owns it.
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
    return m_session && m_session->state->alpn[0] ? m_session->state->alpn : nullptr;
  }
  size_t buffered() const noexcept {
    return m_session ? m_session->state->buffered() : 0;
  }
  Error error() const noexcept {
    return m_session ? m_session->state->error_of(xErrno_Ok) : _::error(xErrno_InvalidState);
  }
  /// On another loop's thread this queues the close and returns at once.
  Result<void> close(uint64_t code = 0, const char *reason = nullptr) const {
    if (!m_session) return err(_::error(xErrno_InvalidState));
    auto status = m_session->state->close(code, reason);
    if (status) return err(_::error(status));
    return ok;
  }

private:
  friend struct _::Connect;
  template <class T, class Owner> friend struct _::Incoming;

  explicit Connection(_::Ref<_::Session> session) : m_session(std::move(session)) {}

  template <class T> Promise<Result<T>> open(xQuicDirection dir) const {
    if (!m_session) return xpp::resolve(Result<T>(err, _::error(xErrno_InvalidState)));
    return io::_::operation<Result<T>, _::Open<T>>(m_session, dir);
  }

  template <class T> Stream<Result<T>> incoming(xQuicDirection dir) const {
    if (!m_session) throw std::logic_error("QUIC connection was moved");
    return xpp::_::make_stream<Result<T>, _::Incoming<T, _::Session>>(m_session, dir);
  }

  _::Ref<_::Session> m_session;
};

namespace _ {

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
    if (this->status) {
      if (this->status == xErrno_Cancelled) throw TaskCancelled();
      return Result<Connection>(err, error(this->status));
    }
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
    if (handshake) return Result<Connection>(err, state.failure(handshake));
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
    if (!m_socket) throw std::logic_error("QUIC endpoint was moved");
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

#endif // XPP_QUIC_H
