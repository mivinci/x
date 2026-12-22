/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * server.h - xpp::http::serve, Server and ServerBuilder.
 *
 * Asynchronous HTTP/1.1, HTTP/2 and optional HTTP/3 server wrapping
 * libx's xHttpServer. Handlers are async-first: a route
 * handler receives an `xpp::http::Request` (reusing the client Request
 * type — hyper style) and returns `Response`, `Result<Response>`, or
 * `Promise<Result<Response>>`; the last lets the handler `co_await`
 * the request body or external I/O before responding.
 *
 * Routing, path parameters, 404/405, and middleware all live in the
 * composable `Router` (router.h — tower/axum-aligned). The server mounts
 * one Router as its sole route via a custom C resolver; `.route()` on
 * the builder registers into that Router, `.layer()` adds middleware,
 * and `.router(r)` hands over a pre-composed one.
 *
 * `serve(listener, router, shutdown)` owns the bound listener, starts
 * dispatch on first poll and drains HTTP and WebSocket sessions on shutdown.
 *
 * The handle API: `Server::builder().route(...).bind(host, port).build()` →
 * `server.serve()` returns a `Promise<Result<void>>` that resolves after
 * `shutdown()` drains, `stop()` signals or the server is destroyed.
 * The Server owns the listener and active connections. Use port 0
 * and read `server.port()` after serve() for a kernel-assigned port.
 *
 * C++11-compatible. Header-only.
 */

#ifndef XPP_HTTP_SERVER_H
#define XPP_HTTP_SERVER_H

#include <cstdint>
#include <functional>
#include <utility>

#include <xpp/arc.h>
#include <xpp/c_string.h>
#include <xpp/http/client.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/spawn.h>
#include <xpp/string.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/http/server.h>

namespace xpp {
namespace http {

class ServerBuilder;
class Server;

namespace _ {

// The owning serve() operation cancels its handlers on close. The handle
// API lets already started handlers finish and discards their responses.
struct ServerLifetime {
  bool destroyed       = false;
  bool cancel_handlers = false;
  bool                                  drained         = false;
  size_t                                sessions        = 0;
  sync::CancellationToken               shutdown;
  Option<PromiseWaker>                  waiter;
  Option<PromiseResolver<Result<void>>> stop_resolver;

  void stop() {
    if (stop_resolver) stop_resolver.take().unwrap().resolve(Result<void>(xpp::ok));
  }

  void notify() {
    if (!drained || sessions) return;
    if (waiter) waiter.take().unwrap().wake();
    stop();
  }
};

struct ReqState {
  explicit ReqState(Arc<ServerLifetime> server) : server(std::move(server)) {}

  Arc<ServerLifetime>  server;
  IncomingBody         input;
  Option<PromiseWaker> waiter;
  bool                 closed = false;
};

// The C context owns its upload until on_close. Only the owner loop
// touches ReqState, even when the handler passes the body to another loop.
struct Upload {
  xHttpCtx     *ctx;
  Arc<ReqState> request;
};

inline const xHttpRouteInfo *xpp_router_resolve(void *router, xHttpCtx * /*ctx*/) {
  return static_cast<xHttpRouteInfo *>(router);
}

/* ── Server internals (stable heap address — dispatch back-pointers) ─ */

class ServerImpl : public xpp::_::LoopTask {
public:
  xErrno open();

  ~ServerImpl() {
    close();
  }

  void close(bool cancelled = false) {
    if (!m_server) return;
    xListDel(this);
    lifetime->destroyed = true;
    auto server         = m_server;
    m_server            = nullptr;
    const bool rebind   = m_loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(m_loop);
    xHttpServerDestroy(server);
    if (rebind) xEventLoopLeave();
    if (cancelled && lifetime->stop_resolver) {
      lifetime->stop_resolver.take().unwrap().reject(std::make_exception_ptr(TaskCancelled()));
    } else {
      lifetime->stop();
    }
  }

  xErrno shutdown() {
    auto done = [](void *arg) {
      auto &life   = *static_cast<ServerLifetime *>(arg);
      life.drained = true;
      life.notify();
    };
    auto rc = xHttpServerShutdownAll(m_server, done, lifetime.get());
    if (rc == xErrno_Ok) lifetime->shutdown.cancel();
    return rc;
  }

  xHttpServer                           m_server = nullptr;
  xEventLoop                            m_loop   = nullptr;
  Vec<char>                             m_host;
  uint16_t                              m_port            = 0;
  uint16_t                              m_bound_port      = 0;
  uint64_t                              m_idle_timeout_ms = 60000;
  Router                                m_router; ///< all routing + middleware
  xHttpRouteInfo                        m_route = {};
  Option<net::TlsConfig>                m_tls;
  bool                                  m_http3  = false;
  Arc<ServerLifetime>                   lifetime = Arc<ServerLifetime>::make();
};

/* ── Response writing (handler completed) ──────────────────────────── */

// The server detaches its request tasks. Convert exceptions from both
// invocation and subsequent polls to the same 500 path as a returned Err.
struct ServerHandler final : xpp::_::PromiseNode<Result<Response>> {
  ServerHandler(Router::HandlerFn endpoint, Request req, Arc<ReqState> conn)
      : endpoint(std::move(endpoint)), request(std::move(req)), conn(std::move(conn)) {}

  Option<Result<Response>> poll(const PromiseContext &cx) override {
    conn->waiter = none;
    // Let a pending body read observe an interrupted upload. If the handler
    // suspends again, there is no client left to run it for.
    if (conn->server->cancel_handlers && conn->closed &&
        (conn->server->destroyed || !child || conn->input.error->is_none()))
      return Result<Response>(xpp::err, Error{});
    try {
      if (!child) {
        request.body() = conn->input.take_body();
        child          = xpp::_::_extract_node(endpoint(std::move(request)));
      }
      auto result = child->poll(cx);
      if (!result && conn->server->cancel_handlers) {
        if (conn->closed) return Result<Response>(xpp::err, Error{});
        conn->waiter = cx.waker();
      }
      return result;
    } catch (...) {
      child.reset();
      return Result<Response>(xpp::err, Error{});
    }
  }

  Router::HandlerFn                        endpoint;
  Request                                  request;
  Arc<ReqState>                            conn;
  xpp::_::OwnPromiseNode<Result<Response>> child;
};

// Reuse a single buffer and the normal I/O poll budget. A long response
// must not grow a recursive promise chain with every chunk it writes.
struct StreamResponse final : xpp::_::PromiseNode<void> {
  StreamResponse(xHttpCtx *ctx, Arc<ReqState> conn, Body body, bool end_on_shutdown)
      : ctx(ctx), conn(std::move(conn)), body(std::move(body)) {
    if (end_on_shutdown) shutdown = xpp::_::_extract_node(this->conn->server->shutdown.cancelled());
  }

  // The C request owns ReqState through on_close, even if the task ends
  // before a queued write can resume.
  static void writable(xHttpCtx *, void *arg) {
    auto &request = *static_cast<ReqState *>(arg);
    if (request.waiter) request.waiter.unwrap().wake();
  }

  void finish(bool failed) {
    if (!started) {
      if (failed) xHttpCtxSetStatus(ctx, 500);
      xHttpCtxSend(ctx, nullptr, 0);
    } else if (failed) {
      xHttpCtxAbortStream(ctx);
    } else {
      xHttpCtxEndStream(ctx);
    }
  }

  Option<Void> poll(const PromiseContext &cx) override {
    conn->waiter = none;
    while (!conn->closed) {
      if (shutdown && shutdown->poll(cx)) {
        if (buffered)
          xHttpCtxAbortStream(ctx);
        else
          finish(false);
        break;
      }
      if (!buffered) {
        Option<io::Result<size_t>> n;
        try {
          n = pending.read(cx, body, buffer, sizeof(buffer));
        } catch (...) {
          if (!conn->closed) finish(true);
          break;
        }
        // A user-supplied on_drain callback can close the server.
        if (conn->closed) break;
        if (!n) {
          conn->waiter = cx.waker();
          return none;
        }
        const auto &count = n.unwrap();
        if (!count || !*count) {
          finish(count.is_err());
          break;
        }
        buffered = *count;
      }
      auto rc = xHttpCtxTryWrite(ctx, buffer, buffered, writable, conn.get());
      if (rc == xErrno_Again || rc == xErrno_Busy) {
        // An unrelated wake can repoll this task while the same callback
        // is armed. Retain these bytes until the writer accepts them.
        conn->waiter = cx.waker();
        return none;
      }
      if (rc != xErrno_Ok) break;
      buffered = 0;
      started = true;
    }
    return Void{};
  }

  xHttpCtx        *ctx;
  Arc<ReqState>    conn;
  Body             body;
  char             buffer[4096];
  size_t           buffered = 0;
  bool             started = false;
  io::_::PendingIo pending;
  xpp::_::OwnPromiseNode<void> shutdown;
};

inline Promise<void> write_response(xHttpCtx *ctx, Arc<ReqState> conn, Result<Response> r) {
  if (conn->closed) return xpp::resolve();
  if (r.is_err()) {
    xHttpCtxSetStatus(ctx, 500);
    xHttpCtxSend(ctx, "Internal Server Error", 21);
    return xpp::resolve();
  }
  Response resp = std::move(r).unwrap();
  if (auto upgrade = Upgrade::take(resp)) {
    auto server  = conn->server;
    auto session = upgrade->start(ctx);
    // Switching protocols retires the HTTP context synchronously. The
    // server also waits for the handler's last poll after the socket closes.
    ++server->sessions;
    return session.then([server] {
      --server->sessions;
      server->notify();
    });
  }
  xHttpCtxSetStatus(ctx, resp.status_code());
  HeaderBuffer text;
  for (auto kv : resp.headers()) {
    char *name                            = text.space(kv.first.len() + kv.second.len() + 2);
    char *value                           = HeaderBuffer::copy(name, kv.first);
    *value++                              = '\0';
    *HeaderBuffer::copy(value, kv.second) = '\0';
    xHttpCtxSetHeader(ctx, name, value);
  }
  Body body = std::move(resp).into_body();
  if (!body.is_channel()) {
    Bytes bytes = body.into_once_bytes();
    xHttpCtxSend(ctx, reinterpret_cast<const char *>(bytes.data()), bytes.size());
    return xpp::resolve();
  }
  return io::_::operation<void, StreamResponse>(ctx, std::move(conn), std::move(body),
                                                resp.ends_on_shutdown());
}

/* ── C callback trampolines ────────────────────────────────────────── */

inline Result<Request> make_request(xHttpCtx *ctx) {
  auto builder = Request::builder();
  auto method  = Method::from_string(ctx->method);
  if (!method)
    return err(Error(Error::Kind::Protocol, String::from_utf8("invalid request method").unwrap()));
  builder.method(method.unwrap());
  builder.url(ctx->url ? ctx->url : "/");
  if (!parse_header_lines(builder, ctx->headers, ctx->headers_len))
    return err(Error(Error::Kind::Protocol, String::from_utf8("invalid request header").unwrap()));
  auto request = builder.body();
  if (request) request.unwrap().m_version = negotiated_version(ctx->http_version);
  return request;
}

inline int srv_on_request_cb(xHttpCtx *ctx, void *arg) {
  auto *impl = static_cast<ServerImpl *>(arg);
  if (!impl->m_server) return 1;

  try {
    auto parsed = make_request(ctx);
    if (parsed.is_err()) {
      xHttpCtxSetStatus(ctx, 400);
      xHttpCtxSend(ctx, nullptr, 0);
      return 1;
    }
    auto        req  = std::move(parsed).unwrap();
    auto        conn = Arc<ReqState>::make(impl->lifetime);
    Own<Upload> upload(new Upload{ctx, conn});
    auto        endpoint = impl->m_router.compose(req);
    if (conn->server->destroyed) return 1;
    auto handler =
      io::_::operation<Result<Response>, ServerHandler>(std::move(endpoint), std::move(req), conn);
    xpp::spawn(handler.then(
      [ctx, conn](Result<Response> r) { return write_response(ctx, conn, std::move(r)); }));
    // spawn queues the first poll on this loop. Publish only after every
    // potentially throwing step, so a failed composition needs no rollback.
    xHttpCtxSetUser(ctx, upload.release());
    return 0;
  } catch (...) {
    return 1; // libx sends 500 and skips on_data/on_done.
  }
}

inline int srv_on_data_cb(const char *data, size_t len, void *arg) {
  auto &upload  = *static_cast<Upload *>(arg);
  auto &request = upload.request->input;
  if (request.finished) return 0;
  try {
    auto sent = request.push(Bytes::copy(data, len));
    if (sent.is_ok()) return 0;
    auto &failure = sent.unwrap_err();
    if (failure.kind == sync::mpsc::TrySendError<Bytes>::Full) {
      // The pending send owns this chunk. Closing the request or dropping
      // its reader also wakes the waiting task.
      auto *ctx   = upload.ctx;
      auto  state = upload.request;
      if (xHttpCtxPauseBody(ctx) != xErrno_Ok) return 1;
      xpp::spawn(request.tx.unwrap().send(std::move(failure.value)).then([ctx, state] {
        if (!state->closed) xHttpCtxResumeBody(ctx);
      }));
      return 0;
    }
  } catch (...) {
    return 1;
  }
  // An early reply can drop the reader. Consume the rest of this upload
  // so the connection can carry the next request.
  request.finish();
  return 0;
}

inline void srv_on_done_cb(xHttpCtx *, void *arg) {
  static_cast<Upload *>(arg)->request->input.finish();
}

inline void srv_on_close_cb(xHttpCtx *ctx, void *) {
  Own<Upload> upload(static_cast<Upload *>(xHttpCtxUser(ctx)));
  if (!upload) return;
  xHttpCtxSetUser(ctx, nullptr);
  auto &state  = *upload->request;
  state.closed = true;
  if (!state.input.finished) {
    // A disconnect during an upload skips on_done. Publish the error
    // before dropping the sender and waking the pending body reader.
    *state.input.error =
      xpp::some(Error(Error::Kind::Body, String::from_utf8("request body interrupted").unwrap()));
    state.input.finish();
  }
  if (state.waiter) state.waiter.unwrap().wake();
}

inline xErrno ServerImpl::open() {
  m_loop = xEventLoopCurrent();
  if (!m_loop) return xErrno_InvalidContext;
  const auto &owner = xpp::_::LoopState::get(m_loop);
  if (owner->stopping()) return xErrno_Cancelled;

  // Both entry points use one resolver and one set of request callbacks.
  m_route.on_request = srv_on_request_cb;
  m_route.on_data    = srv_on_data_cb;
  m_route.on_done    = srv_on_done_cb;
  m_route.on_close   = srv_on_close_cb;
  m_route.arg        = this;

  xHttpServerConf conf = {};
  conf.resolve         = xpp_router_resolve;
  conf.router          = &m_route;
  conf.idle_timeout_ms = static_cast<int>(m_idle_timeout_ms);
  m_server             = xHttpServerCreate(&conf);
  if (!m_server) return xErrno_NoMemory;
  cancel = [](LoopTask *task) { static_cast<ServerImpl *>(task)->close(true); };
  owner->track(this);
  return xErrno_Ok;
}

// A serve promise owns its listener before the first poll and its server
// thereafter. The shutdown signal and the C drain callback share the
// caller's waker. Neither needs an extra task or a timer.
struct Serve final : xpp::_::PromiseNode<Result<void>> {
  Serve(net::TcpListener listener, Router app, xpp::_::OwnPromiseNode<void> shutdown)
      : listener(std::move(listener)), shutdown(std::move(shutdown)) {
    server.m_router                  = std::move(app);
    server.lifetime->cancel_handlers = true;
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    if (server.lifetime->destroyed) throw TaskCancelled();
    if (!server.m_server) {
      const auto rc = server.open();
      if (rc == xErrno_Cancelled) throw TaskCancelled();
      if (rc != xErrno_Ok) return fail("cannot create HTTP server on this loop");
      auto raw = std::move(listener).into_raw();
      if (!raw) return fail("serve requires an idle TCP listener on its owning loop");
      if (xHttpServerListenOn(server.m_server, raw) != xErrno_Ok) {
        xTcpListenerDestroy(raw);
        return fail("cannot attach TCP listener");
      }
    }
    if (!cx.require_loop(server.m_loop)) return none;
    if (shutdown) {
      if (!shutdown->poll(cx)) return none;
      shutdown.reset();
      if (server.shutdown() != xErrno_Ok) return fail("cannot shut down HTTP server");
    }
    if (server.lifetime->drained && !server.lifetime->sessions) {
      server.close();
      return Result<void>(xpp::ok);
    }
    server.lifetime->waiter = cx.waker();
    return none;
  }

  Result<void> fail(const char *message) {
    listener = net::TcpListener();
    server.close();
    return Result<void>(xpp::err, Error(Error::Kind::Io, String::from_utf8(message).unwrap()));
  }

  net::TcpListener             listener;
  xpp::_::OwnPromiseNode<void> shutdown;
  ServerImpl                   server;
};

} // namespace _

/**
 * @brief Run a router on a bound listener until the operation is cancelled.
 *
 * Takes ownership immediately. Poll on the listener's loop to start accepting
 * connections. Dropping this operation closes the listener and connections
 * and cancels pending request handlers on their next poll.
 */
inline Promise<Result<void>> serve(net::TcpListener listener, Router app) {
  return io::_::operation<Result<void>, _::Serve>(std::move(listener), std::move(app), nullptr);
}

/**
 * @brief Stop accepting when the signal resolves and drain active responses.
 *
 * Resolves with Ok after the last HTTP connection closes. An exception from
 * the signal propagates through the promise and cancels the service.
 */
inline Promise<Result<void>> serve(net::TcpListener listener, Router app, Promise<void> shutdown) {
  return io::_::operation<Result<void>, _::Serve>(
    std::move(listener), std::move(app),
    xpp::_::_extract_node(std::move(shutdown), "serve() on empty shutdown promise"));
}

/**
 * @brief Asynchronous HTTP server.
 *
 * @code
 *   auto server = Server::builder()
 *                   .route("GET /users/:id",
 *                          [](Request req, String id) { return Response::ok(id); })
 *                   .route("/echo", [](Request req) -> Promise<Result<Response>> {
 *                     auto body = co_await req.into_body().bytes();
 *                     co_return std::move(body).map([](Bytes b) {
 *                       return Response::ok(std::move(b));
 *                     });
 *                   })
 *                   .bind("127.0.0.1", 8080)
 *                   .build()
 *                   .unwrap();
 *   co_await server.serve();   // run until stop()
 * @endcode
 */
class Server {
public:
  Server()                              = default;
  Server(Server &&) noexcept            = default;
  Server &operator=(Server &&) noexcept = default;
  Server(const Server &)                = delete;
  Server &operator=(const Server &)     = delete;

  static ServerBuilder builder();

  /// Availability of the QUIC and HTTP/3 server backend in xhttp.
  static bool supports_http3() noexcept {
    return xHttpServerSupportsHttp3() != 0;
  }

  /**
   * @brief Start listening (synchronously) and return a Promise that
   * resolves after `shutdown()` drains, `stop()` signals or the server is destroyed.
   *
   * Call once on the loop that built the server. A successful call makes
   * port() usable immediately. A failed or repeated listen returns Err.
   * Dropping the notification leaves the listener owned by the server.
   */
  Promise<Result<void>> serve() {
    if (!m_impl || !m_impl->m_server) return xpp::resolve(Result<void>(xpp::err, err_listen()));
    auto  &impl = *m_impl;
    xErrno rc;
    if (impl.m_tls) {
      auto listen = impl.m_http3 ? xHttpServerListenHttp3 : xHttpServerListenTls;
      rc = listen(impl.m_server, impl.m_host.data(), impl.m_port, impl.m_tls.unwrap().raw());
    } else {
      rc = xHttpServerListen(impl.m_server, impl.m_host.data(), impl.m_port);
    }
    if (rc != xErrno_Ok) return xpp::resolve(Result<void>(xpp::err, err_listen()));
    impl.m_bound_port = xHttpServerPort(impl.m_server);
    auto pr = xpp::_::manual_promise<Result<void>>(&xpp::_::LoopState::get(EventLoop::current()));
    m_impl->lifetime->stop_resolver = xpp::some(std::move(pr.second));
    return std::move(pr.first);
  }

  /** @brief Resolve the serve() notification. Destroy the Server to close sockets. */
  void stop() {
    if (m_impl) m_impl->lifetime->stop();
  }

  /// Start draining an active serve() operation and close upgraded sessions.
  /// Await the original serve() promise for completion.
  Result<void> shutdown() {
    if (!m_impl || !m_impl->m_server || !m_impl->lifetime->stop_resolver ||
        m_impl->shutdown() != xErrno_Ok)
      return err(
        Error(Error::Kind::Io, String::from_utf8("cannot shut down HTTP server").unwrap()));
    return Result<void>(ok);
  }

  /** @brief Port from the last successful serve(), or zero before binding. */
  uint16_t port() const noexcept {
    return m_impl ? m_impl->m_bound_port : 0;
  }

private:
  static Error err_listen() {
    return Error(Error::Kind::Io, String::from_utf8("xHttpServerListen failed").unwrap());
  }

  friend class ServerBuilder;
  explicit Server(Own<_::ServerImpl> impl) : m_impl(std::move(impl)) {}

  Own<_::ServerImpl> m_impl;
};

/**
 * @brief Fluent builder for `Server`.
 */
class ServerBuilder {
public:
  ServerBuilder()                                     = default;
  ServerBuilder(ServerBuilder &&) noexcept            = default;
  ServerBuilder &operator=(ServerBuilder &&) noexcept = default;
  ServerBuilder(const ServerBuilder &)                = delete;
  ServerBuilder &operator=(const ServerBuilder &)     = delete;

  /**
   * @brief Register a route (into the builder's Router).
   *
   * @p pattern is "METHOD /path" or "/path" (any method); ":name"
   * segments become handler parameters, injected in pattern order.
   * Handler signature: `Ret(Request, String, ...)` with Ret one of
   * Response / Result<Response> / Promise<Result<Response>>.
   */
  template <class H> ServerBuilder &route(const char *pattern, H &&handler) {
    m_router.route(pattern, std::forward<H>(handler));
    return *this;
  }

  /**
   * @brief Hand over a pre-composed Router (replaces routes registered
   *        on this builder so far).
   */
  ServerBuilder &router(Router r) {
    m_router = std::move(r);
    return *this;
  }

  /**
   * @brief Add a middleware layer (into the builder's Router).
   *
   * Registration order follows tower's ServiceBuilder: the first layer
   * registered is the outermost. See `Router::layer`.
   */
  template <class M> ServerBuilder &layer(M &&m) {
    m_router.layer(std::forward<M>(m));
    return *this;
  }

  /** @brief Listen address (default 127.0.0.1:8080). Port 0 = kernel-assigned. */
  ServerBuilder &bind(const char *host, uint16_t port) {
    m_host = xpp::_::copy_c_string(host);
    m_port = port;
    return *this;
  }

  /// Serve HTTPS and WSS on the bound address.
  ServerBuilder &tls(net::TlsConfig config) {
    m_tls = std::move(config);
    return *this;
  }

  /// Serve HTTP/3 over UDP on the HTTPS port and advertise it on TCP.
  ServerBuilder &http3(bool enabled = true) noexcept {
    m_http3 = enabled;
    return *this;
  }

  /** @brief Connection idle timeout in ms (0 selects the 60000 ms default). */
  ServerBuilder &idle_timeout(uint64_t ms) {
    m_idle_timeout_ms = ms;
    return *this;
  }

  /**
   * @brief Create the server (binds to the current EventLoop). Does not
   * listen — call Server::serve().
   */
  Result<Server> build() {
    if (m_host.empty())
      return err(Error(Error::Kind::Io, String::from_utf8("missing listen address").unwrap()));
    if (m_http3) {
      if (!Server::supports_http3())
        return err(Error(Error::Kind::Protocol,
                         String::from_utf8("HTTP/3 server support is disabled").unwrap()));
      if (!m_tls || !m_tls.unwrap().cert() || !m_tls.unwrap().key() ||
          !net::TlsContext(m_tls.unwrap()))
        return err(
          Error(Error::Kind::Protocol,
                String::from_utf8("HTTP/3 requires a valid TLS certificate and key").unwrap()));
    }
    auto impl               = Own<_::ServerImpl>(new _::ServerImpl());
    impl->m_host            = m_host;
    impl->m_port            = m_port;
    impl->m_idle_timeout_ms = m_idle_timeout_ms;

    impl->m_router = std::move(m_router);
    impl->m_tls    = std::move(m_tls);
    impl->m_http3  = m_http3;
    if (impl->open() != xErrno_Ok) {
      return Result<Server>(
        xpp::err, Error(Error::Kind::Io, String::from_utf8("xHttpServerCreate failed").unwrap()));
    }

    return Result<Server>(xpp::ok, Server(std::move(impl)));
  }

private:
  Vec<char> m_host            = xpp::_::copy_c_string("127.0.0.1");
  uint16_t m_port            = 8080;
  uint64_t m_idle_timeout_ms = 60000;
  Router   m_router;
  Option<net::TlsConfig> m_tls;
  bool                   m_http3 = false;
};

inline ServerBuilder Server::builder() {
  return ServerBuilder();
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_SERVER_H
