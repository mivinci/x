/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * output_test.cpp - Built-in console and file output Layers.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <memory>
#include <mutex>
#include <new>
#include <sstream>
#include <string>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/io/error.h>
#include <xpp/string.h>
#include <xpp/tracing/event.h>
#include <xpp/tracing/format.h>
#include <xpp/tracing/output.h>
#include <xpp/tracing/span.h>
#include <xpp/tracing/subscriber.h>
#include <xpp/tracing/writer.h>

namespace {

using xpp::Arc;
using xpp::String;
using xpp::io::ErrorKind;
using xpp::tracing::Context;
using xpp::tracing::Event;
using xpp::tracing::Field;
using xpp::tracing::Fields;
using xpp::tracing::Level;
using xpp::tracing::Metadata;
using xpp::tracing::Output;
using xpp::tracing::OwnedEvent;
using xpp::tracing::Stats;
using xpp::tracing::Text;
using xpp::tracing::Value;

unsigned next_output_serial() {
  static std::atomic<unsigned> serial(0);
  return serial.fetch_add(1, std::memory_order_relaxed) + 1;
}

std::string temp_path(const char *name) {
  std::ostringstream out;
  out << testing::TempDir() << "xpp_output_" << name << "_" << static_cast<long>(getpid()) << "_"
      << next_output_serial() << ".log";
  return out.str();
}

std::string read_file(const std::string &path) {
  std::ifstream      input(path, std::ios::binary);
  std::ostringstream out;
  out << input.rdbuf();
  return out.str();
}

struct TempFile {
  explicit TempFile(const char *name) : path(temp_path(name)) {
    std::ofstream out(path, std::ios::binary | std::ios::trunc);
  }

  ~TempFile() {
    std::remove(path.c_str());
    for (unsigned i = 1; i <= 8; ++i)
      std::remove((path + "." + std::to_string(i)).c_str());
  }

  std::string path;
};

std::string to_std(const String &text) {
  return std::string(reinterpret_cast<const char *>(text.as_bytes().data()),
                     text.as_bytes().size());
}

xpp::tracing::Subscriber make_subscriber(Output output) {
  auto registry = xpp::tracing::registry();
  registry.with(std::move(output));
  auto built = registry.build();
  if (built.is_err()) return xpp::tracing::Subscriber();
  return std::move(built).unwrap();
}

Output file_output(const std::string &path) {
  return xpp::tracing::file(path.c_str());
}

void expect_kind(const xpp::io::Result<void> &result, ErrorKind kind) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), kind);
}

TEST(OutputTest, MoveOnlyAndDefaults) {
  static_assert(!std::is_copy_constructible<Output>::value, "Output must be move-only");
  static_assert(!std::is_copy_assignable<Output>::value, "Output must be move-only");
  static_assert(std::is_move_constructible<Output>::value, "Output must be movable");
  static_assert(std::is_move_assignable<Output>::value, "Output must be movable");

  Output console_output = xpp::tracing::console();
  EXPECT_TRUE(console_output.enabled(Metadata(Level::Info)));
  EXPECT_FALSE(console_output.enabled(Metadata(Level::Debug)));

  Output file_layer = xpp::tracing::file("ignored.log");
  EXPECT_TRUE(file_layer.enabled(Metadata(Level::Trace)));
  EXPECT_TRUE(file_layer.enabled(Metadata(Level::Error)));

  file_layer.level(Level::Warn);
  EXPECT_FALSE(file_layer.enabled(Metadata(Level::Info)));
  EXPECT_TRUE(file_layer.enabled(Metadata(Level::Warn)));
}

TEST(OutputTest, FileAppendsTextAndOwnsPath) {
  TempFile file("append");
  {
    std::ofstream existing(file.path, std::ios::binary);
    existing << "existing\n";
  }
  std::string path   = file.path;
  Output      output = xpp::tracing::file(path.c_str());
  path.assign(path.size(), 'x');
  ASSERT_TRUE(output.open().is_ok());

  const Event     event(Metadata(Level::Info, "svc", "unit.cc", 9), "line one", Fields(), 1000);
  Arc<OwnedEvent> owned = Arc<OwnedEvent>::make(event, Context());
  output.on_owned_event(owned);
  ASSERT_TRUE(output.flush().await().is_ok());
  EXPECT_EQ(read_file(file.path),
            "existing\n" + to_std(xpp::tracing::format_text(event, Context())) + "\n");
  ASSERT_TRUE(output.close().await().is_ok());
}

TEST(OutputTest, JsonLineUsesOwnedSnapshotAndDeferredFormat) {
  TempFile        file("json");
  char            message[] = "original message";
  char            value[]   = "original value";
  const Field     fields[]  = {{"kind", value}};
  Metadata        metadata(Level::Warn, Text(message), "source.cc", 42);
  const Event     event(metadata, Text(message), Fields(fields), 123456);
  const Context   context(0x10, 0x20, 0x30);
  Arc<OwnedEvent> owned = Arc<OwnedEvent>::make(event, context);

  std::memset(message, 'M', sizeof(message) - 1);
  std::memset(value, 'V', sizeof(value) - 1);

  Output output = file_output(file.path).json();
  ASSERT_TRUE(output.open().is_ok());
  output.on_owned_event(owned);
  ASSERT_TRUE(output.flush().await().is_ok());
  const String formatted = xpp::tracing::format_json(owned->event(), owned->context());
  EXPECT_EQ(read_file(file.path), to_std(formatted) + "\n");
  EXPECT_NE(read_file(file.path).find("original message"), std::string::npos);
  EXPECT_NE(read_file(file.path).find("original value"), std::string::npos);
  ASSERT_TRUE(output.close().await().is_ok());
}

TEST(OutputTest, ConsoleWritesToStderrAndFlushSucceeds) {
#if !defined(_WIN32)
  TempFile  capture("console");
  const int saved = dup(STDERR_FILENO);
  ASSERT_GE(saved, 0);
  const int fd = open(capture.path.c_str(), O_WRONLY | O_TRUNC);
  ASSERT_GE(fd, 0);
  struct StderrRestore {
    int saved_fd;
    ~StderrRestore() {
      if (saved_fd >= 0) {
        std::fflush(stderr);
        dup2(saved_fd, STDERR_FILENO);
        close(saved_fd);
      }
    }
  } restore{saved};
  const bool redirected = dup2(fd, STDERR_FILENO) == STDERR_FILENO;
  close(fd);
  ASSERT_TRUE(redirected);

  Output output = xpp::tracing::console().level(Level::Debug);
  ASSERT_TRUE(output.open().is_ok());
  const Event event(Metadata(Level::Warn), "stderr message", Fields(), 77);
  output.on_owned_event(Arc<OwnedEvent>::make(event, Context()));
  const xpp::io::Result<void> flushed = output.flush().await();
  ASSERT_TRUE(flushed.is_ok());
  ASSERT_TRUE(output.close().await().is_ok());

  std::fflush(stderr);
  ASSERT_EQ(dup2(saved, STDERR_FILENO), STDERR_FILENO);
  close(saved);
  restore.saved_fd = -1;
  EXPECT_EQ(read_file(capture.path), to_std(xpp::tracing::format_text(event, Context())) + "\n");
#else
  SUCCEED();
#endif
}

TEST(OutputTest, PriorityReserveAndRejectedPayloadCleanup) {
  TempFile file("priority");
  Output   output = file_output(file.path).capacity(1, 1024).reserve(1, 1024);
  ASSERT_TRUE(output.open().is_ok());

  Arc<OwnedEvent> normal =
    Arc<OwnedEvent>::make(Event(Metadata(Level::Info), "normal", Fields(), 1), Context());
  output.on_owned_event(normal);
  EXPECT_EQ(normal.strong_count(), 1u);
  EXPECT_EQ(output.stats().dropped, 1u);
  EXPECT_EQ(output.stats().accepted, 0u);

  Arc<OwnedEvent> warning =
    Arc<OwnedEvent>::make(Event(Metadata(Level::Warn), "warning", Fields(), 2), Context());
  output.on_owned_event(warning);
  ASSERT_TRUE(output.flush().await().is_ok());
  EXPECT_EQ(warning.strong_count(), 1u);
  EXPECT_EQ(output.stats().accepted, 1u);
  EXPECT_EQ(read_file(file.path).find("warning") != std::string::npos, true);
  EXPECT_EQ(read_file(file.path).find("normal"), std::string::npos);
  ASSERT_TRUE(output.close().await().is_ok());
}

TEST(OutputTest, ValidationErrorsAndAlreadyOpen) {
  EXPECT_EQ(xpp::tracing::file(nullptr).open().unwrap_err().kind(), ErrorKind::InvalidInput);
  EXPECT_EQ(xpp::tracing::file("").open().unwrap_err().kind(), ErrorKind::InvalidInput);
  EXPECT_EQ(file_output(temp_path("missing") + "/no-such-dir/file.log").open().unwrap_err().kind(),
            ErrorKind::NotFound);

  EXPECT_EQ(xpp::tracing::console().capacity(0, 10).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);
  EXPECT_EQ(xpp::tracing::console().capacity(1, 0).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);
  EXPECT_EQ(xpp::tracing::console().capacity(1, 10).reserve(2, 0).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);
  EXPECT_EQ(xpp::tracing::console().capacity(1, 10).reserve(1, 11).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);
  EXPECT_EQ(xpp::tracing::console().rotate(1, 1).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);
  EXPECT_EQ(xpp::tracing::console().level(static_cast<Level>(99)).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);

  TempFile file("validation");
  EXPECT_EQ(file_output(file.path).rotate(10, 0).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);
  EXPECT_EQ(file_output(file.path).rotate(0, 2).open().unwrap_err().kind(),
            ErrorKind::InvalidInput);

  Output output = file_output(file.path);
  ASSERT_TRUE(output.open().is_ok());
  expect_kind(output.open(), ErrorKind::AlreadyExists);
  ASSERT_TRUE(output.close().await().is_ok());
}

TEST(OutputTest, RegistryFiltersLevelsAndRoutesOwnedEvents) {
  TempFile                 file("filter");
  xpp::tracing::Subscriber subscriber =
    make_subscriber(file_output(file.path).json().level(Level::Warn));
  ASSERT_TRUE(subscriber);
  EXPECT_FALSE(subscriber.enabled(Metadata(Level::Info)));
  EXPECT_TRUE(subscriber.enabled(Metadata(Level::Warn)));

  const Event info(Metadata(Level::Info), "filtered", Fields(), 1);
  const Event warn(Metadata(Level::Warn), "kept", Fields(), 2);
  subscriber.event(info, Context());
  subscriber.event(warn, Context());
  ASSERT_TRUE(subscriber.flush().await().is_ok());
  const std::string contents = read_file(file.path);
  EXPECT_EQ(contents.find("filtered"), std::string::npos);
  EXPECT_NE(contents.find("kept"), std::string::npos);
  ASSERT_FALSE(contents.empty());
  EXPECT_EQ(contents[contents.size() - 1], '\n');
  ASSERT_TRUE(subscriber.close().await().is_ok());
}

TEST(OutputTest, UnopenedAndDroppedLocalEventsAreCounted) {
  Arc<OwnedEvent> event =
    Arc<OwnedEvent>::make(Event(Metadata(Level::Info), "before open", Fields(), 1), Context());
  Output output = xpp::tracing::console();
  output.on_owned_event(event);
  EXPECT_EQ(event.strong_count(), 1u);
  EXPECT_EQ(output.stats().dropped, 1u);
  EXPECT_EQ(output.stats().accepted, 0u);
  EXPECT_TRUE(output.flush().await().is_ok());
  EXPECT_TRUE(output.close().await().is_ok());
}

TEST(OutputTest, WriteErrorSticksToLaterBarriers) {
  TempFile file("error");
  {
    std::ofstream existing(file.path, std::ios::binary);
    existing << "seed";
  }

  Output output = file_output(file.path).rotate(1, 1);
  ASSERT_TRUE(output.open().is_ok());
  ASSERT_EQ(std::remove(file.path.c_str()), 0);
  output.on_owned_event(
    Arc<OwnedEvent>::make(Event(Metadata(Level::Info), "first", Fields(), 1), Context()));
  const xpp::io::Result<void> first = output.flush().await();
  ASSERT_TRUE(first.is_err());
  EXPECT_GT(output.stats().errors, 0u);

  output.on_owned_event(
    Arc<OwnedEvent>::make(Event(Metadata(Level::Info), "second", Fields(), 2), Context()));
  const xpp::io::Result<void> second = output.flush().await();
  ASSERT_TRUE(second.is_err());
  EXPECT_EQ(second.unwrap_err().raw_os_error(), first.unwrap_err().raw_os_error());
  ASSERT_TRUE(output.close().await().is_err());
}

TEST(OutputTest, RotationKeepsBackupsAndDropCancelledFlushStillDrains) {
  TempFile file("rotation");
  Output   output = file_output(file.path).rotate(24, 2);
  ASSERT_TRUE(output.open().is_ok());
  for (int i = 0; i < 4; ++i) {
    const std::string message = "record-" + std::to_string(i);
    output.on_owned_event(Arc<OwnedEvent>::make(
      Event(Metadata(Level::Info), Text(message.c_str(), message.size()), Fields(), i), Context()));
  }
  auto dropped_flush = output.flush();
  dropped_flush      = xpp::Promise<xpp::io::Result<void>>();
  ASSERT_TRUE(output.flush().await().is_ok());
  struct stat st = {};
  ASSERT_EQ(stat((file.path + ".1").c_str(), &st), 0);
  EXPECT_GT(st.st_size, 0);
  ASSERT_TRUE(output.close().await().is_ok());
  EXPECT_EQ(output.stats().pending_records, 0u);
}

TEST(OutputTest, CloseStopsAdmissionAndDropDoesNotBlockDestruction) {
  TempFile file("close");
  {
    Output output = file_output(file.path);
    ASSERT_TRUE(output.open().is_ok());
    output.on_owned_event(
      Arc<OwnedEvent>::make(Event(Metadata(Level::Info), "kept", Fields(), 1), Context()));
    auto close = output.close();
    close      = xpp::Promise<xpp::io::Result<void>>();
    output.on_owned_event(
      Arc<OwnedEvent>::make(Event(Metadata(Level::Info), "rejected", Fields(), 2), Context()));
    EXPECT_EQ(output.stats().dropped, 1u);
  }
  EXPECT_NE(read_file(file.path).find("kept"), std::string::npos);
  EXPECT_EQ(read_file(file.path).find("rejected"), std::string::npos);
}

TEST(OutputTest, MultiThreadedEventsAreDeliveredAndPayloadsReleased) {
  TempFile file("threads");
  Output   output = file_output(file.path);
  ASSERT_TRUE(output.open().is_ok());

  const size_t                 count         = 64;
  const size_t                 ProducerCount = 4;
  std::vector<Arc<OwnedEvent>> events;
  events.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const std::string message = "event-" + std::to_string(i);
    events.push_back(Arc<OwnedEvent>::make(
      Event(Metadata(Level::Info), Text(message.c_str(), message.size()), Fields(), i), Context()));
  }
  std::vector<std::thread> threads;
  for (size_t p = 0; p < ProducerCount; ++p) {
    threads.emplace_back([&, p] {
      for (size_t i = p; i < count; i += ProducerCount)
        output.on_owned_event(events[i]);
    });
  }
  for (std::thread &thread : threads)
    thread.join();
  ASSERT_TRUE(output.flush().await().is_ok());
  for (const Arc<OwnedEvent> &event : events)
    EXPECT_EQ(event.strong_count(), 1u);
  EXPECT_EQ(output.stats().accepted, count);
  ASSERT_TRUE(output.close().await().is_ok());
}

TEST(OutputTest, ByteCapacityAndBurstDropAccounting) {
  TempFile file("burst");
  Output   output = file_output(file.path).capacity(8, 256).reserve(4, 128);
  ASSERT_TRUE(output.open().is_ok());
  const Arc<OwnedEvent> large =
    Arc<OwnedEvent>::make(Event(Metadata(Level::Info), "too-large", Fields(), 1), Context());
  for (int i = 0; i < 32; ++i)
    output.on_owned_event(large);
  EXPECT_GT(output.stats().dropped, 0u);
  EXPECT_LE(output.stats().accepted, 8u);
  ASSERT_TRUE(output.flush().await().is_ok());
  EXPECT_EQ(large.strong_count(), 1u);
  const std::string contents = read_file(file.path);
  EXPECT_EQ(contents.find("too-large"), std::string::npos);
  ASSERT_TRUE(output.close().await().is_ok());
  EXPECT_EQ(output.stats().pending_records, 0u);
  EXPECT_EQ(output.stats().pending_bytes, 0u);
}

TEST(OutputTest, WriterAdmissionErrorsAndStickyFailure) {
  TempFile file("writer-errors");
  struct Pending {
    Pending(const std::string &text_, std::atomic<int> *drops_) : text(text_), drops(drops_) {}

    std::string       text;
    std::atomic<int> *drops;
  };
  auto encode = [](void *raw, const char **bytes, size_t *length) {
    Pending *pending = static_cast<Pending *>(raw);
    *bytes           = pending->text.data();
    *length          = pending->text.size();
    return 0;
  };
  auto encode_fail = [](void *, const char **bytes, size_t *length) {
    *bytes  = nullptr;
    *length = 0;
    return EIO;
  };
  auto drop = [](void *raw) {
    Pending *pending = static_cast<Pending *>(raw);
    pending->drops->fetch_add(1, std::memory_order_relaxed);
    delete pending;
  };

  std::atomic<int>        dropped{0};
  xpp::tracing::_::Writer writer;
  xpp::tracing::_::Writer rejected;
  rejected.push(false, 4, new Pending("closed", &dropped), encode, drop);
  EXPECT_EQ(dropped.load(), 1);
  expect_kind(rejected.flush().await(), ErrorKind::InvalidInput);
  expect_kind(rejected.close().await(), ErrorKind::InvalidInput);

  xLogWriterOptions bad = {};
  bad.path              = file.path.c_str();
  bad.max_records       = 0;
  bad.max_bytes         = 1024;
  expect_kind(writer.open(bad), ErrorKind::InvalidInput);

  xLogWriterOptions options = {};
  options.path              = file.path.c_str();
  options.max_records       = 8;
  options.max_bytes         = 1024;
  ASSERT_TRUE(writer.open(options).is_ok());
  expect_kind(writer.open(options), ErrorKind::AlreadyExists);

  ASSERT_TRUE(writer.push(false, 4, new Pending("bad", &dropped), encode_fail, drop));
  const xpp::io::Result<void> failed = writer.flush().await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err().raw_os_error(), EIO);
  EXPECT_GE(writer.stats().errors, 1u);

  ASSERT_TRUE(writer.push(true, 4, new Pending("good", &dropped), encode, drop));
  const xpp::io::Result<void> sticky = writer.flush().await();
  ASSERT_TRUE(sticky.is_err());
  EXPECT_EQ(sticky.unwrap_err().raw_os_error(), EIO);
  EXPECT_EQ(dropped.load(), 3);
  EXPECT_EQ(read_file(file.path), "good\n");

  ASSERT_TRUE(writer.close().await().is_err());
  EXPECT_FALSE(writer.push(true, 4, new Pending("after", &dropped), encode, drop));
  EXPECT_EQ(dropped.load(), 4);
  EXPECT_EQ(writer.stats().pending_records, 0u);
  EXPECT_EQ(writer.stats().pending_bytes, 0u);
}

TEST(OutputTest, WriterDroppedWaiterDoesNotCancelFlushOrClose) {
  TempFile file("writer-cancellation");
  struct Pending {
    std::string text;
  };
  auto encode = [](void *raw, const char **bytes, size_t *length) {
    Pending *pending = static_cast<Pending *>(raw);
    *bytes           = pending->text.data();
    *length          = pending->text.size();
    return 0;
  };
  auto drop = [](void *raw) { delete static_cast<Pending *>(raw); };

  xLogWriterOptions options = {};
  options.path              = file.path.c_str();
  options.max_records       = 16;
  options.max_bytes         = 4096;
  xpp::tracing::_::Writer writer;
  ASSERT_TRUE(writer.open(options).is_ok());
  ASSERT_TRUE(writer.push(false, 4, new Pending{"one"}, encode, drop));
  ASSERT_TRUE(writer.push(false, 4, new Pending{"two"}, encode, drop));

  auto discarded_flush = writer.flush();
  auto kept_flush      = writer.flush();
  discarded_flush      = xpp::Promise<xpp::io::Result<void>>();
  ASSERT_TRUE(kept_flush.await().is_ok());
  EXPECT_EQ(read_file(file.path), "one\ntwo\n");

  auto discarded_close = writer.close();
  auto kept_close      = writer.close();
  discarded_close      = xpp::Promise<xpp::io::Result<void>>();
  ASSERT_TRUE(kept_close.await().is_ok());
  EXPECT_FALSE(writer.push(true, 4, new Pending{"three"}, encode, drop));
}

TEST(OutputTest, DestroyDrainsWhileCloseWaiterIsCancelled) {
  TempFile file("drain-on-destroy");
  struct Gate {
    std::mutex              mutex;
    std::condition_variable cv;
    bool                    started  = false;
    bool                    released = false;
    std::atomic<int>        drops{0};

    void wait_started() {
      std::unique_lock<std::mutex> lock(mutex);
      cv.wait(lock, [this] { return started; });
    }
    void release() {
      {
        std::lock_guard<std::mutex> lock(mutex);
        released = true;
      }
      cv.notify_all();
    }
  };
  struct Pending {
    std::shared_ptr<Gate> gate;
    std::string           text;
  };
  auto encode = [](void *raw, const char **bytes, size_t *length) {
    Pending *pending = static_cast<Pending *>(raw);
    {
      std::lock_guard<std::mutex> lock(pending->gate->mutex);
      pending->gate->started = true;
    }
    pending->gate->cv.notify_all();
    {
      std::unique_lock<std::mutex> lock(pending->gate->mutex);
      pending->gate->cv.wait(lock, [&] { return pending->gate->released; });
    }
    *bytes  = pending->text.data();
    *length = pending->text.size();
    return 0;
  };
  auto drop = [](void *raw) {
    Pending *pending = static_cast<Pending *>(raw);
    pending->gate->drops.fetch_add(1, std::memory_order_relaxed);
    delete pending;
  };

  std::shared_ptr<Gate> gate    = std::make_shared<Gate>();
  xLogWriterOptions     options = {};
  options.path                  = file.path.c_str();
  options.max_records           = 8;
  options.max_bytes             = 1024;
  xpp::tracing::_::Writer writer;
  ASSERT_TRUE(writer.open(options).is_ok());
  ASSERT_TRUE(writer.push(false, 4, new Pending{gate, "drained"}, encode, drop));
  gate->wait_started();
  auto close = writer.close();
  close      = xpp::Promise<xpp::io::Result<void>>();

  std::thread releaser([gate] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    gate->release();
  });
  writer = xpp::tracing::_::Writer();
  releaser.join();
  EXPECT_EQ(gate->drops.load(), 1);
  EXPECT_EQ(read_file(file.path), "drained\n");
}

TEST(OutputTest, InitWinsExactlyOnceAndRejectsSecondCall) {
#if !defined(_WIN32)
  const pid_t pid = fork();
  ASSERT_GE(pid, 0);
  if (pid == 0) {
    const xpp::io::Result<void> first  = xpp::tracing::init();
    const xpp::io::Result<void> second = xpp::tracing::init();
    _exit(first.is_ok() && second.is_err() && second.unwrap_err().kind() == ErrorKind::AlreadyExists
            ? 0
            : 1);
  }
  int status = 0;
  ASSERT_EQ(waitpid(pid, &status, 0), pid);
  EXPECT_TRUE(WIFEXITED(status));
  EXPECT_EQ(WEXITSTATUS(status), 0);
#else
  SUCCEED();
#endif
}

} // namespace
