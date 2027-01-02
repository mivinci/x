/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef XPP_TEST_ASYNC_H
#define XPP_TEST_ASYNC_H

#include <cstddef>
#include <cstdint>
#include <exception>
#include <mutex>
#include <string>
#include <utility>

#include <xpp/option.h>
#include <xpp/panic.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/local.h>
#include <xpp/task/scope.h>
#include <xpp/test/assertion.h>
#include <xpp/test/case.h>
#include <xpp/test/registration.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

namespace xpp {
namespace test {

/// Hooks run on the case runtime. Cleanup gets a fresh scope, even after
/// partial setup, a deadline or a failure in a child of the test body.
class AsyncFixture : public Fixture {
public:
  virtual Promise<void> set_up_async() {
    return resolve();
  }
  virtual Promise<void> tear_down_async() {
    return resolve();
  }
};

} // namespace test

namespace _ {
namespace testing {

constexpr uint64_t kDefaultTimeoutMs = 30000;

#if XPP_HAS_EXCEPTIONS
struct Stopped {};
#endif

struct StopNode : PromiseNode<void> {
  Option<Void> poll(const PromiseContext &cx) override {
#if XPP_HAS_EXCEPTIONS
    return cx.fail(std::make_exception_ptr(Stopped{}));
#else
    return cx.fail(Failure(AsyncError::Cancelled, "test stopped", Failure::Stop));
#endif
  }
};

inline Promise<void> stop() {
  return make_pending<void, StopNode>(nullptr);
}

struct AsyncReport {
  Report        failure;
  Promise<void> operator=(const test::Message &message) const {
    failure = message;
    return stop();
  }
};

enum class Outcome {
  Complete,
  Expired,
  Stopped
};

// Ordinary .into_result() calls keep propagating Stop. Only the test
// boundary consumes it, after the owning scope has joined its descendants.
class Boundary : public PromiseNode<Outcome> {
public:
  explicit Boundary(Promise<Option<Void>> section) : m_child(_extract_node(std::move(section))) {}

  Option<Outcome> poll(const PromiseContext &cx) override {
#if XPP_HAS_EXCEPTIONS
    try {
#endif
      auto value = m_child->poll(cx);
#if !XPP_HAS_EXCEPTIONS
      if (cx.failed()) {
        auto failure = cx.take_failure();
        if (failure.origin == Failure::Stop) return Outcome::Stopped;
        return cx.fail(failure);
      }
#endif
      if (!value) return none;
      return value.unwrap() ? Outcome::Complete : Outcome::Expired;
#if XPP_HAS_EXCEPTIONS
    } catch (const Stopped &) {
      return Outcome::Stopped;
    }
#endif
  }

private:
  OwnPromiseNode<Option<Void>> m_child;
};

struct Binding {
  task::Local<uint64_t> key;
  uint64_t              generation = 0;
  Option<task::Scope>   scope;
  Vec<Executor>         executors;
};

inline Binding &binding() {
  static Binding current;
  return current;
}

// The runner is serial. A generation identifies the current phase across
// worker migration without storing a pointer to a stack frame in a task.
class Phase {
public:
  Phase(Vec<Executor> executors, bool cleanup) {
    auto                        token = m_fatal;
    auto                       &s     = state();
    std::lock_guard<std::mutex> lock(s.gate);
    const auto                  generation = ++binding().generation;
    s.on_stop                              = [token, generation, cleanup] {
      // A callback or an independent root can still report while teardown
      // joins it. Only a member of the new cleanup scope can stop that scope.
      auto id = binding().key.get();
      if (id ? id.unwrap() == generation : !cleanup) token.cancel();
    };
    // A coroutine can move between workers, and two interleaved tasks on
    // one worker must not see each other's SCOPED_TRACE entries. Obtain a
    // stable identity even for a standalone root that has no children yet.
    s.trace_owner = []() -> const void * {
      if (auto *task = TaskContext::task()) return task;
      return thread_identity();
    };
    binding().executors = std::move(executors);
  }

  Phase(const Phase &)            = delete;
  Phase &operator=(const Phase &) = delete;

  ~Phase() {
    auto                       &s = state();
    Vec<Executor>               released;
    std::lock_guard<std::mutex> lock(s.gate);
    s.on_stop       = nullptr;
    s.trace_owner   = thread_identity;
    binding().scope = none;
    released        = std::move(binding().executors);
  }

  template <class F> Promise<Result<Outcome, AsyncError>> enter(uint64_t timeout, F fn) {
    auto body    = task::scope_for(timeout, [fn](task::Scope group) {
      auto &b = binding();
      {
        std::lock_guard<std::mutex> lock(state().gate);
        b.scope = group;
      }
      return b.key.with(b.generation, fn);
    });
    auto section = make_pending<Outcome, Boundary>(nullptr, std::move(body));
    // JoinSet deliberately isolates failures. Observe the case signal as
    // well so an unread handle cannot hide a failed assertion until timeout.
    // Dropping the section stops it. block_on still owns it through cleanup.
    auto signal = m_fatal.cancelled().then([] { return Outcome::Stopped; });
    return race(std::move(signal), std::move(section)).into_result();
  }

private:
  sync::CancellationToken m_fatal;
};

inline test::AsyncFixture *async_hooks(test::Fixture *) {
  return nullptr;
}
inline test::AsyncFixture *async_hooks(test::AsyncFixture *fixture) {
  return fixture;
}

inline const char *async_error_name(AsyncError error) {
  switch (error) {
  case AsyncError::Cancelled:
    return "task cancelled";
  case AsyncError::ExecutorClosed:
    return "executor closed";
  case AsyncError::WorkPoolFull:
    return "work pool full";
  case AsyncError::OutOfMemory:
    return "out of memory";
  case AsyncError::SubmissionFailed:
    return "submission failed";
  }
  return "unknown asynchronous failure";
}

template <class Driver, class F>
void run_phase(Driver &runtime, Location at, uint64_t timeout, F fn, bool cleanup) {
  guarded(at, [&] {
    Phase phase(runtime.executors(), cleanup);
    auto  result = runtime.block_on([&] { return phase.enter(timeout, fn); });
    if (!result) {
      report(at, cleanup ? Kind::Cleanup : Kind::Runtime, async_error_name(result.unwrap_err()));
    } else if (*result == Outcome::Expired) {
      report(at, cleanup ? Kind::Cleanup : Kind::Timeout,
             std::string(cleanup ? "cleanup" : "test") + " exceeded " + std::to_string(timeout) +
               " ms");
    }
  });
}

template <class Driver, class T>
void run_async(Driver &runtime, T &instance, Location at, uint64_t timeout) {
  auto &fixture = static_cast<test::Fixture &>(instance);
  auto *hooks   = async_hooks(&instance);
  guarded(at, [&] { fixture.set_up(); });
  if (!stopped()) {
    run_phase(
      runtime, at, timeout,
      [&] {
        if (!hooks) return instance.xpp_test_body();
        return hooks->set_up_async().then([&] {
          if (stopped()) return stop();
          return instance.xpp_test_body();
        });
      },
      false);
    if (hooks)
      run_phase(runtime, at, kDefaultTimeoutMs, [hooks] { return hooks->tear_down_async(); }, true);
  }
  guarded(at, [&] { fixture.tear_down(); });
}

struct Paused {
  template <class T> static void drive(T &instance, Location at, uint64_t timeout) {
    test::Runtime runtime;
    run_async(runtime, instance, at, timeout);
  }
};

template <size_t Workers> struct RealTime {
  template <class T> static void drive(T &instance, Location at, uint64_t timeout) {
    auto builder = Runtime::builder();
    if (Workers) builder.workers(Workers);
    auto runtime = builder.build();
    if (!runtime) {
      report(at, Kind::Runtime, runtime_error_message(runtime.unwrap_err()));
      return;
    }
    run_async(*runtime, instance, at, timeout);
  }
};

template <class Mode, uint64_t Timeout = kDefaultTimeoutMs> struct Async {
  using Output                       = Promise<void>;
  template <uint64_t Ms> using Timed = Async<Mode, Ms>;

  static AsyncReport require(Report failure) {
    return AsyncReport{failure};
  }

  template <class T> static void run(T &instance, Location at) {
    Mode::drive(instance, at, Timeout);
  }
};

template <size_t Workers> struct Pool : Async<RealTime<Workers>> {
  static_assert(Workers > 0, "workers(n) requires at least one worker");
};

inline Binding &active_binding() {
  auto &b  = binding();
  auto  id = b.key.get();
  XPP_ASSERT(id && id.unwrap() == b.generation && b.scope,
             "test scope requested outside the current asynchronous test");
  return b;
}

} // namespace testing
} // namespace _

namespace test {

/// Spawn through this group to join children and services before teardown.
inline task::Scope tasks() {
  std::lock_guard<std::mutex> lock(_::testing::state().gate);
  return _::testing::active_binding().scope.unwrap();
}

/// Copies of the case runtime's worker handles, in creation order.
inline Vec<Executor> executors() {
  std::lock_guard<std::mutex> lock(_::testing::state().gate);
  return _::testing::active_binding().executors;
}

} // namespace test
} // namespace xpp

#define XPP_TEST_MODE_async          ::xpp::_::testing::Async<::xpp::_::testing::RealTime<0>>
#define XPP_TEST_MODE_paused         ::xpp::_::testing::Async<::xpp::_::testing::Paused>
#define XPP_TEST_MODE_workers(count) ::xpp::_::testing::Pool<count>

#endif // XPP_TEST_ASYNC_H
