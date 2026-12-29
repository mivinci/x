/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_GRPC_CALL_H
#define XPP_GRPC_CALL_H

#include <cstddef>
#include <cstdint>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/grpc/protocol.h>
#include <xpp/grpc/status.h>
#include <xpp/http/header.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/service.h>
#include <xpp/stream/core.h>
#include <xpp/stream/source.h>
#include <xpp/task/state.h>

#if X_TRACING
#include <xpp/tracing/span.h>
#endif

namespace xpp {
namespace grpc {

constexpr size_t kDefaultMessageLimit = 4 * 1024 * 1024;

/// Incoming items retain their payloads. An error is terminal, including
/// a non-OK status received after the peer sent valid messages.
template <class T> using Messages = Stream<Result<T>>;

namespace _ {

inline Status rejection(ServiceErrorKind kind) {
  switch (kind) {
  case ServiceErrorKind::Overloaded:
  case ServiceErrorKind::RateLimited:
    return Status(Code::ResourceExhausted, "service overloaded");
  case ServiceErrorKind::CircuitOpen:
    return Status(Code::Unavailable, "circuit open");
  case ServiceErrorKind::TimedOut:
    return Status(Code::DeadlineExceeded);
  default:
    return Status(Code::Internal);
  }
}

inline bool protobuf_content_type(const http::HeaderMap &headers) {
  const auto types = headers.get_all("content-type");
  return types.size() == 1 && is_grpc_content_type(*types.begin(), true);
}

#if X_TRACING
inline void record_status(tracing::Span &span, Code code) noexcept {
  XPP_TRY {
    span.record("rpc.grpc.status_code", static_cast<unsigned>(code));
  }
  XPP_CATCH(...) {}
}
#endif

// Keep the policy ticket through the last message. A pending read and its
// timer share the caller's waker, just like an ordinary Service invocation.
class Call {
public:
  explicit Call(const ServicePolicy &policy) : service(policy) {}
  Call(const Call &)            = delete;
  Call &operator=(const Call &) = delete;

#if X_TRACING
  ~Call() {
    // Dropping the consumer closes a live span without polling again.
    // A subscriber must not unwind through a cancellation destructor.
    if (span) {
      record_status(span, Code::Cancelled);
      span.finish(static_cast<uint64_t>(Code::Cancelled));
    }
  }
#endif

  enum class Side {
    Client,
    Server
  };

  void begin(uint64_t deadline, Side side, const String &method) {
#if X_TRACING
    const bool server = side == Side::Server;
    auto       parent = tracing::current_span();
    if (server && parent.context().role() == tracing::SpanRole::GrpcServer) {
      span = std::move(parent);
    } else {
      span = tracing::Span::create(
        tracing::current(), parent, tracing::Metadata(tracing::Level::Info),
        server ? "grpc.server" : "grpc.client", tracing::fields({{"rpc.method", method}}),
        server ? tracing::SpanRole::GrpcServer : tracing::SpanRole::GrpcClient);
    }
    span.in_scope([&] { service.begin(deadline); });
#else
    (void)side;
    (void)method;
    service.begin(deadline);
#endif
  }

  template <class T, class Poll>
  Option<Result<T>> poll(const PromiseContext &cx, Poll run,
                         xpp::_::OwnPromiseNode<void> *stop = nullptr) {
#if X_TRACING
    return span.in_scope([&] { return drive<T>(cx, run, stop); });
#else
    return drive<T>(cx, run, stop);
#endif
  }

  void finish(Code code) {
#if X_TRACING
    if (span) record_status(span, code);
#endif
    uint64_t status = xpp::_::ServiceCall::kSuccess;
    if (code == Code::Cancelled)
      status = xpp::_::ServiceCall::kDropped;
    else if (code == Code::DeadlineExceeded)
      status = static_cast<uint64_t>(ServiceErrorKind::TimedOut);
    else if (code != Code::Ok)
      status = static_cast<uint64_t>(ServiceErrorKind::Handler);
    XPP_IF_SOME(reason, rejected) {
      status = static_cast<uint64_t>(*reason);
    }
    service.finish(status);
#if X_TRACING
    span.finish(static_cast<uint64_t>(code));
    span = {};
#endif
  }

  xpp::_::ServiceCall service;

private:
  template <class T, class Poll>
  Option<Result<T>> drive(const PromiseContext &cx, Poll &run, xpp::_::OwnPromiseNode<void> *stop) {
    if (service.expired()) return Result<T>(err, Status(Code::DeadlineExceeded));
    xpp::_::RacePoll race(cx);
    if (stop && *stop && race.poll(*stop)) return Result<T>(err, Status(Code::Cancelled));
    auto admitted = service.admit(race);
    if (!admitted) {
      const auto reason = admitted.unwrap_err();
      rejected          = reason;
      return Result<T>(err, rejection(reason));
    }
    if (*admitted) {
      auto ready = race.poll_branch([&](const PromiseContext &context) {
        xpp::_::TaskPollScope scope(service.deadline(), service.children());
        return run(context);
      });
      if (cx.failed()) return none;
      if (service.expired()) return Result<T>(err, Status(Code::DeadlineExceeded));
      if (ready) return ready;
    }
    if (service.deadline_ready(race)) return Result<T>(err, Status(Code::DeadlineExceeded));
    return race.pending();
  }

  Option<ServiceErrorKind> rejected;
#if X_TRACING
  tracing::Span span;
#endif
};

// Unary operations must see a clean end and exactly one message. Keep
// the first result private until the peer's final status has arrived.
template <class T> struct Single final : xpp::_::PromiseNode<Result<T>> {
  explicit Single(xpp::_::StreamInput<Result<T>> input) : input(std::move(input)) {}

  Option<Result<T>> poll(const PromiseContext &cx) override {
    for (;;) {
      auto next = input->poll_next(cx, budget);
      if (!next) return none;
      XPP_IF_SOME(item, next.unwrap()) {
        if (item->is_err()) {
          input.reset();
          return std::move(*item);
        }
        if (value) {
          input.reset();
          return Result<T>(err, Status(Code::Internal, "multiple unary messages"));
        }
        value = std::move(*item).ok();
      }
      else {
        input.reset();
        return std::move(value).ok_or_else(
          [] { return Status(Code::Internal, "missing unary message"); });
      }
    }
  }

  xpp::_::StreamInput<Result<T>> input;
  xpp::_::StreamBudget           budget;
  Option<T>                      value;
};

} // namespace _
} // namespace grpc
} // namespace xpp

#endif // XPP_GRPC_CALL_H
