/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * fiber_test.cpp - Fiber/yield and offloaded-work tracing isolation.
 */

#if XPP_FIBER && X_TRACING

#include <cstdint>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/fiber.h>
#include <xpp/runtime.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/tracing/dispatch.h>
#include <xpp/tracing/span.h>

#include <x/base/trace.h>

namespace xpp {
namespace {

using tracing::Context;
using tracing::Event;
using tracing::Span;
using tracing::Subscriber;

struct Observation {
  uint64_t subscriber = 0;
  uint64_t span       = 0;
  uint64_t trace      = 0;
  uint64_t task       = 0;
};

struct Message {
  std::string text;
  Context     context;
};

struct TraceState {
  std::mutex                mutex;
  std::vector<Message>      messages;
  std::vector<xTraceRecord> records;
};

struct TraceLayer {
  explicit TraceLayer(std::shared_ptr<TraceState> state) : state(std::move(state)) {}

  void on_event(const Event &event, const Context &context) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->messages.push_back(
      Message{std::string(event.message().data(), event.message().size()), context});
  }

  void on_runtime(const xTraceRecord &record) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->records.push_back(record);
  }

  std::shared_ptr<TraceState> state;
};

Subscriber make_subscriber(const std::shared_ptr<TraceState> &state) {
  auto registry = tracing::registry();
  registry.emplace<TraceLayer>(state).runtime_buffer(1, 256);
  auto built = registry.build();
  EXPECT_TRUE(built.is_ok());
  if (built.is_err()) return Subscriber();
  return std::move(built).unwrap();
}

Observation inspect() {
  Observation result;
  result.subscriber = tracing::current().id();
  result.span       = tracing::current_span().id();
  const auto native = xTraceCurrent();
  result.trace      = native.trace_id;
  result.task       = native.task_id;
  return result;
}

Observation observe() {
  const Observation result = inspect();
  tracing::info("observe");
  return result;
}

std::vector<Message> messages(TraceState &state) {
  std::lock_guard<std::mutex> lock(state.mutex);
  return state.messages;
}

void expect_observation(const Observation &actual, const Subscriber &expected_subscriber,
                        const Span &expected_span) {
  EXPECT_EQ(actual.subscriber, expected_subscriber.id());
  EXPECT_EQ(actual.span, expected_span.id());
  EXPECT_EQ(actual.trace, expected_span.context().trace_id);
}

void expect_equal_observation(const Observation &actual, const Observation &expected) {
  EXPECT_EQ(actual.subscriber, expected.subscriber);
  EXPECT_EQ(actual.span, expected.span);
  EXPECT_EQ(actual.trace, expected.trace);
  EXPECT_EQ(actual.task, expected.task);
}

TEST(TracingFiberTest, InterleavedFibersRestoreTheirSpanAcrossYields) {
  auto       runtime = Runtime::builder().build().expect("runtime setup");
  auto       state1 = std::make_shared<TraceState>();
  auto       state2 = std::make_shared<TraceState>();
  Subscriber first  = make_subscriber(state1);
  Subscriber second = make_subscriber(state2);
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  const Span first_span  = tracing::in_scope(first, [] { return tracing::span("first-fiber"); });
  const Span second_span = tracing::in_scope(second, [] { return tracing::span("second-fiber"); });
  ASSERT_TRUE(first_span);
  ASSERT_TRUE(second_span);
  Observation first_initial, first_resumed, second_initial, second_resumed;
  uint64_t    first_task = 0, second_task = 0;
  runtime.block_on([&] {
    first_span.in_scope([&] {
      first_task = xTraceCurrent().task_id;
      fiber([&] {
        first_initial = observe();
        task::yield_now().await();
        first_resumed = observe();
      });
      EXPECT_EQ(tracing::current().id(), first.id());
      EXPECT_EQ(tracing::current_span().id(), first_span.id());
      EXPECT_EQ(xTraceCurrent().task_id, first_task);
    });
    second_span.in_scope([&] {
      second_task = xTraceCurrent().task_id;
      fiber([&] {
        second_initial = observe();
        task::yield_now().await();
        second_resumed = observe();
      });
      EXPECT_EQ(tracing::current().id(), second.id());
      EXPECT_EQ(tracing::current_span().id(), second_span.id());
      EXPECT_EQ(xTraceCurrent().task_id, second_task);
    });
    EXPECT_FALSE(tracing::current_span());
  });
  expect_observation(first_initial, first, first_span);
  expect_equal_observation(first_resumed, first_initial);
  expect_observation(second_initial, second, second_span);
  expect_equal_observation(second_resumed, second_initial);
  EXPECT_EQ(first_initial.task, first_task);
  EXPECT_EQ(second_initial.task, second_task);
  EXPECT_EQ(first_initial.task, first_resumed.task);
  EXPECT_EQ(second_initial.task, second_resumed.task);
  EXPECT_FALSE(tracing::current());
  EXPECT_FALSE(tracing::current_span());
  ASSERT_EQ(messages(*state1).size(), 2u);
  ASSERT_EQ(messages(*state2).size(), 2u);
  for (const auto &message : messages(*state1))
    EXPECT_EQ(message.context.span_id, first_span.id());
  for (const auto &message : messages(*state2))
    EXPECT_EQ(message.context.span_id, second_span.id());
}

TEST(TracingFiberTest, AbortedFiberUnwindsWithoutCrossContaminatingSiblings) {
  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  std::promise<void> entered;
  auto               entered_future = entered.get_future();
  auto               first_state    = std::make_shared<TraceState>();
  auto               second_state   = std::make_shared<TraceState>();
  auto               first          = make_subscriber(first_state);
  auto               second         = make_subscriber(second_state);
  const Span  cancelled_span = tracing::in_scope(first, [] { return tracing::span("cancelled"); });
  const Span  sibling_span   = tracing::in_scope(second, [] { return tracing::span("sibling"); });
  Observation aborted;
  uint64_t    cancelled_task = 0;
  auto        parent         = runtime.executor().spawn([&] {
    return cancelled_span.in_scope([&] {
      cancelled_task = xTraceCurrent().task_id;
      return fiber([&] {
        auto never = async<void>();
        entered.set_value();
        try {
          never.first.await();
        } catch (const TaskCancelled &) {
          aborted = observe();
          throw;
        }
      });
    });
  });
  entered_future.wait();
  parent.abort();
  EXPECT_THROW(parent.join().await(), TaskCancelled);
  expect_observation(aborted, first, cancelled_span);
  EXPECT_EQ(aborted.task, cancelled_task);

  Observation sibling_initial, sibling_resumed;
  runtime.block_on([&] {
    return sibling_span.in_scope([&] {
      return fiber([&] {
        sibling_initial = observe();
        task::yield_now().await();
        sibling_resumed = observe();
      });
    });
  });
  expect_observation(sibling_initial, second, sibling_span);
  expect_equal_observation(sibling_resumed, sibling_initial);
  ASSERT_EQ(messages(*first_state).size(), 1u);
  EXPECT_EQ(messages(*first_state)[0].context.span_id, cancelled_span.id());
  ASSERT_EQ(messages(*second_state).size(), 2u);
  EXPECT_EQ(messages(*second_state)[0].context.span_id, sibling_span.id());
  EXPECT_EQ(messages(*second_state)[1].context.span_id, sibling_span.id());
}

TEST(TracingWorkTest, CapturedInheritsSpanAndNativeTaskAcrossWorkerAndCleanup) {
  struct Job {
    Job(Observation &worker_, Observation &cleanup_, std::promise<void> &done_)
        : worker(&worker_), cleanup(&cleanup_), done(&done_) {}
    Job(Job &&other) noexcept
        : worker(other.worker), cleanup(other.cleanup), done(other.done), active(other.active) {
      other.active = false;
    }
    Job(const Job &)            = delete;
    Job &operator=(const Job &) = delete;
    ~Job() {
      if (!active) return;
      *cleanup = observe();
      done->set_value();
    }
    void operator()() {
      *worker = observe();
    }

    Observation        *worker;
    Observation        *cleanup;
    std::promise<void> *done;
    bool                active = true;
  };

  auto               runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto               state  = std::make_shared<TraceState>();
  auto               sub    = make_subscriber(state);
  const auto         before = xTraceCurrent();
  const Span         parent = tracing::in_scope(sub, [] { return tracing::span("offload"); });
  Observation        worker, cleanup;
  std::promise<void> cleaned;
  auto               cleaned_future = cleaned.get_future();
  uint64_t           task_id        = 0;
  runtime.block_on([&] {
    return parent.in_scope([&] {
      task_id = xTraceCurrent().task_id;
      return fiber(512 * 1024, [&] {
        task::yield_now().await();
        work(Job(worker, cleanup, cleaned)).await();
      });
    });
  });
  expect_observation(worker, sub, parent);
  cleaned_future.wait();
  expect_equal_observation(cleanup, worker);
  EXPECT_EQ(worker.task, task_id);
  EXPECT_EQ(cleanup.task, task_id);
  EXPECT_EQ(xTraceCurrent().task_id, before.task_id);
  EXPECT_EQ(xTraceCurrent().trace_id, before.trace_id);
  const auto captured = messages(*state);
  ASSERT_EQ(captured.size(), 2u);
  for (const auto &message : captured)
    EXPECT_EQ(message.context.span_id, parent.id());

  Observation unscoped;
  runtime.block_on([&] { return work([&] { unscoped = inspect(); }); });
  EXPECT_EQ(unscoped.subscriber, 0u);
  EXPECT_EQ(unscoped.span, 0u);
  EXPECT_EQ(unscoped.trace, 0u);
  EXPECT_EQ(unscoped.task, 0u);
  EXPECT_EQ(messages(*state).size(), 2u);
}

} // namespace
} // namespace xpp

#endif // XPP_FIBER && X_TRACING
