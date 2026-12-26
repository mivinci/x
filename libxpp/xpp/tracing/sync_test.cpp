/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/sync/mutex.h>
#include <xpp/sync/semaphore.h>
#include <xpp/sync/wait_queue.h>

#include <x/trace/tracer.h>

namespace xpp {
namespace {

struct RecordStore {
  std::mutex                mutex;
  std::vector<xTraceRecord> records;
  bool                      flushed     = false;
  int                       flush_error = 0;
  std::condition_variable   flushed_changed;
};

void save_batch(void *arg, const xTraceRecord *records, size_t count) {
  auto                       &store = *static_cast<RecordStore *>(arg);
  std::lock_guard<std::mutex> lock(store.mutex);
  store.records.insert(store.records.end(), records, records + count);
}

void save_flush(void *arg, int error) {
  auto &store = *static_cast<RecordStore *>(arg);
  {
    std::lock_guard<std::mutex> lock(store.mutex);
    store.flush_error = error;
    store.flushed     = true;
  }
  store.flushed_changed.notify_all();
}

class SyncTraceTracer {
public:
  SyncTraceTracer() : SyncTraceTracer(true) {}

  explicit SyncTraceTracer(bool valid) {
    if (!valid) return;
    EXPECT_EQ(xTracerOpen(1, 64, 1.0, save_batch, &store, nullptr, &tracer), 0);
  }

  SyncTraceTracer(const SyncTraceTracer &)            = delete;
  SyncTraceTracer &operator=(const SyncTraceTracer &) = delete;

  ~SyncTraceTracer() {
    if (!tracer) return;
    xTracerDestroy(tracer);
  }

  bool valid() const {
    return tracer != nullptr;
  }

  xTraceContext bind(uint64_t trace_id, uint64_t task_id) {
    xTraceContext context = xTracerContext(tracer);
    context.trace_id      = trace_id;
    context.task_id       = task_id;
    return xTraceSwap(context);
  }

  void restore(xTraceContext context) {
    xTraceSwap(context);
  }

  std::vector<xTraceRecord> snapshot() {
    {
      std::lock_guard<std::mutex> lock(store.mutex);
      store.flushed     = false;
      store.flush_error = 0;
    }
    xTracerFlush(tracer, save_flush, &store);
    std::vector<xTraceRecord>    result;
    std::unique_lock<std::mutex> lock(store.mutex);
    if (!store.flushed_changed.wait_for(lock, std::chrono::seconds(5),
                                        [this] { return store.flushed; })) {
      ADD_FAILURE() << "timed out waiting for tracer flush";
      return result;
    }
    EXPECT_EQ(store.flush_error, 0);
    result.swap(store.records);
    return result;
  }

private:
  xTracer     tracer = nullptr;
  RecordStore store;
};

class ScopedBind {
public:
  ScopedBind(SyncTraceTracer &tracer, uint64_t trace_id, uint64_t task_id)
      : m_tracer(tracer), m_previous(tracer.bind(trace_id, task_id)) {}
  ~ScopedBind() {
    m_tracer.restore(m_previous);
  }

  ScopedBind(const ScopedBind &)            = delete;
  ScopedBind &operator=(const ScopedBind &) = delete;

private:
  SyncTraceTracer &m_tracer;
  xTraceContext    m_previous;
};

struct TraceEntry : sync::_::Waiter {};

TEST(SyncTraceTest, CondvarTransferRetainsWaitAndDefersWakeToActualGrant) {
  SyncTraceTracer tracing;
  ASSERT_TRUE(tracing.valid());
  sync::Mutex<bool> value(false);
  auto              condition = value.condvar([](const bool &ready) noexcept { return ready; });
  auto              node      = xpp::_::_extract_node(condition.wait());
  PromiseContext    context;
  {
    ScopedBind bound(tracing, 101, 201);
    ASSERT_FALSE(node->poll(context));
  }
  {
    ScopedBind bound(tracing, 102, 202);
    ASSERT_FALSE(node->poll(context));
  }
  {
    ScopedBind bound(tracing, 103, 203);
    auto       guard = value.try_lock();
    ASSERT_TRUE(guard);
    *guard.unwrap() = true;
  }
  auto guard = node->poll(context);
  ASSERT_TRUE(guard);
  guard = none;

  auto records = tracing.snapshot();
  ASSERT_EQ(records.size(), 2u);
  EXPECT_EQ(records[0].kind, xTraceKind_SyncWait);
  EXPECT_EQ(records[0].trace_id, 101u);
  EXPECT_EQ(records[0].task_id, 201u);
  EXPECT_NE(records[0].subject, 0u);
  EXPECT_EQ(records[1].kind, xTraceKind_SyncWake);
  EXPECT_EQ(records[1].trace_id, 101u);
  EXPECT_EQ(records[1].task_id, 201u);
  EXPECT_EQ(records[1].subject, records[0].subject);
  EXPECT_GT(records[1].timestamp_ns, records[0].timestamp_ns);
}

TEST(SyncTraceTest, TransferDoesNotAttributeWaitWithoutSink) {
  SyncTraceTracer tracing;
  ASSERT_TRUE(tracing.valid());
  sync::Mutex<bool> value(false);
  auto              condition = value.condvar([](const bool &ready) noexcept { return ready; });
  auto              node      = xpp::_::_extract_node(condition.wait());
  PromiseContext    context;
  ASSERT_FALSE(node->poll(context));

  {
    ScopedBind bound(tracing, 102, 202);
    auto       guard = value.try_lock();
    ASSERT_TRUE(guard);
    *guard.unwrap() = true;
  }
  auto guard = node->poll(context);
  ASSERT_TRUE(guard);
  guard = none;

  auto records = tracing.snapshot();
  EXPECT_TRUE(records.empty());
}

TEST(SyncTraceTest, WakeKeepsWaitingContextAcrossThreads) {
  SyncTraceTracer tracing;
  ASSERT_TRUE(tracing.valid());
  TraceEntry                     entry;
  sync::_::WaitQueue<TraceEntry> queue;
  auto                           waker = PromiseWaker::create();
  {
    ScopedBind bound(tracing, 101, 201);
    ASSERT_FALSE(queue.register_or_update(entry, waker));
  }

  std::thread release([&] {
    ScopedBind bound(tracing, 102, 202);
    auto       wake = queue.wake(entry);
    ASSERT_TRUE(wake);
    wake.unwrap().wake();
  });
  release.join();

  auto records = tracing.snapshot();
  ASSERT_EQ(records.size(), 2u);
  EXPECT_EQ(records[0].kind, xTraceKind_SyncWait);
  EXPECT_EQ(records[0].trace_id, 101u);
  EXPECT_EQ(records[0].task_id, 201u);
  EXPECT_NE(records[0].subject, 0u);
  EXPECT_EQ(records[1].kind, xTraceKind_SyncWake);
  EXPECT_EQ(records[1].trace_id, 101u);
  EXPECT_EQ(records[1].task_id, 201u);
  EXPECT_EQ(records[1].subject, records[0].subject);
  EXPECT_NE(records[1].thread_id, records[0].thread_id);
}

TEST(SyncTraceTest, ReplacingAWakerDoesNotRecordOrOverwriteWaitContext) {
  SyncTraceTracer tracing;
  ASSERT_TRUE(tracing.valid());
  TraceEntry                     entry;
  sync::_::WaitQueue<TraceEntry> queue;
  {
    ScopedBind bound(tracing, 101, 201);
    ASSERT_FALSE(queue.register_or_update(entry, PromiseWaker::create()));
  }
  {
    ScopedBind bound(tracing, 102, 202);
    EXPECT_TRUE(queue.register_or_update(entry, PromiseWaker::create()));
  }
  {
    ScopedBind bound(tracing, 103, 203);
    ASSERT_TRUE(queue.cancel(entry));
  }

  auto records = tracing.snapshot();
  ASSERT_EQ(records.size(), 2u);
  EXPECT_EQ(records[0].kind, xTraceKind_SyncWait);
  EXPECT_EQ(records[0].trace_id, 101u);
  EXPECT_EQ(records[0].task_id, 201u);
  EXPECT_EQ(records[1].kind, xTraceKind_SyncCancel);
  EXPECT_EQ(records[1].trace_id, 101u);
  EXPECT_EQ(records[1].task_id, 201u);
  EXPECT_EQ(records[1].subject, records[0].subject);
}

TEST(SyncTraceTest, SemaphoreSeparatesAdmissionAndCancellation) {
  SyncTraceTracer tracing;
  ASSERT_TRUE(tracing.valid());
  sync::Semaphore limit(1);
  auto            permit = limit.try_acquire();
  ASSERT_TRUE(permit);
  auto           node = xpp::_::_extract_node(limit.acquire());
  PromiseContext context;
  {
    ScopedBind bound(tracing, 101, 201);
    ASSERT_FALSE(node->poll(context));
  }

  {
    ScopedBind bound(tracing, 102, 202);
    permit = none;
  }
  permit = node->poll(context).unwrap();
  permit = none;

  node   = xpp::_::_extract_node(limit.acquire());
  permit = limit.try_acquire();
  ASSERT_TRUE(permit);
  {
    ScopedBind bound(tracing, 101, 201);
    ASSERT_FALSE(node->poll(context));
  }
  node.reset();

  auto records = tracing.snapshot();
  ASSERT_EQ(records.size(), 4u);
  EXPECT_EQ(records[0].kind, xTraceKind_SyncWait);
  EXPECT_EQ(records[0].trace_id, 101u);
  EXPECT_EQ(records[0].task_id, 201u);
  EXPECT_EQ(records[1].kind, xTraceKind_SyncWake);
  EXPECT_EQ(records[1].trace_id, 101u);
  EXPECT_EQ(records[1].task_id, 201u);
  EXPECT_EQ(records[1].subject, records[0].subject);
  EXPECT_EQ(records[2].kind, xTraceKind_SyncWait);
  EXPECT_EQ(records[2].trace_id, 101u);
  EXPECT_EQ(records[2].task_id, 201u);
  EXPECT_EQ(records[3].kind, xTraceKind_SyncCancel);
  EXPECT_EQ(records[3].trace_id, 101u);
  EXPECT_EQ(records[3].task_id, 201u);
  EXPECT_EQ(records[3].subject, records[2].subject);
  EXPECT_NE(records[2].subject, records[0].subject);
}

} // namespace
} // namespace xpp

#endif
