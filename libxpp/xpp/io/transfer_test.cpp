/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * transfer_test.cpp - Poll-driven I/O in both C++11 and C++20.
 */

#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/executor.h>
#include <xpp/io/buf_reader.h>
#include <xpp/io/buf_writer.h>
#include <xpp/io/duplex.h>
#include <xpp/io/repeat.h>
#include <xpp/io/simplex.h>
#include <xpp/io/sink.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>

namespace {

using namespace xpp;

struct ShortWriter {
  explicit ShortWriter(size_t limit) : limit(limit) {}
  Promise<ssize_t> write(const void *data, size_t len) {
    ++calls;
    if (calls == fail_on) return resolve(static_cast<ssize_t>(failure));
    size_t n = len < limit ? len : limit;
    bytes.append(static_cast<const char *>(data), n);
    return resolve(static_cast<ssize_t>(n));
  }

  size_t      limit;
  std::string bytes;
  int         calls   = 0;
  int         fail_on = 0;
  int         failure = 0;
};

#if XPP_HAS_COROUTINES
struct SyncIo {
  ssize_t read(void *, size_t);
  ssize_t write(const void *, size_t);
};
static_assert(io::AsyncWriter<ShortWriter>);
static_assert(io::AsyncReader<io::Repeat>);
static_assert(!io::AsyncWriter<SyncIo>);
static_assert(!io::AsyncReader<SyncIo>);
#endif

TEST(IoTransferTest, ExactTransfersStopAtFrameBoundary) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe = io::simplex(2);
  char      bytes[4] = {};
  auto      read = io::read_exact(pipe.first, bytes, 3).then([&] {
    EXPECT_EQ(std::string(bytes, 3), "abc");
    EXPECT_EQ(bytes[3], 0);
    return io::read_exact(pipe.first, bytes + 3, 1);
  });
  auto write = io::write_all(pipe.second, "abcd", 4);
  all(std::move(read), std::move(write)).await();
  EXPECT_EQ(std::string(bytes, 4), "abcd");
}

TEST(IoTransferTest, ExactReadDistinguishesTruncationAndEmptyEof) {
  auto pipe = io::simplex(2);
  ASSERT_EQ(pipe.second.write("ab", 2).await(), 2);
  pipe.second.close();
  char bytes[3] = {};
  for (size_t expected : {2u, 0u}) {
    try {
      io::read_exact(pipe.first, bytes, 3).await();
      FAIL() << "expected early EOF";
    } catch (const io::UnexpectedEof &error) {
      EXPECT_EQ(error.bytes_read(), expected);
    }
  }
  EXPECT_EQ(std::string(bytes, 3), std::string("ab\0", 3));
}

TEST(IoTransferTest, ExactTransfersAreLazyAndRejectInvalidCounts) {
  struct Reader {
    Promise<ssize_t> read(void *, size_t) {
      ++calls;
      return resolve(count);
    }
    int calls = 0;
    ssize_t count = -1;
  } reader;
  ShortWriter writer(1);
  io::read_exact(reader, nullptr, 0).await();
  io::write_all(writer, nullptr, 0).await();
  EXPECT_THROW(io::read_exact(reader, nullptr, 1), std::invalid_argument);
  EXPECT_THROW(io::write_all(writer, nullptr, 1), std::invalid_argument);
  char byte;
  auto read = io::read_exact(reader, &byte, 1);
  auto write = io::write_all(writer, "xy", 2);
  EXPECT_EQ(reader.calls, 0);
  EXPECT_EQ(writer.calls, 0);
  EXPECT_THROW(read.await(), std::runtime_error);
  reader.count = 2;
  EXPECT_THROW(io::read_exact(reader, &byte, 1).await(), std::logic_error);
  writer.fail_on = 2;
  EXPECT_THROW(write.await(), std::runtime_error);
  EXPECT_EQ(writer.bytes, "x");
  writer.fail_on = 3;
  writer.failure = -1;
  EXPECT_THROW(io::write_all(writer, "x", 1).await(), std::runtime_error);
  writer.fail_on = 4;
  writer.failure = 2;
  EXPECT_THROW(io::write_all(writer, "x", 1).await(), std::logic_error);
}

TEST(IoTransferTest, CancellingExactTransfersReleasesSlotsAndKeepsProgress) {
  auto pipe = io::simplex(1);
  char bytes[2] = {};
  race(io::write_all(pipe.second, "xy", 2), resolve()).await();
  race(io::read_exact(pipe.first, bytes, 2), resolve()).await();
  EXPECT_EQ(bytes[0], 'x');
  EXPECT_EQ(bytes[1], 0);
  io::write_all(pipe.second, "z", 1).await();
  io::read_exact(pipe.first, bytes + 1, 1).await();
  EXPECT_EQ(std::string(bytes, 2), "xz");
}

TEST(IoTransferTest, OneByteWritesYieldAndResumeWithoutRecursion) {
  EventLoop   loop;
  WaitScope   scope(loop);
  ShortWriter writer(1);
  std::string payload(32769, 'y');
  auto task = spawn(io::write_all(writer, payload.data(), payload.size()));
  auto other = spawn([&] {
    EXPECT_GT(writer.calls, 0);
    EXPECT_LT(writer.bytes.size(), payload.size());
  });
  task.await();
  other.await();
  EXPECT_EQ(writer.bytes, payload);
}

#if XPP_HAS_COROUTINES
TEST(IoTransferTest, ExactTransfersSuspendInsideCoroutine) {
  EventLoop loop;
  WaitScope scope(loop);
  auto pipe = io::simplex(1);
  auto sender = spawn([&]() -> Promise<void> {
    co_await io::write_all(pipe.second, "abc", 3);
    pipe.second.close();
  });
  auto receiver = spawn([&]() -> Promise<void> {
    char bytes[3];
    co_await io::read_exact(pipe.first, bytes, sizeof(bytes));
    EXPECT_EQ(std::string(bytes, 3), "abc");
    try {
      co_await io::read_exact(pipe.first, bytes, 1);
      ADD_FAILURE();
    } catch (const io::UnexpectedEof &error) {
      EXPECT_EQ(error.bytes_read(), 0u);
    }
  });
  all(std::move(sender), std::move(receiver)).await();
}
#endif

TEST(IoTransferTest, CopyRetriesShortWritesWithBoundedStack) {
  EventLoop            loop;
  WaitScope            scope(loop);
  io::Take<io::Repeat> reader(io::repeat('a'), 32769);
  ShortWriter          writer(1);
  auto                 task = spawn([&] { return io::copy(reader, writer); });
  task.await();
  EXPECT_EQ(writer.bytes, std::string(32769, 'a'));
}

TEST(IoTransferTest, CopyReportsFailedReadsAndWrites) {
  struct FailedReader {
    Promise<ssize_t> read(void *, size_t) {
      return resolve<ssize_t>(-1);
    }
  } failed;
  ShortWriter writer(2);
  EXPECT_THROW(io::copy(failed, writer).await(), std::runtime_error);
  for (int error : {0, -1}) {
    io::Take<io::Repeat> input(io::repeat('x'), 6);
    writer.fail_on = writer.calls + 2;
    writer.failure = error;
    EXPECT_THROW(io::copy(input, writer).await(), std::runtime_error);
  }
}

TEST(IoTransferTest, RetryFlushKeepsOnlyTheUnwrittenSuffix) {
  for (int error : {0, -1}) {
    io::BufWriter<ShortWriter> writer(ShortWriter(2));
    writer.inner().fail_on = 2;
    writer.inner().failure = error;
    EXPECT_EQ(writer.write("abcdef", 6).await(), 6);
    EXPECT_THROW(writer.flush().await(), std::runtime_error);
    EXPECT_EQ(writer.inner().bytes, "ab");
    writer.flush().await();
    writer.flush().await();
    EXPECT_EQ(writer.inner().bytes, "abcdef");
  }
}

TEST(IoTransferTest, ReturningBufferedOperationsFromSpawnWorksWithEitherFiberSetting) {
  EventLoop                        loop;
  WaitScope                        scope(loop);
  auto                             pipe = io::simplex(2);
  io::BufReader<io::SimplexReader> reader(std::move(pipe.first));
  io::BufWriter<io::SimplexWriter> writer(std::move(pipe.second));
  auto                             consumer = spawn([&] { return io::read_all(reader); });
  auto                             producer = spawn([&] {
    return writer.write("abcdef", 6).then([&](ssize_t n) {
      EXPECT_EQ(n, 6);
      return writer.flush().then([&] { writer.inner().close(); });
    });
  });
  auto                             bytes    = consumer.await();
  producer.await();
  ASSERT_EQ(bytes.len(), 6u);
  EXPECT_EQ(std::memcmp(bytes.data(), "abcdef", 6), 0);
}

TEST(IoTransferTest, PendingFlushCanBeCancelledAndRetried) {
  auto                             pipe = io::simplex(2);
  io::BufWriter<io::SimplexWriter> writer(std::move(pipe.second));
  EXPECT_EQ(writer.write("abcd", 4).await(), 4);
  race(writer.flush(), resolve()).await();
  char bytes[4] = {};
  ASSERT_EQ(pipe.first.read(bytes, 2).await(), 2);
  writer.flush().await();
  ASSERT_EQ(pipe.first.read(bytes + 2, 2).await(), 2);
  EXPECT_EQ(std::memcmp(bytes, "abcd", 4), 0);
}

TEST(IoTransferTest, ConcurrentReadCannotReplaceFirstWaiter) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe  = io::duplex(1);
  char      first = 0, second = 0;
  auto      read = spawn(pipe.first.read(&first, 1));
  loop.run(RunMode::NoWait);
  EXPECT_THROW(pipe.first.read(&second, 1).await(), std::logic_error);
  ASSERT_EQ(pipe.second.write("ab", 2).await(), 1);
  ASSERT_EQ(read.await(), 1);
  EXPECT_EQ(first, 'a');
  pipe.second.close();
  EXPECT_EQ(pipe.second.write("b", 1).await(), -1);
  EXPECT_EQ(pipe.first.read(&second, 1).await(), 0);
}

TEST(IoTransferTest, DroppingAnEmptyReadReleasesItsSlot) {
  EXPECT_THROW(io::simplex(0), std::invalid_argument);
  EXPECT_THROW(io::duplex(0), std::invalid_argument);
  auto pipe = io::simplex(1);
  char byte = 0;
  EXPECT_EQ(pipe.first.read(&byte, 0).await(), 0);
  EXPECT_EQ(race(pipe.first.read(&byte, 1), resolve<ssize_t>(-2)).await(), -2);
  ASSERT_EQ(pipe.second.write("x", 1).await(), 1);
  EXPECT_EQ(pipe.first.read(&byte, 1).await(), 1);
  EXPECT_EQ(byte, 'x');
}

TEST(IoTransferTest, PendingTakeReadSurvivesMoveAndDestruction) {
  EventLoop        loop;
  WaitScope        scope(loop);
  auto             pipe     = io::simplex(4);
  char             bytes[4] = {};
  Promise<ssize_t> pending;
  {
    io::Take<io::SimplexReader> first(std::move(pipe.first), 2);
    pending = spawn(first.read(bytes, sizeof(bytes)));
    loop.run(RunMode::NoWait);
    auto second = std::move(first);
    EXPECT_EQ(second.remaining(), 2u);
    EXPECT_THROW(second.read(bytes, 1).await(), std::logic_error);
  }
  ASSERT_EQ(pipe.second.write("abcd", 4).await(), 4);
  EXPECT_EQ(pending.await(), 2);
  EXPECT_EQ(std::string(bytes, 2), "ab");
}

TEST(IoTransferTest, CancelledTakeReadReleasesSlotAndPreservesLimit) {
  auto                        pipe = io::simplex(4);
  io::Take<io::SimplexReader> reader(std::move(pipe.first), 2);
  char                        bytes[4] = {};
  EXPECT_EQ(reader.read(bytes, 0).await(), 0);
  EXPECT_EQ(race(reader.read(bytes, 4), resolve<ssize_t>(-2)).await(), -2);
  EXPECT_EQ(reader.remaining(), 2u);
  auto next = reader.read(bytes, 4);
  ASSERT_EQ(pipe.second.write("abc", 3).await(), 3);
  EXPECT_EQ(reader.read(bytes, 1).await(), 1);
  EXPECT_EQ(reader.remaining(), 1u);
  EXPECT_EQ(next.await(), 1);
  EXPECT_EQ(bytes[0], 'b');
  EXPECT_EQ(reader.read(bytes, 4).await(), 0);
  EXPECT_EQ(reader.remaining(), 0u);
}

TEST(IoTransferTest, AlwaysReadyCopyYieldsToOtherTasksAndAbort) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      executor = Executor::current();
  auto      source   = io::repeat();
  auto      sink     = io::sink();
  auto      task     = executor.spawn([&] { return io::copy(source, sink); });
  auto      stop     = spawn([&] { task.abort(); });
  EXPECT_THROW(task.join().await(), TaskCancelled);
  stop.await();
}

} // namespace
