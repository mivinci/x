/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * coroutine_test.cpp - C++20 coroutine activation and cancellation.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>
#include <xpp/tracing/instrument.h>

namespace xpp {
namespace {

struct EmptyLayer {
  void on_event(const tracing::Event &, const tracing::Context &) noexcept {}
};

tracing::Subscriber make_subscriber() {
  auto builder = tracing::registry();
  builder.emplace<EmptyLayer>();
  auto built = builder.build();
  EXPECT_TRUE(built.is_ok());
  if (built.is_err()) return tracing::Subscriber();
  return std::move(built).unwrap();
}

Promise<uint64_t> current_after_yield() {
  co_await task::yield_now();
  co_return tracing::current().id();
}

Promise<uint64_t> current_in_structured_child() {
  return task::scope([](task::Scope scope) -> Promise<uint64_t> {
    auto child = scope.spawn([] { return current_after_yield(); });
    co_return co_await child.join();
  });
}

Promise<int> failing_coroutine() {
  co_await task::yield_now();
  throw std::runtime_error("coroutine-escape");
}

struct SuspensionObservation {
  std::atomic<uint64_t> coroutine_entered{0};
  std::atomic<uint64_t> node_polled{0};
  std::atomic<uint64_t> node_destroyed{0};
  std::atomic<uint64_t> frame_destroyed{0};
  std::promise<void>    suspended;
};

struct SuspendNode : _::PromiseNode<void> {
  explicit SuspendNode(SuspensionObservation &observation) : m_observation(observation) {}

  ~SuspendNode() override {
    m_observation.node_destroyed.store(tracing::current().id(), std::memory_order_release);
  }

  Option<Void> poll(const PromiseContext &) override {
    if (!m_signaled) {
      m_signaled = true;
      m_observation.node_polled.store(tracing::current().id(), std::memory_order_release);
      m_observation.suspended.set_value();
    }
    return none;
  }

private:
  SuspensionObservation &m_observation;
  bool                   m_signaled = false;
};

Promise<void> suspending_coroutine(SuspensionObservation &observation) {
  struct FrameGuard {
    SuspensionObservation &observation;

    ~FrameGuard() {
      observation.frame_destroyed.store(tracing::current().id(), std::memory_order_release);
    }
  } guard{observation};

  observation.coroutine_entered.store(tracing::current().id(), std::memory_order_release);
  co_await _::make_pending<void, SuspendNode>(nullptr, observation);
}

TEST(TracingCoroutineTest, DefaultSurvivesCoAwaitAndStructuredChild) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    source = make_subscriber();
  auto    task   = tracing::with_default(source, [] {
    return current_after_yield().then([](uint64_t own) {
      return current_in_structured_child().then(
        [own](uint64_t child) { return own == child ? own : uint64_t{}; });
    });
  });
  EXPECT_EQ(runtime.block_on([&] { return std::move(task); }), source.id());
}

TEST(TracingCoroutineTest, ExceptionRestoresRuntimeDefault) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    source = make_subscriber();
  auto    before = tracing::current();
  auto    task   = tracing::with_default(source, [] { return failing_coroutine(); });
  EXPECT_THROW(runtime.block_on([&] { return std::move(task); }), std::runtime_error);
  EXPECT_EQ(tracing::current().id(), before.id());
}

TEST(TracingCoroutineTest, AbandoningSuspendedFrameRestoresRuntimeDefault) {
  auto                  before      = tracing::current();
  auto                  source      = make_subscriber();
  auto                  default_sub = make_subscriber();
  auto                  runtime =
    Runtime::builder().workers(1).subscriber(default_sub).build().expect("runtime setup");
  SuspensionObservation observation;
  auto                  suspended = observation.suspended.get_future();
  auto                  job       = runtime.spawn([&] {
    return tracing::with_default(source, [&] { return suspending_coroutine(observation); });
  });
  const bool reached = suspended.wait_for(std::chrono::seconds(5)) == std::future_status::ready;

  job.abort();
  EXPECT_THROW(job.join().await(), TaskCancelled);
  EXPECT_TRUE(reached);
  EXPECT_EQ(observation.coroutine_entered.load(std::memory_order_acquire), source.id());
  EXPECT_EQ(observation.node_polled.load(std::memory_order_acquire), source.id());
  EXPECT_EQ(observation.node_destroyed.load(std::memory_order_acquire), source.id());
  EXPECT_EQ(observation.frame_destroyed.load(std::memory_order_acquire), source.id());
  auto restored = runtime.spawn([] { return tracing::current().id(); }).join().await();
  EXPECT_EQ(restored, default_sub.id());
  EXPECT_EQ(tracing::current().id(), before.id());
}

TEST(TracingCoroutineTest, IndependentTaskIsHiddenFromExplicitDefault) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    source = make_subscriber();
  auto    before = tracing::current();
  auto    task   = tracing::with_default(
    source, [] { return task::spawn([] { return current_after_yield(); }).join(); });
  EXPECT_NE(runtime.block_on([&] { return std::move(task); }), source.id());
  EXPECT_EQ(tracing::current().id(), before.id());
}

} // namespace
} // namespace xpp
