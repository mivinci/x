/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_PEER_CONNECTION_H
#define XPP_RTC_PEER_CONNECTION_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc/data_channel.h>
#include <xpp/rtc/peer_wait.h>
#include <xpp/rtc/signal.h>
#include <xpp/rtc/types.h>
#include <xpp/stream/core.h>
#include <xpp/string.h>

#include <x/rtc/peer_connection.h>

namespace xpp {
namespace rtc {

/// Loop-bound WebRTC DataChannel peer. Local submissions start immediately.
/// Handles, streams and pending operations share the driver. The last owner
/// schedules cleanup on the original loop. closed() only observes termination.
class PeerConnection {
public:
  class Builder;
  static Builder builder();

  Result<DataChannel> create_data_channel(Str label, const ChannelOptions &options = {}) const {
    auto  lease   = m_lease;
    auto &session = *lease->state;
    auto  checked = session.check();
    if (!checked) return err(checked.unwrap_err());
    if (label.len() > XRTC_LABEL_MAX ||
        (!label.empty() && std::memchr(label.as_bytes().data(), 0, label.len())) ||
        !_::fits(options.protocol, XRTC_PROTOCOL_MAX))
      return err(error(ErrorKind::InvalidArgument));
    xRtcChannelOptions native = {};
    if (!label.empty()) std::memcpy(native.label, label.as_bytes().data(), label.len());
    _::copy_text(native.protocol, options.protocol);
    native.reliability       = static_cast<xRtcReliability>(options.reliability.kind());
    native.reliability_value = options.reliability.value();
    native.unordered         = !options.ordered;
    xRtcChannelId id;
    auto          rc = xRtcPeerCreateDataChannel(session.pc, &native, &id);
    if (rc) return err(from_xerrno(rc, session.stats.state.generation, Stage::Channel));
    auto channel = session.register_channel(id, label.to_string(), options);
    if (!channel) {
      xRtcPeerCloseChannel(session.pc, id);
      session.driver.drive();
      return err(channel.unwrap_err());
    }
    session.driver.drive();
    return ok(DataChannel(std::move(lease), std::move(channel).unwrap()));
  }

  template <size_t N>
  Result<DataChannel> create_data_channel(const char (&label)[N],
                                          const ChannelOptions &options = {}) const {
    auto view = Str::from_utf8(label, N && !label[N - 1] ? N - 1 : N);
    if (!view) return err(error(ErrorKind::InvalidArgument));
    return create_data_channel(view.unwrap(), options);
  }

  Result<SessionDescription> create_offer() const {
    return preview(SessionDescription::Type::Offer);
  }
  Result<SessionDescription> create_answer() const {
    return preview(SessionDescription::Type::Answer);
  }

  /// Commit an offer or answer according to signaling state. Only forward
  /// descriptions and candidates obtained from local_signals().
  Result<void> set_local_description() const {
    auto  lease   = m_lease;
    auto &session = *lease->state;
    auto  checked = session.check();
    if (!checked) return checked;
    uint8_t seed[XRTC_PEER_SEED_SIZE];
    auto    rc = session.driver.random(seed, sizeof(seed));
    if (rc) return err(from_xerrno(rc));
    return session.submitted(
      xRtcPeerSetLocalDescription(session.pc, session.driver.now(), seed, nullptr));
  }

  Result<void> set_local_description(const SessionDescription &draft) const {
    auto  lease   = m_lease;
    auto &session = *lease->state;
    auto  checked = session.check();
    if (!checked) return checked;
    auto kind =
      draft.type == SessionDescription::Type::Offer ? xRtcSignalKind_Offer : xRtcSignalKind_Answer;
    auto native =
      _::signal_view(kind, draft.sdp, draft.mid, 0, draft.username_fragment, draft.negotiation);
    if (!native) return err(native.unwrap_err());
    return session.submitted(
      xRtcPeerSetLocalDescription(session.pc, session.driver.now(), nullptr, &native.unwrap()));
  }

  Result<void> apply_remote_signal(const Signal &signal) const {
    auto  lease   = m_lease;
    auto &session = *lease->state;
    auto  checked = session.check();
    if (!checked) return checked;
    auto native =
      _::signal_view(static_cast<xRtcSignalKind>(signal.kind()), signal.data(), signal.sdp_mid(),
                     signal.sdp_mline_index(), signal.username_fragment(), signal.negotiation());
    if (!native) return err(native.unwrap_err());
    return session.submitted(
      xRtcPeerApplyRemoteSignal(session.pc, session.driver.now(), &native.unwrap()));
  }

  /// EndOfCandidates ends one generation. This stream stays live across ICE restarts.
  Stream<Result<Signal>> local_signals() const {
    return xpp::_::make_stream<Result<Signal>, _::PeerSource<Signal>>(m_lease,
                                                                      m_lease->state->signals);
  }

  Stream<Result<DataChannel>> incoming_channels() const {
    auto lease  = m_lease;
    auto source = xpp::_::make_stream<Result<_::ChannelRef>, _::PeerSource<_::ChannelRef>>(
      lease, lease->state->incoming);
    return std::move(source).map([lease](Result<_::ChannelRef> channel) -> Result<DataChannel> {
      if (!channel) return err(channel.unwrap_err());
      return ok(DataChannel(lease, std::move(channel).unwrap()));
    });
  }

  Promise<Result<void>> connected() const {
    return _::wait_for(m_lease, _::WaitKind::Connected);
  }

  /// Coalesce requests until the next local offer commits new credentials.
  Result<void> restart_ice() const {
    auto  lease   = m_lease;
    auto &session = *lease->state;
    auto  checked = session.check();
    if (!checked) return checked;
    return session.submitted(xRtcPeerRestartIce(session.pc));
  }

  Result<void> rollback() const {
    auto  lease   = m_lease;
    auto &session = *lease->state;
    auto  checked = session.check();
    if (!checked) return checked;
    auto generation = session.stats.state.generation;
    auto rc         = xRtcPeerRollback(session.pc, session.driver.now());
    if (!rc) {
      session.driver.gathered(generation);
      auto &queue = session.signals.items;
      auto  id    = generation == session.last_offer_generation ? session.last_offer : 0;
      queue.erase(
        std::remove_if(queue.begin(), queue.end(),
                       [id](const Signal &item) { return id && item.negotiation() == id; }),
        queue.end());
    }
    return session.submitted(rc);
  }

  PeerState state() const {
    sys::_::Lock lock(m_lease->state->gate);
    return m_lease->state->stats.state;
  }

  /// Each subscription sees the current snapshot, then the latest version.
  Stream<PeerState> states() const {
    return xpp::_::make_stream<PeerState, _::StateSource>(m_lease);
  }

  PeerStats stats() const {
    sys::_::Lock lock(m_lease->state->gate);
    return m_lease->state->stats;
  }

  void close() const {
    m_lease->state->driver.close();
  }
  Promise<Result<void>> closed() const {
    return _::wait_for(m_lease, _::WaitKind::PeerClosed);
  }

private:
  explicit PeerConnection(_::PeerLease lease) : m_lease(std::move(lease)) {}

  Result<SessionDescription> preview(SessionDescription::Type type) const {
    auto  lease   = m_lease;
    auto &session = *lease->state;
    auto  checked = session.check();
    if (!checked) return err(checked.unwrap_err());
    bool answer = session.stats.state.signaling == SignalingState::HaveRemoteOffer;
    if (answer != (type == SessionDescription::Type::Answer))
      return err(error(ErrorKind::InvalidState));
    uint8_t seed[XRTC_PEER_SEED_SIZE];
    auto    rc = session.driver.random(seed, sizeof(seed));
    if (rc) return err(from_xerrno(rc));
    xRtcSignal draft = {};
    rc               = xRtcPeerCreateDescription(session.pc, session.driver.now(), seed, &draft);
    session.driver.drive();
    if (rc) return err(from_xerrno(rc, session.stats.state.generation, Stage::Signaling));
    auto signal = from_native(draft);
    xRtcSignalRelease(&draft);
    if (!signal) return err(signal.unwrap_err());
    SessionDescription result;
    result.type              = type;
    result.sdp               = signal->sdp();
    result.mid               = signal->sdp_mid();
    result.username_fragment = signal->username_fragment();
    result.negotiation       = signal->negotiation();
    return ok(std::move(result));
  }

  _::PeerLease m_lease;
};

class PeerConnection::Builder {
public:
  Builder &ice(IceOptions options) {
    m_options = std::move(options);
    return *this;
  }
  Builder &limits(const Limits &limits) {
    m_limits = limits;
    return *this;
  }
  Builder &signaling(SignalingMode mode) {
    m_mode = mode;
    return *this;
  }

  Result<PeerConnection> build() const {
    if (!xpp::_::LoopState::available()) return err(error(ErrorKind::WrongLoop));
    auto ice_config = to_native(m_options, m_limits);
    if (!ice_config) return err(ice_config.unwrap_err());
    const auto &limits = m_limits;
    if (!limits.max_channels || limits.max_channels > UINT32_MAX || !limits.max_message_size ||
        limits.max_message_size > UINT32_MAX || !limits.max_buffered_bytes ||
        limits.max_buffered_bytes > UINT32_MAX || !limits.max_queued_messages ||
        limits.max_queued_messages > UINT32_MAX || !limits.max_pending_messages ||
        !limits.max_pending_bytes || limits.max_incoming_bytes > UINT32_MAX ||
        limits.max_incoming_messages > UINT32_MAX || !limits.handshake_timeout_ms ||
        limits.handshake_timeout_ms > UINT32_MAX)
      return err(error(ErrorKind::InvalidArgument));
    xRtcPeerConfig config        = {};
    config.ice                   = ice_config.unwrap();
    config.signaling             = static_cast<xRtcSignalingMode>(m_mode);
    config.max_channels          = static_cast<uint32_t>(limits.max_channels);
    config.max_message_size      = static_cast<uint32_t>(limits.max_message_size);
    config.max_buffered_bytes    = static_cast<uint32_t>(limits.max_buffered_bytes);
    config.max_queued_messages   = static_cast<uint32_t>(limits.max_queued_messages);
    config.max_incoming_messages = static_cast<uint32_t>(limits.max_incoming_messages);
    config.max_incoming_bytes    = static_cast<uint32_t>(limits.max_incoming_bytes);
    config.handshake_timeout_ms  = static_cast<uint32_t>(limits.handshake_timeout_ms);
    auto session                 = Arc<_::PeerSession>::try_make(limits);
    if (!session) return err(error(ErrorKind::NoMemory));
    auto &state = session.unwrap();
    auto  rc    = xRtcPeerCreate(&config, &state->pc);
    auto  ports = to_native(m_options.ports);
    if (!rc) rc = xRtcPeerSetPortStrategy(state->pc, &ports);
    if (!rc && m_options.ports.birthday)
      rc = xRtcPeerSetBirthdayLimit(state->pc, m_options.ports.birthday);
    if (rc) return err(from_xerrno(rc));
    auto lease = _::PeerLease::try_make(state);
    if (!lease) return err(error(ErrorKind::NoMemory));
    auto attached = state->driver.attach(state, m_options);
    if (!attached) return err(attached.unwrap_err());
    state->snapshot();
    return ok(PeerConnection(std::move(lease).unwrap()));
  }

private:
  IceOptions    m_options;
  Limits        m_limits;
  SignalingMode m_mode = SignalingMode::Trickle;
};

inline PeerConnection::Builder PeerConnection::builder() {
  return Builder{};
}

} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_PEER_CONNECTION_H
