/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/tracing/flight_recorder.h>

#if X_TRACING && !defined(_WIN32)
#include <dirent.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <limits>
#include <memory>
#include <sstream>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

#include <xpp/event.h>
#include <xpp/http/server.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/runtime.h>
#include <xpp/service.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task.h>
#include <xpp/test.h>
#include <xpp/test/runtime.h>
#include <xpp/tracing.h>
#include <xpp/vec.h>

#include <x/base/time.h>
#include <x/base/trace.h>
#include <x/base/trace_private.h>
#include <x/json/json.h>

namespace {

namespace tr = xpp::tracing;

TEST(FlightRecorder, RegistrationAndUnsupportedBuild) {
  static_assert(std::is_copy_constructible<tr::FlightRecorder>::value, "recorder is shared");
  static_assert(sizeof(tr::FlightRecorder) == sizeof(void *), "task captures hold one handle");
  auto recorder = tr::flight_recorder();
  auto pending  = recorder.snapshot(xpp::Path()).await();
  ASSERT_TRUE(pending.is_err());
  auto built = tr::registry().with(recorder).build();
#if X_TRACING
  EXPECT_EQ(pending.unwrap_err().raw_xerrno(), xErrno_InvalidState);
  ASSERT_TRUE(built.is_ok());
  EXPECT_TRUE(tr::registry().with(recorder).build().is_err());
  EXPECT_TRUE(
    tr::registry().with(tr::flight_recorder()).with(tr::flight_recorder()).build().is_err());
  EXPECT_TRUE(tr::registry().with(tr::flight_recorder().capacity_bytes(1)).build().is_err());
  EXPECT_TRUE(tr::registry().with(tr::flight_recorder().on_slow_poll_us(2)).build().is_err());
  EXPECT_TRUE(tr::registry().with(tr::flight_recorder().sample(-0.1)).build().is_err());
  EXPECT_TRUE(tr::registry().with(tr::flight_recorder().history_ms(UINT64_MAX)).build().is_err());
  EXPECT_TRUE(
    tr::registry().with(tr::flight_recorder().post_trigger_ms(UINT64_MAX)).build().is_err());
  EXPECT_TRUE(tr::registry().with(tr::flight_recorder().cooldown_ms(UINT64_MAX)).build().is_err());
#else
  EXPECT_EQ(pending.unwrap_err().raw_xerrno(), xErrno_NotSupported);
  ASSERT_TRUE(built.is_err());
  EXPECT_EQ(built.unwrap_err().raw_xerrno(), xErrno_NotSupported);
  EXPECT_EQ(recorder.counters().recorded, 0u);
#endif
}

#if X_TRACING && !defined(_WIN32)

using Json = std::unique_ptr<xJson, decltype(&xJsonFree)>;

Json read_json(const std::string &path) {
  std::ifstream      file(path, std::ios::binary);
  std::ostringstream data;
  data << file.rdbuf();
  std::string input = data.str();
  return Json(xJsonParseCopy(input.data(), input.size()), xJsonFree);
}

class FlightOutput : public xpp::test::Fixture {
protected:
  void set_up() override {
    auto scratch = xpp::test::temp_dir();
    REQUIRE(scratch) << scratch.unwrap_err();
    std::string name = std::string(scratch->to_c_string().unwrap().c_str()) + "/xpp-flight-XXXXXX";
    ASSERT_NE(mkdtemp(&name[0]), nullptr);
    directory = name;
    path      = name + "/snapshot.json";
  }

  std::vector<std::string> files() const {
    std::vector<std::string> result;
    DIR                     *dir = opendir(directory.c_str());
    if (dir) {
      while (dirent *item = readdir(dir)) {
        const std::string name(item->d_name);
        if (name != "." && name != "..") result.push_back(directory + "/" + name);
      }
      closedir(dir);
    }
    return result;
  }

  void tear_down() override {
    if (directory.empty()) return;
    for (const auto &file : files())
      std::remove(file.c_str());
    EXPECT_EQ(rmdir(directory.c_str()), 0);
  }

  std::string directory, path;
};

TEST_F(FlightOutput, SnapshotBoundaryIsEagerAndIndependentFromTheDeliveryQueue) {
  auto recorder = tr::flight_recorder();
  auto copy     = recorder;
  auto metrics  = tr::metrics();
  auto built    = tr::registry().with(metrics).with(recorder).build();
  ASSERT_TRUE(built.is_ok());
  auto sub     = std::move(built).unwrap();
  auto context = sub.native_context();
  ASSERT_NE(context.sink, nullptr);
  context.task_id = UINT64_MAX;
  xTraceRecordAt(context, xTraceKind_TaskSubmit, UINT64_MAX, 0);
  xTraceRecordAt(context, xTraceKind_TaskPollBegin, UINT64_MAX, 0);
  auto wait = copy.snapshot(xpp::PathBuf(path.c_str()));
  xTraceRecordAt(context, xTraceKind_TaskPollEnd, UINT64_MAX, 2);
  auto saved = wait.await();
  ASSERT_TRUE(saved.is_ok());
  EXPECT_EQ(saved.unwrap().records, 2u);
  EXPECT_EQ(saved.unwrap().bytes, 32u);
  EXPECT_EQ(saved.unwrap().trigger, xFlightTrigger_Manual);
  ASSERT_TRUE(sub.flush().await().is_ok());
  EXPECT_EQ(metrics.snapshot().runtime[xTraceKind_TaskPollEnd], 1u);
  EXPECT_EQ(recorder.counters().recorded, 3u);

  auto root = read_json(path);
  ASSERT_NE(root.get(), nullptr);
  const auto *events = xJsonObjectGet(root.get(), "traceEvents");
  ASSERT_EQ(xJsonArraySize(events), 2);
  const auto *args = xJsonObjectGet(xJsonArrayGet(events, 1), "args");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(args, "task_id")), "0xffffffffffffffff");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(args, "kind")), "task.poll.begin");
  EXPECT_EQ(xJsonInt(xJsonObjectGet(xJsonObjectGet(root.get(), "flightRecorder"), "records")), 2);

  xTraceRetain(context);
  EXPECT_TRUE(sub.close().await().is_ok());
  xTraceRecordAt(context, xTraceKind_TaskFinish, 7, 0);
  xTraceRelease(context);
  EXPECT_EQ(copy.counters().recorded, 3u);
  EXPECT_TRUE(copy.snapshot(path.c_str()).await().is_err());
}

TEST_F(FlightOutput, DroppingWaitKeepsExportAndFailuresCanBeRetried) {
  auto recorder = tr::flight_recorder();
  auto built    = tr::registry().with(recorder).build();
  ASSERT_TRUE(built.is_ok());
  auto sub = std::move(built).unwrap();
  EXPECT_TRUE(recorder.snapshot(xpp::Path("bad\0path", 8)).await().is_err());
  EXPECT_TRUE(recorder.snapshot(directory.c_str()).await().is_err());
  EXPECT_EQ(recorder.counters().errors, 1u);
  xTraceRecordAt(sub.native_context(), xTraceKind_WorkBegin, 1, 0);
  recorder.snapshot(path.c_str());
  ASSERT_TRUE(sub.close().await().is_ok());
  EXPECT_EQ(recorder.counters().snapshots, 1u);
  EXPECT_NE(read_json(path).get(), nullptr);
  EXPECT_EQ(files().size(), 1u);
}

TEST_F(FlightOutput, SharedRuntimeTasksCarryParentsAndBudgets) {
  auto recorder = tr::flight_recorder();
  auto built    = tr::registry().with(recorder).build();
  ASSERT_TRUE(built.is_ok());
  auto         sub = std::move(built).unwrap();
  auto runtime = xpp::Runtime::builder().workers(2).subscriber(sub).build().expect("runtime setup");
  runtime.block_on([] {
    return xpp::task::scope([](xpp::task::Scope group) {
      group.spawn([] { return xpp::task::yield_now(); }).detach();
      group
        .spawn_local([] {
          xpp::PromiseContext cx;
          while (cx.consume_budget()) {}
          EXPECT_FALSE(cx.has_budget());
        })
        .detach();
    });
  });
  ASSERT_TRUE(recorder.snapshot(path.c_str()).await().is_ok());
  auto root = read_json(path);
  ASSERT_NE(root.get(), nullptr);
  const auto *events   = xJsonObjectGet(root.get(), "traceEvents");
  int         children = 0, budgets = 0;
  for (int i = 0; i < xJsonArraySize(events); ++i) {
    const auto       *args = xJsonObjectGet(xJsonArrayGet(events, i), "args");
    const std::string kind = xJsonString(xJsonObjectGet(args, "kind"));
    if (kind == "task.submit" && xJsonInt(xJsonObjectGet(args, "value"))) ++children;
    if (kind == "task.budget.exhausted") ++budgets;
  }
  EXPECT_GE(children, 2);
  EXPECT_EQ(budgets, 1);
}

uint64_t read_id(const xJson *args, const char *key) {
  const char *value = xJsonString(xJsonObjectGet(args, key));
  EXPECT_NE(value, nullptr) << key;
  return value ? std::strtoull(value, nullptr, 16) : 0;
}

TEST_F(FlightOutput, BlockingJobsCarryParentsThroughExecutionAndQueuedCancellation) {
  auto recorder = tr::flight_recorder();
  auto built    = tr::registry().with(recorder).build();
  ASSERT_TRUE(built.is_ok());
  std::promise<void> started, release;
  auto               entered = started.get_future();
  auto               gate    = release.get_future();
  xTraceContext      parent{};
  auto               runtime = xpp::Runtime::builder()
                   .workers(3)
                   .blocking_threads(1)
                   .blocking_queue_capacity(64)
                   .subscriber(built.unwrap())
                   .build()
                   .expect("runtime setup");
  auto               running = runtime.block_on([&] {
    auto span = tr::span("root").in_scope([] { return tr::span("parent"); });
    return span.in_scope([&] {
      parent = xTraceCurrent();
      return xpp::spawn_blocking([&] {
        started.set_value();
        EXPECT_EQ(gate.wait_for(std::chrono::seconds(10)), std::future_status::ready);
        EXPECT_EQ(tr::current_span().id(), parent.span_id);
        EXPECT_EQ(xTraceCurrent().trace_id, parent.trace_id);
        EXPECT_EQ(xTraceCurrent().task_id, parent.task_id);
        return 42;
      });
    });
  });

  if (entered.wait_for(std::chrono::seconds(5)) != std::future_status::ready) {
    release.set_value();
    FAIL() << "blocking worker did not start";
  }
  auto queued = runtime.spawn_blocking([] { ADD_FAILURE() << "cancelled work ran"; });
  queued.cancel();
  auto cancelled = queued.join().into_result().await();
  release.set_value();
  EXPECT_EQ(running.join().await(), 42);
  ASSERT_TRUE(cancelled.is_err());
  EXPECT_EQ(cancelled.unwrap_err(), xpp::AsyncError::Cancelled);
  ASSERT_NE(parent.task_id, 0u);
  ASSERT_NE(parent.span_id, 0u);
  ASSERT_NE(parent.trace_id, parent.span_id);

  ASSERT_TRUE(recorder.snapshot(path.c_str()).await().is_ok());
  auto root = read_json(path);
  ASSERT_NE(root.get(), nullptr);
  xpp::Vec<const xJson *> work;
  auto                   *events = xJsonObjectGet(root.get(), "traceEvents");
  for (int i = 0; i < xJsonArraySize(events); ++i) {
    auto       *args = xJsonObjectGet(xJsonArrayGet(events, i), "args");
    const char *kind = xJsonString(xJsonObjectGet(args, "kind"));
    if (kind && std::strncmp(kind, "work.", 5) == 0) work.push(args);
  }

  const char *kinds[] = {"work.submit",  "work.begin", "work.submit",
                         "work.publish", "work.end",   "work.publish"};
  ASSERT_EQ(work.len(), sizeof(kinds) / sizeof(*kinds));
  const auto running_id = read_id(work[0], "subject");
  const auto queued_id  = read_id(work[2], "subject");
  EXPECT_NE(running_id, 0u);
  EXPECT_NE(queued_id, 0u);
  EXPECT_NE(running_id, queued_id);
  EXPECT_NE(read_id(work[0], "thread_id"), read_id(work[1], "thread_id"));
  EXPECT_EQ(read_id(work[1], "thread_id"), read_id(work[4], "thread_id"));
  for (size_t i = 0; i < work.len(); ++i) {
    const bool withdrawn = i == 2 || i == 3;
    EXPECT_STREQ(xJsonString(xJsonObjectGet(work[i], "kind")), kinds[i]);
    EXPECT_EQ(read_id(work[i], "subject"), withdrawn ? queued_id : running_id);
    EXPECT_EQ(read_id(work[i], "task_id"), withdrawn ? 0u : parent.task_id);
    EXPECT_EQ(read_id(work[i], "trace_id"), withdrawn ? 0u : parent.trace_id);
    EXPECT_EQ(read_id(work[i], "span_id"), withdrawn ? 0u : parent.span_id);
  }
}

TEST_F(FlightOutput, ServiceQueueAndRetryShareOneRecordedCall) {
  auto               recorder = tr::flight_recorder();
  auto               metrics  = tr::metrics();
  auto               sub      = tr::registry().with(metrics).with(recorder).build().unwrap();
  xpp::test::Runtime rt(sub);
  auto               policy = xpp::ServicePolicy().concurrency_limit(1).buffer(1).timeout(50);
  auto               hold   = rt.spawn(policy.wrap([] { return xpp::after(3); }));
  rt.run_until_idle();
  int  attempts = 0;
  auto run      = policy
               .wrap([&]() -> xpp::Result<int, int> {
                 if (++attempts == 1) return xpp::err(5);
                 return xpp::ok(42);
               })
               .retry(1, 2, [](int e) { return e == 5; });
  auto queued = rt.spawn(run);
  rt.advance(5);
  ASSERT_TRUE(hold.is_finished());
  ASSERT_TRUE(queued.is_finished());
  EXPECT_EQ(queued.join().await().unwrap(), 42);
  ASSERT_TRUE(recorder.snapshot(path.c_str()).await());
  ASSERT_TRUE(sub.flush().await());
  auto counts = metrics.snapshot();
  EXPECT_EQ(counts.runtime[xTraceKind_ServiceBegin], 2u);
  EXPECT_EQ(counts.runtime[xTraceKind_ServiceQueue], 1u);
  EXPECT_EQ(counts.runtime[xTraceKind_ServiceAdmit], 3u);
  EXPECT_EQ(counts.runtime[xTraceKind_ServiceRetry], 1u);
  EXPECT_EQ(counts.runtime[xTraceKind_ServiceEnd], 2u);

  auto root = read_json(path);
  ASSERT_NE(root.get(), nullptr);
  const auto *events = xJsonObjectGet(root.get(), "traceEvents");
  const char *id     = nullptr;
  const char *task   = nullptr;
  for (int i = 0; i < xJsonArraySize(events); ++i) {
    auto *args = xJsonObjectGet(xJsonArrayGet(events, i), "args");
    if (std::strcmp(xJsonString(xJsonObjectGet(args, "kind")), "service.queue") == 0) {
      id   = xJsonString(xJsonObjectGet(args, "subject"));
      task = xJsonString(xJsonObjectGet(args, "task_id"));
    }
  }
  ASSERT_NE(id, nullptr);
  ASSERT_NE(task, nullptr);
  EXPECT_STRNE(id, "0x0");
  const char *kinds[]  = {"service.begin", "service.queue", "service.admit",
                          "service.retry", "service.admit", "service.end"};
  const int   values[] = {50, 1, 1, 2, 2, 0};
  size_t      index    = 0;
  for (int i = 0; i < xJsonArraySize(events); ++i) {
    auto *args    = xJsonObjectGet(xJsonArrayGet(events, i), "args");
    auto *subject = xJsonString(xJsonObjectGet(args, "subject"));
    if (!subject || std::strcmp(id, subject) != 0) continue;
    ASSERT_LT(index, sizeof(kinds) / sizeof(*kinds));
    EXPECT_STREQ(xJsonString(xJsonObjectGet(args, "kind")), kinds[index]);
    EXPECT_EQ(xJsonInt(xJsonObjectGet(args, "value")), values[index]);
    EXPECT_STREQ(task, xJsonString(xJsonObjectGet(args, "task_id")));
    ++index;
  }
  EXPECT_EQ(index, sizeof(kinds) / sizeof(*kinds));
}

TEST_F(FlightOutput, SampledHistoryDoesNotSuppressOtherLayers) {
  auto metrics  = tr::metrics();
  auto recorder = tr::flight_recorder().sample(0.5);
  auto built    = tr::registry().with(recorder).with(metrics).build();
  ASSERT_TRUE(built.is_ok());
  auto     sub      = std::move(built).unwrap();
  auto     context  = sub.native_context();
  uint64_t expected = 0;
  for (uint64_t id = 1; id <= 128; ++id) {
    context.trace_id = id;
    context.task_id  = id + 1000;
    xTraceRecordAt(context, xTraceKind_TaskSubmit, id, 0);
    xTraceRecordAt(context, xTraceKind_WorkerQueue, 1, id);
    xTraceRecordAt(context, xTraceKind_TaskBudgetExhausted, context.task_id, 0);
    xTraceRecordAt(context, xTraceKind_TaskFinish, id, 0);
    if (xTraceSample(id, 0.5)) expected += 4;
  }
  ASSERT_TRUE(sub.close().await().is_ok());
  EXPECT_EQ(recorder.counters().recorded, expected);
  EXPECT_EQ(metrics.snapshot().runtime[xTraceKind_TaskSubmit], 128u);
  EXPECT_EQ(metrics.snapshot().runtime[xTraceKind_TaskFinish], 128u);
  EXPECT_EQ(metrics.snapshot().runtime[xTraceKind_WorkerQueue], 0u);
  EXPECT_EQ(metrics.snapshot().runtime[xTraceKind_TaskBudgetExhausted], 0u);
}

TEST_F(FlightOutput, RegistryCapsSamplingAndClosingHistoryKeepsLiveLayers) {
  auto recorder = tr::flight_recorder();
  auto metrics  = tr::metrics();
  auto built    = tr::registry().with(recorder).with(metrics).sample(0.25).build();
  ASSERT_TRUE(built);
  auto     sub      = std::move(built).unwrap();
  auto     ctx      = sub.native_context();
  uint64_t expected = 0;
  for (uint64_t i = 1; i <= 128; ++i) {
    xTraceRecordAt(ctx, xTraceKind_WorkBegin, i, 0);
    if (xTraceSample(i, 0.25)) ++expected;
  }
  auto saved = recorder.snapshot(path.c_str()).await();
  ASSERT_TRUE(saved);
  EXPECT_EQ(saved.unwrap().records, expected);
  EXPECT_DOUBLE_EQ(saved.unwrap().sample_rate, 0.25);
  ASSERT_TRUE(recorder.close().await());
  for (uint64_t i = 1; i <= 128; ++i)
    xTraceRecordAt(ctx, xTraceKind_WorkEnd, i, 0);
  ASSERT_TRUE(sub.close().await());
  EXPECT_EQ(recorder.counters().recorded, expected);
  EXPECT_EQ(metrics.snapshot().runtime[xTraceKind_WorkEnd], expected);
}

#if XPP_HAS_COROUTINES
xpp::Promise<xpp::io::Result<tr::SnapshotInfo>> save_from_worker(tr::FlightRecorder recorder,
                                                                 xpp::PathBuf       path) {
  co_return co_await recorder.snapshot(std::move(path));
}

TEST_F(FlightOutput, SnapshotFromAnActiveCoroutine) {
  auto recorder = tr::flight_recorder();
  auto built    = tr::registry().with(recorder).build();
  ASSERT_TRUE(built);
  auto         sub = std::move(built).unwrap();
  auto runtime = xpp::Runtime::builder().workers(1).subscriber(sub).build().expect("runtime setup");
  auto         job   = runtime.spawn(save_from_worker, recorder, xpp::PathBuf(path.c_str()));
  auto         saved = job.join().await();
  ASSERT_TRUE(saved);
  EXPECT_GT(saved.unwrap().records, 0u);
  ASSERT_TRUE(sub.close().await());
}
#endif

// Supply producer timestamps directly to exercise age cuts and exact
// thresholds without any assumptions about wall-clock scheduling.
void put(xTraceContext context, xTraceKind kind, uint64_t at, uint64_t subject,
         uint64_t value = 0) {
  xTraceRecord record{};
  record.timestamp_ns = at;
  record.thread_id    = xTraceThreadId();
  record.kind         = kind;
  record.subject      = subject;
  record.value        = value;
  context.sink->record(context.sink, &record);
}

TEST_F(FlightOutput, TimedTriggerClipsHistoryAndCoalescesBursts) {
  auto recorder = tr::flight_recorder()
                    .directory(directory.c_str())
                    .on_slow_poll_us(100)
                    .history_ms(10)
                    .cooldown_ms(60000);
  auto built = tr::registry().with(recorder).build();
  ASSERT_TRUE(built.is_ok());
  auto           sub = std::move(built).unwrap();
  auto           ctx = sub.native_context();
  const uint64_t now = xMonoNs();
  put(ctx, xTraceKind_TaskEnqueue, now - 11000000, 75);
  put(ctx, xTraceKind_TaskPollBegin, now - 100000, 75);
  put(ctx, xTraceKind_TaskPollEnd, now, 75);
  ASSERT_TRUE(recorder.flush().await().is_ok());
  put(ctx, xTraceKind_TaskPollBegin, now, 76);
  put(ctx, xTraceKind_TaskPollEnd, now + 200000, 76);
  ASSERT_TRUE(sub.close().await().is_ok());
  EXPECT_EQ(recorder.counters().suppressed, 1u);
  auto paths = files();
  ASSERT_EQ(paths.size(), 1u);
  auto root = read_json(paths.front());
  ASSERT_NE(root.get(), nullptr);
  const auto *meta = xJsonObjectGet(root.get(), "flightRecorder");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(meta, "trigger")), "slow_poll");
  EXPECT_EQ(xJsonInt(xJsonObjectGet(meta, "duration_ns")), 100000);
  EXPECT_EQ(xJsonInt(xJsonObjectGet(meta, "end_ns")), xJsonInt(xJsonObjectGet(meta, "trigger_ns")));
  EXPECT_EQ(xJsonInt(xJsonObjectGet(meta, "records")), 2);
}

TEST_F(FlightOutput, IndependentRequestsRetainOnlyRecentAutomaticFiles) {
  auto recorder = tr::flight_recorder()
                    .directory(directory.c_str())
                    .on_slow_request_ms(5)
                    .max_files(2)
                    .cooldown_ms(0);
  auto built = tr::registry().with(recorder).build();
  ASSERT_TRUE(built.is_ok());
  auto sub = std::move(built).unwrap();
  auto ctx = sub.native_context();
  ASSERT_TRUE(recorder.snapshot(path.c_str()).await().is_ok());
  for (uint64_t i = 1; i <= 3; ++i) {
    const uint64_t now = xMonoNs();
    put(ctx, xTraceKind_HttpResponseBegin, now - 6000000, i);
    put(ctx, xTraceKind_HttpRequestBegin, now - 1000000, i);
    put(ctx, xTraceKind_HttpRequestEnd, now, i);
    put(ctx, xTraceKind_HttpResponseEnd, now, i, 200);
    ASSERT_TRUE(sub.flush().await().is_ok());
  }
  ASSERT_TRUE(sub.close().await().is_ok());
  EXPECT_EQ(recorder.counters().snapshots, 4u);
  auto paths = files();
  ASSERT_EQ(paths.size(), 3u);
  EXPECT_NE(read_json(path).get(), nullptr);
  for (const auto &file : paths) {
    if (file == path) continue;
    auto root = read_json(file);
    ASSERT_NE(root.get(), nullptr);
    const auto *meta = xJsonObjectGet(root.get(), "flightRecorder");
    EXPECT_STREQ(xJsonString(xJsonObjectGet(meta, "trigger")), "slow_request");
    EXPECT_STRNE(xJsonString(xJsonObjectGet(meta, "subject")), "0x1");
  }
}

TEST_F(FlightOutput, ServiceThresholdCoversQueueAndExecution) {
  auto recorder      = tr::flight_recorder().directory(directory.c_str()).on_slow_request_ms(5);
  auto sub           = tr::registry().with(recorder).build().unwrap();
  auto ctx           = sub.native_context();
  const uint64_t now = xMonoNs();
  put(ctx, xTraceKind_ServiceBegin, now - 5000000, 42, 10);
  put(ctx, xTraceKind_ServiceQueue, now - 4999000, 42, 1);
  put(ctx, xTraceKind_ServiceAdmit, now - 1000000, 42, 1);
  put(ctx, xTraceKind_ServiceEnd, now, 42);
  ASSERT_TRUE(sub.close().await());
  auto paths = files();
  ASSERT_EQ(paths.size(), 1u);
  auto root = read_json(paths.front());
  ASSERT_NE(root.get(), nullptr);
  const auto *meta = xJsonObjectGet(root.get(), "flightRecorder");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(meta, "trigger")), "slow_request");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(meta, "subject")), "0x2a");
  EXPECT_EQ(xJsonInt(xJsonObjectGet(meta, "duration_ns")), 5000000);
}

TEST_F(FlightOutput, DelayedTriggerUsesItsDeadlineEvenWhenTheExporterStartsLate) {
  auto recorder = tr::flight_recorder()
                    .directory(directory.c_str())
                    .on_late_timer_us(100)
                    .post_trigger_ms(2);
  auto built = tr::registry().with(recorder).build();
  ASSERT_TRUE(built);
  auto sub = std::move(built).unwrap();
  auto ctx = sub.native_context();
  // A producer can be delayed after timestamping its trigger. Both later
  // events have already arrived when the recorder sees the timer.
  const uint64_t at = xMonoNs() - 5000000;
  put(ctx, xTraceKind_WorkBegin, at + 2000000, 1);
  put(ctx, xTraceKind_WorkEnd, at + 2000001, 1);
  put(ctx, xTraceKind_TimerFire, at, 2, 100000);
  ASSERT_TRUE(recorder.flush().await());
  const auto paths = files();
  ASSERT_EQ(paths.size(), 1u);
  auto root = read_json(paths.front());
  ASSERT_TRUE(root);
  const auto *meta = xJsonObjectGet(root.get(), "flightRecorder");
  EXPECT_EQ(xJsonInt(xJsonObjectGet(meta, "end_ns")), static_cast<int64_t>(at + 2000000));
  EXPECT_EQ(xJsonInt(xJsonObjectGet(meta, "records")), 2);
  const auto *events = xJsonObjectGet(root.get(), "traceEvents");
  ASSERT_EQ(xJsonArraySize(events), 2);
  EXPECT_STREQ(xJsonString(xJsonObjectGet(xJsonArrayGet(events, 0), "name")), "timer.fire");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(xJsonArrayGet(events, 1), "name")), "work.begin");
}

TEST_F(FlightOutput, SlowResponseTriggersOnTheServingWorker) {
  auto recorder = tr::flight_recorder().directory(directory.c_str()).on_slow_request_ms(1);
  auto built    = tr::registry().with(recorder).build();
  ASSERT_TRUE(built);
  auto           sub = std::move(built).unwrap();
  auto runtime = xpp::Runtime::builder().workers(2).subscriber(sub).build().expect("runtime setup");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           bound = xpp::net::TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(bound);
  auto listener = std::move(bound).unwrap();
  auto address  = listener.local_addr();
  ASSERT_TRUE(address);
  xpp::sync::CancellationToken stop;
  xpp::http::ServeOptions      options;
  options.shutdown = stop.cancelled();
  auto service     = xpp::http::serve(
    std::move(listener), runtime.executors(),
    [] {
      return xpp::http::Router().route("/", [](xpp::http::Request) {
        return xpp::after(5).then([] {
          return xpp::http::Result<xpp::http::Response>(xpp::ok, xpp::http::Response::ok("ok"));
        });
      });
    },
    std::move(options));
  auto running = xpp::spawn_local([](xpp::Promise<xpp::http::Result<void>> job) { return job; },
                                  std::move(service));
  auto client  = xpp::net::TcpStream::connect(address.unwrap()).await();
  ASSERT_TRUE(client);
  const char request[] = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
  ASSERT_TRUE(xpp::io::write_all(client.unwrap(), request, sizeof(request) - 1).await());
  auto reply = xpp::timeout(5000, xpp::io::read_all(client.unwrap())).await();
  stop.cancel();
  EXPECT_TRUE(running.join().await());
  ASSERT_TRUE(reply && reply.unwrap());
  ASSERT_TRUE(sub.close().await());
  const auto paths = files();
  ASSERT_EQ(paths.size(), 1u);
  auto root = read_json(paths.front());
  ASSERT_TRUE(root);
  const auto *meta = xJsonObjectGet(root.get(), "flightRecorder");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(meta, "trigger")), "slow_request");
  EXPECT_GE(xJsonInt(xJsonObjectGet(meta, "duration_ns")), 1000000);
}

TEST_F(FlightOutput, LateTimerIncludesPostTriggerActivityAndCloseEndsWindow) {
  auto recorder = tr::flight_recorder()
                    .directory(directory.c_str())
                    .on_late_timer_us(1000)
                    .post_trigger_ms(60000);
  auto built = tr::registry().with(recorder).build();
  ASSERT_TRUE(built.is_ok());
  auto sub = std::move(built).unwrap();
  {
    xpp::test::Runtime runtime(sub);
    auto               job = runtime.spawn([] { return xpp::after(2); });
    runtime.run_until_idle();
    runtime.elapse(5);
    runtime.run_until_idle();
    ASSERT_TRUE(job.is_finished());
    job.join().await();
  }
  ASSERT_TRUE(recorder.counters().busy);
  auto ctx = sub.native_context();
  xTraceRecordAt(ctx, xTraceKind_WorkPublish, 0xabcd, 0);
  auto busy = recorder.snapshot(path.c_str()).await();
  ASSERT_TRUE(busy.is_err());
  EXPECT_EQ(busy.unwrap_err().raw_os_error(), EBUSY);
  ASSERT_TRUE(sub.close().await().is_ok());
  auto paths = files();
  ASSERT_EQ(paths.size(), 1u);
  auto root = read_json(paths.front());
  ASSERT_NE(root.get(), nullptr);
  const auto *meta = xJsonObjectGet(root.get(), "flightRecorder");
  EXPECT_STREQ(xJsonString(xJsonObjectGet(meta, "trigger")), "late_timer");
  EXPECT_EQ(xJsonInt(xJsonObjectGet(meta, "duration_ns")), 3000000);
  auto *events = xJsonObjectGet(root.get(), "traceEvents");
  auto *last   = xJsonArrayGet(events, xJsonArraySize(events) - 1);
  EXPECT_STREQ(xJsonString(xJsonObjectGet(xJsonObjectGet(last, "args"), "subject")), "0xabcd");
}

#endif

} // namespace
