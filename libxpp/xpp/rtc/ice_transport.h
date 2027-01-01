/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_ICE_TRANSPORT_H
#define XPP_RTC_ICE_TRANSPORT_H

#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise/context.h>
#include <xpp/promise/node.h>
#include <xpp/promise/waker.h>
#include <xpp/rtc/driver.h>
#include <xpp/rtc/inbox.h>
#include <xpp/rtc/types.h>
#include <xpp/scheduler.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/sync/wait_queue.h>
#include <xpp/sys/internal.h>

#include <x/base/error.h>
#include <x/rtc/ice.h>

namespace xpp {
namespace rtc {
namespace _ {

using IceWaiters = sync::_::WaitQueue<sync::_::Waiter>;

struct IceSession {
  explicit IceSession(const Limits &limits) : limits(limits) {}
  ~IceSession() {
    // Construction can fail before the driver accepts ownership.
    if (ice) xRtcIceDestroy(ice);
  }

  xErrno handle_event(uint64_t now, const xRtcIceInput *input) {
    return xRtcIceHandleEvent(ice, now, input);
  }
  xErrno add_relay(uint64_t now, const xRtcIceRelay *relay) {
    return xRtcIceAddRelay(ice, now, relay);
  }
  xErrno handle_read(uint64_t now, uint64_t generation, uint32_t endpoint,
                     const xRtcAddress *source, const uint8_t *data, size_t size) {
    auto rc = xRtcIceHandleRead(ice, now, generation, endpoint, source, data, size);
    if (rc == xErrno_Again) ++dropped;
    return rc;
  }
  xErrno poll_write(uint64_t now, xRtcIceWrite *out) {
    return xRtcIcePollWrite(ice, now, out);
  }
  xErrno handle_write_result(uint64_t now, uint64_t id, xErrno status) {
    return xRtcIceHandleWriteResult(ice, now, id, status);
  }
  xErrno poll_timeout(uint64_t *deadline) {
    return xRtcIcePollTimeout(ice, deadline);
  }
  xErrno handle_timeout(uint64_t now) {
    return xRtcIceHandleTimeout(ice, now);
  }

  xErrno pump() {
    xRtcIceEvent event;
    auto         rc = xRtcIcePollEvent(ice, &event);
    if (rc == xErrno_Again) return read_datagram();
    if (rc) return rc;
    switch (event.kind) {
    case xRtcIceEventKind_Gather:
      return driver.gather(event.generation);
    case xRtcIceEventKind_BindBirthday:
      return driver.bind_birthday(event.generation, event.endpoint, event.bind_count);
    case xRtcIceEventKind_Release:
      driver.release(event.generation, event.endpoint);
      break;
    case xRtcIceEventKind_Signal: {
      if (event.signal.kind == xRtcIceSignalKind_End) driver.gathered(event.generation);
      auto signal = from_native(event.signal);
      if (!signal) return xErrno_InvalidArg;
      if (signals.items.size() >= limits.max_signals) {
        failure = error(ErrorKind::QueueFull, xErrno_Busy, event.generation, Stage::Signaling);
        return xErrno_Busy;
      }
      signals.items.push_back(std::move(signal).unwrap());
      break;
    }
    case xRtcIceEventKind_State:
      if (event.state == xRtcIceState_Failed) {
        driver.gathered(event.generation);
        xRtcIceStats stats = {};
        xRtcIceGetStats(ice, &stats);
        // A failed restart can already have restored the old generation.
        if (stats.state != xRtcIceState_Failed || stats.generation != event.generation) break;
        auto cause = event.error ? event.error : xErrno_SysError;
        failure    = error(cause == xErrno_Timeout ? ErrorKind::Timeout : ErrorKind::Connect, cause,
                        event.generation, Stage::Ice);
        return cause;
      }
      break;
    }
    return xErrno_Ok;
  }

  xErrno read_datagram() {
    xRtcIceDatagram data;
    auto            rc = xRtcIcePollRead(ice, &data);
    if (rc) return rc;
    struct Release {
      xRtcIceDatagram &data;
      ~Release() {
        xRtcIceDatagramRelease(&data);
      }
    } release{data};
    if (datagrams.items.size() >= limits.queue_capacity ||
        datagrams.items.size() >= limits.max_incoming_messages ||
        data.size > limits.max_incoming_bytes - incoming_bytes) {
      ++dropped;
    } else {
      datagrams.items.push_back(Bytes::from(data.data, data.size));
      incoming_bytes += data.size;
    }
    return xErrno_Ok;
  }

  xErrno close(xErrno) {
    closing = true;
    // xRtcIceClose releases its generations. Preserve the final counters,
    // including the consent expiration that might have triggered shutdown.
    {
      sys::_::Lock lock(gate);
      snapshot();
    }
    return xRtcIceClose(ice);
  }

  void shutdown(xErrno status, bool loop_cancelled) {
    {
      sys::_::Lock lock(gate);
      snapshot();
      cancelled = loop_cancelled;
      if (status && !cancelled && !failure) failure = from_xerrno(status, stats.generation);
      stats.failure       = failure;
      stats.state         = failure ? IceState::Failed : IceState::Closed;
      stats.selected_path = none;
      stats.in_progress   = 0;
      stats.write_blocked = false;
      ended               = true;
    }
    xRtcIceDestroy(ice);
    ice = nullptr;
  }

  void snapshot() {
    stats.gather_errors     = driver.gather_errors();
    stats.dropped_datagrams = dropped;
    xRtcIceStats current    = {};
    if (!ice || xRtcIceGetStats(ice, &current)) return;
    if (current.state == xRtcIceState_Closed) {
      stats.state         = IceState::Closed;
      stats.selected_path = none;
      return;
    }
    update_ice_stats(stats, current);

    xRtcIcePath path;
    if (xRtcIceGetSelectedPath(ice, &path)) {
      stats.selected_path = none;
    } else if (!stats.selected_path || stats.selected_path.unwrap().generation != path.generation ||
               stats.selected_path.unwrap().endpoint != path.endpoint) {
      stats.selected_path = from_native(path).ok();
    }
#if X_TRACING
    driver.observe(stats);
#endif
  }

  static void wake_all(IceWaiters &queue, sys::_::Lock &lock) {
    while (auto *entry = queue.front()) {
      auto wake = queue.wake(*entry);
      lock.unlock();
      wake_waiter(std::move(wake));
      lock.lock();
    }
  }

  bool connected() const {
    return stats.selected_path && stats.selected_path.unwrap().generation == stats.generation;
  }

  void notify() {
    sys::_::Lock lock(gate);
    if (!ended) snapshot();
    auto signal = signals.ready(ended);
    auto packet = datagrams.ready(ended);
    if (ended || connected()) wake_all(connecting, lock);
    if (ended) wake_all(closed, lock);
    lock.unlock();
    wake_waiter(std::move(signal));
    wake_waiter(std::move(packet));
  }

  Result<void> check() const {
    if (!driver.here()) return err(error(ErrorKind::WrongLoop));
    if (closing || !ice) return err(error(ErrorKind::Closed));
    return ok;
  }

  Result<void> submitted(xErrno rc, Stage stage = Stage::Ice) {
    driver.drive();
    if (rc) return err(from_xerrno(rc, stats.generation, stage));
    if (failure) return err(failure.unwrap());
    return ok;
  }

  Driver<IceSession> driver;
  const Limits       limits;
  xRtcIceTransport   ice            = nullptr;
  bool               closing        = false;
  size_t             incoming_bytes = 0;
  size_t             dropped        = 0;
  Option<Error>      failure;

  // Only the loop pushes and pops items. A waiter or cursor can be dropped
  // on another thread. The gate protects registration, snapshots and teardown.
  sys::_::Mutex    gate;
  IceStats         stats;
  bool             ended     = false;
  bool             cancelled = false;
  Inbox<IceSignal> signals;
  Inbox<Bytes>     datagrams;
  IceWaiters       connecting;
  IceWaiters       closed;
};

using IceLease = Arc<Lease<IceSession>>;

class IceWait : public xpp::_::PromiseNode<Result<void>> {
public:
  IceWait(const IceLease &lease, bool close) : m_state(lease->state), m_close(close) {
    if (!close) m_lease = lease;
  }
  ~IceWait() override {
    Option<PromiseWaker> old;
    sys::_::Lock         lock(m_state->gate);
    old = queue().cancel(m_waiter);
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    auto                 waker = cx.waker();
    Option<PromiseWaker> old;
    sys::_::Lock         lock(m_state->gate);
    if (m_state->cancelled) return cx.cancel();
    if (m_state->ended) {
      if (m_state->stats.failure) return Result<void>(err, m_state->stats.failure.unwrap());
      if (m_close) return Result<void>(ok);
      return Result<void>(err, error(ErrorKind::Closed));
    }
    if (!m_state->driver.here()) return Result<void>(err, error(ErrorKind::WrongLoop));
    if (!m_close && m_state->connected()) return Result<void>(ok);
    old = queue().register_or_update(m_waiter, std::move(waker));
    return none;
  }

private:
  IceWaiters &queue() {
    return m_close ? m_state->closed : m_state->connecting;
  }

  Arc<IceSession>  m_state;
  bool             m_close;
  Option<IceLease> m_lease;
  sync::_::Waiter  m_waiter;
};

template <class T> class IceSource final : public xpp::_::StreamSource<Result<T>> {
  using Item = Result<T>;
  using Step = xpp::_::StreamStep<Item>;

public:
  IceSource(const IceLease &lease, Inbox<T> &inbox) : m_lease(lease), m_inbox(inbox) {}
  ~IceSource() override {
    unregister(true);
  }

  // Cancelling next() removes only its wake. The cursor still owns the
  // consumer slot, and a later poll can claim the untouched queue head.
  void detach() noexcept override {
    unregister(false);
  }

  Step poll_next(const PromiseContext &cx, xpp::_::StreamBudget &budget) override {
    if (m_done) return Option<Item>(none);
    if (!budget.allow(cx)) return none;
    auto                &state = *m_lease->state;
    auto                 waker = cx.waker();
    Option<PromiseWaker> old;
    sys::_::Lock         lock(state.gate);
    if (state.cancelled) return cx.cancel();
    if (!state.driver.here()) return fail(cx, budget, error(ErrorKind::WrongLoop));
    if (m_inbox.consumer && m_inbox.consumer != this)
      return fail(cx, budget, error(ErrorKind::Busy));
    m_inbox.consumer = this;
    old              = m_inbox.waker.take();
    if (!m_inbox.items.empty()) {
      auto item = std::move(m_inbox.items.front());
      m_inbox.items.pop_front();
      consume(state, item);
      budget.consumed(cx);
      return Option<Item>(Item(ok, std::move(item)));
    }
    if (state.ended) {
      if (!m_inbox.error_delivered && state.stats.failure) {
        m_inbox.error_delivered = true;
        return fail(cx, budget, state.stats.failure.unwrap());
      }
      return Option<Item>(none);
    }
    m_inbox.waker = std::move(waker);
    return none;
  }

private:
  static void consume(IceSession &, const IceSignal &) {}
  static void consume(IceSession &state, const Bytes &data) {
    state.incoming_bytes -= data.size();
  }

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

  IceLease  m_lease;
  Inbox<T> &m_inbox;
  bool      m_done = false;
};

} // namespace _

/// A shared, loop-bound native ICE session. Submit signals and datagrams and
/// poll streams on the building loop. Handles, streams and connected() waits
/// keep the session alive. The last owner schedules cleanup on that loop.
class IceTransport {
public:
  class Builder;
  static Builder builder();

  /// Start gathering immediately. Calling this on a selected path restarts
  /// ICE while the previous generation can still carry datagrams.
  Result<void> gather(IceRole role) const {
    auto  keep    = m_lease;
    auto &state   = *keep->state;
    auto  checked = state.check();
    if (!checked) return checked;
    if (role != IceRole::Controlling && role != IceRole::Controlled)
      return err(error(ErrorKind::InvalidArgument));
    uint8_t seed[XRTC_ICE_SEED_SIZE];
    auto    rc = state.driver.random(seed, sizeof(seed));
    if (rc) return err(from_xerrno(rc));
    return state.submitted(
      xRtcIceStart(state.ice, state.driver.now(), static_cast<xRtcIceRole>(role), seed));
  }

  /// One active cursor per source. End marks a generation boundary.
  Stream<Result<IceSignal>> local_signals() const {
    return xpp::_::make_stream<Result<IceSignal>, _::IceSource<IceSignal>>(m_lease,
                                                                           m_lease->state->signals);
  }

  Result<void> apply_remote_signal(const IceSignal &signal) const {
    auto  keep    = m_lease;
    auto &state   = *keep->state;
    auto  checked = state.check();
    if (!checked) return checked;
    auto native = to_native(signal);
    if (!native) return err(native.unwrap_err());
    return state.submitted(
      xRtcIceApplyRemoteSignal(state.ice, state.driver.now(), &native.unwrap()), Stage::Signaling);
  }

  /// Wait from the first poll for the current generation's nominated path. Dropping a
  /// pending wait leaves the negotiation and other waiters running.
  Promise<Result<void>> connected() const {
    return xpp::_::make_pending<Result<void>, _::IceWait>(&m_lease->state->driver.owner, m_lease,
                                                          false);
  }

  /// A successful call admits a complete datagram locally. Retry Again
  /// with the original Bytes. Empty payloads are valid.
  Result<void> try_send_datagram(Bytes bytes) const {
    auto  keep    = m_lease;
    auto &state   = *keep->state;
    auto  checked = state.check();
    if (!checked) return checked;
    if (bytes.size() > state.limits.max_datagram_size ||
        (state.stats.selected_path &&
         bytes.size() > state.stats.selected_path.unwrap().max_datagram_size))
      return err(error(ErrorKind::TooLarge, xErrno_InvalidArg));
    if (!state.stats.generation) return err(from_xerrno(xErrno_Again));
    return state.submitted(
      xRtcIceHandleWrite(state.ice, state.driver.now(), bytes.data(), bytes.size()));
  }

  Stream<Result<Bytes>> datagrams() const {
    return xpp::_::make_stream<Result<Bytes>, _::IceSource<Bytes>>(m_lease,
                                                                   m_lease->state->datagrams);
  }

  size_t max_datagram_size() const {
    auto        &state = *m_lease->state;
    sys::_::Lock lock(state.gate);
    XPP_IF_SOME(path, state.stats.selected_path) {
      return path->max_datagram_size;
    }
    return 0;
  }

  IceStats stats() const {
    auto        &state = *m_lease->state;
    sys::_::Lock lock(state.gate);
    return state.stats;
  }

  /// Idempotent across all copies. A foreign thread posts to the owner.
  void close() const {
    m_lease->state->driver.close();
  }

  /// Observe termination without extending the lifetime of the session.
  Promise<Result<void>> closed() const {
    return xpp::_::make_pending<Result<void>, _::IceWait>(&m_lease->state->driver.owner, m_lease,
                                                          true);
  }

private:
  explicit IceTransport(_::IceLease lease) : m_lease(std::move(lease)) {}
  _::IceLease m_lease;
};

class IceTransport::Builder {
public:
  Builder &ice(IceOptions options) {
    m_options = std::move(options);
    return *this;
  }
  Builder &limits(const Limits &limits) {
    m_limits = limits;
    return *this;
  }

  Result<IceTransport> build() const {
    if (!xpp::_::LoopState::available()) return err(error(ErrorKind::WrongLoop));
    auto config = to_native(m_options, m_limits);
    if (!config) return err(config.unwrap_err());
    auto session = Arc<_::IceSession>::try_make(m_limits);
    if (!session) return err(error(ErrorKind::NoMemory));
    auto &state = session.unwrap();
    auto  rc    = xRtcIceCreate(&config.unwrap(), &state->ice);
    auto  ports = to_native(m_options.ports);
    if (!rc) rc = xRtcIceSetPortStrategy(state->ice, &ports);
    if (!rc && m_options.ports.birthday)
      rc = xRtcIceSetBirthdayLimit(state->ice, m_options.ports.birthday);
    if (rc) return err(from_xerrno(rc));
    auto lease = _::IceLease::try_make(state);
    if (!lease) return err(error(ErrorKind::NoMemory));
    auto attached = state->driver.attach(state, m_options);
    if (!attached) return err(attached.unwrap_err());
    return ok(IceTransport(std::move(lease).unwrap()));
  }

private:
  IceOptions m_options;
  Limits     m_limits;
};

inline IceTransport::Builder IceTransport::builder() {
  return Builder{};
}

} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_ICE_TRANSPORT_H
