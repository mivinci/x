/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_CONNECTION_H
#define XPP_QUIC_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/promise/core.h>
#include <xpp/promise/node.h>
#include <xpp/promise/waker.h>
#include <xpp/quic/owner.h>
#include <xpp/quic/session.h>
#include <xpp/quic/stream.h>
#include <xpp/result.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>

#include <x/base/error.h>
#include <x/quic/quic.h>

namespace xpp {
namespace quic {
namespace _ {

// Native QUIC streams already retain their connection. A layered protocol
// can attach a lease here, once the item has left the owner's queues.
template <class Owner, class Item> void claim(const Ref<Owner> &, Item &) {}

// A dropped next() leaves its item for the following one, even when the
// loop had already accepted it.
template <class T, class Owner, class Input>
struct Incoming final : xpp::_::StreamSource<Result<T>> {
  Incoming(Ref<Owner> owner, Input input) : owner(std::move(owner)), input(input) {}
  ~Incoming() {
    detach();
  }

  void detach() noexcept override {
    Option<PromiseWaker> dropped;
    Lock                 lock(owner->state->gate);
    dropped = input.queue(*owner->state).detach(this);
  }

  xpp::_::StreamStep<Result<T>> poll_next(const PromiseContext &cx,
                                          xpp::_::StreamBudget &budget) override {
    if (done) return Option<Result<T>>(none);
    auto &state  = *owner->state;
    auto &intake = input.queue(state);
    {
      Lock lock(state.gate);
      intake.check(this);
    }
    if (!budget.allow(cx) || !state.reach(cx)) return none;
    using Item = typename std::remove_reference<decltype(intake)>::type::Entry;
    Option<Item> item;
    xErrno       status  = xErrno_Again;
    auto         attempt = [&](bool here) {
      intake.check(this);
      if (state.dead())
        status = xErrno_Cancelled;
      else
        status = here ? intake.accept(state, input, item) : intake.take(item);
      return status != xErrno_Again;
    };
    if (!settle(state, cx, attempt, [&](PromiseWaker waker, bool remote) {
          return state.park(intake, this, std::move(waker), remote);
        }))
      return none;
    detach();
    if (!status) {
      auto value = std::move(item).unwrap();
      claim(owner, value);
      budget.consumed(cx);
      return Option<Result<T>>(Result<T>(ok, T(std::move(value))));
    }
    done     = true;
    auto why = state.terminal(cx, status);
    if (cx.failed()) return none;
    if (!why) return Option<Result<T>>(none);
    budget.consumed(cx);
    return Option<Result<T>>(Result<T>(err, why.unwrap()));
  }

  Ref<Owner> owner;
  Input      input;
  bool       done = false;
};

template <class T, class Owner> struct Open final : xpp::_::PromiseNode<Result<T>>, OpenRequest {
  Open(const Ref<Owner> &session, xQuicDirection direction)
      : OpenRequest(direction), session(session) {}

  ~Open() {
    Option<PromiseWaker> dropped;
    auto                &state = *session->state;
    Lock                 lock(state.gate);
    dropped = this->unlink();
    if (this->stream) state.cancel_open(lock, this->direction, this->stream);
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
    if (this->status == xErrno_Cancelled) return cx.cancel();
    if (this->status) return Result<T>(err, state.error_of(this->status));
    auto stream = opened.take();
    claim(session, stream);
    return Result<T>(ok, T(std::move(stream)));
  }

  Ref<Owner> session;
};

template <class State> class SessionHandle {
public:
  /// The first poll requests stream credit. Dropping an open cancels it.
  /// Only a reservation still invisible to the peer can be reused.
  Promise<Result<BiStream>> open_bi() const {
    return open<BiStream>(xQuicDirection_Bidi);
  }
  Promise<Result<SendStream>> open_uni() const {
    return open<SendStream>(xQuicDirection_Uni);
  }

  /// Each direction has one pending reader. Dropping a next() releases it
  /// and preserves any stream the loop has already accepted.
  Stream<Result<BiStream>> incoming_bi() const {
    return incoming<BiStream>(xQuicDirection_Bidi);
  }
  Stream<Result<RecvStream>> incoming_uni() const {
    return incoming<RecvStream>(xQuicDirection_Uni);
  }

  Error error() const noexcept {
    return m_session ? m_session->state->error_of(xErrno_Ok) : _::error(xErrno_InvalidState);
  }

protected:
  explicit SessionHandle(Ref<State> session) : m_session(std::move(session)) {}
  SessionHandle(SessionHandle &&) noexcept            = default;
  SessionHandle &operator=(SessionHandle &&) noexcept = default;

  Ref<State> m_session;

private:
  template <class T> Promise<Result<T>> open(xQuicDirection dir) const {
    if (!m_session) return xpp::resolve(Result<T>(err, _::error(xErrno_InvalidState)));
    return io::_::operation<Result<T>, Open<T, State>>(m_session, dir);
  }

  template <class T> Stream<Result<T>> incoming(xQuicDirection dir) const {
    if (!m_session) XPP_THROW_AS(std::logic_error, "QUIC connection was moved");
    return xpp::_::make_stream<Result<T>, Incoming<T, State>>(m_session, dir);
  }
};

struct Connect;

} // namespace _

/// A move-only authenticated session. Streams retain the shared UDP socket.
/// Like its streams it can move between workers with the task that owns it.
class Connection : public _::SessionHandle<_::Session> {
public:
  Connection(Connection &&) noexcept            = default;
  Connection &operator=(Connection &&) noexcept = default;
  Connection(const Connection &)                = delete;
  Connection &operator=(const Connection &)     = delete;

  /// The returned ALPN pointer is valid for the lifetime of this session.
  const char *alpn() const noexcept {
    return m_session && m_session->state->alpn[0] ? m_session->state->alpn : nullptr;
  }
  size_t buffered() const noexcept {
    return m_session ? m_session->state->buffered() : 0;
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
  template <class T, class Owner, class Input> friend struct _::Incoming;

  explicit Connection(_::Ref<_::Session> session) : SessionHandle(std::move(session)) {}
};

} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_CONNECTION_H
