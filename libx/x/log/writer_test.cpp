/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * writer_test.cpp - Bounded asynchronous structured-output writer tests
 */

#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <fstream>
#include <limits>
#include <mutex>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include <xpp/test.h>

#include <x/log/writer.h>

namespace {

std::chrono::milliseconds ms(int count) {
  return std::chrono::milliseconds(count);
}

unsigned next_serial() {
  static std::atomic<unsigned> serial(0);
  return serial.fetch_add(1) + 1;
}

std::string temp_path(const std::string &name, const std::string &suffix = "") {
  std::ostringstream oss;
  auto               scratch = xpp::test::temp_dir();
  if (!scratch) {
    ADD_FAILURE() << "create scratch directory: " << scratch.unwrap_err();
    return {};
  }
  oss << scratch->to_c_string().unwrap().c_str() << "/" << name << "-"
      << static_cast<long>(getpid()) << "-" << next_serial() << suffix;
  return oss.str();
}

struct TempFile {
  std::string path;

  explicit TempFile(const char *name) : path(temp_path(name)) {
    cleanup();
  }

  ~TempFile() {
    cleanup();
  }

  TempFile(const TempFile &)            = delete;
  TempFile &operator=(const TempFile &) = delete;

  void cleanup() {
    std::remove(path.c_str());
    for (unsigned i = 1; i <= 12; i++) {
      std::remove((path + "." + std::to_string(i)).c_str());
    }
  }
};

std::string read_file(const std::string &path) {
  std::ifstream      input(path, std::ios::binary);
  std::ostringstream out;
  out << input.rdbuf();
  return out.str();
}

xLogWriterOptions options_for(const std::string &path, size_t records, size_t bytes) {
  xLogWriterOptions options = {};
  options.path              = path.c_str();
  options.max_records       = records;
  options.max_bytes         = bytes;
  return options;
}

struct FlushProbe {
  std::mutex              mutex;
  std::condition_variable cv;
  int                     calls = 0;
  int                     error = -1;

  void record(int result) {
    std::lock_guard<std::mutex> lock(mutex);
    calls++;
    error = result;
    cv.notify_all();
  }

  bool wait_for_calls(int wanted, int timeout_ms = 5000) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, ms(timeout_ms), [this, wanted] { return calls >= wanted; });
  }

  int count() {
    std::lock_guard<std::mutex> lock(mutex);
    return calls;
  }

  int last_error() {
    std::lock_guard<std::mutex> lock(mutex);
    return error;
  }
};

void probe_cb(void *context, int error) {
  static_cast<FlushProbe *>(context)->record(error);
}

struct Payload {
  explicit Payload(const std::string &text) : bytes(text), drops(0) {}

  std::string      bytes;
  std::atomic<int> drops;
};

int encode_plain(void *payload, const char **bytes, size_t *length) {
  Payload *p = static_cast<Payload *>(payload);
  *bytes     = p->bytes.data();
  *length    = p->bytes.size();
  return 0;
}

void drop_plain(void *payload) {
  static_cast<Payload *>(payload)->drops.fetch_add(1);
}

bool push_plain(xLogWriter writer, Payload *payload, bool priority, size_t size_bytes) {
  return xLogWriterPush(writer, priority, size_bytes, payload, encode_plain, drop_plain);
}

struct ControlledPayload {
  explicit ControlledPayload(const std::string &text) : bytes(text), drops(0) {}

  bool wait_started(int timeout_ms = 5000) {
    std::unique_lock<std::mutex> lock(started_mutex);
    return started_cv.wait_for(lock, ms(timeout_ms), [this] { return started >= 1; });
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(gate_mutex);
      released = true;
    }
    gate_cv.notify_all();
  }

  std::mutex              gate_mutex;
  std::condition_variable gate_cv;
  bool                    released = false;

  std::mutex              started_mutex;
  std::condition_variable started_cv;
  int                     started = 0;

  std::string      bytes;
  std::atomic<int> drops;
};

int encode_controlled(void *payload, const char **bytes, size_t *length) {
  ControlledPayload *p = static_cast<ControlledPayload *>(payload);
  {
    std::lock_guard<std::mutex> lock(p->started_mutex);
    p->started++;
  }
  p->started_cv.notify_all();

  std::unique_lock<std::mutex> lock(p->gate_mutex);
  p->gate_cv.wait(lock, [p] { return p->released; });
  *bytes  = p->bytes.data();
  *length = p->bytes.size();
  return 0;
}

void drop_controlled(void *payload) {
  static_cast<ControlledPayload *>(payload)->drops.fetch_add(1);
}

bool push_controlled(xLogWriter writer, ControlledPayload *payload, bool priority,
                     size_t size_bytes) {
  return xLogWriterPush(writer, priority, size_bytes, payload, encode_controlled, drop_controlled);
}

struct WaitGate {
  void wait() {
    std::unique_lock<std::mutex> lock(mutex);
    cv.wait(lock, [this] { return open; });
  }

  bool wait_for(int wanted, int timeout_ms = 5000) {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, ms(timeout_ms), [this, wanted] { return arrived >= wanted; });
  }

  void arrive_and_wait() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      arrived++;
    }
    cv.notify_all();
    wait();
  }

  void arrive() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      arrived++;
    }
    cv.notify_all();
  }

  void release() {
    {
      std::lock_guard<std::mutex> lock(mutex);
      open = true;
    }
    cv.notify_all();
  }

  std::mutex              mutex;
  std::condition_variable cv;
  int                     arrived = 0;
  bool                    open    = false;
};

struct ReentrantDropPayload {
  xLogWriter         writer;
  std::string        bytes;
  ControlledPayload *nested;

  std::mutex              mutex;
  std::condition_variable cv;
  int                     drops            = 0;
  int                     nested_result    = -1;
  size_t                  observed_pending = 0;

  bool wait_dropped() {
    std::unique_lock<std::mutex> lock(mutex);
    return cv.wait_for(lock, ms(5000), [this] { return drops >= 1; });
  }
};

void drop_reentrant(void *payload) {
  ReentrantDropPayload *p      = static_cast<ReentrantDropPayload *>(payload);
  xLogWriterStats       before = xLogWriterGetStats(p->writer);
  bool admitted = push_controlled(p->writer, p->nested, true, p->nested->bytes.size());
  {
    std::lock_guard<std::mutex> lock(p->mutex);
    p->drops++;
    p->nested_result    = admitted ? 1 : 0;
    p->observed_pending = before.pending_records;
  }
  p->cv.notify_all();
}

struct ReadbackProbe {
  std::string path;
  FlushProbe  probe;
  std::string observed;
};

void readback_cb(void *context, int error) {
  ReadbackProbe *p        = static_cast<ReadbackProbe *>(context);
  std::string    observed = read_file(p->path);
  {
    std::lock_guard<std::mutex> lock(p->probe.mutex);
    p->observed = observed;
  }
  p->probe.record(error);
}

struct SelfDestroyContext {
  xLogWriter writer = nullptr;
  FlushProbe probe;
};

void self_destroy_cb(void *context, int error) {
  SelfDestroyContext *ctx = static_cast<SelfDestroyContext *>(context);
  xLogWriterDestroy(ctx->writer);
  ctx->probe.record(error);
}

int encode_fail(void *payload, const char **bytes, size_t *length) {
  Payload *p = static_cast<Payload *>(payload);
  p->bytes.clear();
  *bytes  = nullptr;
  *length = 0;
  return EIO;
}

} // namespace

TEST(WriterTest, ConfigRejectsMalformedOptions) {
  TempFile          file("config");
  xLogWriterOptions options = options_for(file.path, 8, 1024);
  xLogWriter        writer  = nullptr;

  EXPECT_EQ(xLogWriterOpen(nullptr, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);
  EXPECT_EQ(xLogWriterOpen(&options, nullptr), EINVAL);

  options = options_for(file.path, 0, 1024);
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options = options_for(file.path, 8, 0);
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options                 = options_for(file.path, 8, 1024);
  options.reserve_records = 9;
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options               = options_for(file.path, 8, 1024);
  options.reserve_bytes = 1025;
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options              = options_for(file.path, 8, 1024);
  options.rotate_bytes = 64;
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options              = options_for(file.path, 8, 1024);
  options.rotate_files = 2;
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options              = options_for(file.path, 8, 1024);
  options.json_array   = true;
  options.rotate_bytes = 64;
  options.rotate_files = 2;
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options            = options_for(file.path, 8, 1024);
  options.json_array = true;
  options.path       = nullptr;
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);

  options      = options_for(file.path, 8, 1024);
  options.path = "";
  EXPECT_EQ(xLogWriterOpen(&options, &writer), EINVAL);
  EXPECT_EQ(writer, nullptr);
}

TEST(WriterTest, OpenReportsIoErrorAndAppendsToExistingLog) {
  const std::string missing         = temp_path("missing-directory") + "/file";
  xLogWriterOptions missing_options = options_for(missing, 8, 1024);
  xLogWriter        writer          = nullptr;
  EXPECT_EQ(xLogWriterOpen(&missing_options, &writer), ENOENT);
  EXPECT_EQ(writer, nullptr);

  TempFile file("append");
  {
    std::ofstream out(file.path);
    out << "existing\n";
  }

  xLogWriterOptions options = options_for(file.path, 8, 1024);
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);
  Payload payload("second");
  ASSERT_TRUE(push_plain(writer, &payload, false, payload.bytes.size()));

  FlushProbe probe;
  xLogWriterFlush(writer, probe_cb, &probe);
  ASSERT_TRUE(probe.wait_for_calls(1));
  EXPECT_EQ(probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "existing\nsecond\n");
  EXPECT_EQ(payload.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(probe.count(), 1);
}

TEST(WriterTest, CapacityReservePriorityAndFifo) {
  TempFile          file("limits");
  xLogWriterOptions options = options_for(file.path, 5, 12);
  options.reserve_records   = 2;
  options.reserve_bytes     = 4;
  xLogWriter writer         = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  ControlledPayload first("aaa");
  ASSERT_TRUE(push_controlled(writer, &first, false, first.bytes.size()));
  ASSERT_TRUE(first.wait_started());

  Payload normal0("bbb");
  Payload normal1("ccc");
  Payload normal2("dd");
  Payload normal3("e");
  EXPECT_TRUE(push_plain(writer, &normal0, false, normal0.bytes.size()));
  EXPECT_FALSE(push_plain(writer, &normal1, false, normal1.bytes.size()));
  EXPECT_TRUE(push_plain(writer, &normal2, false, normal2.bytes.size()));
  EXPECT_FALSE(push_plain(writer, &normal3, false, normal3.bytes.size()));

  Payload priority0("f");
  Payload priority1("g");
  Payload priority2("hh");
  Payload priority3("iii");
  EXPECT_TRUE(push_plain(writer, &priority0, true, priority0.bytes.size()));
  EXPECT_TRUE(push_plain(writer, &priority1, true, priority1.bytes.size()));
  EXPECT_FALSE(push_plain(writer, &priority2, true, priority2.bytes.size()));
  EXPECT_FALSE(push_plain(writer, &priority3, true, priority3.bytes.size()));

  Payload overflow("overflow");
  EXPECT_FALSE(push_plain(writer, &overflow, true, std::numeric_limits<size_t>::max()));

  EXPECT_EQ(normal0.drops.load(), 0);
  EXPECT_EQ(normal1.drops.load(), 1);
  EXPECT_EQ(normal2.drops.load(), 0);
  EXPECT_EQ(normal3.drops.load(), 1);
  EXPECT_EQ(priority0.drops.load(), 0);
  EXPECT_EQ(priority1.drops.load(), 0);
  EXPECT_EQ(priority2.drops.load(), 1);
  EXPECT_EQ(priority3.drops.load(), 1);
  EXPECT_EQ(overflow.drops.load(), 1);

  xLogWriterStats full = xLogWriterGetStats(writer);
  EXPECT_EQ(full.accepted, 5u);
  EXPECT_EQ(full.dropped, 5u);
  EXPECT_EQ(full.pending_records, 5u);
  EXPECT_EQ(full.pending_bytes, 10u);

  first.release();
  FlushProbe probe;
  xLogWriterFlush(writer, probe_cb, &probe);
  ASSERT_TRUE(probe.wait_for_calls(1));
  EXPECT_EQ(probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "aaa\nbbb\ndd\nf\ng\n");
  EXPECT_EQ(first.drops.load(), 1);
  EXPECT_EQ(normal0.drops.load(), 1);
  EXPECT_EQ(normal2.drops.load(), 1);
  EXPECT_EQ(priority0.drops.load(), 1);
  EXPECT_EQ(priority1.drops.load(), 1);
  xLogWriterStats drained = xLogWriterGetStats(writer);
  EXPECT_EQ(drained.pending_records, 0u);
  EXPECT_EQ(drained.pending_bytes, 0u);
  xLogWriterDestroy(writer);
  EXPECT_EQ(probe.count(), 1);
}

TEST(WriterTest, RecordAndByteCeilingsApplyIndependently) {
  TempFile          records_file("record-ceiling");
  xLogWriterOptions options = options_for(records_file.path, 2, 1024);
  options.reserve_records   = 0;
  xLogWriter writer         = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  ControlledPayload held("held");
  ASSERT_TRUE(push_controlled(writer, &held, false, held.bytes.size()));
  ASSERT_TRUE(held.wait_started());

  Payload second("second");
  Payload third("third");
  ASSERT_TRUE(push_plain(writer, &second, false, second.bytes.size()));
  EXPECT_FALSE(push_plain(writer, &third, false, third.bytes.size()));
  EXPECT_EQ(third.drops.load(), 1);
  EXPECT_EQ(xLogWriterGetStats(writer).pending_records, 2u);
  held.release();
  FlushProbe records_probe;
  xLogWriterFlush(writer, probe_cb, &records_probe);
  ASSERT_TRUE(records_probe.wait_for_calls(1));
  EXPECT_EQ(records_probe.last_error(), 0);
  EXPECT_EQ(read_file(records_file.path), "held\nsecond\n");
  xLogWriterDestroy(writer);

  TempFile bytes_file("byte-ceiling");
  options               = options_for(bytes_file.path, 8, 6);
  options.reserve_bytes = 0;
  writer                = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  ControlledPayload bytes_held("abcd");
  ASSERT_TRUE(push_controlled(writer, &bytes_held, false, bytes_held.bytes.size()));
  ASSERT_TRUE(bytes_held.wait_started());
  Payload bytes_fit("ef");
  Payload bytes_over("g");
  EXPECT_TRUE(push_plain(writer, &bytes_fit, false, bytes_fit.bytes.size()));
  EXPECT_FALSE(push_plain(writer, &bytes_over, false, bytes_over.bytes.size()));
  EXPECT_EQ(bytes_over.drops.load(), 1);
  bytes_held.release();
  FlushProbe bytes_probe;
  xLogWriterFlush(writer, probe_cb, &bytes_probe);
  ASSERT_TRUE(bytes_probe.wait_for_calls(1));
  EXPECT_EQ(bytes_probe.last_error(), 0);
  EXPECT_EQ(read_file(bytes_file.path), "abcd\nef\n");
  xLogWriterDestroy(writer);
}

TEST(WriterTest, FlushWaitsForEarlierEncodingButNotLaterEncoding) {
  TempFile          file("barriers");
  xLogWriterOptions options = options_for(file.path, 8, 256);
  xLogWriter        writer  = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  ControlledPayload first("first");
  ASSERT_TRUE(push_controlled(writer, &first, false, first.bytes.size()));
  ASSERT_TRUE(first.wait_started());

  FlushProbe blocked_probe;
  xLogWriterFlush(writer, probe_cb, &blocked_probe);
  EXPECT_FALSE(blocked_probe.wait_for_calls(1, 60));
  first.release();
  ASSERT_TRUE(blocked_probe.wait_for_calls(1));
  EXPECT_EQ(blocked_probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "first\n");
  EXPECT_EQ(first.drops.load(), 1);

  Payload before("before");
  ASSERT_TRUE(push_plain(writer, &before, false, before.bytes.size()));
  FlushProbe early_probe;
  xLogWriterFlush(writer, probe_cb, &early_probe);

  ControlledPayload later("later");
  ASSERT_TRUE(push_controlled(writer, &later, false, later.bytes.size()));
  ASSERT_TRUE(later.wait_started());
  ASSERT_TRUE(early_probe.wait_for_calls(1));
  EXPECT_EQ(early_probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "first\nbefore\n");
  EXPECT_EQ(before.drops.load(), 1);
  EXPECT_EQ(later.drops.load(), 0);

  later.release();
  FlushProbe tail_probe;
  xLogWriterFlush(writer, probe_cb, &tail_probe);
  ASSERT_TRUE(tail_probe.wait_for_calls(1));
  EXPECT_EQ(tail_probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "first\nbefore\nlater\n");
  EXPECT_EQ(later.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(blocked_probe.count(), 1);
  EXPECT_EQ(early_probe.count(), 1);
  EXPECT_EQ(tail_probe.count(), 1);
}

TEST(WriterTest, ConcurrentFlushAndCloseIgnoreDataCapacity) {
  for (int iteration = 0; iteration < 6; iteration++) {
    TempFile          file("concurrent");
    xLogWriterOptions options = options_for(file.path, 2, 12);
    options.reserve_records   = 1;
    options.reserve_bytes     = 4;
    xLogWriter writer         = nullptr;
    ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

    ControlledPayload blocked("abcd");
    ASSERT_TRUE(push_controlled(writer, &blocked, false, blocked.bytes.size()));
    ASSERT_TRUE(blocked.wait_started());

    Payload overflow_normal("overflow");
    EXPECT_FALSE(push_plain(writer, &overflow_normal, false, overflow_normal.bytes.size()));
    EXPECT_EQ(overflow_normal.drops.load(), 1);

    Payload priority_fill("efghijkl");
    EXPECT_TRUE(push_plain(writer, &priority_fill, true, priority_fill.bytes.size()));
    EXPECT_EQ(priority_fill.drops.load(), 0);

    const size_t             caller_count = 8;
    std::vector<FlushProbe>  probes(caller_count);
    WaitGate                 gate;
    std::vector<std::thread> callers;
    callers.reserve(caller_count);
    for (size_t i = 0; i < caller_count; i++) {
      callers.emplace_back([writer, &probes, &gate, i] {
        gate.arrive_and_wait();
        if (i < 4)
          xLogWriterClose(writer, probe_cb, &probes[i]);
        else
          xLogWriterFlush(writer, probe_cb, &probes[i]);
      });
    }
    ASSERT_TRUE(gate.wait_for(static_cast<int>(caller_count)));
    gate.release();
    for (std::thread &caller : callers)
      caller.join();

    FlushProbe after_close_probe;
    FlushProbe repeated_close_probe;
    xLogWriterClose(writer, probe_cb, &repeated_close_probe);
    xLogWriterFlush(writer, probe_cb, &after_close_probe);

    Payload closed_payload("after-close");
    EXPECT_FALSE(push_plain(writer, &closed_payload, true, closed_payload.bytes.size()));
    EXPECT_EQ(closed_payload.drops.load(), 1);

    xLogWriterStats full = xLogWriterGetStats(writer);
    EXPECT_EQ(full.accepted, 2u);
    EXPECT_EQ(full.dropped, 2u);
    EXPECT_EQ(full.pending_records, 2u);
    EXPECT_EQ(full.pending_bytes, blocked.bytes.size() + priority_fill.bytes.size());

    blocked.release();
    for (FlushProbe &probe : probes) {
      ASSERT_TRUE(probe.wait_for_calls(1));
      EXPECT_EQ(probe.last_error(), 0);
    }
    ASSERT_TRUE(after_close_probe.wait_for_calls(1));
    ASSERT_TRUE(repeated_close_probe.wait_for_calls(1));
    EXPECT_EQ(after_close_probe.last_error(), 0);
    EXPECT_EQ(repeated_close_probe.last_error(), 0);
    EXPECT_EQ(read_file(file.path), "abcd\nefghijkl\n");
    EXPECT_EQ(blocked.drops.load(), 1);
    EXPECT_EQ(priority_fill.drops.load(), 1);
    EXPECT_EQ(xLogWriterGetStats(writer).pending_records, 0u);

    xLogWriterDestroy(writer);
    for (FlushProbe &probe : probes)
      EXPECT_EQ(probe.count(), 1);
    EXPECT_EQ(after_close_probe.count(), 1);
    EXPECT_EQ(repeated_close_probe.count(), 1);
  }
}

TEST(WriterTest, CloseDrainingEarlierRecordsWaitsForEncoding) {
  TempFile          file("close-barrier");
  xLogWriterOptions options = options_for(file.path, 8, 256);
  xLogWriter        writer  = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  ControlledPayload earlier("earlier");
  ASSERT_TRUE(push_controlled(writer, &earlier, false, earlier.bytes.size()));
  ASSERT_TRUE(earlier.wait_started());

  FlushProbe probe;
  xLogWriterClose(writer, probe_cb, &probe);
  EXPECT_FALSE(probe.wait_for_calls(1, 60));

  earlier.release();
  ASSERT_TRUE(probe.wait_for_calls(1));
  EXPECT_EQ(probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "earlier\n");
  EXPECT_EQ(earlier.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(probe.count(), 1);
}

TEST(WriterTest, NullHandleIsSafe) {
  FlushProbe flush_probe;
  FlushProbe close_probe;
  xLogWriterFlush(nullptr, probe_cb, &flush_probe);
  xLogWriterClose(nullptr, probe_cb, &close_probe);
  ASSERT_TRUE(flush_probe.wait_for_calls(1));
  ASSERT_TRUE(close_probe.wait_for_calls(1));
  EXPECT_EQ(flush_probe.last_error(), EINVAL);
  EXPECT_EQ(close_probe.last_error(), EINVAL);

  Payload rejected("rejected");
  EXPECT_FALSE(xLogWriterPush(nullptr, false, 1, &rejected, encode_plain, drop_plain));
  EXPECT_EQ(rejected.drops.load(), 1);
  EXPECT_EQ(xLogWriterGetStats(nullptr).accepted, 0u);
  xLogWriterDestroy(nullptr);
}

TEST(WriterTest, DestroyFromCompletionCallbackIsFinalAndSingle) {
  for (int mode = 0; mode < 2; mode++) {
    TempFile           file(mode == 0 ? "destroy-close" : "destroy-flush");
    xLogWriterOptions  options = options_for(file.path, 8, 1024);
    SelfDestroyContext ctx;
    ASSERT_EQ(xLogWriterOpen(&options, &ctx.writer), 0);

    Payload payload("done");
    ASSERT_TRUE(push_plain(ctx.writer, &payload, false, payload.bytes.size()));
    if (mode == 0)
      xLogWriterClose(ctx.writer, self_destroy_cb, &ctx);
    else
      xLogWriterFlush(ctx.writer, self_destroy_cb, &ctx);

    ASSERT_TRUE(ctx.probe.wait_for_calls(1));
    EXPECT_EQ(ctx.probe.last_error(), 0);
    EXPECT_EQ(read_file(file.path), "done\n");
    EXPECT_EQ(payload.drops.load(), 1);
    EXPECT_EQ(ctx.probe.count(), 1);
  }
}

TEST(WriterTest, DroppedRecordDropCallbackCanReenterWriter) {
  TempFile          file("reentrant-drop");
  xLogWriterOptions options = options_for(file.path, 2, 16);
  options.reserve_records   = 1;
  xLogWriter writer         = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  ControlledPayload held("hold");
  ASSERT_TRUE(push_controlled(writer, &held, false, held.bytes.size()));
  ASSERT_TRUE(held.wait_started());

  ControlledPayload    nested("nest");
  ReentrantDropPayload outer;
  outer.writer = writer;
  outer.bytes  = "outer";
  outer.nested = &nested;
  EXPECT_FALSE(
    xLogWriterPush(writer, false, outer.bytes.size(), &outer, encode_plain, drop_reentrant));
  ASSERT_TRUE(outer.wait_dropped());
  EXPECT_EQ(outer.observed_pending, 1u);
  EXPECT_EQ(outer.nested_result, 1);
  EXPECT_EQ(nested.drops.load(), 0);

  held.release();
  ASSERT_TRUE(nested.wait_started());
  nested.release();
  FlushProbe probe;
  xLogWriterFlush(writer, probe_cb, &probe);
  ASSERT_TRUE(probe.wait_for_calls(1));
  EXPECT_EQ(probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "hold\nnest\n");
  EXPECT_EQ(held.drops.load(), 1);
  EXPECT_EQ(nested.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(probe.count(), 1);
}

TEST(WriterTest, EncoderErrorSticksToLaterBarriers) {
  TempFile          file("encoder-error");
  xLogWriterOptions options = options_for(file.path, 8, 1024);
  xLogWriter        writer  = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  Payload failing("bad");
  ASSERT_TRUE(
    xLogWriterPush(writer, false, failing.bytes.size(), &failing, encode_fail, drop_plain));
  FlushProbe first;
  xLogWriterFlush(writer, probe_cb, &first);
  ASSERT_TRUE(first.wait_for_calls(1));
  EXPECT_EQ(first.last_error(), EIO);
  EXPECT_EQ(failing.drops.load(), 1);
  EXPECT_GE(xLogWriterGetStats(writer).errors, 1u);

  Payload good("good");
  ASSERT_TRUE(push_plain(writer, &good, true, good.bytes.size()));
  FlushProbe second;
  xLogWriterFlush(writer, probe_cb, &second);
  ASSERT_TRUE(second.wait_for_calls(1));
  EXPECT_EQ(second.last_error(), EIO);
  EXPECT_EQ(good.drops.load(), 1);
  EXPECT_EQ(read_file(file.path), "good\n");
  EXPECT_GE(xLogWriterGetStats(writer).errors, 1u);
  xLogWriterDestroy(writer);
  EXPECT_EQ(first.count(), 1);
  EXPECT_EQ(second.count(), 1);
}

TEST(WriterTest, RotationNameFailureSticksToLaterBarriers) {
  TempFile file("rotation-failure");
  {
    std::ofstream out(file.path);
    out << "seed";
  }

  xLogWriterOptions options = options_for(file.path, 8, 1024);
  options.rotate_bytes      = 4;
  options.rotate_files      = 1;
  xLogWriter writer         = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);
  ASSERT_EQ(std::remove(file.path.c_str()), 0);

  Payload first("x");
  ASSERT_TRUE(push_plain(writer, &first, false, first.bytes.size()));
  FlushProbe first_probe;
  xLogWriterFlush(writer, probe_cb, &first_probe);
  ASSERT_TRUE(first_probe.wait_for_calls(1));
  int first_error = first_probe.last_error();
  EXPECT_NE(first_error, 0);
  EXPECT_EQ(first.drops.load(), 1);
  EXPECT_GE(xLogWriterGetStats(writer).errors, 1u);

  Payload second("y");
  ASSERT_TRUE(push_plain(writer, &second, false, second.bytes.size()));
  FlushProbe second_probe;
  xLogWriterFlush(writer, probe_cb, &second_probe);
  ASSERT_TRUE(second_probe.wait_for_calls(1));
  EXPECT_EQ(second_probe.last_error(), first_error);
  EXPECT_EQ(second.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(first_probe.count(), 1);
  EXPECT_EQ(second_probe.count(), 1);
}

TEST(WriterTest, JsonArrayStaysValidAcrossTwoFlushesAndClose) {
  TempFile file("json-array");
  {
    std::ofstream out(file.path);
    out << "stale content";
  }

  xLogWriterOptions options = options_for(file.path, 8, 512);
  options.json_array        = true;
  xLogWriter writer         = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);
  EXPECT_EQ(read_file(file.path), "[]");

  Payload one("{\"n\":1}");
  Payload two("{\"n\":2}");
  ASSERT_TRUE(push_plain(writer, &one, false, one.bytes.size()));
  ASSERT_TRUE(push_plain(writer, &two, false, two.bytes.size()));
  FlushProbe first;
  xLogWriterFlush(writer, probe_cb, &first);
  ASSERT_TRUE(first.wait_for_calls(1));
  EXPECT_EQ(first.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "[{\"n\":1},{\"n\":2}]");
  EXPECT_EQ(one.drops.load(), 1);
  EXPECT_EQ(two.drops.load(), 1);

  Payload three("{\"n\":3}");
  ASSERT_TRUE(push_plain(writer, &three, false, three.bytes.size()));
  FlushProbe second;
  xLogWriterFlush(writer, probe_cb, &second);
  ASSERT_TRUE(second.wait_for_calls(1));
  EXPECT_EQ(second.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "[{\"n\":1},{\"n\":2},{\"n\":3}]");
  EXPECT_EQ(three.drops.load(), 1);

  Payload four("{\"n\":4}");
  ASSERT_TRUE(push_plain(writer, &four, false, four.bytes.size()));
  ReadbackProbe close_probe;
  close_probe.path = file.path;
  xLogWriterClose(writer, readback_cb, &close_probe);
  ASSERT_TRUE(close_probe.probe.wait_for_calls(1));
  EXPECT_EQ(close_probe.probe.last_error(), 0);
  EXPECT_EQ(close_probe.observed, "[{\"n\":1},{\"n\":2},{\"n\":3},{\"n\":4}]");
  EXPECT_EQ(read_file(file.path), "[{\"n\":1},{\"n\":2},{\"n\":3},{\"n\":4}]");
  EXPECT_EQ(four.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(first.count(), 1);
  EXPECT_EQ(second.count(), 1);
  EXPECT_EQ(close_probe.probe.count(), 1);
}

TEST(WriterTest, EmptyCloseAndRepeatedFlushCompleteOnce) {
  TempFile          file("empty-close");
  xLogWriterOptions options = options_for(file.path, 4, 64);
  xLogWriter        writer  = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  FlushProbe first;
  FlushProbe second;
  FlushProbe close_probe;
  FlushProbe after_close;
  xLogWriterFlush(writer, probe_cb, &first);
  xLogWriterFlush(writer, probe_cb, &second);
  xLogWriterClose(writer, probe_cb, &close_probe);
  FlushProbe repeated_close;
  xLogWriterClose(writer, probe_cb, &repeated_close);
  xLogWriterFlush(writer, probe_cb, &after_close);

  ASSERT_TRUE(first.wait_for_calls(1));
  ASSERT_TRUE(second.wait_for_calls(1));
  ASSERT_TRUE(close_probe.wait_for_calls(1));
  ASSERT_TRUE(repeated_close.wait_for_calls(1));
  ASSERT_TRUE(after_close.wait_for_calls(1));
  EXPECT_EQ(first.last_error(), 0);
  EXPECT_EQ(second.last_error(), 0);
  EXPECT_EQ(close_probe.last_error(), 0);
  EXPECT_EQ(repeated_close.last_error(), 0);
  EXPECT_EQ(after_close.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "");
  xLogWriterDestroy(writer);
  EXPECT_EQ(first.count(), 1);
  EXPECT_EQ(second.count(), 1);
  EXPECT_EQ(close_probe.count(), 1);
  EXPECT_EQ(repeated_close.count(), 1);
  EXPECT_EQ(after_close.count(), 1);
}

TEST(WriterTest, NullPayloadAndDropCallbackAreAccepted) {
  TempFile          file("null-payload");
  xLogWriterOptions options = options_for(file.path, 4, 64);
  xLogWriter        writer  = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  ASSERT_TRUE(xLogWriterPush(
    writer, false, 0, nullptr,
    [](void *, const char **bytes, size_t *length) {
      *bytes  = nullptr;
      *length = 0;
      return 0;
    },
    nullptr));
  FlushProbe probe;
  xLogWriterFlush(writer, probe_cb, &probe);
  ASSERT_TRUE(probe.wait_for_calls(1));
  EXPECT_EQ(probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "\n");
  xLogWriterDestroy(writer);
  EXPECT_EQ(probe.count(), 1);
}

TEST(WriterTest, RotatesWholeRecordsAndKeepsNumberedBackups) {
  TempFile file("rotate");

  xLogWriterOptions options = options_for(file.path, 8, 1024);
  options.rotate_bytes      = 10;
  options.rotate_files      = 2;
  xLogWriter writer         = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  Payload rec0("rec0");
  Payload rec1("rec1");
  Payload rec2("rec2");
  Payload rec3("rec3");
  Payload rec4("rec4");
  ASSERT_TRUE(push_plain(writer, &rec0, false, rec0.bytes.size()));
  ASSERT_TRUE(push_plain(writer, &rec1, false, rec1.bytes.size()));
  ASSERT_TRUE(push_plain(writer, &rec2, false, rec2.bytes.size()));
  ASSERT_TRUE(push_plain(writer, &rec3, false, rec3.bytes.size()));
  ASSERT_TRUE(push_plain(writer, &rec4, false, rec4.bytes.size()));

  FlushProbe probe;
  xLogWriterFlush(writer, probe_cb, &probe);
  ASSERT_TRUE(probe.wait_for_calls(1));
  EXPECT_EQ(probe.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "rec4\n");
  EXPECT_EQ(read_file(file.path + ".1"), "rec2\nrec3\n");
  EXPECT_EQ(read_file(file.path + ".2"), "rec0\nrec1\n");
  EXPECT_EQ(read_file(file.path + ".3"), "");
  EXPECT_EQ(rec0.drops.load(), 1);
  EXPECT_EQ(rec1.drops.load(), 1);
  EXPECT_EQ(rec2.drops.load(), 1);
  EXPECT_EQ(rec3.drops.load(), 1);
  EXPECT_EQ(rec4.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(probe.count(), 1);
}

TEST(WriterTest, JsonArraySkipsEmptyRecordsAndKeepsValidObjects) {
  TempFile          file("json-edge");
  xLogWriterOptions options = options_for(file.path, 8, 512);
  options.json_array        = true;
  xLogWriter writer         = nullptr;
  ASSERT_EQ(xLogWriterOpen(&options, &writer), 0);

  Payload empty("");
  ASSERT_TRUE(push_plain(writer, &empty, false, 0));
  FlushProbe first;
  xLogWriterFlush(writer, probe_cb, &first);
  ASSERT_TRUE(first.wait_for_calls(1));
  EXPECT_EQ(first.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "[]");
  EXPECT_EQ(empty.drops.load(), 1);

  Payload object("{\"ok\":true}");
  ASSERT_TRUE(push_plain(writer, &object, false, object.bytes.size()));
  FlushProbe second;
  xLogWriterFlush(writer, probe_cb, &second);
  ASSERT_TRUE(second.wait_for_calls(1));
  EXPECT_EQ(second.last_error(), 0);
  EXPECT_EQ(read_file(file.path), "[{\"ok\":true}]");
  EXPECT_EQ(object.drops.load(), 1);
  xLogWriterDestroy(writer);
  EXPECT_EQ(first.count(), 1);
  EXPECT_EQ(second.count(), 1);
}
