/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * url.h - xpp::net::Url: RAII wrapper around xUrl.
 *
 * Url::parse() returns Result<Url, UrlParseError>. The destructor calls
 * xUrlFree. Each component is an owned, NUL-terminated copy of the original bytes.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_NET_URL_H
#define XPP_NET_URL_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/result.h>
#include <xpp/span.h>
#include <xpp/string.h>

#include <x/base/error.h>
#include <x/net/url.h>

namespace xpp {
namespace net {

/* ── UrlParseError ────────────────────────────────────────────────── */

/**
 * @brief Errors returned by Url::parse.
 *
 * Mirrors the granularity of Rust's url::ParseError (a subset — libx's
 * parser is a single-shot C function that reports xErrno_InvalidArg, so
 * we distinguish only what we can infer from the input).
 */
enum class UrlParseError : uint8_t {
  Empty,         ///< Input was NULL or empty.
  InvalidFormat, ///< Not a valid URL (missing scheme, host, or malformed).
};

/** @brief Return a human-readable description of a UrlParseError. */
inline const char *url_error_message(UrlParseError e) noexcept {
  switch (e) {
  case UrlParseError::Empty:
    return "empty URL string";
  case UrlParseError::InvalidFormat:
    return "invalid URL format";
  default:
    return "unknown URL parse error";
  }
}

/* ── Url ──────────────────────────────────────────────────────────── */

/**
 * @brief RAII wrapper around xUrl.
 *
 * Parses a URL string into its components (scheme, host, port, path,
 * query, fragment). The internal xUrl owns a copy of the input string;
 * ~Url() releases it via xUrlFree.
 *
 * Move-only.
 */
class Url {
public:
  /** @brief Parse a URL. Returns Err on invalid input. */
  static Result<Url, UrlParseError> parse(const char *raw) {
    if (raw == nullptr || *raw == '\0') {
      return Result<Url, UrlParseError>(xpp::err, UrlParseError::Empty);
    }
    Url u;
    if (xUrlParse(raw, &u.m_url) != xErrno_Ok)
      return Result<Url, UrlParseError>(xpp::err, UrlParseError::InvalidFormat);
    return Result<Url, UrlParseError>(xpp::ok, std::move(u));
  }

  /** @brief Parse raw bytes, excluding the terminator. Reject any embedded NUL. */
  static Result<Url, UrlParseError> parse(Span<const char> raw) {
    if (raw.empty()) return err(UrlParseError::Empty);
    if (!raw.data() || raw.size() == SIZE_MAX) return err(UrlParseError::InvalidFormat);
    auto text = CString::from_bytes(raw.data(), raw.size());
    if (!text) return err(UrlParseError::InvalidFormat);
    return parse(text->c_str());
  }

  /** @brief Parse the entire UTF-8 view. The input need only live through this call. */
  static Result<Url, UrlParseError> parse(Str raw) {
    return parse(
      Span<const char>(reinterpret_cast<const char *>(raw.as_bytes().data()), raw.len()));
  }

  /** @brief Parse a URL from an xpp::String. */
  static Result<Url, UrlParseError> parse(const String &raw) {
    return parse(raw.as_str());
  }

  Url() = default;

  ~Url() {
    if (m_url.raw_) xUrlFree(&m_url);
  }

  Url(Url &&o) noexcept : m_url(o.m_url) {
    o.m_url = xUrl{};
  }
  Url &operator=(Url &&o) noexcept {
    if (this != &o) {
      if (m_url.raw_) xUrlFree(&m_url);
      m_url   = o.m_url;
      o.m_url = xUrl{};
    }
    return *this;
  }
  Url(const Url &)            = delete;
  Url &operator=(const Url &) = delete;

  /* ── Accessors ─────────────────────────────────────────────────── */

  /** @brief URL scheme (e.g. "https"). */
  CString scheme() const {
    return component(m_url.scheme, m_url.scheme_len);
  }
  /** @brief User info (e.g. "user:pass"). */
  CString userinfo() const {
    return component(m_url.userinfo, m_url.userinfo_len);
  }
  /** @brief Hostname. */
  CString host() const {
    return component(m_url.host, m_url.host_len);
  }
  /** @brief Port as a string (e.g. "443"). */
  CString port() const {
    return component(m_url.port, m_url.port_len);
  }
  /** @brief URL path (e.g. "/api/v1"). */
  CString path() const {
    return component(m_url.path, m_url.path_len);
  }
  /** @brief Query string without '?' (e.g. "key=val"). */
  CString query() const {
    return component(m_url.query, m_url.query_len);
  }
  /** @brief Fragment without '#' (e.g. "section1"). */
  CString fragment() const {
    return component(m_url.fragment, m_url.fragment_len);
  }

  /** @brief Numeric port — explicit if present, else scheme default. */
  uint16_t port_num() const {
    return xUrlPort(&m_url);
  }

  /** @brief Borrow the native fields until this Url is moved, replaced or destroyed. */
  const xUrl &raw() const & {
    return m_url;
  }
  const xUrl &raw() const && = delete;

private:
  xUrl m_url{};

  static CString component(const char *data, size_t len) {
    // xUrl splits a C string into unterminated slices. They are NUL-free
    // but may contain bytes that are invalid UTF-8.
    return CString::from_bytes(data, len).unwrap();
  }
};

} // namespace net
} // namespace xpp

#endif // XPP_NET_URL_H
