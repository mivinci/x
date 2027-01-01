/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_PEER_SESSION_H
#define XPP_RTC_PEER_SESSION_H

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/hash_map.h>
#include <xpp/option.h>
#include <xpp/promise/waker.h>
#include <xpp/rtc/driver.h>
#include <xpp/rtc/inbox.h>
#include <xpp/rtc/message.h>
#include <xpp/rtc/signal.h>
#include <xpp/rtc/types.h>
#include <xpp/sys/internal.h>
#include <xpp/vec.h>

#include <x/rtc/peer_connection.h>

namespace xpp {
namespace rtc {
namespace _ {

struct Interest;

struct Channel {
  Channel(ChannelId id, String label, ChannelOptions options)
      : id(id), label(std::move(label)), options(std::move(options)) {}

  bool terminal() const {
    return state == ChannelState::Closed || state == ChannelState::Failed;
  }

  void finish(const Option<Error> &reason) {
    if (terminal()) return;
    failure  = reason;
    state    = failure ? ChannelState::Failed : ChannelState::Closed;
    buffered = 0;
  }

  const ChannelId        id;
  const String           label;
  const ChannelOptions   options;
  Option<StreamId>       stream;
  ChannelState           state = ChannelState::Connecting;
  Option<Error>          failure;
  size_t                 buffered = 0;
  std::atomic<bool>      close_requested{false};
  std::deque<Interest *> senders;
  Inbox<Message>         messages;
};

using ChannelRef = Arc<Channel>;
enum class WaitKind {
  Connected,
  PeerClosed,
  Opened,
  ChannelClosed,
  Writable,
  Send,
  State
};

// A pending send retains its FIFO position even after being woken. Only the
// next successful poll or cancellation can hand that position to its successor.
struct Interest {
  Interest(WaitKind kind, Channel *channel = nullptr, size_t size = 0)
      : kind(kind), channel(channel), size(size) {}
  WaitKind             kind;
  Channel             *channel;
  size_t               size;
  uint64_t             version = 0;
  bool                 linked  = false;
  Option<PromiseWaker> waker;
};

struct PeerSession {
  explicit PeerSession(const Limits &limits) : limits(limits) {}
  ~PeerSession() {
    xRtcPeerDestroy(pc);
  }

  xErrno handle_event(uint64_t now, const xRtcIceInput *input) {
    return xRtcPeerHandleEvent(pc, now, input);
  }
  xErrno add_relay(uint64_t now, const xRtcIceRelay *relay) {
    return xRtcPeerAddRelay(pc, now, relay);
  }
  xErrno handle_read(uint64_t now, uint64_t generation, uint32_t endpoint,
                     const xRtcAddress *source, const uint8_t *data, size_t size) {
    auto rc = xRtcPeerHandleRead(pc, now, generation, endpoint, source, data, size);
    if (rc == xErrno_InvalidState) {
      // A close_notify earlier in this batch already retired the path.
      xRtcPeerState state;
      if (!xRtcPeerGetState(pc, &state) && state.connection == xRtcConnectionState_Closed)
        return xErrno_NotFound;
    }
    return rc;
  }
  xErrno poll_write(uint64_t now, xRtcIceWrite *out) {
    return xRtcPeerPollWrite(pc, now, out);
  }
  xErrno handle_write_result(uint64_t now, uint64_t id, xErrno status) {
    return xRtcPeerHandleWriteResult(pc, now, id, status);
  }
  xErrno poll_timeout(uint64_t *deadline) {
    return xRtcPeerPollTimeout(pc, deadline);
  }
  xErrno handle_timeout(uint64_t now) {
    return xRtcPeerHandleTimeout(pc, now);
  }

  Result<void> check() const {
    if (!driver.here()) return err(error(ErrorKind::WrongLoop));
    if (closing || !pc) return err(error(ErrorKind::Closed));
    return ok;
  }

  Result<void> submitted(xErrno rc) {
    driver.drive();
    if (rc == xErrno_AlreadyExists)
      return err(error(ErrorKind::OfferCollision, rc, stats.state.generation, Stage::Signaling));
    if (failure) return err(failure.unwrap());
    if (rc) return err(from_xerrno(rc, stats.state.generation, Stage::Signaling));
    return ok;
  }

  Result<ChannelRef> register_channel(ChannelId id, String label, ChannelOptions options) {
    auto channel = ChannelRef::try_make(id, std::move(label), std::move(options));
    if (!channel || !channels.try_insert(id, channel.unwrap()))
      return err(
        error(ErrorKind::NoMemory, xErrno_NoMemory, stats.state.generation, Stage::Channel));
    return ok(std::move(channel).unwrap());
  }

  xErrno incoming_channel(const xRtcPeerEvent &event) {
    if (incoming.items.size() >= limits.max_channels) {
      if (!failure)
        failure = error(ErrorKind::QueueFull, xErrno_Busy, event.generation, Stage::Channel);
      return xErrno_Busy;
    }
    const auto &info     = event.channel;
    auto        label    = read_text(info.options.label);
    auto        protocol = read_text(info.options.protocol);
    if (!label || !protocol) return xErrno_InvalidArg;
    ChannelOptions options;
    options.protocol = std::move(protocol).unwrap();
    options.ordered  = !info.options.unordered;
    if (info.options.reliability == xRtcReliability_MaxRetransmits)
      options.reliability = Reliability::max_retransmits(info.options.reliability_value);
    if (info.options.reliability == xRtcReliability_MaxLifetimeMs)
      options.reliability = Reliability::max_lifetime_ms(info.options.reliability_value);
    auto channel =
      register_channel(event.channel_id, std::move(label).unwrap(), std::move(options));
    if (!channel) return channel.unwrap_err().cause;
    if (info.has_stream) channel.unwrap()->stream = info.stream;
    channel.unwrap()->state = ChannelState::Open;
    incoming.items.push_back(std::move(channel).unwrap());
    return xErrno_Ok;
  }

  xErrno pump() {
    if (close_pending.exchange(false)) {
      for (const auto &entry : channels) {
        const auto &channel = entry.second;
        if (!channel->close_requested.load()) continue;
        auto rc = xRtcPeerCloseChannel(pc, channel->id);
        if (rc && rc != xErrno_NotFound) return rc;
      }
    }
    struct Event {
      xRtcPeerEvent value = {};
      ~Event() {
        xRtcPeerEventRelease(&value);
      }
    } event;
    auto &native = event.value;
    auto  rc     = xRtcPeerPollEvent(pc, &native);
    if (rc) return rc;
    switch (native.kind) {
    case xRtcPeerEventKind_Gather:
      return driver.gather(native.generation);
    case xRtcPeerEventKind_BindBirthday:
      return driver.bind_birthday(native.generation, native.endpoint, native.bind_count);
    case xRtcPeerEventKind_Release:
      driver.release(native.generation, native.endpoint);
      break;
    case xRtcPeerEventKind_Signal: {
      if (signals.items.size() >= limits.max_signals) {
        failure = error(ErrorKind::QueueFull, xErrno_Busy, native.generation, Stage::Signaling);
        return xErrno_Busy;
      }
      auto signal = from_native(native.signal);
      if (!signal) return xErrno_InvalidArg;
      if (signal->kind() == Signal::Kind::Offer) {
        last_offer            = signal->negotiation();
        last_offer_generation = native.generation;
      }
      if (signal->kind() == Signal::Kind::EndOfCandidates) driver.gathered(native.generation);
      signals.items.push_back(std::move(signal).unwrap());
      break;
    }
    case xRtcPeerEventKind_State: {
      xRtcPeerState state;
      rc = xRtcPeerGetState(pc, &state);
      if (rc) return rc;
      if (state.gathering_done) driver.gathered(state.generation);
      if (state.connection == xRtcConnectionState_Failed) return state.error;
      if (state.connection == xRtcConnectionState_Closed && !closing) {
        closing = true;
        driver.close();
      }
      break;
    }
    case xRtcPeerEventKind_IncomingChannel:
      return incoming_channel(native);
#if X_TRACING
    case xRtcPeerEventKind_ChannelOpen:
      driver.record(xTraceKind_RtcChannelOpen, native.channel_id);
      break;
#endif
    case xRtcPeerEventKind_ChannelClosed:
      channel_closed(native);
      break;
    case xRtcPeerEventKind_ChannelUpdate:
      channel_update(native);
      break;
    case xRtcPeerEventKind_RestartFailed: {
      sys::_::Lock lock(gate);
      stats.last_restart_error = from_xerrno(native.error, native.generation, Stage::Ice);
      break;
    }
    }
    return xErrno_Ok;
  }

  xErrno close(xErrno status) {
    closing = true;
    // A batch may contain a completed reset followed by an association
    // abort. Commit earlier results before forcing the remaining channels
    // to close. Only the normal shutdown path delivers native teardown events.
    if (status) drain_channels();
    return xRtcPeerClose(pc, driver.now());
  }

  void drain_channels() {
    // A batch can contain OPEN, data and a reset before the driver yields.
    // Register the receiver before draining its tail, even on an abort.
    xRtcPeerEvent event;
    while (xRtcPeerPollEvent(pc, &event) == xErrno_Ok) {
      if (event.kind == xRtcPeerEventKind_IncomingChannel) {
        auto rc = incoming_channel(event);
        if (rc && !failure) failure = from_xerrno(rc, event.generation, Stage::Channel);
      }
      if (event.kind == xRtcPeerEventKind_ChannelClosed) channel_closed(event);
      xRtcPeerEventRelease(&event);
    }
  }

  Channel *find_channel(ChannelId id) {
    XPP_IF_SOME(channel, channels.get(id)) {
      return channel->get();
    }
    return nullptr;
  }

  // Extract a registered wake under the gate. Dispatch it with the other
  // waiters after the driver has finished the current batch.
  void wake_reader(Channel &channel) {
    XPP_IF_SOME(waker, channel.messages.waker.take()) {
      reader_wakes.push(std::move(*waker));
    }
  }

  void channel_update(const xRtcPeerEvent &event) {
    sys::_::Lock lock(gate);
    auto        *channel = find_channel(event.channel_id);
    if (!channel) return;
    const auto &update = event.update;
    if (update.has_stream) channel->stream = update.stream;
    channel->state    = static_cast<ChannelState>(update.state);
    channel->buffered = update.buffered_bytes;
    if (update.readable) wake_reader(*channel);
  }

  // Live consumers pull one channel. Shutdown drains all channels in order.
  bool read_message(Channel *channel = nullptr) {
    xRtcMessage value = {};
    if (!pc || xRtcPeerPollRead(pc, channel ? channel->id : 0, &value)) return false;
    struct Release {
      xRtcMessage &message;
      ~Release() {
        xRtcMessageRelease(&message);
      }
    } release{value};
    if (!channel) channel = find_channel(value.channel_id);
    if (channel)
      channel->messages.items.push_back(Message(value.text, Bytes::from(value.data, value.size)));
    return true;
  }

  void channel_closed(const xRtcPeerEvent &event) {
#if X_TRACING
    driver.record(xTraceKind_RtcChannelClose, event.channel_id);
#endif
    Option<Error> reason;
    if (event.error == xErrno_Busy && event.failed_stage == xRtcStage_Channel)
      reason = error(ErrorKind::QueueFull, event.error, event.generation, Stage::Channel);
    else if (event.error)
      reason = from_xerrno(event.error, event.generation, static_cast<Stage>(event.failed_stage));
    Option<ChannelRef> removed;
    sys::_::Lock       lock(gate);
    removed = channels.remove(event.channel_id);
    if (auto *channel = removed.as_deref()) {
      while (read_message(channel)) {}
      if (event.channel.has_stream) channel->stream = event.channel.stream;
      channel->finish(reason);
      wake_reader(*channel);
    }
  }

  void snapshot() {
    xRtcPeerStats native = {};
    if (!pc || xRtcPeerGetStats(pc, &native)) return;
    auto       &state = stats.state;
    const auto &value = native.state;
    if (value.error)
      failure = from_xerrno(value.error, value.generation, static_cast<Stage>(value.failed_stage));
    state.version            = value.version;
    state.generation         = value.generation;
    state.signaling          = static_cast<SignalingState>(value.signaling);
    state.ice                = static_cast<IceState>(value.ice);
    state.connection         = static_cast<ConnectionState>(value.connection);
    state.negotiation_needed = value.negotiation_needed;
    state.gathering_done     = value.gathering_done;
    if (!value.has_path) {
      state.selected_path     = none;
      stats.ice.selected_path = none;
    } else if (!state.selected_path ||
               state.selected_path.unwrap().generation != value.path.generation ||
               state.selected_path.unwrap().endpoint != value.path.endpoint) {
      state.selected_path     = from_native(value.path).ok();
      stats.ice.selected_path = state.selected_path;
    }
    state.failure = failure;
    update_ice_stats(stats.ice, native.ice);
    stats.ice.gather_errors = driver.gather_errors();
#if X_TRACING
    driver.observe(stats.ice);
    if (stats.association != native.association && native.association)
      driver.record(xTraceKind_RtcDtls, native.association);
    if (native.association && connected_association != native.association &&
        state.connection == ConnectionState::Connected) {
      connected_association = native.association;
      driver.record(xTraceKind_RtcSctp, native.association);
    }
#endif
    stats.association              = native.association;
    stats.dtls_authenticated_ns    = native.dtls_authenticated_ns;
    stats.sctp_connected_ns        = native.sctp_connected_ns;
    stats.sctp_packets_sent        = native.sctp_packets_sent;
    stats.sctp_retransmissions     = native.sctp_retransmissions;
    stats.received_messages        = native.received_messages;
    stats.sent_messages            = native.sent_messages;
    stats.max_send_size            = native.max_send_size;
    stats.queued_incoming_bytes    = native.queued_incoming_bytes;
    stats.queued_incoming_messages = native.queued_incoming_messages;
  }

  void shutdown(xErrno status, bool loop_cancelled) {
    if (!status) drain_channels();
    {
      sys::_::Lock lock(gate);
      closing = ended = true;
      cancelled       = loop_cancelled;
      if (!cancelled)
        while (read_message()) {}
      snapshot();
      auto &state = stats.state;
      if (status && !cancelled && !failure) failure = from_xerrno(status, state.generation);
      state.failure            = failure;
      state.connection         = failure ? ConnectionState::Failed : ConnectionState::Closed;
      state.signaling          = SignalingState::Closed;
      state.selected_path      = none;
      state.negotiation_needed = false;
      stats.ice.selected_path  = none;
      stats.ice.in_progress    = 0;
      stats.ice.write_blocked  = false;
      ++state.version;
      auto reason = failure;
      if (cancelled && !reason) reason = from_xerrno(status, state.generation, Stage::Channel);
      for (const auto &entry : channels) {
        entry.second->finish(reason);
        wake_reader(*entry.second);
      }
    }
    channels.clear();
    xRtcPeerDestroy(pc);
    pc = nullptr;
  }

  // Call with gate held. Native writes and polls are serialized by the
  // owning loop. Foreign threads can only retire handles or cancel waits.
  Result<void> readiness(const Interest &wait) const {
    auto *channel = wait.channel;
    if (channel && channel->failure) return err(channel->failure.unwrap());
    // The native state can be ahead of the event queue at a driver yield.
    // Only the terminal notice knows whether this reset preceded an abort.
    if (wait.kind == WaitKind::ChannelClosed)
      return channel->terminal() ? Result<void>(ok) : Result<void>(err, error(ErrorKind::Again));
    if (wait.kind == WaitKind::PeerClosed && !ended) return err(error(ErrorKind::Again));
    if (stats.state.failure) return err(stats.state.failure.unwrap());
    if (wait.kind == WaitKind::PeerClosed) return ok;
    if (ended || closing || (channel && channel->terminal())) return err(error(ErrorKind::Closed));
    if (wait.kind == WaitKind::Connected) {
      if (stats.state.connection == ConnectionState::Connected) return ok;
    } else if (wait.kind == WaitKind::Opened) {
      if (channel->state == ChannelState::Open) return ok;
      if (channel->state == ChannelState::Closing) return err(error(ErrorKind::Closed));
    } else if (wait.kind == WaitKind::Writable || wait.kind == WaitKind::Send) {
      if (channel->close_requested || channel->state == ChannelState::Closing)
        return err(error(ErrorKind::Closed));
      if (wait.size > stats.max_send_size || wait.size > limits.max_buffered_bytes)
        return err(
          error(ErrorKind::TooLarge, xErrno_InvalidArg, stats.state.generation, Stage::Channel));
      if (channel->state == ChannelState::Open &&
          (channel->senders.empty() || channel->senders.front() == &wait)) {
        auto rc = xRtcPeerCanWrite(pc, channel->id, wait.size);
        if (!rc) return ok;
        // A reset or replacement can already have retired the native ID.
        // Keep the FIFO position until its queued ChannelClosed is processed.
        if (rc != xErrno_Again && rc != xErrno_InvalidState && rc != xErrno_NotFound)
          return err(from_xerrno(rc, stats.state.generation, Stage::Channel));
      }
    }
    return err(error(ErrorKind::Again, xErrno_Again));
  }

  Result<void> send(const Interest &wait, const Message &message) {
    auto ready = readiness(wait);
    if (!ready) return ready;
    xRtcMessage native = {wait.channel->id, message.is_text(), message.data().data(),
                          message.size()};
    auto        rc     = xRtcPeerHandleWrite(pc, driver.now(), &native);
    if (rc) return err(from_xerrno(rc, stats.state.generation, Stage::Channel));
    return ok;
  }

  bool watch(Interest &wait, PromiseWaker waker, Option<PromiseWaker> &old) {
    if (!wait.linked) {
      if (wait.kind == WaitKind::Send) {
        if (stats.pending_send_messages >= limits.max_pending_messages ||
            wait.size > limits.max_pending_bytes - stats.pending_send_bytes)
          return false;
        wait.channel->senders.push_back(&wait);
        ++stats.pending_send_messages;
        stats.pending_send_bytes += wait.size;
      }
      waiters.push_back(&wait);
      wait.linked = true;
    }
    old        = wait.waker.take();
    wait.waker = std::move(waker);
    return true;
  }

  bool unwatch(Interest &wait, Option<PromiseWaker> &old) {
    if (!wait.linked) return false;
    wait.linked = false;
    waiters.erase(std::find(waiters.begin(), waiters.end(), &wait));
    old = wait.waker.take();
    if (wait.kind != WaitKind::Send) return false;
    auto &queue = wait.channel->senders;
    bool  first = queue.front() == &wait;
    queue.erase(std::find(queue.begin(), queue.end(), &wait));
    --stats.pending_send_messages;
    stats.pending_send_bytes -= wait.size;
    return first && !ended;
  }

  void cancel(Interest &wait) {
    Option<PromiseWaker> old;
    sys::_::Lock         lock(gate);
    bool                 next = unwatch(wait, old);
    lock.unlock();
    if (next) driver.schedule();
  }

  void notify() {
    Vec<PromiseWaker> wakes;
    auto              collect = [&](Option<PromiseWaker> waker) {
      if (waker) wakes.push(std::move(waker).unwrap());
    };
    {
      sys::_::Lock lock(gate);
      if (!ended) snapshot();
      wakes = std::move(reader_wakes);
      collect(signals.ready(ended));
      collect(incoming.ready(ended));
      for (auto *wait : waiters) {
        if (!wait->waker) continue;
        if (!ended) {
          if (wait->kind == WaitKind::State) {
            if (wait->version == stats.state.version) continue;
          } else {
            auto status = readiness(*wait);
            if (!status && status.unwrap_err().kind == ErrorKind::Again) continue;
          }
        }
        collect(wait->waker.take());
      }
    }
    for (auto &wake : wakes)
      wake_waiter(std::move(wake));
  }

  Driver<PeerSession>            driver;
  const Limits                   limits;
  xRtcPeerConnection             pc = nullptr;
  Option<Error>                  failure;
  bool                           closing = false;
  std::atomic<bool>              close_pending{false};
  HashMap<ChannelId, ChannelRef> channels;
  Vec<PromiseWaker>              reader_wakes;
  uint64_t                       last_offer            = 0;
  uint64_t                       last_offer_generation = 0;
#if X_TRACING
  uint64_t connected_association = 0;
#endif

  sys::_::Mutex          gate;
  PeerStats              stats;
  bool                   ended     = false;
  bool                   cancelled = false;
  std::deque<Interest *> waiters;
  Inbox<Signal>          signals;
  Inbox<ChannelRef>      incoming;
};

using PeerLease = Arc<Lease<PeerSession>>;

} // namespace _
} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_PEER_SESSION_H
