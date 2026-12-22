/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_P2P_MESSAGE_H
#define XPP_P2P_MESSAGE_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/result.h>
#include <xpp/string.h>

namespace xpp {
namespace p2p {

enum class Error {
  InvalidArgument,
  InvalidState,
  InvalidDescription,
  InvalidCandidate,
  InvalidText,
  Connect,
  Transport,
  Busy,
  Closed,
  TooLarge,
  QueueFull,
};

template <class T> using Result = xpp::Result<T, Error>;

/// Server strings are copied during PeerConnection::create(). Limits apply
/// to each channel. Empty messages also occupy a slot in the receive queue.
struct Options {
  const char *stun_server   = nullptr;
  const char *turn_server   = nullptr;
  const char *turn_username = nullptr;
  const char *turn_password = nullptr;
  bool        relay_only    = false;
  bool        enable_ipv6   = false;

  size_t max_message_bytes     = 65536;
  size_t max_buffered_bytes    = 256 * 1024;
  size_t max_incoming_messages = 128;
  size_t max_incoming_bytes    = 1024 * 1024;
};

/// A reliable ordered channel by default. Set at most one nonzero bound.
struct ChannelOptions {
  bool        ordered                 = true;
  uint16_t    max_retransmits         = 0;
  uint16_t    max_packet_life_time_ms = 0;
  const char *protocol                = nullptr;
};

namespace _ {
struct Channel;
}

class Message {
public:
  static Message text(String text) {
    return Message(true, Bytes::from(std::move(text)));
  }
  static Message text(const char *text) {
    return Message(true, Bytes::from(text));
  }
  static Message binary(Bytes data) {
    return Message(false, std::move(data));
  }

  bool is_text() const noexcept {
    return m_text;
  }
  const Bytes &data() const noexcept {
    return m_data;
  }

private:
  friend struct _::Channel;
  Message(bool text, Bytes data) : m_text(text), m_data(std::move(data)) {}
  bool  m_text;
  Bytes m_data;
};

} // namespace p2p
} // namespace xpp

#endif // XPP_P2P_MESSAGE_H
