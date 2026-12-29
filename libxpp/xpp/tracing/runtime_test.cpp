/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * runtime_test.cpp - Per-poll activation, defaults and cleanup.
 */

#include <atomic>
#include <cstdint>
#include <mutex>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/node.h>
#include <xpp/runtime.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/tracing/instrument.h>
#include <xpp/tracing/span.h>

namespace xpp {
namespace {

using tracing::Context;
using tracing::Event;
using tracing::Subscriber;

struct Proof {
  explicit Proof(uint64_t id) : expected(id), hits(0), misses(0) {}
  void check(uint64_t expected_override = 0) {
    const uint64_t expected_id = expected_override ? expected_override : expected;
    if (tracing::current().id() == expected_id)
      ++hits;
    else
      ++misses;
  }
  uint64_t expected;
  uint64_t hits;
  uint64_t misses;
  uint64_t polls                 = 0;
  uint64_t destructor_calls      = 0;
  bool     throw_on_poll         = false;
  uint64_t unexpected_completion = 0;
};

struct EmptyLayer {
  void on_event(const Event &, const Context &) noexcept {}
};

#if X_TRACING
struct NativeCapture {
  std::mutex                mutex;
  std::vector<xTraceRecord> records;
};

struct RuntimeSinkLayer {
  explicit RuntimeSinkLayer(NativeCapture &target, double rate = 0.25)
      : capture(target), rate(rate) {}

  double sample_rate() const noexcept {
    return rate;
  }

  void on_runtime(const xTraceRecord &record) {
    std::lock_guard<std::mutex> lock(capture.mutex);
    capture.records.push_back(record);
  }

  NativeCapture &capture;
  double         rate;
};
#endif

Subscriber make_subscriber() {
  auto builder = tracing::registry();
  builder.emplace<EmptyLayer>();
  auto built = builder.build();
  EXPECT_TRUE(built.is_ok());
  if (built.is_err()) return Subscriber();
  return std::move(built).unwrap();
}

struct ProbeNode final : _::PromiseNode<void> {
  explicit ProbeNode(Proof *proof) : proof(proof) {}
  ~ProbeNode() override {
    proof->check();
    ++proof->destructor_calls;
  }
  Option<Void> poll(const PromiseContext &) override {
    proof->check();
    ++proof->polls;
    if (proof->throw_on_poll) throw std::runtime_error("instrument-poll");
    return Option<Void>(Void{});
  }
  Proof *proof;
};

inline Promise<void> make_probe(Proof *proof) {
  return Promise<void>(
    _::OwnPromiseNode<void>(_::promise::allocate<ProbeNode>(nullptr, std::move(proof))));
}

struct PendingProbeNode final : _::PromiseNode<int> {
  explicit PendingProbeNode(Proof *proof) : proof(proof) {}
  ~PendingProbeNode() override {
    proof->check();
    ++proof->destructor_calls;
  }
  Option<int> poll(const PromiseContext &cx) override {
    proof->check();
    ++proof->polls;
    waker.register_by_ref(cx.waker());
    return none;
  }
  Proof             *proof;
  AtomicPromiseWaker waker;
};

inline Promise<int> make_pending_probe(Proof *proof) {
  return Promise<int>(
    _::OwnPromiseNode<int>(_::promise::allocate<PendingProbeNode>(nullptr, std::move(proof))));
}

TEST(TracingInstrumentTest, BlockingJobSeesItsRuntimeSubscriber) {
  auto    subscriber = make_subscriber();
  auto    runtime    = Runtime::builder()
                   .workers(1)
                   .blocking_threads(1)
                   .blocking_queue_capacity(1)
                   .subscriber(subscriber)
                   .build()
                   .expect("runtime setup");
  auto    job = runtime.spawn_blocking([] { return tracing::current().id(); });
  EXPECT_EQ(job.join().await(), subscriber.id());
}

TEST(TracingInstrumentTest, BlockingWorkerRestoresContextWithoutNativeSink) {
  struct ExitLayer {
    std::atomic<unsigned> &exits;
    void                   on_exit(tracing::SpanId) {
      // A layer can reenter tracing before the worker takes its next job.
      EXPECT_FALSE(tracing::current_span());
      EXPECT_FALSE(tracing::current());
      ++exits;
    }
  };
  std::atomic<unsigned> exits{0};
  auto                  built = tracing::registry().with(ExitLayer{exits}).build();
  ASSERT_TRUE(built.is_ok());
  auto subscriber = std::move(built).unwrap();
  auto span       = tracing::in_scope(subscriber, [] { return tracing::span("scoped"); });
  ASSERT_EQ(subscriber.native_context().sink, nullptr);
  struct Observation {
    std::thread::id thread;
    uint64_t        subscriber;
    uint64_t        span;
  };
  auto inspect = [] {
    return Observation{std::this_thread::get_id(), tracing::current().id(),
                       tracing::current_span().id()};
  };

  auto runtime =
    Runtime::builder().workers(1).blocking_threads(1).blocking_queue_capacity(1).build().expect(
      "runtime setup");
  auto    scoped = runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      return span.in_scope([&] { return group.spawn_blocking(inspect).join(); });
    });
  });
  auto    next   = runtime.spawn_blocking(inspect).join().await();
  EXPECT_EQ(scoped.subscriber, span.subscriber().id());
  EXPECT_EQ(scoped.span, span.id());
  EXPECT_EQ(exits.load(), X_TRACING ? 2u : 0u);
  EXPECT_EQ(next.thread, scoped.thread);
  EXPECT_EQ(next.subscriber, 0u);
  EXPECT_EQ(next.span, 0u);
}

TEST(TracingInstrumentTest, PollErrorAndDropRestoreOuterSubscriber) {
#if X_TRACING
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    source = make_subscriber();
  auto    outer  = make_subscriber();
  auto    span   = in_scope(source, [] { return tracing::span("poll"); });
  ASSERT_TRUE(span);
  auto scoped = in_scope(source, [&] { return tracing::span("scoped"); });
  ASSERT_TRUE(scoped);
  Proof proof(span.subscriber().id());
  proof.throw_on_poll = true;
  tracing::in_scope(outer, [&] {
    auto task = make_probe(&proof).instrument(span);
    EXPECT_THROW(task.await(), std::runtime_error);
    EXPECT_EQ(tracing::current().id(), outer.id());
    auto pending = make_probe(&proof).instrument(span);
    auto missed  = make_probe(&proof).instrument(scoped);
  });
  EXPECT_EQ(proof.misses, 0u);
  EXPECT_EQ(proof.hits, 4u);
  EXPECT_EQ(proof.polls, 1u);
  EXPECT_EQ(proof.destructor_calls, 3u);
#else
  (void)make_probe;
#endif
}

TEST(TracingInstrumentTest, MovedValueAndVoidRetainTheirResultTypes) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    source = make_subscriber();
  Proof   proof(source.id());
  auto    pending = tracing::with_default(source, [&proof] {
    proof.check();
    return resolve(42);
  });
  static_assert(std::is_same<decltype(pending), Promise<int>>::value, "int result");
  Promise<int> moved = std::move(pending);
  EXPECT_FALSE(pending);
  EXPECT_EQ(moved.await(), 42);
  auto void_task = tracing::with_default(source, [&proof] { proof.check(); });
  static_assert(std::is_same<decltype(void_task), Promise<void>>::value, "void result");
  runtime.block_on([&void_task] { return std::move(void_task); });
  EXPECT_EQ(proof.hits, 2u);
  EXPECT_EQ(proof.misses, 0u);
}

TEST(TracingInstrumentTest, ExplicitPromiseOverloadSurvivesSafeMigration) {
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    source = make_subscriber();
  Proof   proof(source.id());
  auto pending = tracing::with_default(source, task::yield_now().then([&proof] { proof.check(); }));
  runtime.block_on([&pending] { return std::move(pending); });
  EXPECT_EQ(proof.hits, 1u);
  EXPECT_EQ(proof.misses, 0u);
}

TEST(TracingInstrumentTest, CancellingRaceDestroysPendingBodyUnderDefault) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    source = make_subscriber();
  Proof   proof(source.id());
  auto    pending = tracing::with_default(source, [&proof] { return make_pending_probe(&proof); });
  auto    loser   = pending.then([&proof](int value) {
    ++proof.unexpected_completion;
    return value;
  });
  auto    winner  = race(std::move(loser), resolve(7));
  EXPECT_EQ(winner.await(), 7);
  EXPECT_EQ(proof.polls, 1u);
  EXPECT_EQ(proof.destructor_calls, 1u);
  EXPECT_EQ(proof.hits, 2u);
  EXPECT_EQ(proof.unexpected_completion, 0u);
  EXPECT_EQ(proof.misses, 0u);
}

TEST(TracingInstrumentTest, EmptyDefaultDoesNothingAndEmptySpanKeepsAbi) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  Proof   proof(tracing::current().id());
  auto    task = tracing::with_default(Subscriber(), [&proof] { proof.check(); });
  static_assert(std::is_same<decltype(task), Promise<void>>::value, "void result");
  task.await();
  auto span  = tracing::Span();
  auto moved = resolve(9).instrument(span);
  EXPECT_EQ(moved.await(), 9);
  EXPECT_EQ(proof.misses, 0u);
}

TEST(TracingInstrumentTest, RuntimeDefaultPartialRatePreservesSubjectSampling) {
#if X_TRACING
  EventLoop loop;
  WaitScope scope(loop);

  NativeCapture capture;
  auto          built =
    tracing::registry().emplace<RuntimeSinkLayer>(capture).runtime_buffer(1, 1024).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber subscriber = std::move(built).unwrap();

  {
    tracing::_::RuntimeDefault runtime_default(subscriber);
    ASSERT_NE(xTraceCurrent().sink, nullptr);
    for (uint64_t subject = 1; subject <= 256; ++subject) {
      X_TRACE(xTraceKind_TlsHandshakeBegin, subject, 0);
      X_TRACE(xTraceKind_TlsHandshakeEnd, subject, 1);
    }
  }

  auto flushed = timeout(2000, subscriber.flush()).await();
  ASSERT_TRUE(flushed.is_some());
  ASSERT_TRUE(flushed.unwrap().is_ok());

  std::vector<xTraceRecord> records;
  {
    std::lock_guard<std::mutex> lock(capture.mutex);
    records.swap(capture.records);
  }

  size_t expected = 0;
  for (uint64_t subject = 1; subject <= 256; ++subject)
    if (xTraceSample(subject, 0.25)) expected += 2;
  ASSERT_EQ(records.size(), expected);
  size_t cursor = 0;
  for (uint64_t subject = 1; subject <= 256; ++subject) {
    if (!xTraceSample(subject, 0.25)) continue;
    ASSERT_LE(cursor + 2, records.size());
    EXPECT_EQ(records[cursor].subject, subject);
    EXPECT_EQ(records[cursor].kind, xTraceKind_TlsHandshakeBegin);
    EXPECT_EQ(records[cursor].value, 0u);
    EXPECT_EQ(records[cursor + 1].subject, subject);
    EXPECT_EQ(records[cursor + 1].kind, xTraceKind_TlsHandshakeEnd);
    EXPECT_EQ(records[cursor + 1].value, 1u);
    EXPECT_EQ(records[cursor].trace_id, 0u);
    EXPECT_EQ(records[cursor].task_id, 0u);
    cursor += 2;
  }
  EXPECT_EQ(cursor, records.size());
  EXPECT_EQ(subscriber.stats().runtime_dropped, 0u);

  auto closed = timeout(2000, subscriber.close()).await();
  ASSERT_TRUE(closed.is_some());
  ASSERT_TRUE(closed.unwrap().is_ok());
#endif
}

#if X_TRACING
TEST(TracingInstrumentTest, NestedEventLoopCallbackUsesRuntimeDefaultAndRestoresOuter) {
  EventLoop test_loop;
  WaitScope test_scope(test_loop);

  auto make_sub = [](NativeCapture &capture) {
    return tracing::registry()
      .emplace<RuntimeSinkLayer>(capture, 1.0)
      .runtime_buffer(1, 1024)
      .build()
      .unwrap();
  };
  NativeCapture       capture_a;
  NativeCapture       capture_b;
  Subscriber          sub_a    = make_sub(capture_a);
  Subscriber          sub_b    = make_sub(capture_b);
  const xTraceContext native_a = sub_a.native_context();
  const xTraceContext native_b = sub_b.native_context();
  ASSERT_NE(native_a.sink, nullptr);
  ASSERT_NE(native_b.sink, nullptr);
  ASSERT_NE(native_a.sink, native_b.sink);

  struct Probe {
    uint64_t   id;
    xTraceSink sink;
    void       check() {
      const xTraceContext native = xTraceCurrent();
      EXPECT_EQ(tracing::current().id(), id);
      EXPECT_EQ(tracing::current_span().id(), 0u);
      EXPECT_EQ(tracing::current_context().span_id, 0u);
      EXPECT_EQ(native.sink, sink);
      EXPECT_EQ(native.trace_id, 0u);
      EXPECT_EQ(native.span_id, 0u);
      EXPECT_EQ(native.task_id, 0u);
    }
    static void post(void *arg) {
      static_cast<Probe *>(arg)->check();
    }
  };
  Probe probe = {sub_a.id(), native_a.sink};

  auto runtime = Runtime::builder().subscriber(sub_a).build().expect("runtime setup");
  runtime.block_on([&] {
    tracing::in_scope(sub_b, [&] {
      tracing::Span outer = tracing::span("outer");
      ASSERT_TRUE(outer);
      outer.in_scope([&] {
        const xTraceContext before = xTraceCurrent();
        EXPECT_EQ(tracing::current().id(), sub_b.id());
        EXPECT_EQ(tracing::current_span().id(), outer.id());
        EXPECT_EQ(tracing::current_context().span_id, outer.id());
        EXPECT_EQ(before.sink, native_b.sink);
        EXPECT_EQ(before.trace_id, outer.context().trace_id);
        EXPECT_EQ(before.span_id, outer.id());
        EXPECT_NE(before.task_id, 0u);

        EventLoop inner;
        ASSERT_TRUE(inner);
        WaitScope inner_scope(inner);
        ASSERT_EQ(xEventLoopPost(inner.handle(), &Probe::post, &probe), xErrno_Ok);
        xEventLoopRun(inner.handle(), X_RUN_NOWAIT);

        EXPECT_EQ(tracing::current().id(), sub_b.id());
        EXPECT_EQ(tracing::current_span().id(), outer.id());
        EXPECT_EQ(tracing::current_context().span_id, outer.id());
        const xTraceContext after = xTraceCurrent();
        EXPECT_EQ(after.sink, before.sink);
        EXPECT_EQ(after.trace_id, before.trace_id);
        EXPECT_EQ(after.span_id, before.span_id);
        EXPECT_EQ(after.task_id, before.task_id);
      });
    });
  });
  runtime.shutdown();

  EXPECT_EQ(tracing::current().id(), 0u);
  EXPECT_EQ(tracing::current_span().id(), 0u);
  const xTraceContext outside = xTraceCurrent();
  EXPECT_EQ(outside.sink, nullptr);
  EXPECT_EQ(outside.trace_id, 0u);
  EXPECT_EQ(outside.span_id, 0u);
  EXPECT_EQ(outside.task_id, 0u);

  auto cleanup = [](const Subscriber &subscriber) {
    ASSERT_TRUE(subscriber.flush().await().is_ok());
    ASSERT_TRUE(subscriber.close().await().is_ok());
  };
  cleanup(sub_a);
  cleanup(sub_b);
}
#endif

} // namespace
} // namespace xpp
