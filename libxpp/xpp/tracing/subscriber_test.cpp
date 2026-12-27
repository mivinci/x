/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/promise/context.h>
#include <xpp/tracing/dispatch.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/subscriber.h>

#include <x/base/trace.h>

namespace {

using xpp::Promise;
using xpp::PromiseResolver;
using xpp::io::Error;
using xpp::io::ErrorKind;
using xpp::io::Result;
using xpp::tracing::Callsite;
using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Field;
using xpp::tracing::Fields;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::Registry;
using xpp::tracing::SpanData;
using xpp::tracing::SpanId;
using xpp::tracing::Subscriber;
using xpp::tracing::Text;
using xpp::tracing::Value;

using Barres      = xpp::io::Result<void>;
using BarResolver = PromiseResolver<Barres>;

struct ProbeState {
  ProbeState(size_t count, std::vector<unsigned char> enabled)
      : counts(new std::atomic<uint64_t>[count]) {
    for (size_t i = 0; i < count; ++i)
      allowed[i].store(enabled[i], std::memory_order_relaxed);
    for (size_t i = 0; i < count; ++i)
      counts[i].store(0, std::memory_order_relaxed);
  }

  void set_allowed(size_t count, const std::vector<unsigned char> &values) {
    std::lock_guard<std::mutex> lock(mutex);
    for (size_t i = 0; i < count; ++i)
      allowed[i].store(values[i], std::memory_order_release);
  }

  uint64_t count(size_t index) const {
    return counts[index].load(std::memory_order_acquire);
  }

  std::atomic<unsigned char>               allowed[160] = {};
  std::unique_ptr<std::atomic<uint64_t>[]> counts;
  std::mutex                               mutex;
  std::vector<size_t>                      order;
};

struct IndexedLayer {
  IndexedLayer(size_t layer_index, std::shared_ptr<ProbeState> state)
      : index(layer_index), probe(std::move(state)) {}

  bool enabled(const Metadata &) const noexcept {
    return probe->allowed[index].load(std::memory_order_acquire) != 0;
  }

  void on_event(const Event &, const Context &) noexcept {
    probe->counts[index].fetch_add(1, std::memory_order_release);
    std::lock_guard<std::mutex> lock(probe->mutex);
    probe->order.push_back(index);
  }

  size_t                      index;
  std::shared_ptr<ProbeState> probe;
};

std::vector<unsigned char> allowed_mask(size_t count, const std::vector<size_t> &selected) {
  std::vector<unsigned char> result(count, 0);
  for (size_t index : selected)
    if (index < count) result[index] = 1;
  return result;
}

Subscriber build_indexed(const std::shared_ptr<ProbeState> &state, size_t count) {
  Registry registry = xpp::tracing::registry();
  for (size_t i = 0; i < count; ++i)
    registry.emplace<IndexedLayer>(i, state);
  auto built = registry.build();
  EXPECT_TRUE(built.is_ok());
  if (built.is_err()) return Subscriber();
  return std::move(built).unwrap();
}

class ThreadJoiner {
public:
  ThreadJoiner() = default;
  ~ThreadJoiner() {
    join();
  }
  template <class Func> void start(Func &&func) {
    threads.emplace_back(std::forward<Func>(func));
  }
  void join() {
    for (auto &thread : threads)
      if (thread.joinable()) thread.join();
    threads.clear();
  }

private:
  std::vector<std::thread> threads;
};

template <class T> xpp::Option<T> await_bounded(Promise<T> promise, uint64_t timeout_ms = 2000) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  return xpp::timeout(timeout_ms, std::move(promise)).await();
}

TEST(SubscriberTest, StaticMasksCoverBoundariesAndPreserveOrder) {
  const size_t sizes[] = {1, 63, 64, 65, 128, 129};
  for (size_t count : sizes) {
    std::vector<size_t> all;
    for (size_t i = 0; i < count; ++i)
      all.push_back(i);
    auto           all_state      = std::make_shared<ProbeState>(count, allowed_mask(count, all));
    Subscriber     all_subscriber = build_indexed(all_state, count);
    const Metadata all_meta(Level::Info, "all");
    EXPECT_TRUE(all_subscriber.enabled(all_meta)) << "layers=" << count;
    all_subscriber.event(Event(all_meta, "message", Fields(), 0));
    for (size_t i = 0; i < count; ++i)
      EXPECT_EQ(all_state->count(i), 1u) << "layers=" << count << " index=" << i;
    ASSERT_EQ(all_state->order.size(), count);
    for (size_t i = 0; i < count; ++i)
      EXPECT_EQ(all_state->order[i], i) << "layers=" << count;

    const std::vector<size_t> selected = {0, 62, 63, 64, 65, 126, 127, 128};
    auto       select_state = std::make_shared<ProbeState>(count, allowed_mask(count, selected));
    Subscriber select_subscriber = build_indexed(select_state, count);
    const Metadata select_meta(Level::Info, "selected");
    select_subscriber.event(Event(select_meta, "message", Fields(), 0));
    std::vector<size_t> expected;
    for (size_t index : selected)
      if (index < count) expected.push_back(index);
    for (size_t i = 0; i < count; ++i)
      EXPECT_EQ(select_state->count(i), allowed_mask(count, selected)[i] ? 1u : 0u)
        << "layers=" << count << " index=" << i;
    EXPECT_EQ(select_state->order, expected) << "layers=" << count;
  }
}

TEST(SubscriberTest, AllFilteredOverflowMasksSkipLazyAndMacroEvaluation) {
  for (size_t count : {size_t{65}, size_t{129}}) {
    auto           state       = std::make_shared<ProbeState>(count, allowed_mask(count, {}));
    Subscriber     subscriber  = build_indexed(state, count);
    unsigned       evaluations = 0;
    const Metadata metadata(Level::Info, "overflow-empty");
    Callsite       site(Level::Info, __FILE__, 200, "overflow-empty");
    xpp::tracing::in_scope(subscriber, [&] {
      EXPECT_FALSE(subscriber.enabled(metadata)) << "layers=" << count;
      EXPECT_FALSE(site.enabled()) << "layers=" << count;
      EXPECT_EQ(site.if_enabled([&](Callsite &) {
        ++evaluations;
        return 1;
      }),
                0);
      xpp::tracing::in_scope(subscriber, [&] {
        XPP_LOG_INFO("filtered", {{"value", static_cast<int>(++evaluations)}});
      });
      EXPECT_EQ(evaluations, 0u) << "layers=" << count;
    });
    for (size_t index = 0; index < count; ++index)
      EXPECT_EQ(state->count(index), 0u) << "layers=" << count << " index=" << index;
  }
}

TEST(SubscriberTest, OverflowMasksDeliverOnlyUniqueDeepLayer) {
  for (size_t count : {size_t{65}, size_t{129}}) {
    const size_t   deep       = count - 1;
    auto           state      = std::make_shared<ProbeState>(count, allowed_mask(count, {deep}));
    Subscriber     subscriber = build_indexed(state, count);
    const Metadata metadata(Level::Info, "overflow-deep");
    xpp::tracing::_::CallsiteCache cache;
    EXPECT_TRUE(subscriber.enabled(metadata, cache)) << "layers=" << count;
    EXPECT_TRUE(subscriber.enabled(metadata, cache)) << "layers=" << count;
    subscriber.event(Event(metadata, "deep", Fields(), 0), Context(), cache);
    for (size_t index = 0; index < deep; ++index)
      EXPECT_EQ(state->count(index), 0u) << "layers=" << count << " index=" << index;
    EXPECT_EQ(state->count(deep), 1u) << "layers=" << count;
    ASSERT_EQ(state->order.size(), 1u) << "layers=" << count;
    EXPECT_EQ(state->order[0], deep) << "layers=" << count;
  }
}

TEST(SubscriberTest, EmptySubscriberAndInvalidBuildInputs) {
  Subscriber     empty;
  const Metadata info(Level::Info, "empty");
  EXPECT_FALSE(empty);
  EXPECT_EQ(empty.id(), 0u);
  EXPECT_FALSE(empty.enabled(info));
  EXPECT_EQ(empty.sample_rate(), 1.0);
  EXPECT_TRUE(empty.stats().accepted == 0u);
  EXPECT_TRUE(empty.flush().await().is_ok());
  EXPECT_TRUE(empty.close().await().is_ok());

  auto bad_level = xpp::tracing::registry().level(static_cast<Level>(200)).build();
  EXPECT_TRUE(bad_level.is_err());
  auto bad_rate = xpp::tracing::registry().sample(-0.1).build();
  EXPECT_TRUE(bad_rate.is_err());
  auto high_rate = xpp::tracing::registry().sample(1.1).build();
  EXPECT_TRUE(high_rate.is_err());
  auto bad_shards = xpp::tracing::registry().runtime_buffer(0, 1).build();
  EXPECT_TRUE(bad_shards.is_err());
  auto bad_capacity = xpp::tracing::registry().runtime_buffer(1, 0).build();
  EXPECT_TRUE(bad_capacity.is_err());
  Subscriber first  = build_indexed(std::make_shared<ProbeState>(1, allowed_mask(1, {0})), 1);
  Subscriber second = build_indexed(std::make_shared<ProbeState>(1, allowed_mask(1, {0})), 1);
  EXPECT_NE(first.id(), 0u);
  EXPECT_NE(second.id(), 0u);
  EXPECT_NE(first.id(), second.id());
}

TEST(SubscriberTest, OpenFailureReleasesEarlierLayersInOrder) {
  struct OpenLayer {
    std::shared_ptr<std::vector<std::string>> opened;
    std::shared_ptr<std::mutex>               mutex;
    std::string                               name;
    bool                                      fail = false;
    OpenLayer(std::shared_ptr<std::vector<std::string>> log, std::shared_ptr<std::mutex> lock,
              std::string value, bool fails)
        : opened(std::move(log)), mutex(std::move(lock)), name(std::move(value)), fail(fails) {}
    xpp::io::Result<void> open() {
      {
        std::lock_guard<std::mutex> lock(*mutex);
        opened->push_back(name);
      }
      if (fail) return xpp::io::Result<void>(xpp::err, Error(ErrorKind::Other));
      return xpp::io::Result<void>(xpp::ok);
    }
    void on_event(const Event &, const Context &) {}
  };
  auto opened = std::make_shared<std::vector<std::string>>();
  auto mutex  = std::make_shared<std::mutex>();
  auto built  = xpp::tracing::registry()
                 .emplace<OpenLayer>(opened, mutex, "a", false)
                 .emplace<OpenLayer>(opened, mutex, "b", true)
                 .emplace<OpenLayer>(opened, mutex, "c", false)
                 .build();
  ASSERT_TRUE(built.is_err());
  ASSERT_EQ(opened->size(), 2u);
  EXPECT_EQ((*opened)[0], "a");
  EXPECT_EQ((*opened)[1], "b");
}

TEST(SubscriberTest, OneCallsiteCacheSeparatesSubscribers) {
  auto       first  = std::make_shared<ProbeState>(64, allowed_mask(64, {0, 63}));
  auto       second = std::make_shared<ProbeState>(65, allowed_mask(65, {0, 64}));
  Subscriber a      = build_indexed(first, 64);
  Subscriber b      = build_indexed(second, 65);
  xpp::tracing::_::CallsiteCache cache;
  const Metadata                 metadata(Level::Info, "shared");
  const Event                    event(metadata, "cache", Fields(), 0);

  EXPECT_TRUE(a.enabled(metadata, cache));
  a.event(event, Context(), cache);
  EXPECT_TRUE(b.enabled(metadata, cache));
  b.event(event, Context(), cache);
  EXPECT_TRUE(a.enabled(metadata, cache));
  a.event(event, Context(), cache);

  EXPECT_EQ(first->count(0), 2u);
  EXPECT_EQ(first->count(63), 2u);
  EXPECT_EQ(second->count(0), 1u);
  EXPECT_EQ(second->count(64), 1u);
}

struct DynamicLayer {
  explicit DynamicLayer(std::shared_ptr<std::atomic<int>> state) : state_(std::move(state)) {}

  bool accepts(const Event &event, const Context &context) const noexcept {
    const int mode = state_->load(std::memory_order_acquire);
    if (mode == 1) return event.find(Text("allow")) != nullptr;
    if (mode == 2) return context.trace_id == 77;
    return true;
  }

  void on_event(const Event &, const Context &) noexcept {
    accepted->fetch_add(1, std::memory_order_release);
  }

  std::shared_ptr<std::atomic<int>>      state_;
  std::shared_ptr<std::atomic<uint64_t>> accepted = std::make_shared<std::atomic<uint64_t>>(0);
};

TEST(SubscriberTest, ReloadAndSetLevelInvalidateCachedMask) {
  auto                           state      = std::make_shared<ProbeState>(3, allowed_mask(3, {0}));
  Subscriber                     subscriber = build_indexed(state, 3);
  xpp::tracing::_::CallsiteCache cache;
  const Metadata                 metadata(Level::Info, "changing");
  const Event                    event(metadata, "cached", Fields(), 0);

  EXPECT_TRUE(subscriber.enabled(metadata, cache));
  subscriber.event(event, Context(), cache);
  EXPECT_EQ(state->count(0), 1u);

  { state->set_allowed(3, allowed_mask(3, {1, 2})); }
  EXPECT_TRUE(subscriber.enabled(metadata, cache));
  subscriber.event(event, Context(), cache);
  EXPECT_EQ(state->count(0), 2u);
  EXPECT_EQ(state->count(1), 0u);
  EXPECT_EQ(state->count(2), 0u);
  subscriber.reload();
  EXPECT_TRUE(subscriber.enabled(metadata, cache));
  subscriber.event(event, Context(), cache);
  EXPECT_EQ(state->count(0), 2u);
  EXPECT_EQ(state->count(1), 1u);
  EXPECT_EQ(state->count(2), 1u);

  subscriber.set_level(Level::Error);
  EXPECT_FALSE(subscriber.enabled(metadata, cache));
  subscriber.event(event, Context(), cache);
  EXPECT_EQ(state->count(1), 1u);
  subscriber.set_level(Level::Info);
  EXPECT_TRUE(subscriber.enabled(metadata, cache));
  subscriber.event(event, Context(), cache);
  EXPECT_EQ(state->count(1), 2u);
  EXPECT_EQ(state->count(2), 2u);
}

TEST(SubscriberTest, AcceptsRunsPerEventAfterStaticAdmission) {
  auto         mode = std::make_shared<std::atomic<int>>(1);
  DynamicLayer layer(mode);
  auto         built = xpp::tracing::registry().with(layer).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber                     subscriber = std::move(built).unwrap();
  const Metadata                 metadata(Level::Info, "dynamic");
  xpp::tracing::_::CallsiteCache cache;

  ASSERT_TRUE(subscriber.enabled(metadata, cache));
  const Field one[] = {{Text("allow"), Value(1)}};
  const Event allow_event(metadata, "yes", Fields(one, 1), 0);
  const Event deny_event(metadata, "no", Fields(), 0);
  subscriber.event(allow_event, Context(), cache);
  subscriber.event(deny_event, Context(), cache);
  EXPECT_EQ(layer.accepted->load(), 1u);

  mode->store(2, std::memory_order_release);
  subscriber.event(allow_event, Context(), cache);
  subscriber.event(deny_event, Context(77), cache);
  EXPECT_EQ(layer.accepted->load(), 2u);

  mode->store(0, std::memory_order_release);
  subscriber.set_level(Level::Warn);
  subscriber.event(deny_event, Context(), cache);
  EXPECT_EQ(layer.accepted->load(), 2u);
  subscriber.set_level(Level::Info);
  subscriber.event(deny_event, Context(), cache);
  EXPECT_EQ(layer.accepted->load(), 3u);
}

struct ReentrantLayer {
  ReentrantLayer(Subscriber inner_subscriber, std::shared_ptr<xpp::tracing::_::CallsiteCache> cache,
                 std::shared_ptr<std::atomic<uint64_t>> calls)
      : inner(std::move(inner_subscriber)), shared_cache(std::move(cache)),
        reentry_calls(std::move(calls)) {}

  bool enabled(const Metadata &) const noexcept {
    return true;
  }

  void on_event(const Event &event, const Context &context) noexcept {
    reentry_calls->fetch_add(1, std::memory_order_release);
    inner.event(event, context, *shared_cache);
  }

  Subscriber                                      inner;
  std::shared_ptr<xpp::tracing::_::CallsiteCache> shared_cache;
  std::shared_ptr<std::atomic<uint64_t>>          reentry_calls;
};

struct InnerLayer {
  std::shared_ptr<std::atomic<uint64_t>> events = std::make_shared<std::atomic<uint64_t>>(0);
  void                                   on_event(const Event &, const Context &) noexcept {
    events->fetch_add(1, std::memory_order_release);
  }
};

TEST(SubscriberTest, ReentrantEventDoesNotPolluteCallsiteCache) {
  struct TailLayer {
    std::shared_ptr<std::atomic<uint64_t>> calls;
    void                                   on_event(const Event &, const Context &) noexcept {
      calls->fetch_add(1, std::memory_order_release);
    }
  };
  auto inner_layer = std::make_shared<InnerLayer>();
  auto inner_built = xpp::tracing::registry().with(*inner_layer).build();
  ASSERT_TRUE(inner_built.is_ok());
  Subscriber inner = std::move(inner_built).unwrap();
  auto       cache = std::make_shared<xpp::tracing::_::CallsiteCache>();
  auto       calls = std::make_shared<std::atomic<uint64_t>>(0);
  auto       tail  = std::make_shared<std::atomic<uint64_t>>(0);
  auto       built = xpp::tracing::registry()
                 .emplace<ReentrantLayer>(inner, cache, calls)
                 .emplace<TailLayer>(TailLayer{tail})
                 .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber outer        = std::move(built).unwrap();
  auto       inner_built2 = xpp::tracing::registry().with(*inner_layer).build();
  ASSERT_TRUE(inner_built2.is_ok());
  Subscriber direct_inner = std::move(inner_built2).unwrap();

  const Metadata metadata(Level::Info, "reentrant");
  const Event    event(metadata, "event", Fields(), 0);
  EXPECT_TRUE(outer.enabled(metadata, *cache));
  outer.event(event, Context(), *cache);
  EXPECT_EQ(inner_layer->events->load(), 1u);
  EXPECT_EQ(calls->load(), 1u);
  EXPECT_EQ(tail->load(), 1u);
  EXPECT_TRUE(direct_inner.enabled(metadata, *cache));
  direct_inner.event(event, Context(), *cache);
  EXPECT_EQ(inner_layer->events->load(), 2u);
  EXPECT_TRUE(outer.enabled(metadata, *cache));
  outer.event(event, Context(), *cache);
  EXPECT_EQ(inner_layer->events->load(), 3u);
  EXPECT_EQ(calls->load(), 2u);
  EXPECT_EQ(tail->load(), 2u);
}

TEST(SubscriberTest, ConcurrentConfigSwitchesUseCoherentMasks) {
  constexpr size_t layers     = 65;
  constexpr size_t readers    = 4;
  constexpr size_t iterations = 200;
  const auto       disabled   = allowed_mask(layers, {});
  const auto       enabled    = allowed_mask(layers, {0, 63, 64});
  auto             state      = std::make_shared<ProbeState>(layers, disabled);
  Subscriber       subscriber = build_indexed(state, layers);
  const Metadata   info(Level::Info, "concurrent");
  const Event      event(info, "message", Fields(), 0);

  std::atomic<bool> start{false};
  std::atomic<bool> published{false};
  ThreadJoiner      workers;
  for (size_t thread = 0; thread < readers; ++thread) {
    workers.start([&] {
      xpp::tracing::_::CallsiteCache cache;
      while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
      for (size_t iteration = 1; iteration < iterations; ++iteration)
        subscriber.event(event, Context(), cache);
      // All racing events can legitimately hit a disabled mask. Reserve
      // the last event to check that each cache observes the final version.
      while (!published.load(std::memory_order_acquire))
        std::this_thread::yield();
      EXPECT_TRUE(subscriber.enabled(info, cache));
      subscriber.event(event, Context(), cache);
    });
  }
  start.store(true, std::memory_order_release);

  for (size_t iteration = 0; iteration < iterations; ++iteration) {
    state->set_allowed(layers, iteration % 2 ? enabled : disabled);
    if (iteration % 3 == 0) subscriber.reload();
    if (iteration % 4 == 1) subscriber.set_level(iteration % 8 == 1 ? Level::Warn : Level::Info);
  }
  state->set_allowed(layers, enabled);
  subscriber.set_level(Level::Info);
  published.store(true, std::memory_order_release);
  workers.join();
  for (size_t index = 0; index < layers; ++index) {
    if (enabled[index]) {
      EXPECT_GE(state->count(index), readers) << index;
      EXPECT_LE(state->count(index), readers * iterations) << index;
    } else {
      EXPECT_EQ(state->count(index), 0u) << index;
    }
  }
}

struct OwnedCapture {
  std::mutex                                      mutex;
  std::vector<xpp::Arc<xpp::tracing::OwnedEvent>> events;
};

struct OwnedLayer {
  explicit OwnedLayer(std::shared_ptr<OwnedCapture> capture) : capture(std::move(capture)) {}
  void on_owned_event(const xpp::Arc<xpp::tracing::OwnedEvent> &event) {
    std::lock_guard<std::mutex> lock(capture->mutex);
    capture->events.push_back(event);
  }

  std::shared_ptr<OwnedCapture> capture;
};

TEST(SubscriberTest, OwnedSnapshotIsSharedAndStableAcrossLayers) {
  auto capture = std::make_shared<OwnedCapture>();
  auto built =
    xpp::tracing::registry().emplace<OwnedLayer>(capture).emplace<OwnedLayer>(capture).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber     subscriber = std::move(built).unwrap();
  char           text[]     = "mutable-source";
  char           target[]   = "mutable-target";
  char           key[]      = "mutable-key";
  char           value[]    = "mutable-value";
  const Field    field[]    = {{Text(key), Text(value)}};
  const Metadata metadata(Level::Warn, Text(target));
  const Event    event(metadata, Text(text), Fields(field, 1), 123);
  subscriber.event(event, Context(11, 12, 13));
  text[0]   = 'X';
  target[0] = 'X';
  key[0]    = 'X';
  value[0]  = 'X';
  ASSERT_EQ(capture->events.size(), 2u);
  EXPECT_EQ(capture->events[0].get(), capture->events[1].get());
  const xpp::tracing::OwnedEvent &owned = *capture->events[0];
  EXPECT_EQ(owned.event().message(), Text("mutable-source"));
  EXPECT_EQ(owned.event().metadata().target, Text("mutable-target"));
  ASSERT_NE(owned.event().find(Text("mutable-key")), nullptr);
  EXPECT_EQ(owned.event().find(Text("mutable-key"))->as_string(), Text("mutable-value"));
  EXPECT_EQ(owned.context().trace_id, 11u);
  EXPECT_EQ(owned.context().span_id, 12u);
  EXPECT_EQ(owned.context().parent_id, 13u);
}

enum class BarrierMode {
  Success,
  Failure,
  Async
};

struct ResolverQueue {
  std::mutex                                mutex;
  std::vector<std::shared_ptr<BarResolver>> resolvers;
};

struct BarrierLayer {
  BarrierLayer(std::shared_ptr<BarrierMode>           mode,
               std::shared_ptr<std::atomic<uint64_t>> flush_count,
               std::shared_ptr<std::atomic<uint64_t>> close_count,
               std::shared_ptr<ResolverQueue>         queue = nullptr)
      : mode(std::move(mode)), flush_count(std::move(flush_count)),
        close_count(std::move(close_count)), queue(std::move(queue)) {}

  void on_event(const Event &, const Context &) noexcept {}

  Promise<Result<void>> flush() {
    flush_count->fetch_add(1, std::memory_order_release);
    if (*mode == BarrierMode::Async) {
      auto pair = xpp::async<Result<void>>();
      if (queue) {
        auto resolver = std::make_shared<BarResolver>(std::move(pair.second));
        std::lock_guard<std::mutex> lock(queue->mutex);
        queue->resolvers.push_back(resolver);
      }
      return std::move(pair.first);
    }
    return *mode == BarrierMode::Failure
             ? xpp::resolve(Result<void>(xpp::err, Error(ErrorKind::Other)))
             : xpp::resolve(Result<void>(xpp::ok));
  }

  Promise<Result<void>> close() {
    close_count->fetch_add(1, std::memory_order_release);
    return flush();
  }

  std::shared_ptr<BarrierMode>           mode;
  std::shared_ptr<std::atomic<uint64_t>> flush_count;
  std::shared_ptr<std::atomic<uint64_t>> close_count;
  std::shared_ptr<ResolverQueue>         queue;
};

struct BarrierFixture {
  std::shared_ptr<BarrierMode>           mode = std::make_shared<BarrierMode>(BarrierMode::Success);
  std::shared_ptr<std::atomic<uint64_t>> flushes = std::make_shared<std::atomic<uint64_t>>(0);
  std::shared_ptr<std::atomic<uint64_t>> closes  = std::make_shared<std::atomic<uint64_t>>(0);
};

TEST(SubscriberTest, FlushAndCloseSubmitLayersEagerlyWithoutPolling) {
  BarrierFixture fixture;
  auto           built = xpp::tracing::registry()
                 .emplace<BarrierLayer>(fixture.mode, fixture.flushes, fixture.closes)
                 .emplace<BarrierLayer>(fixture.mode, fixture.flushes, fixture.closes)
                 .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber subscriber = std::move(built).unwrap();
  auto       flushed    = subscriber.flush();
  EXPECT_EQ(fixture.flushes->load(), 2u);
  auto flush_done = await_bounded(std::move(flushed));
  ASSERT_TRUE(flush_done.is_some());
  ASSERT_TRUE(flush_done.unwrap().is_ok());
  auto closed = subscriber.close();
  EXPECT_EQ(fixture.closes->load(), 2u);
  auto close_done = await_bounded(std::move(closed));
  ASSERT_TRUE(close_done.is_some());
  ASSERT_TRUE(close_done.unwrap().is_ok());
}

TEST(SubscriberTest, FailingLayerDoesNotStopOtherBarriers) {
  BarrierFixture fixture;
  fixture.mode = std::make_shared<BarrierMode>(BarrierMode::Failure);
  auto built   = xpp::tracing::registry()
                 .emplace<BarrierLayer>(fixture.mode, fixture.flushes, fixture.closes)
                 .emplace<BarrierLayer>(fixture.mode, fixture.flushes, fixture.closes)
                 .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber subscriber = std::move(built).unwrap();
  auto       flush_done = await_bounded(subscriber.flush());
  ASSERT_TRUE(flush_done.is_some());
  ASSERT_TRUE(flush_done.unwrap().is_err());
  EXPECT_EQ(fixture.flushes->load(), 2u);
  auto close_done = await_bounded(subscriber.close());
  ASSERT_TRUE(close_done.is_some());
  ASSERT_TRUE(close_done.unwrap().is_err());
  EXPECT_EQ(fixture.closes->load(), 2u);
}

TEST(SubscriberTest, DroppingOneWaitDoesNotCancelAnother) {
  BarrierFixture fixture;
  BarrierMode    async_mode = BarrierMode::Async;
  auto           queue      = std::make_shared<ResolverQueue>();
  auto           built      = xpp::tracing::registry()
                 .emplace<BarrierLayer>(std::make_shared<BarrierMode>(async_mode), fixture.flushes,
                                        fixture.closes, queue)
                 .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber                                subscriber = std::move(built).unwrap();
  Promise<Result<void>>                     first      = subscriber.flush();
  Promise<Result<void>>                     second     = subscriber.flush();
  std::vector<std::shared_ptr<BarResolver>> resolvers;
  {
    std::lock_guard<std::mutex> lock(queue->mutex);
    resolvers = queue->resolvers;
  }
  ASSERT_EQ(resolvers.size(), 2u);
  EXPECT_TRUE(resolvers[0]->is_pending());
  EXPECT_TRUE(resolvers[1]->is_pending());
  second.discard();
  EXPECT_TRUE(resolvers[0]->is_pending());
  resolvers[0]->resolve(Result<void>(xpp::ok));
  auto first_done = await_bounded(std::move(first));
  ASSERT_TRUE(first_done.is_some());
  EXPECT_TRUE(first_done.unwrap().is_ok());
}

TEST(SubscriberTest, AsyncCloseSharesSingleBarrierAcrossConcurrentWaiters) {
  BarrierMode async_mode = BarrierMode::Async;
  auto        queue      = std::make_shared<ResolverQueue>();
  auto        flushes    = std::make_shared<std::atomic<uint64_t>>(0);
  auto        closes     = std::make_shared<std::atomic<uint64_t>>(0);
  auto        built =
    xpp::tracing::registry()
      .emplace<BarrierLayer>(std::make_shared<BarrierMode>(async_mode), flushes, closes, queue)
      .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber            subscriber = std::move(built).unwrap();
  Promise<Result<void>> closing    = subscriber.close();
  EXPECT_EQ(closes->load(), 1u);
  Promise<Result<void>> again = subscriber.close();
  EXPECT_EQ(closes->load(), 1u);
  std::shared_ptr<BarResolver> resolver;
  {
    std::lock_guard<std::mutex> lock(queue->mutex);
    ASSERT_EQ(queue->resolvers.size(), 1u);
    resolver = queue->resolvers[0];
  }
  EXPECT_TRUE(resolver->is_pending());
  resolver->resolve(Result<void>(xpp::ok));
  auto first_done = await_bounded(std::move(closing));
  ASSERT_TRUE(first_done.is_some());
  ASSERT_TRUE(first_done.unwrap().is_ok());
  auto second_done = await_bounded(std::move(again));
  ASSERT_TRUE(second_done.is_some());
  ASSERT_TRUE(second_done.unwrap().is_ok());
  EXPECT_EQ(closes->load(), 1u);
}

struct ActiveEventCloseLayer {
  struct Gate {
    std::mutex              mutex;
    std::condition_variable released_changed;
    bool                    entered  = false;
    bool                    released = false;
    size_t                  commits  = 0;
  };

  explicit ActiveEventCloseLayer(std::shared_ptr<Gate> state) : gate(std::move(state)) {}

  void on_event(const Event &, const Context &) noexcept {
    std::unique_lock<std::mutex> lock(gate->mutex);
    gate->entered = true;
    gate->released_changed.notify_all();
    gate->released_changed.wait(lock, [this] { return gate->released; });
  }

  Promise<Result<void>> close() {
    {
      std::lock_guard<std::mutex> lock(gate->mutex);
      ++gate->commits;
    }
    return xpp::resolve(Result<void>(xpp::ok));
  }

  std::shared_ptr<Gate> gate;
};

TEST(SubscriberTest, CloseDuringActiveEventReturnsThenCommitsOnce) {
  auto gate  = std::make_shared<ActiveEventCloseLayer::Gate>();
  auto built = xpp::tracing::registry().emplace<ActiveEventCloseLayer>(gate).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber subscriber = std::move(built).unwrap();

  struct CloseSlot {
    std::mutex                             mutex;
    std::condition_variable                changed;
    bool                                   called = false;
    std::unique_ptr<Promise<Result<void>>> promise;
  };
  auto slot = std::make_shared<CloseSlot>();
  struct ReleaseGuard {
    std::shared_ptr<ActiveEventCloseLayer::Gate> gate;
    ~ReleaseGuard() {
      release();
    }
    void release() {
      {
        std::lock_guard<std::mutex> lock(gate->mutex);
        gate->released = true;
      }
      gate->released_changed.notify_all();
    }
  };

  ThreadJoiner joiner;
  joiner.start([&] {
    const Metadata metadata(Level::Info, "active");
    subscriber.event(Event(metadata, "blocking", Fields(), 0));
  });
  ReleaseGuard releaser;
  releaser.gate = gate;

  {
    std::unique_lock<std::mutex> lock(gate->mutex);
    ASSERT_TRUE(gate->released_changed.wait_for(lock, std::chrono::milliseconds(500),
                                                [&] { return gate->entered; }));
  }
  joiner.start([&] {
    Promise<Result<void>>       promise = subscriber.close();
    std::lock_guard<std::mutex> lock(slot->mutex);
    slot->promise.reset(new Promise<Result<void>>(std::move(promise)));
    slot->called = true;
    slot->changed.notify_all();
  });
  {
    std::unique_lock<std::mutex> lock(slot->mutex);
    ASSERT_TRUE(
      slot->changed.wait_for(lock, std::chrono::milliseconds(500), [&] { return slot->called; }));
  }
  {
    std::lock_guard<std::mutex> lock(gate->mutex);
    EXPECT_EQ(gate->commits, 0u);
  }
  releaser.release();
  joiner.join();

  Promise<Result<void>> closing;
  {
    std::lock_guard<std::mutex> lock(slot->mutex);
    ASSERT_TRUE(slot->promise != nullptr);
    closing = std::move(*slot->promise);
  }
  auto close_done = await_bounded(std::move(closing));
  ASSERT_TRUE(close_done.is_some());
  ASSERT_TRUE(close_done.unwrap().is_ok());
  {
    std::lock_guard<std::mutex> lock(gate->mutex);
    EXPECT_EQ(gate->commits, 1u);
  }
  auto again_done = await_bounded(subscriber.close());
  ASSERT_TRUE(again_done.is_some());
  ASSERT_TRUE(again_done.unwrap().is_ok());
  {
    std::lock_guard<std::mutex> lock(gate->mutex);
    EXPECT_EQ(gate->commits, 1u);
  }
}

TEST(SubscriberTest, CloseStopsAdmissionAndIsIdempotent) {
  auto           state      = std::make_shared<ProbeState>(1, allowed_mask(1, {0}));
  Subscriber     subscriber = build_indexed(state, 1);
  const Metadata info(Level::Info, "admission");
  const Event    event(info, "before", Fields(), 0);
  subscriber.event(event, Context());
  EXPECT_EQ(state->count(0), 1u);
  auto first      = subscriber.close();
  auto second     = subscriber.close();
  auto first_done = await_bounded(std::move(first));
  ASSERT_TRUE(first_done.is_some());
  ASSERT_TRUE(first_done.unwrap().is_ok());
  auto second_done = await_bounded(std::move(second));
  ASSERT_TRUE(second_done.is_some());
  ASSERT_TRUE(second_done.unwrap().is_ok());
  subscriber.event(event, Context());
  EXPECT_EQ(state->count(0), 1u);
  subscriber.reload();
  EXPECT_FALSE(subscriber.enabled(info));
}

TEST(SubscriberTest, SpanLifecycleRoutingInBothModes) {
  struct SpanLayer {
    struct Counts {
      std::atomic<uint64_t> started{0}, recorded{0}, entered{0}, exited{0}, closed{0};
    };
    std::shared_ptr<Counts> counts = std::make_shared<Counts>();
    void                    on_new_span(const xpp::tracing::SpanData &) {
      counts->started.fetch_add(1);
    }
    void on_record(SpanId, Fields) {
      counts->recorded.fetch_add(1);
    }
    void on_enter(SpanId) {
      counts->entered.fetch_add(1);
    }
    void on_exit(SpanId) {
      counts->exited.fetch_add(1);
    }
    void on_close(SpanId) {
      counts->closed.fetch_add(1);
    }
  };
  SpanLayer layer;
  auto      built = xpp::tracing::registry().with(layer).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber subscriber = std::move(built).unwrap();
  auto       route      = subscriber.new_span(SpanData(Context(1, 2, 0), "root", Fields(), 10),
                                              Metadata(Level::Info, "span"));
  (void)route;
  route.record(2, Fields());
  route.enter(2);
  route.exit(2);
  route.close(2);
  EXPECT_EQ(layer.counts->started.load(), 1u);
  EXPECT_EQ(layer.counts->recorded.load(), 1u);
  EXPECT_EQ(layer.counts->entered.load(), 1u);
  EXPECT_EQ(layer.counts->exited.load(), 1u);
  EXPECT_EQ(layer.counts->closed.load(), 1u);
  EXPECT_EQ(subscriber.native_sample_rate(), 0.0);
  EXPECT_EQ(subscriber.native_context().sink, nullptr);
}

TEST(SubscriberTest, SamplingBoundariesAndPerLayerRates) {
  struct SampleLayer {
    std::shared_ptr<std::atomic<uint64_t>> seen;
    double                                 rate;
    SampleLayer(std::shared_ptr<std::atomic<uint64_t>> count, double value)
        : seen(std::move(count)), rate(value) {}
    double sample_rate() const noexcept {
      return rate;
    }
    void on_event(const Event &, const Context &) noexcept {
      seen->fetch_add(1, std::memory_order_release);
    }
  };
  auto one_count  = std::make_shared<std::atomic<uint64_t>>(0);
  auto zero_count = std::make_shared<std::atomic<uint64_t>>(0);
  auto built      = xpp::tracing::registry()
                 .emplace<SampleLayer>(one_count, 1.0)
                 .emplace<SampleLayer>(zero_count, 0.0)
                 .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber     subscriber = std::move(built).unwrap();
  const Metadata metadata(Level::Info, "sampling");
  const Event    event(metadata, "traced", Fields(), 0);
  const Context  traced(1234567, 0, 0);
  for (uint64_t id = 1; id <= 500; ++id)
    subscriber.event(event, Context(id, 0, 0));
  EXPECT_EQ(one_count->load(), 500u);
  EXPECT_EQ(zero_count->load(), 0u);
#if X_TRACING
  EXPECT_TRUE(xTraceSample(1234567, 1.0));
  EXPECT_FALSE(xTraceSample(1234567, 0.0));
  subscriber.event(event, traced);
  EXPECT_EQ(one_count->load(), 501u);
  EXPECT_EQ(zero_count->load(), 0u);
#endif
}

TEST(SubscriberTest, RegistryRateDoesNotFilterOrdinaryEvents) {
  struct CountingLayer {
    explicit CountingLayer(std::shared_ptr<std::atomic<uint64_t>> count) : seen(std::move(count)) {}
    void on_event(const Event &, const Context &) noexcept {
      seen->fetch_add(1, std::memory_order_release);
    }
    std::shared_ptr<std::atomic<uint64_t>> seen;
  };
  auto count = std::make_shared<std::atomic<uint64_t>>(0);
  auto built = xpp::tracing::registry().emplace<CountingLayer>(count).sample(0.5).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber subscriber = std::move(built).unwrap();
  EXPECT_EQ(subscriber.sample_rate(), 0.5);
  const Metadata metadata(Level::Info, "ratio");
  const Event    event(metadata, "many", Fields(), 0);
  for (uint64_t id = 1; id <= 1000; ++id)
    subscriber.event(event, Context(id, 0, 0));
  EXPECT_EQ(count->load(), 1000u);
  subscriber.event(event, Context(0, 0, 0));
  EXPECT_EQ(count->load(), 1001u);
}

TEST(SubscriberTest, LayerSampleRateIsIndependentOfRegistryRate) {
  struct SampledLayer {
    SampledLayer(std::shared_ptr<std::atomic<uint64_t>> count, bool value)
        : seen(std::move(count)), accept(value) {}
    double sample_rate() const noexcept {
      return accept ? 1.0 : 0.0;
    }
    void on_event(const Event &, const Context &) noexcept {
      seen->fetch_add(1, std::memory_order_release);
    }
    std::shared_ptr<std::atomic<uint64_t>> seen;
    bool                                   accept;
  };
  auto keep_count = std::make_shared<std::atomic<uint64_t>>(0);
  auto drop_count = std::make_shared<std::atomic<uint64_t>>(0);
  auto built      = xpp::tracing::registry()
                 .emplace<SampledLayer>(keep_count, true)
                 .emplace<SampledLayer>(drop_count, false)
                 .sample(0.0)
                 .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber  subscriber = std::move(built).unwrap();
  const Event event(Metadata(Level::Info, "rates"), "both", Fields(), 0);
  for (uint64_t id = 1; id <= 100; ++id)
    subscriber.event(event, Context(id, 0, 0));
  EXPECT_EQ(keep_count->load(), 100u);
  EXPECT_EQ(drop_count->load(), 0u);
}

TEST(SubscriberTest, SamplingDoesNotAffectUntracedOrErrorLogs) {
  struct CountingLayer {
    explicit CountingLayer(std::shared_ptr<std::atomic<uint64_t>> count) : seen(std::move(count)) {}
    void on_event(const Event &, const Context &) noexcept {
      seen->fetch_add(1, std::memory_order_release);
    }
    std::shared_ptr<std::atomic<uint64_t>> seen;
  };
  auto count = std::make_shared<std::atomic<uint64_t>>(0);
  auto built = xpp::tracing::registry().emplace<CountingLayer>(count).sample(0.0).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber  subscriber = std::move(built).unwrap();
  const Event error_event(Metadata(Level::Error, "err"), "must log", Fields(), 0);
  const Event info_event(Metadata(Level::Info, "info"), "must log", Fields(), 0);
  subscriber.event(error_event);
  subscriber.event(info_event);
  EXPECT_EQ(count->load(), 2u);
  (void)subscriber;
}

#if X_TRACING
TEST(SubscriberTest, NativeEventsSubmitBeforeFlushAndReachRuntimeLayer) {
  struct NativeLayer {
    struct State {
      std::mutex              mutex;
      std::vector<xTraceKind> kinds;
    };
    explicit NativeLayer(std::shared_ptr<State> state) : seen(std::move(state)) {}
    void on_runtime(const xTraceRecord &record) noexcept {
      std::lock_guard<std::mutex> lock(seen->mutex);
      seen->kinds.push_back(record.kind);
    }
    std::shared_ptr<State> seen;
  };
  auto state = std::make_shared<NativeLayer::State>();
  auto built = xpp::tracing::registry().emplace<NativeLayer>(state).runtime_buffer(1, 64).build();
  ASSERT_TRUE(built.is_ok());
  Subscriber          subscriber = std::move(built).unwrap();
  const xTraceContext context    = subscriber.native_context();
  ASSERT_NE(context.sink, nullptr);
  xTraceContext previous = xTraceSwap(context);
  X_TRACE(xTraceKind_TaskSubmit, 42, 7);
  X_TRACE(xTraceKind_HttpRequestBegin, 43, 8);
  xTraceSwap(previous);
  auto flushed = await_bounded(subscriber.flush());
  ASSERT_TRUE(flushed.is_some());
  ASSERT_TRUE(flushed.unwrap().is_ok());
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    EXPECT_EQ(state->kinds.size(), 2u);
    if (state->kinds.size() == 2u) {
      EXPECT_EQ(state->kinds[0], xTraceKind_TaskSubmit);
      EXPECT_EQ(state->kinds[1], xTraceKind_HttpRequestBegin);
    }
  }
  auto closed = await_bounded(subscriber.close());
  ASSERT_TRUE(closed.is_some());
  ASSERT_TRUE(closed.unwrap().is_ok());
}

TEST(SubscriberTest, NativeRateExtremesAndZeroDisableSink) {
  struct RuntimeLayer {
    struct State {
      std::mutex              mutex;
      std::vector<xTraceKind> kinds;
    };
    explicit RuntimeLayer(std::shared_ptr<State> state, double value)
        : seen(std::move(state)), rate(value) {}
    double sample_rate() const noexcept {
      return rate;
    }
    void on_runtime(const xTraceRecord &record) noexcept {
      std::lock_guard<std::mutex> lock(seen->mutex);
      seen->kinds.push_back(record.kind);
    }
    std::shared_ptr<State> seen;
    double                 rate;
  };
  for (double rate : {0.0, 1.0}) {
    auto state = std::make_shared<RuntimeLayer::State>();
    auto built =
      xpp::tracing::registry().emplace<RuntimeLayer>(state, rate).runtime_buffer(1, 64).build();
    ASSERT_TRUE(built.is_ok());
    Subscriber subscriber = std::move(built).unwrap();
    EXPECT_EQ(subscriber.native_sample_rate(), rate);
    const xTraceContext context = subscriber.native_context();
    if (rate == 0.0) {
      EXPECT_EQ(context.sink, nullptr);
    } else {
      ASSERT_NE(context.sink, nullptr);
      xTraceContext previous = xTraceSwap(context);
      X_TRACE(xTraceKind_WorkPublish, 9, 3);
      xTraceSwap(previous);
      auto flushed = await_bounded(subscriber.flush());
      ASSERT_TRUE(flushed.is_some());
      ASSERT_TRUE(flushed.unwrap().is_ok());
      std::lock_guard<std::mutex> lock(state->mutex);
      ASSERT_EQ(state->kinds.size(), 1u);
      EXPECT_EQ(state->kinds[0], xTraceKind_WorkPublish);
    }
    auto closed = await_bounded(subscriber.close());
    ASSERT_TRUE(closed.is_some());
    ASSERT_TRUE(closed.unwrap().is_ok());
  }
}

TEST(SubscriberTest, NativeSamplingUsesTraceThenTaskThenSubject) {
  const double rate = 0.5;
  struct Layer {
    struct State {
      std::mutex                mutex;
      std::vector<xTraceRecord> records;
    };
    explicit Layer(std::shared_ptr<State> state, double value)
        : seen(std::move(state)), rate(value) {}
    double sample_rate() const noexcept {
      return rate;
    }
    void on_runtime(const xTraceRecord &record) noexcept {
      std::lock_guard<std::mutex> lock(seen->mutex);
      seen->records.push_back(record);
    }
    std::shared_ptr<State> seen;
    double                 rate;
  };
  auto state = std::make_shared<Layer::State>();
  auto built = xpp::tracing::registry()
                 .emplace<Layer>(state, rate)
                 .sample(1.0)
                 .runtime_buffer(1, 2048)
                 .build();
  ASSERT_TRUE(built.is_ok());
  Subscriber          subscriber = std::move(built).unwrap();
  const xTraceContext base       = subscriber.native_context();
  ASSERT_NE(base.sink, nullptr);
  xTraceContext previous = xTraceSwap(base);
  for (uint64_t id = 1; id <= 300; ++id) {
    xTraceContext context = base;
    context.trace_id      = id;
    context.task_id       = id * 101u;
    context.span_id       = 0;
    X_TRACE_AT(context, xTraceKind_TaskSubmit, id * 1009u, 0);
  }
  for (uint64_t id = 301; id <= 600; ++id) {
    xTraceContext context = base;
    context.trace_id      = 0;
    context.task_id       = id * 101u;
    context.span_id       = 0;
    X_TRACE_AT(context, xTraceKind_TaskEnqueue, id * 1009u, 0);
  }
  for (uint64_t id = 601; id <= 900; ++id) {
    xTraceContext context = base;
    context.trace_id      = 0;
    context.task_id       = 0;
    context.span_id       = 0;
    X_TRACE_AT(context, xTraceKind_TaskSubmit, id * 1009u, 0);
  }
  xTraceSwap(previous);
  auto flushed = await_bounded(subscriber.flush());
  ASSERT_TRUE(flushed.is_some());
  ASSERT_TRUE(flushed.unwrap().is_ok());
  uint64_t expected_trace   = 0;
  uint64_t expected_task    = 0;
  uint64_t expected_subject = 0;
  for (uint64_t id = 1; id <= 300; ++id)
    if (xTraceSample(id, rate)) ++expected_trace;
  for (uint64_t id = 301; id <= 600; ++id)
    if (xTraceSample(id * 101u, rate)) ++expected_task;
  for (uint64_t id = 601; id <= 900; ++id)
    if (xTraceSample(id * 1009u, rate)) ++expected_subject;
  {
    std::lock_guard<std::mutex> lock(state->mutex);
    uint64_t                    trace = 0, task = 0, subject = 0;
    for (const xTraceRecord &record : state->records) {
      if (record.trace_id != 0)
        ++trace;
      else if (record.task_id != 0)
        ++task;
      else if (record.subject != 0)
        ++subject;
    }
    EXPECT_EQ(trace, expected_trace);
    EXPECT_EQ(task, expected_task);
    EXPECT_EQ(subject, expected_subject);
  }
  EXPECT_GT(expected_trace, 0u);
  EXPECT_LT(expected_trace, 300u);
  EXPECT_GT(expected_task, 0u);
  EXPECT_LT(expected_task, 300u);
  EXPECT_GT(expected_subject, 0u);
  EXPECT_LT(expected_subject, 300u);
  auto closed = await_bounded(subscriber.close());
  ASSERT_TRUE(closed.is_some());
  ASSERT_TRUE(closed.unwrap().is_ok());
}
#endif

} // namespace
