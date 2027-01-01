/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_DATA_CHANNEL_H
#define XPP_RTC_DATA_CHANNEL_H

#include <cstddef>
#include <utility>

#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc/message.h>
#include <xpp/rtc/peer_wait.h>
#include <xpp/rtc/types.h>
#include <xpp/stream/core.h>

namespace xpp {
namespace rtc {

/// Copies share a single logical channel. The stream number is assigned only
/// after the DTLS role is known and can be reused after a bidirectional reset.
class DataChannel {
public:
  ChannelId id() const noexcept {
    return m_channel->id;
  }
  const String &label() const & {
    return m_channel->label;
  }
  const ChannelOptions &options() const & {
    return m_channel->options;
  }

  Option<StreamId> stream_id() const {
    sys::_::Lock lock(m_lease->state->gate);
    return m_channel->stream;
  }

  ChannelState state() const {
    sys::_::Lock lock(m_lease->state->gate);
    return m_channel->state;
  }

  size_t outstanding_bytes() const {
    sys::_::Lock lock(m_lease->state->gate);
    return m_channel->buffered;
  }

  /// Wait for DCEP acceptance. Dropping a wait leaves the channel opening.
  Promise<Result<void>> opened() const {
    return _::wait_for(m_lease, _::WaitKind::Opened, m_channel);
  }

  /// One active consumer. A cancelled pull leaves the next message intact.
  Stream<Result<Message>> messages() const {
    return xpp::_::make_stream<Result<Message>, _::PeerSource<Message>>(
      m_lease, m_channel->messages, m_channel);
  }

  /// Submit immediately on the owner loop. Again leaves the message with
  /// the caller and preserves the position of previously polled senders.
  Result<void> try_send(const Message &message) const {
    auto  hold    = m_lease;
    auto &session = *hold->state;
    auto  ready   = session.check();
    if (!ready) return ready;
    _::Interest  wait(_::WaitKind::Send, m_channel.get(), message.size());
    sys::_::Lock lock(session.gate);
    auto         status = session.send(wait, message);
    lock.unlock();
    session.driver.drive();
    return status;
  }

  /// Enqueue on the first poll. Cancellation withdraws an unaccepted send.
  /// Completion means local admission, independent of remote delivery.
  Promise<Result<void>> send(Message message) const {
    const size_t size = message.size();
    return _::wait_for(m_lease, _::WaitKind::Send, m_channel, size, std::move(message));
  }

  /// Observe capacity without reserving it.
  Promise<Result<void>> writable(size_t bytes) const {
    return _::wait_for(m_lease, _::WaitKind::Writable, m_channel, bytes);
  }

  /// Stop admitting sends and request a reset after the queued tail.
  void close() const {
    auto  hold    = m_lease;
    auto &session = *hold->state;
    if (m_channel->close_requested.exchange(true)) return;
    session.close_pending = true;
    if (session.driver.here())
      session.driver.drive();
    else
      session.driver.schedule();
  }

  Promise<Result<void>> closed() const {
    return _::wait_for(m_lease, _::WaitKind::ChannelClosed, m_channel);
  }

private:
  friend class PeerConnection;
  DataChannel(_::PeerLease lease, _::ChannelRef channel)
      : m_lease(std::move(lease)), m_channel(std::move(channel)) {}
  _::PeerLease  m_lease;
  _::ChannelRef m_channel;
};

} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_DATA_CHANNEL_H
