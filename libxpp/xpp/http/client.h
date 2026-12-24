/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * client.h — xpp::http::Client + ClientBuilder.
 *
 * Wraps libx/x/http/client.h's `xHttpClient` C API. `Client::send(Request)`
 * returns `Promise<http::Result<Response>>` — the push-based C callbacks
 * (`on_response` / `on_data` / `on_done`) are bridged to the pull-based
 * `Body` via a single buffered chunk or a bounded channel (SendAdapter).
 *
 * Mirrors reqwest::Client / hyper::Client. C++11-compatible. Header-only.
 */

#ifndef XPP_HTTP_CLIENT_H
#define XPP_HTTP_CLIENT_H

#include <atomic>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/c_string.h>
#include <xpp/http/body.h>
#include <xpp/http/error.h>
#include <xpp/http/header.h>
#include <xpp/http/method.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/status.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sys/internal.h>
#include <xpp/task/spawn.h>
#include <xpp/vec.h>

#include <x/base/error.h>  // xErrno
#include <x/http/client.h> // libx C API

namespace xpp {
namespace http {

namespace _ {

// libcurl removes socket watches and timers during cleanup. Close it while
// the loop backend still exists, even when a Client outlives its WaitScope.
struct ClientImpl : xpp::_::LoopTask {
  explicit ClientImpl(const xHttpClientConf &conf) : loop(xEventLoopCurrent()) {
    if (!loop) return;
    const auto &owner = xpp::_::LoopState::get(loop);
    if (owner->stopping()) return;
    handle = xHttpClientCreate(&conf);
    if (!handle) return;
    cancel = [](LoopTask *task) { static_cast<ClientImpl *>(task)->close(); };
    owner->track(this);
  }

  ~ClientImpl() {
    close();
  }

  void close() {
    if (!handle) return;
    xListDel(this);
    auto client       = handle;
    handle            = nullptr;
    const bool rebind = loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(loop);
    xHttpClientDestroy(client);
    if (rebind) xEventLoopLeave();
  }

  xEventLoop  loop;
  xHttpClient handle = nullptr;
  bool        error_for_status = true;
};

/// Accept a Body directly, or wrap convertible types via Body::from.
inline Body to_body(Body b) {
  return b;
}
template <class B> inline Body to_body(B &&b) {
  return Body::from(std::forward<B>(b));
}

} // namespace _

class ClientBuilder;

/**
 * @brief HTTP client wrapping libx's `xHttpClient`.
 *
 * A `Client` owns a curl multi handle bound to the current `EventLoop`.
 * Keep the client on its owning thread. Requests share the client's
 * redirect policy, timeouts, proxy and TLS settings. Headers set on
 * `RequestBuilder` override the corresponding default headers.
 *
 * Move-only. `Client::builder()` is the construction entry point.
 */
class Client {
public:
  Client()                              = default;
  Client(Client &&) noexcept            = default;
  Client &operator=(Client &&) noexcept = default;
  Client(const Client &)                = delete;
  Client &operator=(const Client &)     = delete;

  /** @brief Entry point for fluent construction. */
  static ClientBuilder builder();

  /// Strict HTTP/3 capability of the linked libcurl and its compile-time API.
  static bool supports_http3() noexcept {
    return xHttpClientSupportsHttp3() != 0;
  }

  /// Whether the client can submit requests on the current event loop.
  bool is_active() const noexcept {
    return m_client && m_client->handle && m_client->loop == xEventLoopCurrent();
  }

  /**
   * @brief Send a fully-constructed `Request` asynchronously.
   *
   * Returns a `Promise` that resolves on the first body chunk or on
   * completion for a bodyless response. `Ok(Response)` holds a streamed
   * `Body`, or `Err(http::Error)` for transport failures before headers
   * (connect/DNS/timeout) and, by default, 4xx/5xx statuses. A stream
   * opens a bounded queue on demand. Read it via `Response::bytes()` /
   * `text()` / `body().read()`. If the transfer fails mid-body, the body
   * read reports the error (instead of a truncated EOF).
   *
   * Channel request bodies stream until the final sender closes. Dropping
   * the pending send or an unfinished response body cancels the transfer
   * on the client's event loop.
   */
  Promise<http::Result<Response>> send(Request req);

  /* ── Convenience methods (delegate to send) ───────────────────────
   * Each accepts a URL as String, const char*, or std::string_view
   * (when available) — resolved via RequestBuilder::url overloads. */

  /** @brief GET @p url (no body). */
  template <class Url> Promise<http::Result<Response>> get(Url &&url) {
    return simple(Method::Get, std::forward<Url>(url), Body::empty());
  }

  /** @brief POST @p url, empty body. */
  template <class Url> Promise<http::Result<Response>> post(Url &&url) {
    return simple(Method::Post, std::forward<Url>(url), Body::empty());
  }
  /** @brief POST to @p url with a buffered or streaming @p body. */
  template <class Url, class B> Promise<http::Result<Response>> post(Url &&url, B &&body) {
    return simple(Method::Post, std::forward<Url>(url), _::to_body(std::forward<B>(body)));
  }

  /** @brief PUT @p url, empty body. */
  template <class Url> Promise<http::Result<Response>> put(Url &&url) {
    return simple(Method::Put, std::forward<Url>(url), Body::empty());
  }
  /** @brief PUT @p url with @p body. */
  template <class Url, class B> Promise<http::Result<Response>> put(Url &&url, B &&body) {
    return simple(Method::Put, std::forward<Url>(url), _::to_body(std::forward<B>(body)));
  }

  /**
   * @brief DELETE @p url (no body).
   *
   * Named `del` — `delete` is a C++ keyword.
   */
  template <class Url> Promise<http::Result<Response>> del(Url &&url) {
    return simple(Method::Delete, std::forward<Url>(url), Body::empty());
  }

  /** @brief PATCH @p url, empty body. */
  template <class Url> Promise<http::Result<Response>> patch(Url &&url) {
    return simple(Method::Patch, std::forward<Url>(url), Body::empty());
  }
  /** @brief PATCH @p url with @p body. */
  template <class Url, class B> Promise<http::Result<Response>> patch(Url &&url, B &&body) {
    return simple(Method::Patch, std::forward<Url>(url), _::to_body(std::forward<B>(body)));
  }

  /** @brief HEAD @p url (no body). */
  template <class Url> Promise<http::Result<Response>> head(Url &&url) {
    return simple(Method::Head, std::forward<Url>(url), Body::empty());
  }

private:
  template <class Url>
  Promise<http::Result<Response>> simple(Method::Value m, Url &&url, Body body) {
    auto req = Request::builder().method(m).url(std::forward<Url>(url)).body(std::move(body));
    if (req.is_err())
      return xpp::resolve(http::Result<Response>(xpp::err, std::move(req).unwrap_err()));
    return send(std::move(req).unwrap());
  }

  friend class ClientBuilder;
  Client(Own<_::ClientImpl> c, HeaderMap defaults)
      : m_client(std::move(c)), m_default_headers(std::move(defaults)) {}

  Own<_::ClientImpl> m_client;
  HeaderMap          m_default_headers;
};

/**
 * @brief Fluent builder for `Client`.
 *
 * Chain configurators, then call `build()` to get `Result<Client>`.
 *
 * @code
 *   auto client = xpp::http::Client::builder()
 *                   .timeout(30000)
 *                   .user_agent("myapp/1.0")
 *                   .build()
 *                   .unwrap();
 * @endcode
 */
class ClientBuilder {
public:
  ClientBuilder()                                 = default;
  ClientBuilder(ClientBuilder &&) noexcept        = default;
  ClientBuilder &operator=(ClientBuilder &&)      = default;
  ClientBuilder(const ClientBuilder &)            = delete;
  ClientBuilder &operator=(const ClientBuilder &) = delete;

  /* ── Timeouts (milliseconds) ──────────────────────────────────── */

  /** @brief Total transfer timeout per request in ms. 0 = no limit. */
  ClientBuilder &timeout(uint64_t ms) {
    m_timeout_ms = static_cast<long>(ms);
    return *this;
  }

  /** @brief Connect-phase-only timeout in ms. 0 = default (~300s). */
  ClientBuilder &connect_timeout(uint64_t ms) {
    m_connect_timeout_ms = static_cast<long>(ms);
    return *this;
  }

  /**
   * @brief Read timeout (time between body chunks) in ms.
   *
   * The transfer aborts if no response body bytes arrive for this long
   * (idle detection, implemented with an event-loop timer in libx — curl's
   * CURLOPT_LOW_SPEED_TIME is unreliable for mid-transfer stalls). 0 = off.
   */
  ClientBuilder &read_timeout(uint64_t ms) {
    m_read_timeout_ms = static_cast<long>(ms);
    return *this;
  }

  /* ── Redirects ────────────────────────────────────────────────── */

  /// Disable to receive 4xx/5xx responses with their headers and streaming bodies.
  ClientBuilder &error_for_status(bool enabled) {
    m_error_for_status = enabled;
    return *this;
  }

  /** @brief Set the redirect policy. 0 = never follow, non-zero = follow. */
  ClientBuilder &redirect(int policy) {
    m_follow_location = (policy != 0) ? 1 : 0;
    return *this;
  }

  /** @brief Max redirects to follow. Zero selects the default limit of ten. */
  ClientBuilder &max_redirects(long n) {
    m_max_redirects = n;
    return *this;
  }

  /* ── Identity / proxy ──────────────────────────────────────────── */

  /** @brief Default `User-Agent` header for all requests. */
  ClientBuilder &user_agent(String ua) {
    m_user_agent = ua.empty() ? Vec<char>() : xpp::_::copy_c_string(ua);
    return *this;
  }
  ClientBuilder &user_agent(const char *ua) {
    if (ua) m_user_agent = *ua ? xpp::_::copy_c_string(ua) : Vec<char>();
    return *this;
  }

  /** @brief Proxy URL (e.g. "http://host:port", "socks5://host:port"). */
  ClientBuilder &proxy(String url) {
    m_proxy = url.empty() ? Vec<char>() : xpp::_::copy_c_string(url);
    return *this;
  }
  ClientBuilder &proxy(const char *url) {
    if (url) m_proxy = *url ? xpp::_::copy_c_string(url) : Vec<char>();
    return *this;
  }

  /** @brief Comma-separated host patterns that bypass the proxy. */
  ClientBuilder &no_proxy(String hosts) {
    m_no_proxy = hosts.empty() ? Vec<char>() : xpp::_::copy_c_string(hosts);
    return *this;
  }
  ClientBuilder &no_proxy(const char *hosts) {
    if (hosts) m_no_proxy = *hosts ? xpp::_::copy_c_string(hosts) : Vec<char>();
    return *this;
  }

  /* ── Headers ──────────────────────────────────────────────────── */

  /** @brief Add a default header applied to every request. */
  ClientBuilder &header(String key, String value) {
    if (_::has_nul(key) || _::has_nul(value)) m_invalid_header = true;
    m_default_headers.insert(std::move(key), std::move(value));
    return *this;
  }
  ClientBuilder &header(const char *key, const char *value) {
    if (!_::insert_text_header(m_default_headers, key, value)) m_invalid_header = true;
    return *this;
  }

  /** @brief Set `Authorization: Bearer <token>` default header. */
  ClientBuilder &bearer_auth(String token) {
    String v = String::from_utf8("Bearer ").unwrap();
    v.push_str(token);
    return header(String::from_utf8("Authorization").unwrap(), std::move(v));
  }

  /** @brief Set `Authorization: Basic <base64(user:pass)>` default header. */
  ClientBuilder &basic_auth(String user, String password) {
    m_default_headers.insert(String::from_utf8("Authorization").unwrap(),
                             _::basic_auth_value(std::move(user), std::move(password)));
    return *this;
  }

  /* ── TLS ──────────────────────────────────────────────────────── */

  /**
   * @brief Skip TLS certificate verification.
   *
   * Dangerous — only use in tests / dev. Sets `tls.skip_verify = 1`.
   */
  ClientBuilder &danger_accept_invalid_certs(bool skip = true) {
    m_tls_skip_verify = skip ? 1 : 0;
    return *this;
  }

  /** @brief CA cert file path for TLS verification. */
  ClientBuilder &tls(String ca_path) {
    m_tls_ca = ca_path.empty() ? Vec<char>() : xpp::_::copy_c_string(ca_path);
    return *this;
  }

  /* ── HTTP version ─────────────────────────────────────────────── */

  /** @brief Force HTTP/1.1 only (no H2 negotiation). */
  ClientBuilder &http1_only() {
    m_http_version = xHttpVersion_H1;
    return *this;
  }

  /** @brief Force HTTP/2 with prior knowledge (no ALPN). */
  ClientBuilder &http2_prior_knowledge() {
    m_http_version = xHttpVersion_H2C;
    return *this;
  }

  /// Prefer HTTP/3 for HTTPS, allowing fallback to HTTP/2 or HTTP/1.1.
  ClientBuilder &http3() {
    m_http_version = xHttpVersion_H3;
    return *this;
  }

  /// Require HTTP/3. Requests can override this with http1_only().
  ClientBuilder &http3_only() {
    m_http_version = xHttpVersion_H3Only;
    return *this;
  }

  /* ── Termination ──────────────────────────────────────────────── */

  /**
   * @brief Construct the `Client`.
   *
   * Returns `Err` if `xHttpClientCreate` fails (no current EventLoop,
   * OOM, or curl_multi_init failure).
   */
  http::Result<Client> build() {
    if (m_invalid_header)
      return err(
        Error(Error::Kind::Protocol, String::from_utf8("invalid default header").unwrap()));
    xHttpClientConf conf = {};

    conf.follow_location    = m_follow_location;
    conf.max_redirects      = m_max_redirects;
    conf.timeout_ms         = m_timeout_ms;
    conf.connect_timeout_ms = m_connect_timeout_ms;
    conf.read_timeout_ms    = m_read_timeout_ms;

    conf.user_agent   = m_user_agent.data();
    conf.proxy        = m_proxy.data();
    conf.no_proxy     = m_no_proxy.data();
    conf.http_version = m_http_version;

    // TLS
    xTlsConf    tls_conf = {};
    if (m_tls_skip_verify || !m_tls_ca.empty()) {
      tls_conf.skip_verify = m_tls_skip_verify;
      tls_conf.ca          = m_tls_ca.data();
      conf.tls             = &tls_conf;
    }

    HeaderMap          defaults = m_default_headers;
    Own<_::ClientImpl> c(new _::ClientImpl(conf));
    c->error_for_status = m_error_for_status;
    if (!c->handle) {
      return http::Result<Client>(
        xpp::err,
        Error(Error::Kind::Connect, String::from_utf8("xHttpClientCreate failed").unwrap()));
    }
    return http::Result<Client>(xpp::ok, Client(std::move(c), std::move(defaults)));
  }

private:
  long         m_timeout_ms         = 0;
  long         m_connect_timeout_ms = 0;
  long         m_read_timeout_ms    = 0;
  int          m_follow_location    = 1;
  bool         m_error_for_status   = true;
  long         m_max_redirects      = 10;
  bool         m_invalid_header     = false;
  Vec<char>    m_user_agent;
  Vec<char>    m_proxy;
  Vec<char>    m_no_proxy;
  Vec<char>    m_tls_ca;
  int          m_tls_skip_verify = 0;
  xHttpVersion m_http_version    = xHttpVersion_Default;
  HeaderMap    m_default_headers;
};

inline ClientBuilder Client::builder() {
  return ClientBuilder();
}

/* ── Internal: SendAdapter + C callback trampolines ─────────────── */

namespace _ {

// One owner-loop task fills an upload buffer. The curl callback only
// copies ready bytes, and can ask for more without blocking the loop.
struct ClientUpload {
  ClientUpload(xHttpClient client, void *arg, Body input, Arc<BodyProducer> producer)
      : client(client), arg(arg), input(std::move(input)), producer(std::move(producer)) {}

  size_t read(char *dst, size_t capacity) {
    if (failed) return X_HTTP_READ_ABORT;
    if (buffer.pos == buffer.end) {
      if (eof) return 0;
      paused = true;
      return X_HTTP_READ_PAUSE;
    }
    const auto available = buffer.end - buffer.pos;
    const auto n         = available < capacity ? available : capacity;
    std::memcpy(dst, buffer.data + buffer.pos, n);
    buffer.pos += n;
    if (buffer.pos == buffer.end && !eof) waiter.wake();
    return n;
  }

  void fill(const PromiseContext &cx) {
    if (buffer.pos != buffer.end || eof || failed) return;
    // A pending read may still point into the free tail. Recycle the
    // array only after the entire buffer has been filled and consumed.
    if (buffer.end == sizeof(buffer.data)) buffer.pos = buffer.end = 0;
    while (buffer.end < sizeof(buffer.data)) {
      auto n = pending.read(cx, input, buffer.data + buffer.end, sizeof(buffer.data) - buffer.end);
      if (!client || !n) return; // on_drain may have destroyed the client.
      const auto &count = n.unwrap();
      if (!count || !*count) {
        failed = count.is_err();
        eof    = !failed;
        return;
      }
      buffer.end += *count;
    }
  }

  xHttpClient       client;
  void             *arg;
  Body              input;
  Arc<BodyProducer>  producer;
  io::_::Buffer     buffer;
  io::_::PendingIo  pending;
  bool              paused = false;
  bool              eof    = false;
  bool              failed = false;
  AtomicPromiseWaker waiter;
};

struct UploadDriver final : xpp::_::PromiseNode<void> {
  explicit UploadDriver(const Arc<ClientUpload> &upload)
      : upload(Arc<ClientUpload>::downgrade(upload)) {}

  Option<Void> poll(const PromiseContext &cx) override {
    auto  active = upload.upgrade();
    auto *state  = active.as_deref();
    if (!state || !state->client) return Void{};
    // A queued first poll may be ahead of the cancellation callback.
    if (state->producer->state.load(std::memory_order_acquire) != BodyProducer::Active)
      return Void{};
    state->waiter.register_by_ref(cx.waker());
    try {
      state->fill(cx);
    } catch (...) {
      state->failed = true;
    }
    if (!state->client) return Void{};
    if (state->paused && (state->buffer.pos != state->buffer.end || state->eof || state->failed)) {
      state->paused = false;
      if (xHttpClientResumeUpload(state->client, state->arg) != xErrno_Ok && state->client)
        xHttpClientCancel(state->client, state->arg);
    }
    return none;
  }

  ArcWeak<ClientUpload> upload;
};

struct SendResult final : xpp::_::PromiseNode<Result<Response>> {
  SendResult(Arc<BodyProducer> producer, Promise<Result<Response>> result)
      : consumer(BodyConsumer(std::move(producer))),
        result(xpp::_::_extract_node(std::move(result))) {}

  Option<Result<Response>> poll(const PromiseContext &cx) override {
    auto response = result->poll(cx);
    if (!response) return none;
    if (response.unwrap().is_ok()) {
      auto        &producer = *consumer.unwrap().producer;
      auto        &body     = response.unwrap().unwrap().body();
      sys::_::Lock guard(producer.mutex);
      body = producer.input.take_body();
      if (!producer.input.finished) body.m_consumer = std::move(consumer);
    }
    consumer = none;
    result.reset();
    return response;
  }

  Option<BodyConsumer>                     consumer;
  xpp::_::OwnPromiseNode<Result<Response>> result;
};

/**
 * @brief Per-request state held by `Client::send`.
 *
 * `on_response` publishes the response metadata. SendResult attaches the
 * incoming body on consumption. `on_done` records any transfer failure
 * before releasing the sender and any pending resume callback.
 *
 * Ownership transfers from Client::send to on_done after submission.
 */
struct SendAdapter {
  SendAdapter(xHttpClient client, const xpp::_::LoopRef &owner)
      : client(client), producer(Arc<BodyProducer>::make(owner, &SendAdapter::cancel, this)) {}

  Promise<Result<Response>> response() {
    auto pr  = xpp::_::manual_promise<Result<Response>>(&producer->owner);
    resolver = std::move(pr.second);
    return io::_::operation<Result<Response>, SendResult>(producer, std::move(pr.first));
  }

  xpp::Result<Void, sync::mpsc::TrySendError<Bytes>> push(Bytes chunk) {
    auto &input = producer->input;
    // Once the owner has seen the queue, only it can touch the sender.
    // The reader takes the other half and uses the channel's own synchronization.
    if (streaming) return input.tx.unwrap().try_send(std::move(chunk));
    sys::_::Lock guard(producer->mutex);
    auto         sent = input.push(std::move(chunk));
    streaming         = input.tx.is_some();
    return sent;
  }

  ~SendAdapter() {
    producer->state.store(BodyProducer::Done, std::memory_order_release);
    sys::_::Lock guard(producer->mutex);
    producer->input.finish();
  }

  static void cancel(void *arg) {
    xHttpClientCancel(static_cast<SendAdapter *>(arg)->client, arg);
  }

  xHttpClient               client;
  Arc<BodyProducer>         producer;
  Option<Arc<ClientUpload>> upload;
  // Only a paused transfer needs a resume token. The owner loop retires
  // it on replay or completion, including when the client is destroyed.
  struct PausedRequest {
    xHttpClient client;
    void       *arg;
  };
  Option<Arc<PausedRequest>> paused;
  Option<PromiseResolver<http::Result<Response>>> resolver;
  bool                                            error_for_status = true;
  bool               discard_body = false; // error response — drop body data
  bool               streaming    = false;
  // Request body pulled by libcurl's read callback (on_read).
  Bytes  req_body;         // moved in by Client::send() when non-empty
  size_t req_body_off = 0; // read cursor — on_read advances it
  bool   headers_done = false;
};

/// Portable memmem: find @p needle in [hay, hay+hlen). Returns a pointer
/// into @p hay, or NULL. (memmem is not standard C — glibc needs
/// _GNU_SOURCE and Windows lacks it entirely.)
inline const char *find_bytes(const char *hay, size_t hlen, const char *needle, size_t nlen) {
  if (!hay || nlen == 0 || nlen > hlen) return nullptr;
  for (size_t i = 0; i + nlen <= hlen; ++i) {
    size_t j = 0;
    while (j < nlen && hay[i + j] == needle[j])
      ++j;
    if (j == nlen) return hay + i;
  }
  return nullptr;
}

// Skip intermediate responses and write directly into the final response.
inline bool parse_raw_headers(ResponseBuilder &builder, const char *raw, size_t len) {
  if (!raw || len == 0) return true;

  const char *end = raw + len;

  // With redirects followed (CURLOPT_FOLLOWLOCATION), libcurl invokes the
  // header callback once per response in the chain, so the buffer contains
  // one header block per hop:
  //   "HTTP/1.1 301...\r\nLocation: ...\r\n\r\nHTTP/1.1 200 OK\r\n...\r\n\r\n"
  // CURLINFO_RESPONSE_CODE reports the FINAL status, so parse the LAST
  // complete block to keep status and headers consistent.
  const char *p        = raw;
  const char *prev_sep = nullptr;
  const char *last_sep = nullptr;
  while (true) {
    const char *next = find_bytes(p, end - p, "\r\n\r\n", 4);
    if (!next) break;
    prev_sep = last_sep;
    last_sep = next;
    p        = next + 4;
  }
  const char *block_start = prev_sep ? prev_sep + 4 : raw;
  const char *block_end   = last_sep ? last_sep : end;

  // A response containing only the status line has no header fields.
  const char *eol = find_bytes(block_start, block_end - block_start, "\r\n", 2);
  if (!eol) return true;
  return parse_header_lines(builder, eol + 2, static_cast<size_t>(block_end - (eol + 2)));
}

// Build an http::Error from a curl code + status.
inline Error error_from_curl(int curl_code, long status_code, const char *curl_error) {
  String msg;
  if (curl_error && *curl_error) msg = String::from_utf8(curl_error).unwrap_or(String());
  if (msg.empty()) msg.push_str("request failed");

  // curl succeeded but status is 4xx/5xx → Protocol error with status.
  if (curl_code == 0 && (status_code >= 400 && status_code < 600)) {
    StatusCode::Value sc = static_cast<StatusCode::Value>(static_cast<uint16_t>(status_code));
    return Error(Error::Kind::Protocol, std::move(msg), sc);
  }

  switch (curl_code) {
  case 1:  // CURLE_UNSUPPORTED_PROTOCOL
  case 95: // CURLE_HTTP3
    return Error(Error::Kind::Protocol, std::move(msg));
  case 3:
    return Error(Error::Kind::InvalidUrl, std::move(msg));
  case 6:
    return Error(Error::Kind::Dns, std::move(msg));
  case 7:
    return Error(Error::Kind::Connect, std::move(msg));
  case 28:
    return Error(Error::Kind::Timeout, std::move(msg));
  case 47:
    return Error(Error::Kind::TooManyRedirects, std::move(msg));
  case 35:
  case 51:
  case 58:
  case 60:
  case 64:
    return Error(Error::Kind::Tls, std::move(msg));
  case 5:
  case 96: // CURLE_QUIC_CONNECT_ERROR
    return Error(Error::Kind::Connect, std::move(msg));
  case 23: // CURLE_WRITE_ERROR
    return Error(Error::Kind::Body, String::from_utf8("response body delivery failed").unwrap());
  default:
    return Error(Error::Kind::Io, std::move(msg));
  }
}

// Never borrow libcurl's destination beyond this callback.
inline size_t on_read_cb(char *buf, size_t bufsize, void *arg) {
  auto *adapter = static_cast<SendAdapter *>(arg);
  if (auto *upload = adapter->upload.as_deref()) return upload->read(buf, bufsize);
  size_t remaining = adapter->req_body.size() - adapter->req_body_off;
  size_t n         = remaining < bufsize ? remaining : bufsize;
  if (n == 0) return 0; // EOF
  std::memcpy(buf, adapter->req_body.data() + adapter->req_body_off, n);
  adapter->req_body_off += n;
  return n;
}

inline Result<Response> make_response(const xHttpCtx &ctx, bool error_for_status) {
  if (error_for_status && ctx.status_code >= 400 && ctx.status_code < 600)
    return err(error_from_curl(0, ctx.status_code, ctx.curl_error));

  auto builder = Response::builder();
  builder.status(static_cast<StatusCode::Value>(ctx.status_code));
  if (ctx.url) {
    auto url = String::from_utf8(ctx.url);
    if (url.is_err())
      return err(
        Error(Error::Kind::InvalidUrl, String::from_utf8("invalid effective URL").unwrap()));
    builder.url(std::move(url).unwrap());
  }
  if (!parse_raw_headers(builder, ctx.headers, ctx.headers_len))
    return err(Error(Error::Kind::Protocol, String::from_utf8("invalid response header").unwrap()));
  auto response      = builder.body();
  response.m_version = negotiated_version(ctx.http_version);
  return ok(std::move(response));
}

inline int on_response_cb(xHttpCtx *ctx, void *arg) {
  auto *adapter = static_cast<SendAdapter *>(arg);
  if (adapter->headers_done) return 0;
  adapter->headers_done = true;

  // libx also calls this on a failed transfer with no headers. on_done
  // owns that error and has access to any upload failure.
  if (ctx->curl_code != 0) return 0;
  auto response         = make_response(*ctx, adapter->error_for_status);
  adapter->discard_body = response.is_err();
  adapter->resolver.unwrap().resolve(std::move(response));
  adapter->resolver = none;
  return 0;
}

inline int on_data_cb(const char *data, size_t len, void *arg) try {
  auto *adapter = static_cast<SendAdapter *>(arg);
  if (adapter->discard_body) return 0;
  if (adapter->paused) {
    // libx replays the paused chunk on resume or final completion. The
    // pending send below already owns that chunk.
    adapter->paused = none;
    return 0;
  }
  auto r = adapter->push(Bytes::copy(data, len));
  if (r.is_ok()) return 0;
  auto &failure = r.unwrap_err();
  if (failure.kind == sync::mpsc::TrySendError<Bytes>::Closed) return -1;

  // Wait for capacity on the client's loop. Dropping the reader also
  // wakes send(), so an abandoned response cannot strand a paused request.
  // Retain a sender for a final chunk even if on_done runs before this task.
  auto &tx        = adapter->producer->input.tx.unwrap();
  using Paused    = SendAdapter::PausedRequest;
  auto pending    = Arc<Paused>::make(Paused{adapter->client, adapter});
  auto token      = Arc<Paused>::downgrade(pending);
  adapter->paused = std::move(pending);
  xpp::_::spawn_detached(tx.send(std::move(failure.value)).then([token, tx] {
    auto active = token.upgrade();
    if (auto *request = active.as_deref()) xHttpClientResume(request->client, request->arg);
  }));
  return 1;
} catch (...) {
  // Channel creation or scheduling can throw. Ask libx to finish this
  // request with a write error instead of unwinding through libcurl.
  return -1;
}

inline void on_done_cb(xHttpCtx *ctx, void *arg) {
  Own<SendAdapter> adapter(static_cast<SendAdapter *>(arg));
  auto *upload  = adapter->upload.as_deref();
  if (upload) {
    upload->client = nullptr;
    upload->waiter.wake();
  }
  auto failure = [&] {
    if (upload && upload->failed)
      return Error(Error::Kind::Body, String::from_utf8("request body read failed").unwrap());
    if (upload && ctx->curl_code == 65) // CURLE_SEND_FAIL_REWIND
      return Error(Error::Kind::Body, String::from_utf8("cannot replay a channel upload").unwrap());
    return error_from_curl(ctx->curl_code, ctx->status_code, ctx->curl_error);
  };

  // The scheduler is unavailable while its owning loop tears down the client.
  if (adapter->resolver && !xEventLoopGetScheduler(xEventLoopCurrent())) {
    adapter->resolver.unwrap().reject(std::make_exception_ptr(TaskCancelled()));
  } else if (adapter->resolver.is_some()) {
    // on_response never ran — the request failed before headers arrived
    // (connect/DNS/timeout). Resolve the promise with the error.
    adapter->resolver.unwrap().resolve(http::Result<Response>(xpp::err, failure()));
  } else if (ctx->curl_code != 0) {
    // Headers arrived (promise resolved Ok) but the body transfer failed
    // midway (e.g. connection reset). Surface the error to the body
    // consumer instead of a silent truncated EOF.
    *adapter->producer->input.error = xpp::some(failure());
  }

  // Releasing the last sender closes the channel after publishing the error.
}

} // namespace _

/* ── Client::send implementation ────────────────────────────────── */

inline Promise<http::Result<Response>> Client::send(Request req) {
  if (!is_active()) {
    return xpp::resolve(http::Result<Response>(
      xpp::err, Error(Error::Kind::Io,
                      String::from_utf8("HTTP client is not active on this loop").unwrap())));
  }

  // Validate the URL, method and framing before submitting the request.
  if (req.url().empty()) {
    return xpp::resolve(http::Result<Response>(
      xpp::err, Error(Error::Kind::InvalidUrl, String::from_utf8("empty request URL").unwrap())));
  }
  if (req.method() == Method::Connect) {
    // libx/curl has no CONNECT request path — fail loudly instead of
    // silently sending a GET.
    return xpp::resolve(http::Result<Response>(
      xpp::err, Error(Error::Kind::InvalidUrl,
                      String::from_utf8("CONNECT method is not supported").unwrap())));
  }
  Body req_body = std::move(req).into_body();
  if (req_body.is_channel()) {
    auto has_framing = [](const HeaderMap &headers) {
      return headers.contains("Content-Length") || headers.contains("Transfer-Encoding");
    };
    if (has_framing(req.headers()) || has_framing(m_default_headers)) {
      return xpp::resolve(http::Result<Response>(
        xpp::err, Error(Error::Kind::Body,
                        String::from_utf8("channel upload framing is automatic").unwrap())));
    }
  }

  // Retain ownership until submission succeeds.
  const auto         &loop = xpp::_::LoopState::get(m_client->loop);
  Own<_::SendAdapter> adapter(new _::SendAdapter(m_client->handle, loop));
  auto                promise = adapter->response();
  adapter->error_for_status   = m_client->error_for_status;

  xHttpMethod method = xHttpMethod_GET;
  switch (req.method()) {
  case Method::Get:
    method = xHttpMethod_GET;
    break;
  case Method::Post:
    method = xHttpMethod_POST;
    break;
  case Method::Put:
    method = xHttpMethod_PUT;
    break;
  case Method::Delete:
    method = xHttpMethod_DELETE;
    break;
  case Method::Patch:
    method = xHttpMethod_PATCH;
    break;
  case Method::Head:
    method = xHttpMethod_HEAD;
    break;
  case Method::Options:
    method = xHttpMethod_OPTIONS;
    break;
  case Method::Trace:
    method = xHttpMethod_TRACE;
    break;
  case Method::Connect:
    break; // rejected above
  }

  // xHttpClientDo copies both the URL and the header strings during
  // submission. Size the entire buffer before taking pointers into it.
  const auto      &headers   = req.headers();
  size_t           size      = req.url().len() + 1;
  const HeaderMap *sources[] = {&m_default_headers, &headers};
  for (const auto *map : sources) {
    for (auto kv : *map) {
      size += kv.first.len() + kv.second.len() + 3; // ": " and NUL
    }
  }
  _::HeaderBuffer text;
  char           *url  = text.space(size);
  char           *next = _::HeaderBuffer::copy(url, req.url());
  *next++              = '\0';

  Vec<const char *> fields;
  const size_t      count = m_default_headers.size() + headers.size();
  if (count) {
    fields.reserve(count + 1);
    auto append = [&](const String &key, const String &value) {
      fields.push(next);
      next    = _::HeaderBuffer::copy(next, key);
      *next++ = ':';
      *next++ = ' ';
      next    = _::HeaderBuffer::copy(next, value);
      *next++ = '\0';
    };
    for (auto kv : m_default_headers) {
      if (!headers.contains(kv.first)) append(kv.first, kv.second);
    }
    for (auto kv : headers)
      append(kv.first, kv.second);
    fields.push(nullptr);
  }

  xHttpRequestConf conf = {};
  conf.method           = method;
  conf.url              = url;
  conf.http_version     = req.m_preference;
  conf.headers          = fields.data();
  conf.on_response      = _::on_response_cb;
  conf.on_data          = _::on_data_cb;
  conf.on_done          = _::on_done_cb;

  // Unknown-length uploads use HTTP/1.1 chunking or HTTP/2 and HTTP/3 DATA frames.
  // The adapter owns the source. Neither the driver nor the send promise
  // keeps a completed transfer alive.
  if (req_body.is_channel()) {
    auto upload = Arc<_::ClientUpload>::make(m_client->handle, adapter.get(), std::move(req_body),
                                             adapter->producer);
    adapter->upload = upload;
    conf.on_read    = _::on_read_cb;
    xpp::_::spawn_detached(io::_::operation<void, _::UploadDriver>(upload));
  } else if (!req_body.is_empty()) {
    adapter->req_body   = req_body.into_once_bytes();
    conf.on_read        = _::on_read_cb;
    conf.content_length = adapter->req_body.size();
  }

  xErrno rc = xHttpClientDo(m_client->handle, &conf, adapter.get());

  if (rc != xErrno_Ok) {
    auto        kind    = Error::Kind::Io;
    const char *message = "xHttpClientDo failed";
    if (rc == xErrno_NotSupported || rc == xErrno_InvalidArg) {
      kind    = Error::Kind::Protocol;
      message = rc == xErrno_NotSupported ? "HTTP version unavailable in libcurl"
                                          : "invalid HTTP version or URL scheme";
    }
    return xpp::resolve(
      http::Result<Response>(xpp::err, Error(kind, String::from_utf8(message).unwrap())));
  }

  adapter.release(); // on_done now owns the request.
  return promise;
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_CLIENT_H
