/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_PEER_WAIT_H
#define XPP_RTC_PEER_WAIT_H

#include <cstddef>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise/context.h>
#include <xpp/promise/node.h>
#include <xpp/rtc/inbox.h>
#include <xpp/rtc/peer_session.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>

namespace xpp {
namespace rtc {
namespace _ {

class PeerWait : public xpp::_::PromiseNode<Result<void>> {
public:
  PeerWait(const PeerLease &lease, WaitKind kind, Option<ChannelRef> channel, size_t size,
           Option<Message> message)
      : m_state(lease->state), m_channel(std::move(channel)), m_message(std::move(message)),
        m_wait(kind, m_channel.as_deref(), size) {
    // Closing observers cannot keep the resource whose release they observe.
    if (kind != WaitKind::PeerClosed && kind != WaitKind::ChannelClosed) m_lease = lease;
  }
  ~PeerWait() override {
    m_state->cancel(m_wait);
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    auto                 waker = cx.waker();
    Option<PromiseWaker> old;
    auto                &session = *m_state;
    sys::_::Lock         lock(session.gate);
    if (session.cancelled) return cx.cancel();
    if (!session.ended && !session.driver.here())
      return Result<void>(err, error(ErrorKind::WrongLoop));
    auto status = m_message ? session.send(m_wait, m_message.unwrap()) : session.readiness(m_wait);
    if (!status && status.unwrap_err().kind == ErrorKind::Again) {
      if (!session.watch(m_wait, std::move(waker), old))
        return Result<void>(err, error(ErrorKind::QueueFull, xErrno_Busy,
                                       session.stats.state.generation, Stage::Channel));
      return none;
    }
    session.unwatch(m_wait, old);
    lock.unlock();
    if (m_message) session.driver.drive();
    return status;
  }

private:
  Arc<PeerSession>   m_state;
  Option<PeerLease>  m_lease;
  Option<ChannelRef> m_channel;
  Option<Message>    m_message;
  Interest           m_wait;
};

inline Promise<Result<void>> wait_for(const PeerLease &lease, WaitKind kind,
                                      Option<ChannelRef> channel = none, size_t size = 0,
                                      Option<Message> message = none) {
  return xpp::_::make_pending<Result<void>, PeerWait>(&lease->state->driver.owner, lease, kind,
                                                      std::move(channel), size, std::move(message));
}

class StateSource final : public xpp::_::StreamSource<PeerState> {
public:
  explicit StateSource(PeerLease lease) : m_lease(std::move(lease)), m_wait(WaitKind::State) {}
  ~StateSource() override {
    detach();
  }
  void detach() noexcept override {
    m_lease->state->cancel(m_wait);
  }

  xpp::_::StreamStep<PeerState> poll_next(const PromiseContext &cx,
                                          xpp::_::StreamBudget &budget) override {
    if (!budget.allow(cx)) return none;
    auto                &session = *m_lease->state;
    auto                 waker   = cx.waker();
    Option<PromiseWaker> old;
    sys::_::Lock         lock(session.gate);
    if (session.cancelled || (!session.ended && !session.driver.here())) return cx.cancel();
    const auto &state = session.stats.state;
    if (state.version != m_wait.version) {
      session.unwatch(m_wait, old);
      m_wait.version  = state.version;
      PeerState value = state;
      lock.unlock();
      budget.consumed(cx);
      return Option<PeerState>(std::move(value));
    }
    if (session.ended) return Option<PeerState>(none);
    session.watch(m_wait, std::move(waker), old);
    return none;
  }

private:
  PeerLease m_lease;
  Interest  m_wait;
};

template <class T> class PeerSource final : public xpp::_::StreamSource<Result<T>> {
  using Item = Result<T>;
  using Step = xpp::_::StreamStep<Item>;

public:
  PeerSource(PeerLease lease, Inbox<T> &inbox, Option<ChannelRef> channel = none)
      : m_lease(std::move(lease)), m_inbox(inbox), m_channel(std::move(channel)) {}
  ~PeerSource() override {
    unregister(true);
  }
  void detach() noexcept override {
    unregister(false);
  }

  Step poll_next(const PromiseContext &cx, xpp::_::StreamBudget &budget) override {
    if (m_done) return Option<Item>(none);
    if (!budget.allow(cx)) return none;
    auto                &session = *m_lease->state;
    auto                 waker   = cx.waker();
    Option<PromiseWaker> old;
    sys::_::Lock         lock(session.gate);
    if (session.cancelled) return cx.cancel();
    if (!session.driver.here()) return fail(cx, budget, error(ErrorKind::WrongLoop));
    if (m_inbox.consumer && m_inbox.consumer != this)
      return fail(cx, budget, error(ErrorKind::Busy));
    m_inbox.consumer = this;
    old              = m_inbox.waker.take();
    auto *channel    = m_channel.as_deref();
    bool  ended      = session.ended || (channel && channel->terminal());
    bool  resume     = !ended && channel && m_inbox.items.empty() && session.read_message(channel);
    if (!m_inbox.items.empty()) {
      auto value = std::move(m_inbox.items.front());
      m_inbox.items.pop_front();
      lock.unlock();
      if (resume) session.driver.schedule();
      budget.consumed(cx);
      return Option<Item>(Item(ok, std::move(value)));
    }
    if (ended) {
      auto reason = channel ? channel->failure : session.stats.state.failure;
      if (reason && !m_inbox.error_delivered) {
        m_inbox.error_delivered = true;
        return fail(cx, budget, reason.unwrap());
      }
      return Option<Item>(none);
    }
    m_inbox.waker = std::move(waker);
    return none;
  }

private:
  Step fail(const PromiseContext &cx, xpp::_::StreamBudget &budget, Error reason) {
    m_done = true;
    budget.consumed(cx);
    return Option<Item>(Item(err, reason));
  }

  void unregister(bool release) noexcept {
    Option<PromiseWaker> old;
    sys::_::Lock         lock(m_lease->state->gate);
    if (m_inbox.consumer != this) return;
    old = m_inbox.waker.take();
    if (release) m_inbox.consumer = nullptr;
  }

  PeerLease          m_lease;
  Inbox<T>          &m_inbox;
  Option<ChannelRef> m_channel;
  bool               m_done = false;
};

} // namespace _
} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_PEER_WAIT_H
