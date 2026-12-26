/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_P2P_DATA_CHANNEL_H
#define XPP_P2P_DATA_CHANNEL_H

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <xpp/io/utils.h>
#include <xpp/p2p/state.h>
#include <xpp/panic.h>
#include <xpp/stream/core.h>

namespace xpp {
namespace p2p {

class PeerConnection;

namespace _ {
struct Open;

struct Send final : xpp::_::PromiseNode<Result<void>> {
  Send(Arc<Peer> peer, Arc<Channel> channel, Message message)
      : peer(std::move(peer)), channel(std::move(channel)), message(std::move(message)) {}
  ~Send() {
    detach();
  }

  void detach() {
    if (channel->sending != this) return;
    channel->sending = nullptr;
    channel->writer  = none;
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    if (!peer->ready(cx)) return none;
    if (channel->sending && channel->sending != this) return Result<void>(err, Error::Busy);
    detach();
    auto handle = channel->handle;
    if (xDataChannelGetState(handle) != xDataChannelState_Open)
      return Result<void>(err, Error::Closed);
    const auto &data = message.data();
    if (data.size() > peer->max_message_size()) return Result<void>(err, Error::TooLarge);

    if (xDataChannelGetBufferedAmount(handle) <= peer->max_buffered_bytes - data.size()) {
      xErrno rc;
      if (message.is_text()) {
        if (xpp::_::validate_utf8(data.data(), data.size()) != SIZE_MAX)
          return Result<void>(err, Error::InvalidText);
        rc =
          xDataChannelSendString(handle, reinterpret_cast<const char *>(data.data()), data.size());
      } else {
        rc = xDataChannelSendBinary(handle, data.data(), data.size());
      }
      if (rc == xErrno_Ok) return Result<void>(ok);
      if (rc == xErrno_InvalidState) return Result<void>(err, Error::Closed);
      if (rc != xErrno_Again) return Result<void>(err, Error::Transport);
    }
    // No bytes were submitted. A drain notification permits another try.
    channel->writer  = cx.waker();
    channel->sending = this;
    return none;
  }

  Arc<Peer>    peer;
  Arc<Channel> channel;
  Message      message;
};

} // namespace _

/// Copies share the same ordered message queue and one pending sender.
/// The last handle or in-flight operation closes the channel.
class DataChannel {
public:
  const String &label() const {
    if (!m_channel) XPP_THROW_AS(std::logic_error, "DataChannel was moved");
    return m_channel->label;
  }
  uint16_t id() const noexcept {
    return m_channel ? m_channel->id : UINT16_MAX;
  }
  bool is_open() const noexcept {
    return m_channel && xDataChannelGetState(m_channel->handle) == xDataChannelState_Open;
  }
  size_t buffered_amount() const noexcept {
    return m_channel ? xDataChannelGetBufferedAmount(m_channel->handle) : 0;
  }
  Stream<Result<Message>> messages() const {
    if (!m_channel) XPP_THROW_AS(std::logic_error, "DataChannel was moved");
    return xpp::_::make_stream<Result<Message>, _::Read<Message>>(m_peer, m_channel->messages,
                                                                  m_channel);
  }

  /// Success means the local SCTP transport accepted this entire message.
  Promise<Result<void>> send(Message message) const {
    if (!m_channel) return xpp::resolve(Result<void>(err, Error::Closed));
    return io::_::operation<Result<void>, _::Send>(m_peer, m_channel, std::move(message));
  }

  /// Stop sending. messages() drains in-flight data before reporting EOF.
  void close() const {
    if (m_channel) m_channel->close();
  }

private:
  friend class PeerConnection;
  friend struct _::Open;
  DataChannel(Arc<_::Peer> peer, Arc<_::Channel> channel)
      : m_peer(std::move(peer)), m_channel(std::move(channel)) {}
  Arc<_::Peer>    m_peer;
  Arc<_::Channel> m_channel;
};

namespace _ {

struct Open final : xpp::_::PromiseNode<Result<DataChannel>> {
  Open(Arc<Peer> peer, const xDataChannelConf &conf) : peer(std::move(peer)), conf(conf) {}

  Option<Result<DataChannel>> poll(const PromiseContext &cx) override {
    if (!peer->ready(cx)) return none;
    if (peer->closed) return Result<DataChannel>(err, peer->failure.unwrap_or(Error::Closed));
    if (!peer->connected) {
      peer->connections.listen(connection, cx);
      return none;
    }

    if (!channel) {
      auto state  = Arc<Channel>::make(String::from_utf8(conf.label).unwrap(), *peer);
      auto handle = xPeerConnectionCreateDataChannel(peer->handle, &conf);
      if (!handle) return Result<DataChannel>(err, Error::Transport);
      state->attach(&peer->channels, handle);
      channel = std::move(state);
    }

    auto &state = *channel.as_deref();
    if (!state.handle) return Result<DataChannel>(err, Error::Closed);
    if (xDataChannelGetState(state.handle) == xDataChannelState_Open) {
      state.opening = none;
      return Result<DataChannel>(ok, DataChannel(peer, channel.take()));
    }
    state.opening = cx.waker();
    return none;
  }

  Arc<Peer>                   peer;
  xDataChannelConf            conf;
  sync::_::WaitList::Listener connection;
  Option<Arc<Channel>>        channel;
};

} // namespace _
} // namespace p2p
} // namespace xpp

#endif // XPP_P2P_DATA_CHANNEL_H
