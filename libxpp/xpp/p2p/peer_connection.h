/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_P2P_PEER_CONNECTION_H
#define XPP_P2P_PEER_CONNECTION_H

#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/p2p/data_channel.h>
#include <xpp/p2p/message.h>
#include <xpp/p2p/state.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/stream/core.h>
#include <xpp/string.h>
#include <xpp/sync/notify.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/p2p/datachannel.h>
#include <x/p2p/peer_connection.h>

namespace xpp {
namespace p2p {

/// A data-only WebRTC peer. Drive it on the creating WaitScope's thread.
/// The application transports the descriptions and trickled ICE candidates.
class PeerConnection {
public:
  static Result<PeerConnection> create(const Options &options = {}) {
    if (!xEventLoopCurrent()) return err(Error::InvalidState);
    if (!options.max_incoming_messages ||
        options.max_incoming_messages > SIZE_MAX / sizeof(Option<Message>) ||
        !options.max_message_bytes || !options.max_buffered_bytes || !options.max_incoming_bytes)
      return err(Error::InvalidArgument);
    if (options.relay_only || options.turn_server || options.turn_username ||
        options.turn_password) {
      if (!options.turn_server || !*options.turn_server ||
          !valid_credential(options.turn_username) || !valid_credential(options.turn_password))
        return err(Error::InvalidArgument);
    }
    auto peer = Arc<_::Peer>::make(options);
    if (!peer->handle) return err(Error::Connect);
    return ok(PeerConnection(std::move(peer)));
  }

  Result<String> create_offer() const {
    return description(true);
  }
  Result<String> create_answer() const {
    return description(false);
  }

  Result<void> set_remote_description(const char *sdp) const {
    if (!active()) return err(Error::Closed);
    if (m_peer->loop != xEventLoopCurrent()) return err(Error::InvalidState);
    auto rc = xPeerConnectionSetRemoteDescription(m_peer->handle, sdp);
    if (rc == xErrno_InvalidState) return err(Error::InvalidState);
    if (rc != xErrno_Ok) return err(Error::InvalidDescription);
    return ok;
  }
  Result<void> set_remote_description(const String &sdp) const {
    auto text = CString::from_string(sdp);
    if (!text) return err(Error::InvalidDescription);
    return set_remote_description(text->c_str());
  }

  Result<void> add_ice_candidate(const char *candidate) const {
    if (!active()) return err(Error::Closed);
    if (m_peer->loop != xEventLoopCurrent()) return err(Error::InvalidState);
    if (xPeerConnectionAddIceCandidate(m_peer->handle, candidate) != xErrno_Ok)
      return err(Error::InvalidCandidate);
    return ok;
  }
  Result<void> add_ice_candidate(const String &candidate) const {
    auto text = CString::from_string(candidate);
    if (!text) return err(Error::InvalidCandidate);
    return add_ice_candidate(text->c_str());
  }

  Stream<Result<String>> local_candidates() const {
    check_handle();
    return xpp::_::make_stream<Result<String>, _::Read<String>>(m_peer, m_peer->candidates);
  }

  /// Wait for ICE, DTLS and the SCTP association. Multiple waits may coexist.
  Promise<Result<void>> connected() const {
    if (!m_peer) return xpp::resolve(Result<void>(err, Error::Closed));
    auto peer = m_peer;
    return sync::_::wait_for<Result<void>>(
      [peer](sync::_::WaitList::Listener &listener,
             const PromiseContext        &cx) -> Option<Result<void>> {
        if (!peer->ready(cx)) return none;
        if (peer->closed) return Result<void>(err, peer->failure.unwrap_or(Error::Closed));
        if (peer->connected) return Result<void>(ok);
        peer->connections.listen(listener, cx);
        return none;
      });
  }

  /// Sending an OPEN is lazy. A cancelled opening closes its SCTP stream.
  Promise<Result<DataChannel>> open_channel(const char           *label,
                                            const ChannelOptions &options = {}) const {
    if (!m_peer) return xpp::resolve(Result<DataChannel>(err, Error::Closed));
    xDataChannelConf conf = {};
    if (!copy_text(conf.label, label) ||
        (options.protocol && !copy_text(conf.protocol, options.protocol)) ||
        (options.max_retransmits && options.max_packet_life_time_ms))
      return xpp::resolve(Result<DataChannel>(err, Error::InvalidArgument));
    conf.ordered              = options.ordered;
    conf.max_retransmits      = options.max_retransmits;
    conf.max_packet_life_time = options.max_packet_life_time_ms;
    return io::_::operation<Result<DataChannel>, _::Open>(m_peer, conf);
  }
  Promise<Result<DataChannel>> open_channel(const String         &label,
                                            const ChannelOptions &options = {}) const {
    auto text = CString::from_string(label);
    if (!text) return xpp::resolve(Result<DataChannel>(err, Error::InvalidArgument));
    return open_channel(text->c_str(), options);
  }

  Stream<Result<DataChannel>> incoming_channels() const {
    check_handle();
    using Pending = Arc<_::Channel>;
    auto peer     = m_peer;
    return xpp::_::make_stream<Result<Pending>, _::Read<Pending>>(peer, peer->incoming)
      .map([peer](Result<Pending> next) -> Result<DataChannel> {
        if (next.is_err()) return err(next.unwrap_err());
        return ok(DataChannel(peer, std::move(next).unwrap()));
      });
  }

  bool is_connected() const noexcept {
    return active() && m_peer->connected;
  }

  size_t max_message_size() const noexcept {
    return m_peer ? m_peer->max_message_size() : 0;
  }

  void close() const {
    if (m_peer) m_peer->dispose();
  }

private:
  explicit PeerConnection(Arc<_::Peer> peer) : m_peer(std::move(peer)) {}

  bool active() const noexcept {
    return m_peer && !m_peer->closed;
  }
  static bool valid_credential(const char *value) {
    return value && *value && std::strlen(value) <= XTURN_MAX_CREDENTIAL_LEN;
  }
  void check_handle() const {
    if (!m_peer) XPP_THROW_AS(std::logic_error, "PeerConnection was moved");
  }
  template <size_t N> static bool copy_text(char (&dst)[N], const char *src) {
    if (!src) return false;
    size_t len = std::strlen(src);
    if (len >= N || xpp::_::validate_utf8(reinterpret_cast<const uint8_t *>(src), len) != SIZE_MAX)
      return false;
    std::memcpy(dst, src, len + 1);
    return true;
  }

  Result<String> description(bool offer) const {
    if (!active()) return err(Error::Closed);
    if (m_peer->loop != xEventLoopCurrent()) return err(Error::InvalidState);
    auto *sdp = offer ? xPeerConnectionCreateOffer(m_peer->handle)
                      : xPeerConnectionCreateAnswer(m_peer->handle);
    if (!sdp) return err(Error::InvalidState);
    auto text = String::from_utf8(sdp);
    std::free(sdp);
    if (text.is_err()) return err(Error::InvalidDescription);
    return ok(std::move(text).unwrap());
  }

  Arc<_::Peer> m_peer;
};

} // namespace p2p
} // namespace xpp

#endif // XPP_P2P_PEER_CONNECTION_H
