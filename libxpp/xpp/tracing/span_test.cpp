/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/pair.h>
#include <xpp/tracing/dispatch.h>

#include <x/base/trace.h>

namespace {

using xpp::tracing::Context;
using xpp::tracing::Fields;
using xpp::tracing::Metadata;
using xpp::tracing::Span;
using xpp::tracing::SpanData;
using xpp::tracing::SpanId;
using xpp::tracing::Subscriber;
using xpp::tracing::Text;
using xpp::tracing::TraceId;

struct LifecycleState {
  std::mutex                                  mutex;
  std::vector<SpanId>                         created;
  std::vector<SpanId>                         entered;
  std::vector<SpanId>                         exited;
  std::vector<SpanId>                         closed;
  std::vector<xpp::Pair<SpanId, std::string>> updates;
};

struct LifecycleLayer {
  std::shared_ptr<LifecycleState> state;

  bool enabled(const Metadata &) noexcept {
    return true;
  }
  void on_new_span(const SpanData &data) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->created.push_back(data.context.span_id);
  }
  void on_record(SpanId id, Fields fields) {
    std::lock_guard<std::mutex> lock(state->mutex);
    for (const xpp::tracing::Field &field : fields)
      if (field.value.kind() == xpp::tracing::Kind::String)
        state->updates.push_back(
          {id, std::string(field.value.as_string().data(), field.value.as_string().size())});
  }
  void on_enter(SpanId id) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->entered.push_back(id);
  }
  void on_exit(SpanId id) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->exited.push_back(id);
  }
  void on_close(SpanId id) {
    std::lock_guard<std::mutex> lock(state->mutex);
    state->closed.push_back(id);
  }
};

#if X_TRACING
Subscriber lifecycle_subscriber(std::shared_ptr<LifecycleState> state) {
  auto registry = xpp::tracing::registry();
  registry.emplace<LifecycleLayer>(LifecycleLayer{std::move(state)});
  auto built = registry.build();
  EXPECT_TRUE(built.is_ok());
  return built.is_ok() ? std::move(built).unwrap() : Subscriber();
}
#endif

TEST(SpanTest, EmptySpanAndSubscriberOverrideRestoreAfterException) {
  Span empty;
  EXPECT_FALSE(empty);
  EXPECT_EQ(empty.id(), 0u);
  EXPECT_EQ(empty.context().trace_id, 0u);
  EXPECT_FALSE(empty.parent());
  EXPECT_FALSE(empty.subscriber());
  empty.record("ignored", 1);
  empty.record({{"also", "ignored"}});
  bool called = false;
  empty.in_scope([&] { called = true; });
  EXPECT_TRUE(called);
  EXPECT_EQ(xpp::tracing::current_context().trace_id, 0u);
}

TEST(SpanTest, NestedParentChildAndExceptionRestore) {
#if X_TRACING
  auto       state      = std::make_shared<LifecycleState>();
  Subscriber subscriber = lifecycle_subscriber(state);
  xpp::tracing::in_scope(subscriber, [&] {
    Span parent = xpp::tracing::span("parent", {{"request", 17}});
    ASSERT_TRUE(parent);
    EXPECT_NE(parent.id(), 0u);
    EXPECT_EQ(parent.context().trace_id, parent.context().span_id);
    EXPECT_EQ(parent.context().parent_id, 0u);
    EXPECT_EQ(parent.name(), "parent");
    EXPECT_EQ(parent.subscriber().id(), subscriber.id());
    EXPECT_FALSE(parent.parent());

    parent.in_scope([&] {
      EXPECT_EQ(xpp::tracing::current().id(), subscriber.id());
      EXPECT_EQ(xpp::tracing::current_span().id(), parent.id());
      EXPECT_EQ(xpp::tracing::current_context().span_id, parent.id());
      EXPECT_EQ(xTraceCurrent().trace_id, parent.context().trace_id);
      EXPECT_EQ(xTraceCurrent().span_id, parent.id());
      Span child = xpp::tracing::span("child");
      ASSERT_TRUE(child);
      EXPECT_EQ(child.context().trace_id, parent.context().trace_id);
      EXPECT_EQ(child.context().parent_id, parent.id());
      ASSERT_TRUE(child.parent());
      EXPECT_EQ(child.parent().id(), parent.id());
      try {
        child.in_scope([&] {
          EXPECT_EQ(xpp::tracing::current_span().id(), child.id());
          throw std::runtime_error("unwind");
        });
        FAIL() << "exception not propagated";
      } catch (const std::runtime_error &) {}
      EXPECT_EQ(xpp::tracing::current_span().id(), parent.id());
    });
    EXPECT_FALSE(xpp::tracing::current_span());
  });
  std::lock_guard<std::mutex> lock(state->mutex);
  ASSERT_EQ(state->created.size(), 2u);
  ASSERT_EQ(state->closed.size(), 2u);
  EXPECT_EQ(state->closed[0], state->created[1]);
  EXPECT_EQ(state->closed[1], state->created[0]);
  ASSERT_EQ(state->entered.size(), 2u);
  ASSERT_EQ(state->exited.size(), 2u);
  EXPECT_EQ(state->entered[0], state->created[0]);
  EXPECT_EQ(state->entered[1], state->created[1]);
  EXPECT_EQ(state->exited[0], state->created[1]);
  EXPECT_EQ(state->exited[1], state->created[0]);
#else
  SUCCEED();
#endif
}

TEST(SpanTest, CloseOnceAndParentLifetime) {
#if X_TRACING
  auto       state      = std::make_shared<LifecycleState>();
  Subscriber subscriber = lifecycle_subscriber(state);
  xpp::tracing::in_scope(subscriber, [&] {
    Span child;
    {
      Span parent = xpp::tracing::span("parent");
      child       = parent.in_scope([&] { return xpp::tracing::span("child"); });
      Span copy   = child;
      child       = Span();
      EXPECT_EQ(state->closed.size(), 0u);
      child = copy;
    }
    EXPECT_TRUE(child);
    EXPECT_TRUE(child.parent());
    child = Span();
  });
  std::lock_guard<std::mutex> lock(state->mutex);
  ASSERT_EQ(state->created.size(), 2u);
  ASSERT_EQ(state->closed.size(), 2u);
  EXPECT_EQ(state->closed[0], state->created[1]);
  EXPECT_EQ(state->closed[1], state->created[0]);
#else
  SUCCEED();
#endif
}

TEST(SpanTest, ParentAndCrossThreadFieldUpdatesUseLastWinsSnapshots) {
#if X_TRACING
  auto       state      = std::make_shared<LifecycleState>();
  Subscriber subscriber = lifecycle_subscriber(state);
  xpp::tracing::in_scope(subscriber, [&] {
    Span parent = xpp::tracing::span("parent");
    Span child  = parent.in_scope([&] {
      xpp::tracing::current_span().record("parent_key", "old");
      return xpp::tracing::span("child", {{"shared", "old"}, {"child", 1}});
    });
    parent.record("parent_key", "new");
    std::atomic<bool>     ready(false);
    std::atomic<bool>     finished(false);
    std::atomic<unsigned> writers(2);
    std::thread           first([&] {
      while (!ready.load(std::memory_order_acquire))
        std::this_thread::yield();
      child.record("shared", "first");
      if (writers.fetch_sub(1, std::memory_order_acq_rel) == 1)
        finished.store(true, std::memory_order_release);
    });
    std::thread           second([&] {
      while (!ready.load(std::memory_order_acquire))
        std::this_thread::yield();
      child.record("shared", "second");
      if (writers.fetch_sub(1, std::memory_order_acq_rel) == 1)
        finished.store(true, std::memory_order_release);
    });
    ready.store(true, std::memory_order_release);
    while (!finished.load(std::memory_order_acquire))
      std::this_thread::yield();
    first.join();
    second.join();
    child.record({{"shared", "final"}, {"status", "ok"}});
    xpp::tracing::OwnedFields  fields = child.fields();
    Fields                     view   = fields.view();
    const xpp::tracing::Field *shared = nullptr;
    const xpp::tracing::Field *status = nullptr;
    for (const xpp::tracing::Field &field : view) {
      if (field.key == "shared") shared = &field;
      if (field.key == "status") status = &field;
    }
    ASSERT_NE(shared, nullptr);
    ASSERT_NE(status, nullptr);
    EXPECT_EQ(shared->value.as_string(), "final");
    EXPECT_EQ(status->value.as_string(), "ok");
    fields     = parent.fields();
    view       = fields.view();
    bool found = false;
    for (const xpp::tracing::Field &field : view)
      if (field.key == "parent_key") {
        found = true;
        EXPECT_EQ(field.value.as_string(), "new");
      }
    EXPECT_TRUE(found);
  });
  std::lock_guard<std::mutex> lock(state->mutex);
  EXPECT_GE(state->updates.size(), 6u);
#else
  SUCCEED();
#endif
}

TEST(SpanTest, CrossThreadActivationKeepsSpanAndSubscriberAlive) {
#if X_TRACING
  auto       state      = std::make_shared<LifecycleState>();
  Subscriber subscriber = lifecycle_subscriber(state);
  Span span = xpp::tracing::in_scope(subscriber, [] { return xpp::tracing::span("migrating"); });
  ASSERT_TRUE(span);
  const SpanId  id    = span.id();
  const TraceId trace = span.context().trace_id;
  std::thread   worker([&] {
    span.in_scope([&] {
      EXPECT_EQ(xpp::tracing::current_span().id(), id);
      EXPECT_EQ(xpp::tracing::current().id(), subscriber.id());
      EXPECT_EQ(xTraceCurrent().trace_id, trace);
      EXPECT_EQ(xTraceCurrent().span_id, id);
    });
    EXPECT_FALSE(xpp::tracing::current_span());
  });
  worker.join();
  EXPECT_FALSE(xpp::tracing::current_span());
  EXPECT_EQ(xTraceCurrent().trace_id, 0u);
#else
  SUCCEED();
#endif
}

TEST(SpanOffTest, NoAllocationStateOrArgumentsAndEventsStillWork) {
#if !X_TRACING
  unsigned evaluations = 0;
  Span     span        = XPP_SPAN("off", {{"evaluated", ++evaluations}});
  EXPECT_FALSE(span);
  EXPECT_EQ(evaluations, 0u);
  span.record("ignored", ++evaluations);
  EXPECT_EQ(evaluations, 1u);
  xpp::tracing::info("ordinary log");
  EXPECT_EQ(xpp::tracing::current_context().trace_id, 0u);
#else
  SUCCEED();
#endif
}

} // namespace
