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

#include <atomic>
#include <climits>
#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/allocator.h>
#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/c_string.h>
#include <xpp/compiler.h>
#include <xpp/http/body.h>
#include <xpp/http/callback.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/trailers.h>
#include <xpp/io/utils.h>
#include <xpp/net/accept_queue.h>
#include <xpp/net/addr.h>
#include <xpp/net/tcp.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/adapter/timer.h>
#include <xpp/promise/context.h>
#include <xpp/promise/error.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task.h>
#include <xpp/vec.h>

#include <x/base/error.h>
#include <x/base/trace.h>
#include <x/http/server.h>
#ifdef X_HAS_HTTP3
#include <x/base/memory.h>
#include <x/quic/quic.h>
#endif

#if X_TRACING
#include <xpp/http/server_trace.h>
#include <xpp/tracing/context.h>
#endif

namespace xpp {
namespace http {

class ServerBuilder;
class Server;

/// Settings shared by the workers serving one bound listener.
struct ServeOptions {
  /// Per-worker queue depth for accepted TCP sockets and, independently, QUIC datagrams.
  size_t queue_capacity = 64;
  /// Zero selects the server default. The value must fit in an int.
  uint64_t               idle_timeout_ms = 60000;
  Option<net::TlsConfig> tls;
  /// Called once on the listener loop after all workers have opened.
  Callback<void()> on_ready;
  /// Resolve to stop accepting and drain all active connections.
  Promise<void> shutdown;
  /// Serve HTTP/3 on the same UDP port. Requires TLS and an HTTP/3 build.
  bool http3 = false;
};

namespace _ {

// The owning serve() operation cancels its handlers on close. The handle
// API lets already started handlers finish and discards their responses.
struct ServerLifetime {
  // Each active request keeps this state alive through its last cleanup,
  // including completion after the owning loop has already stopped.
  xpp::_::TaskCleanup                   cleanup;
  bool                                  destroyed       = false;
  bool                                  cancel_handlers = false;
  bool                                  drained         = false;
  size_t                                sessions        = 0;
  sync::CancellationToken               shutdown;
  Option<PromiseWaker>                  waiter;
  Option<PromiseResolver<Result<void>>> stop_resolver;

  void stop() {
    XPP_IF_SOME(resolver, stop_resolver.take()) {
      resolver->resolve(Result<void>(xpp::ok));
    }
  }

  void finish_session() {
    --sessions;
    notify();
  }

  void notify() {
    if (!drained || sessions) return;
    XPP_IF_SOME(ready, waiter.take()) {
      ready->wake();
    }
    stop();
  }
};

struct ReqState : xpp::_::ReadyTask {
  ReqState(xHttpCtx *ctx, Arc<ServerLifetime> server) : ctx(ctx), server(std::move(server)) {}

  xHttpCtx            *ctx;
  Arc<ServerLifetime>  server;
  IncomingBody         input;
  Option<PromiseWaker> waiter;
  Option<PromiseWaker> group;
  Option<Response>     reply;
#if X_TRACING
  tracing::Span span;
  // A final write can synchronously run on_close before its result is
  // known. The native response trace owns this reference through that write.
  Option<Arc<ReqState>> trace_owner;

  static void end_trace(void *arg, uint64_t status) noexcept {
    auto keep = static_cast<ReqState *>(arg)->trace_owner.take();
    finish_server_trace(keep->span, status);
  }
#endif
  bool                 closed = false;
  bool                 tunnel = false;

  // Independent references held by the C stream and the ready queue.
  // on_close releases the first. Only the completion producer touches
  // the second until dispatch takes it on the connection's loop.
  Option<Arc<ReqState>> upload;
  Option<Arc<ReqState>> queued;
  bool                  failed = false;
};

inline const xHttpRouteInfo *xpp_router_resolve(void *router, xHttpCtx * /*ctx*/) {
  return static_cast<xHttpRouteInfo *>(router);
}

/* ── Server internals (stable heap address — dispatch back-pointers) ─ */

class ServerImpl : public xpp::_::LoopTask {
public:
  xErrno open();

  ~ServerImpl() {
    // A forced stop drops the service before it can poll the normal drain.
    // Transfer that wait to the enclosing task's join before cancelling.
    if (lifetime->cancel_handlers && lifetime->sessions) lifetime->cleanup.begin();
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
      lifetime->stop_resolver.take().unwrap().reject(AsyncError::Cancelled);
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

  xHttpServer            m_server = nullptr;
  xEventLoop             m_loop   = nullptr;
  CString                m_host;
  uint16_t               m_port            = 0;
  uint16_t               m_bound_port      = 0;
  uint64_t               m_idle_timeout_ms = 60000;
  Router                 m_router; ///< all routing + middleware
  xHttpRouteInfo         m_route = {};
#if X_TRACING
  tracing::Subscriber m_subscriber;
#endif
  Option<net::TlsConfig> m_tls;
  bool                   m_http3  = false;
  Arc<ServerLifetime>    lifetime = Arc<ServerLifetime>::make();
};

/* ── Response writing (handler completed) ──────────────────────────── */

inline bool write_fields(xHttpCtx *ctx, const HeaderMap &fields,
                         xErrno (*append)(xHttpCtx *, const char *, const char *)) {
  HeaderBuffer text;
  for (auto kv : fields) {
    if (has_nul(kv.first) || has_nul(kv.second)) return false;
    char *name                            = text.space(kv.first.len() + kv.second.len() + 2);
    char *value                           = HeaderBuffer::copy(name, kv.first);
    *value++                              = '\0';
    *HeaderBuffer::copy(value, kv.second) = '\0';
    if (append(ctx, name, value) != xErrno_Ok) return false;
  }
  return true;
}

inline bool write_headers(xHttpCtx *ctx, const Response &resp) {
  xHttpCtxSetStatus(ctx, resp.status_code());
  return write_fields(ctx, resp.headers(), xHttpCtxSetHeader);
}

inline bool write_trailers(xHttpCtx *ctx, const HeaderMap &fields) {
  return fields.empty() || write_fields(ctx, fields, xHttpCtxSetTrailer);
}

// Borrow directly from the current chunk. TryWrite copies synchronously
// on success and takes no bytes on backpressure. Bound each submission
// so a multi-megabyte producer chunk cannot bypass the write watermark.
struct StreamResponse final : xpp::_::PromiseNode<void> {
  StreamResponse(xHttpCtx *ctx, Arc<ReqState> conn, Response response)
      : ctx(ctx), conn(std::move(conn)), source(response.into_body()),
        trailers(std::move(response.m_trailers)) {
    if (response.ends_on_shutdown())
      shutdown = xpp::_::_extract_node(this->conn->server->shutdown.cancelled());
  }

  // The C request owns ReqState through on_close, even if the task ends
  // before a queued write can resume.
  static void writable(xHttpCtx *, void *arg) {
    auto &request = *static_cast<ReqState *>(arg);
    XPP_IF_SOME(waiter, request.waiter) {
      waiter->wake();
    }
  }

  void finish(bool failed) {
    XPP_IF_SOME(fields, trailers) {
      if (!failed) failed = !write_trailers(ctx, fields->get());
    }
    if (!started) {
      if (failed) xHttpCtxSetStatus(ctx, 500);
      xHttpCtxSend(ctx, nullptr, 0);
    } else if (failed) {
      xHttpCtxAbortStream(ctx);
    } else {
      xHttpCtxEndStream(ctx);
    }
  }

  // While the transport owns the next wake, the producer cannot poll
  // its own deadline. Only a stalled, timed stream needs this alarm.
  bool write_expired(const PromiseContext &cx) {
    if (!write_alarm) {
      const auto *stream = source.body.stream_source();
      if (!stream || stream->write_deadline_ns == UINT64_MAX) return false;
      write_alarm = xpp::_::_extract_node(xpp::_::adapt_on_loop<void, TimerAdapter>(
        xpp::_::TimerDeadline{stream->write_deadline_ns}));
    }
    return write_alarm->poll(cx).is_some();
  }

  Option<Void> poll(const PromiseContext &cx) override {
    conn->waiter = none;
    if (!conn->closed && write_alarm && write_expired(cx)) {
      xHttpCtxAbortStream(ctx);
      return Void{};
    }
    while (!conn->closed) {
      if (shutdown && shutdown->poll(cx)) {
        if (!chunk.empty())
          xHttpCtxAbortStream(ctx);
        else
          finish(false);
        break;
      }
      if (cx.failed()) return none;
      if (chunk.empty()) {
        xpp::_::StreamStep<Result<Bytes>> next;
        bool                       failed = false;
        XPP_TRY {
          next = source.poll_next(cx, budget);
        }
        XPP_CATCH(...) {
          failed = true;
        }
        if (failed || cx.take_failure()) {
          if (!conn->closed) finish(true);
          break;
        }
        // A user-supplied on_drain callback can close the server.
        if (conn->closed) break;
        if (!next) {
          conn->waiter = cx.waker();
          return none;
        }
        XPP_IF_SOME(item, next.unwrap()) {
          if (item->is_err()) {
            finish(true);
            break;
          }
          chunk = std::move(**item);
        }
        else {
          finish(false);
          break;
        }
      } else if (!cx.consume_budget()) {
        return none;
      }
      constexpr size_t kMaxWrite = 16 * 1024;
      const size_t     left      = chunk.size() - offset;
      const size_t     count     = left < kMaxWrite ? left : kMaxWrite;
      auto             data      = reinterpret_cast<const char *>(chunk.data() + offset);
      auto             rc        = xHttpCtxTryWrite(ctx, data, count, writable, conn.get());
      if (rc == xErrno_Again || rc == xErrno_Busy) {
        // An unrelated wake can repoll this task while the same callback
        // is armed. Retain these bytes until the writer accepts them.
        if (!write_alarm && write_expired(cx)) {
          xHttpCtxAbortStream(ctx);
          break;
        }
        conn->waiter = cx.waker();
        return none;
      }
      if (rc != xErrno_Ok) break;
      write_alarm.reset();
      offset += count;
      if (offset == chunk.size()) {
        chunk  = Bytes();
        offset = 0;
      }
      started = true;
    }
    return Void{};
  }

  xHttpCtx        *ctx;
  Arc<ReqState>    conn;
  BodyChunks                   source;
  Option<Trailers>             trailers;
  xpp::_::StreamBudget         budget;
  Bytes                        chunk;
  size_t                       offset  = 0;
  bool             started = false;
  xpp::_::OwnPromiseNode<void> shutdown;
  xpp::_::OwnPromiseNode<void> write_alarm;
};

inline void fail_request(ReqState &request) {
  // After the first chunk the status is already on the wire. Only abort
  // this stream, even when its connection carries other requests.
  if (request.closed) return;
  auto rc = xHttpCtxAbortStream(request.ctx);
  if (rc == xErrno_Ok || request.closed) return;
  xHttpCtxSetStatus(request.ctx, 500);
  xHttpCtxSend(request.ctx, "Internal Server Error", 21);
}

// A channel must be consumed while its producers can still run. A regular
// response stays on the loop until the whole request subtree has joined.
struct ServerHandler final : xpp::_::PromiseNode<void> {
  ServerHandler(Router::HandlerFn endpoint, Request req, Arc<ReqState> conn)
      : endpoint(std::move(endpoint)), request(std::move(req)), conn(std::move(conn)) {}

  Option<Void> poll(const PromiseContext &cx) override {
    if (stream) return stream->poll(cx);
    conn->waiter = none;
    // Let a pending body read observe an interrupted upload once.
    if (conn->server->cancel_handlers && conn->closed &&
        (conn->server->destroyed || !child || conn->input.error->is_none()))
      return Void{};
    if (!child) {
      request.m_owner = cx.waker();
      request.m_contended =
        !conn->closed && request.version() == Version::H2 && xHttpCtxActiveRequests(conn->ctx) > 1;
      request.body()  = conn->input.take_body();
      child           = xpp::_::_extract_node(endpoint(std::move(request)));
    }
    auto result = child->poll(cx);
    if (cx.failed()) return none;
    if (conn->server->cancel_handlers) {
      if (conn->closed) return cx.fail(xpp::_::cancelled_join());
      if (!result) conn->waiter = cx.waker();
    }
    if (!result) return none;
    if (conn->closed) return Void{};
    auto &reply = result.unwrap();
    if (!reply) {
      xHttpCtxSetStatus(conn->ctx, 500);
      xHttpCtxSend(conn->ctx, "Internal Server Error", 21);
      return Void{};
    }
    auto &response = *reply;
    if (!response.body().is_channel()) {
      conn->reply = std::move(response);
      return Void{};
    }
    if (!write_headers(conn->ctx, response)) {
      fail_request(*conn);
      return Void{};
    }
    stream = xpp::_::_extract_node(
      io::_::operation<void, StreamResponse>(conn->ctx, conn, std::move(response)));
    return stream->poll(cx);
  }

  Router::HandlerFn                        endpoint;
  Request                                  request;
  Arc<ReqState>                            conn;
  xpp::_::OwnPromiseNode<Result<Response>> child;
  xpp::_::OwnPromiseNode<void>             stream;
};

// Only a protocol upgrade needs another task after the HTTP handler has
// joined. Allocate its driver before switching protocols in start().
struct UpgradeSession final : xpp::_::PromiseNode<void> {
  UpgradeSession(Arc<ReqState> conn, Upgrade::Owner upgrade)
      : conn(std::move(conn)), upgrade(std::move(upgrade)) {}

  Option<Void> poll(const PromiseContext &cx) override {
    if (!session) {
      if (conn->closed) return Void{};
      // Hijacking closes the HTTP stream synchronously. CONNECT keeps it
      // until the tunnel ends, including when the server drains.
      if (upgrade->mode == Upgrade::Mode::Hijack) conn->group = none;
      session      = xpp::_::_extract_node(upgrade->start(conn->ctx));
      conn->tunnel = upgrade->mode == Upgrade::Mode::Connect;
      if (conn->tunnel && conn->closed) return Void{};
    }
    auto result = session->poll(cx);
    if (result && (conn->closed || conn->tunnel))
      xpp::_::TaskState::request_local(cx.waker(), true);
    return result;
  }
  Arc<ReqState>                conn;
  Upgrade::Owner               upgrade;
  xpp::_::OwnPromiseNode<void> session;
};

// The last child or cleanup ticket may finish on another worker. Publish
// just one ready entry, never dereference the HTTP context on that thread.
struct RequestOutput {
  struct ResultSlot {};

  xpp::_::LoopRef owner;
  Arc<ReqState>   request;

  // Count both HTTP and upgraded sessions until their task trees finish,
  // including any cleanup acknowledged after the body has been destroyed.
  static void start(const Arc<ReqState> &conn, Promise<void> body) {
    using Driver              = xpp::_::SpawnState<void, RequestOutput>;
    const auto         &owner = xpp::_::LoopState::get(EventLoop::current());
    xpp::_::TaskOptions options;
    options.lazy_root = true;
    auto driver       = Driver::make(&owner, std::move(body), RequestOutput{owner, conn}, options);
#if X_TRACING
    // A request is an independent root. Bind its own span before admitting
    // the task so even the initial queue wait carries the incoming trace.
    driver->trace.span = conn->span;
#endif
    conn->group       = driver->waker;
    ++conn->server->sessions;
    driver.schedule(owner);
  }

  void operator()(Option<Void> &&, xpp::_::Failure failure, bool) {
    auto *state     = request.get();
    state->failed   = static_cast<bool>(failure);
    state->dispatch = &deliver;
    state->queued   = std::move(request);
    if (!owner->enqueue(state)) state->queued.take();
  }

  static void deliver(xpp::_::ReadyTask *entry, bool closing) {
    auto conn   = static_cast<ReqState *>(entry)->queued.take();
    conn->group = none;
    // CONNECT has already sent either the handshake or a rejection.
    if (!closing && !conn->closed && !conn->tunnel) {
      XPP_TRY {
        if (conn->failed) {
          fail_request(*conn);
        } else {
          XPP_IF_SOME(response, conn->reply.take()) {
            if (auto upgrade = Upgrade::take(*response)) {
              start(conn, io::_::operation<void, UpgradeSession>(conn, std::move(upgrade)));
            } else if (write_headers(conn->ctx, *response) &&
                       write_trailers(conn->ctx, response->trailers())) {
              Bytes bytes = response->into_body().into_once_bytes();
              xHttpCtxSend(conn->ctx, reinterpret_cast<const char *>(bytes.data()), bytes.size());
            } else {
              fail_request(*conn);
            }
          }
        }
      }
      XPP_CATCH(...) {
        fail_request(*conn);
      }
    }
    conn->server->finish_session();
  }
};

/* ── C callback trampolines ────────────────────────────────────────── */

inline Result<Request> make_request(xHttpCtx *ctx) {
  auto builder = Request::builder();
  XPP_IF_SOME(method, Method::from_string(ctx->method)) {
    builder.method(*method);
  }
  else {
    return err(Error(Error::Kind::Protocol, String::from_utf8("invalid request method").unwrap()));
  }
  builder.url(ctx->url ? ctx->url : "/");
  if (!parse_header_lines(builder, ctx->headers, ctx->headers_len))
    return err(Error(Error::Kind::Protocol, String::from_utf8("invalid request header").unwrap()));
  auto request = builder.body();
  XPP_IF_OK(parsed, request) {
    parsed->m_version = negotiated_version(ctx->http_version);
  }
  return request;
}

inline int srv_on_request_cb(xHttpCtx *ctx, void *arg) {
  auto *impl = static_cast<ServerImpl *>(arg);
  if (!impl->m_server) return 1;

  XPP_TRY {
    auto parsed = make_request(ctx);
    if (parsed.is_err()) {
      xHttpCtxSetStatus(ctx, 400);
      xHttpCtxSend(ctx, nullptr, 0);
      return 1;
    }
    auto conn  = Arc<ReqState>::make(ctx, impl->lifetime);
    auto match = impl->m_router.match(*parsed);
#if X_TRACING
    if (impl->m_subscriber) {
      const auto subscriber = impl->m_subscriber;
      conn->span            = server_span(subscriber, *parsed, match);
      if (conn->server->destroyed) return 1;
      const auto context = conn->span.context();
      if (context.sampled()) {
        const bool http = context.role() == tracing::SpanRole::HttpServer;
        if (http) conn->trace_owner = conn;
        const auto rc = xHttpCtxBeginTrace(ctx, subscriber.native_context(context, 0),
                                           http ? &ReqState::end_trace : nullptr, conn.get());
        if (rc != xErrno_Ok) conn->trace_owner = none;
      }
    }
    tracing::_::Activation activate(conn->span);
    if (conn->server->destroyed) return 1;
#endif
    auto endpoint = impl->m_router.compose_matched(*parsed, std::move(match));
    if (conn->server->destroyed) return 1;
    auto handler =
      io::_::operation<void, ServerHandler>(std::move(endpoint), std::move(*parsed), conn);
    RequestOutput::start(conn, std::move(handler));
    // The first poll and final delivery are queued, even on this loop.
    conn->upload = conn;
    xHttpCtxSetUser(ctx, conn.get());
    return 0;
  }
  XPP_CATCH(...) {
    return 1; // libx sends 500 and skips on_data/on_done.
  }
}

inline int srv_on_data_cb(const char *data, size_t len, void *arg) {
  auto &upload  = *static_cast<ReqState *>(arg);
  auto &request = upload.input;
  if (request.finished) return 0;
  XPP_TRY {
    auto sent = request.push(Bytes::copy(data, len));
    if (sent.is_ok()) return 0;
    auto &failure = sent.unwrap_err();
    if (failure.kind == sync::mpsc::TrySendError<Bytes>::Full) {
      // The pending send owns this chunk. Closing the request or dropping
      // its reader also wakes the waiting task.
      auto *ctx   = upload.ctx;
      auto  state = upload.upload;
      if (xHttpCtxPauseBody(ctx) != xErrno_Ok) return 1;
      xpp::_::spawn_detached(request.tx.unwrap().send(std::move(failure.value)).then([ctx, state] {
        if (!state.as_deref()->closed) xHttpCtxResumeBody(ctx);
      }));
      return 0;
    }
  }
  XPP_CATCH(...) {
    return 1;
  }
  // An early reply can drop the reader. Consume the rest of this upload
  // so the connection can carry the next request.
  request.finish();
  return 0;
}

inline void srv_on_done_cb(xHttpCtx *, void *arg) {
  static_cast<ReqState *>(arg)->input.finish();
}

inline void srv_on_close_cb(xHttpCtx *ctx, void *) {
  auto *upload = static_cast<ReqState *>(xHttpCtxUser(ctx));
  if (!upload) return;
  xHttpCtxSetUser(ctx, nullptr);
  auto  keep   = upload->upload.take();
  auto &state  = *keep;
  state.closed = true;
  state.reply  = none;
  if (!state.input.finished) {
    // A disconnect during an upload skips on_done. Publish the error
    // before dropping the sender and waking the pending body reader.
    *state.input.error =
      xpp::some(Error(Error::Kind::Body, String::from_utf8("request body interrupted").unwrap()));
    state.input.finish();
  }
  if (state.tunnel || (state.server->cancel_handlers &&
                       (state.server->destroyed || !state.waiter || !*state.input.error))) {
    XPP_IF_SOME(group, state.group) {
      xpp::_::TaskState::request_local(*group, true);
      return;
    }
  }
  XPP_IF_SOME(waiter, state.waiter) {
    waiter->wake();
  }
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
#if X_TRACING
  auto subscriber = tracing::current();
  if (subscriber.distributed()) {
    m_subscriber               = std::move(subscriber);
    conf.manual_response_trace = 1;
  }
#endif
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
    if (server.lifetime->destroyed) return cx.cancel();
    if (!server.m_server) {
      const auto rc = server.open();
      if (rc == xErrno_Cancelled) return cx.cancel();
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

struct WorkerConfig {
  WorkerConfig(size_t count, ServeOptions &options, PromiseResolver<void> ready)
      : tls(std::move(options.tls)), idle_timeout_ms(options.idle_timeout_ms), starting(count),
        ready(std::move(ready)) {}

#ifdef X_HAS_HTTP3
  // Startup can be cancelled while a worker is still inside its factory.
  // Only the listener owns the socket. This reference protects late joins.
  xQuicDispatcher dispatcher = nullptr;
  ~WorkerConfig() {
    if (dispatcher) xRelease(dispatcher);
  }
#endif

  xErrno configure(xHttpServer server, size_t index) const {
#ifdef X_HAS_HTTP3
    if (dispatcher) return xHttpServerJoinHttp3(server, dispatcher, index, tls.unwrap().raw());
#else
    (void)index;
#endif
    return tls ? xHttpServerSetTls(server, tls.unwrap().raw()) : xErrno_Ok;
  }

  const Option<net::TlsConfig> tls;
  const uint64_t               idle_timeout_ms;
  std::atomic<size_t>          starting;
  PromiseResolver<void>        ready;
};

using RouterFactory = Callback<Router()>;
using FdReceiver    = net::_::AcceptQueue::Receiver;

inline Error serve_error(const char *reason, Error::Kind kind = Error::Kind::Io) {
  return Error(kind, String::from_utf8(reason).unwrap());
}

// Construct, poll and destroy the router and its connections on one loop.
struct ServeWorker final : xpp::_::PromiseNode<Result<void>> {
  ServeWorker(Arc<WorkerConfig> config, size_t index, FdReceiver incoming, Router router)
      : config(std::move(config)), index(index), incoming(std::move(incoming)) {
    server.m_router                  = std::move(router);
    server.m_idle_timeout_ms         = this->config->idle_timeout_ms;
    server.lifetime->cancel_handlers = true;
  }

#if X_TRACING
  void accept_tls_client(int fd) {
    const xTraceContext worker = xTraceCurrent();
    if (worker.trace_id || !worker.task_id) {
      xHttpServerAcceptFd(server.m_server, fd);
      return;
    }
    // The worker task is long-lived; each TLS connection samples by its own subject.
    const tracing::Subscriber subscriber = tracing::current();
    const xTraceContext       previous   = xTraceSwap(subscriber.native_context());
    xHttpServerAcceptFd(server.m_server, fd);
    xTraceSwap(previous);
  }
#endif

  Option<Result<void>> poll(const PromiseContext &cx) override {
    if (server.lifetime->destroyed) return cx.cancel();
    if (!server.m_server) {
      auto rc = server.open();
      if (rc == xErrno_Cancelled) return cx.cancel();
      if (rc != xErrno_Ok) return Result<void>(err, serve_error("cannot create HTTP worker"));
      if (config->configure(server.m_server, index) != xErrno_Ok)
        return Result<void>(err, serve_error("cannot configure HTTPS worker", Error::Kind::Tls));
      if (config->starting.fetch_sub(1) == 1) config->ready.resolve();
    }

    while (!draining) {
      if (!receive) receive = xpp::_::_extract_node(incoming.recv());
      auto next = receive->poll(cx);
      if (!next) return none;
      receive.reset();
      auto fd = std::move(next).unwrap();
      if (!fd) {
        draining = true;
        if (server.shutdown() != xErrno_Ok)
          return Result<void>(err, serve_error("cannot drain HTTP worker"));
        break;
      }
      // As with a local listener, a failed connection consumes its fd
      // without taking down the other clients on this worker.
#if X_TRACING
      if (config->tls) {
        accept_tls_client(fd.unwrap().release());
        continue;
      }
#endif
      xHttpServerAcceptFd(server.m_server, fd.unwrap().release());
    }
    if (server.lifetime->drained && !server.lifetime->sessions) return Result<void>(ok);
    server.lifetime->waiter = cx.waker();
    return none;
  }

  Arc<WorkerConfig>                                  config;
  size_t                                             index;
  FdReceiver                                         incoming;
  xpp::_::OwnPromiseNode<Option<net::_::AcceptedFd>> receive;
  ServerImpl                                         server;
  bool                                               draining = false;
};

struct ServeWorkers final : xpp::_::PromiseNode<Result<void>>, xpp::_::LoopTask {
  ServeWorkers(task::Scope scope, net::TcpListener listener, Vec<Executor> workers,
               RouterFactory factory, ServeOptions options)
      : listener(std::move(listener)), workers(std::move(workers)), factory(std::move(factory)),
        options(std::move(options)), jobs(std::move(scope)) {
    if (this->options.shutdown) shutdown = xpp::_::_extract_node(std::move(this->options.shutdown));
    cancel = [](LoopTask *task) {
      auto &self     = *static_cast<ServeWorkers *>(task);
      self.cancelled = true;
      self.stop();
      self.jobs.abort_all();
    };
  }

  ~ServeWorkers() override {
    stop();
#ifdef X_HAS_HTTP3
    xQuicDispatcherDestroy(dispatcher);
#endif
  }

  void stop() {
    if (!raw) return;
    xListDel(this);
    bool rebind = loop != xEventLoopCurrent();
    if (rebind) xEventLoopEnter(loop);
    xTcpListenerDestroy(raw);
#ifdef X_HAS_HTTP3
    // A pending ready promise means workers are still joining a paused
    // dispatcher. Once started, keep routing existing sessions until the
    // last worker has finished its HTTP/3 GOAWAY and body drain.
    if (dispatcher && !ready) xQuicDispatcherDrain(dispatcher);
#endif
    if (rebind) xEventLoopLeave();
    raw = nullptr;
    connections.close();
  }

  void bind() {
    loop = xEventLoopCurrent();
    if (!loop || workers.empty() || !factory || !options.queue_capacity) {
      failure = serve_error("serve requires an event loop, workers, a router factory and capacity");
      return;
    }
    if (options.idle_timeout_ms > INT_MAX ||
        options.queue_capacity > SIZE_MAX / sizeof(net::_::AcceptedFd)) {
      failure = serve_error("HTTP worker limits are out of range");
      return;
    }
    const auto &owner = xpp::_::LoopState::get(loop);
    if (owner->stopping()) {
      cancelled = true;
      return;
    }
    if (options.http3 && (!options.tls || !xHttpServerSupportsHttp3())) {
      failure = serve_error("HTTP/3 requires TLS and HTTP/3 support", Error::Kind::Protocol);
      return;
    }
#ifdef X_HAS_HTTP3
    if (options.http3) {
      const auto     address = listener.local_addr();
      net::_::IpText text;
      if (!address || xQuicDispatcherBind(net::_::format_ip(text, address.unwrap().ip()),
                                          address.unwrap().port(), workers.len(),
                                          options.queue_capacity, &dispatcher) != xErrno_Ok) {
        failure = serve_error("cannot bind HTTP/3 to the listener port");
        return;
      }
    }
#endif
    raw = std::move(listener).into_raw();
    if (!raw) {
      failure = serve_error("serve requires an idle TCP listener on its owning loop");
      return;
    }
    owner->track(this);
  }

  void launch() {
    auto started = xpp::async<void>();
    auto config  = Arc<WorkerConfig>::make(workers.len(), options, std::move(started.second));
    ready        = xpp::_::_extract_node(std::move(started.first));
#ifdef X_HAS_HTTP3
    if (dispatcher) {
      xRetain(dispatcher);
      config->dispatcher = dispatcher;
    }
#endif
    for (size_t index = 0; index < workers.len(); ++index) {
      jobs.spawn_on(
        workers[index],
        [config, index](RouterFactory make, FdReceiver rx) {
          return io::_::operation<Result<void>, ServeWorker>(config, index, std::move(rx), make());
        },
        factory, connections.subscribe(options.queue_capacity));
    }
    workers.clear();
    factory = nullptr;
  }

  void poll_listener(const PromiseContext &cx) {
    if (!loop) bind();
    if (raw && shutdown && shutdown->poll(cx)) {
      stop();
      shutdown.reset();
    }
    if (cx.failed()) return;
    if (raw && !workers.empty()) launch();
    if (raw && ready && ready->poll(cx)) {
      ready.reset();
#ifdef X_HAS_HTTP3
      if (dispatcher && xQuicDispatcherStart(dispatcher) != xErrno_Ok) {
        failure = serve_error("cannot start HTTP/3 dispatch");
        return;
      }
#endif
    }
    if (!raw || ready) return;
    if (connections.arm(raw, cx) != xErrno_Ok)
      failure = serve_error("cannot update HTTP listener");
    else if (options.on_ready && !cx.failed()) {
      auto notify = std::move(options.on_ready);
      notify();
    }
  }

  // Consume every failed poll so the remaining joins can make progress.
  // Cancellation of a sibling must not replace the original error.
  void record_failure(xpp::_::Failure error) {
    if (!failure && !exception) exception = std::move(error);
  }

  Option<Result<void>> poll(const PromiseContext &cx) override {
    if (loop && raw && !cx.require_loop(loop)) return none;
    XPP_TRY {
      poll_listener(cx);
      if (cx.failed()) record_failure(cx.take_failure());
    }
    XPP_CATCH(...) {
      record_failure(xpp::_::current_failure());
    }
    for (;;) {
      if (failure || exception) {
        stop();
        jobs.abort_all();
      }
      if (jobs.empty()) break;
      if (!joined) joined = xpp::_::_extract_node(jobs.join_next());
      XPP_TRY {
        auto result = joined->poll(cx);
        if (cx.failed()) {
          record_failure(cx.take_failure());
        } else {
          if (!result) return none;
          auto status = std::move(result).unwrap().unwrap();
          if (!failure && !exception && !status) failure = std::move(status).unwrap_err();
        }
      }
      XPP_CATCH(...) {
        record_failure(xpp::_::current_failure());
      }
      joined.reset();
    }
    if (cancelled) return cx.cancel();
    if (exception) return cx.fail(std::move(exception));
    if (failure) return Result<void>(err, failure.take().unwrap());
    return Result<void>(ok);
  }

  net::TcpListener                             listener;
  Vec<Executor>                                workers;
  RouterFactory                                factory;
  ServeOptions                                 options;
  xEventLoop                                   loop = nullptr;
  xTcpListener                                 raw  = nullptr;
#ifdef X_HAS_HTTP3
  xQuicDispatcher dispatcher = nullptr;
#endif
  task::JoinSet<Result<void>>                  jobs;
  xpp::_::OwnPromiseNode<void>                 shutdown, ready;
  xpp::_::OwnPromiseNode<Option<Result<void>>> joined;
  net::_::AcceptQueue                          connections;
  bool                                         cancelled = false;
  Option<Error>                                failure;
  xpp::_::Failure                              exception;
};

// Start on the loop that polls the listener. On abort the enclosing
// scope still joins worker teardown after the accept operation is gone.
struct ServeGroup {
  net::TcpListener      listener;
  Option<Vec<Executor>> workers;
  RouterFactory         factory;
  ServeOptions          options;

  Promise<Result<void>> operator()(task::Scope scope) {
    auto targets = workers ? std::move(workers).unwrap() : Executor::current_workers();
    return io::_::operation<Result<void>, ServeWorkers>(std::move(scope), std::move(listener),
                                                        std::move(targets), std::move(factory),
                                                        std::move(options));
  }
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

/// Serve one TCP port on a set of executors. Each executor runs its own
/// copy of the factory. Poll the service on the listener's loop. Resolving
/// options.shutdown drains every worker, dropping the promise aborts them.
inline Promise<Result<void>> serve(net::TcpListener listener, Vec<Executor> workers,
                                   Callback<Router()> factory, ServeOptions options = {}) {
  return task::scope(
    _::ServeGroup{std::move(listener), std::move(workers), std::move(factory), std::move(options)});
}

/// Construct one router per worker of the runtime driving the listener.
/// On a standalone loop the factory runs once on that loop.
inline Promise<Result<void>> serve(net::TcpListener listener, Callback<Router()> factory,
                                   ServeOptions options = {}) {
  return task::scope(
    _::ServeGroup{std::move(listener), none, std::move(factory), std::move(options)});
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
      rc = listen(impl.m_server, impl.m_host.c_str(), impl.m_port, impl.m_tls.unwrap().raw());
    } else {
      rc = xHttpServerListen(impl.m_server, impl.m_host.c_str(), impl.m_port);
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
    m_host = xpp::_::optional_c_string(host);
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
    if (!m_host)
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
    auto impl               = Own<_::ServerImpl>(xpp::_::new_object<_::ServerImpl>());
    impl->m_host            = m_host.unwrap();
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
  Option<CString>        m_host            = CString("127.0.0.1");
  uint16_t               m_port            = 8080;
  uint64_t               m_idle_timeout_ms = 60000;
  Router                 m_router;
  Option<net::TlsConfig> m_tls;
  bool                   m_http3 = false;
};

inline ServerBuilder Server::builder() {
  return ServerBuilder();
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_SERVER_H
