/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <chrono>
#include <cstdint>
#include <future>
#include <limits>
#include <memory>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/task.h>
#if X_TRACING
#include <xpp/tracing/span.h>

#include <x/base/trace.h>
#endif

namespace xpp {
namespace {

constexpr unsigned kTimeoutMs = 5000;

class WorkPoolApiTest : public ::testing::Test {
protected:
  EventLoop loop;
  WaitScope scope{loop};
};

TEST_F(WorkPoolApiTest, RejectsInvalidLimits) {
  EXPECT_THROW(WorkPool(0, 1), std::invalid_argument);
  EXPECT_THROW(WorkPool(1, 0), std::invalid_argument);
  EXPECT_THROW(WorkPool(1, std::numeric_limits<size_t>::max()), std::length_error);
}

TEST_F(WorkPoolApiTest, RunsOnWorkerAndContinuesOnLoop) {
  WorkPool     pool(1, 1);
  auto         caller = std::this_thread::get_id();
  Promise<int> job    = pool.submit([caller] {
    EXPECT_NE(std::this_thread::get_id(), caller);
    EXPECT_TRUE(xTaskIsWorker());
    EXPECT_THROW(resolve(42).await(), BlockingAwaitError);
    return 21;
  });
  auto         result = job.then([caller](int value) {
    EXPECT_EQ(std::this_thread::get_id(), caller);
    return value * 2;
  });
  EXPECT_EQ(timeout(kTimeoutMs, std::move(result)).await().unwrap_or(-1), 42);
}

TEST_F(WorkPoolApiTest, PropagatesExceptionAndRunsNextVoidJob) {
  std::atomic<int> calls{0};
  WorkPool         pool(1, 1);
  auto             failed = pool.submit([]() -> int { throw std::domain_error("job failed"); });
  EXPECT_THROW(timeout(kTimeoutMs, std::move(failed)).await(), std::domain_error);

  Promise<void> done = pool.submit([&] { ++calls; });
  EXPECT_TRUE(timeout(kTimeoutMs, std::move(done)).await());
  EXPECT_EQ(calls.load(), 1);
}

TEST_F(WorkPoolApiTest, MovesCallableAndResult) {
  struct Job {
    std::unique_ptr<int> value;
    std::unique_ptr<int> operator()() {
      return std::move(value);
    }
  };
  WorkPool pool(1, 1);
  auto result = timeout(kTimeoutMs, pool.submit(Job{std::unique_ptr<int>(new int(42))})).await();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap());
  EXPECT_EQ(*result.unwrap(), 42);
}

TEST_F(WorkPoolApiTest, CopiesAlignedCallableAndReleasesCapturesBeforeAwait) {
  struct alignas(128) Job {
    std::shared_ptr<int> input;
    int                  operator()()                  &{
      EXPECT_EQ(reinterpret_cast<uintptr_t>(this) % alignof(Job), 0u);
      return *input;
    }
  };
  WorkPool           pool(1, 2);
  Job                fn{std::make_shared<int>(42)};
  std::weak_ptr<int> capture = fn.input;
  auto               first   = pool.submit(fn);
  fn.input.reset();
  // The next job on this worker starts after the first job retires.
  EXPECT_TRUE(timeout(kTimeoutMs, pool.submit([] {})).await());
  EXPECT_TRUE(capture.expired());
  EXPECT_EQ(first.await(), 42);
}

TEST_F(WorkPoolApiTest, BoundsConcurrencyAndRejectsOverflowWhileOrdinaryWorkProgresses) {
  std::atomic<int>   active{0};
  std::promise<void> started[2];
  WorkPool           pool(2, 1);
  std::promise<void> release;
  auto               gate = release.get_future().share();
  Promise<bool>      running[2];

  // A cold burst can immediately use both worker slots and the waiting slot.
  for (int i = 0; i < 2; ++i) {
    running[i] = pool.submit([&, gate, i] {
      ++active;
      started[i].set_value();
      auto status = gate.wait_for(std::chrono::milliseconds(2 * kTimeoutMs));
      --active;
      return status == std::future_status::ready;
    });
  }

  auto queued   = pool.submit([&] { return active.load(); });
  auto rejected = pool.submit([] { ADD_FAILURE() << "rejected job ran"; });
  // A zero timeout polls once while both workers are still held.
  EXPECT_THROW(timeout(0, std::move(rejected)).await(), WorkPoolFull);
  for (auto &signal : started)
    ASSERT_EQ(signal.get_future().wait_for(std::chrono::milliseconds(kTimeoutMs)),
              std::future_status::ready);
  EXPECT_EQ(timeout(kTimeoutMs, work([] { return 42; })).await().unwrap_or(-1), 42);
  EXPECT_EQ(active.load(), 2);

  release.set_value();
  for (auto &job : running)
    EXPECT_TRUE(timeout(kTimeoutMs, std::move(job)).await().unwrap_or(false));
  EXPECT_LT(timeout(kTimeoutMs, std::move(queued)).await().unwrap_or(2), 2);
}

#if XPP_HAS_COROUTINES
Promise<int> await_pool_job(WorkPool &pool) {
  int value = co_await pool.submit([] { return 41; });
  co_return value + 1;
}

TEST_F(WorkPoolApiTest, SupportsCoAwait) {
  WorkPool pool(1, 1);
  EXPECT_EQ(timeout(kTimeoutMs, await_pool_job(pool)).await().unwrap_or(-1), 42);
}
#endif

#if X_TRACING
TEST_F(WorkPoolApiTest, CapturesAtSubmitAndRestoresWorkerContext) {
  std::promise<void> started;
  auto               entered = started.get_future();
  WorkPool           pool(1, 2);

  // Keep the only worker busy until the submitting scope has exited.
  std::promise<void> release;
  auto               gate    = release.get_future().share();
  auto               blocker = pool.submit([&started, gate] {
    started.set_value();
    return gate.wait_for(std::chrono::milliseconds(2 * kTimeoutMs)) == std::future_status::ready;
  });
  ASSERT_EQ(entered.wait_for(std::chrono::milliseconds(kTimeoutMs)), std::future_status::ready);

  struct Observation {
    std::thread::id thread;
    uint64_t        subscriber;
    uint64_t        span;
    uint64_t        trace;
  };
  auto inspect = [] {
    return Observation{std::this_thread::get_id(), tracing::current().id(),
                       tracing::current_span().id(), xTraceCurrent().trace_id};
  };

  Observation          expected;
  Promise<Observation> traced;
  {
    auto built = tracing::registry().build();
    ASSERT_TRUE(built.is_ok());
    const auto subscriber = std::move(built).unwrap();
    const auto parent = tracing::in_scope(subscriber, [] { return tracing::span("work_pool"); });
    ASSERT_TRUE(parent);
    expected = {std::this_thread::get_id(), subscriber.id(), parent.id(),
                parent.context().trace_id};
    traced   = parent.in_scope([&] { return pool.submit(inspect); });
  }
  release.set_value();
  ASSERT_TRUE(timeout(kTimeoutMs, std::move(blocker)).await().unwrap_or(false));

  auto first = timeout(kTimeoutMs, std::move(traced)).await();
  ASSERT_TRUE(first);
  EXPECT_NE(first.unwrap().thread, expected.thread);
  EXPECT_EQ(first.unwrap().subscriber, expected.subscriber);
  EXPECT_EQ(first.unwrap().span, expected.span);
  EXPECT_EQ(first.unwrap().trace, expected.trace);

  auto next = timeout(kTimeoutMs, pool.submit(inspect)).await();
  ASSERT_TRUE(next);
  EXPECT_EQ(next.unwrap().thread, first.unwrap().thread);
  EXPECT_EQ(next.unwrap().subscriber, 0u);
  EXPECT_EQ(next.unwrap().span, 0u);
  EXPECT_EQ(next.unwrap().trace, 0u);
}
#endif

} // namespace
} // namespace xpp
