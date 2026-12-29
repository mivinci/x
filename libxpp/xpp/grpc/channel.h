/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_CHANNEL_H
#define XPP_GRPC_CHANNEL_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/c_string.h>
#include <xpp/grpc/call.h>
#include <xpp/grpc/endpoints.h>
#include <xpp/grpc/framing.h>
#include <xpp/grpc/metadata.h>
#include <xpp/grpc/protocol.h>
#include <xpp/grpc/status.h>
#include <xpp/http/body.h>
#include <xpp/http/callback.h>
#include <xpp/http/client.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/version.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/string.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sys/mutex.h>

#include <x/http/client_pool.h>

namespace xpp {
namespace grpc {

/// A timeout starts at the first poll and includes admission and the whole body.
/// Metadata callbacks run on the polling task. Neither callback borrows wire memory.
struct CallOptions {
  Metadata                        metadata;
  Option<uint64_t>                timeout_ms;
  Option<sync::CancellationToken> cancellation;
  http::Callback<void(Metadata)>  on_headers;
  http::Callback<void(Metadata)>  on_trailers;
  size_t                          max_message_size = kDefaultMessageLimit;
};

namespace _ {

struct Target {
  http::Client      client;
  String            origin;
  Option<Endpoints> endpoints;

  // The logical call already owns the span for the entire message stream.
  Promise<http::Result<http::Response>> send(http::Request request) const {
    return client.submit(std::move(request), http::Client::Mode::Rpc);
  }

  Result<String> url(const String &path) const {
    if (!path.starts_with("/") || path.contains("?") || path.contains("#"))
      return err(Status(Code::InvalidArgument, "invalid RPC method path"));
    String result;
    XPP_IF_SOME(origins, endpoints) {
      auto picked = origins->pick();
      if (!picked) return picked;
      result = std::move(*picked);
    }
    else {
      result = String(origin.len() + path.len());
      result.push_str(origin);
    }
    result.push_str(path);
    return ok(std::move(result));
  }
};

// HTTP drives uploads on the connection loop. Only streaming requests need
// to carry a local encoding failure back across a possible worker handoff.
using UploadFailure = sys::Mutex<Option<Status>>;

template <class T> struct EncodeUpload {
  size_t             limit;
  Arc<UploadFailure> failure;

  http::Result<Bytes> operator()(T value) {
    return encode_frame(value, limit).map_err([this](Status error) {
      *failure->lock() = std::move(error);
      return http::Error(http::Error::Kind::Body, String::from_utf8("gRPC upload failed").unwrap());
    });
  }
};

template <class T>
Result<http::Body> request_body(T value, size_t limit, Option<Arc<UploadFailure>> &) {
  return encode_frame(value, limit).map([](Bytes frame) {
    return http::Body::from(std::move(frame));
  });
}

template <class T>
Result<http::Body> request_body(Stream<T> values, size_t limit,
                                Option<Arc<UploadFailure>> &failure) {
  auto shared = Arc<UploadFailure>::make();
  failure     = shared;
  return ok(
    http::Body::from_stream(std::move(values).map(EncodeUpload<T>{limit, std::move(shared)})));
}

inline Status publish_metadata(const http::HeaderMap          &fields,
                               http::Callback<void(Metadata)> &send) {
  if (!send) return {};
  auto parsed = Metadata::from_headers(fields);
  XPP_IF_OK(metadata, parsed) {
    send(std::move(*metadata));
    return {};
  }
  return Status(Code::Internal, "invalid response metadata");
}

template <class Reply, class Input>
struct ClientStream final : xpp::_::StreamSource<Result<Reply>> {
  using Item = Result<Reply>;
  using Step = xpp::_::StreamStep<Item>;
  using Read = Result<Option<Reply>>;

  ClientStream(Arc<Target> target, const ServicePolicy &policy, const char *path, Input input,
               CallOptions options, bool unary = false)
      : target(std::move(target)), call(policy),
        method(path ? String::from_utf8(path).unwrap_or(String{}) : String{}),
        input(std::move(input)), options(std::move(options)), unary(unary) {}

  Step poll_next(const PromiseContext &cx, xpp::_::StreamBudget &budget) override {
    if (done) return Option<Item>(none);
    if (!started) {
      started           = true;
      uint64_t deadline = UINT64_MAX;
      XPP_IF_SOME(timeout, options.timeout_ms) {
        deadline = xpp::_::deadline_after(xpp::_::service_now_ns(), *timeout);
      }
      call.begin(deadline, Call::Side::Client, method);
      XPP_IF_SOME(token, options.cancellation) {
        stop = xpp::_::_extract_node(token->cancelled());
      }
    }
    auto result = call.poll<Option<Reply>>(
      cx, [&](const PromiseContext &context) { return receive(context, budget); }, &stop);
    if (!result) return none;
    auto &item = result.unwrap();
    XPP_IF_OK(message, item) {
      XPP_IF_SOME(reply, *message) {
        return Option<Item>(Item(ok, std::move(*reply)));
      }
    }

    done  = true;
    input = none;
    pending.reset();
    incoming = none;
    response = none;
    stop.reset();
    call.finish(item ? Code::Ok : item.unwrap_err().code());
    if (!item) return Option<Item>(Item(err, std::move(item).unwrap_err()));
    return Option<Item>(none);
  }

  Status submit() {
    auto url = target->url(method);
    if (!url) return std::move(url).unwrap_err();
    auto body = request_body(std::move(input).unwrap(), options.max_message_size, failure);
    input     = none;
    if (!body) return std::move(body).unwrap_err();
    auto builder = http::Request::builder();
    builder.method(http::Method::Post).url(std::move(*url)).http2_prior_knowledge();
    if (call.service.deadline() != UINT64_MAX) {
      const auto now = xpp::_::service_now_ns();
      if (now >= call.service.deadline()) return Status(Code::DeadlineExceeded);
      const uint64_t left = call.service.deadline() - now;
      builder.header(String::from_utf8("grpc-timeout").unwrap(), format_timeout(left));
      builder.timeout(1 + (left - 1) / 1000000);
    }
    builder.header("te", "trailers").header("content-type", "application/grpc");
    if (!options.metadata.empty()) {
      builder.preserve_empty_headers();
      options.metadata.append_to(builder);
    }
    auto request = builder.body(std::move(*body));
    XPP_IF_OK(outgoing, request) {
      pending = xpp::_::_extract_node(target->send(std::move(*outgoing)));
      return {};
    }
    return transport_status(request.unwrap_err());
  }

  Status open(http::Response reply) {
    if (reply.version() != http::Version::H2)
      return Status(Code::Unavailable, "gRPC requires HTTP/2");
    // An intermediary can change the HTTP status and still pass through
    // a gRPC body. In that case the final grpc-status has precedence.
    if (!protobuf_content_type(reply.headers())) {
      // Intermediaries can replace a response with an HTTP error. A supplied
      // terminal gRPC error still carries the more precise status.
      if (reply.header("grpc-status") || reply.trailers().contains("grpc-status")) {
        auto status = read_status(reply.status_code(), reply.headers(), reply.trailers(), false);
        if (!status.is_ok()) return status;
      }
      return Status(http_fallback(reply.status_code()), "unexpected HTTP response");
    }
    if (!reply.header("grpc-status")) {
      auto status = publish_metadata(reply.headers(), options.on_headers);
      if (!status.is_ok()) return status;
    }
    incoming = FrameSource(reply.into_body(), options.max_message_size);
    response = std::move(reply);
    return {};
  }

  Status final_status() {
    const auto &reply         = response.unwrap();
    const auto &fields        = reply.trailers();
    const bool  trailers_only = !received && fields.empty() && reply.header("grpc-status");
    auto        status        = read_status(reply.status_code(), reply.headers(), fields, received);
    auto meta = publish_metadata(trailers_only ? reply.headers() : fields, options.on_trailers);
    if (!meta.is_ok()) return meta;
    if (unary && !received && status.is_ok()) return Status(Code::Internal, "missing unary reply");
    return status;
  }

  Status with_upload_failure(Status status) {
    if (auto *shared = failure.as_deref()) {
      auto guard = shared->lock();
      XPP_IF_SOME(reason, *guard) {
        return std::move(*reason);
      }
    }
    return status;
  }

  Option<Read> receive(const PromiseContext &cx, xpp::_::StreamBudget &budget) {
    if (!incoming) {
      if (!pending) {
        auto status = submit();
        if (!status.is_ok()) return Read(err, std::move(status));
      }
      auto ready = pending->poll(cx);
      if (!ready) return none;
      pending.reset();
      auto &reply = ready.unwrap();
      if (!reply) return Read(err, with_upload_failure(transport_status(reply.unwrap_err())));
      auto status = open(std::move(*reply));
      if (!status.is_ok()) return Read(err, std::move(status));
    }
    auto next = incoming.unwrap().poll_next(cx, budget);
    if (!next) return none;
    XPP_IF_SOME(frame, next.unwrap()) {
      XPP_IF_OK(payload, *frame) {
        if (received && unary) return Read(err, Status(Code::Internal, "multiple unary replies"));
        received = true;
        return decode_message<Reply>(*payload).map(
          [](Reply &&reply) { return some(std::move(reply)); });
      }
      return Read(err, with_upload_failure(std::move(*frame).unwrap_err()));
    }
    auto status = with_upload_failure(final_status());
    if (!status.is_ok()) return Read(err, std::move(status));
    return Read(ok, none);
  }

  void detach() noexcept override {
    XPP_IF_SOME(source, incoming) {
      source->detach();
    }
  }

  Arc<Target>                                          target;
  Call                                                 call;
  String                                               method;
  Option<Input>                                        input;
  CallOptions                                          options;
  Option<Arc<UploadFailure>>                           failure;
  xpp::_::OwnPromiseNode<void>                         stop;
  xpp::_::OwnPromiseNode<http::Result<http::Response>> pending;
  Option<http::Response>                               response;
  Option<FrameSource>                                  incoming;
  bool                                                 started  = false;
  bool                                                 received = false;
  bool                                                 done     = false;
  bool                                                 unary;
};

} // namespace _

/// Copyable HTTP/2 channel. Connections open lazily and share the HTTP
/// client's pool. A call retains its channel until completion or drop.
class Channel {
public:
  static Result<Channel> connect(const char *origin, http::ClientBuilder builder = {}) {
    if (!origin) return err(Status(Code::InvalidArgument, "null origin"));
    return connect(String::from_utf8(origin).unwrap_or(String{}), std::move(builder));
  }

  static Result<Channel> connect(String origin, http::ClientBuilder builder = {}) {
    auto raw = CString::from_string(origin);
    if (!raw || !xHttpClientValidOrigin(raw->c_str()))
      return err(Status(Code::InvalidArgument, "invalid gRPC origin"));
    if (origin.ends_with("/")) origin.pop();
    return build(std::move(origin), none, std::move(builder));
  }

  static Result<Channel> connect(Endpoints endpoints, http::ClientBuilder builder = {}) {
    return build({}, std::move(endpoints), std::move(builder));
  }

  /// Copies of the channel share this policy's admission, rate and circuit state.
  Channel &policy(ServicePolicy policy) {
    m_policy = std::move(policy);
    return *this;
  }

  /// Start a unary or client-streaming call on first poll. Wait for final
  /// status before returning the single decoded reply. Drop to cancel.
  template <class Reply, class Input>
  Promise<Result<Reply>> unary(const char *path, Input request, CallOptions options = {}) const {
    using Source = _::ClientStream<Reply, Input>;
    auto *source = xpp::_::promise::allocate<Source>(nullptr, m_target, m_policy, path,
                                                     std::move(request), std::move(options), true);
    return io::_::operation<Result<Reply>, _::Single<Reply>>(
      xpp::_::StreamInput<Result<Reply>>(source));
  }

  /// Start a server or duplex stream at its first pull. Dropping the last
  /// cursor releases the response and cancels any unfinished upload.
  template <class Reply, class Input>
  Messages<Reply> streaming(const char *path, Input request, CallOptions options = {}) const {
    return xpp::_::make_stream<Result<Reply>, _::ClientStream<Reply, Input>>(
      m_target, m_policy, path, std::move(request), std::move(options));
  }

private:
  explicit Channel(Arc<_::Target> target) : m_target(std::move(target)) {}

  static Result<Channel> build(String origin, Option<Endpoints> endpoints,
                               http::ClientBuilder builder) {
    auto client = builder.http2_prior_knowledge().error_for_status(false).redirect(0).build();
    XPP_IF_OK(transport, client) {
      return ok(Channel(Arc<_::Target>::make(
        _::Target{std::move(*transport), std::move(origin), std::move(endpoints)})));
    }
    return err(_::transport_status(client.unwrap_err()));
  }

  Arc<_::Target> m_target;
  ServicePolicy  m_policy;
};

} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_CHANNEL_H
