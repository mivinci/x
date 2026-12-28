/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * addr.h - IPv4/IPv6 address and socket address types.
 *
 * Mirrors Rust's std::net::{IpAddr, Ipv4Addr, Ipv6Addr,
 * SocketAddr, SocketAddrV4, SocketAddrV6}. All trivially copyable
 * types store bytes in network byte order to match struct in_addr /
 * struct in6_addr layout.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_NET_ADDR_H
#define XPP_NET_ADDR_H

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <utility>

#include <xpp/enum.h>
#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>

#include <x/base/net_io.h>

namespace xpp {
namespace net {

/* ── AddrParseError ────────────────────────────────────────────────── */

/**
 * @brief Error type returned by address parsing functions.
 *
 * Each variant corresponds to a specific parse failure mode. Use
 * xpp::net::addr_error_message() to obtain a human-readable description.
 */
enum class AddrParseError : uint8_t {
  InvalidIpv4,   ///< IPv4 address could not be parsed.
  InvalidIpv6,   ///< IPv6 address could not be parsed.
  InvalidPort,   ///< Port number is malformed or out of range.
  InvalidFormat, ///< String does not match any recognized address format.
};

/** @brief Returns a human-readable description for an AddrParseError. */
inline const char *addr_error_message(AddrParseError e) noexcept {
  switch (e) {
  case AddrParseError::InvalidIpv4:
    return "invalid IPv4 address";
  case AddrParseError::InvalidIpv6:
    return "invalid IPv6 address";
  case AddrParseError::InvalidPort:
    return "invalid port number";
  case AddrParseError::InvalidFormat:
    return "invalid address format";
  default:
    return "unknown address error";
  }
}

namespace _ {

struct IpText {
  char data[INET6_ADDRSTRLEN];
};

inline Span<const char> address_text(Str text) {
  return Span<const char>(reinterpret_cast<const char *>(text.as_bytes().data()), text.len());
}

inline Result<uint16_t, AddrParseError> parse_port(const char *data, size_t len,
                                                   bool allow_leading_zeros = false) {
  if (!len) return err(AddrParseError::InvalidPort);
  size_t start = 0;
  if (allow_leading_zeros) {
    while (start < len && data[start] == '0')
      ++start;
    if (start == len) return ok(static_cast<uint16_t>(0));
  }
  if (len - start > 5) return err(AddrParseError::InvalidPort);
  uint32_t port = 0;
  for (size_t i = start; i < len; ++i) {
    if (data[i] < '0' || data[i] > '9') return err(AddrParseError::InvalidPort);
    port = port * 10 + static_cast<unsigned>(data[i] - '0');
  }
  if (port > UINT16_MAX) return err(AddrParseError::InvalidPort);
  return ok(static_cast<uint16_t>(port));
}

inline const char *format_ipv4(IpText &out, const uint8_t octets[4]) {
  struct in_addr in;
  memcpy(&in, octets, 4);
  return inet_ntop(AF_INET, &in, out.data, sizeof(out.data));
}

inline const char *format_ipv6(IpText &out, const uint8_t octets[16]) {
  struct in6_addr in;
  memcpy(&in, octets, 16);
  return inet_ntop(AF_INET6, &in, out.data, sizeof(out.data));
}

inline String format_socket(const char *ip, uint16_t port, bool ipv6) {
  XPP_ASSERT(ip, "inet_ntop failed to format the IP address");
  // INET6_ADDRSTRLEN includes the terminator. Allow brackets, a colon and five port digits.
  char text[INET6_ADDRSTRLEN + 8];
  int  len =
    std::snprintf(text, sizeof(text), ipv6 ? "[%s]:%u" : "%s:%u", ip, static_cast<unsigned>(port));
  XPP_ASSERT(len > 0 && static_cast<size_t>(len) < sizeof(text), "invalid socket address length");
  return String::from_utf8(text, static_cast<size_t>(len)).unwrap();
}

} // namespace _

/* ── Forward declarations ──────────────────────────────────────────── */

class Ipv6Addr;
class IpAddr;
class SocketAddrV4;
class SocketAddrV6;
class SocketAddr;

/* ── Ipv4Addr ──────────────────────────────────────────────────────── */

/**
 * @brief An IPv4 address.
 *
 * Stored internally as a 32-bit integer in network byte order.
 * Supports construction from octets, parsing from strings, and
 * classification predicates (loopback, multicast, private, etc.).
 *
 * All comparison operators are constexpr and noexcept.
 *
 * @see xpp::net::Ipv6Addr, xpp::net::IpAddr
 */
class Ipv4Addr {
public:
  /**
   * @brief Construct an Ipv4Addr from four octets.
   * @param a Most-significant octet.
   * @param b Second octet.
   * @param c Third octet.
   * @param d Least-significant octet.
   */
  static constexpr Ipv4Addr from(uint8_t a, uint8_t b, uint8_t c, uint8_t d) noexcept {
    return Ipv4Addr((static_cast<uint32_t>(a) << 24) | (static_cast<uint32_t>(b) << 16) |
                    (static_cast<uint32_t>(c) << 8) | static_cast<uint32_t>(d));
  }

  /** @brief Returns the loopback address (127.0.0.1). */
  static constexpr Ipv4Addr localhost() noexcept {
    return from(127, 0, 0, 1);
  }
  /** @brief Returns the unspecified address (0.0.0.0). */
  static constexpr Ipv4Addr unspecified() noexcept {
    return from(0, 0, 0, 0);
  }
  /** @brief Returns the broadcast address (255.255.255.255). */
  static constexpr Ipv4Addr broadcast() noexcept {
    return from(255, 255, 255, 255);
  }

  /**
   * @brief Construct an Ipv4Addr from a byte array.
   * @param o Pointer to 4 bytes in network byte order.
   */
  static constexpr Ipv4Addr from_octets(const uint8_t o[4]) noexcept {
    return from(o[0], o[1], o[2], o[3]);
  }

  /**
   * @brief Parse an Ipv4Addr from a dotted-decimal string ("192.168.1.1").
   * @param s The input span to parse.
   * @return The parsed address, or an AddrParseError.
   */
  static inline Result<Ipv4Addr, AddrParseError> parse(Span<const char> s) {
    if (s.is_empty() || !s.data())
      return Result<Ipv4Addr, AddrParseError>(err, AddrParseError::InvalidIpv4);
    char   buf[16];
    size_t len = s.size();
    if (len >= sizeof(buf) || memchr(s.data(), '\0', len))
      return Result<Ipv4Addr, AddrParseError>(err, AddrParseError::InvalidIpv4);
    memcpy(buf, s.data(), len);
    buf[len] = '\0';
    struct in_addr addr;
    if (inet_pton(AF_INET, buf, &addr) != 1)
      return Result<Ipv4Addr, AddrParseError>(err, AddrParseError::InvalidIpv4);
    const uint8_t *p = reinterpret_cast<const uint8_t *>(&addr);
    return Result<Ipv4Addr, AddrParseError>(ok, Ipv4Addr::from(p[0], p[1], p[2], p[3]));
  }

  /** @overload */
  static inline Result<Ipv4Addr, AddrParseError> parse(const char *s) {
    if (!s) return Result<Ipv4Addr, AddrParseError>(err, AddrParseError::InvalidIpv4);
    return parse(Span<const char>(s, strlen(s)));
  }

  /** @overload */
  static inline Result<Ipv4Addr, AddrParseError> parse(Str s) {
    return parse(_::address_text(s));
  }

  /** @overload */
  static inline Result<Ipv4Addr, AddrParseError> parse(const String &s) {
    return parse(s.as_str());
  }

  /** @brief Four octet representation of an Ipv4Addr. */
  struct Octets {
    uint8_t data[4];
  };

  /** @brief Returns the address as four octets. */
  constexpr Octets octets() const noexcept {
    return Octets{{static_cast<uint8_t>(m_addr >> 24), static_cast<uint8_t>(m_addr >> 16),
                   static_cast<uint8_t>(m_addr >> 8), static_cast<uint8_t>(m_addr)}};
  }

  /** @brief Access an individual octet by index (0 = most-significant). */
  constexpr uint8_t operator[](size_t i) const noexcept {
    return static_cast<uint8_t>(m_addr >> (24 - i * 8));
  }

  /** @brief Returns true if this is a loopback address (starts with 127). */
  constexpr bool is_loopback() const noexcept {
    return (m_addr >> 24) == 127;
  }
  /** @brief Returns true if this is the unspecified address (0.0.0.0). */
  constexpr bool is_unspecified() const noexcept {
    return m_addr == 0;
  }
  /** @brief Returns true if this is a multicast address (224.0.0.0 - 239.255.255.255). */
  constexpr bool is_multicast() const noexcept {
    return (m_addr >> 24) >= 224 && (m_addr >> 24) <= 239;
  }
  /** @brief Returns true if this is a link-local address (169.254.x.x). */
  constexpr bool is_link_local() const noexcept {
    return (m_addr >> 16) == (169 << 8 | 254);
  }
  /** @brief Returns true if this is the broadcast address (255.255.255.255). */
  constexpr bool is_broadcast() const noexcept {
    return m_addr == 0xFFFFFFFF;
  }
  /**
   * @brief Returns true if this is a private address.
   *
   * Recognizes class A (10.x.x.x), class B (172.16.x.x - 172.31.x.x),
   * and class C (192.168.x.x) private ranges.
   */
  constexpr bool is_private() const noexcept {
    return (m_addr >> 24) == 10 || ((m_addr >> 24) == 172 && ((m_addr >> 16) & 0xF0) == 16) ||
           ((m_addr >> 24) == 192 && ((m_addr >> 16) & 0xFF) == 168);
  }

  /**
   * @brief Map this Ipv4Addr to an IPv4-mapped Ipv6Addr (::ffff:a.b.c.d).
   * @see xpp::net::Ipv6Addr::is_ipv4_mapped()
   */
  inline Ipv6Addr to_ipv6_mapped() const noexcept;
  /**
   * @brief Convert this Ipv4Addr to an IPv4-compatible Ipv6Addr (::a.b.c.d).
   * @deprecated IPv4-compatible addresses have been deprecated by RFC 4291.
   */
  inline Ipv6Addr to_ipv6_compatible() const noexcept;

  /** @brief Returns the string representation ("a.b.c.d"). */
  inline String to_string() const {
    _::IpText text;
    return String::from_utf8(_::format_ipv4(text, octets().data)).unwrap();
  }

  constexpr bool operator==(Ipv4Addr o) const noexcept {
    return m_addr == o.m_addr;
  }
  constexpr bool operator!=(Ipv4Addr o) const noexcept {
    return m_addr != o.m_addr;
  }
  constexpr bool operator<(Ipv4Addr o) const noexcept {
    return m_addr < o.m_addr;
  }

private:
  uint32_t m_addr;

  explicit constexpr Ipv4Addr(uint32_t addr) noexcept : m_addr(addr) {}
};

/* ── Ipv6Addr ──────────────────────────────────────────────────────── */

/**
 * @brief An IPv6 address.
 *
 * Stored internally as 16 bytes. Supports construction from 16-bit
 * segments, parsing from strings, and classification predicates
 * (loopback, multicast, IPv4-mapped, etc.).
 *
 * @see xpp::net::Ipv4Addr, xpp::net::IpAddr
 */
class Ipv6Addr {
public:
  /**
   * @brief Construct an Ipv6Addr from eight 16-bit segments.
   * @param s0...s7 The eight segments in network byte order.
   */
  static constexpr Ipv6Addr from(uint16_t s0, uint16_t s1, uint16_t s2, uint16_t s3, uint16_t s4,
                                 uint16_t s5, uint16_t s6, uint16_t s7) noexcept {
    return Ipv6Addr(s0, s1, s2, s3, s4, s5, s6, s7);
  }

  /** @brief Returns the loopback address (::1). */
  static constexpr Ipv6Addr localhost() noexcept {
    return from(0, 0, 0, 0, 0, 0, 0, 1);
  }
  /** @brief Returns the unspecified address (::). */
  static constexpr Ipv6Addr unspecified() noexcept {
    return from(0, 0, 0, 0, 0, 0, 0, 0);
  }

  /**
   * @brief Parse an Ipv6Addr from a string ("::1", "fe80::1", etc.).
   * @param s The input span to parse.
   * @return The parsed address, or an AddrParseError.
   */
  static inline Result<Ipv6Addr, AddrParseError> parse(Span<const char> s) {
    if (s.is_empty() || !s.data())
      return Result<Ipv6Addr, AddrParseError>(err, AddrParseError::InvalidIpv6);
    char   buf[48];
    size_t len = s.size();
    if (len >= sizeof(buf) || memchr(s.data(), '\0', len))
      return Result<Ipv6Addr, AddrParseError>(err, AddrParseError::InvalidIpv6);
    memcpy(buf, s.data(), len);
    buf[len] = '\0';
    struct in6_addr addr;
    if (inet_pton(AF_INET6, buf, &addr) != 1)
      return Result<Ipv6Addr, AddrParseError>(err, AddrParseError::InvalidIpv6);
    return Result<Ipv6Addr, AddrParseError>(
      ok, Ipv6Addr(static_cast<uint16_t>((addr.s6_addr[0] << 8) | addr.s6_addr[1]),
                   static_cast<uint16_t>((addr.s6_addr[2] << 8) | addr.s6_addr[3]),
                   static_cast<uint16_t>((addr.s6_addr[4] << 8) | addr.s6_addr[5]),
                   static_cast<uint16_t>((addr.s6_addr[6] << 8) | addr.s6_addr[7]),
                   static_cast<uint16_t>((addr.s6_addr[8] << 8) | addr.s6_addr[9]),
                   static_cast<uint16_t>((addr.s6_addr[10] << 8) | addr.s6_addr[11]),
                   static_cast<uint16_t>((addr.s6_addr[12] << 8) | addr.s6_addr[13]),
                   static_cast<uint16_t>((addr.s6_addr[14] << 8) | addr.s6_addr[15])));
  }

  /** @overload */
  static inline Result<Ipv6Addr, AddrParseError> parse(const char *s) {
    if (!s) return Result<Ipv6Addr, AddrParseError>(err, AddrParseError::InvalidIpv6);
    return parse(Span<const char>(s, strlen(s)));
  }

  /** @overload */
  static inline Result<Ipv6Addr, AddrParseError> parse(Str s) {
    return parse(_::address_text(s));
  }

  /** @overload */
  static inline Result<Ipv6Addr, AddrParseError> parse(const String &s) {
    return parse(s.as_str());
  }

  /** @brief Eight 16-bit segment representation of an Ipv6Addr. */
  struct Segments {
    uint16_t data[8];
  };

  /** @brief Returns the address as eight 16-bit segments. */
  inline Segments segments() const noexcept {
    Segments segs;
    for (int i = 0; i < 8; ++i)
      segs.data[i] = static_cast<uint16_t>((m_octets[i * 2] << 8) | m_octets[i * 2 + 1]);
    return segs;
  }

  /** @brief 16-byte octet representation of an Ipv6Addr. */
  struct Octets {
    uint8_t data[16];
  };

  /** @brief Returns the address as 16 raw bytes. */
  constexpr Octets octets() const noexcept {
    return Octets{{m_octets[0], m_octets[1], m_octets[2], m_octets[3], m_octets[4], m_octets[5],
                   m_octets[6], m_octets[7], m_octets[8], m_octets[9], m_octets[10], m_octets[11],
                   m_octets[12], m_octets[13], m_octets[14], m_octets[15]}};
  }

  /** @brief Returns true if this is the loopback address (::1). */
  constexpr bool is_loopback() const noexcept {
    return m_octets[15] == 1 &&
           (m_octets[0] | m_octets[1] | m_octets[2] | m_octets[3] | m_octets[4] | m_octets[5] |
            m_octets[6] | m_octets[7] | m_octets[8] | m_octets[9] | m_octets[10] | m_octets[11] |
            m_octets[12] | m_octets[13] | m_octets[14]) == 0;
  }

  /** @brief Returns true if this is the unspecified address (::). */
  constexpr bool is_unspecified() const noexcept {
    return (m_octets[0] | m_octets[1] | m_octets[2] | m_octets[3] | m_octets[4] | m_octets[5] |
            m_octets[6] | m_octets[7] | m_octets[8] | m_octets[9] | m_octets[10] | m_octets[11] |
            m_octets[12] | m_octets[13] | m_octets[14] | m_octets[15]) == 0;
  }

  /** @brief Returns true if this is a multicast address (starts with ff). */
  constexpr bool is_multicast() const noexcept {
    return m_octets[0] == 0xFF;
  }

  /**
   * @brief Returns true if this is an IPv4-mapped IPv6 address (::ffff:0:0/96).
   * @see Ipv4Addr::to_ipv6_mapped()
   */
  constexpr bool is_ipv4_mapped() const noexcept {
    return m_octets[0] == 0 && m_octets[1] == 0 && m_octets[2] == 0 && m_octets[3] == 0 &&
           m_octets[4] == 0 && m_octets[5] == 0 && m_octets[6] == 0 && m_octets[7] == 0 &&
           m_octets[8] == 0 && m_octets[9] == 0 && m_octets[10] == 0xFF && m_octets[11] == 0xFF;
  }

  /**
   * @brief Extract the embedded Ipv4Addr from an IPv4-mapped address.
   * @return The Ipv4Addr, or none if this is not an IPv4-mapped address.
   */
  inline Option<Ipv4Addr> to_ipv4() const noexcept {
    if (!is_ipv4_mapped()) return none;
    return some(Ipv4Addr::from(m_octets[12], m_octets[13], m_octets[14], m_octets[15]));
  }

  /** @brief Returns the string representation. */
  inline String to_string() const {
    _::IpText text;
    return String::from_utf8(_::format_ipv6(text, m_octets)).unwrap();
  }

  bool operator==(Ipv6Addr o) const noexcept {
    return memcmp(m_octets, o.m_octets, 16) == 0;
  }
  bool operator!=(Ipv6Addr o) const noexcept {
    return !(*this == o);
  }
  bool operator<(Ipv6Addr o) const noexcept {
    return memcmp(m_octets, o.m_octets, 16) < 0;
  }

private:
  uint8_t m_octets[16];

  explicit constexpr Ipv6Addr(uint16_t s0, uint16_t s1, uint16_t s2, uint16_t s3, uint16_t s4,
                              uint16_t s5, uint16_t s6, uint16_t s7) noexcept
      : m_octets{static_cast<uint8_t>(s0 >> 8), static_cast<uint8_t>(s0),
                 static_cast<uint8_t>(s1 >> 8), static_cast<uint8_t>(s1),
                 static_cast<uint8_t>(s2 >> 8), static_cast<uint8_t>(s2),
                 static_cast<uint8_t>(s3 >> 8), static_cast<uint8_t>(s3),
                 static_cast<uint8_t>(s4 >> 8), static_cast<uint8_t>(s4),
                 static_cast<uint8_t>(s5 >> 8), static_cast<uint8_t>(s5),
                 static_cast<uint8_t>(s6 >> 8), static_cast<uint8_t>(s6),
                 static_cast<uint8_t>(s7 >> 8), static_cast<uint8_t>(s7)} {}

  friend class Ipv4Addr;
};

/* ── Ipv4Addr deferred methods ─────────────────────────────────────── */

inline Ipv6Addr Ipv4Addr::to_ipv6_mapped() const noexcept {
  return Ipv6Addr::from(0, 0, 0, 0, 0, 0xFFFF, static_cast<uint16_t>(m_addr >> 16),
                        static_cast<uint16_t>(m_addr));
}

inline Ipv6Addr Ipv4Addr::to_ipv6_compatible() const noexcept {
  return Ipv6Addr::from(0, 0, 0, 0, 0, 0, static_cast<uint16_t>(m_addr >> 16),
                        static_cast<uint16_t>(m_addr));
}

/* ── IpAddr ────────────────────────────────────────────────────────── */

/**
 * @brief An IP address, either IPv4 or IPv6.
 *
 * Wraps a Enum<Ipv4Addr, Ipv6Addr> for type-safe access.
 * Supports parsing from strings (tries IPv4 first, then IPv6).
 *
 * @see xpp::net::Ipv4Addr, xpp::net::Ipv6Addr
 */
class IpAddr {
public:
  /** @brief Construct an IpAddr from an Ipv4Addr. */
  static inline IpAddr from(Ipv4Addr addr) noexcept {
    return IpAddr(Enum<Ipv4Addr, Ipv6Addr>(addr));
  }
  /** @brief Construct an IpAddr from an Ipv6Addr. */
  static inline IpAddr from(Ipv6Addr addr) noexcept {
    return IpAddr(Enum<Ipv4Addr, Ipv6Addr>(addr));
  }

  /**
   * @brief Parse an IpAddr from a string.
   *
   * Tries IPv4 format first; falls back to IPv6 if IPv4 parse fails.
   * @param s The input span to parse.
   * @return The parsed address, or an AddrParseError.
   */
  static inline Result<IpAddr, AddrParseError> parse(Span<const char> s) {
    if (s.is_empty() || !s.data())
      return Result<IpAddr, AddrParseError>(err, AddrParseError::InvalidFormat);
    auto v4 = Ipv4Addr::parse(s);
    if (v4.is_ok()) return Result<IpAddr, AddrParseError>(ok, IpAddr::from(v4.unwrap()));
    auto v6 = Ipv6Addr::parse(s);
    if (v6.is_ok()) return Result<IpAddr, AddrParseError>(ok, IpAddr::from(v6.unwrap()));
    return Result<IpAddr, AddrParseError>(err, AddrParseError::InvalidFormat);
  }

  /** @overload */
  static inline Result<IpAddr, AddrParseError> parse(const char *s) {
    if (!s) return Result<IpAddr, AddrParseError>(err, AddrParseError::InvalidFormat);
    return parse(Span<const char>(s, strlen(s)));
  }

  /** @overload */
  static inline Result<IpAddr, AddrParseError> parse(Str s) {
    return parse(_::address_text(s));
  }

  /** @overload */
  static inline Result<IpAddr, AddrParseError> parse(const String &s) {
    return parse(s.as_str());
  }

  /** @brief Returns true if this holds an Ipv4Addr. */
  bool is_ipv4() const noexcept {
    return m_data.index() == 0;
  }
  /** @brief Returns true if this holds an Ipv6Addr. */
  bool is_ipv6() const noexcept {
    return m_data.index() == 1;
  }

  /** @brief Access as Ipv4Addr (panics if not IPv4). */
  Ipv4Addr &as_ipv4() {
    return m_data.get<Ipv4Addr>();
  }
  /** @brief Access as Ipv4Addr (panics if not IPv4). */
  const Ipv4Addr &as_ipv4() const {
    return m_data.get<Ipv4Addr>();
  }
  /** @brief Access as Ipv6Addr (panics if not IPv6). */
  Ipv6Addr &as_ipv6() {
    return m_data.get<Ipv6Addr>();
  }
  /** @brief Access as Ipv6Addr (panics if not IPv6). */
  const Ipv6Addr &as_ipv6() const {
    return m_data.get<Ipv6Addr>();
  }

  /** @brief Returns the Ipv4Addr if present, otherwise none. */
  Option<Ipv4Addr> ipv4() const {
    if (is_ipv4()) return some(m_data.get_unchecked<Ipv4Addr>());
    return none;
  }
  /** @brief Returns the Ipv6Addr if present, otherwise none. */
  Option<Ipv6Addr> ipv6() const {
    if (is_ipv6()) return some(m_data.get_unchecked<Ipv6Addr>());
    return none;
  }

  /** @brief Returns the string representation. */
  inline String to_string() const;

  bool operator==(const IpAddr &o) const noexcept {
    if (m_data.index() != o.m_data.index()) return false;
    return is_ipv4() ? as_ipv4() == o.as_ipv4() : as_ipv6() == o.as_ipv6();
  }
  bool operator!=(const IpAddr &o) const noexcept {
    return !(*this == o);
  }

private:
  Enum<Ipv4Addr, Ipv6Addr> m_data;

  explicit IpAddr(Enum<Ipv4Addr, Ipv6Addr> data) noexcept : m_data(std::move(data)) {}
};

namespace _ {

inline const char *format_ip(IpText &out, const IpAddr &addr) {
  return addr.is_ipv4() ? format_ipv4(out, addr.as_ipv4().octets().data)
                        : format_ipv6(out, addr.as_ipv6().octets().data);
}

} // namespace _

inline String IpAddr::to_string() const {
  _::IpText text;
  return String::from_utf8(_::format_ip(text, *this)).unwrap();
}

/* ── SocketAddrV4 ──────────────────────────────────────────────────── */

/**
 * @brief An IPv4 socket address (IP address + port number).
 *
 * Supports parsing from "a.b.c.d:port" strings.
 *
 * @see xpp::net::SocketAddrV6, xpp::net::SocketAddr
 */
class SocketAddrV4 {
public:
  /**
   * @brief Construct a SocketAddrV4 from an IP and port.
   * @param ip The IPv4 address.
   * @param port The port number.
   */
  static constexpr SocketAddrV4 from(Ipv4Addr ip, uint16_t port) noexcept {
    return SocketAddrV4(ip, port);
  }

  /**
   * @brief Parse a SocketAddrV4 from "a.b.c.d:port" format.
   * @param s The input span.
   * @return The parsed address, or an AddrParseError.
   */
  static inline Result<SocketAddrV4, AddrParseError> parse(Span<const char> s) {
    if (s.is_empty() || !s.data())
      return Result<SocketAddrV4, AddrParseError>(err, AddrParseError::InvalidFormat);
    const char *data  = s.data();
    size_t      len   = s.size();
    size_t      colon = len;
    for (size_t i = len; i > 0; --i) {
      size_t pos = i - 1;
      if (data[pos] == ':') {
        colon = pos;
        break;
      }
    }
    if (colon == len || colon == 0)
      return Result<SocketAddrV4, AddrParseError>(err, AddrParseError::InvalidFormat);

    auto ip = Ipv4Addr::parse(Span<const char>(data, colon));
    if (ip.is_err()) return Result<SocketAddrV4, AddrParseError>(err, AddrParseError::InvalidIpv4);

    auto port = _::parse_port(data + colon + 1, len - colon - 1);
    if (port.is_err()) return err(port.unwrap_err());
    return ok(SocketAddrV4::from(ip.unwrap(), port.unwrap()));
  }

  /** @overload */
  static inline Result<SocketAddrV4, AddrParseError> parse(const char *s) {
    if (!s) return Result<SocketAddrV4, AddrParseError>(err, AddrParseError::InvalidFormat);
    return parse(Span<const char>(s, strlen(s)));
  }
  /** @overload */
  static inline Result<SocketAddrV4, AddrParseError> parse(Str s) {
    return parse(_::address_text(s));
  }
  /** @overload */
  static inline Result<SocketAddrV4, AddrParseError> parse(const String &s) {
    return parse(s.as_str());
  }

  /** @brief Returns the IP address. */
  constexpr Ipv4Addr ip() const noexcept {
    return m_ip;
  }
  /** @brief Returns the port number. */
  constexpr uint16_t port() const noexcept {
    return m_port;
  }

  /** @brief Sets the IP address. */
  void set_ip(Ipv4Addr ip) noexcept {
    m_ip = ip;
  }
  /** @brief Sets the port number. */
  void set_port(uint16_t port) noexcept {
    m_port = port;
  }

  /** @brief Returns the string representation ("a.b.c.d:port"). */
  inline String to_string() const {
    _::IpText text;
    return _::format_socket(_::format_ipv4(text, m_ip.octets().data), m_port, false);
  }

  constexpr bool operator==(SocketAddrV4 o) const noexcept {
    return m_ip == o.m_ip && m_port == o.m_port;
  }
  constexpr bool operator!=(SocketAddrV4 o) const noexcept {
    return !(*this == o);
  }

private:
  Ipv4Addr m_ip;
  uint16_t m_port;

  constexpr SocketAddrV4(Ipv4Addr ip, uint16_t port) noexcept : m_ip(ip), m_port(port) {}
};

/* ── SocketAddrV6 ──────────────────────────────────────────────────── */

/**
 * @brief An IPv6 socket address (IP address + port + flowinfo + scope_id).
 *
 * Supports parsing from "[::1]:port" format.
 *
 * @see xpp::net::SocketAddrV4, xpp::net::SocketAddr
 */
class SocketAddrV6 {
public:
  /**
   * @brief Construct a SocketAddrV6.
   * @param ip The IPv6 address.
   * @param port The port number.
   * @param flowinfo The flow information.
   * @param scope_id The scope ID (interface index).
   */
  static constexpr SocketAddrV6 from(Ipv6Addr ip, uint16_t port, uint32_t flowinfo,
                                     uint32_t scope_id) noexcept {
    return SocketAddrV6(ip, port, flowinfo, scope_id);
  }

  /**
   * @brief Parse a SocketAddrV6 from "[::1]:port" format.
   * @param s The input span.
   * @return The parsed address, or an AddrParseError.
   */
  static inline Result<SocketAddrV6, AddrParseError> parse(Span<const char> s) {
    if (s.is_empty() || !s.data())
      return Result<SocketAddrV6, AddrParseError>(err, AddrParseError::InvalidFormat);
    const char *data = s.data();
    size_t      len  = s.size();
    if (len < 4 || data[0] != '[')
      return Result<SocketAddrV6, AddrParseError>(err, AddrParseError::InvalidFormat);

    size_t delim = len;
    for (size_t i = 1; i + 1 < len; ++i) {
      if (data[i] == ']' && data[i + 1] == ':') {
        delim = i;
        break;
      }
    }
    if (delim == len)
      return Result<SocketAddrV6, AddrParseError>(err, AddrParseError::InvalidFormat);

    auto ip = Ipv6Addr::parse(Span<const char>(data + 1, delim - 1));
    if (ip.is_err()) return Result<SocketAddrV6, AddrParseError>(err, AddrParseError::InvalidIpv6);

    auto port = _::parse_port(data + delim + 2, len - delim - 2);
    if (port.is_err()) return err(port.unwrap_err());
    return ok(SocketAddrV6::from(ip.unwrap(), port.unwrap(), 0, 0));
  }

  /** @overload */
  static inline Result<SocketAddrV6, AddrParseError> parse(const char *s) {
    if (!s) return Result<SocketAddrV6, AddrParseError>(err, AddrParseError::InvalidFormat);
    return parse(Span<const char>(s, strlen(s)));
  }
  /** @overload */
  static inline Result<SocketAddrV6, AddrParseError> parse(Str s) {
    return parse(_::address_text(s));
  }
  /** @overload */
  static inline Result<SocketAddrV6, AddrParseError> parse(const String &s) {
    return parse(s.as_str());
  }

  /** @brief Returns the IP address. */
  constexpr Ipv6Addr ip() const noexcept {
    return m_ip;
  }
  /** @brief Returns the port number. */
  constexpr uint16_t port() const noexcept {
    return m_port;
  }
  /** @brief Returns the flow information. */
  constexpr uint32_t flowinfo() const noexcept {
    return m_flowinfo;
  }
  /** @brief Returns the scope ID. */
  constexpr uint32_t scope_id() const noexcept {
    return m_scope_id;
  }

  void set_ip(Ipv6Addr ip) noexcept {
    m_ip = ip;
  }
  void set_port(uint16_t port) noexcept {
    m_port = port;
  }
  void set_flowinfo(uint32_t fi) noexcept {
    m_flowinfo = fi;
  }
  void set_scope_id(uint32_t sid) noexcept {
    m_scope_id = sid;
  }

  /** @brief Returns the string representation ("[::1]:port"). */
  inline String to_string() const {
    _::IpText text;
    return _::format_socket(_::format_ipv6(text, m_ip.octets().data), m_port, true);
  }

  bool operator==(SocketAddrV6 o) const noexcept {
    return m_ip == o.m_ip && m_port == o.m_port && m_flowinfo == o.m_flowinfo &&
           m_scope_id == o.m_scope_id;
  }
  bool operator!=(SocketAddrV6 o) const noexcept {
    return !(*this == o);
  }

private:
  Ipv6Addr m_ip;
  uint16_t m_port;
  uint32_t m_flowinfo;
  uint32_t m_scope_id;

  constexpr SocketAddrV6(Ipv6Addr ip, uint16_t port, uint32_t flowinfo, uint32_t scope_id) noexcept
      : m_ip(ip), m_port(port), m_flowinfo(flowinfo), m_scope_id(scope_id) {}
};

/* ── SocketAddr ────────────────────────────────────────────────────── */

/**
 * @brief A socket address, either IPv4 or IPv6.
 *
 * Wraps a Enum<SocketAddrV4, SocketAddrV6>. Supports parsing from
 * strings (bracketed IPv6 or plain IPv4 format), and conversion to/from
 * POSIX sockaddr structures.
 *
 * @see xpp::net::SocketAddrV4, xpp::net::SocketAddrV6
 */
class SocketAddr {
public:
  /** @brief Construct a SocketAddr from a SocketAddrV4. */
  static inline SocketAddr from(SocketAddrV4 addr) noexcept {
    return SocketAddr(Enum<SocketAddrV4, SocketAddrV6>(addr));
  }
  /** @brief Construct a SocketAddr from a SocketAddrV6. */
  static inline SocketAddr from(SocketAddrV6 addr) noexcept {
    return SocketAddr(Enum<SocketAddrV4, SocketAddrV6>(addr));
  }

  /**
   * @brief Returns an unspecified SocketAddr (IPv4 0.0.0.0:0).
   *
   * Useful as a placeholder or default value.
   */
  static inline SocketAddr unspecified() noexcept {
    return SocketAddr::from(SocketAddrV4::from(Ipv4Addr::unspecified(), 0));
  }

  /**
   * @brief Parse a SocketAddr from a string.
   *
   * If the string starts with '[', parses as bracketed IPv6 "[::1]:port".
   * Otherwise parses as "a.b.c.d:port" IPv4 format.
   *
   * @param s The input span.
   * @return The parsed address, or an AddrParseError.
   */
  static inline Result<SocketAddr, AddrParseError> parse(Span<const char> s) {
    if (s.is_empty() || !s.data())
      return Result<SocketAddr, AddrParseError>(err, AddrParseError::InvalidFormat);
    if (s.data()[0] == '[') {
      auto v6 = SocketAddrV6::parse(s);
      if (v6.is_ok()) return Result<SocketAddr, AddrParseError>(ok, SocketAddr::from(v6.unwrap()));
      return Result<SocketAddr, AddrParseError>(err, v6.unwrap_err());
    }
    auto v4 = SocketAddrV4::parse(s);
    if (v4.is_ok()) return Result<SocketAddr, AddrParseError>(ok, SocketAddr::from(v4.unwrap()));
    return Result<SocketAddr, AddrParseError>(err, v4.unwrap_err());
  }

  /** @overload */
  static inline Result<SocketAddr, AddrParseError> parse(const char *s) {
    if (!s) return Result<SocketAddr, AddrParseError>(err, AddrParseError::InvalidFormat);
    return parse(Span<const char>(s, strlen(s)));
  }
  /** @overload */
  static inline Result<SocketAddr, AddrParseError> parse(Str s) {
    return parse(_::address_text(s));
  }
  /** @overload */
  static inline Result<SocketAddr, AddrParseError> parse(const String &s) {
    return parse(s.as_str());
  }

  /** @brief Returns true if this holds a SocketAddrV4. */
  bool is_ipv4() const noexcept {
    return m_data.index() == 0;
  }
  /** @brief Returns true if this holds a SocketAddrV6. */
  bool is_ipv6() const noexcept {
    return m_data.index() == 1;
  }

  /** @brief Access as SocketAddrV4 (panics if not IPv4). */
  SocketAddrV4 &as_v4() {
    return m_data.get<SocketAddrV4>();
  }
  /** @brief Access as SocketAddrV4 (panics if not IPv4). */
  const SocketAddrV4 &as_v4() const {
    return m_data.get<SocketAddrV4>();
  }
  /** @brief Access as SocketAddrV6 (panics if not IPv6). */
  SocketAddrV6 &as_v6() {
    return m_data.get<SocketAddrV6>();
  }
  /** @brief Access as SocketAddrV6 (panics if not IPv6). */
  const SocketAddrV6 &as_v6() const {
    return m_data.get<SocketAddrV6>();
  }

  /** @brief Returns the IP address regardless of variant. */
  inline IpAddr ip() const;
  /** @brief Returns the port regardless of variant. */
  inline uint16_t port() const;

  /** @brief Returns the SocketAddrV4 if present, otherwise none. */
  Option<SocketAddrV4> v4() const {
    if (is_ipv4()) return some(m_data.get_unchecked<SocketAddrV4>());
    return none;
  }
  /** @brief Returns the SocketAddrV6 if present, otherwise none. */
  Option<SocketAddrV6> v6() const {
    if (is_ipv6()) return some(m_data.get_unchecked<SocketAddrV6>());
    return none;
  }

  /** @brief Returns the string representation. */
  inline String to_string() const {
    return is_ipv4() ? as_v4().to_string() : as_v6().to_string();
  }

  bool operator==(const SocketAddr &o) const noexcept {
    if (m_data.index() != o.m_data.index()) return false;
    return is_ipv4() ? as_v4() == o.as_v4() : as_v6() == o.as_v6();
  }
  bool operator!=(const SocketAddr &o) const noexcept {
    return !(*this == o);
  }

  /* sockaddr interop */

  /**
   * @brief Create a SocketAddr from a POSIX sockaddr structure.
   *
   * Handles AF_INET (sockaddr_in) and AF_INET6 (sockaddr_in6) families.
   * @param sa Pointer to the sockaddr.
   * @param len Length of the sockaddr structure.
   * @return The SocketAddr, or none if the family is unrecognized.
   */
  static inline Option<SocketAddr> from_sockaddr(const struct sockaddr *sa, socklen_t len);

  /**
   * @brief Write this SocketAddr into a sockaddr_storage structure.
   * @param out Destination sockaddr_storage (will be zeroed first).
   * @param out_len Receives the actual length written.
   */
  inline void to_sockaddr(struct sockaddr_storage *out, socklen_t *out_len) const;

private:
  Enum<SocketAddrV4, SocketAddrV6> m_data;

  explicit SocketAddr(Enum<SocketAddrV4, SocketAddrV6> data) noexcept : m_data(std::move(data)) {}
};

/* ── SocketAddr deferred methods ───────────────────────────────────── */

inline IpAddr SocketAddr::ip() const {
  return is_ipv4() ? IpAddr::from(as_v4().ip()) : IpAddr::from(as_v6().ip());
}

inline uint16_t SocketAddr::port() const {
  return is_ipv4() ? as_v4().port() : as_v6().port();
}

inline Option<SocketAddr> SocketAddr::from_sockaddr(const struct sockaddr *sa, socklen_t len) {
  if (sa->sa_family == AF_INET && len >= sizeof(struct sockaddr_in)) {
    auto          *in = reinterpret_cast<const struct sockaddr_in *>(sa);
    const uint8_t *p  = reinterpret_cast<const uint8_t *>(&in->sin_addr);
    return some(SocketAddr::from(
      SocketAddrV4::from(Ipv4Addr::from(p[0], p[1], p[2], p[3]), ntohs(in->sin_port))));
  }
  if (sa->sa_family == AF_INET6 && len >= sizeof(struct sockaddr_in6)) {
    auto *in6 = reinterpret_cast<const struct sockaddr_in6 *>(sa);
    return some(SocketAddr::from(SocketAddrV6::from(
      Ipv6Addr::from(
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[0] << 8) | in6->sin6_addr.s6_addr[1]),
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[2] << 8) | in6->sin6_addr.s6_addr[3]),
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[4] << 8) | in6->sin6_addr.s6_addr[5]),
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[6] << 8) | in6->sin6_addr.s6_addr[7]),
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[8] << 8) | in6->sin6_addr.s6_addr[9]),
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[10] << 8) | in6->sin6_addr.s6_addr[11]),
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[12] << 8) | in6->sin6_addr.s6_addr[13]),
        static_cast<uint16_t>((in6->sin6_addr.s6_addr[14] << 8) | in6->sin6_addr.s6_addr[15])),
      ntohs(in6->sin6_port), ntohl(in6->sin6_flowinfo), ntohl(in6->sin6_scope_id))));
  }
  return none;
}

inline void SocketAddr::to_sockaddr(struct sockaddr_storage *out, socklen_t *out_len) const {
  memset(out, 0, sizeof(*out));
  if (is_ipv4()) {
    auto    *in    = reinterpret_cast<struct sockaddr_in *>(out);
    Ipv4Addr ip    = as_v4().ip();
    in->sin_family = AF_INET;
    in->sin_port   = htons(as_v4().port());
    uint8_t *p     = reinterpret_cast<uint8_t *>(&in->sin_addr);
    p[0]           = static_cast<uint8_t>(ip[0]);
    p[1]           = static_cast<uint8_t>(ip[1]);
    p[2]           = static_cast<uint8_t>(ip[2]);
    p[3]           = static_cast<uint8_t>(ip[3]);
    *out_len       = sizeof(struct sockaddr_in);
  } else {
    auto    *in6       = reinterpret_cast<struct sockaddr_in6 *>(out);
    Ipv6Addr ip        = as_v6().ip();
    in6->sin6_family   = AF_INET6;
    in6->sin6_port     = htons(as_v6().port());
    in6->sin6_flowinfo = htonl(as_v6().flowinfo());
    in6->sin6_scope_id = htonl(as_v6().scope_id());
    memcpy(&in6->sin6_addr, &ip, 16);
    *out_len = sizeof(struct sockaddr_in6);
  }
}

/* ── Socket utility helpers ─────────────────────────────────────── */

/** @brief Get the local address of a socket fd. Returns none on error. */
inline Option<SocketAddr> sockname(int fd) noexcept {
  struct sockaddr_storage ss;
  socklen_t               len = sizeof(ss);
  if (xNetGetSockName(fd, reinterpret_cast<struct sockaddr *>(&ss), &len) != 0) return none;
  return SocketAddr::from_sockaddr(reinterpret_cast<struct sockaddr *>(&ss), len);
}

/** @brief Get the peer address of a socket fd. Returns none on error. */
inline Option<SocketAddr> peername(int fd) noexcept {
  struct sockaddr_storage ss;
  socklen_t               len = sizeof(ss);
  if (xNetGetPeerName(fd, reinterpret_cast<struct sockaddr *>(&ss), &len) != 0) return none;
  return SocketAddr::from_sockaddr(reinterpret_cast<struct sockaddr *>(&ss), len);
}

} // namespace net
} // namespace xpp

#endif // XPP_NET_ADDR_H
