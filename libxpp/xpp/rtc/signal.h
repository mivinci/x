/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_SIGNAL_H
#define XPP_RTC_SIGNAL_H

#include <cstdint>
#include <utility>

#include <xpp/rtc/types.h>
#include <xpp/string.h>

#include <x/rtc/peer_connection.h>

namespace xpp {
namespace rtc {

enum class SignalingMode {
  Trickle,
  Complete
};
enum class SignalingState {
  Stable,
  HaveLocalOffer,
  HaveRemoteOffer,
  Closed
};
enum class ConnectionState {
  New,
  Connecting,
  Connected,
  Disconnected,
  Failed,
  Closed
};

struct PeerState {
  uint64_t             version            = 0;
  uint64_t             generation         = 0;
  SignalingState       signaling          = SignalingState::Stable;
  IceState             ice                = IceState::New;
  ConnectionState      connection         = ConnectionState::New;
  bool                 negotiation_needed = false;
  bool                 gathering_done     = false;
  Option<SelectedPath> selected_path;
  Option<Error>        failure;
};

struct PeerStats {
  PeerState     state;
  IceStats      ice;
  uint64_t      association              = 0;
  uint64_t      dtls_authenticated_ns    = 0;
  uint64_t      sctp_connected_ns        = 0;
  uint64_t      sctp_packets_sent        = 0;
  uint64_t      sctp_retransmissions     = 0;
  uint64_t      received_messages        = 0;
  uint64_t      sent_messages            = 0;
  size_t        max_send_size            = 0;
  size_t        queued_incoming_bytes    = 0;
  size_t        queued_incoming_messages = 0;
  size_t        pending_send_bytes       = 0;
  size_t        pending_send_messages    = 0;
  Option<Error> last_restart_error;
};

/// A local preview can only be committed on the peer and revision that produced it.
struct SessionDescription {
  enum class Type {
    Offer,
    Answer
  };
  Type     type = Type::Offer;
  String   sdp;
  uint64_t negotiation = 0;
  String   mid;
  String   username_fragment;
};

/// Owned signaling value. Forward the offer's negotiation ID with its answer.
/// Preserve the username fragment when forwarding candidates across restarts.
class Signal {
public:
  enum class Kind {
    Offer,
    Answer,
    Candidate,
    EndOfCandidates
  };

  static Signal offer(String sdp, uint64_t negotiation = 0) {
    return Signal(Kind::Offer, std::move(sdp), {}, 0, {}, negotiation);
  }
  static Signal answer(String sdp, uint64_t negotiation = 0) {
    return Signal(Kind::Answer, std::move(sdp), {}, 0, {}, negotiation);
  }
  static Signal description(SessionDescription desc) {
    auto kind = desc.type == SessionDescription::Type::Offer ? Kind::Offer : Kind::Answer;
    return Signal(kind, std::move(desc.sdp), std::move(desc.mid), 0,
                  std::move(desc.username_fragment), desc.negotiation);
  }
  static Signal candidate(String value, String mid = {}, uint16_t index = 0, String ufrag = {},
                          uint64_t negotiation = 0) {
    auto kind = value.empty() ? Kind::EndOfCandidates : Kind::Candidate;
    return Signal(kind, std::move(value), std::move(mid), index, std::move(ufrag), negotiation);
  }
  static Signal end_of_candidates(String mid = {}, uint16_t index = 0, String ufrag = {},
                                  uint64_t negotiation = 0) {
    return candidate({}, std::move(mid), index, std::move(ufrag), negotiation);
  }

  Kind kind() const noexcept {
    return m_kind;
  }
  const String &data() const & {
    return m_value;
  }
  uint64_t negotiation() const noexcept {
    return m_negotiation;
  }
  const String &sdp() const & {
    return m_value;
  }
  const String &candidate() const & {
    return m_value;
  }
  const String &sdp_mid() const & {
    return m_mid;
  }
  uint16_t sdp_mline_index() const noexcept {
    return m_index;
  }
  const String &username_fragment() const & {
    return m_ufrag;
  }

private:
  friend Result<Signal> from_native(const xRtcSignal &);
  Signal(Kind kind, String value, String mid, uint16_t index, String ufrag, uint64_t negotiation)
      : m_kind(kind), m_value(std::move(value)), m_mid(std::move(mid)), m_index(index),
        m_ufrag(std::move(ufrag)), m_negotiation(negotiation) {}
  Kind     m_kind;
  String   m_value;
  String   m_mid;
  uint16_t m_index;
  String   m_ufrag;
  uint64_t m_negotiation;
};

inline Result<Signal> from_native(const xRtcSignal &native) {
  if (native.kind < xRtcSignalKind_Offer || native.kind > xRtcSignalKind_EndOfCandidates ||
      (!native.data && native.size))
    return err(error(ErrorKind::InvalidArgument));
  auto mid   = _::read_text(native.mid);
  auto ufrag = _::read_text(native.ufrag);
  auto value = String::from_utf8(native.data ? native.data : "", native.size);
  if (!mid || !ufrag || !value) return err(error(ErrorKind::InvalidArgument));
  return ok(Signal(static_cast<Signal::Kind>(native.kind), std::move(value).unwrap(),
                   std::move(mid).unwrap(), native.mline_index, std::move(ufrag).unwrap(),
                   native.negotiation));
}

namespace _ {

/// The result borrows value only until the synchronous C submission returns.
inline Result<xRtcSignal> signal_view(xRtcSignalKind kind, const String &value, const String &mid,
                                      uint16_t index, const String &ufrag, uint64_t negotiation) {
  if (!fits(mid, XRTC_MID_MAX) || !fits(ufrag, XRTC_ICE_CREDENTIAL_MAX))
    return err(error(ErrorKind::InvalidArgument));
  xRtcSignal out  = {};
  out.kind        = kind;
  out.data        = reinterpret_cast<const char *>(value.as_bytes().data());
  out.size        = value.len();
  out.mline_index = index;
  out.negotiation = negotiation;
  copy_text(out.mid, mid);
  copy_text(out.ufrag, ufrag);
  return ok(out);
}

} // namespace _
} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_SIGNAL_H
