/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * request.h - HTTP request value type + fluent builder.
 */

#ifndef XPP_HTTP_REQUEST_H
#define XPP_HTTP_REQUEST_H

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/http/body.h>
#include <xpp/http/header.h>
#include <xpp/http/method.h>
#include <xpp/http/version.h>
#include <xpp/option.h>
#include <xpp/pair.h>
#include <xpp/panic.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/task/scope.h>
#include <xpp/vec.h>

#include <x/http/client.h>
#include <x/http/field.h>

namespace xpp {
namespace http {

class Request;
class RequestBuilder;

namespace _ {

struct ServerHandler;
struct Submission;
template <class Handler> struct DispatchHandler;
Result<Request> make_request(xHttpCtx *ctx);

inline bool has_nul(const String &text) {
  return !text.empty() && std::memchr(text.as_bytes().data(), '\0', text.len());
}

inline bool valid_header(const String &key, const String &value) {
  return xHttpValidFieldName(reinterpret_cast<const char *>(key.as_bytes().data()), key.len()) &&
         xHttpValidFieldValue(reinterpret_cast<const char *>(value.as_bytes().data()), value.len());
}

inline bool insert_text_header(HeaderMap &headers, const char *key, const char *value) {
  if (!key || !value) return false;
  auto name  = String::from_utf8(key);
  auto field = String::from_utf8(value);
  if (!name || !field || !valid_header(*name, *field)) return false;
  headers.insert(std::move(*name), std::move(*field));
  return true;
}

// The C parsers deliver one header per line. Decode once into the destination
// builder, preserving duplicate values and their original order.
template <class Builder> bool parse_header_lines(Builder &builder, const char *p, size_t len) {
  if (!len) return true;
  if (!p || std::memchr(p, '\0', len)) return false;
  const char *end = p + len;
  while (p < end) {
    const char *line_end = p;
    while (line_end < end && *line_end != '\r' && *line_end != '\n')
      ++line_end;
    if (line_end == p) break;
    const char *colon = std::find(p, line_end, ':');
    if (colon != line_end) {
      const char *start = colon + 1;
      while (start < line_end && (*start == ' ' || *start == '\t'))
        ++start;
      auto key   = String::from_utf8(p, static_cast<size_t>(colon - p));
      auto value = String::from_utf8(start, static_cast<size_t>(line_end - start));
      if (key.is_err() || value.is_err()) return false;
      builder.header(std::move(*key), std::move(*value));
    }
    p = line_end;
    if (p < end && *p == '\r') ++p;
    if (p < end && *p == '\n') ++p;
  }
  return true;
}

} // namespace _

/**
 * @brief HTTP request value.
 *
 * A `Request` owns its method, URL, headers, and body. Bodies follow the
 * move-only `Body` semantics — use `body()` to borrow for streaming reads,
 * `into_body()` to take ownership for consumption.
 *
 * Usually constructed via `Request::builder()`:
 *
 * @code
 *   auto req = Request::builder()
 *                  .method(Method::Post)
 *                  .url("https://api.example.com")
 *                  .header("Content-Type", "application/json")
 *                  .body(R"({"k":"v"})")
 *                  .unwrap();
 * @endcode
 */
class Request {
public:
  Request()                               = default;
  Request(Request &&) noexcept            = default;
  Request &operator=(Request &&) noexcept = default;
  Request(const Request &)                = delete;
  Request &operator=(const Request &)     = delete;

  static RequestBuilder builder();

  /* ── Accessors ─────────────────────────────────────────────────── */

  Method::Value method() const noexcept {
    return m_method;
  }
  const String &url() const noexcept {
    return m_url;
  }
  const HeaderMap &headers() const noexcept {
    return m_headers;
  }

  /// Negotiated protocol for an incoming request, Unknown for local requests.
  Version::Value version() const noexcept {
    return m_version;
  }

  Body &body() noexcept {
    return m_body;
  }
  Body into_body() noexcept {
    return std::move(m_body);
  }
  bool has_body() const noexcept {
    return !m_body.is_empty();
  }

  /// Join work to this server request, including a producer that must run
  /// while its response body is being sent. Call from the request handler.
  task::Scope scope() const {
    XPP_IF_SOME(owner, m_owner) {
      return xpp::_::root_scope(*owner);
    }
    XPP_THROW_AS(std::logic_error, "request has no server task");
  }

  /* ── Path parameters (populated by the server's Router) ────────── */

  /**
   * @brief A path parameter captured by the router's pattern.
   *
   * Populated by `http::Router` during dispatch (server requests); empty
   * Option for client-built requests or unknown names. Middleware reads
   * parameters here — typed handler injection happens in parallel.
   *
   * @param name  Parameter name from the route pattern (`"/users/:id"` → "id").
   */
  Option<String> param(const char *name) const {
    for (auto &kv : m_path_params) {
      if (kv.first == name) return xpp::some(kv.second);
    }
    return none;
  }

private:
  friend class RequestBuilder;
  friend class Client;
  friend class ReverseProxy;
  template <class Handler> friend struct _::DispatchHandler;
  friend class Router;
  friend struct _::ServerHandler;
  friend struct _::Submission;
  friend Result<Request> _::make_request(xHttpCtx *ctx);

  void add_path_param(String name, String value) {
    m_path_params.push(xpp::make_pair(std::move(name), std::move(value)));
  }

  Method::Value                  m_method = Method::Get;
  String                         m_url;
  HeaderMap                      m_headers;
  Body                           m_body;
  Version::Value                 m_version    = Version::Unknown;
  xHttpVersion                   m_preference = xHttpVersion_Default;
  bool                           m_contended  = false;
  bool                           m_preserve_empty = false;
  uint64_t                       m_timeout_ms     = 0;
  Vec<Pair<String, String>>      m_path_params;
  Option<PromiseWaker>           m_owner;
};

/**
 * @brief Fluent builder for `Request`.
 *
 * Chain `method()` / `url()` / `header()` / auth helpers, then terminate
 * with a `body(...)` overload (or a convenience terminator like `get(url)`)
 * to produce a `Result<Request>`.
 *
 * The builder is move-only (carries `HeaderMap` + `Body` which are move-only).
 */
class RequestBuilder {
public:
  RequestBuilder()                                      = default;
  RequestBuilder(RequestBuilder &&) noexcept            = default;
  RequestBuilder &operator=(RequestBuilder &&) noexcept = default;
  RequestBuilder(const RequestBuilder &)                = delete;
  RequestBuilder &operator=(const RequestBuilder &)     = delete;

  /* ── Configurators ────────────────────────────────────────────── */

  RequestBuilder &method(Method::Value m) noexcept {
    m_method = m;
    return *this;
  }

  RequestBuilder &url(String u) {
    m_invalid_url = _::has_nul(u);
    m_url = std::move(u);
    return *this;
  }

  /// Copy the complete UTF-8 slice while the caller's storage is valid.
  RequestBuilder &url(Str u) {
    return url(u.to_string());
  }

  RequestBuilder &url(const char *u) {
    if (u) {
      auto parsed = String::from_utf8(u);
      XPP_IF_OK(text, parsed) {
        return url(std::move(*text));
      }
    }
    m_invalid_url = true;
    return *this;
  }

  RequestBuilder &header(String key, String value) {
    if (!_::valid_header(key, value)) m_invalid_header = true;
    m_headers.insert(std::move(key), std::move(value));
    return *this;
  }

  RequestBuilder &header(const char *key, const char *value) {
    if (!_::insert_text_header(m_headers, key, value)) m_invalid_header = true;
    return *this;
  }

  /// Transmit zero-length request values, including binary RPC metadata.
  /// By default an empty value just suppresses a client-wide default.
  RequestBuilder &preserve_empty_headers() noexcept {
    m_preserve_empty = true;
    return *this;
  }

  /**
   * @brief Set `Authorization: Bearer <token>`.
   *
   * Convenience for OAuth/JWT-style auth. No encoding is applied — the
   * token is inserted verbatim.
   */
  RequestBuilder &bearer_auth(String token) {
    String value = String::from_utf8("Bearer ").unwrap();
    value.push_str(token);
    return header(String::from_utf8("Authorization").unwrap(), std::move(value));
  }

  /**
   * @brief Set `Authorization: Basic <base64(user:pass)>`.
   *
   * Encodes the credentials with RFC 7617 base64. The caller does not
   * need to pre-encode.
   */
  RequestBuilder &basic_auth(String user, String password) {
    m_headers.insert(String::from_utf8("Authorization").unwrap(),
                     _::basic_auth_value(std::move(user), std::move(password)));
    return *this;
  }

  /* ── Protocol preference ──────────────────────────────────────── */

  RequestBuilder &http1_only() noexcept {
    m_preference = xHttpVersion_H1;
    return *this;
  }

  RequestBuilder &http2_prior_knowledge() noexcept {
    m_preference = xHttpVersion_H2C;
    return *this;
  }

  /// Limit the entire transfer, including queuing, even while the body
  /// reader is idle. Zero inherits the client setting.
  RequestBuilder &timeout(uint64_t ms) noexcept {
    m_timeout_ms = ms;
    return *this;
  }

  /// Prefer HTTP/3 for HTTPS, allowing fallback to HTTP/2 or HTTP/1.1.
  RequestBuilder &http3() noexcept {
    m_preference = xHttpVersion_H3;
    return *this;
  }

  /// Require HTTP/3 without an HTTP/2 or HTTP/1.1 fallback.
  RequestBuilder &http3_only() noexcept {
    m_preference = xHttpVersion_H3Only;
    return *this;
  }

  /* ── Body terminators (return Result<Request>) ─────────────────── */

  Result<Request> body(Body b) {
    if (m_invalid_url)
      return err(Error(Error::Kind::InvalidUrl, String::from_utf8("invalid request URL").unwrap()));
    if (m_invalid_header)
      return err(
        Error(Error::Kind::Protocol, String::from_utf8("invalid request header").unwrap()));
    Request r;
    r.m_method  = m_method;
    r.m_url     = std::move(m_url);
    r.m_headers = std::move(m_headers);
    r.m_body    = std::move(b);
    r.m_preference = m_preference;
    r.m_timeout_ms     = m_timeout_ms;
    r.m_preserve_empty = m_preserve_empty;
    return Result<Request>(xpp::ok, std::move(r));
  }

  Result<Request> body(Bytes bytes) {
    return body(Body::from(std::move(bytes)));
  }
  Result<Request> body(Vec<uint8_t> bytes) {
    return body(Body::from(std::move(bytes)));
  }
  Result<Request> body(String text) {
    return body(Body::from(std::move(text)));
  }
  Result<Request> body(const char *text) {
    XPP_ASSERT(text != nullptr, "RequestBuilder::body(nullptr)");
    return body(Body::from(text));
  }

  /// Empty body terminator — useful for GET / HEAD / DELETE.
  Result<Request> body() {
    return body(Body::empty());
  }

private:
  Method::Value m_method = Method::Get;
  bool          m_invalid_url    = false;
  bool          m_invalid_header = false;
  bool          m_preserve_empty = false;
  String        m_url;
  HeaderMap     m_headers;
  xHttpVersion  m_preference = xHttpVersion_Default;
  uint64_t      m_timeout_ms = 0;
};

inline RequestBuilder Request::builder() {
  return RequestBuilder();
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_REQUEST_H
