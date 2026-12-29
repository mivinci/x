/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_SERVER_H
#define XPP_GRPC_SERVER_H

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/c_string.h>
#include <xpp/grpc/call.h>
#include <xpp/grpc/framing.h>
#include <xpp/grpc/metadata.h>
#include <xpp/grpc/protocol.h>
#include <xpp/grpc/status.h>
#include <xpp/http/body.h>
#include <xpp/http/callback.h>
#include <xpp/http/header.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/server.h>
#include <xpp/http/status.h>
#include <xpp/http/trailers.h>
#include <xpp/http/version.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/option.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service.h>
#include <xpp/service/core.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/string.h>
#include <xpp/task/scope.h>
#include <xpp/vec.h>

namespace xpp {
namespace grpc {

/// Borrowed by a handler until it finishes producing the reply. Use scope()
/// for owned child work. Join any child needed for the reply. Finishing
/// the reply stops remaining work. Read the deadline with service_deadline_ns().
class Context {
public:
  Context(http::Request &request, Metadata metadata)
      : m_request(request), m_metadata(std::move(metadata)) {}

  Context(const Context &)            = delete;
  Context &operator=(const Context &) = delete;

  task::Scope scope() const {
    return m_request.scope();
  }

  const Metadata &metadata() const {
    return m_metadata;
  }

  /// Set response metadata before returning the first response.
  Metadata &headers() {
    return m_headers;
  }

  /// Fields added before the last message accompany the terminal status.
  Metadata &trailers() {
    return m_trailers;
  }

private:
  const http::Request &m_request;
  Metadata             m_metadata, m_headers, m_trailers;
};

namespace _ {

inline http::ResponseBuilder response_builder(http::HeaderMap fields) {
  auto builder = http::Response::builder();
  builder.headers(std::move(fields)).header("content-type", "application/grpc");
  return builder;
}

// With no response messages the initial HEADERS can also end the stream.
inline http::Response failed_response(Status status, http::HeaderMap fields = {}) {
  if (status.is_ok()) status = Status(Code::Internal, "error with OK status");
  write_status(fields, status);
  return response_builder(std::move(fields)).body();
}

inline Result<uint64_t> request_deadline(const http::HeaderMap &headers) {
  auto values = headers.get_all("grpc-timeout");
  if (values.empty()) return ok(UINT64_MAX);
  if (values.size() == 1) {
    XPP_IF_SOME(ns, parse_timeout(*values.begin())) {
      const auto now = xpp::_::service_now_ns();
      return ok(*ns < UINT64_MAX - now ? now + *ns : UINT64_MAX);
    }
  }
  return err(Status(Code::InvalidArgument, "invalid grpc-timeout"));
}

template <class Input> struct Session {
  Session(const ServicePolicy &policy, http::Request request, Metadata metadata, uint64_t deadline,
          size_t limit)
      : call(policy), request(std::move(request)), context(this->request, std::move(metadata)),
        limit(limit) {
    call.begin(deadline, Call::Side::Server, this->request.url());
  }

  http::ResponseBuilder response() {
    http::HeaderMap headers;
    context.headers().append_to(headers);
    return response_builder(std::move(headers));
  }

  http::Response fail(Status status) {
    if (status.is_ok()) status = Status(Code::Internal, "error with OK status");
    call.finish(status.code());
    http::HeaderMap fields;
    context.headers().append_to(fields);
    context.trailers().append_to(fields);
    return failed_response(std::move(status), std::move(fields));
  }

  http::HeaderMap finish(const Status &status) {
    http::HeaderMap fields;
    context.trailers().append_to(fields);
    write_status(fields, status);
    // The HTTP request joins the entire subtree before delivering a
    // buffered reply. A leftover producer must not keep that join alive.
    if (status.is_ok() && !call.service.children().empty())
      xpp::_::TaskPollScope::abort(call.service.children());
    call.finish(status.code());
    return fields;
  }

  Call          call;
  http::Request request;
  Context       context;
  size_t        limit;
  // A handler can borrow its request from a coroutine or returned stream.
  Option<Input> argument;
};

template <class T> struct DecodeInput final : xpp::_::StreamSource<Result<T>> {
  DecodeInput(http::Body body, size_t limit) : input(std::move(body), limit) {}

  xpp::_::StreamStep<Result<T>> poll_next(const PromiseContext &cx,
                                          xpp::_::StreamBudget &budget) override {
    auto next = input.poll_next(cx, budget);
    if (!next) return none;
    XPP_IF_SOME(frame, next.unwrap()) {
      auto result = std::move(*frame).and_then(&decode_message<T>);
      if (!result) input.close();
      return Option<Result<T>>(std::move(result));
    }
    return Option<Result<T>>(none);
  }

  void detach() noexcept override {
    input.detach();
  }

  FrameSource input;
};

// Retain the handler object as well as the context. A coroutine or a
// returned stream may borrow either across an arbitrary number of polls.
template <class T, class Handler, class Input>
struct EncodeOutput final : xpp::_::StreamSource<http::Result<Bytes>> {
  using Item = http::Result<Bytes>;
  using Read = Result<Option<Bytes>>;

  EncodeOutput(Own<Session<Input>> session, Arc<Handler> handler, Messages<T> stream,
               http::Trailers trailers)
      : session(std::move(session)), handler(std::move(handler)),
        source(xpp::_::StreamAccess::take(stream)), trailers(std::move(trailers)) {}

  ~EncodeOutput() override {
    // The HTTP writer may have timed out in the middle of a frame.
    if (source && session->call.service.expired()) {
      source.reset();
      session->call.finish(Code::DeadlineExceeded);
    }
  }

  xpp::_::StreamStep<Item> poll_next(const PromiseContext &cx,
                                     xpp::_::StreamBudget &budget) override {
    if (!source) return Option<Item>(none);
    auto result = session->call.template poll<Option<Bytes>>(
      cx, [&](const PromiseContext &context) -> Option<Read> {
        auto next = source->poll_next(context, budget);
        if (!next) return none;
        XPP_IF_SOME(item, next.unwrap()) {
          if (item->is_err()) return Read(err, std::move(*item).unwrap_err());
          auto frame = encode_frame(**item, session->limit);
          if (!frame) return Read(err, std::move(frame).unwrap_err());
          return Read(ok, std::move(frame).ok());
        }
        return Read(ok, none);
      });
    if (!result) return none;
    auto &read = result.unwrap();
    XPP_IF_OK(frame, read) {
      XPP_IF_SOME(bytes, *frame) {
        return Option<Item>(Item(ok, std::move(*bytes)));
      }
    }
    source.reset();
    Status status;
    if (!read) {
      status = std::move(read).unwrap_err();
      if (status.is_ok()) status = Status(Code::Internal, "error with OK status");
    }
    trailers.publish(session->finish(status));
    return Option<Item>(none);
  }

  void detach() noexcept override {
    if (source) source->detach();
  }

  Own<Session<Input>>            session;
  Arc<Handler>                   handler;
  xpp::_::StreamInput<Result<T>> source;
  http::Trailers                 trailers;
};

template <class T> Result<T> normalize(Result<T> result) {
  return result;
}
template <class T> Result<T> normalize(T value) {
  return ok(std::move(value));
}

template <class T> Result<T> output(Result<T> value, std::false_type) {
  return value;
}
template <class T> Result<Messages<T>> output(Result<Messages<T>> value, std::true_type) {
  return value;
}
template <class T> Result<Messages<T>> output(Result<Stream<T>> value, std::true_type) {
  return std::move(value).map([](Stream<T> stream) {
    return std::move(stream).map([](T item) { return Result<T>(ok, std::move(item)); });
  });
}

template <class Handler, class Input>
auto invoke(Handler &handler, Context &ctx, Input &&input,
            int) -> decltype(handler(ctx, std::move(input))) {
  return handler(ctx, std::move(input));
}
template <class Handler, class Input>
auto invoke(Handler &handler, Context &, Input &&input,
            long) -> decltype(handler(std::move(input))) {
  return handler(std::move(input));
}

template <class T, class Handler, class Input>
http::Response send_reply(Own<Session<Input>> session, Arc<Handler>, T value, std::false_type) {
  auto frame = encode_frame(value, session->limit);
  XPP_IF_OK(bytes, frame) {
    auto fields = session->finish(Status());
    return session->response().trailers(std::move(fields)).body(std::move(*bytes));
  }
  return session->fail(std::move(frame).unwrap_err());
}

template <class T, class Handler, class Input>
http::Response send_reply(Own<Session<Input>> session, Arc<Handler> handler, Messages<T> stream,
                          std::true_type) {
  auto           builder  = session->response();
  auto           deadline = session->call.service.deadline();
  http::Trailers trailers;
  auto           body = xpp::_::make_stream<http::Result<Bytes>, EncodeOutput<T, Handler, Input>>(
    std::move(session), std::move(handler), std::move(stream), trailers);
  return builder.trailers(std::move(trailers))
    .body(http::Body::from_stream(std::move(body), deadline));
}

template <class Request, class Reply, bool Reads, bool Writes, class Handler>
struct ServerOperation final : xpp::_::PromiseNode<http::Result<http::Response>> {
  using Input  = typename std::conditional<Reads, Messages<Request>, Request>::type;
  using Output = typename std::conditional<Writes, Messages<Reply>, Reply>::type;
  using Raw    = decltype(invoke(std::declval<Handler &>(), std::declval<Context &>(),
                                 std::declval<Input &&>(), 0));

  ServerOperation(Arc<Handler> handler, const ServicePolicy &policy, http::Request request,
                  Metadata metadata, uint64_t deadline, size_t limit)
      : handler(std::move(handler)),
        session(xpp::_::new_object<Session<Input>>(policy, std::move(request), std::move(metadata),
                                                   deadline, limit)) {}

  Option<Result<Input>> read(const PromiseContext &, std::true_type) {
    return Result<Input>(ok, xpp::_::make_stream<Result<Request>, DecodeInput<Request>>(
                               session->request.into_body(), session->limit));
  }

  Option<Result<Input>> read(const PromiseContext &cx, std::false_type) {
    if (!reading) {
      auto *source = xpp::_::promise::allocate<DecodeInput<Request>>(
        nullptr, session->request.into_body(), session->limit);
      reading = xpp::_::_extract_node(io::_::operation<Result<Request>, Single<Request>>(
        xpp::_::StreamInput<Result<Request>>(source)));
    }
    return reading->poll(cx);
  }

  Option<Result<Output>> run(const PromiseContext &cx) {
    if (!session->argument) {
      auto next = read(cx, std::integral_constant<bool, Reads>{});
      if (!next) return none;
      reading.reset();
      auto &input = next.unwrap();
      if (!input) return Result<Output>(err, std::move(input).unwrap_err());
      if (session->call.service.expired()) return none;
      session->argument = std::move(input).ok();
    }
    auto ready = operation.poll(cx, session->call.service, [this]() -> Raw {
      return invoke(*handler, session->context, std::move(session->argument).unwrap(), 0);
    });
    XPP_IF_SOME(value, ready) {
      return output(normalize(std::move(*value)), std::integral_constant<bool, Writes>{});
    }
    return none;
  }

  Option<http::Result<http::Response>> poll(const PromiseContext &cx) override {
    auto result = session->call.template poll<Output>(
      cx, [this](const PromiseContext &context) { return run(context); });
    if (!result) return none;
    operation.reset();
    reading.reset();
    auto &value = result.unwrap();
    XPP_IF_OK(reply, value) {
      return http::Result<http::Response>(
        ok, send_reply<Reply>(std::move(session), std::move(handler), std::move(*reply),
                              std::integral_constant<bool, Writes>{}));
    }
    session->request.body() = http::Body();
    return http::Result<http::Response>(ok, session->fail(std::move(value).unwrap_err()));
  }

  Arc<Handler>                          handler;
  Own<Session<Input>>                   session;
  xpp::_::OwnPromiseNode<Result<Input>> reading;
  xpp::_::ServiceOperation<Raw>         operation;
};

using ResponsePromise = Promise<http::Result<http::Response>>;

inline ResponsePromise immediate(http::Response response) {
  return xpp::resolve(http::Result<http::Response>(ok, std::move(response)));
}

inline http::StatusCode::Value validate_request(const http::Request &request) {
  if (request.version() != http::Version::H2) return http::StatusCode::HttpVersionNotSupported;
  if (!protobuf_content_type(request.headers())) return http::StatusCode::UnsupportedMediaType;
  return http::StatusCode::Ok;
}

// Validation can reject a request before Session takes ownership of the
// server span. Preserve the same status the peer will see on this path.
inline void finish_rejection(Code code) {
#if X_TRACING
  auto span = tracing::current_span();
  if (span.context().role() == tracing::SpanRole::GrpcServer) {
    record_status(span, code);
    span.finish(static_cast<uint64_t>(code));
  }
#else
  (void)code;
#endif
}

inline http::Response reject_request(Status failure) {
  finish_rejection(failure.code());
  return failed_response(std::move(failure));
}

inline http::Response reject_request(http::StatusCode::Value status) {
  if (status == http::StatusCode::Ok)
    return reject_request(Status(Code::Unimplemented, "unknown RPC method"));
  finish_rejection(http_fallback(static_cast<unsigned>(status)));
  return http::Response::builder().status(status).body();
}

template <class Request, class Reply, bool Reads, bool Writes, class Handler> struct Method {
  Arc<Handler>  handler;
  String        path;
  ServicePolicy policy;
  size_t        limit;

  ResponsePromise operator()(http::Request request) const {
    auto status = validate_request(request);
    if (status != http::StatusCode::Ok || request.url() != path)
      return immediate(reject_request(status));
    auto deadline = request_deadline(request.headers());
    if (!deadline) return immediate(reject_request(std::move(deadline).unwrap_err()));
    auto metadata = Metadata::from_headers(request.headers());
    if (!metadata) return immediate(reject_request(std::move(metadata).unwrap_err()));
    using Op = ServerOperation<Request, Reply, Reads, Writes, Handler>;
    return io::_::operation<http::Result<http::Response>, Op>(
      handler, policy, std::move(request), std::move(*metadata), *deadline, limit);
  }
};

} // namespace _

/// Register typed handlers before serving. The shared policy covers queueing,
/// body reads, handler execution and each pull of a streaming reply.
class Server {
  struct Route {
    String                                                                 path;
    http::Callback<http::Router::HandlerFn(const ServicePolicy &, size_t)> bind;
  };

public:
  Server &policy(ServicePolicy policy) {
    m_policy = std::move(policy);
    return *this;
  }

  Server &max_message_size(size_t bytes) {
    m_limit = bytes;
    return *this;
  }

  /// Handler forms are (Request) and (Context &, Request). Stream inputs are
  /// Messages<Request>. A handler may return a value, Result, or either in a Promise.
  template <class Request, class Reply, bool Reads, bool Writes, class Handler>
  void method(const char *path, Handler handler) {
    auto name = String::from_utf8(path).expect("gRPC method path must be valid UTF-8");
    auto fn   = Arc<Handler>::make(std::move(handler));
    m_routes.push(Route{name, [fn, name](const ServicePolicy &policy, size_t limit) {
                          // Router::compose copies its callback for every request. Keep the
                          // path and policy in a single immutable registration per worker.
                          using Method = _::Method<Request, Reply, Reads, Writes, Handler>;
                          auto method  = Arc<Method>::make(Method{fn, name, policy, limit});
                          return http::Router::HandlerFn([method](http::Request request) {
                            return (*method)(std::move(request));
                          });
                        }});
  }

  /// Build one HTTP router on each worker. All copies retain the same
  /// handlers and admission state, so mutable captures need synchronization.
  http::Router router() const {
    http::Router router;
    for (const auto &route : m_routes) {
      auto pattern = String::from_utf8("POST ").unwrap();
      pattern.push_str(route.path);
      auto path = CString::from_string(pattern).unwrap();
      router.route(path.c_str(), route.bind(m_policy, m_limit));
    }
    router.fallback(
      [](http::Request request) { return _::reject_request(_::validate_request(request)); });
#if X_TRACING
    router.mark_rpc_routes();
#endif
    return router;
  }

private:
  ServicePolicy m_policy;
  size_t        m_limit = kDefaultMessageLimit;
  Vec<Route>    m_routes;
};

/// Own the listener and serve on the current runtime's HTTP workers.
/// Dropping the operation cancels the active request scopes.
inline Promise<http::Result<void>> serve(net::TcpListener listener, Server server,
                                         http::ServeOptions options = {}) {
  auto service = Arc<Server>::make(std::move(server));
  return http::serve(
    std::move(listener), [service] { return service->router(); }, std::move(options));
}

} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_SERVER_H
