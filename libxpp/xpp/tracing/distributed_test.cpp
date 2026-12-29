/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/runtime.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/tracing/metrics.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/subscriber.h>

#include <x/base/error.h>
#include <x/base/trace.h>

namespace {
namespace tr = xpp::tracing;

TEST(DistributedTracing, ServiceIsOwnedAndValidatedAtRegistration) {
  EXPECT_FALSE(tr::registry().distributed("").build());
  EXPECT_FALSE(tr::registry().distributed(tr::Text("a\0b", 3)).build());
  EXPECT_FALSE(tr::registry().distributed(tr::Text("\xff", 1)).build());
  auto builder   = tr::registry();
  char service[] = "gateway";
  builder.distributed(service);
  service[0] = 'X';
  auto built = builder.build();
#if X_TRACING
  ASSERT_TRUE(built);
  EXPECT_EQ(built->service_name(), "gateway");
#else
  static_assert(sizeof(tr::Context) == 3 * sizeof(uint64_t), "disabled contexts stay compact");
  ASSERT_TRUE(built.is_err());
  EXPECT_EQ(built.unwrap_err().raw_xerrno(), xErrno_NotSupported);
#endif
}

#if X_TRACING
TEST(DistributedTracing, PropagationOnlyKeepsOwnedWireStateAndSkipsSnapshots) {
  auto counts = tr::metrics();
  auto client = tr::registry().distributed("client").with(counts).build();
  auto public_server =
    tr::registry().distributed("edge", tr::RemoteParent::Restart).sample(0).build();
  ASSERT_TRUE(client && public_server);
  char state[]  = "vendor=abc";
  char name[]   = "0123456789abcdef-long";
  auto incoming = tr::Span::from_remote(*client, {7, 0, 9, 0}, state, name, tr::fields({{"k", 1}}));
  state[0] = name[0] = 'X';
  auto child         = incoming.in_scope([] { return tr::span("short", {{"field", 3}}); });
  auto retry         = child.restart({});
  EXPECT_EQ(incoming.name(), "0123456789abcdef-long");
  EXPECT_EQ(retry.name(), "short");
  EXPECT_EQ(retry.tracestate(), "vendor=abc");
  EXPECT_EQ(retry.context().parent_id, incoming.id());
  EXPECT_NE(child.id(), retry.id());
  for (auto *span : {&incoming, &child, &retry}) {
    span->record("update", 1);
    EXPECT_FALSE(span->context().sampled());
    EXPECT_EQ(span->context().trace_context().trace_id_high, 7u);
    EXPECT_EQ(span->context().trace_context().trace_id_low, 0u);
    EXPECT_TRUE(span->fields().view().empty());
    EXPECT_EQ(client->native_context(span->context(), 1).sink, nullptr);
    span->finish();
  }
  EXPECT_EQ(counts.snapshot().spans_started, 0u);
  auto isolated =
    tr::Span::create(*public_server, incoming, tr::Metadata(tr::Level::Info), "x", {});
  EXPECT_TRUE(isolated.context().trace_context().valid());
  EXPECT_FALSE(isolated.parent());
  EXPECT_FALSE(isolated.context().sampled());
  EXPECT_TRUE(isolated.tracestate().empty());
}

TEST(DistributedTracing, RemoteSamplingSurvivesYieldAndBlockingWorkWhenLocalRootsAreOff) {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  auto           metrics = tr::metrics();
  auto           built   = tr::registry().distributed("worker").sample(0).with(metrics).build();
  ASSERT_TRUE(built);
  auto runtime = xpp::Runtime::builder()
                   .workers(2)
                   .blocking_threads(1)
                   .blocking_queue_capacity(8)
                   .subscriber(*built)
                   .build()
                   .expect("runtime setup");
  auto         server = tr::Span::from_remote(*built, {77, 55, 1, 1}, "a=b", "server");
  auto         check  = [server]() {
    const auto wire = tr::current_context().trace_context();
    EXPECT_TRUE(wire.sampled());
    EXPECT_EQ(wire.trace_id_high, 77u);
    EXPECT_EQ(wire.trace_id_low, 55u);
    EXPECT_EQ(tr::current_span().tracestate(), "a=b");
    EXPECT_NE(xTraceCurrent().sink, nullptr);
    EXPECT_EQ(xTraceCurrent().span_id, server.id());
    return xTraceCurrent().task_id;
  };
  auto id = runtime.block_on([&] {
    EXPECT_EQ(xTraceCurrent().sink, nullptr);
    return xpp::task::scope([&](xpp::task::Scope group) {
      return server.in_scope(
        [&] { return group.spawn([check] { return xpp::task::yield_now().then(check); }).join(); });
    });
  });
  EXPECT_NE(id, 0u);
  auto work =
    runtime.block_on([&] { return server.in_scope([&] { return xpp::spawn_blocking(check); }); });
  work.join().await();
  server.finish(200);
  runtime.shutdown();
  ASSERT_TRUE(built->close().await());
  const auto stats = metrics.snapshot();
  EXPECT_EQ(stats.spans_started, 1u);
  EXPECT_EQ(stats.spans_closed, 1u);
  EXPECT_EQ(stats.enters, stats.exits);
  EXPECT_EQ(stats.runtime[xTraceKind_WorkBegin], 1u);
  EXPECT_EQ(stats.runtime[xTraceKind_WorkEnd], 1u);
  EXPECT_EQ(stats.runtime[xTraceKind_SpanEnd], 1u);
}

TEST(DistributedTracing, CloseDrainsSealedScopesWithoutAdmittingUnrelatedUpdates) {
  struct Hooks {
    unsigned &updates;
    void      on_record(tr::SpanId, tr::Fields) {
      ++updates;
    }
  };
  unsigned updates = 0;
  auto     metrics = tr::metrics();
  auto     built   = tr::registry().distributed("svc").with(metrics).with(Hooks{updates}).build();
  ASSERT_TRUE(built);
  auto first  = tr::Span::from_remote(*built, {1, 2, 3, 1}, {}, "first");
  auto second = tr::Span::from_remote(*built, {2, 3, 4, 1}, {}, "second");
  first.record("before", 1);
  first.in_scope([&] {
    std::thread writer([&] { first.finish(201); });
    first.finish(202);
    writer.join();
    built->close();
    EXPECT_EQ(metrics.snapshot().spans_closed, 0u);
    first.record("late", 2);
    second.record("after-close", 3);
    EXPECT_FALSE(tr::span("late"));
    EXPECT_FALSE(second.restart({}));
    EXPECT_FALSE(first.enter());
  });
  ASSERT_TRUE(built->close().await());
  const auto stats = metrics.snapshot();
  EXPECT_EQ(updates, 1u);
  EXPECT_EQ(stats.spans_closed, 1u);
  EXPECT_EQ(stats.enters, 1u);
  EXPECT_EQ(stats.exits, 1u);
  EXPECT_EQ(stats.runtime[xTraceKind_SpanEnd], 1u);
}
#endif

} // namespace
