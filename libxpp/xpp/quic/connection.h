/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_QUIC_CONNECTION_H
#define XPP_QUIC_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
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
    auto why = state.terminal(cx, status);
    if (cx.failed()) return none;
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
    if (this->status == xErrno_Cancelled) return cx.cancel();
    if (this->status) return Result<T>(err, state.error_of(this->status));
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
    if (!m_session) XPP_THROW_AS(std::logic_error, "QUIC connection was moved");
    return xpp::_::make_stream<Result<T>, _::Incoming<T, _::Session>>(m_session, dir);
  }

  _::Ref<_::Session> m_session;
};

} // namespace quic
} // namespace xpp

#endif // XPP_QUIC_CONNECTION_H
