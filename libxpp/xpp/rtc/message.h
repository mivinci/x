/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_RTC_MESSAGE_H
#define XPP_RTC_MESSAGE_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/bytes.h>
#include <xpp/string.h>

#include <x/rtc/peer_connection.h>

namespace xpp {
namespace rtc {

using ChannelId = xRtcChannelId;
using StreamId  = uint16_t;

enum class ChannelState {
  Connecting,
  Open,
  Closing,
  Closed,
  Failed
};

class Reliability {
public:
  enum class Kind {
    Reliable,
    MaxRetransmits,
    MaxLifetimeMs
  };

  static Reliability reliable() {
    return Reliability(Kind::Reliable, 0);
  }
  static Reliability max_retransmits(uint32_t n) {
    return Reliability(Kind::MaxRetransmits, n);
  }
  static Reliability max_lifetime_ms(uint32_t ms) {
    return Reliability(Kind::MaxLifetimeMs, ms);
  }
  Kind kind() const {
    return m_kind;
  }
  uint32_t value() const {
    return m_value;
  }

private:
  Reliability(Kind kind, uint32_t value) : m_kind(kind), m_value(value) {}
  Kind     m_kind;
  uint32_t m_value;
};

struct ChannelOptions {
  String      protocol;
  bool        ordered     = true;
  Reliability reliability = Reliability::reliable();
};

namespace _ {
struct PeerSession;
}

/// One owned application message. Empty text and empty binary have distinct PPIDs.
class Message {
public:
  static Message text(String value) {
    return Message(true, Bytes::from(std::move(value)));
  }
  static Message text(const char *value) {
    return Message(true, Bytes::from(value));
  }
  static Message binary(Bytes value) {
    return Message(false, std::move(value));
  }
  bool is_text() const noexcept {
    return m_text;
  }
  const Bytes &data() const noexcept {
    return m_data;
  }
  size_t size() const noexcept {
    return m_data.size();
  }

private:
  friend struct _::PeerSession;
  Message(bool text, Bytes value) : m_text(text), m_data(std::move(value)) {}
  bool  m_text;
  Bytes m_data;
};

} // namespace rtc
} // namespace xpp

#endif // XPP_RTC_MESSAGE_H
