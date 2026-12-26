/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/layer.h>
#include <xpp/vec.h>

#include <x/base/trace.h>

namespace {

using xpp::Arc;
using xpp::Option;
using xpp::Promise;
using xpp::PromiseResolver;
using xpp::Vec;
using xpp::io::Error;
using xpp::io::ErrorKind;
using xpp::io::Result;
using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Field;
using xpp::tracing::Fields;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::OwnedEvent;
using xpp::tracing::SpanData;
using xpp::tracing::SpanId;
using xpp::tracing::Stats;
using xpp::tracing::Text;
using xpp::tracing::_::Layer;

struct alignas(128) ImmovableLayer {
  static std::atomic<int> constructed;
  static std::atomic<int> destroyed;

  explicit ImmovableLayer(int tag_) : tag(tag_) {
    constructed.fetch_add(1, std::memory_order_relaxed);
  }
  ImmovableLayer(const ImmovableLayer &)            = delete;
  ImmovableLayer &operator=(const ImmovableLayer &) = delete;
  ~ImmovableLayer() {
    destroyed.fetch_add(1, std::memory_order_relaxed);
  }

  void on_event(const Event &, const Context &) noexcept {}

  int tag;
};

std::atomic<int> ImmovableLayer::constructed{0};
std::atomic<int> ImmovableLayer::destroyed{0};

struct ThrowingCtorLayer {
  ThrowingCtorLayer() {
    throw 7;
  }
  void on_new_span(const SpanData &) noexcept {}
};

struct BaseLayer {
  explicit BaseLayer(int *destroyed_) : destroyed(destroyed_) {}
  virtual ~BaseLayer() {
    ++*destroyed;
  }
  void on_new_span(const SpanData &) noexcept {}

  int *destroyed;
};

struct DerivedLayer : BaseLayer {
  DerivedLayer(int *base_destroyed, int *derived_destroyed)
      : BaseLayer(base_destroyed), derived_destroyed_(derived_destroyed) {}
  ~DerivedLayer() override {
    ++*derived_destroyed_;
  }

  int *derived_destroyed_;
};

struct EventCapture {
  std::mutex                   mutex;
  std::vector<Arc<OwnedEvent>> events;
  std::vector<Arc<OwnedEvent>> owned;
  int                          event_count = 0;
};

struct FilterEventLayer {
  explicit FilterEventLayer(EventCapture *capture_) : capture(capture_) {}

  bool enabled(const Metadata &) {
    ++enabled_calls;
    return filter_enabled;
  }
  bool accepts(const Event &, const Context &) {
    ++accepts_calls;
    return accept_enabled;
  }
  void on_event(const Event &, const Context &) {
    std::lock_guard<std::mutex> lock(capture->mutex);
    ++capture->event_count;
  }

  EventCapture *capture;
  bool          filter_enabled = true;
  bool          accept_enabled = true;
  int           enabled_calls  = 0;
  int           accepts_calls  = 0;
};

struct OwnedCapture {
  std::mutex                             mutex;
  std::vector<Arc<xpp::Arc<OwnedEvent>>> unused;
  std::vector<Arc<OwnedEvent>>           events;
};

struct OwnedRefLayer {
  explicit OwnedRefLayer(OwnedCapture *capture_) : capture(capture_) {}

  bool accepts(const Event &, const Context &) {
    return accept;
  }
  void on_owned_event(const Arc<OwnedEvent> &event) {
    std::lock_guard<std::mutex> lock(capture->mutex);
    capture->events.push_back(event);
  }

  OwnedCapture *capture;
  bool          accept = true;
};

struct OwnedValueLayer {
  explicit OwnedValueLayer(OwnedCapture *capture_) : capture(capture_) {}

  void on_owned_event(Arc<OwnedEvent> event) const noexcept {
    std::lock_guard<std::mutex> lock(capture->mutex);
    capture->events.push_back(std::move(event));
  }

  OwnedCapture *capture;
};

struct HybridEventLayer {
  explicit HybridEventLayer(OwnedCapture *capture_) : capture(capture_) {}

  void on_event(const Event &, const Context &) noexcept {
    ++event_calls;
  }
  void on_owned_event(const Arc<OwnedEvent> &event) {
    std::lock_guard<std::mutex> lock(capture->mutex);
    capture->events.push_back(event);
  }

  OwnedCapture *capture;
  int           event_calls = 0;
};

struct SpanOnlyLayer {
  void on_new_span(const SpanData &) const noexcept {
    ++calls;
  }
  mutable int calls = 0;
};

struct SignatureLayer {
  bool enabled(const Metadata &) const noexcept {
    return true;
  }
  bool accepts(const Event &, const Context &) noexcept {
    return true;
  }
  void on_event(Event, Context) const noexcept {
    ++event_calls;
  }
  void on_new_span(SpanData) const noexcept {
    ++span_calls;
  }
  void on_record(SpanId id, Fields fields) const noexcept {
    ++record_calls;
    last_id = id;
    (void)fields;
  }
  void on_enter(const SpanId &id) noexcept {
    ++enter_calls;
    last_id = id;
  }
  void on_exit(const SpanId &id) const noexcept {
    ++exit_calls;
    last_id = id;
  }
  void on_close(SpanId id) noexcept {
    ++close_calls;
    last_id = id;
  }
  void on_runtime(const xTraceRecord &record) const noexcept {
    ++runtime_calls;
    runtime_subject = record.subject;
  }

  mutable int      event_calls     = 0;
  mutable int      span_calls      = 0;
  mutable int      record_calls    = 0;
  mutable int      enter_calls     = 0;
  mutable int      exit_calls      = 0;
  mutable int      close_calls     = 0;
  mutable int      runtime_calls   = 0;
  mutable SpanId   last_id         = 0;
  mutable uint64_t runtime_subject = 0;
};

struct RuntimeOnlyLayer {
  void on_runtime(const xTraceRecord &) noexcept {
    ++calls;
  }
  int calls = 0;
};

struct WrongSignaturesLayer {
  int enabled(const Metadata &) {
    ++enabled_calls;
    return 0;
  }
  int accepts(const Event &, const Context &) {
    ++accepts_calls;
    return 0;
  }
  int on_event(const Event &, const Context &) {
    ++event_calls;
    return 0;
  }
  void on_new_span(const SpanData &) noexcept {
    ++span_calls;
  }

  int enabled_calls = 0;
  int accepts_calls = 0;
  int event_calls   = 0;
  int span_calls    = 0;
};

struct WrongAcceptsLayer {
  int accepts(const Event &, const Context &) {
    ++accepts_calls;
    return 0;
  }
  void on_event(const Event &, const Context &) noexcept {
    ++event_calls;
  }

  int accepts_calls = 0;
  int event_calls   = 0;
};

struct WrongEnabledLayer {
  int enabled(const Metadata &) {
    ++enabled_calls;
    return 0;
  }
  void on_event(const Event &, const Context &) noexcept {
    ++event_calls;
  }

  int enabled_calls = 0;
  int event_calls   = 0;
};

struct WrongAuxiliaryLayer {
  int open() {
    ++open_calls;
    return 0;
  }
  int sample_rate() {
    ++sample_calls;
    return 0;
  }
  int stats() {
    ++stats_calls;
    return 0;
  }
  int flush() {
    ++flush_calls;
    return 0;
  }
  int close() {
    ++close_calls;
    return 0;
  }
  void on_new_span(const SpanData &) noexcept {}

  int open_calls   = 0;
  int sample_calls = 0;
  int stats_calls  = 0;
  int flush_calls  = 0;
  int close_calls  = 0;
};

struct OnlyEnabledAndFlush {
  bool enabled(const Metadata &) noexcept {
    return true;
  }
  Promise<Result<void>> flush() {
    return xpp::resolve(Result<void>(xpp::ok));
  }
};

static_assert(!xpp::tracing::_::has_consumer<OnlyEnabledAndFlush>(),
              "only enabled/flush must not be a consumer");
static_assert(!std::is_copy_constructible<Layer>::value, "Layer must not be copyable");
static_assert(!std::is_copy_assignable<Layer>::value, "Layer must not be copy-assignable");
static_assert(std::is_nothrow_move_constructible<Layer>::value,
              "Layer must be nothrow move-constructible");
static_assert(std::is_nothrow_move_assignable<Layer>::value,
              "Layer must be nothrow move-assignable");

struct ThrowingEnabledLayer {
  bool enabled(const Metadata &) {
    throw 1;
  }
  void on_event(const Event &, const Context &) noexcept {
    ++event_calls;
  }
  int event_calls = 0;
};

struct ThrowingAcceptsLayer {
  explicit ThrowingAcceptsLayer(bool *throw_accepts_) : throw_accepts(throw_accepts_) {}
  bool accepts(const Event &, const Context &) {
    ++accepts_calls;
    if (*throw_accepts) throw 2;
    return true;
  }
  void on_event(const Event &, const Context &) noexcept {
    ++event_calls;
  }

  bool *throw_accepts;
  int   accepts_calls = 0;
  int   event_calls   = 0;
};

struct ThrowingEventLayer {
  explicit ThrowingEventLayer(bool *fail_) : fail(fail_) {}
  bool accepts(const Event &, const Context &) noexcept {
    return true;
  }
  void on_event(const Event &, const Context &) {
    ++event_calls;
    if (*fail) throw 3;
  }

  bool *fail;
  int   event_calls = 0;
};

struct ThrowingLifecycleLayer {
  void on_event(const Event &, const Context &) {
    throw 1;
  }
  void on_new_span(const SpanData &) {
    throw 2;
  }
  void on_record(SpanId, Fields) {
    throw 3;
  }
  void on_enter(SpanId) {
    throw 4;
  }
  void on_exit(SpanId) {
    throw 5;
  }
  void on_close(SpanId) {
    throw 6;
  }
  void on_runtime(const xTraceRecord &) {
    throw 7;
  }
};

struct ThrowingOwnedLayer {
  void on_owned_event(const Arc<OwnedEvent> &) {
    throw 71;
  }
};

struct ThrowingOpenLayer {
  Result<void> open() {
    throw 81;
  }
  void on_new_span(const SpanData &) noexcept {}
};

struct ThrowingSampleLayer {
  Result<void> open() {
    return Result<void>(xpp::ok);
  }
  double sample_rate() {
    throw 82;
  }
  void on_new_span(const SpanData &) noexcept {}
};

struct ThrowingStatsLayer {
  Stats stats() {
    throw 83;
  }
  void on_new_span(const SpanData &) noexcept {}
};

struct ThrowingBarrierLayer {
  void on_new_span(const SpanData &) noexcept {}
  void flush() {
    throw 84;
  }
  void close() {
    throw 85;
  }
};

struct TogglableStatsLayer {
  TogglableStatsLayer(bool *fail_event_, bool *fail_stats_)
      : fail_event(fail_event_), fail_stats(fail_stats_) {}
  void on_new_span(const SpanData &) noexcept {}
  void on_event(const Event &, const Context &) {
    if (*fail_event) throw 9;
  }
  Stats stats() {
    if (*fail_stats) throw 10;
    return value;
  }

  bool *fail_event;
  bool *fail_stats;
  Stats value;
};

struct SyncFlushLayer {
  void on_new_span(const SpanData &) noexcept {}
  void flush() {
    ++flush_calls;
  }
  int flush_calls = 0;
};

struct SyncCloseLayer {
  void on_new_span(const SpanData &) noexcept {}
  void close() {
    ++close_calls;
  }
  int close_calls = 0;
};

struct CloseAndFlushLayer {
  void                  on_new_span(const SpanData &) noexcept {}
  Promise<Result<void>> flush() {
    ++flush_calls;
    return xpp::resolve(Result<void>(xpp::ok));
  }
  Promise<Result<void>> close() {
    ++close_calls;
    return xpp::resolve(Result<void>(xpp::ok));
  }
  int flush_calls = 0;
  int close_calls = 0;
};

struct AsyncFlushLayer {
  explicit AsyncFlushLayer(PromiseResolver<Result<void>> *resolver_) : resolver(resolver_) {}
  void                  on_new_span(const SpanData &) noexcept {}
  Promise<Result<void>> flush() {
    ++flush_calls;
    auto pair = xpp::async<Result<void>>();
    *resolver = std::move(pair.second);
    return std::move(pair.first);
  }

  PromiseResolver<Result<void>> *resolver;
  int                            flush_calls = 0;
};

struct AsyncCloseLayer {
  explicit AsyncCloseLayer(PromiseResolver<Result<void>> *resolver_) : resolver(resolver_) {}
  void                  on_new_span(const SpanData &) noexcept {}
  Promise<Result<void>> close() {
    ++close_calls;
    auto pair = xpp::async<Result<void>>();
    *resolver = std::move(pair.second);
    return std::move(pair.first);
  }

  PromiseResolver<Result<void>> *resolver;
  int                            close_calls = 0;
};

struct ErrorBarrierLayer {
  void                  on_new_span(const SpanData &) noexcept {}
  Promise<Result<void>> close() {
    return xpp::resolve(Result<void>(xpp::err, Error(ErrorKind::PermissionDenied)));
  }
};

struct SampleLayer {
  void         on_new_span(const SpanData &) noexcept {}
  Result<void> open() {
    ++open_calls;
    if (open_throws) throw 11;
    if (open_error != ErrorKind::Other || fail_open)
      return Result<void>(xpp::err, Error(open_error));
    return Result<void>(xpp::ok);
  }
  double sample_rate() {
    ++sample_calls;
    if (sample_throws) throw 12;
    return rate;
  }

  double    rate          = 1.0;
  ErrorKind open_error    = ErrorKind::Other;
  bool      fail_open     = false;
  bool      open_throws   = false;
  bool      sample_throws = false;
  int       open_calls    = 0;
  int       sample_calls  = 0;
};

struct RecursiveEventLayer {
  explicit RecursiveEventLayer(Layer **self_, bool *throw_once_)
      : self(self_), throw_once(throw_once_) {}

  void on_event(const Event &event, const Context &context) {
    ++calls;
    if (calls == 1) {
      Option<Arc<OwnedEvent>> nested;
      (*self)->event(event, context, nested);
      if (*throw_once) throw 21;
    }
  }

  Layer **self;
  bool   *throw_once;
  int     calls = 0;
};

struct RecursiveEnabledLayer {
  explicit RecursiveEnabledLayer(Layer **self_, bool *throw_once_)
      : self(self_), throw_once(throw_once_) {}

  bool enabled(const Metadata &metadata) {
    ++calls;
    if (calls == 1) {
      const bool inner = (*self)->enabled(metadata);
      (void)inner;
      if (*throw_once) throw 22;
    }
    return true;
  }
  void on_event(const Event &, const Context &) noexcept {}

  Layer **self;
  bool   *throw_once;
  int     calls = 0;
};

struct RecursiveAcceptsLayer {
  explicit RecursiveAcceptsLayer(Layer **self_, bool *throw_once_)
      : self(self_), throw_once(throw_once_) {}

  bool accepts(const Event &event, const Context &context) {
    ++accept_calls;
    Option<Arc<OwnedEvent>> nested;
    (*self)->event(event, context, nested);
    if (*throw_once) throw 23;
    return true;
  }
  void on_event(const Event &, const Context &) noexcept {
    ++event_calls;
  }

  Layer **self;
  bool   *throw_once;
  int     accept_calls = 0;
  int     event_calls  = 0;
};

struct CycleLayer {
  CycleLayer(int id_, Layer **a_, Layer **b_, int *order_len_, int *order_)
      : id(id_), a(a_), b(b_), order_len(order_len_), order(order_) {}

  void on_event(const Event &event, const Context &context) {
    order[(*order_len)++] = id;
    Option<Arc<OwnedEvent>> nested;
    Layer                  *next = id == 1 ? *b : *a;
    next->event(event, context, nested);
  }

  int     id;
  Layer **a;
  Layer **b;
  int    *order_len;
  int    *order;
};

struct RecursiveFlushLayer {
  explicit RecursiveFlushLayer(Layer **self_) : self(self_) {}

  void                  on_new_span(const SpanData &) noexcept {}
  Promise<Result<void>> flush() {
    ++flush_calls;
    if (flush_calls == 1) {
      auto inner = (*self)->barrier(false);
      inner_ok   = inner.await().is_ok();
    }
    return xpp::resolve(Result<void>(xpp::ok));
  }

  Layer **self;
  int     flush_calls = 0;
  bool    inner_ok    = false;
};

struct RecursiveCloseLayer {
  explicit RecursiveCloseLayer(Layer **self_) : self(self_) {}

  void                  on_new_span(const SpanData &) noexcept {}
  Promise<Result<void>> flush() {
    ++flush_calls;
    return xpp::resolve(Result<void>(xpp::ok));
  }
  Promise<Result<void>> close() {
    ++close_calls;
    auto inner = (*self)->barrier(true);
    inner_ok   = inner.await().is_ok();
    return xpp::resolve(Result<void>(xpp::ok));
  }

  Layer **self;
  int     flush_calls = 0;
  int     close_calls = 0;
  bool    inner_ok    = false;
};

struct ThreadIsolationLayer {
  ThreadIsolationLayer(std::mutex *mutex_, std::condition_variable *cv_, int *calls_,
                       bool *entered_, bool *proceed_)
      : mutex(mutex_), cv(cv_), calls(calls_), entered(entered_), proceed(proceed_) {}
  void on_event(const Event &, const Context &) {
    std::unique_lock<std::mutex> lock(*mutex);
    const int                    current = ++*calls;
    if (current == 1) {
      *entered = true;
      cv->notify_all();
      cv->wait(lock, [this] { return *proceed; });
    }
  }

  std::mutex              *mutex;
  std::condition_variable *cv;
  int                     *calls;
  bool                    *entered;
  bool                    *proceed;
};

TEST(LayerTest, StableOverAlignedImmovableStorageAndMoves) {
  ImmovableLayer::constructed.store(0, std::memory_order_relaxed);
  ImmovableLayer::destroyed.store(0, std::memory_order_relaxed);

  {
    Layer original = Layer::make<ImmovableLayer>(1);
    void *address  = original.identity();
    ASSERT_NE(address, nullptr);
    EXPECT_EQ(reinterpret_cast<uintptr_t>(address) % alignof(ImmovableLayer), 0u);
    EXPECT_TRUE(original.events());
    EXPECT_FALSE(original.spans());
    EXPECT_FALSE(original.runtime());

    Layer moved(std::move(original));
    EXPECT_FALSE(static_cast<bool>(original));
    EXPECT_FALSE(original.events());
    EXPECT_EQ(original.identity(), nullptr);
    EXPECT_TRUE(static_cast<bool>(moved));
    EXPECT_EQ(moved.identity(), address);
    EXPECT_EQ(ImmovableLayer::constructed.load(), 1);
    EXPECT_EQ(ImmovableLayer::destroyed.load(), 0);

    Vec<Layer>          layers;
    std::vector<void *> addresses;
    addresses.push_back(address);
    layers.push(std::move(moved));
    for (int i = 1; i < 10; ++i) {
      Layer next = Layer::make<ImmovableLayer>(i);
      addresses.push_back(next.identity());
      layers.push(std::move(next));
    }
    ASSERT_EQ(layers.len(), 10u);
    for (size_t i = 0; i < layers.len(); ++i) {
      EXPECT_EQ(layers[i].identity(), addresses[i]);
      EXPECT_EQ(reinterpret_cast<uintptr_t>(addresses[i]) % alignof(ImmovableLayer), 0u);
    }
    EXPECT_EQ(ImmovableLayer::constructed.load(), 10);
    EXPECT_EQ(ImmovableLayer::destroyed.load(), 0);

    Layer assigned = Layer::make<ImmovableLayer>(100);
    EXPECT_EQ(ImmovableLayer::constructed.load(), 11);
    assigned = std::move(layers[0]);
    EXPECT_EQ(ImmovableLayer::destroyed.load(), 1);
    EXPECT_FALSE(static_cast<bool>(layers[0]));
    EXPECT_EQ(assigned.identity(), addresses[0]);

    assigned = Layer();
    EXPECT_EQ(ImmovableLayer::destroyed.load(), 2);
    EXPECT_FALSE(static_cast<bool>(assigned));
    layers.clear();
    EXPECT_EQ(ImmovableLayer::destroyed.load(), 11);
  }
  EXPECT_EQ(ImmovableLayer::destroyed.load(), 11);

  bool constructor_threw = false;
  try {
    Layer bad = Layer::make<ThrowingCtorLayer>();
    (void)bad;
  } catch (int value) {
    constructor_threw = value == 7;
  }
  EXPECT_TRUE(constructor_threw);

  int base_destroyed    = 0;
  int derived_destroyed = 0;
  {
    Layer layer = Layer::make<DerivedLayer>(&base_destroyed, &derived_destroyed);
    EXPECT_TRUE(layer.spans());
  }
  EXPECT_EQ(base_destroyed, 1);
  EXPECT_EQ(derived_destroyed, 1);
}

TEST(LayerTest, FilteringAndSharedOnDemandSnapshots) {
  EventCapture capture;
  Layer        filtered = Layer::make<FilterEventLayer>(&capture);
  EXPECT_TRUE(filtered.events());

  char           text[]   = "mutable-source";
  char           target[] = "mutable-target";
  char           key[]    = "mutable-key";
  char           value[]  = "mutable-value";
  const Metadata metadata(Level::Warn, Text(target));
  const Field    field[] = {{Text(key), Text(value)}};
  const Event    event(metadata, Text(text), Fields(field, 1), 123);
  const Context  context(11, 12, 13);

  OwnedCapture owned_capture;
  Layer        ref_layer   = Layer::make<OwnedRefLayer>(&owned_capture);
  Layer        value_layer = Layer::make<OwnedValueLayer>(&owned_capture);
  EXPECT_TRUE(ref_layer.events());
  EXPECT_TRUE(value_layer.events());

  Option<Arc<OwnedEvent>> shared;
  ASSERT_TRUE(shared.is_none());
  ref_layer.event(event, context, shared);
  ASSERT_TRUE(shared.is_some());
  value_layer.event(event, context, shared);
  ASSERT_EQ(owned_capture.events.size(), 2u);
  EXPECT_EQ(owned_capture.events[0].get(), owned_capture.events[1].get());

  text[0]                 = 'X';
  target[0]               = 'X';
  key[0]                  = 'X';
  value[0]                = 'X';
  const OwnedEvent &owned = *owned_capture.events[0];
  EXPECT_EQ(owned.event().message(), Text("mutable-source"));
  EXPECT_EQ(owned.event().metadata().target, Text("mutable-target"));
  ASSERT_NE(owned.event().find(Text("mutable-key")), nullptr);
  EXPECT_EQ(owned.event().find(Text("mutable-key"))->as_string(), Text("mutable-value"));
  EXPECT_EQ(owned.context().trace_id, 11u);
  EXPECT_EQ(owned.context().span_id, 12u);
  EXPECT_EQ(owned.context().parent_id, 13u);

  Layer rejecting = Layer::make<FilterEventLayer>(&capture);
  static_cast<FilterEventLayer *>(rejecting.identity())->accept_enabled = false;
  Option<Arc<OwnedEvent>> rejected_shared;
  rejecting.event(event, context, rejected_shared);
  EXPECT_TRUE(rejected_shared.is_none());
  EXPECT_EQ(capture.event_count, 0);

  Layer disabled = Layer::make<FilterEventLayer>(&capture);
  static_cast<FilterEventLayer *>(disabled.identity())->filter_enabled = false;
  EXPECT_FALSE(disabled.enabled(metadata));

  Layer                   uninterested = Layer::make<SpanOnlyLayer>();
  Option<Arc<OwnedEvent>> untouched;
  uninterested.event(event, context, untouched);
  EXPECT_TRUE(untouched.is_none());
  EXPECT_FALSE(uninterested.events());

  OwnedCapture            hybrid_capture;
  Layer                   hybrid = Layer::make<HybridEventLayer>(&hybrid_capture);
  Option<Arc<OwnedEvent>> hybrid_shared;
  hybrid.event(event, context, hybrid_shared);
  EXPECT_TRUE(hybrid_shared.is_none());
  EXPECT_TRUE(hybrid_capture.events.empty());
}

TEST(LayerTest, FilteredLayerControlsAcceptAndEnabledCalls) {
  EventCapture  capture;
  EventCapture *unused = &capture;
  (void)unused;
  bool filter_flag = false;
  bool accept_flag = true;

  struct ToggleLayer {
    bool *filter;
    bool *accept;
    int   enabled_calls = 0;
    int   accepts_calls = 0;
    int   events        = 0;

    ToggleLayer(bool *filter_, bool *accept_) : filter(filter_), accept(accept_) {}
    bool enabled(const Metadata &) {
      ++enabled_calls;
      return *filter;
    }
    bool accepts(const Event &, const Context &) {
      ++accepts_calls;
      return *accept;
    }
    void on_event(const Event &, const Context &) {
      ++events;
    }
  };

  Layer          layer = Layer::make<ToggleLayer>(&filter_flag, &accept_flag);
  const Metadata metadata(Level::Info, "toggle");
  const Event    event(metadata, "message", Fields(), 0);
  const Context  context;

  EXPECT_FALSE(layer.enabled(metadata));
  filter_flag = true;
  EXPECT_TRUE(layer.enabled(metadata));
  Option<Arc<OwnedEvent>> shared;
  layer.event(event, context, shared);
  accept_flag = false;
  layer.event(event, context, shared);
  EXPECT_TRUE(shared.is_none());
}

TEST(LayerTest, LifecycleHooksAndSupportedSignatures) {
  Layer layer = Layer::make<SignatureLayer>();
  EXPECT_TRUE(layer.events());
  EXPECT_TRUE(layer.spans());
  EXPECT_TRUE(layer.runtime());

  const Metadata          metadata(Level::Info, "signature");
  const Event             event(metadata, "event", Fields(), 10);
  Option<Arc<OwnedEvent>> shared;
  layer.event(event, Context(1, 2, 3), shared);

  const SpanData span(Context(1, 2, 3), Text("span"), Fields(), 20);
  layer.new_span(span);
  layer.record(4, Fields());
  layer.enter(5);
  layer.exit(6);
  layer.close_span(7);
  xTraceRecord record = {};
  record.kind         = xTraceKind_HttpRequestBegin;
  record.subject      = 88;
  layer.runtime_record(record);

  SpanOnlyLayer span_only_object;
  Layer         span_only = Layer::make<SpanOnlyLayer>();
  (void)span_only_object;
  EXPECT_FALSE(span_only.events());
  EXPECT_TRUE(span_only.spans());
  EXPECT_FALSE(span_only.runtime());
  span_only.new_span(span);

  RuntimeOnlyLayer runtime_object;
  Layer            runtime_only = Layer::make<RuntimeOnlyLayer>();
  (void)runtime_object;
  EXPECT_FALSE(runtime_only.events());
  EXPECT_FALSE(runtime_only.spans());
  EXPECT_TRUE(runtime_only.runtime());
  runtime_only.runtime_record(record);
}

TEST(LayerTest, WrongReturnTypesAreIgnored) {
  Layer wrong = Layer::make<WrongSignaturesLayer>();
  EXPECT_FALSE(wrong.events());
  EXPECT_TRUE(wrong.spans());
  EXPECT_TRUE(wrong.enabled(Metadata(Level::Info, "wrong")));
  Option<Arc<OwnedEvent>> shared;
  wrong.event(Event(Metadata(Level::Info, "wrong"), "event", Fields(), 0), Context(), shared);
  EXPECT_TRUE(shared.is_none());
  wrong.new_span(SpanData(Context(), "span", Fields(), 0));

  Layer wrong_accepts = Layer::make<WrongAcceptsLayer>();
  EXPECT_TRUE(wrong_accepts.events());
  Option<Arc<OwnedEvent>> accepted_shared;
  wrong_accepts.event(Event(Metadata(Level::Info, "wrong"), "event", Fields(), 0), Context(),
                      accepted_shared);

  Layer wrong_enabled = Layer::make<WrongEnabledLayer>();
  EXPECT_TRUE(wrong_enabled.enabled(Metadata(Level::Info, "wrong")));
  Option<Arc<OwnedEvent>> enabled_shared;
  wrong_enabled.event(Event(Metadata(Level::Info, "wrong"), "event", Fields(), 0), Context(),
                      enabled_shared);

  Layer auxiliary = Layer::make<WrongAuxiliaryLayer>();
  EXPECT_TRUE(auxiliary.open().is_ok());
  EXPECT_EQ(auxiliary.sample_rate(), 1.0);
  EXPECT_EQ(auxiliary.stats().callback_errors, 0u);
  EXPECT_TRUE(auxiliary.barrier(false).await().is_ok());
  EXPECT_TRUE(auxiliary.barrier(true).await().is_ok());
}

TEST(LayerTest, ExceptionsInDispatchAndLifecycleAreContained) {
  const Metadata metadata(Level::Info, "throws");
  const Event    event(metadata, "event", Fields(), 0);
  const Context  context;

  Layer enabled_layer = Layer::make<ThrowingEnabledLayer>();
  EXPECT_FALSE(enabled_layer.enabled(metadata));
  EXPECT_EQ(enabled_layer.stats().callback_errors, 1u);
  Option<Arc<OwnedEvent>> enabled_shared;
  enabled_layer.event(event, context, enabled_shared);
  EXPECT_EQ(enabled_layer.stats().callback_errors, 1u);

  bool                    throw_accepts = true;
  Layer                   accepts_layer = Layer::make<ThrowingAcceptsLayer>(&throw_accepts);
  Option<Arc<OwnedEvent>> accepts_shared;
  accepts_layer.event(event, context, accepts_shared);
  EXPECT_EQ(accepts_layer.stats().callback_errors, 1u);
  throw_accepts = false;
  accepts_layer.event(event, context, accepts_shared);
  EXPECT_EQ(accepts_layer.stats().callback_errors, 1u);

  bool                    fail_event  = true;
  Layer                   event_layer = Layer::make<ThrowingEventLayer>(&fail_event);
  Option<Arc<OwnedEvent>> event_shared;
  event_layer.event(event, context, event_shared);
  EXPECT_EQ(event_layer.stats().callback_errors, 1u);
  fail_event = false;
  event_layer.event(event, context, event_shared);
  EXPECT_EQ(event_layer.stats().callback_errors, 1u);

  Layer                   lifecycle = Layer::make<ThrowingLifecycleLayer>();
  Option<Arc<OwnedEvent>> lifecycle_shared;
  lifecycle.event(event, context, lifecycle_shared);
  lifecycle.new_span(SpanData(context, "span", Fields(), 0));
  lifecycle.record(1, Fields());
  lifecycle.enter(2);
  lifecycle.exit(3);
  lifecycle.close_span(4);
  xTraceRecord runtime = {};
  runtime.kind         = xTraceKind_TaskSubmit;
  lifecycle.runtime_record(runtime);
  EXPECT_EQ(lifecycle.stats().callback_errors, 7u);

  OwnedCapture            capture;
  Layer                   throwing_owned = Layer::make<ThrowingOwnedLayer>();
  Layer                   capture_owned  = Layer::make<OwnedRefLayer>(&capture);
  Option<Arc<OwnedEvent>> shared;
  throwing_owned.event(event, context, shared);
  capture_owned.event(event, context, shared);
  EXPECT_EQ(throwing_owned.stats().callback_errors, 1u);
  ASSERT_EQ(capture.events.size(), 1u);
  EXPECT_EQ(capture.events[0].get(), shared.as_deref() ? shared.as_deref() : nullptr);

  Layer                   throwing_enabled = Layer::make<ThrowingEnabledLayer>();
  Layer                   healthy          = Layer::make<SignatureLayer>();
  Option<Arc<OwnedEvent>> isolation_shared;
  throwing_enabled.event(event, context, isolation_shared);
  healthy.event(event, context, isolation_shared);
  EXPECT_EQ(throwing_enabled.stats().callback_errors, 0u);
}

TEST(LayerTest, OpenSampleStatsAndBarrierExceptionsAreContained) {
  Layer        throwing_open = Layer::make<ThrowingOpenLayer>();
  Result<void> opened        = throwing_open.open();
  ASSERT_TRUE(opened.is_err());
  EXPECT_EQ(opened.unwrap_err().kind(), ErrorKind::Other);
  EXPECT_EQ(throwing_open.stats().callback_errors, 1u);

  Layer        throwing_sample = Layer::make<ThrowingSampleLayer>();
  Result<void> sampled         = throwing_sample.open();
  ASSERT_TRUE(sampled.is_err());
  EXPECT_EQ(sampled.unwrap_err().kind(), ErrorKind::Other);
  EXPECT_EQ(throwing_sample.sample_rate(), 1.0);
  EXPECT_EQ(throwing_sample.stats().callback_errors, 1u);

  Layer throwing_stats = Layer::make<ThrowingStatsLayer>();
  EXPECT_EQ(throwing_stats.stats().callback_errors, 1u);

  Layer        throwing_barrier = Layer::make<ThrowingBarrierLayer>();
  Result<void> flush_result     = throwing_barrier.barrier(false).await();
  ASSERT_TRUE(flush_result.is_err());
  EXPECT_EQ(flush_result.unwrap_err().kind(), ErrorKind::Other);
  EXPECT_EQ(throwing_barrier.stats().callback_errors, 1u);
  Result<void> close_result = throwing_barrier.barrier(true).await();
  ASSERT_TRUE(close_result.is_err());
  EXPECT_EQ(close_result.unwrap_err().kind(), ErrorKind::Other);
  EXPECT_EQ(throwing_barrier.stats().callback_errors, 2u);
}

TEST(LayerTest, BarrierSemanticsAndAsyncPromises) {
  Layer empty;
  EXPECT_TRUE(empty.barrier(false).await().is_ok());
  EXPECT_TRUE(empty.barrier(true).await().is_ok());
  EXPECT_FALSE(static_cast<bool>(empty));
  EXPECT_EQ(empty.sample_rate(), 1.0);

  Layer sync_flush = Layer::make<SyncFlushLayer>();
  EXPECT_TRUE(sync_flush.barrier(false).await().is_ok());
  EXPECT_TRUE(sync_flush.barrier(true).await().is_ok());

  Layer sync_close = Layer::make<SyncCloseLayer>();
  EXPECT_TRUE(sync_close.barrier(false).await().is_ok());
  EXPECT_TRUE(sync_close.barrier(true).await().is_ok());

  Layer both_bars = Layer::make<CloseAndFlushLayer>();
  EXPECT_TRUE(both_bars.barrier(false).await().is_ok());
  EXPECT_TRUE(both_bars.barrier(true).await().is_ok());

  Layer        error_close = Layer::make<ErrorBarrierLayer>();
  Result<void> closed      = error_close.barrier(true).await();
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().kind(), ErrorKind::PermissionDenied);

  PromiseResolver<Result<void>> resolver;
  Layer                         async_flush = Layer::make<AsyncFlushLayer>(&resolver);
  Promise<Result<void>>         flushing    = async_flush.barrier(false);
  EXPECT_TRUE(resolver.is_pending());
  resolver.resolve(Result<void>(xpp::ok));
  EXPECT_TRUE(flushing.await().is_ok());
  EXPECT_FALSE(resolver.is_pending());

  PromiseResolver<Result<void>> close_resolver;
  Layer                         async_close = Layer::make<AsyncCloseLayer>(&close_resolver);
  Promise<Result<void>>         closing     = async_close.barrier(true);
  EXPECT_TRUE(close_resolver.is_pending());
  close_resolver.resolve(Result<void>(xpp::ok));
  EXPECT_TRUE(closing.await().is_ok());
  EXPECT_FALSE(close_resolver.is_pending());
}

TEST(LayerTest, SampleRateValidationAndOpenOrder) {
  Layer default_layer = Layer::make<SpanOnlyLayer>();
  EXPECT_TRUE(default_layer.open().is_ok());
  EXPECT_EQ(default_layer.sample_rate(), 1.0);

  for (double rate : {0.0, 0.25, 1.0}) {
    Layer        layer  = Layer::make<SampleLayer>();
    SampleLayer *object = static_cast<SampleLayer *>(layer.identity());
    object->rate        = rate;
    EXPECT_TRUE(layer.open().is_ok());
    EXPECT_EQ(layer.sample_rate(), rate);
    EXPECT_EQ(object->open_calls, 1);
    EXPECT_EQ(object->sample_calls, 1);
  }

  const double invalid_rates[] = {
    -0.01,
    1.01,
    std::numeric_limits<double>::quiet_NaN(),
    std::numeric_limits<double>::infinity(),
    -std::numeric_limits<double>::infinity(),
  };
  for (double rate : invalid_rates) {
    Layer        layer  = Layer::make<SampleLayer>();
    SampleLayer *object = static_cast<SampleLayer *>(layer.identity());
    object->rate        = rate;
    Result<void> opened = layer.open();
    ASSERT_TRUE(opened.is_err());
    EXPECT_EQ(opened.unwrap_err().kind(), ErrorKind::InvalidInput);
    EXPECT_EQ(layer.sample_rate(), 1.0);
    EXPECT_EQ(object->sample_calls, 1);
  }

  Layer        failing_open = Layer::make<SampleLayer>();
  SampleLayer *fail_object  = static_cast<SampleLayer *>(failing_open.identity());
  fail_object->fail_open    = true;
  fail_object->open_error   = ErrorKind::PermissionDenied;
  Result<void> rejected     = failing_open.open();
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().kind(), ErrorKind::PermissionDenied);
  EXPECT_EQ(fail_object->sample_calls, 0);
  EXPECT_EQ(failing_open.sample_rate(), 1.0);

  Layer open_throws                                               = Layer::make<SampleLayer>();
  static_cast<SampleLayer *>(open_throws.identity())->open_throws = true;
  Result<void> thrown_open                                        = open_throws.open();
  ASSERT_TRUE(thrown_open.is_err());
  EXPECT_EQ(thrown_open.unwrap_err().kind(), ErrorKind::Other);
  EXPECT_EQ(open_throws.stats().callback_errors, 1u);

  Layer sample_throws                                                 = Layer::make<SampleLayer>();
  static_cast<SampleLayer *>(sample_throws.identity())->sample_throws = true;
  Result<void> thrown_sample                                          = sample_throws.open();
  ASSERT_TRUE(thrown_sample.is_err());
  EXPECT_EQ(thrown_sample.unwrap_err().kind(), ErrorKind::Other);
  EXPECT_EQ(sample_throws.stats().callback_errors, 1u);
}

TEST(LayerTest, StatsAggregationAndThrowingStats) {
  Stats left;
  left.accepted        = 1;
  left.dropped         = 2;
  left.errors          = 3;
  left.callback_errors = 4;
  left.runtime_dropped = 5;
  left.pending_records = 6;
  left.pending_bytes   = 7;
  Stats right;
  right.accepted        = 10;
  right.dropped         = 20;
  right.errors          = 30;
  right.callback_errors = 40;
  right.runtime_dropped = 50;
  right.pending_records = 60;
  right.pending_bytes   = 70;
  Stats &sum            = (left += right);
  EXPECT_EQ(&sum, &left);
  EXPECT_EQ(left.accepted, 11u);
  EXPECT_EQ(left.dropped, 22u);
  EXPECT_EQ(left.errors, 33u);
  EXPECT_EQ(left.callback_errors, 44u);
  EXPECT_EQ(left.runtime_dropped, 55u);
  EXPECT_EQ(left.pending_records, 66u);
  EXPECT_EQ(left.pending_bytes, 77u);

  bool                 fail_event     = false;
  bool                 fail_stats     = false;
  Layer                layer          = Layer::make<TogglableStatsLayer>(&fail_event, &fail_stats);
  TogglableStatsLayer *stats_object   = static_cast<TogglableStatsLayer *>(layer.identity());
  stats_object->value.accepted        = 101;
  stats_object->value.dropped         = 102;
  stats_object->value.errors          = 103;
  stats_object->value.callback_errors = 3;
  stats_object->value.runtime_dropped = 105;
  stats_object->value.pending_records = 106;
  stats_object->value.pending_bytes   = 107;
  Stats initial                       = layer.stats();
  EXPECT_EQ(initial.accepted, 101u);
  EXPECT_EQ(initial.dropped, 102u);
  EXPECT_EQ(initial.errors, 103u);
  EXPECT_EQ(initial.callback_errors, 3u);
  EXPECT_EQ(initial.runtime_dropped, 105u);
  EXPECT_EQ(initial.pending_records, 106u);
  EXPECT_EQ(initial.pending_bytes, 107u);

  fail_event = true;
  const Event             event(Metadata(Level::Info, "stats"), "event", Fields(), 0);
  Option<Arc<OwnedEvent>> shared;
  layer.event(event, Context(), shared);
  Stats after_event = layer.stats();
  EXPECT_EQ(after_event.accepted, 101u);
  EXPECT_EQ(after_event.callback_errors, 4u);

  fail_event        = false;
  fail_stats        = true;
  Stats after_throw = layer.stats();
  EXPECT_EQ(after_throw.accepted, 0u);
  EXPECT_EQ(after_throw.callback_errors, 2u);

  fail_stats        = false;
  Stats final_stats = layer.stats();
  EXPECT_EQ(final_stats.callback_errors, 5u);
}

TEST(LayerTest, RecursiveDispatchEnabledAndAcceptsAreSkipped) {
  const Event   event(Metadata(Level::Info, "recursive"), "event", Fields(), 0);
  const Context context;

  bool   throw_once = false;
  Layer *self       = nullptr;
  Layer  recursing  = Layer::make<RecursiveEventLayer>(&self, &throw_once);
  self              = &recursing;
  Option<Arc<OwnedEvent>> shared;
  recursing.event(event, context, shared);
  EXPECT_TRUE(shared.is_none());
  EXPECT_EQ(recursing.stats().callback_errors, 0u);

  bool   throwing        = true;
  Layer *throw_self      = nullptr;
  Layer  recursive_throw = Layer::make<RecursiveEventLayer>(&throw_self, &throwing);
  throw_self             = &recursive_throw;
  Option<Arc<OwnedEvent>> throw_shared;
  recursive_throw.event(event, context, throw_shared);
  EXPECT_EQ(recursive_throw.stats().callback_errors, 1u);
  throwing = false;
  recursive_throw.event(event, context, throw_shared);
  EXPECT_EQ(recursive_throw.stats().callback_errors, 1u);

  bool   enabled_throw = true;
  Layer *enabled_self  = nullptr;
  Layer  enabled_layer = Layer::make<RecursiveEnabledLayer>(&enabled_self, &enabled_throw);
  enabled_self         = &enabled_layer;
  EXPECT_FALSE(enabled_layer.enabled(Metadata(Level::Info, "enabled")));
  EXPECT_EQ(enabled_layer.stats().callback_errors, 1u);
  enabled_throw = false;
  EXPECT_TRUE(enabled_layer.enabled(Metadata(Level::Info, "enabled")));
  EXPECT_EQ(enabled_layer.stats().callback_errors, 1u);

  bool   accept_throw  = true;
  Layer *accept_self   = nullptr;
  Layer  accepts_layer = Layer::make<RecursiveAcceptsLayer>(&accept_self, &accept_throw);
  accept_self          = &accepts_layer;
  Option<Arc<OwnedEvent>> accepts_shared;
  accepts_layer.event(event, context, accepts_shared);
  EXPECT_EQ(accepts_layer.stats().callback_errors, 1u);
  accept_throw = false;
  accepts_layer.event(event, context, accepts_shared);
  EXPECT_EQ(accepts_layer.stats().callback_errors, 1u);
}

TEST(LayerTest, CyclesAndRecursiveBarriersAreSkipped) {
  int    order[4]  = {0, 0, 0, 0};
  int    order_len = 0;
  Layer *a         = nullptr;
  Layer *b         = nullptr;
  Layer  layer_a   = Layer::make<CycleLayer>(1, &a, &b, &order_len, order);
  Layer  layer_b   = Layer::make<CycleLayer>(2, &a, &b, &order_len, order);
  a                = &layer_a;
  b                = &layer_b;
  const Event             event(Metadata(Level::Info, "cycle"), "event", Fields(), 0);
  Option<Arc<OwnedEvent>> shared;
  layer_a.event(event, Context(), shared);
  EXPECT_EQ(order_len, 2);
  EXPECT_EQ(order[0], 1);
  EXPECT_EQ(order[1], 2);

  Layer *flush_self  = nullptr;
  Layer  flush_layer = Layer::make<RecursiveFlushLayer>(&flush_self);
  flush_self         = &flush_layer;
  EXPECT_TRUE(flush_layer.barrier(false).await().is_ok());
  RecursiveFlushLayer *flush_object = static_cast<RecursiveFlushLayer *>(flush_layer.identity());
  EXPECT_EQ(flush_object->flush_calls, 1);
  EXPECT_TRUE(flush_object->inner_ok);

  Layer *close_self  = nullptr;
  Layer  close_layer = Layer::make<RecursiveCloseLayer>(&close_self);
  close_self         = &close_layer;
  EXPECT_TRUE(close_layer.barrier(true).await().is_ok());
  RecursiveCloseLayer *close_object = static_cast<RecursiveCloseLayer *>(close_layer.identity());
  EXPECT_EQ(close_object->close_calls, 1);
  EXPECT_EQ(close_object->flush_calls, 0);
  EXPECT_TRUE(close_object->inner_ok);
}

TEST(LayerTest, ActiveGuardIsPerThread) {
  std::mutex              mutex;
  std::condition_variable cv;
  int                     calls   = 0;
  bool                    entered = false;
  bool                    proceed = false;
  Layer         layer = Layer::make<ThreadIsolationLayer>(&mutex, &cv, &calls, &entered, &proceed);
  const Event   event(Metadata(Level::Info, "thread"), "event", Fields(), 0);
  const Context context;

  std::thread first([&] {
    Option<Arc<OwnedEvent>> shared;
    layer.event(event, context, shared);
  });
  {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [&] { return entered; });
  }

  std::thread second([&] {
    Option<Arc<OwnedEvent>> shared;
    layer.event(event, context, shared);
  });
  second.join();
  {
    std::lock_guard<std::mutex> lock(mutex);
    EXPECT_EQ(calls, 2);
    proceed = true;
  }
  cv.notify_all();
  first.join();
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(layer.stats().callback_errors, 0u);
}

} // namespace
