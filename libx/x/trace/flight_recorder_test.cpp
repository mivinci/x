/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * flight_recorder_test.cpp - Tests for native rolling flight recorder snapshots.
 */

#include <errno.h>
#include <stdio.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <xpp/test.h>

#include <x/base/base.h>
#include <x/base/time.h>
#include <x/base/trace.h>
#include <x/base/trace_private.h>
#include <x/trace/flight_recorder.h>
#include <x/trace/tracer.h>

#if X_TRACING

namespace {

// The C encode callback has no user argument; all synchronization lives here.
struct FlightState {
  void (*inspect)(xFlightSnapshot) = nullptr;
  std::vector<xTraceRecord> records;
  xFlightSnapshotInfo       info        = {};
  xFlightSnapshotInfo       done_info   = {};
  int                       calls       = 0;
  int                       fail_until  = 0;
  int                       fail_error  = 0;
  bool                      block_first = false;
  bool                      release     = false;
  int                       done_calls  = 0;
  int                       last_error  = -1;
  int                       flush_calls = 0;
  int                       flush_error = -1;
};

static std::mutex              g_mutex;
static std::condition_variable g_cv;
static FlightState             g_state;

static void release_encode() {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_state.release = true;
  g_cv.notify_all();
}

static int flight_encode(FILE *output, xFlightSnapshot snapshot) {
  std::unique_lock<std::mutex> lock(g_mutex);
  const int                    call = ++g_state.calls;
  if (g_state.fail_until && call <= g_state.fail_until) return g_state.fail_error;
  if (g_state.block_first && call == 1) {
    g_cv.notify_all();
    if (!g_cv.wait_for(lock, std::chrono::seconds(5), []() { return g_state.release; }))
      return ETIMEDOUT;
  }
  const xFlightSnapshotInfo info = xFlightSnapshotGetInfo(snapshot);
  if (g_state.inspect) g_state.inspect(snapshot);
  g_state.records.clear();
  std::vector<xTraceRecord> batch(256);
  size_t                    count = 0;
  do {
    count = xFlightSnapshotRead(snapshot, &batch[0], batch.size());
    g_state.records.insert(g_state.records.end(), batch.begin(), batch.begin() + count);
  } while (count == batch.size());
  if (output) fprintf(output, "records=%zu\n", g_state.records.size());
  g_state.info = info;
  g_cv.notify_all();
  return 0;
}

static void flight_done(void *, int error, const xFlightSnapshotInfo *info) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_state.done_calls++;
  g_state.last_error = error;
  if (info) g_state.done_info = *info;
  g_cv.notify_all();
}

static void flight_flush_done(void *, int error) {
  std::lock_guard<std::mutex> lock(g_mutex);
  g_state.flush_calls++;
  g_state.flush_error = error;
  g_cv.notify_all();
}

template <typename Predicate> static bool wait_state(Predicate predicate, int timeout_ms = 5000) {
  std::unique_lock<std::mutex> lock(g_mutex);
  return g_cv.wait_for(lock, std::chrono::milliseconds(timeout_ms), predicate);
}

static std::basic_string<xFlightChar> unique_path() {
  static std::atomic<uint64_t> seq{0};
  const uint64_t               stamp =
    static_cast<uint64_t>(std::chrono::high_resolution_clock::now().time_since_epoch().count());
  char buffer[128];
  snprintf(buffer, sizeof(buffer), "xpp-flight-recorder-%llu-%llu.json",
           static_cast<unsigned long long>(stamp),
           static_cast<unsigned long long>(seq.fetch_add(1, std::memory_order_relaxed)));
#ifdef _WIN32
  return std::basic_string<xFlightChar>(buffer, buffer + std::char_traits<char>::length(buffer));
#else
  return std::basic_string<xFlightChar>(buffer);
#endif
}

static void remove_path(const std::basic_string<xFlightChar> &path) {
#ifdef _WIN32
  _wremove(path.c_str());
#else
  remove(path.c_str());
#endif
}

static void emit(xTraceContext context, uint64_t subject, uint64_t value) {
  xTraceRecordAt(context, xTraceKind_WorkSubmit, subject, value);
}

class FlightRecorderTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    reset_state();
  }

  void tear_down() override {
    release_encode();
    if (recorder_) {
      flush(true);
      destroy();
    }
    for (size_t i = 0; i < paths_.size(); i++)
      remove_path(paths_[i]);
  }

  void reset_state() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_state = FlightState();
  }

  xFlightRecorder open(size_t shards, double rate, size_t bytes = 64 * 1024,
                       xTraceContext downstream = {}) {
    xFlightOptions options = {};
    options.capacity_bytes = bytes;
    options.shards         = shards;
    options.sample_rate    = rate;
    options.encode         = flight_encode;
    EXPECT_EQ(xFlightRecorderOpen(&options, downstream, &recorder_), 0);
    return recorder_;
  }

  xTraceContext native_context() {
    return xFlightRecorderContext(recorder_);
  }

  int snapshot(xFlightDoneFunc done = flight_done) {
    const std::basic_string<xFlightChar> path = unique_path();
    paths_.push_back(path);
    return xFlightRecorderSnapshot(recorder_, path.c_str(), done, this);
  }

  static void retry_after_close(void *arg, int error, const xFlightSnapshotInfo *info) {
    EXPECT_EQ(static_cast<FlightRecorderTest *>(arg)->snapshot(), EINVAL);
    flight_done(arg, error, info);
  }

  int flush(bool close) {
    int before = 0;
    {
      std::lock_guard<std::mutex> lock(g_mutex);
      before = g_state.flush_calls;
    }
    xFlightRecorderFlush(recorder_, close, flight_flush_done, nullptr);
    EXPECT_TRUE(wait_state([before]() { return g_state.flush_calls > before; }));
    return g_state.flush_error;
  }

  void destroy() {
    if (!recorder_) return;
    xFlightRecorderDestroy(recorder_);
    recorder_ = nullptr;
  }

  xFlightRecorder                             recorder_ = nullptr;
  std::vector<std::basic_string<xFlightChar>> paths_;
};

} // namespace

TEST_F(FlightRecorderTest, RingWrapRetainsNewestRecordsAndFullContext) {
  xFlightRecorder recorder = open(1, 1.0);
  ASSERT_NE(recorder, nullptr);
  xTraceContext ctx = native_context();
  ASSERT_NE(ctx.sink, nullptr);
  for (uint64_t i = 0; i < 4000; i++)
    emit(ctx, 0x1000000000000000ull + i, 0xF000000000000000ull ^ i);
  ctx.trace_id       = 0xFEDCBA9876543210ull;
  ctx.span_id        = 0x0123456789ABCDEFu;
  ctx.task_id        = 0xDEADBEEFCAFEBABEull;
  const uint64_t tid = xTraceThreadId();
  emit(ctx, 0x9999999999999991ull, 0x8888888888888882ull);

  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([]() { return g_state.done_calls >= 1; }));
  const xFlightStats stats = xFlightRecorderGetStats(recorder);
  EXPECT_GT(stats.recorded, 0u);
  EXPECT_GT(stats.overwritten, 0u);

  const std::vector<xTraceRecord> &records = g_state.records;
  ASSERT_FALSE(records.empty());
  EXPECT_LT(records.size(), 4001u);
  EXPECT_EQ(records.size(), g_state.info.records);
  EXPECT_EQ(records.size(), g_state.done_info.records);
  std::set<uint64_t> subjects;
  for (size_t i = 1; i < records.size(); i++) {
    EXPECT_GE(records[i].timestamp_ns, records[i - 1].timestamp_ns);
    EXPECT_EQ(records[i].kind, xTraceKind_WorkSubmit);
    subjects.insert(records[i].subject);
  }
  const xTraceRecord &last = records.back();
  EXPECT_EQ(last.subject, 0x9999999999999991ull);
  EXPECT_EQ(last.value, 0x8888888888888882ull);
  EXPECT_EQ(last.trace_id, 0xFEDCBA9876543210ull);
  EXPECT_EQ(last.span_id, 0x0123456789ABCDEFu);
  EXPECT_EQ(last.task_id, 0xDEADBEEFCAFEBABEull);
  EXPECT_EQ(last.thread_id, tid);
  EXPECT_EQ(subjects.count(0x1000000000000000ull + 3999), 1u);
  EXPECT_EQ(subjects.count(0x1000000000000000ull), 0u);
}

TEST_F(FlightRecorderTest, FrozenSnapshotExcludesLaterRecordsAndExportIsBusy) {
  g_state.block_first      = true;
  xFlightRecorder recorder = open(1, 1.0);
  ASSERT_NE(recorder, nullptr);
  xTraceContext ctx = native_context();
  for (uint64_t i = 1; i <= 10; i++)
    emit(ctx, i, i * 3);
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([]() { return g_state.calls >= 1; }));

  const uint64_t after_freeze_ns = xMonoNs();
  for (uint64_t i = 101; i <= 110; i++)
    emit(ctx, i, i * 3);
  EXPECT_EQ(snapshot(), EBUSY);
  EXPECT_EQ(g_state.done_calls, 0);

  release_encode();
  ASSERT_TRUE(wait_state([]() { return g_state.done_calls >= 1; }));
  EXPECT_EQ(g_state.last_error, 0);
  ASSERT_EQ(g_state.records.size(), 10u);
  for (size_t i = 0; i < 10; i++) {
    EXPECT_EQ(g_state.records[i].subject, i + 1);
    EXPECT_EQ(g_state.records[i].value, (i + 1) * 3);
  }
  EXPECT_LE(g_state.done_info.end_ns, after_freeze_ns);

  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([]() { return g_state.done_calls >= 2; }));
  // A snapshot does not consume the history. Both batches still fit.
  ASSERT_EQ(g_state.records.size(), 20u);
  for (size_t i = 0; i < 10; i++) {
    EXPECT_EQ(g_state.records[i].subject, i + 1);
    EXPECT_EQ(g_state.records[i + 10].subject, i + 101);
  }
  EXPECT_EQ(flush(false), 0);
  EXPECT_EQ(flush(true), 0);
}

TEST_F(FlightRecorderTest, SpanOperationsSurviveMixedReadsAndRepeatedSnapshots) {
  static const char kLabel[] = "GET /\0abc";
  g_state.block_first        = true;
  g_state.inspect            = [](xFlightSnapshot snapshot) {
    xTraceRecord record{};
    const char  *operation = nullptr;
    size_t       size      = 0;
    ASSERT_TRUE(xFlightSnapshotNext(snapshot, &record, &operation, &size));
    EXPECT_EQ(record.kind, xTraceKind_SpanBegin);
    EXPECT_EQ(record.subject, 17u);
    EXPECT_EQ(record.value, 2u);
    ASSERT_EQ(size, sizeof(kLabel) - 1);
    ASSERT_NE(operation, nullptr);
    const char *first = operation;

    ASSERT_TRUE(xFlightSnapshotNext(snapshot, &record, &operation, &size));
    EXPECT_EQ(record.kind, xTraceKind_WorkSubmit);
    EXPECT_EQ(operation, nullptr);
    EXPECT_EQ(size, 0u);
    // The legacy reader skips the operation bytes and shares the same cursor.
    ASSERT_EQ(xFlightSnapshotRead(snapshot, &record, 1), 1u);
    EXPECT_EQ(record.kind, xTraceKind_SpanBegin);
    EXPECT_EQ(record.subject, 19u);
    ASSERT_TRUE(xFlightSnapshotNext(snapshot, &record, &operation, &size));
    EXPECT_EQ(record.subject, 20u);
    EXPECT_EQ(operation, nullptr);
    EXPECT_EQ(size, 0u);
    if (g_state.calls == 2) {
      ASSERT_TRUE(xFlightSnapshotNext(snapshot, &record, &operation, &size));
      EXPECT_EQ(record.subject, 21u);
      ASSERT_EQ(size, 4u);
      ASSERT_NE(operation, nullptr);
      EXPECT_EQ(std::memcmp(operation, "late", size), 0);
    }
    EXPECT_FALSE(xFlightSnapshotNext(snapshot, &record, &operation, &size));
    EXPECT_EQ(std::memcmp(first, kLabel, sizeof(kLabel) - 1), 0);
  };
  ASSERT_NE(open(1, 1.0), nullptr);
  const auto ctx = native_context();
  char       label[sizeof(kLabel) - 1];
  std::memcpy(label, kLabel, sizeof(label));
  xTraceSpanBegin(ctx, 17, 2, label, sizeof(label));
  std::memset(label, '?', sizeof(label));
  emit(ctx, 18, 0);
  xTraceSpanBegin(ctx, 19, 1, "batch", 5);
  xTraceRecordAt(ctx, xTraceKind_SpanBegin, 20, 0);
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.calls == 1; }));
  xTraceSpanBegin(ctx, 21, 1, "late", 4);
  release_encode();
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 1; }));
  ASSERT_EQ(g_state.last_error, 0);
  EXPECT_EQ(g_state.info.records, 4u);
  // Ten numeric words and three words for the two rounded-up labels.
  EXPECT_EQ(g_state.info.bytes, 13 * sizeof(uint64_t));
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 2; }));
  ASSERT_EQ(g_state.last_error, 0);
  EXPECT_EQ(g_state.info.records, 5u);
}

TEST_F(FlightRecorderTest, SampleFilterForwardsOnlySelectedOperations) {
  ASSERT_NE(open(1, 1.0), nullptr);
  xTraceContext filtered{};
  ASSERT_EQ(xTraceFilterOpen(native_context(), 0.5, &filtered), 0);
  ASSERT_NE(filtered.sink, nullptr);
  g_state.inspect = [](xFlightSnapshot view) {
    xTraceRecord record{};
    const char  *operation = nullptr;
    size_t       len       = 0;
    for (uint64_t id = 1; id <= 16; ++id) {
      if (!xTraceSample(id, 0.5)) continue;
      ASSERT_TRUE(xFlightSnapshotNext(view, &record, &operation, &len));
      EXPECT_EQ(record.trace_id, id);
      EXPECT_EQ(record.kind, xTraceKind_SpanBegin);
      ASSERT_EQ(len, 5u);
      ASSERT_NE(operation, nullptr);
      EXPECT_EQ(std::memcmp(operation, "batch", len), 0);
    }
    EXPECT_FALSE(xFlightSnapshotNext(view, &record, &operation, &len));
  };
  for (uint64_t id = 1; id <= 16; ++id) {
    filtered.trace_id = id;
    xTraceSpanBegin(filtered, 17, 0, "batch", 5);
  }
  xTraceRelease(filtered);
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 1; }));
  EXPECT_EQ(g_state.last_error, 0);
}

TEST_F(FlightRecorderTest, LargeSpanOperationsTruncateAndRollOverWithAllNumericFields) {
  constexpr size_t kCount = 30;
  g_state.block_first     = true;
  g_state.inspect         = [](xFlightSnapshot snapshot) {
    for (size_t i = 1; i <= kCount; ++i) {
      xTraceRecord record{};
      const char  *operation = nullptr;
      size_t       size      = 0;
      ASSERT_TRUE(xFlightSnapshotNext(snapshot, &record, &operation, &size));
      EXPECT_EQ(record.trace_id, 100 + i);
      EXPECT_EQ(record.span_id, 200 + i);
      EXPECT_EQ(record.task_id, 300u);
      EXPECT_EQ(record.subject, i);
      EXPECT_EQ(record.value, 1u);
      char expected[256];
      std::memset(expected, static_cast<int>(i), sizeof(expected));
      ASSERT_EQ(size, sizeof(expected));
      ASSERT_NE(operation, nullptr);
      EXPECT_EQ(std::memcmp(operation, expected, size), 0);
    }
  };
  // Each full 304-byte event uses six numeric words and the entire label budget.
  // Thirteen fit per block, leaving space for numeric words alone.
  ASSERT_NE(open(1, 1.0, 4 * 4096), nullptr);
  auto ctx    = native_context();
  ctx.task_id = 300;
  char label[8192];
  for (size_t i = 1; i <= kCount; ++i) {
    ctx.trace_id = 100 + i;
    ctx.span_id  = 200 + i;
    std::memset(label, static_cast<int>(i), sizeof(label));
    xTraceSpanBegin(ctx, i, 1, label, sizeof(label));
  }
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.calls == 1; }));
  std::memset(label, 'x', sizeof(label));
  for (size_t i = 0; i < kCount; ++i)
    xTraceSpanBegin(ctx, 400 + i, 1, label, sizeof(label));
  const auto stats = xFlightRecorderGetStats(recorder_);
  EXPECT_EQ(stats.recorded + stats.dropped, 2 * kCount);
  EXPECT_GT(stats.dropped, 0u);
  EXPECT_EQ(stats.overwritten, 0u);
  release_encode();
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 1; }));
  ASSERT_EQ(g_state.last_error, 0);
  EXPECT_EQ(g_state.info.records, kCount);
  EXPECT_EQ(g_state.info.bytes, kCount * (6 * sizeof(uint64_t) + 256));
  EXPECT_TRUE(g_state.records.empty());
}

TEST_F(FlightRecorderTest, SpanOperationsForwardNumericEventsIndependentlyOfSampling) {
  struct Delivery {
    xTraceRecord record{};
    size_t       count = 0;
  } live;
  auto consume = [](void *arg, const xTraceRecord *records, size_t count) {
    auto *delivery = static_cast<Delivery *>(arg);
    delivery->count += count;
    if (count) delivery->record = records[0];
  };
  xTracer tracer = nullptr;
  ASSERT_EQ(xTracerOpen(1, 8, 1.0, consume, &live, nullptr, &tracer), 0);
  if (open(1, 0.0, 4 * 4096, xTracerContext(tracer))) {
    xTraceSpanBegin(native_context(), 42, 2, "GET /", 5);
    EXPECT_EQ(xFlightRecorderGetStats(recorder_).recorded, 0u);
    destroy();
  }
  xTracerDestroy(tracer);
  EXPECT_EQ(live.count, 1u);
  EXPECT_EQ(live.record.kind, xTraceKind_SpanBegin);
  EXPECT_EQ(live.record.subject, 42u);
  EXPECT_EQ(live.record.value, 2u);
}

TEST_F(FlightRecorderTest, PinnedHistorySurvivesPressureAndRecordingResumes) {
  g_state.block_first = true;
  ASSERT_NE(open(1, 1.0), nullptr);
  auto ctx = native_context();
  emit(ctx, 17, 42);
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.calls == 1; }));

  for (uint64_t i = 0; i < 20000; ++i)
    emit(ctx, i, i);
  const auto busy = xFlightRecorderGetStats(recorder_);
  EXPECT_TRUE(busy.busy);
  EXPECT_GT(busy.dropped, 0u);
  EXPECT_EQ(busy.recorded + busy.dropped, 20001u);
  EXPECT_EQ(busy.overwritten, 0u);
  xFlightRecorderFlush(recorder_, false, flight_flush_done, nullptr);
  release_encode();
  ASSERT_TRUE(wait_state([] { return g_state.flush_calls == 1; }));
  ASSERT_EQ(g_state.records.size(), 1u);
  EXPECT_EQ(g_state.records.front().subject, 17u);

  emit(ctx, 99, 101);
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 2; }));
  ASSERT_FALSE(g_state.records.empty());
  EXPECT_EQ(g_state.records.back().value, 101u);
  EXPECT_EQ(g_state.info.dropped, busy.dropped);
}

TEST_F(FlightRecorderTest, CloseStopsAdmissionBeforeReentrantCompletion) {
  g_state.block_first = true;
  ASSERT_NE(open(1, 1.0), nullptr);
  ASSERT_EQ(snapshot(retry_after_close), 0);
  ASSERT_TRUE(wait_state([] { return g_state.calls == 1; }));
  xFlightRecorderFlush(recorder_, true, flight_flush_done, nullptr);
  release_encode();
  ASSERT_TRUE(wait_state([] { return g_state.flush_calls == 1; }));
  EXPECT_EQ(g_state.flush_error, 0);
  EXPECT_EQ(g_state.done_calls, 1);
  EXPECT_EQ(g_state.last_error, 0);
  EXPECT_EQ(xFlightRecorderGetStats(recorder_).snapshots, 1u);
}

TEST_F(FlightRecorderTest, EncodeFailureAllowsRetryAndRelease) {
  g_state.fail_until       = 1;
  g_state.fail_error       = EIO;
  xFlightRecorder recorder = open(1, 1.0);
  ASSERT_NE(recorder, nullptr);
  xTraceContext ctx = native_context();
  emit(ctx, 7, 70);
  const auto path = unique_path();
  paths_.push_back(path);
#ifdef _WIN32
  auto *file = _wfopen(path.c_str(), L"wb");
#else
  auto *file = fopen(path.c_str(), "wb");
#endif
  ASSERT_NE(file, nullptr);
  EXPECT_EQ(fputc('A', file), 'A');
  ASSERT_EQ(fclose(file), 0);
  ASSERT_EQ(xFlightRecorderSnapshot(recorder_, path.c_str(), flight_done, nullptr), 0);
  ASSERT_TRUE(wait_state([]() { return g_state.done_calls >= 1; }));
  EXPECT_EQ(g_state.last_error, EIO);
  EXPECT_TRUE(g_state.records.empty());
  EXPECT_EQ(flush(false), EIO);
#ifdef _WIN32
  file = _wfopen(path.c_str(), L"rb");
#else
  file = fopen(path.c_str(), "rb");
#endif
  ASSERT_NE(file, nullptr);
  EXPECT_EQ(fgetc(file), 'A');
  EXPECT_EQ(fclose(file), 0);

  emit(ctx, 8, 80);
  ASSERT_EQ(xFlightRecorderSnapshot(recorder_, path.c_str(), flight_done, nullptr), 0);
  ASSERT_TRUE(wait_state([]() { return g_state.done_calls >= 2; }));
  EXPECT_EQ(g_state.last_error, 0);
  ASSERT_EQ(g_state.records.size(), 2u);
  EXPECT_EQ(g_state.records[0].subject, 7u);
  EXPECT_EQ(g_state.records[1].subject, 8u);
  const xFlightStats stats = xFlightRecorderGetStats(recorder);
  EXPECT_EQ(stats.snapshots, 1u);
  EXPECT_EQ(stats.errors, 1u);
  EXPECT_EQ(flush(false), 0);

  xTraceRetain(ctx);
  destroy();
  emit(ctx, 9, 90);
  xTraceRelease(ctx);
}

TEST_F(FlightRecorderTest, SampleRateZeroAndOne) {
  for (int mode = 0; mode < 2; mode++) {
    xFlightRecorder recorder = open(1, mode == 0 ? 0.0 : 1.0);
    ASSERT_NE(recorder, nullptr);
    xTraceContext ctx = native_context();
    for (uint64_t i = 0; i < 100; i++)
      emit(ctx, i + 1, i);
    ASSERT_EQ(snapshot(), 0);
    ASSERT_TRUE(wait_state([]() { return g_state.done_calls >= 1; }));
    EXPECT_EQ(g_state.last_error, 0);
    if (mode == 0) {
      EXPECT_TRUE(g_state.records.empty());
    } else {
      ASSERT_EQ(g_state.records.size(), 100u);
      EXPECT_EQ(g_state.records.front().subject, 1u);
      EXPECT_EQ(g_state.records.back().subject, 100u);
    }
    destroy();
    reset_state();
  }
}

TEST_F(FlightRecorderTest, CrossThreadRecordsMergeAndRetainedSinkIsInert) {
  xFlightRecorder recorder = open(2, 1.0);
  ASSERT_NE(recorder, nullptr);
  xTraceContext base = native_context();
  xTraceRetain(base);
  std::atomic<uint64_t>    thread_ids[4];
  std::vector<std::thread> writers;
  for (int t = 0; t < 4; t++) {
    thread_ids[t].store(0, std::memory_order_relaxed);
    writers.emplace_back([&, t]() {
      xTraceRetain(base);
      thread_ids[t].store(xTraceThreadId(), std::memory_order_release);
      for (uint64_t i = 0; i < 100; i++)
        emit(base, static_cast<uint64_t>(t) * 1000 + i, static_cast<uint64_t>(t) * 1000 + i);
      xTraceRelease(base);
    });
  }
  for (size_t i = 0; i < writers.size(); i++)
    writers[i].join();

  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([]() { return g_state.done_calls >= 1; }));
  ASSERT_EQ(g_state.records.size(), 400u);
  std::set<uint64_t> subjects, seen_threads;
  for (size_t i = 0; i < g_state.records.size(); i++) {
    if (i) EXPECT_GE(g_state.records[i].timestamp_ns, g_state.records[i - 1].timestamp_ns);
    EXPECT_EQ(g_state.records[i].subject, g_state.records[i].value);
    subjects.insert(g_state.records[i].subject);
    seen_threads.insert(g_state.records[i].thread_id);
  }
  EXPECT_EQ(subjects.size(), 400u);
  for (int t = 0; t < 4; t++)
    seen_threads.erase(thread_ids[t].load(std::memory_order_acquire));
  EXPECT_TRUE(seen_threads.empty());

  destroy();
  emit(base, 99999, 99999);
  xTraceRelease(base);
}

TEST_F(FlightRecorderTest, SharedShardKeepsRecentlyUpdatedBlocks) {
  // Three rolling blocks and one spare. Reuse a producer's oldest block
  // just before a fourth producer causes the first eviction.
  ASSERT_NE(open(1, 1.0, 4 * 4096), nullptr);
  const auto ctx = native_context();
  emit(ctx, 1, 1);
  std::thread(emit, ctx, 2, 2).join();
  std::thread(emit, ctx, 3, 3).join();
  emit(ctx, 4, 4);
  std::thread(emit, ctx, 5, 5).join();

  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 1; }));
  ASSERT_EQ(g_state.last_error, 0);
  ASSERT_GE(g_state.records.size(), 3u);
  for (size_t i = 0; i < 3; ++i)
    EXPECT_EQ(g_state.records[g_state.records.size() - 3 + i].subject, 3u + i);
}

TEST_F(FlightRecorderTest, AlternatingRecordersKeepIndependentWritePositions) {
  ASSERT_NE(open(1, 1.0), nullptr);
  const auto     ctx           = native_context();
  xFlightOptions other_options = {};
  other_options.capacity_bytes = 64 * 1024;
  other_options.shards         = 1;
  other_options.sample_rate    = 1.0;
  other_options.encode         = flight_encode;
  xFlightRecorder other        = nullptr;
  ASSERT_EQ(xFlightRecorderOpen(&other_options, {}, &other), 0);
  for (uint64_t i = 1; i <= 1100; ++i)
    emit(ctx, i, i);
  for (uint64_t i = 1; i <= 64; ++i) {
    emit(xFlightRecorderContext(other), i, i);
    emit(ctx, i + 1100, i);
  }
  EXPECT_EQ(xFlightRecorderGetStats(other).overwritten, 0u);
  xFlightRecorderDestroy(other);
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 1; }));
  EXPECT_EQ(g_state.last_error, 0);
  EXPECT_EQ(g_state.info.overwritten, 0u);
  EXPECT_EQ(g_state.info.records, 1164u);
}

TEST_F(FlightRecorderTest, ManyInterleavedProducersUseOneBlockEach) {
  ASSERT_NE(open(1, 1.0, 256 * 1024), nullptr);
  const auto ctx = native_context();
  // Replay a fixed interleaving without relying on the OS to schedule the
  // writers in round-robin order. Each producer fits in a single block.
  xTraceRecord event{};
  event.kind         = xTraceKind_WorkSubmit;
  event.timestamp_ns = xMonoNs() - 2400;
  for (unsigned round = 0; round < 100; ++round) {
    for (unsigned writer = 0; writer < 24; ++writer) {
      event.thread_id = 1 + 16 * writer;
      ++event.timestamp_ns;
      ++event.subject;
      ctx.sink->record(ctx.sink, &event);
    }
  }
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.done_calls == 1; }));
  ASSERT_EQ(g_state.last_error, 0);
  EXPECT_EQ(g_state.info.overwritten, 0u);
  ASSERT_EQ(g_state.records.size(), 2400u);
  for (size_t i = 0; i < g_state.records.size(); ++i)
    EXPECT_EQ(g_state.records[i].subject, i + 1);
}

TEST_F(FlightRecorderTest, ConcurrentWritersAndSnapshots) {
  constexpr int      kWriters   = 4;
  constexpr int      kWrites    = 500;
  constexpr int      kSnapshots = 20;
  constexpr uint64_t kMask      = 0xA5A5A5A5A5A5A5A5ull;

  // Start the lazy exporter before any writer can exit. Keep the empty
  // snapshot frozen until every writer has published its first event.
  g_state.block_first = true;
  ASSERT_NE(open(2, 1.0), nullptr);
  ASSERT_EQ(snapshot(), 0);
  ASSERT_TRUE(wait_state([] { return g_state.calls == 1; }));

  std::thread snapshotter([&] {
    ASSERT_TRUE(wait_state([] { return g_state.done_calls == 1; }));
    EXPECT_EQ(g_state.last_error, 0);
    EXPECT_TRUE(g_state.records.empty());
    for (int i = 1; i < kSnapshots; ++i) {
      ASSERT_EQ(snapshot(), 0);
      ASSERT_TRUE(wait_state([i] { return g_state.done_calls == i + 1; }));
      EXPECT_EQ(g_state.last_error, 0);
      EXPECT_FALSE(g_state.records.empty());
      EXPECT_EQ(g_state.records.size(), g_state.info.records);
      for (const auto &record : g_state.records)
        EXPECT_EQ(record.value, record.subject ^ kMask);
    }
  });

  xTraceContext base = native_context();
  xTraceRetain(base);
  std::atomic<int>         started{0};
  std::vector<std::thread> writers;
  for (int t = 0; t < kWriters; ++t) {
    writers.emplace_back([&, t]() {
      xTraceRetain(base);
      for (uint64_t i = 0; i < kWrites; ++i) {
        const uint64_t subject = static_cast<uint64_t>(t) * 10000 + i;
        emit(base, subject, subject ^ kMask);
        if (i == 0 && ++started == kWriters) release_encode();
      }
      xTraceRelease(base);
    });
  }
  for (auto &writer : writers)
    writer.join();
  snapshotter.join();
  xTraceRelease(base);

  EXPECT_EQ(flush(true), 0);
  const auto stats = xFlightRecorderGetStats(recorder_);
  EXPECT_EQ(stats.recorded + stats.dropped, kWriters * kWrites);
  EXPECT_EQ(stats.snapshots, kSnapshots);
  // A timed-out snapshotter can leave a completion callback in flight.
  std::lock_guard<std::mutex> lock(g_mutex);
  EXPECT_EQ(g_state.done_calls, kSnapshots);
}

#endif // X_TRACING
