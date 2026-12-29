/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_SERVICE_CORE_H
#define XPP_SERVICE_CORE_H

#include <cstddef>
#include <cstdint>
#include <type_traits>
#include <utility>

#include <xpp/arc.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/service/call.h>
#include <xpp/service/error.h>
#include <xpp/service/limits.h>
#include <xpp/tuple.h>
#include <xpp/void.h>

namespace xpp {
namespace _ {

template <class Predicate> struct ServiceRetry {
  size_t    retries;
  uint64_t  delay_ms;
  Predicate predicate;

  ServiceRetry(size_t retries, uint64_t delay_ms, Predicate &&predicate)
      : retries(retries), delay_ms(delay_ms), predicate(std::move(predicate)) {}
};

struct NoRetry {};

// Keep a replayable original and a stable working copy for asynchronous
// handlers borrowing an argument. Move the original on the last attempt.
template <class Retry, class Args> class ServiceReplay {
public:
  explicit ServiceReplay(Retry retry) : m_retry(std::move(retry)) {}

  Args &arguments(Args &args) {
    static_assert(std::is_copy_constructible<Args>::value,
                  "retry requires copyable service arguments");
    if (m_used == m_retry->retries) return args;
    m_working = Option<Args>(args);
    return m_working.unwrap();
  }

  template <class T, class E> Option<uint64_t> next(const ServiceResult<T, E> &result) {
    static_assert(!std::is_void<E>::value, "retry requires a handler returning Result");
    if (result || m_used == m_retry->retries) return none;
    const auto &error = result.unwrap_err();
    if (error.kind() != ServiceErrorKind::Handler || !m_retry->predicate(error.cause()))
      return none;
    const auto delay = m_retry->delay_ms;
    const auto shift = m_used++;
    if (!delay) return uint64_t{0};
    return shift >= 64 || delay > (UINT64_MAX >> shift) ? UINT64_MAX : delay << shift;
  }

  void reset() {
    m_working = none;
  }

private:
  Retry        m_retry;
  size_t       m_used = 0;
  Option<Args> m_working;
};

template <class Args> class ServiceReplay<NoRetry, Args> {
public:
  explicit ServiceReplay(NoRetry) {}
  Args &arguments(Args &args) {
    return args;
  }
  template <class T> Option<uint64_t> next(const T &) {
    return none;
  }
  void reset() {}
};

template <class Raw> struct ServiceOperation {
  template <class F>
  Option<typename FixVoid<Raw>::Type> poll(const PromiseContext &, const ServiceCall &, F invoke) {
    return _voidwrap::call<Raw>(invoke);
  }
  void reset() {}
};

template <class T> struct ServiceOperation<Promise<T>> {
  template <class F>
  Option<typename FixVoid<T>::Type> poll(const PromiseContext &cx, const ServiceCall &call,
                                         F invoke) {
    if (!child) {
      child = _extract_node(invoke(), "service handler returned an empty promise");
      // A synchronous factory can spend the remaining budget before the
      // lazy operation it returned has performed its first side effect.
      if (call.expired()) return none;
    }
    return child->poll(cx);
  }

  void reset() {
    child.reset();
  }

  OwnPromiseNode<T> child;
};

template <class Raw>
using ServiceResponse = typename ServiceOutput<typename ReducePromise<Raw>::Type>::Type;

struct ReleaseOnReturn {
  template <class Output> static void complete(Output &, ServiceCall &) {}
};

template <class Completion, class Handler, class Retry, class... Args>
class ServiceNode final : public PromiseNode<ServiceResponse<StoredResult<Handler, Args...>>> {
  using Raw    = StoredResult<Handler, Args...>;
  using Value  = typename ReducePromise<Raw>::Type;
  using Output = ServiceResponse<Raw>;
  using Input  = Tuple<Args...>;

  static_assert(!std::is_reference<Value>::value, "a service must return an owned response");

public:
  template <class... A>
  ServiceNode(const Arc<Handler> &handler, const ServiceConfig &config, const Retry &retry,
              A &&...args)
      : m_handler(handler), m_call(config), m_args(Input(std::forward<A>(args)...)),
        m_replay(retry) {}

  Option<Output> poll(const PromiseContext &cx) override {
    m_call.begin();
#if XPP_HAS_EXCEPTIONS
    try {
      return drive(cx);
    } catch (const TaskCancelled &) {
      failed(true);
      throw;
    } catch (...) {
      failed(false);
      throw;
    }
#else
    auto result = drive(cx);
    if (!cx.failed()) return result;
    auto failure = cx.take_failure();
    failed(failure.code == AsyncError::Cancelled);
    return cx.fail(failure);
#endif
  }

private:
  template <size_t... I> Raw invoke(IndexSequence<I...>) {
    auto &args = m_replay.arguments(m_args.unwrap());
    return (*m_handler)(std::move(xpp::get<I>(args))...);
  }

  Option<Output> drive(const PromiseContext &cx) {
    while (cx.has_budget()) {
      if (m_call.expired()) return reject(ServiceErrorKind::TimedOut);
      const unsigned before = cx.remaining_budget();
      RacePoll       race(cx);
      auto           ready = m_call.admit(race);
      if (!ready) return reject(ready.unwrap_err());
      if (!*ready) return pending(cx, race);

      auto value = race.poll_branch([&](const PromiseContext &context) {
        TaskPollScope scope(m_call.deadline(), m_call.children());
        return m_operation.poll(context, m_call, [&]() -> Raw {
          return invoke(typename MakeIndexSequence<sizeof...(Args)>::Type{});
        });
      });
      if (cx.failed()) return none;
      if (m_call.expired()) return reject(ServiceErrorKind::TimedOut);
      if (!value) return pending(cx, race);

      cx.completed(before);
      m_operation.reset();
      m_replay.reset();
      auto result = ServiceOutput<Value>::convert(std::move(value).unwrap());
      Completion::complete(result, m_call);
      auto status =
        result ? ServiceCall::kSuccess : static_cast<uint64_t>(result.unwrap_err().kind());
      m_call.release(status);
      auto retry = m_replay.next(result);
      if (!retry) {
        m_args = none;
        m_call.finish(status);
        return result;
      }
      m_call.retry(retry.unwrap());
    }
    return none;
  }

  Option<Output> pending(const PromiseContext &cx, RacePoll &race) {
    if (cx.failed()) return none;
    if (m_call.deadline_ready(race)) return reject(ServiceErrorKind::TimedOut);
    return race.pending();
  }

  Output reject(ServiceErrorKind kind) {
    stop(static_cast<uint64_t>(kind));
    using Error = typename ResultInput<Output>::Error;
    return Output(err, Error(kind));
  }

  void failed(bool cancelled) {
    stop(cancelled ? ServiceCall::kDropped : ServiceCall::kFailure);
  }

  // A continuation can keep its predecessor alive. Release an unconsumed
  // request (for example, a body channel) before handing back a rejection.
  void stop(uint64_t status) {
    m_operation.reset();
    m_replay.reset();
    m_args = none;
    m_call.finish(status);
  }

  // Drop the pending child before freeing its permit or anything it borrowed.
  Arc<Handler>                m_handler;
  ServiceCall                 m_call;
  Option<Input>               m_args;
  ServiceReplay<Retry, Input> m_replay;
  ServiceOperation<Raw>       m_operation;
};

} // namespace _

/// A copyable handler with shared admission state. Calling it captures the
/// arguments by value. First poll starts admission on the caller's task.
/// Dropping the promise cancels its wait or drops the running operation.
/// Handlers and retry predicates must support the configured concurrency.
template <class Handler, class Retry = _::NoRetry>
class Service : public _::ServiceBuilder<Service<Handler, Retry>> {
  using Builder = _::ServiceBuilder<Service>;

public:
  template <class... Args>
  auto operator()(Args &&...args) const
    -> Promise<_::ServiceResponse<_::StoredResult<Handler, typename std::decay<Args>::type...>>> {
    return service_call_with(*this, _::ReleaseOnReturn{}, std::forward<Args>(args)...);
  }

  /// Explicitly replay copyable, idempotent requests. The predicate receives
  /// the application's const error. Backoff starts at delay_ms and doubles
  /// between retries. Each retry competes for a fresh slot.
  template <class Predicate>
  Service<Handler, Arc<_::ServiceRetry<Predicate>>> retry(size_t retries, uint64_t delay_ms,
                                                          Predicate predicate) const {
    using Policy = Arc<_::ServiceRetry<Predicate>>;
    return Service<Handler, Policy>(m_handler, this->m_config,
                                    Policy::make(retries, delay_ms, std::move(predicate)));
  }

private:
  template <class, class> friend class Service;
  friend class ServicePolicy;

  // Internal adapters can move the permit into a streaming response.
  // The regular call pays no extra storage or dynamic dispatch.
  template <class Completion, class... Args>
  friend auto service_call_with(const Service &service, Completion, Args &&...args)
    -> Promise<_::ServiceResponse<_::StoredResult<Handler, typename std::decay<Args>::type...>>> {
    using Node = _::ServiceNode<Completion, Handler, Retry, typename std::decay<Args>::type...>;
    using T    = typename Node::ValueType;
    auto *node = _::promise::allocate<Node>(nullptr, service.m_handler, service.m_config,
                                            service.m_retry, std::forward<Args>(args)...);
    return Promise<T>(_::OwnPromiseNode<T>(node));
  }

  Service(Arc<Handler> handler, _::ServiceConfig config, Retry retry)
      : Builder(std::move(config)), m_handler(std::move(handler)), m_retry(std::move(retry)) {}

  Arc<Handler> m_handler;
  Retry        m_retry;
};

/// Share a policy across distinct handlers, routes or service copies.
class ServicePolicy : public _::ServiceBuilder<ServicePolicy> {
  friend class _::ServiceCall;

public:
  template <class Handler> Service<typename std::decay<Handler>::type> wrap(Handler &&fn) const {
    using F = typename std::decay<Handler>::type;
    return Service<F>(Arc<F>::make(std::forward<Handler>(fn)), m_config, _::NoRetry{});
  }
};

// A streaming adapter can keep admission and deadlines active until its final item.
inline _::ServiceCall::ServiceCall(const ServicePolicy &policy) : m_config(policy.m_config) {}

/// Wrap a synchronous or asynchronous handler, optionally returning Result.
template <class Handler> Service<typename std::decay<Handler>::type> service(Handler &&fn) {
  return ServicePolicy().wrap(std::forward<Handler>(fn));
}

} // namespace xpp

#endif // XPP_SERVICE_CORE_H
