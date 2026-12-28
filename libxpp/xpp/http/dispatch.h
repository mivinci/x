/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_HTTP_DISPATCH_H
#define XPP_HTTP_DISPATCH_H

#include <atomic>
#include <cstdint>
#include <utility>

#include <xpp/arc.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/http/version.h>
#include <xpp/io/utils.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/scheduler.h>
#include <xpp/task/scope.h>

#include <x/base/time.h>

namespace xpp {
namespace http {

/// Only handlers explicitly wrapped with dispatch() can leave the server loop.
enum class Dispatch {
  Local,
  Parallel,
  Adaptive
};

namespace _ {

using Reply = Result<Response>;

// Each opted-in route shares an estimate across its handler copies.
struct DispatchCost {
  static constexpr uint64_t kHighNs = 20000;
  static constexpr uint64_t kLowNs  = 5000;

  void sample(uint64_t elapsed) {
    // A slow poll enables parallelism immediately. Several cheap polls
    // switch the route back to local execution without reacting to jitter.
    if (elapsed >= kHighNs) {
      hot.store(16, std::memory_order_relaxed);
    } else if (elapsed < kLowNs) {
      auto value = hot.load(std::memory_order_relaxed);
      if (value) hot.compare_exchange_weak(value, value - 1, std::memory_order_relaxed);
    }
  }

  std::atomic<unsigned> hot{0};
};

// Keep the handler copy alive for promises borrowing their closure. Observe
// the slowest poll, including work after an asynchronous read, excluding all
// time asleep. A request contributes at most one sample to the route.
template <class Handler> struct DispatchOperation final : xpp::_::PromiseNode<Reply> {
  DispatchOperation(Handler handler, Request request, Option<Arc<DispatchCost>> cost)
      : handler(std::move(handler)), request(std::move(request)), cost(std::move(cost)) {}

  Option<Reply> poll(const PromiseContext &cx) override {
    const auto start = cost ? xMonoNs() : 0;
    if (!child) child = xpp::_::_extract_node(adapt_handler_result(handler(std::move(request))));
    auto result = child->poll(cx);
    if (cost) {
      const auto elapsed = xMonoNs() - start;
      if (elapsed > longest) longest = elapsed;
      if (result || longest >= DispatchCost::kHighNs) {
        cost.as_deref()->sample(longest);
        cost = none;
      }
    }
    return result;
  }

  Handler                       handler;
  Request                       request;
  Option<Arc<DispatchCost>>     cost;
  uint64_t                      longest = 0;
  xpp::_::OwnPromiseNode<Reply> child;
};

// Publishing the response must precede joining the handler's children.
// A child may still be sending into a bounded response channel, and cannot
// finish until the connection loop starts reading it.
struct PublishReply {
  explicit PublishReply(PromiseResolver<Reply> sender) : sender(std::move(sender)) {}
  PublishReply(PublishReply &&) noexcept = default;
  ~PublishReply() {
    if (sender.is_pending()) sender.reject(AsyncError::Cancelled);
  }
  void operator()(Reply reply) {
    sender.resolve(std::move(reply));
  }
  PromiseResolver<Reply> sender;
};

struct AwaitReply final : xpp::_::PromiseNode<Reply> {
  AwaitReply(Promise<Reply> response, task::JoinHandle<void> child)
      : response(xpp::_::_extract_node(std::move(response))), child(std::move(child)) {}
  ~AwaitReply() override {
    if (response) child.abort();
  }
  Option<Reply> poll(const PromiseContext &cx) override {
    auto value = response->poll(cx);
    if (value) response.reset();
    return value;
  }
  xpp::_::OwnPromiseNode<Reply> response;
  task::JoinHandle<void>        child;
};

template <class Handler> struct DispatchHandler {
  struct Job {
    Promise<Reply> reply;
    PublishReply   publish;
    Promise<void>  operator()() {
      return reply.then(std::move(publish));
    }
  };

  Promise<Reply> operator()(Request request) {
    bool eligible = mode != Dispatch::Local && request.m_owner && request.version() == Version::H2;
    if (eligible) {
      const auto &loop    = xpp::_::current_loop();
      auto        runtime = loop->runtime();
      eligible            = loop->shared() && runtime && runtime.as_deref()->workers.len() > 1;
    }
    const bool parallel =
      eligible &&
      (mode == Dispatch::Parallel ||
       (cost && request.m_contended && cost.as_deref()->hot.load(std::memory_order_relaxed)));
    if (!parallel) return operation(std::move(request), eligible ? cost : none);

    auto group  = request.scope();
    auto signal = xpp::async<Reply>();
    auto job =
      group.spawn(Job{operation(std::move(request), cost), PublishReply(std::move(signal.second))});
    return io::_::operation<Reply, AwaitReply>(std::move(signal.first), std::move(job));
  }

  Promise<Reply> operation(Request request, Option<Arc<DispatchCost>> measure) {
    return io::_::operation<Reply, DispatchOperation<Handler>>(handler, std::move(request),
                                                               std::move(measure));
  }

  Handler                   handler;
  Dispatch                  mode;
  Option<Arc<DispatchCost>> cost;
};

} // namespace _

/// Opt a route into parallel HTTP/2 processing. Handler copies, owned
/// request data, response producers and captured values must be safe to
/// move between workers. The socket, middleware and writer stay local.
/// A dropped wait aborts its handler. Request scope joins all descendants.
/// Adaptive mode fans out expensive requests under contention.
template <class Handler>
Router::HandlerFn dispatch(Handler handler, Dispatch mode = Dispatch::Adaptive) {
  Option<Arc<_::DispatchCost>> cost;
  if (mode == Dispatch::Adaptive) cost = Arc<_::DispatchCost>::make();
  return _::DispatchHandler<Handler>{std::move(handler), mode, std::move(cost)};
}

} // namespace http
} // namespace xpp

#endif // XPP_HTTP_DISPATCH_H
