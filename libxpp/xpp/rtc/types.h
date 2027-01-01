/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_TYPES_H
#define XPP_RTC_TYPES_H

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/net/addr.h>
#include <xpp/option.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/rtc/ice.h>

namespace xpp {
namespace rtc {

enum class ErrorKind {
  InvalidArgument,
  InvalidState,
  WrongLoop,
  Closed,
  Again,
  Busy,
  NoMemory,
  Connect,
  System,
  OfferCollision,
  TooLarge,
  QueueFull,
  Unsupported,
  Timeout,
  StaleSignal
};

/// The stage reporting a failure. Standalone ICE also uses Signaling when
/// applying a remote generation. None denotes a local or runtime error.
enum class Stage {
  None,
  Signaling,
  Ice,
  Dtls,
  Sctp,
  Channel
};

struct Error {
  Error(ErrorKind kind = ErrorKind::System, xErrno cause = xErrno_Ok, uint64_t generation = 0,
        Stage stage = Stage::None)
      : kind(kind), cause(cause), generation(generation), stage(stage) {}

  ErrorKind kind;
  xErrno    cause;
  uint64_t  generation;
  Stage     stage;
};

template <class T> using Result = xpp::Result<T, Error>;

inline Error error(ErrorKind kind, xErrno cause = xErrno_Ok, uint64_t generation = 0,
                   Stage stage = Stage::None) {
  return Error(kind, cause, generation, stage);
}

inline Error from_xerrno(xErrno cause, uint64_t generation = 0, Stage stage = Stage::None) {
  ErrorKind kind;
  switch (cause) {
  case xErrno_NotFound:
    kind = stage == Stage::Signaling ? ErrorKind::StaleSignal : ErrorKind::InvalidArgument;
    break;
  case xErrno_InvalidArg:
    kind = ErrorKind::InvalidArgument;
    break;
  case xErrno_InvalidState:
  case xErrno_AlreadyExists:
    kind = ErrorKind::InvalidState;
    break;
  case xErrno_InvalidContext:
    kind = ErrorKind::WrongLoop;
    break;
  case xErrno_Again:
    kind = ErrorKind::Again;
    break;
  case xErrno_Busy:
    kind = ErrorKind::Busy;
    break;
  case xErrno_NoMemory:
    kind = ErrorKind::NoMemory;
    break;
  case xErrno_Cancelled:
    kind = ErrorKind::Closed;
    break;
  case xErrno_NotSupported:
    kind = ErrorKind::Unsupported;
    break;
  case xErrno_Timeout:
    kind = ErrorKind::Timeout;
    break;
  default:
    kind = ErrorKind::System;
  }
  return error(kind, cause, generation, stage);
}

enum class IceRole {
  Controlling,
  Controlled
};
enum class IceCandidateType {
  Host,
  ServerReflexive,
  PeerReflexive,
  Relay,
  PredictedPort
};
enum class IcePolicy {
  All,
  DirectOnly,
  RelayOnly
};
enum class IceState {
  New,
  Checking,
  Connected,
  Completed,
  Failed,
  Closed
};
enum class IceMapping {
  Unknown,
  Consistent,
  Varies
};

struct IceServer {
  Vec<String> urls;
  String      username;
  String      password;
  /// Optional CA bundle for turns: URLs. Empty selects the system trust store.
  CString ca_file;
};

/// Optional IPv4 checks per ICE generation. Each zero disables that strategy.
/// Predictions use existing sockets before birthday checks.
struct IcePortStrategy {
  uint32_t predicted = 0;
  /// Negotiated extra sockets or checks (0–512), in batches of up to four.
  uint32_t birthday = 0;
};

/// The C birthday limit is applied separately to preserve the original C layout.
inline xRtcIcePortStrategy to_native(const IcePortStrategy &ports) {
  return {ports.predicted, 0};
}

struct IceOptions {
  Vec<IceServer> servers;
  IcePolicy      policy            = IcePolicy::All;
  bool           enable_ipv6       = true;
  bool           include_loopback  = false;
  size_t         gather_timeout_ms = 5000;
  size_t         check_timeout_ms  = 39500;
  /// Restrict host candidates to active loopback interfaces, including loopback by default.
  bool            loopback_only = false;
  IcePortStrategy ports;
};

struct Limits {
  /// Zero allows 100 pairs plus negotiated birthday checks. A positive value caps the total.
  size_t max_pairs             = 0;
  size_t max_datagram_size     = 1200;
  size_t queue_capacity        = 64;
  size_t max_incoming_bytes    = 1024 * 1024;
  size_t max_incoming_messages = 128;
  size_t max_channels          = 64;
  size_t max_message_size      = 262144;
  size_t max_buffered_bytes    = 1024 * 1024;
  size_t max_queued_messages   = 64;
  size_t max_pending_bytes     = 1024 * 1024;
  size_t max_pending_messages  = 128;
  size_t max_signals           = 256;
  size_t handshake_timeout_ms  = 10000;
};

inline Result<xRtcIceConfig> to_native(const IceOptions &options, const Limits &limits) {
  if (options.policy < IcePolicy::All || options.policy > IcePolicy::RelayOnly ||
      !options.gather_timeout_ms || options.gather_timeout_ms > UINT32_MAX ||
      !options.check_timeout_ms || options.check_timeout_ms > UINT32_MAX ||
      limits.max_pairs > UINT32_MAX || !limits.max_datagram_size ||
      limits.max_datagram_size > 65507 || !limits.queue_capacity ||
      limits.queue_capacity > UINT32_MAX || !limits.max_incoming_messages ||
      !limits.max_incoming_bytes || !limits.max_signals)
    return err(error(ErrorKind::InvalidArgument));
  xRtcIceConfig config     = {};
  config.gather_timeout_ms = static_cast<uint32_t>(options.gather_timeout_ms);
  config.check_timeout_ms  = static_cast<uint32_t>(options.check_timeout_ms);
  config.max_pairs         = static_cast<uint32_t>(limits.max_pairs);
  config.max_datagram_size = static_cast<uint32_t>(limits.max_datagram_size);
  config.queue_capacity    = static_cast<uint32_t>(limits.queue_capacity);
  config.policy            = static_cast<xRtcIcePolicy>(options.policy);
  return ok(config);
}

namespace _ {

inline bool valid_ip(const xRtcAddress &address) {
  if (address.family == 4) return !address.scope && address.ip[0] != 0 && address.ip[0] < 224;
  static const uint8_t zero[16] = {};
  return address.family == 6 && address.ip[0] != 0xff &&
         std::memcmp(address.ip, zero, sizeof(zero)) != 0;
}

inline bool valid_address(const xRtcAddress &address) {
  return address.port && valid_ip(address);
}

inline net::SocketAddr socket_address(const xRtcAddress &address) {
  if (address.family == 4)
    return net::SocketAddr::from(
      net::SocketAddrV4::from(net::Ipv4Addr::from_octets(address.ip), address.port));
  auto part = [&](size_t i) {
    return static_cast<uint16_t>(address.ip[i] << 8 | address.ip[i + 1]);
  };
  auto ip =
    net::Ipv6Addr::from(part(0), part(2), part(4), part(6), part(8), part(10), part(12), part(14));
  return net::SocketAddr::from(net::SocketAddrV6::from(ip, address.port, 0, address.scope));
}

inline xRtcAddress native_address(const net::SocketAddr &address) {
  xRtcAddress out = {};
  out.port        = address.port();
  if (address.is_ipv4()) {
    out.family = 4;
    std::memcpy(out.ip, address.as_v4().ip().octets().data, 4);
  } else {
    out.family = 6;
    out.scope  = address.as_v6().scope_id();
    std::memcpy(out.ip, address.as_v6().ip().octets().data, 16);
  }
  return out;
}

// Relay-only ICE conceals the mapped IP with an unspecified address on port 9.
inline bool valid_related(const xRtcAddress &address) {
  if (valid_address(address)) return true;
  static const uint8_t zero[16] = {};
  return (address.family == 4 || address.family == 6) && address.port == 9 && !address.scope &&
         std::memcmp(address.ip, zero, address.family == 4 ? 4 : 16) == 0;
}

inline bool fits(const String &value, size_t limit) {
  return value.len() <= limit &&
         (value.empty() || !std::memchr(value.as_bytes().data(), 0, value.len()));
}

template <size_t N> inline void copy_text(char (&out)[N], const String &value) {
  if (!value.empty()) std::memcpy(out, value.as_bytes().data(), value.len());
  out[value.len()] = 0;
}

template <size_t N> inline Result<String> read_text(const char (&text)[N]) {
  auto *end = static_cast<const char *>(std::memchr(text, 0, N));
  if (!end) return err(error(ErrorKind::InvalidArgument));
  auto value = String::from_utf8(text, static_cast<size_t>(end - text));
  if (!value) return err(error(ErrorKind::InvalidArgument));
  return ok(std::move(value).unwrap());
}

} // namespace _

inline Result<net::SocketAddr> from_native_address(const xRtcAddress &address) {
  if (!_::valid_address(address)) return err(error(ErrorKind::InvalidArgument));
  return ok(_::socket_address(address));
}

inline Result<xRtcAddress> to_native_address(const net::SocketAddr &address) {
  auto result = _::native_address(address);
  if (!_::valid_address(result)) return err(error(ErrorKind::InvalidArgument));
  return ok(result);
}

struct IceCandidate {
  net::SocketAddr  address     = net::SocketAddr::unspecified();
  net::SocketAddr  related     = net::SocketAddr::unspecified();
  bool             has_related = false;
  IceCandidateType type        = IceCandidateType::Host;
  uint32_t         priority    = 0;
  String           foundation;

  Result<void> validate() const {
    if (!_::valid_address(_::native_address(address)) || !priority || priority > INT32_MAX ||
        type < IceCandidateType::Host || type > IceCandidateType::PredictedPort ||
        !_::fits(foundation, XRTC_ICE_FOUNDATION_MAX) ||
        (has_related && !_::valid_related(_::native_address(related))))
      return err(error(ErrorKind::InvalidArgument));
    if (type == IceCandidateType::PredictedPort &&
        (!has_related || !address.is_ipv4() || !related.is_ipv4() ||
         address.as_v4().ip() != related.as_v4().ip() || address.port() < XRTC_ICE_HINT_PORT_MIN ||
         address.port() == related.port()))
      return err(error(ErrorKind::InvalidArgument));
    return ok;
  }
};

/// A varying mapping includes the first min(limit, 32) distinct ports in 1024..65535.
/// The stable peer samples any remaining ports on the same observed IPv4 address.
struct IceBirthday {
  net::SocketAddr address = net::SocketAddr::unspecified();
  IceMapping      mapping = IceMapping::Unknown;
  uint32_t        limit   = 0;
  Vec<uint16_t>   ports;
};

struct IceSignal {
  enum class Kind {
    Credentials,
    Candidate,
    End,
    Birthday
  };
  Kind         kind = Kind::End;
  String       ufrag;
  String       password;
  IceCandidate candidate;
  IceBirthday  birthday;
};

struct IcePath {
  uint64_t     generation = 0;
  uint32_t     endpoint   = 0;
  IceCandidate local;
  IceCandidate remote;
  size_t       max_datagram_size = 0;
};

using SelectedPath = IcePath;

struct IceStats {
  IceState        state             = IceState::New;
  IceRole         role              = IceRole::Controlling;
  uint64_t        generation        = 0;
  uint32_t        local_candidates  = 0;
  uint32_t        remote_candidates = 0;
  uint32_t        pairs             = 0;
  uint32_t        in_progress       = 0;
  uint32_t        checks_sent       = 0;
  uint32_t        retransmissions   = 0;
  uint32_t        mappings          = 0;
  uint32_t        consent_requests  = 0;
  uint32_t        consent_responses = 0;
  uint32_t        turn_refreshes    = 0;
  uint64_t        last_consent_lost = 0;
  IceMapping      mapping           = IceMapping::Unknown;
  bool            gathering_done    = false;
  bool            remote_done       = false;
  bool            write_blocked     = false;
  Option<IcePath> selected_path;
  Option<Error>   failure;
  size_t          gather_errors     = 0;
  size_t          dropped_datagrams = 0;
};

namespace _ {

inline void update_ice_stats(IceStats &stats, const xRtcIceStats &current) {
  stats.state             = static_cast<IceState>(current.state);
  stats.role              = static_cast<IceRole>(current.role);
  stats.generation        = current.generation;
  stats.local_candidates  = current.local_candidates;
  stats.remote_candidates = current.remote_candidates;
  stats.pairs             = current.pairs;
  stats.in_progress       = current.in_progress;
  stats.checks_sent       = current.checks_sent;
  stats.retransmissions   = current.retransmissions;
  stats.mappings          = current.mappings;
  stats.consent_requests  = current.consent_requests;
  stats.consent_responses = current.consent_responses;
  stats.turn_refreshes    = current.turn_refreshes;
  stats.last_consent_lost = current.last_consent_lost;
  stats.mapping           = static_cast<IceMapping>(current.mapping);
  stats.gathering_done    = current.gathering_done;
  stats.remote_done       = current.remote_done;
  stats.write_blocked     = current.write_blocked;
}

} // namespace _

inline xRtcIceCandidate to_native(const IceCandidate &candidate) {
  xRtcIceCandidate out = {};
  if (!candidate.validate()) return out;
  out.address = _::native_address(candidate.address);
  if (candidate.has_related) out.related = _::native_address(candidate.related);
  out.type     = static_cast<xRtcIceCandidateType>(candidate.type);
  out.priority = candidate.priority;
  _::copy_text(out.foundation, candidate.foundation);
  return out;
}

inline Result<IceCandidate> from_native(const xRtcIceCandidate &candidate) {
  IceCandidate result;
  auto         address    = from_native_address(candidate.address);
  auto         foundation = _::read_text(candidate.foundation);
  if (!address || !foundation) return err(error(ErrorKind::InvalidArgument));
  result.address    = address.unwrap();
  result.type       = static_cast<IceCandidateType>(candidate.type);
  result.priority   = candidate.priority;
  result.foundation = std::move(foundation).unwrap();
  if (candidate.related.port) {
    if (!_::valid_related(candidate.related)) return err(error(ErrorKind::InvalidArgument));
    result.has_related = true;
    result.related     = _::socket_address(candidate.related);
  }
  if (!result.validate()) return err(error(ErrorKind::InvalidArgument));
  return ok(std::move(result));
}

inline Result<xRtcIceSignal> to_native(const IceSignal &signal) {
  if (signal.kind < IceSignal::Kind::Credentials || signal.kind > IceSignal::Kind::Birthday ||
      !_::fits(signal.ufrag, XRTC_ICE_CREDENTIAL_MAX) ||
      !_::fits(signal.password, XRTC_ICE_CREDENTIAL_MAX))
    return err(error(ErrorKind::InvalidArgument));
  xRtcIceSignal out = {};
  out.kind          = static_cast<xRtcIceSignalKind>(signal.kind);
  _::copy_text(out.ufrag, signal.ufrag);
  if (signal.kind == IceSignal::Kind::Credentials) _::copy_text(out.password, signal.password);
  if (signal.kind == IceSignal::Kind::Candidate) {
    out.candidate = to_native(signal.candidate);
    if (!out.candidate.priority) return err(error(ErrorKind::InvalidArgument));
  } else if (signal.kind == IceSignal::Kind::Birthday) {
    const auto &offer  = signal.birthday;
    bool        varies = offer.mapping == IceMapping::Varies;
    auto        count  = std::min<uint32_t>(offer.limit, XRTC_ICE_BIRTHDAY_INLINE_MAX);
    if (!offer.limit || offer.limit > XRTC_ICE_BIRTHDAY_MAX ||
        (!varies && offer.mapping != IceMapping::Consistent) ||
        offer.ports.len() != (varies ? count : 0) || !offer.address.is_ipv4())
      return err(error(ErrorKind::InvalidArgument));
    out.birthday         = xRtcIceBirthday{};
    out.birthday.address = _::native_address(offer.address);
    out.birthday.count   = static_cast<uint8_t>(count);
    out.birthday.varies  = varies;
    if (offer.limit > count) out.birthday.extended_limit = static_cast<uint16_t>(offer.limit);
    for (size_t i = 0; i < offer.ports.len(); ++i)
      out.birthday.ports[i] = offer.ports[i];
    if (!_::valid_address(out.birthday.address) || !xRtcIceBirthdayPortsValid(&out.birthday))
      return err(error(ErrorKind::InvalidArgument));
  }
  return ok(out);
}

inline Result<IceSignal> from_native(const xRtcIceSignal &signal) {
  if (signal.kind < xRtcIceSignalKind_Credentials || signal.kind > xRtcIceSignalKind_Birthday)
    return err(error(ErrorKind::InvalidArgument));
  auto ufrag = _::read_text(signal.ufrag);
  if (!ufrag) return err(ufrag.unwrap_err());
  IceSignal result;
  result.kind  = static_cast<IceSignal::Kind>(signal.kind);
  result.ufrag = std::move(ufrag).unwrap();
  if (result.kind == IceSignal::Kind::Credentials) {
    auto password = _::read_text(signal.password);
    if (!password) return err(password.unwrap_err());
    result.password = std::move(password).unwrap();
  } else if (result.kind == IceSignal::Kind::Candidate) {
    auto candidate = from_native(signal.candidate);
    if (!candidate) return err(candidate.unwrap_err());
    result.candidate = std::move(candidate).unwrap();
  } else if (result.kind == IceSignal::Kind::Birthday) {
    const auto &offer   = signal.birthday;
    auto        address = from_native_address(offer.address);
    if (!address || !address->is_ipv4() || !xRtcIceBirthdayPortsValid(&offer))
      return err(error(ErrorKind::InvalidArgument));
    result.birthday.address = address.unwrap();
    result.birthday.mapping = offer.varies ? IceMapping::Varies : IceMapping::Consistent;
    result.birthday.limit   = xRtcIceBirthdayLimit(&offer);
    if (offer.varies) {
      if (!result.birthday.ports.try_reserve(offer.count)) return err(error(ErrorKind::NoMemory));
      for (uint8_t i = 0; i < offer.count; ++i)
        result.birthday.ports.push(offer.ports[i]);
    }
  }
  return ok(std::move(result));
}

inline Result<IcePath> from_native(const xRtcIcePath &path) {
  auto local  = from_native(path.local);
  auto remote = from_native(path.remote);
  if (!local || !remote) return err(error(ErrorKind::InvalidArgument));
  IcePath result;
  result.generation        = path.generation;
  result.endpoint          = path.endpoint;
  result.local             = std::move(local).unwrap();
  result.remote            = std::move(remote).unwrap();
  result.max_datagram_size = path.max_datagram_size;
  return ok(std::move(result));
}

struct IceUrl {
  enum class Scheme {
    Stun,
    Turn
  };
  Scheme   scheme = Scheme::Stun;
  bool     stream = false;
  bool     tls    = false;
  String   host;
  uint16_t port = 3478;
};

inline Result<IceUrl> parse_ice_url(const String &url) {
  auto   invalid = error(ErrorKind::InvalidArgument);
  String text;
  if (!text.try_reserve(url.len())) return err(error(ErrorKind::NoMemory));
  for (uint8_t c : url.as_bytes()) {
    if (c <= 32 || c >= 127) return err(invalid);
    text.push(c >= 'A' && c <= 'Z' ? c - 'A' + 'a' : c);
  }

  IceUrl result;
  result.tls = text.starts_with("turns:");
  if (result.tls || text.starts_with("turn:"))
    result.scheme = IceUrl::Scheme::Turn;
  else if (!text.starts_with("stun:"))
    return err(invalid);
  result.stream = result.tls;
  result.port   = result.tls ? 5349 : 3478;
  size_t begin  = result.tls ? 6 : 5;
  size_t end    = text.len();
  XPP_IF_SOME(query, text.find("?")) {
    if (result.scheme != IceUrl::Scheme::Turn) return err(invalid);
    end            = *query;
    auto transport = text.substr(end);
    if (transport == "?transport=tcp")
      result.stream = true;
    else if (!(transport == "?transport=udp") || result.tls)
      return err(invalid);
  }
  if (end <= begin) return err(invalid);
  auto   bytes = text.as_bytes();
  size_t port  = begin;
  if (bytes[begin] == '[') {
    auto close = text.find("]");
    if (!close || close.unwrap() >= end) return err(invalid);
    result.host = text.substr(begin + 1, close.unwrap() - begin - 1);
    if (!net::Ipv6Addr::parse(result.host)) return err(invalid);
    port = close.unwrap() + 1;
  } else {
    size_t label = 0;
    while (port < end && bytes[port] != ':') {
      uint8_t c = bytes[port++];
      if (c == '.') {
        if (!label || bytes[port - 2] == '-') return err(invalid);
        label = 0;
        continue;
      }
      if (!(c >= 'a' && c <= 'z') && !(c >= '0' && c <= '9') && !(c == '-' && label))
        return err(invalid);
      if (++label > 63) return err(invalid);
    }
    if (port == begin || port - begin > 254 || bytes[port - 1] == '-') return err(invalid);
    result.host = text.substr(begin, port - begin);
  }
  if (port < end) {
    if (bytes[port] != ':') return err(invalid);
    auto number = net::_::parse_port(reinterpret_cast<const char *>(bytes.data()) + port + 1,
                                     end - port - 1, true);
    if (!number || !number.unwrap()) return err(invalid);
    result.port = number.unwrap();
  }
  return ok(std::move(result));
}

} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_TYPES_H
