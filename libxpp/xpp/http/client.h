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
#include <climits>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/http/body.h>
#include <xpp/http/client_pool.h>
#include <xpp/http/error.h>
#include <xpp/http/header.h>
#include <xpp/http/method.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/status.h>
#include <xpp/http/trailers.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/promise/context.h>
#include <xpp/promise/error.h>
#include <xpp/string.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sys/internal.h>
#include <xpp/task/spawn.h>
#include <xpp/timer.h>
#include <xpp/vec.h>

#include <x/base/error.h>  // xErrno
#include <x/http/client.h> // libx C API

#if X_TRACING
#include <xpp/http/client_trace.h>
#endif

namespace xpp {
namespace grpc {
namespace _ {
struct Target;
}
} // namespace grpc
namespace sse {
namespace _ {
struct Subscription;
}
} // namespace sse
namespace http {

namespace _ {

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
 * Copies share configuration and connection budgets within a Runtime.
 * Connections are opened lazily on the event loop that owns their I/O.
 * A separate Runtime or standalone loop gets an independent pool. Requests
 * can override any default header. Dropping the last copy closes all pools.
 */
class Client {
public:
  Client()                                   = default;
  Client(Client &&) noexcept                 = default;
  Client &operator=(Client &&) noexcept      = default;
  Client(const Client &) noexcept            = default;
  Client &operator=(const Client &) noexcept = default;

  /** @brief Entry point for fluent construction. */
  static ClientBuilder builder();

  /// Whether xhttp was built with HTTP/3 support.
  static bool supports_http3() noexcept {
    return xHttpClientSupportsHttp3() != 0;
  }

  /// Whether the client can submit requests on the current event loop.
  bool is_active() const noexcept {
    return m_client && xpp::_::LoopState::available();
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
   * Redirects can replay an in-memory body. A redirect that requires
   * replaying a channel returns Error::Kind::Body unless the channel has
   * already ended without producing bytes. A paused channel may still
   * produce data.
   *
   * Channel request bodies stream until the final sender closes. Dropping
   * the pending send or an unfinished response body cancels the transfer
   * on the client's event loop.
   *
   * With distributed tracing, submission captures the calling span. Each
   * attempt replaces traceparent and tracestate until a redirect changes
   * origin. The last attempt ends on transfer completion or cancellation.
   */
  Promise<http::Result<Response>> send(Request req) const {
    return submit(std::move(req), Mode::Normal);
  }

  /* ── Convenience methods (delegate to send) ───────────────────────
   * RequestBuilder::url accepts a String, a Str or a UTF-8 C string. */

  /** @brief GET @p url (no body). */
  template <class Url> Promise<http::Result<Response>> get(Url &&url) const {
    return simple(Method::Get, std::forward<Url>(url), Body::empty());
  }

  /** @brief POST @p url, empty body. */
  template <class Url> Promise<http::Result<Response>> post(Url &&url) const {
    return simple(Method::Post, std::forward<Url>(url), Body::empty());
  }
  /** @brief POST to @p url with a buffered or streaming @p body. */
  template <class Url, class B> Promise<http::Result<Response>> post(Url &&url, B &&body) const {
    return simple(Method::Post, std::forward<Url>(url), _::to_body(std::forward<B>(body)));
  }

  /** @brief PUT @p url, empty body. */
  template <class Url> Promise<http::Result<Response>> put(Url &&url) const {
    return simple(Method::Put, std::forward<Url>(url), Body::empty());
  }
  /** @brief PUT @p url with @p body. */
  template <class Url, class B> Promise<http::Result<Response>> put(Url &&url, B &&body) const {
    return simple(Method::Put, std::forward<Url>(url), _::to_body(std::forward<B>(body)));
  }

  /**
   * @brief DELETE @p url (no body).
   *
   * Named `del` — `delete` is a C++ keyword.
   */
  template <class Url> Promise<http::Result<Response>> del(Url &&url) const {
    return simple(Method::Delete, std::forward<Url>(url), Body::empty());
  }

  /** @brief PATCH @p url, empty body. */
  template <class Url> Promise<http::Result<Response>> patch(Url &&url) const {
    return simple(Method::Patch, std::forward<Url>(url), Body::empty());
  }
  /** @brief PATCH @p url with @p body. */
  template <class Url, class B> Promise<http::Result<Response>> patch(Url &&url, B &&body) const {
    return simple(Method::Patch, std::forward<Url>(url), _::to_body(std::forward<B>(body)));
  }

  /** @brief HEAD @p url (no body). */
  template <class Url> Promise<http::Result<Response>> head(Url &&url) const {
    return simple(Method::Head, std::forward<Url>(url), Body::empty());
  }

private:
  template <class Url>
  Promise<http::Result<Response>> simple(Method::Value m, Url &&url, Body body) const {
    auto req = Request::builder().method(m).url(std::forward<Url>(url)).body(std::move(body));
    XPP_IF_OK(request, req) {
      return send(std::move(*request));
    }
    return xpp::resolve(http::Result<Response>(xpp::err, std::move(req).unwrap_err()));
  }

  friend class ClientBuilder;
  friend class ReverseProxy;
  friend class ReverseProxyBuilder;
  friend struct xpp::grpc::_::Target;
  friend struct xpp::sse::_::Subscription;
  explicit Client(Arc<_::ClientState> state) : m_client(std::move(state)) {}

  enum class Mode {
    Normal,
    Local,
    Proxy,
    Rpc
  };
  Promise<http::Result<Response>> submit(Request req, Mode mode) const;
  Option<Arc<_::ClientState>>     m_client;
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
    m_timeout_ms = milliseconds(ms);
    return *this;
  }

  /** @brief Connect-phase-only timeout in ms. 0 = default (~300s). */
  ClientBuilder &connect_timeout(uint64_t ms) {
    m_connect_timeout_ms = milliseconds(ms);
    return *this;
  }

  /**
   * @brief Read timeout (time between body chunks) in ms.
   *
   * The transfer aborts if no response body bytes arrive for this long
   * The owner loop measures idle time between deliveries. Zero disables it.
   */
  ClientBuilder &read_timeout(uint64_t ms) {
    m_read_timeout_ms = milliseconds(ms);
    return *this;
  }

  /// Limit admitted requests, including requests waiting for a connection.
  ClientBuilder &max_requests(size_t n) {
    m_max_requests = n;
    return *this;
  }

  /// Maximum connections per Runtime, including ongoing handshakes.
  ClientBuilder &max_connections(size_t n) {
    m_max_connections = n;
    return *this;
  }

  /// Maximum connections to one origin across all workers of a Runtime.
  ClientBuilder &max_connections_per_origin(size_t n) {
    m_per_origin = n;
    return *this;
  }

  /// Maximum active requests on one HTTP/2 or HTTP/3 connection.
  ClientBuilder &max_concurrent_streams(size_t n) {
    m_max_streams = n;
    return *this;
  }

  /// Idle connection lifetime in milliseconds. Zero uses the default.
  ClientBuilder &idle_timeout(uint64_t ms) {
    m_idle_timeout = milliseconds(ms);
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
    m_user_agent.set(ua);
    return *this;
  }
  ClientBuilder &user_agent(const char *ua) {
    if (ua) m_user_agent.set(ua);
    return *this;
  }

  /** @brief Proxy URL (e.g. "http://host:port", "socks5://host:port"). */
  ClientBuilder &proxy(String url) {
    m_proxy.set(url);
    return *this;
  }
  ClientBuilder &proxy(const char *url) {
    if (url) m_proxy.set(url);
    return *this;
  }

  /** @brief Comma-separated host patterns that bypass the proxy. */
  ClientBuilder &no_proxy(String hosts) {
    m_no_proxy.set(hosts);
    return *this;
  }
  ClientBuilder &no_proxy(const char *hosts) {
    if (hosts) m_no_proxy.set(hosts);
    return *this;
  }

  /* ── Headers ──────────────────────────────────────────────────── */

  /** @brief Add a default header applied to every request. */
  ClientBuilder &header(String key, String value) {
    if (!_::valid_header(key, value)) m_invalid_header = true;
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
    m_tls_ca.set(ca_path);
    return *this;
  }
  /** @brief CA cert file path for TLS verification (narrow C string). */
  ClientBuilder &tls(const char *ca_path) {
    m_tls_ca.set(ca_path);
    return *this;
  }
  /** @brief CA cert file path for TLS verification (nullptr clears it). */
  ClientBuilder &tls(std::nullptr_t) {
    m_tls_ca.set(static_cast<const char *>(nullptr));
    return *this;
  }
  /** @brief CA cert file path for TLS verification (native path bytes). */
  ClientBuilder &tls(Path ca_path) {
    m_tls_ca.set(ca_path);
    return *this;
  }

  /* ── HTTP version ─────────────────────────────────────────────── */

  /** @brief Force HTTP/1.1 only (no H2 negotiation). */
  ClientBuilder &http1_only() {
    m_http_version = xHttpVersion_H1;
    return *this;
  }

  /** @brief Require HTTP/2 via cleartext prior knowledge or TLS ALPN h2. */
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

  /// Build an independent client. The first submission opens its local pool.
  http::Result<Client> build() const {
    if (m_invalid_header || !m_user_agent.valid())
      return err(
        Error(Error::Kind::Protocol, String::from_utf8("invalid default header").unwrap()));
    if (!m_proxy.valid() || !m_no_proxy.valid() || m_tls_ca.invalid)
      return err(Error(Error::Kind::Protocol, String::from_utf8("invalid client option").unwrap()));
    auto state     = Arc<_::ClientState>::make();
    state->headers = m_default_headers;
    XPP_IF_SOME(agent, m_user_agent.value) {
      if (!agent->empty()) state->user_agent = m_user_agent.value;
    }
    state->proxy    = m_proxy.value;
    state->no_proxy = m_no_proxy.value;
    XPP_IF_SOME(ca, m_tls_ca.value) {
      if (!ca->empty()) state->ca = m_tls_ca.value;
    }
    state->error_for_status = m_error_for_status;

    auto &conf              = state->config;
    conf.follow_location    = m_follow_location;
    conf.max_redirects      = m_max_redirects;
    conf.timeout_ms         = m_timeout_ms;
    conf.connect_timeout_ms = m_connect_timeout_ms;
    conf.read_timeout_ms    = m_read_timeout_ms;
    conf.max_requests       = m_max_requests ? m_max_requests : X_HTTP_DEFAULT_REQUESTS;
    conf.max_connections    = m_max_connections ? m_max_connections : X_HTTP_DEFAULT_CONNECTIONS;
    conf.max_connections_per_origin = m_per_origin ? m_per_origin : X_HTTP_DEFAULT_PER_ORIGIN;
    conf.max_concurrent_streams     = m_max_streams;
    conf.idle_timeout_ms            = m_idle_timeout;
    conf.user_agent                 = xpp::_::c_str(state->user_agent);
    conf.proxy                      = xpp::_::c_str(state->proxy);
    conf.no_proxy                   = xpp::_::c_str(state->no_proxy);
    conf.http_version               = m_http_version;
    if (m_tls_skip_verify || state->ca) {
      state->tls.skip_verify = m_tls_skip_verify;
      state->tls.ca          = xpp::_::c_str(state->ca);
      conf.tls               = &state->tls;
    }
    return ok(Client(std::move(state)));
  }

private:
  friend class Client;
  // An unset proxy consults the environment. An explicit empty proxy disables it.
  // Keep conversion errors until build(), allowing a later setter to replace them.
  struct TextOption {
    Option<CString> value;
    bool            invalid = false;

    void set(const String &text) {
      value   = CString::from_string(text).ok();
      invalid = !value;
    }
    void set(const char *text) {
      value   = xpp::_::optional_c_string(text);
      invalid = false;
    }
    void set(Path path) {
      value   = net::_::cert_path_c_string(path);
      invalid = !value;
    }
    bool valid() const {
      if (invalid) return false;
      XPP_IF_SOME(text, value) {
        return xHttpValidFieldValue(text->c_str(), text->len());
      }
      return true;
    }
  };

  static long milliseconds(uint64_t ms) {
    return ms > static_cast<uint64_t>(LONG_MAX) ? LONG_MAX : static_cast<long>(ms);
  }
  size_t       m_max_requests       = 0;
  size_t       m_max_connections    = 0;
  size_t       m_per_origin         = 0;
  size_t       m_max_streams        = 0;
  long         m_idle_timeout       = 0;
  long         m_timeout_ms         = 0;
  long         m_connect_timeout_ms = 0;
  long         m_read_timeout_ms    = 0;
  int          m_follow_location    = 1;
  bool         m_error_for_status   = true;
  long         m_max_redirects      = 10;
  bool         m_invalid_header     = false;
  TextOption   m_user_agent;
  TextOption   m_proxy;
  TextOption   m_no_proxy;
  TextOption   m_tls_ca;
  int          m_tls_skip_verify = 0;
  xHttpVersion m_http_version    = xHttpVersion_Default;
  HeaderMap    m_default_headers;
};

inline ClientBuilder Client::builder() {
  return ClientBuilder();
}

/* ── Internal: SendAdapter + C callback trampolines ─────────────── */

namespace _ {

// One owner-loop task fills an upload buffer. The read callback only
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

  xHttpClient        client;
  void              *arg;
  Body               input;
  Arc<BodyProducer>  producer;
  io::_::Buffer      buffer;
  io::_::PendingIo   pending;
  bool               started = false;
  bool               paused  = false;
  bool               eof     = false;
  bool               failed  = false;
  AtomicPromiseWaker waiter;
};

struct UploadDriver final : xpp::_::PromiseNode<void> {
  explicit UploadDriver(Option<Arc<ClientUpload>> active) : upload(active.take()) {}

  Option<Void> poll(const PromiseContext &cx) override {
    auto  active = upload.upgrade();
    auto *state  = active.as_deref();
    if (!state || !state->client) return Void{};
    // A queued first poll may be ahead of the cancellation callback.
    if (state->producer->state.load(std::memory_order_acquire) != BodyProducer::Active)
      return Void{};
    state->waiter.register_by_ref(cx.waker());
    XPP_TRY {
      state->fill(cx);
      if (cx.take_failure()) state->failed = true;
    }
    XPP_CATCH(...) {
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
    XPP_IF_OK(reply, response.unwrap()) {
      auto        &producer = *consumer.unwrap().producer;
      auto        &body     = reply->body();
      sys::_::Lock guard(producer.mutex);
      body = producer.input.take_body();
      // Most small responses finish before this poll. A completed response
      // without trailers needs no additional allocation.
      if (reply->version() == Version::H2 && !producer.input.finished && !producer.trailers)
        producer.trailers = Trailers();
      reply->m_trailers = producer.trailers;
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
#if X_TRACING
    // A layer can reenter the loop. Retire the resume token before calling it
    // and keep the producer lock out of the callback.
    if (trace) {
      paused = none;
      trace.finish();
    }
#endif
    sys::_::Lock guard(producer->mutex);
    producer->input.finish();
  }

  static void cancel(void *arg) {
    xHttpClientCancel(static_cast<SendAdapter *>(arg)->client, arg);
  }

  static void stop_upload(void *arg) {
    auto &adapter = *static_cast<SendAdapter *>(arg);
    if (!adapter.upload) return;
    auto upload           = adapter.upload.take();
    adapter.upload_failed = upload->failed;
    upload->client        = nullptr;
    upload->waiter.wake();
  }

  Admission                 admission;
  xHttpClient               client;
  Arc<BodyProducer>         producer;
  Option<Arc<ClientUpload>> upload;
  bool                      upload_failed = false;
  // Only a paused transfer needs a resume token. The owner loop retires
  // it on replay or completion, including when the client is destroyed.
  struct PausedRequest {
    xHttpClient client;
    void       *arg;
  };
  Option<Arc<PausedRequest>>                      paused;
  Option<PromiseResolver<http::Result<Response>>> resolver;
  bool                                            error_for_status = true;
  bool  discard_body = false; // error response — drop body data
  bool  streaming    = false;
  Bytes req_body; // Keeps the borrowed upload buffer alive through on_done.
  bool  headers_done = false;
#if X_TRACING
  ClientTrace trace;
#endif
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

  // Use the last complete response if the caller supplied several blocks.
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

inline Error transfer_error(int code, long status_code, const char *detail) {
  String msg;
  if (detail && *detail) msg = String::from_utf8(detail).unwrap_or(String());
  if (msg.empty()) msg.push_str("request failed");
  if (code == xHttpClientError_Ok && status_code >= 400 && status_code < 600) {
    auto sc = static_cast<StatusCode::Value>(static_cast<uint16_t>(status_code));
    return Error(Error::Kind::Protocol, std::move(msg), sc);
  }
  switch (code) {
  case xHttpClientError_Unsupported:
  case xHttpClientError_Protocol:
  case xHttpClientError_H2:
  case xHttpClientError_H3:
    return Error(Error::Kind::Protocol, std::move(msg));
  case xHttpClientError_Url:
    return Error(Error::Kind::InvalidUrl, std::move(msg));
  case xHttpClientError_Dns:
    return Error(Error::Kind::Dns, std::move(msg));
  case xHttpClientError_Proxy:
  case xHttpClientError_Connect:
  case xHttpClientError_Quic:
    return Error(Error::Kind::Connect, std::move(msg));
  case xHttpClientError_Timeout:
    return Error(Error::Kind::Timeout, std::move(msg));
  case xHttpClientError_Redirect:
    return Error(Error::Kind::TooManyRedirects, std::move(msg));
  case xHttpClientError_Tls:
  case xHttpClientError_Certificate:
    return Error(Error::Kind::Tls, std::move(msg));
  case xHttpClientError_Write:
    return Error(Error::Kind::Body, String::from_utf8("response body delivery failed").unwrap());
  case xHttpClientError_Read:
  case xHttpClientError_Replay:
    return Error(Error::Kind::Body, std::move(msg));
  default:
    return Error(Error::Kind::Io, std::move(msg));
  }
}

// Start reading a channel only after the selected connection asks for DATA.
inline size_t on_read_cb(char *buf, size_t bufsize, void *arg) {
  XPP_TRY {
    auto &upload = static_cast<SendAdapter *>(arg)->upload;
    auto *state  = upload.as_deref();
    if (!state->started) {
      state->started = true;
      xpp::_::spawn_detached(io::_::operation<void, UploadDriver>(upload));
    }
    return state->read(buf, bufsize);
  }
  XPP_CATCH(...) {
    return X_HTTP_READ_ABORT;
  }
}

inline Result<Response> make_response(const xHttpCtx &ctx, bool error_for_status) {
  if (error_for_status && ctx.status_code >= 400 && ctx.status_code < 600)
    return err(transfer_error(0, ctx.status_code, ctx.curl_error));

  auto builder = Response::builder();
  builder.status(static_cast<StatusCode::Value>(ctx.status_code));
  if (ctx.url) {
    auto url = String::from_utf8(ctx.url);
    if (url.is_err())
      return err(
        Error(Error::Kind::InvalidUrl, String::from_utf8("invalid effective URL").unwrap()));
    builder.url(std::move(*url));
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
  adapter->admission.responded();

  // libx also calls this on a failed transfer with no headers. on_done
  // owns that error and has access to any upload failure.
  if (ctx->curl_code != 0) return 0;
  auto response         = make_response(*ctx, adapter->error_for_status);
  adapter->discard_body = response.is_err();
  adapter->resolver.unwrap().resolve(std::move(response));
  adapter->resolver = none;
  return 0;
}

inline int on_data_cb(const char *data, size_t len, void *arg) {
  XPP_TRY {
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
  }
  XPP_CATCH(...) {
    // Channel creation or scheduling can throw. Ask libx to finish this
    // request with a write error before unwinding through C.
    return -1;
  }
}

inline void on_done_cb(xHttpCtx *ctx, void *arg) {
  Own<SendAdapter> adapter(static_cast<SendAdapter *>(arg));
  SendAdapter::stop_upload(arg);
  auto failure = [&] {
    if (adapter->upload_failed)
      return Error(Error::Kind::Body, String::from_utf8("request body read failed").unwrap());
    if (ctx->curl_code == xHttpClientError_Replay)
      return Error(Error::Kind::Body, String::from_utf8("cannot replay a channel upload").unwrap());
    if (ctx->h2_reset)
      return Error::h2_reset(ctx->h2_reset_code, String::from_utf8_lossy(ctx->curl_error));
    return transfer_error(ctx->curl_code, ctx->status_code, ctx->curl_error);
  };

  XPP_IF_SOME(resolver, adapter->resolver) {
    // The request failed before headers arrived. The scheduler may
    // already be unavailable if the owning loop is tearing down.
    if (xEventLoopGetScheduler(xEventLoopCurrent()))
      resolver->resolve(http::Result<Response>(xpp::err, failure()));
    else
      resolver->reject(AsyncError::Cancelled);
  }
  else if (ctx->curl_code != 0) {
    // Headers arrived (promise resolved Ok) but the body transfer failed
    // midway (e.g. connection reset). Surface the error to the body
    // consumer instead of a silent truncated EOF.
    *adapter->producer->input.error = xpp::some(failure());
  }
  else if (ctx->trailers_len) {
    struct Fields {
      HeaderMap map;
      void      header(String key, String value) {
        map.insert(std::move(key), std::move(value));
      }
    } fields;
    auto &producer = *adapter->producer;
    if (!parse_header_lines(fields, ctx->trailers, ctx->trailers_len)) {
#if X_TRACING
      if (adapter->trace) adapter->trace.error = "trailers";
#endif
      *producer.input.error =
        Error(Error::Kind::Protocol, String::from_utf8("invalid response trailer").unwrap());
      return;
    }
    // SendResult may attach the body on another executor at this instant.
    // Publish before releasing the sender so EOF always observes the fields.
    sys::_::Lock guard(producer.mutex);
    if (!producer.trailers) producer.trailers = Trailers();
    producer.trailers.unwrap().publish(std::move(fields.map));
  }

  // Releasing the last sender closes the channel after publishing the error.
}

} // namespace _

namespace _ {

using SendPromise = Promise<Result<Response>>;

inline SendPromise request_error(Error::Kind kind, const char *message) {
  return xpp::resolve(Result<Response>(xpp::err, Error(kind, String::from_utf8(message).unwrap())));
}

// Keep the high-volume local path on the stack. Only requests that actually
// wait for a peer loop or transfer to one allocate a PendingRequest.
struct Submission {
  Submission(Request req, xHttpVersion version, long timeout)
      : req(std::move(req)), version(version),
        deadline(timeout > 0 ? xMonoMs() + static_cast<uint64_t>(timeout) : 0) {}

  RoutePlan route(ClientPool &pool) {
    RoutePlan plan;
    if (!pool.group || version == xHttpVersion_H1 || req.body().is_channel()) return plan;
    HeaderBuffer text;
    char        *url                    = text.space(req.url().len() + 1);
    *HeaderBuffer::copy(url, req.url()) = '\0';
    xHttpRouteHint hint{};
    if (xHttpClientInspect(pool.handle, url, version, &hint) != xErrno_Ok || hint.generation ||
        !(hint.protocols & ((1u << xHttpVersion_H2) | (1u << xHttpVersion_H3))))
      return plan;
    return pool.group.as_deref()->route(pool, hint);
  }

  bool expired() const {
    return deadline && xMonoMs() >= deadline;
  }

  // An empty result means the peer's hint went stale before stream
  // allocation. The request body and admission are still ours to retry.
  Option<SendPromise> start(ClientPool &pool, const ClientState &state, uint64_t generation = 0) {
    const auto      &defaults = state.headers;
    Own<SendAdapter> adapter(xpp::_::new_object<SendAdapter>(pool.handle, pool.owner));
    auto             promise  = adapter->response();
    adapter->error_for_status = state.error_for_status && !forward;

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
    const HeaderMap *sources[] = {&defaults, &headers};
    for (const auto *map : sources) {
      for (auto kv : *map) {
        size += kv.first.len() + kv.second.len() + 3; // ": " and NUL
      }
    }
    HeaderBuffer text;
    char        *url  = text.space(size);
    char        *next = HeaderBuffer::copy(url, req.url());
    *next++           = '\0';

    Vec<const char *> fields;
    const size_t      count = defaults.size() + headers.size();
    if (count) {
      fields.reserve(count + 1);
      auto append = [&](const String &key, const String &value, bool preserve_empty) {
        fields.push(next);
        next    = HeaderBuffer::copy(next, key);
        if (value.empty() && preserve_empty) {
          *next++ = ';';
        } else {
          *next++ = ':';
          *next++ = ' ';
          next    = HeaderBuffer::copy(next, value);
        }
        *next++ = '\0';
      };
      for (auto kv : defaults) {
        if (!headers.contains(kv.first)) append(kv.first, kv.second, false);
      }
      for (auto kv : headers)
        append(kv.first, kv.second, req.m_preserve_empty);
      fields.push(nullptr);
    }

    xHttpRequestConf conf = {};
    conf.method           = method;
    conf.url              = url;
    conf.http_version     = version;
    conf.headers          = fields.data();
    conf.on_response      = on_response_cb;
    conf.on_data          = on_data_cb;
    conf.on_done          = on_done_cb;
#if X_TRACING
    xHttpClientTrace wire;
    if (trace) {
      wire = {};
      trace.prepare(wire);
      if (trace.owns_span()) {
        wire.on_attempt_end = [](xHttpClientTrace *next, long status, xHttpClientError code,
                                 void *arg) {
          auto &active = *static_cast<SendAdapter *>(arg);
          active.trace.end_attempt(next, status, code, active.discard_body);
        };
      }
      conf.trace = &wire;
    }
#endif

    if (deadline) {
      uint64_t now = xMonoMs();
      if (now >= deadline) {
#if X_TRACING
        if (trace) trace.error = "timeout";
#endif
        return request_error(Error::Kind::Timeout, "Request timed out in queue");
      }
      conf.timeout_ms = static_cast<long>(deadline - now);
    }
    if (req.body().is_channel()) {
      adapter->upload =
        Arc<ClientUpload>::make(pool.handle, adapter.get(), req.into_body(), adapter->producer);
      conf.on_read = on_read_cb;
    } else if (!req.body().is_empty()) {
      adapter->req_body = req.body().into_once_bytes();
    }

    auto  &bytes = adapter->req_body;
    xErrno rc;
    if (forward) {
      rc = xHttpClientForward(pool.handle, generation, &conf, bytes.data(), bytes.size(),
                              adapter.get());
    } else if (generation) {
      rc = xHttpClientTrySession(pool.handle, generation, &conf, bytes.data(), bytes.size(),
                                 adapter.get());
    } else if (bytes.empty()) {
      rc = xHttpClientDo(pool.handle, &conf, adapter.get());
    } else {
      rc = xHttpClientDoBytes(pool.handle, &conf, bytes.data(), bytes.size(), adapter.get());
    }
    if (generation && rc == xErrno_Again) {
      if (!bytes.empty()) req.body() = Body::from(std::move(bytes));
      return none;
    }
    if (rc == xErrno_NotSupported)
      return request_error(Error::Kind::Protocol, "HTTP version unavailable on this route");
    if (rc == xErrno_InvalidArg)
      return request_error(Error::Kind::Protocol, "invalid HTTP request or URL scheme");
    if (rc == xErrno_Busy) return request_error(Error::Kind::Io, "HTTP request limit reached");
    if (rc != xErrno_Ok) return request_error(Error::Kind::Io, "xHttpClientDo failed");
#if X_TRACING
    adapter->trace = std::move(trace);
#endif
    adapter->admission.swap(admission);
    adapter.release(); // on_done now owns the request.
    return std::move(promise);
  }

  Request      req;
  xHttpVersion version;
  bool         forward = false;
  uint64_t     deadline;
  Admission    admission;
#if X_TRACING
  ClientTrace trace;
#endif
};

struct PendingRequest final : RouteWait, xpp::_::ReadyTask {
  // While parked, either the destination or the consumer can take the
  // submission. The losing side never touches the request or its admission.
  enum Phase {
    Dispatching,
    Waiting,
    Posted,
    Stopped
  };

  PendingRequest(Arc<ClientPool> source, Submission request, PromiseResolver<SendPromise> result)
      : source(std::move(source)), request(std::move(request)), result(std::move(result)) {
    resume = [](RouteWait *wait, bool closing) {
      static_cast<PendingRequest *>(wait)->run(closing);
    };
    dispatch = [](xpp::_::ReadyTask *task, bool closing) {
      static_cast<PendingRequest *>(task)->run(closing);
    };
  }

  struct Unwrap {
    explicit Unwrap(const Arc<PendingRequest> &pending) : pending(pending) {}
    Unwrap(Unwrap &&) = default;
    ~Unwrap() {
      auto active = pending.upgrade();
      if (active) active.as_deref()->stop(false);
    }
    SendPromise operator()(SendPromise response) {
      pending = {};
      return response;
    }
    ArcWeak<PendingRequest> pending;
  };

  static SendPromise begin(Arc<ClientPool> source, Submission request, RoutePlan plan) {
    auto pair = xpp::_::manual_promise<SendPromise>(&source->owner);
    auto pending =
      Arc<PendingRequest>::make(std::move(source), std::move(request), std::move(pair.second));
    auto response = pair.first.then(Unwrap(pending));
    auto deadline = pending->request.unwrap().deadline;
    if (deadline) {
      // Keep the deadline on the source even when the target's queue stalls.
      // The weak callback also tolerates a remote timer stop during teardown.
      auto weak      = ArcWeak<PendingRequest>(pending);
      auto now       = xMonoMs();
      pending->timer = Timer(deadline > now ? deadline - now : 0, 0, [weak] {
        auto active = weak.upgrade();
        if (active) active.as_deref()->stop(true);
      });
      if (!pending->timer.unwrap().is_active())
        return request_error(Error::Kind::Io, "cannot start HTTP queue timer");
    }
    pending->schedule(pending, std::move(plan));
    return response;
  }

  void stop(bool expired) {
    auto previous = phase.exchange(Stopped, std::memory_order_acq_rel);
    if (previous == Stopped) return;
    XPP_IF_SOME(active, timer) {
      active->stop();
    }
    if (previous != Dispatching) {
#if X_TRACING
      auto &trace = request.unwrap().trace;
      if (trace) trace.error = expired ? "timeout" : "cancelled";
#endif
      request = none;
    }
    if (previous == Waiting) source->signal(ClientPool::Retry);
    if (expired) result.resolve(request_error(Error::Kind::Timeout, "Request timed out in queue"));
  }

  // Transfer one strong reference to the intrusive queue. The source can
  // return all credits immediately even if a posted entry has yet to run.
  bool park(const Arc<PendingRequest> &self, Phase next) {
    Phase expected = Dispatching;
    if (!phase.compare_exchange_strong(expected, next, std::memory_order_acq_rel)) return false;
    queued = self;
    return true;
  }

  void schedule(const Arc<PendingRequest> &self, RoutePlan plan) {
    if (plan.wait) {
      if (park(self, Waiting)) xListAddTail(&source->pending, this);
      return;
    }
    auto &admission      = request.unwrap().admission;
    admission.forwarding = std::move(plan.forwarding);
    admission.forwarding.as_deref()->outstanding.fetch_add(1, std::memory_order_relaxed);
    target     = std::move(plan.target);
    generation = plan.generation;
    posted     = xMonoNs();
    if (park(self, Posted) && !target.as_deref()->owner->enqueue(this)) run(true);
  }

  void return_to_source(const Arc<PendingRequest> &self) {
    request.unwrap().admission.responded();
    target = none;
    if (park(self, Posted) && !source->owner->enqueue(this)) run(true);
  }

  void run(bool closing) {
    auto  self     = queued.take();
    Phase expected = phase.load(std::memory_order_acquire);
    if (expected == Stopped ||
        !phase.compare_exchange_strong(expected, Dispatching, std::memory_order_acq_rel))
      return;
    XPP_TRY {
      auto &submission = request.unwrap();
      if (submission.expired()) {
#if X_TRACING
        if (submission.trace) submission.trace.error = "timeout";
#endif
        stop(true);
        return;
      }
      if (target && (closing || !target.as_deref()->handle)) {
        return_to_source(self);
        return;
      }
      if (closing || (!target && !source->handle)) {
        result.reject(AsyncError::Cancelled);
        return;
      }
      auto state = source->state.upgrade();
      if (!state) {
        result.resolve(request_error(Error::Kind::Io, "HTTP client closed"));
        return;
      }
      if (target) {
        submission.admission.forwarding.as_deref()->cost.fetch_add(xMonoNs() - posted,
                                                                   std::memory_order_relaxed);
        auto response = submission.start(*target.as_deref(), *state.as_deref(), generation);
        XPP_IF_SOME(reply, response) {
          result.resolve(std::move(*reply));
        }
        else {
          return_to_source(self);
        }
        return;
      }
      // A stale hint is retried locally exactly once. A waiter awakened by
      // a handshake may now have a remote session to use.
      if (!generation) {
        auto plan = submission.route(*source);
        if (plan.target || plan.wait) {
          schedule(self, std::move(plan));
          return;
        }
        submission.admission.dial = plan.dial;
      }
      result.resolve(submission.start(*source, *state.as_deref()).unwrap());
    }
    XPP_CATCH(...) {
      result.reject(xpp::_::current_failure());
    }
  }

  Arc<ClientPool>              source;
  Option<Submission>           request;
  PromiseResolver<SendPromise> result;
  Option<Arc<ClientPool>>      target;
  Option<Arc<PendingRequest>>  queued;
  std::atomic<Phase>           phase{Dispatching};
  uint64_t                     generation = 0;
  uint64_t                     posted     = 0;
  Option<Timer>                timer;
};

} // namespace _

inline Promise<http::Result<Response>> Client::submit(Request req, Mode mode) const {
  // A subscriber callback can release the caller's last Client handle.
  const bool active   = is_active();
  auto       identity = m_client;
#if X_TRACING
  _::ClientTrace trace(req, mode == Mode::Rpc);
#endif
  if (!active)
    return _::request_error(Error::Kind::Io, "HTTP client requires an active event loop");
  if (req.url().empty()) return _::request_error(Error::Kind::InvalidUrl, "empty request URL");
  if (req.method() == Method::Connect)
    return _::request_error(Error::Kind::InvalidUrl, "CONNECT method is not supported");

  auto state = identity.take();
  // Forwarded fields describe the inbound hop. xHttpClientForward
  // removes its framing after defaults are merged and frames our source.
  if (mode != Mode::Proxy && req.body().is_channel()) {
    auto framed = [](const HeaderMap &headers) {
      return headers.contains("Content-Length") || headers.contains("Transfer-Encoding");
    };
    if (framed(req.headers()) || framed(state->headers))
      return _::request_error(Error::Kind::Body, "channel upload framing is automatic");
  }

  auto version =
    req.m_preference != xHttpVersion_Default ? req.m_preference : state->config.http_version;
  long timeout =
    req.m_timeout_ms ? ClientBuilder::milliseconds(req.m_timeout_ms) : state->config.timeout_ms;
  _::Submission request(std::move(req), version, timeout);
#if X_TRACING
  request.trace = std::move(trace);
#endif
  request.forward     = mode == Mode::Proxy;
  const auto   &loop  = xpp::_::LoopState::get(xEventLoopCurrent());
  auto          local = _::ClientPool::get(state, loop, &_::SendAdapter::stop_upload);
  if (!local) return _::request_error(Error::Kind::Connect, "xHttpClientCreate failed");
  auto pool = local.take();
  if (!request.admission.acquire(*pool))
    return _::request_error(Error::Kind::Io, "HTTP request limit reached");

  if (mode != Mode::Local) {
    auto plan = request.route(*pool);
    if (plan.target || plan.wait)
      return _::PendingRequest::begin(std::move(pool), std::move(request), std::move(plan));
    request.admission.dial = plan.dial;
  }
  return request.start(*pool, *state).unwrap();
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_CLIENT_H
