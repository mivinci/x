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
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/tracing/dispatch.h>

namespace {

using xpp::tracing::Callsite;
using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Fields;
using xpp::tracing::Kind;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::Subscriber;

struct EventRecord {
  std::string message;
  std::string target;
  std::string file;
  uint32_t    line  = 0;
  Level       level = Level::Trace;
  int64_t     value = 0;
  Context     context;
};

struct EventState {
  std::atomic<unsigned>    filter_calls{0};
  std::atomic<unsigned>    events{0};
  std::atomic<bool>        enabled{true};
  std::mutex               mutex;
  std::vector<EventRecord> records;
};

struct EventLayer {
  std::shared_ptr<EventState> state;

  explicit EventLayer(std::shared_ptr<EventState> value) : state(std::move(value)) {}

  bool enabled(const Metadata &) noexcept {
    state->filter_calls.fetch_add(1, std::memory_order_relaxed);
    return state->enabled.load(std::memory_order_relaxed);
  }

  void on_event(const Event &event, const Context &context) {
    state->events.fetch_add(1, std::memory_order_relaxed);
    EventRecord record;
    record.message.assign(event.message().data(), event.message().size());
    record.target.assign(event.metadata().target.data(), event.metadata().target.size());
    if (event.metadata().file) record.file = event.metadata().file;
    record.line    = event.metadata().line;
    record.level   = event.level();
    record.context = context;
    if (const xpp::tracing::Value *value = event.find("value"))
      if (value->kind() == Kind::I64) record.value = value->as_i64();
    std::lock_guard<std::mutex> lock(state->mutex);
    state->records.push_back(std::move(record));
  }
};

struct OnlyLastLayer {
  std::shared_ptr<EventState> state;
  size_t                      index;

  OnlyLastLayer(std::shared_ptr<EventState> value, size_t position)
      : state(std::move(value)), index(position) {}

  bool enabled(const Metadata &) noexcept {
    return index == 128;
  }
  void on_event(const Event &, const Context &) noexcept {
    state->events.fetch_add(1, std::memory_order_relaxed);
  }
};

struct ReentrantProbeState {
  std::atomic<unsigned> enabled_calls{0};
  std::atomic<unsigned> recursive_events{0};
  std::atomic<unsigned> observer_events{0};
  std::atomic<bool>     trigger{false};
};

void deep_site_one();
void deep_site_two();

struct RecursiveEventLayer {
  RecursiveEventLayer(std::shared_ptr<ReentrantProbeState> probe, void (*nested_site)())
      : state(std::move(probe)), nested(nested_site) {}

  bool enabled(const Metadata &) noexcept {
    state->enabled_calls.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  void on_event(const Event &, const Context &) {
    state->recursive_events.fetch_add(1, std::memory_order_relaxed);
    if (state->trigger.exchange(false, std::memory_order_acq_rel)) nested();
  }

  std::shared_ptr<ReentrantProbeState> state;
  void (*nested)();
};

struct ObserverEventLayer {
  explicit ObserverEventLayer(std::shared_ptr<ReentrantProbeState> probe)
      : state(std::move(probe)) {}

  void on_event(const Event &, const Context &) noexcept {
    state->observer_events.fetch_add(1, std::memory_order_relaxed);
  }

  std::shared_ptr<ReentrantProbeState> state;
};

struct FilteredFillerLayer {
  bool enabled(const Metadata &) noexcept {
    return false;
  }
  void on_event(const Event &, const Context &) noexcept {}
};

void cold_outer_site() {
  XPP_LOG_INFO("cold-outer");
}

void cold_nested_site() {
  XPP_LOG_INFO("cold-nested");
}

void warm_outer_site() {
  XPP_LOG_INFO("warm-outer");
}

void warm_nested_site() {
  XPP_LOG_INFO("warm-nested");
}

Subscriber build_reentrant_subscriber(size_t recursive_index, size_t observer_index,
                                      const std::shared_ptr<ReentrantProbeState> &state,
                                      void (*nested_site)()) {
  auto registry = xpp::tracing::registry();
  for (size_t index = 0; index <= observer_index; ++index) {
    if (index == recursive_index)
      registry.emplace<RecursiveEventLayer>(state, nested_site);
    else if (index == observer_index)
      registry.emplace<ObserverEventLayer>(state);
    else
      registry.emplace<FilteredFillerLayer>();
  }
  auto built = registry.build();
  EXPECT_TRUE(built.is_ok());
  return built.is_ok() ? std::move(built).unwrap() : Subscriber();
}

struct DeepRecursionState {
  bool consume() noexcept {
    unsigned current = remaining.load(std::memory_order_relaxed);
    while (current > 0) {
      if (remaining.compare_exchange_weak(current, current - 1, std::memory_order_relaxed))
        return true;
    }
    return false;
  }

  std::atomic<unsigned> enabled_calls{0};
  std::atomic<unsigned> enabled_events{0};
  std::atomic<unsigned> plain_events{0};
  std::atomic<unsigned> observer_events{0};
  std::atomic<unsigned> remaining{4};
};

struct DeepEnabledLayer {
  explicit DeepEnabledLayer(std::shared_ptr<DeepRecursionState> probe) : state(std::move(probe)) {}

  bool enabled(const Metadata &) noexcept {
    state->enabled_calls.fetch_add(1, std::memory_order_relaxed);
    return true;
  }
  void on_event(const Event &, const Context &) {
    state->enabled_events.fetch_add(1, std::memory_order_relaxed);
    if (state->consume()) deep_site_one();
  }

  std::shared_ptr<DeepRecursionState> state;
};

struct DeepPlainLayer {
  explicit DeepPlainLayer(std::shared_ptr<DeepRecursionState> probe) : state(std::move(probe)) {}

  void on_event(const Event &, const Context &) {
    state->plain_events.fetch_add(1, std::memory_order_relaxed);
    if (state->consume()) deep_site_two();
  }

  std::shared_ptr<DeepRecursionState> state;
};

struct DeepObserverLayer {
  explicit DeepObserverLayer(std::shared_ptr<DeepRecursionState> probe) : state(std::move(probe)) {}

  void on_event(const Event &, const Context &) noexcept {
    state->observer_events.fetch_add(1, std::memory_order_relaxed);
  }

  std::shared_ptr<DeepRecursionState> state;
};

void deep_site_one() {
  XPP_LOG_INFO("deep-one");
}

void deep_site_two() {
  XPP_LOG_INFO("deep-two");
}

template <class Layer> Subscriber make_subscriber(Layer layer) {
  auto registry = xpp::tracing::registry();
  registry.with(std::move(layer));
  auto built = registry.build();
  EXPECT_TRUE(built.is_ok());
  return built.is_ok() ? std::move(built).unwrap() : Subscriber();
}

Subscriber make_event_subscriber(std::shared_ptr<EventState> state) {
  return make_subscriber(EventLayer(state));
}

std::vector<EventRecord> records(const std::shared_ptr<EventState> &state) {
  std::lock_guard<std::mutex> lock(state->mutex);
  return state->records;
}

TEST(DispatchTest, OrdinaryEventsWorkAndPreserveMetadataFieldsAndNul) {
  auto       state      = std::make_shared<EventState>();
  Subscriber subscriber = make_event_subscriber(state);
  ASSERT_TRUE(subscriber);
  const char message[] = {'a', '\0', 'b'};
  xpp::tracing::in_scope(subscriber, [&] {
    EXPECT_TRUE(xpp::tracing::enabled(Metadata(Level::Info, "source")));
    xpp::tracing::trace("trace");
    xpp::tracing::debug("debug");
    xpp::tracing::info("info");
    xpp::tracing::warn("warn");
    xpp::tracing::error("error");
    xpp::tracing::event(Metadata(Level::Error, "custom", "source.cc", 42),
                        xpp::tracing::Text(message, sizeof(message)), {{"value", 73}});
  });
  const std::vector<EventRecord> actual = records(state);
  ASSERT_EQ(actual.size(), 6u);
  EXPECT_EQ(actual[0].level, Level::Trace);
  EXPECT_EQ(actual[1].level, Level::Debug);
  EXPECT_EQ(actual[2].level, Level::Info);
  EXPECT_EQ(actual[3].level, Level::Warn);
  EXPECT_EQ(actual[4].level, Level::Error);
  EXPECT_EQ(actual[5].target, "custom");
  EXPECT_EQ(actual[5].file, "source.cc");
  EXPECT_EQ(actual[5].line, 42u);
  ASSERT_EQ(actual[5].message.size(), 3u);
  EXPECT_EQ(actual[5].message[1], '\0');
  EXPECT_EQ(actual[5].value, 73);
}

TEST(DispatchTest, MacroSuppressesArgumentsWhileFilteredAndReloadsWarmCache) {
  auto       state       = std::make_shared<EventState>();
  Subscriber subscriber  = make_event_subscriber(state);
  unsigned   evaluations = 0;
  xpp::tracing::in_scope(subscriber, [&] {
    auto log_info = [&](const char *message) {
      XPP_LOG_INFO(message, {{"value", static_cast<int>(++evaluations)}});
    };
    state->enabled = false;
    subscriber.reload();
    log_info("suppressed");
    EXPECT_EQ(evaluations, 0u);
    EXPECT_EQ(state->events.load(), 0u);
    state->enabled = true;
    log_info("still suppressed");
    EXPECT_EQ(evaluations, 0u);
    subscriber.reload();
    log_info("accepted");
    EXPECT_EQ(evaluations, 1u);
    XPP_LOG_TRACE("trace");
    XPP_LOG_DEBUG("debug");
    XPP_LOG_WARN("warn");
    XPP_LOG_ERROR("error");
  });
  EXPECT_EQ(state->events.load(), 5u);
  const std::vector<EventRecord> actual = records(state);
  ASSERT_EQ(actual.size(), 5u);
  EXPECT_EQ(actual[0].file, __FILE__);
  EXPECT_NE(actual[0].line, 0u);
  EXPECT_EQ(actual[0].value, 1);
  EXPECT_EQ(actual[0].context.trace_id, 0u);
}

TEST(DispatchTest, ExplicitCallsiteCachesFiltersAndLazyCallbackPropagatesResult) {
  auto            state      = std::make_shared<EventState>();
  Subscriber      subscriber = make_event_subscriber(state);
  static Callsite site(Level::Warn, __FILE__, 321, "callsite");
  xpp::tracing::in_scope(subscriber, [&] {
    EXPECT_TRUE(site.enabled());
    EXPECT_TRUE(site.enabled());
    EXPECT_EQ(state->filter_calls.load(), 1u);
    EXPECT_EQ(site.metadata().line, 321u);
    EXPECT_EQ(site.metadata().level, Level::Warn);
    EXPECT_EQ(site.target(), "callsite");
    const int value = site.if_enabled([&](Callsite &current) {
      current.emit("lazy", {{"value", 19}});
      return 31;
    });
    EXPECT_EQ(value, 31);
    state->enabled = false;
    subscriber.reload();
    EXPECT_EQ(site.if_enabled([](Callsite &) { return 99; }), 0);
    site.emit("direct");
  });
  EXPECT_EQ(state->events.load(), 1u);
}

TEST(DispatchTest, SameCallsiteRoutesAlternatingSubscribersAndOverflowMask) {
  auto state    = std::make_shared<EventState>();
  auto registry = xpp::tracing::registry();
  for (size_t index = 0; index < 129; ++index)
    registry.emplace<OnlyLastLayer>(state, index);
  auto built = registry.build();
  ASSERT_TRUE(built.is_ok());
  Subscriber      subscriber = std::move(built).unwrap();
  static Callsite site(Level::Info, __FILE__, 456, "overflow");
  xpp::tracing::in_scope(subscriber, [&] { site.emit("last"); });
  EXPECT_EQ(state->events.load(), 1u);

  auto            first_state  = std::make_shared<EventState>();
  auto            second_state = std::make_shared<EventState>();
  Subscriber      first        = make_event_subscriber(first_state);
  Subscriber      second       = make_event_subscriber(second_state);
  static Callsite alternating(Level::Info, __FILE__, 789, "alternating");
  for (size_t index = 0; index < 20; ++index) {
    if (index & 1u)
      xpp::tracing::in_scope(second, [&] { alternating.emit("second"); });
    else
      xpp::tracing::in_scope(first, [&] { alternating.emit("first"); });
  }
  EXPECT_EQ(first_state->events.load(), 10u);
  EXPECT_EQ(second_state->events.load(), 10u);
}

TEST(DispatchTest, ReentrantCallsiteDoesNotCacheTemporarilySuppressedLayers) {
  auto       state      = std::make_shared<ReentrantProbeState>();
  Subscriber subscriber = build_reentrant_subscriber(0, 1, state, cold_nested_site);
  ASSERT_TRUE(subscriber);
  xpp::tracing::in_scope(subscriber, [&] {
    state->trigger.store(true, std::memory_order_release);
    cold_outer_site();
    EXPECT_EQ(state->recursive_events.load(), 1u);
    EXPECT_EQ(state->observer_events.load(), 2u);
    EXPECT_EQ(state->enabled_calls.load(), 1u);
  });
  xpp::tracing::in_scope(subscriber, [&] {
    state->trigger.store(false, std::memory_order_release);
    cold_outer_site();
    cold_nested_site();
    EXPECT_EQ(state->recursive_events.load(), 3u);
    EXPECT_EQ(state->observer_events.load(), 4u);
    EXPECT_EQ(state->enabled_calls.load(), 2u);
  });
}

TEST(DispatchTest, WarmRecursiveCallsiteDoesNotCacheTemporarilySuppressedLayers) {
  auto       state      = std::make_shared<ReentrantProbeState>();
  Subscriber subscriber = build_reentrant_subscriber(0, 1, state, warm_nested_site);
  ASSERT_TRUE(subscriber);
  xpp::tracing::in_scope(subscriber, [&] {
    warm_nested_site();
    EXPECT_EQ(state->recursive_events.load(), 1u);
    EXPECT_EQ(state->observer_events.load(), 1u);
    EXPECT_EQ(state->enabled_calls.load(), 1u);
    state->trigger.store(true, std::memory_order_release);
    warm_outer_site();
    EXPECT_EQ(state->recursive_events.load(), 2u);
    EXPECT_EQ(state->observer_events.load(), 3u);
    EXPECT_EQ(state->enabled_calls.load(), 2u);
    warm_outer_site();
    warm_nested_site();
    EXPECT_EQ(state->recursive_events.load(), 4u);
    EXPECT_EQ(state->observer_events.load(), 5u);
    EXPECT_EQ(state->enabled_calls.load(), 2u);
  });
}

TEST(DispatchTest, ReentrantCallsiteSuppressesActiveLayerAtDefaultAndHighIndices) {
  for (const bool high : {false, true}) {
    auto         state           = std::make_shared<DeepRecursionState>();
    auto         registry        = xpp::tracing::registry();
    const size_t recursive_index = high ? 64 : 0;
    const size_t observer_index  = high ? 128 : 2;
    for (size_t index = 0; index <= observer_index; ++index) {
      if (index == recursive_index)
        registry.emplace<DeepEnabledLayer>(state);
      else if (index == observer_index)
        registry.emplace<DeepObserverLayer>(state);
      else if (index == 1)
        registry.emplace<DeepPlainLayer>(state);
      else
        registry.emplace<FilteredFillerLayer>();
    }
    auto built = registry.build();
    ASSERT_TRUE(built.is_ok());
    Subscriber subscriber = std::move(built).unwrap();
    xpp::tracing::in_scope(subscriber, [&] {
      deep_site_one();
      EXPECT_EQ(state->enabled_calls.load(), 3u) << "high=" << high;
      EXPECT_EQ(state->enabled_events.load(), 2u) << "high=" << high;
      EXPECT_EQ(state->plain_events.load(), 2u) << "high=" << high;
      EXPECT_EQ(state->observer_events.load(), 5u) << "high=" << high;
    });
  }
}

TEST(DispatchTest, SeparateThreadsOwnTheirCachesAndEventsAreSafe) {
  auto       state      = std::make_shared<EventState>();
  Subscriber subscriber = make_event_subscriber(state);
  const auto produce    = [&] {
    for (size_t index = 0; index < 100; ++index)
      XPP_LOG_INFO("thread", {{"value", static_cast<int64_t>(index)}});
  };
  xpp::tracing::in_scope(subscriber, produce);
  std::thread worker([&] { xpp::tracing::in_scope(subscriber, produce); });
  worker.join();
  EXPECT_EQ(state->events.load(), 200u);
}

TEST(DispatchTest, SharedStaticCallsiteUsesPerThreadSubscriberRoutes) {
  static Callsite site(Level::Info, __FILE__, 654, "shared");
  auto            first_state  = std::make_shared<EventState>();
  auto            second_state = std::make_shared<EventState>();
  Subscriber      first        = make_event_subscriber(first_state);
  Subscriber      second       = make_event_subscriber(second_state);
  const auto      produce      = [&] {
    for (size_t index = 0; index < 100; ++index) {
      ASSERT_TRUE(site.enabled());
      ASSERT_TRUE(site.enabled());
      site.emit("cross-thread", {{"value", static_cast<int64_t>(index)}});
    }
  };
  std::thread first_thread([&] { xpp::tracing::in_scope(first, produce); });
  std::thread second_thread([&] { xpp::tracing::in_scope(second, produce); });
  first_thread.join();
  second_thread.join();
  EXPECT_EQ(first_state->events.load(), 100u);
  EXPECT_EQ(second_state->events.load(), 100u);
  EXPECT_EQ(first_state->filter_calls.load(), 1u);
  EXPECT_EQ(second_state->filter_calls.load(), 1u);
  for (const EventRecord &record : records(first_state))
    EXPECT_EQ(record.target, "shared");
  for (const EventRecord &record : records(second_state))
    EXPECT_EQ(record.target, "shared");
}

TEST(DispatchOffTest, EventAndMacroRemainAvailableWithoutSpanTracing) {
#if !X_TRACING
  auto               state       = std::make_shared<EventState>();
  Subscriber         subscriber  = make_event_subscriber(state);
  unsigned           evaluations = 0;
  xpp::tracing::Span span        = XPP_SPAN("off", {{"value", ++evaluations}});
  EXPECT_EQ(evaluations, 0u);
  EXPECT_FALSE(span);

  xpp::tracing::in_scope(subscriber, [&] {
    XPP_LOG_INFO("enabled off", {{"value", ++evaluations}});
    EXPECT_EQ(evaluations, 1u);
    EXPECT_EQ(xpp::tracing::current_context().span_id, 0u);
    span.in_scope([&] {
      xpp::tracing::info("empty forward");
      EXPECT_EQ(xpp::tracing::current().id(), subscriber.id());
    });
  });
  EXPECT_EQ(state->events.load(), 2u);
#else
  SUCCEED();
#endif
}

} // namespace
