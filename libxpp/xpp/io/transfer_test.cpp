/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * transfer_test.cpp - Poll-driven I/O in both C++11 and C++20.
 */

#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <tuple>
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
#include <xpp/vec.h>

namespace xpp {
namespace {

testing::AssertionResult same_bytes(const void *actual, size_t actual_len, const void *expected,
                                    size_t expected_len) {
  if (actual_len != expected_len)
    return testing::AssertionFailure()
           << "actual length " << actual_len << ", expected length " << expected_len;
  if (actual_len && std::memcmp(actual, expected, actual_len) != 0)
    return testing::AssertionFailure() << "binary contents differ";
  return testing::AssertionSuccess();
}

testing::AssertionResult same_bytes(const Vec<uint8_t> &actual, const void *expected,
                                    size_t expected_len) {
  return same_bytes(actual.data(), actual.len(), expected, expected_len);
}

struct ShortWriter {
  explicit ShortWriter(size_t limit) : limit(limit) {}
  Promise<ssize_t> write(const void *data, size_t len) {
    ++calls;
    if (calls == fail_on) return resolve(static_cast<ssize_t>(failure));
    size_t n   = len < limit ? len : limit;
    auto  *src = static_cast<const uint8_t *>(data);
    for (size_t i = 0; i < n; ++i)
      bytes.push(src[i]);
    return resolve(static_cast<ssize_t>(n));
  }

  size_t       limit;
  Vec<uint8_t> bytes;
  int          calls   = 0;
  int          fail_on = 0;
  int          failure = 0;
};

struct TightShortReader {
  TightShortReader(const uint8_t *data, size_t len) : data(data), len(len) {}

  Promise<ssize_t> read(void *dst, size_t want) {
    ++calls;
    size_t remaining = len - position;
    if (!remaining) return resolve<ssize_t>(0);
    size_t take = want < remaining ? want : remaining;
    if (take > 1) take = 1;
    std::memcpy(dst, data + position, take);
    position += take;
    return resolve(static_cast<ssize_t>(take));
  }

  const uint8_t *data;
  size_t         len;
  size_t         position = 0;
  size_t         calls    = 0;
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
  auto      pipe     = io::simplex(2);
  char      bytes[4] = {};
  auto      read     = io::read_exact(pipe.first, bytes, 3).then([&](io::Result<void> result) {
    EXPECT_TRUE(result.is_ok());
    EXPECT_TRUE(same_bytes(bytes, 3, "abc", 3));
    EXPECT_EQ(bytes[3], 0);
    return io::read_exact(pipe.first, bytes + 3, 1);
  });
  auto      write    = io::write_all(pipe.second, "abcd", 4);
  auto      results  = all(std::move(read), std::move(write)).await();
  EXPECT_TRUE(std::get<0>(results).is_ok());
  EXPECT_TRUE(std::get<1>(results).is_ok());
  EXPECT_TRUE(same_bytes(bytes, 4, "abcd", 4));
}

TEST(IoTransferTest, ExactReadDistinguishesTruncationAndEmptyEof) {
  auto pipe = io::simplex(2);
  ASSERT_EQ(pipe.second.write("ab", 2).await(), 2);
  pipe.second.close();
  char bytes[3] = {};
  for (auto expected : {io::ErrorKind::UnexpectedEof, io::ErrorKind::EndOfStream}) {
    auto result = io::read_exact(pipe.first, bytes, 3).await();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().kind(), expected);
  }
  EXPECT_TRUE(same_bytes(bytes, 3, "ab\0", 3));
}

TEST(IoTransferTest, ExactTransfersAreLazyAndRejectInvalidCounts) {
  struct Reader {
    Promise<ssize_t> read(void *, size_t) {
      ++calls;
      return resolve(count);
    }
    int     calls = 0;
    ssize_t count = -1;
  } reader;
  ShortWriter writer(1);
  EXPECT_TRUE(io::read_exact(reader, nullptr, 0).await().is_ok());
  EXPECT_TRUE(io::write_all(writer, nullptr, 0).await().is_ok());
  EXPECT_EQ(io::read_exact(reader, nullptr, 1).await().unwrap_err().kind(),
            io::ErrorKind::InvalidInput);
  EXPECT_EQ(io::write_all(writer, nullptr, 1).await().unwrap_err().kind(),
            io::ErrorKind::InvalidInput);
  char byte;
  auto read  = io::read_exact(reader, &byte, 1);
  auto write = io::write_all(writer, "xy", 2);
  EXPECT_EQ(reader.calls, 0);
  EXPECT_EQ(writer.calls, 0);
  EXPECT_EQ(read.await().unwrap_err().kind(), io::ErrorKind::Other);
  reader.count = 2;
  EXPECT_THROW(io::read_exact(reader, &byte, 1).await(), std::logic_error);
  writer.fail_on = 2;
  EXPECT_EQ(write.await().unwrap_err().kind(), io::ErrorKind::WriteZero);
  EXPECT_TRUE(same_bytes(writer.bytes, "x", 1));
  writer.fail_on = 3;
  writer.failure = -1;
  EXPECT_EQ(io::write_all(writer, "x", 1).await().unwrap_err().kind(), io::ErrorKind::Other);
  writer.fail_on = 4;
  writer.failure = 2;
  EXPECT_THROW(io::write_all(writer, "x", 1).await(), std::logic_error);
}

TEST(IoTransferTest, CancellingExactTransfersReleasesSlotsAndKeepsProgress) {
  auto pipe     = io::simplex(1);
  char bytes[2] = {};
  EXPECT_FALSE(timeout(0, io::write_all(pipe.second, "xy", 2)).await());
  EXPECT_FALSE(timeout(0, io::read_exact(pipe.first, bytes, 2)).await());
  EXPECT_EQ(bytes[0], 'x');
  EXPECT_EQ(bytes[1], 0);
  ASSERT_TRUE(io::write_all(pipe.second, "z", 1).await().is_ok());
  ASSERT_TRUE(io::read_exact(pipe.first, bytes + 1, 1).await().is_ok());
  EXPECT_TRUE(same_bytes(bytes, 2, "xz", 2));
}

TEST(IoTransferTest, OneByteWritesYieldAndResumeWithoutRecursion) {
  EventLoop    loop;
  WaitScope    scope(loop);
  ShortWriter  writer(1);
  Vec<uint8_t> payload;
  payload.resize(32769, static_cast<uint8_t>('y'));
  auto task  = spawn(io::write_all(writer, payload.data(), payload.len()));
  auto other = spawn([&] {
    EXPECT_GT(writer.calls, 0);
    EXPECT_LT(writer.bytes.len(), payload.len());
  });
  ASSERT_TRUE(task.await().is_ok());
  other.await();
  EXPECT_TRUE(same_bytes(writer.bytes, payload.data(), payload.len()));
}

TEST(IoTransferTest, ExactReadYieldsAfterTightShortReadsAndResumes) {
  EventLoop    loop;
  WaitScope    scope(loop);
  Vec<uint8_t> payload;
  payload.resize(100, static_cast<uint8_t>(0));
  for (size_t i = 0; i < payload.len(); ++i)
    payload[i] = static_cast<uint8_t>(i + 1);
  TightShortReader reader(payload.data(), payload.len());
  Vec<uint8_t>     destination;
  destination.resize(payload.len(), static_cast<uint8_t>(0));

  size_t observed_calls = 0;
  auto   read           = spawn(io::read_exact(reader, destination.data(), destination.len()));
  auto   other          = spawn([&] {
    observed_calls = reader.calls;
    EXPECT_EQ(observed_calls, 64u);
    EXPECT_EQ(reader.position, 64u);
    EXPECT_TRUE(same_bytes(destination.data(), 64u, payload.data(), 64u));
    EXPECT_EQ(destination[64], 0u);
  });
  auto   result         = read.await();
  other.await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(observed_calls, 64u);
  EXPECT_EQ(reader.calls, payload.len());
  EXPECT_TRUE(same_bytes(destination, payload.data(), payload.len()));
}

#if XPP_HAS_COROUTINES
TEST(IoTransferTest, ExactTransfersSuspendInsideCoroutine) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe     = io::simplex(1);
  auto      sender   = spawn([&]() -> Promise<void> {
    auto result = co_await io::write_all(pipe.second, "abc", 3);
    EXPECT_TRUE(result.is_ok());
    pipe.second.close();
  });
  auto      receiver = spawn([&]() -> Promise<void> {
    char bytes[3];
    auto result = co_await io::read_exact(pipe.first, bytes, sizeof(bytes));
    EXPECT_TRUE(result.is_ok());
    EXPECT_TRUE(same_bytes(bytes, 3, "abc", 3));
    auto eof = co_await io::read_exact(pipe.first, bytes, 1);
    EXPECT_EQ(eof.unwrap_err().kind(), io::ErrorKind::EndOfStream);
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
  Vec<uint8_t> expected;
  expected.resize(32769, static_cast<uint8_t>('a'));
  EXPECT_TRUE(same_bytes(writer.bytes, expected.data(), expected.len()));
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
    EXPECT_TRUE(same_bytes(writer.inner().bytes, "ab", 2));
    writer.flush().await();
    writer.flush().await();
    EXPECT_TRUE(same_bytes(writer.inner().bytes, "abcdef", 6));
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
  EXPECT_TRUE(same_bytes(bytes, "abcdef", 6));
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
  EXPECT_TRUE(same_bytes(bytes, 2, "ab", 2));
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
} // namespace xpp
