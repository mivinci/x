/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_P2P_STATE_H
#define XPP_P2P_STATE_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/p2p/message.h>
#include <xpp/panic.h>
#include <xpp/promise/context.h>
#include <xpp/scheduler.h>
#include <xpp/stream/source.h>
#include <xpp/sync/notify.h>
#include <xpp/vec.h>

#include <x/p2p/peer_connection.h>

namespace xpp {
namespace p2p {
namespace _ {

// SCTP, unlike a byte stream, cannot pause an individual channel's reader.
// Bound each queue by item count and each payload queue by bytes as well.
// A terminal error follows all items already accepted and is reported once.
template <class T> struct Inbox {
  explicit Inbox(size_t capacity) : capacity(capacity) {}

  bool full() const {
    return count == capacity;
  }

  void push(T value) {
    if (done) return;
    if (full() || (slots.empty() && slots.try_resize(capacity, none).is_err())) {
      finish(Error::QueueFull);
      return;
    }
    slots[(head + count) % capacity] = std::move(value);
    ++count;
    wake();
  }

  void finish(Option<Error> error = none) {
    if (done) return;
    done    = true;
    failure = error;
    wake();
  }

  void wake() {
    if (reader) reader.unwrap().wake();
  }

  xpp::_::StreamStep<Result<T>> next(const PromiseContext &cx, xpp::_::StreamBudget &budget) {
    reader = none;
    if (count) {
      budget.consumed(cx);
      auto slot  = std::move(slots[head]);
      T    value = std::move(slot).unwrap();
      head       = (head + 1) % capacity;
      --count;
      bytes -= weight(value);
      return Option<Result<T>>(Result<T>(ok, std::move(value)));
    }
    if (failure) {
      budget.consumed(cx);
      return Option<Result<T>>(Result<T>(err, failure.take().unwrap()));
    }
    if (done) return Option<Result<T>>(none);
    reader = cx.waker();
    return none;
  }

  template <class U> static size_t weight(const U &) {
    return 0;
  }
  static size_t weight(const Message &message) {
    return message.data().size();
  }

  const size_t         capacity;
  Vec<Option<T>>       slots;
  size_t               head    = 0;
  size_t               count   = 0;
  size_t               bytes   = 0;
  bool                 reading = false;
  bool                 done    = false;
  Option<Error>        failure;
  Option<PromiseWaker> reader;
};

struct Peer;

// A channel borrows its C handle only while linked. Every public channel,
// send and message stream also holds the peer. Unclaimed incoming channels
// have no reference back to their owner.
struct Channel final : xList {
  Channel(String label, const Peer &peer);
  ~Channel() {
    detach();
  }

  void attach(xList *channels, xDataChannel channel) {
    handle = channel;
    id     = xDataChannelGetStreamId(channel);
    xListAddTail(channels, this);
    xDataChannelConf cbs = {};
    cbs.ctx              = this;
    cbs.on_open          = [](xDataChannel, void *ctx) {
      auto &self = *static_cast<Channel *>(ctx);
      if (self.opening) self.opening.unwrap().wake();
    };
    cbs.on_close = [](xDataChannel, void *ctx) { static_cast<Channel *>(ctx)->finish(); };
    cbs.on_error = [](xDataChannel, xErrno, void *ctx) {
      static_cast<Channel *>(ctx)->detach(Error::Transport);
    };
    cbs.on_buffered_amount_low = [](xDataChannel, void *ctx) {
      auto &self = *static_cast<Channel *>(ctx);
      if (self.writer) self.writer.unwrap().wake();
    };
    cbs.on_message = [](xDataChannel, xDataChannelMsgType type, const uint8_t *data, size_t size,
                        void *ctx) {
      auto &self = *static_cast<Channel *>(ctx);
      bool  text = type == xDataChannelMsgType_String;
      if (size > self.max_message) return self.detach(Error::TooLarge);
      if (self.messages.full() || size > self.max_bytes - self.messages.bytes)
        return self.detach(Error::QueueFull);
      if (text && xpp::_::validate_utf8(data, size) != SIZE_MAX)
        return self.detach(Error::InvalidText);
      self.messages.bytes += size;
      self.messages.push(Message(text, Bytes::from(data, size)));
      if (self.messages.done) self.detach(Error::QueueFull);
    };
    xDataChannelSetCallbacks(handle, &cbs);
  }

  void finish(Option<Error> error = none) {
    if (!handle) return;
    xListDel(this);
    xDataChannelSetCallbacks(handle, nullptr);
    handle = nullptr;
    messages.finish(error);
    if (opening) opening.unwrap().wake();
    if (writer) writer.unwrap().wake();
  }

  // Stop writing immediately but keep receiving until the peer resets
  // its outgoing stream. The last reader keeps this object alive.
  void close() {
    if (handle) xDataChannelClose(handle);
    if (writer) writer.unwrap().wake();
  }

  void detach(Option<Error> error = none) {
    auto channel = handle;
    finish(error);
    if (channel) xDataChannelClose(channel);
  }

  String               label;
  Inbox<Message>       messages;
  size_t               max_bytes;
  size_t               max_message;
  uint16_t             id     = 0;
  xDataChannel         handle = nullptr;
  Option<PromiseWaker> opening, writer;
  const void          *sending = nullptr;
};

struct Peer final : xpp::_::LoopTask {
  explicit Peer(const Options &opts)
      : loop(xEventLoopCurrent()), max_message_bytes(opts.max_message_bytes),
        max_buffered_bytes(opts.max_buffered_bytes),
        max_incoming_messages(opts.max_incoming_messages),
        max_incoming_bytes(opts.max_incoming_bytes) {
    xListInit(&channels);
    cancel = [](LoopTask *task) {
      auto &self     = *static_cast<Peer *>(task);
      self.cancelled = true;
      self.dispose();
    };
    xpp::_::LoopState::get(loop)->track(this);
    start(opts);
  }

  ~Peer() {
    dispose();
  }

  void start(const Options &options) {
    xPeerConnectionConf conf = {};
    conf.stun_server         = options.stun_server;
    conf.turn_server         = options.turn_server;
    conf.turn_username       = options.turn_username;
    conf.turn_password       = options.turn_password;
    conf.enable_ipv6         = options.enable_ipv6;
    conf.ctx                 = this;
    conf.on_state_change     = [](xPeerConnection, xPeerConnectionState state, void *ctx) {
      auto &self = *static_cast<Peer *>(ctx);
      if (self.closed) return;
      if (state == xPeerConnectionState_Connected) {
        self.connected = true;
        self.connections.wake_all();
      } else if (state == xPeerConnectionState_Failed ||
                 state == xPeerConnectionState_Disconnected) {
        self.finish(self.connected ? Error::Transport : Error::Connect);
      } else if (state == xPeerConnectionState_Closed) {
        self.finish();
      }
    };
    conf.on_ice_candidate = [](xPeerConnection, const char *line, void *ctx) {
      auto &inbox = static_cast<Peer *>(ctx)->candidates;
      if (!line) return inbox.finish();
      // RTCIceCandidate.candidate omits SDP's attribute prefix and CRLF.
      if (std::strncmp(line, "a=", 2) == 0) line += 2;
      auto text = String::from_utf8(line, std::strcspn(line, "\r\n"));
      if (text.is_err()) return inbox.finish(Error::InvalidCandidate);
      inbox.push(std::move(text).unwrap());
    };
    conf.on_datachannel = [](xPeerConnection, xDataChannel handle, void *ctx) {
      auto &self  = *static_cast<Peer *>(ctx);
      auto  label = String::from_utf8(xDataChannelGetLabel(handle));
      if (self.incoming.done || self.incoming.full() || label.is_err()) {
        self.incoming.finish(label.is_err() ? Error::InvalidText : Error::QueueFull);
        xDataChannelClose(handle);
        return;
      }
      auto channel = Arc<Channel>::make(std::move(label).unwrap(), self);
      channel->attach(&self.channels, handle);
      self.incoming.push(std::move(channel));
    };
    handle = xPeerConnectionCreate(&conf);
    if (handle && options.relay_only &&
        xIceAgentSetRelayOnly(xPeerConnectionGetIceAgent(handle), true) != xErrno_Ok)
      dispose();
  }

  bool ready(const PromiseContext &cx) const {
    if (cancelled) {
      cx.cancel();
      return false;
    }
    return closed || cx.require_loop(loop);
  }

  size_t max_message_size() const noexcept {
    if (closed) return 0;
    const auto remote = static_cast<size_t>(xPeerConnectionGetMaxMessageSize(handle));
    return std::min(remote, std::min(max_message_bytes, max_buffered_bytes));
  }

  void finish(Option<Error> error = none) {
    if (closed) return;
    closed  = true;
    failure = error;
    while (!xListEmpty(&channels))
      static_cast<Channel *>(channels.next)->finish(error);
    candidates.finish(error);
    incoming.finish(error);
    connections.wake_all();
  }

  void dispose() {
    if (!linked) return;
    xListDel(this);
    linked            = false;
    const bool rebind = loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(loop);
    finish();
    if (handle) xPeerConnectionDestroy(handle);
    handle = nullptr;
    if (rebind) xEventLoopLeave();
  }

  xEventLoop          loop;
  const size_t        max_message_bytes;
  const size_t        max_buffered_bytes;
  const size_t        max_incoming_messages;
  const size_t        max_incoming_bytes;
  xPeerConnection     handle = nullptr;
  xList               channels;
  bool                connected = false;
  bool                closed    = false;
  bool                cancelled = false;
  bool                linked    = true;
  Option<Error>       failure;
  sync::_::WaitList   connections;
  Inbox<String>       candidates{XICE_MAX_CANDIDATES};
  Inbox<Arc<Channel>> incoming{XDC_MAX_CHANNELS};
};

inline Channel::Channel(String label, const Peer &peer)
    : label(std::move(label)), messages(peer.max_incoming_messages),
      max_bytes(peer.max_incoming_bytes), max_message(peer.max_message_bytes) {}

template <class T> struct Read final : xpp::_::StreamSource<Result<T>> {
  Read(Arc<Peer> peer, Inbox<T> &inbox, Option<Arc<Channel>> channel = none)
      : peer(std::move(peer)), inbox(inbox), channel(std::move(channel)) {
    if (inbox.reading) XPP_THROW_AS(std::logic_error, "P2P stream already has a reader");
    inbox.reading = true;
  }
  ~Read() {
    detach();
    inbox.reading = false;
  }

  xpp::_::StreamStep<Result<T>> poll_next(const PromiseContext &cx,
                                          xpp::_::StreamBudget &budget) override {
    if (!peer->ready(cx) || !budget.allow(cx)) return none;
    return inbox.next(cx, budget);
  }

  void detach() noexcept override {
    inbox.reader = none;
  }

  Arc<Peer>            peer;
  Inbox<T>            &inbox;
  Option<Arc<Channel>> channel;
};

} // namespace _
} // namespace p2p
} // namespace xpp

#endif // XPP_P2P_STATE_H
