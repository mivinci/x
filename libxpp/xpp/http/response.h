/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * response.h - HTTP response value type + fluent builder.
 */

#ifndef XPP_HTTP_RESPONSE_H
#define XPP_HTTP_RESPONSE_H

#include <utility>

#include <xpp/http/body.h>
#include <xpp/http/header.h>
#include <xpp/http/status.h>
#include <xpp/http/trailers.h>
#include <xpp/http/version.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise/allocator.h>
#include <xpp/string.h>

#include <x/http/client.h>

namespace xpp {
namespace http {

class ResponseBuilder;
class Response;

namespace _ {

Result<Response> make_response(const xHttpCtx &ctx, bool error_for_status);

// A route can defer a protocol switch through the same middleware and
// asynchronous response path as a normal HTTP response.
struct Upgrade {
  enum class Mode {
    Hijack,
    Connect
  };
  explicit Upgrade(Mode mode = Mode::Hijack) : mode(mode) {}

  const Mode mode;
  using Owner                                = Own<Upgrade, xpp::_::PromiseNodeAllocator>;
  virtual ~Upgrade()                         = default;
  virtual Promise<void> start(xHttpCtx *ctx) = 0;
  static Response       response(Owner operation);
  static Owner          take(Response &response);
};

} // namespace _

/**
 * @brief HTTP response value.
 *
 * Owns status, headers, body, and (optionally) the final URL after redirects.
 *
 * Usually constructed via `Response::builder()`:
 *
 * @code
 *   Response r = Response::builder()
 *                   .status(StatusCode::Ok)
 *                   .header("Content-Type", "text/plain")
 *                   .body("hello")
 *                   .build();
 * @endcode
 *
 * Or via static convenience constructors:
 * @code
 *   Response r = Response::ok("hello");
 * @endcode
 */
class Response {
public:
  Response()                                = default;
  Response(Response &&) noexcept            = default;
  Response &operator=(Response &&) noexcept = default;
  Response(const Response &)                = delete;
  Response &operator=(const Response &)     = delete;

  static ResponseBuilder builder();

  /* ── Static convenience constructors ──────────────────────────── */
  /* Defined out-of-line below — they build through ResponseBuilder. */

  /// 200 OK with body.
  static Response ok(Body body);
  static Response ok(Bytes body);
  static Response ok(String body);
  static Response ok(const char *body);
  /// 200 OK, empty body.
  static Response ok();

  /// 201 Created with body.
  static Response created(Body body);
  static Response created(Bytes body);
  static Response created(String body);
  static Response created(const char *body);

  /// 204 No Content, empty body.
  static Response no_content();

  /// 400 Bad Request with body.
  static Response bad_request(Body body);
  static Response bad_request(Bytes body);
  static Response bad_request(String body);
  static Response bad_request(const char *body);

  /// 404 Not Found, empty body.
  static Response not_found();

  /// 500 Internal Server Error with body.
  static Response internal_server_error(Body body);
  static Response internal_server_error(Bytes body);
  static Response internal_server_error(String body);
  static Response internal_server_error(const char *body);

  /* ── Status line ──────────────────────────────────────────────── */

  StatusCode::Value status() const noexcept {
    return m_status;
  }
  uint16_t status_code() const noexcept {
    return static_cast<uint16_t>(m_status);
  }

  /// Negotiated protocol for a received response, Unknown for local responses.
  Version::Value version() const noexcept {
    return m_version;
  }

  /* ── Headers ──────────────────────────────────────────────────── */

  const HeaderMap &headers() const noexcept {
    return m_headers;
  }

  /// Case-insensitive header lookup. Returns None if absent.
  Option<const String &> header(const String &name) const {
    return m_headers.get(name);
  }
  Option<const String &> header(const char *name) const {
    return m_headers.get(name);
  }

  /// Inspect trailing fields after reading the response to a successful EOF.
  /// A response with no trailers or a pending transfer returns an empty map.
  const HeaderMap &trailers() const {
    XPP_IF_SOME(fields, m_trailers) {
      return fields->get();
    }
    return Trailers::empty();
  }

  /* ── Body ────────────────────────────────────────────────────── */

  Body &body() noexcept {
    return m_body;
  }
  Body into_body() noexcept {
    return std::move(m_body);
  }
  bool ends_on_shutdown() const noexcept {
    return m_end_on_shutdown;
  }
  bool has_body() const noexcept {
    return !m_body.is_empty();
  }

  /**
   * @brief Consume the body into a single `Bytes`.
   *
   * Convenience: equivalent to `into_body().bytes()`. The Response is
   * left with an empty body after this call.
   */
  Promise<http::Result<Bytes>> bytes();

  /**
   * @brief Consume the body and decode as UTF-8.
   *
   * Returns Err(http::Error{Kind::Body, ...}) if the body is not valid UTF-8.
   */
  Promise<http::Result<String>> text();

  /* ── Redirect tracking ────────────────────────────────────────── */

  /// Final URL after following redirects. None if no redirects occurred.
  const Option<String> &url() const noexcept {
    return m_final_url;
  }

private:
  friend class ResponseBuilder;
  friend class ReverseProxy;
  friend struct _::SendResult;
  friend struct _::StreamResponse;
  friend struct _::Upgrade;
  friend Result<Response> _::make_response(const xHttpCtx &ctx, bool error_for_status);
  _::Upgrade::Owner m_upgrade;

  StatusCode::Value m_status = StatusCode::Ok;
  Version::Value    m_version = Version::Unknown;
  HeaderMap         m_headers;
  Option<Trailers>  m_trailers;
  Body              m_body;
  Option<String>    m_final_url;
  bool              m_end_on_shutdown = false;
};

/**
 * @brief Fluent builder for `Response`.
 *
 * Unlike `RequestBuilder` (which returns `Result<Request>` from terminators
 * because future body sources may fail to construct), `ResponseBuilder`
 * returns `Response` directly — `Body::from` overloads used here cannot fail.
 */
class ResponseBuilder {
public:
  ResponseBuilder()                                       = default;
  ResponseBuilder(ResponseBuilder &&) noexcept            = default;
  ResponseBuilder &operator=(ResponseBuilder &&) noexcept = default;
  ResponseBuilder(const ResponseBuilder &)                = delete;
  ResponseBuilder &operator=(const ResponseBuilder &)     = delete;

  /* ── Configurators ────────────────────────────────────────────── */

  ResponseBuilder &status(StatusCode::Value code) noexcept {
    m_status = code;
    return *this;
  }

  ResponseBuilder &status(uint16_t code) noexcept {
    m_status = static_cast<StatusCode::Value>(code);
    return *this;
  }

  ResponseBuilder &header(String key, String value) {
    m_headers.insert(std::move(key), std::move(value));
    return *this;
  }

  ResponseBuilder &header(const char *key, const char *value) {
    XPP_ASSERT(key != nullptr && value != nullptr, "ResponseBuilder::header(nullptr)");
    m_headers.insert(String::from_utf8(key).unwrap(), String::from_utf8(value).unwrap());
    return *this;
  }

  /// Replace the complete set of initial fields.
  ResponseBuilder &headers(HeaderMap fields) {
    m_headers = std::move(fields);
    return *this;
  }

  /// Send final fields on HTTP/2, after the last body byte.
  ResponseBuilder &trailers(HeaderMap fields) {
    Trailers out;
    out.publish(std::move(fields));
    return trailers(std::move(out));
  }

  /// Allow a streaming producer to publish fields up to body completion.
  ResponseBuilder &trailers(Trailers fields) {
    m_trailers = std::move(fields);
    return *this;
  }

  /**
   * @brief Set the final URL after redirects (None for direct responses).
   *
   * `Client::send` records the effective request URL here. Server responses
   * typically leave it unset.
   */
  ResponseBuilder &url(String u) {
    m_final_url = xpp::some(std::move(u));
    return *this;
  }

  /// End a long-lived streaming response when the server starts draining.
  ResponseBuilder &end_on_shutdown() {
    m_end_on_shutdown = true;
    return *this;
  }

  /* ── Terminators ──────────────────────────────────────────────── */

  Response body(Body b) {
    Response r;
    r.m_status    = m_status;
    r.m_headers   = std::move(m_headers);
    r.m_trailers        = std::move(m_trailers);
    r.m_body      = std::move(b);
    r.m_final_url = std::move(m_final_url);
    r.m_end_on_shutdown = m_end_on_shutdown;
    return r;
  }

  Response body(Bytes bytes) {
    return body(Body::from(std::move(bytes)));
  }
  Response body(Vec<uint8_t> bytes) {
    return body(Body::from(std::move(bytes)));
  }
  Response body(String text) {
    return body(Body::from(std::move(text)));
  }
  Response body(const char *text) {
    XPP_ASSERT(text != nullptr, "ResponseBuilder::body(nullptr)");
    return body(Body::from(text));
  }

  Response body() {
    return body(Body::empty());
  }

private:
  StatusCode::Value m_status = StatusCode::Ok;
  HeaderMap         m_headers;
  Option<Trailers>  m_trailers;
  Option<String>    m_final_url;
  bool              m_end_on_shutdown = false;
};

inline Response _::Upgrade::response(Owner operation) {
  Response response;
  response.m_status =
    operation->mode == Mode::Connect ? StatusCode::Ok : StatusCode::SwitchingProtocols;
  response.m_upgrade = std::move(operation);
  return response;
}

inline _::Upgrade::Owner _::Upgrade::take(Response &response) {
  return std::move(response.m_upgrade);
}

inline ResponseBuilder Response::builder() {
  return ResponseBuilder();
}

/* ── Response static convenience constructors ──────────────────── */

inline Response Response::ok(Body body) {
  return builder().status(StatusCode::Ok).body(std::move(body));
}
inline Response Response::ok(Bytes body) {
  return builder().status(StatusCode::Ok).body(std::move(body));
}
inline Response Response::ok(String body) {
  return builder().status(StatusCode::Ok).body(std::move(body));
}
inline Response Response::ok(const char *body) {
  return builder().status(StatusCode::Ok).body(body);
}
inline Response Response::ok() {
  return builder().status(StatusCode::Ok).body();
}

inline Response Response::created(Body body) {
  return builder().status(StatusCode::Created).body(std::move(body));
}
inline Response Response::created(Bytes body) {
  return builder().status(StatusCode::Created).body(std::move(body));
}
inline Response Response::created(String body) {
  return builder().status(StatusCode::Created).body(std::move(body));
}
inline Response Response::created(const char *body) {
  return builder().status(StatusCode::Created).body(body);
}

inline Response Response::no_content() {
  return builder().status(StatusCode::NoContent).body();
}

inline Response Response::bad_request(Body body) {
  return builder().status(StatusCode::BadRequest).body(std::move(body));
}
inline Response Response::bad_request(Bytes body) {
  return builder().status(StatusCode::BadRequest).body(std::move(body));
}
inline Response Response::bad_request(String body) {
  return builder().status(StatusCode::BadRequest).body(std::move(body));
}
inline Response Response::bad_request(const char *body) {
  return builder().status(StatusCode::BadRequest).body(body);
}

inline Response Response::not_found() {
  return builder().status(StatusCode::NotFound).body();
}

inline Response Response::internal_server_error(Body body) {
  return builder().status(StatusCode::InternalServerError).body(std::move(body));
}
inline Response Response::internal_server_error(Bytes body) {
  return builder().status(StatusCode::InternalServerError).body(std::move(body));
}
inline Response Response::internal_server_error(String body) {
  return builder().status(StatusCode::InternalServerError).body(std::move(body));
}
inline Response Response::internal_server_error(const char *body) {
  return builder().status(StatusCode::InternalServerError).body(body);
}

/* ── Response::bytes() / text() — move body out and aggregate ──── */

inline Promise<http::Result<Bytes>> Response::bytes() {
  return into_body().bytes();
}

inline Promise<http::Result<String>> Response::text() {
  return into_body().text();
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_RESPONSE_H
