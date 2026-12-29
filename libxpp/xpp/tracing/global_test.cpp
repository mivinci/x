/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * global_test.cpp - Process-wide default routing, shutdown drains, and native worker context.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/runtime.h>
#include <xpp/tracing.h>

namespace xpp {
namespace {

struct Counts {
  struct Snapshot {
    unsigned events;
    unsigned runtime_records;
    unsigned matched_records;
    unsigned flushes;
    unsigned closes;
  };

  void reset() noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex);
      events = runtime_records = matched_records = flushes = closes = 0;
    }
    changed.notify_all();
  }

  void add_event() noexcept {
    increment(&Counts::events);
  }

  void add_runtime(bool matched) noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++runtime_records;
      if (matched) ++matched_records;
    }
    changed.notify_all();
  }

  void add_flush() noexcept {
    increment(&Counts::flushes);
  }

  void add_close() noexcept {
    increment(&Counts::closes);
  }

  Snapshot snapshot() const {
    std::lock_guard<std::mutex> lock(mutex);
    return Snapshot{events, runtime_records, matched_records, flushes, closes};
  }

  bool wait_at_least(unsigned target_events, unsigned target_flushes, unsigned target_closes = 0,
                     unsigned                  target_matched = 0,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds(2000)) const {
    std::unique_lock<std::mutex> lock(mutex);
    return changed.wait_for(lock, timeout, [&] {
      return events >= target_events && flushes >= target_flushes && closes >= target_closes &&
             matched_records >= target_matched;
    });
  }

  mutable std::mutex              mutex;
  mutable std::condition_variable changed;
  unsigned                        events          = 0;
  unsigned                        runtime_records = 0;
  unsigned                        matched_records = 0;
  unsigned                        flushes         = 0;
  unsigned                        closes          = 0;

private:
  void increment(unsigned Counts::*member) noexcept {
    {
      std::lock_guard<std::mutex> lock(mutex);
      ++(this->*member);
    }
    changed.notify_all();
  }
};

struct Tracker {
  explicit Tracker(std::shared_ptr<Counts> value) : counts(std::move(value)) {}

  void on_event(const tracing::Event &, const tracing::Context &) const noexcept {
    counts->add_event();
  }

  void on_runtime(const xTraceRecord &record) const noexcept {
    counts->add_runtime(record.kind == xTraceKind_TlsHandshakeBegin && record.subject == 9999);
  }

  void flush() const noexcept {
    counts->add_flush();
  }

  void close() const noexcept {
    counts->add_close();
  }

  std::shared_ptr<Counts> counts;
};

struct ProcessDefault {
  std::shared_ptr<Counts> counts;
  tracing::Subscriber     subscriber;
};

ProcessDefault &process_default() {
  static ProcessDefault *state = [] {
    ProcessDefault *result = new ProcessDefault;
    result->counts         = std::make_shared<Counts>();
    auto built             = tracing::registry().emplace<Tracker>(result->counts).build();
    if (built.is_err()) throw std::runtime_error("failed to build global tracing subscriber");
    result->subscriber = std::move(built).unwrap();
    if (!tracing::set_global_default(result->subscriber))
      throw std::runtime_error("global tracing default was already installed");
    return result;
  }();
  return *state;
}

#if X_TRACING
struct WorkerCallback {
  std::promise<bool> ready;

  static void run(void *argument) {
    WorkerCallback           &self       = *static_cast<WorkerCallback *>(argument);
    const xTraceContext       native     = xTraceCurrent();
    const tracing::Subscriber global     = tracing::global_default();
    const xTraceContext       expected   = global.native_context();
    const tracing::Context    context    = tracing::current_context();
    const uint64_t            current_id = tracing::current().id();
    const uint64_t            span_id    = tracing::current_span().id();
    X_TRACE(xTraceKind_TlsHandshakeBegin, 9999, 0);
    self.ready.set_value(native.sink == expected.sink && native.trace_id == 0 &&
                         native.span_id == 0 && native.task_id == 0 && current_id == global.id() &&
                         span_id == 0 && context.trace_id == 0 && context.span_id == 0);
  }
};
#endif

TEST(TracingGlobalDefaultTest, RuntimeDrainShutdownAndWorkerRouting) {
  ProcessDefault &defaults = process_default();
  ASSERT_TRUE(defaults.subscriber);
  defaults.counts->reset();

  Counts::Snapshot baseline;
  {
    auto runtime = Runtime::builder().build().expect("runtime setup");
    runtime.block_on([] { tracing::info("global-runtime"); });
    runtime.shutdown();
    runtime.shutdown();
  }
  ASSERT_TRUE(defaults.counts->wait_at_least(1, 1));
  baseline = defaults.counts->snapshot();
  EXPECT_EQ(baseline.events, 1u);
  EXPECT_EQ(baseline.flushes, 1u);
  EXPECT_EQ(baseline.closes, 0u);

#if X_TRACING
  const xTraceContext default_context = tracing::global_default().native_context();
  ASSERT_NE(default_context.sink, nullptr);
  {
    auto                runtime = Runtime::builder().workers(1).build().expect("runtime setup");
    const xTraceContext native = runtime.block_on([] { return xTraceCurrent(); });
    EXPECT_EQ(native.sink, default_context.sink);
    EXPECT_TRUE(runtime.block_on([] { return tracing::current().id(); }) ==
                tracing::global_default().id());
    runtime.shutdown();
    runtime.shutdown();
  }
#endif

  {
    auto runtime = Runtime::builder().workers(2).build().expect("runtime setup");
    runtime.block_on([] { tracing::info("global-pool"); });
    runtime.shutdown();
    runtime.shutdown();
  }
#if X_TRACING
  ASSERT_TRUE(defaults.counts->wait_at_least(2, baseline.flushes + 2));
#else
  ASSERT_TRUE(defaults.counts->wait_at_least(2, baseline.flushes + 1));
#endif
  baseline = defaults.counts->snapshot();
  EXPECT_EQ(baseline.events, 2u);
  EXPECT_EQ(baseline.closes, 0u);

  const std::shared_ptr<Counts> local_counts = std::make_shared<Counts>();
  auto local_built = tracing::registry().emplace<Tracker>(local_counts).build();
  ASSERT_TRUE(local_built.is_ok());
  const tracing::Subscriber local = std::move(local_built).unwrap();
  {
    auto runtime = Runtime::builder().workers(2).subscriber(local).build().expect("runtime setup");
    runtime.block_on([] { tracing::info("explicit-runtime"); });
    runtime.shutdown();
    runtime.shutdown();
  }
  ASSERT_TRUE(local_counts->wait_at_least(1, 1));
  {
    const Counts::Snapshot state = local_counts->snapshot();
    EXPECT_EQ(state.events, 1u);
    EXPECT_EQ(state.flushes, 1u);
    EXPECT_EQ(state.closes, 0u);
  }
  {
    const Counts::Snapshot state = defaults.counts->snapshot();
    EXPECT_EQ(state.events, 2u);
    EXPECT_EQ(state.flushes, baseline.flushes);
    EXPECT_EQ(state.closes, 0u);
  }

#if X_TRACING
  defaults.counts->reset();
  WorkerCallback callback;
  auto           ready = callback.ready.get_future();
  {
    auto       runtime = Runtime::builder().workers(1).build().expect("runtime setup");
    xEventLoop loop = runtime.block_on([] { return xEventLoopCurrent(); });
    ASSERT_NE(loop, nullptr);
    ASSERT_EQ(xEventLoopPost(loop, &WorkerCallback::run, &callback), xErrno_Ok);
    ASSERT_EQ(ready.wait_for(std::chrono::milliseconds(2000)), std::future_status::ready);
    EXPECT_TRUE(ready.get());
    runtime.shutdown();
    runtime.shutdown();
  }
  ASSERT_TRUE(defaults.counts->wait_at_least(0, 1, 0, 1));
  {
    const Counts::Snapshot state = defaults.counts->snapshot();
    EXPECT_EQ(state.events, 0u);
    EXPECT_EQ(state.matched_records, 1u);
    EXPECT_EQ(state.flushes, 1u);
    EXPECT_EQ(state.closes, 0u);
  }
#endif
}

} // namespace
} // namespace xpp
