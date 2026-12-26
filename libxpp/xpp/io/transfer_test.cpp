/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * transfer_test.cpp - Poll-driven I/O in both C++11 and C++20.
 */

#include <sys/types.h>

#include <cerrno>
#include <cstdint>
#include <cstring>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/fiber.h>
#include <xpp/io/buf_reader.h>
#include <xpp/io/buf_writer.h>
#include <xpp/io/duplex.h>
#include <xpp/io/repeat.h>
#include <xpp/io/simplex.h>
#include <xpp/io/sink.h>
#include <xpp/io/take.h>
#include <xpp/io/utils.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime/executor.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/tuple.h>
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

testing::AssertionResult transferred(const io::Result<size_t> &result, size_t expected) {
  if (result.is_err()) return testing::AssertionFailure() << result.unwrap_err().message();
  if (*result != expected)
    return testing::AssertionFailure() << "transferred " << *result << ", expected " << expected;
  return testing::AssertionSuccess();
}

struct LegacyShortWriter {
  explicit LegacyShortWriter(size_t limit) : limit(limit) {}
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

  Promise<io::Result<size_t>> read(void *dst, size_t want) {
    ++calls;
    if (!want) return resolve(io::Result<size_t>(ok, 0));
    if (position == len) return resolve(terminal);
    *static_cast<uint8_t *>(dst) = data[position++];
    return resolve(io::Result<size_t>(ok, 1));
  }

  const uint8_t     *data;
  size_t             len;
  size_t             position = 0;
  size_t             calls    = 0;
  io::Result<size_t> terminal{ok, 0};
};

#if XPP_HAS_COROUTINES
struct SyncIo {
  ssize_t read(void *, size_t);
  ssize_t write(const void *, size_t);
};
static_assert(io::AsyncWriter<LegacyShortWriter>);
static_assert(io::AsyncWriter<io::Sink>);
static_assert(io::AsyncReader<TightShortReader>);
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
  EXPECT_TRUE(xpp::get<0>(results).is_ok());
  EXPECT_TRUE(xpp::get<1>(results).is_ok());
  EXPECT_TRUE(same_bytes(bytes, 4, "abcd", 4));
}

TEST(IoTransferTest, CountedCopyReportsOnlyAcceptedBytesIncludingShortWrites) {
  struct Progress {
    Own<uint64_t>  previous;
    Vec<uint64_t> &updates;
    void           operator()(uint64_t total) {
      EXPECT_GT(total, *previous);
      *previous = total;
      updates.push(total);
    }
  };
  Vec<uint64_t>        updates;
  io::Take<io::Repeat> input(io::repeat('a'), 11);
  LegacyShortWriter    writer(2);
  auto                 op =
    io::copy_counted<5>(input, writer, 11, Progress{Own<uint64_t>(new uint64_t(0)), updates});
  EXPECT_EQ(input.remaining(), 11u);
  auto copied = op.await();
  ASSERT_TRUE(copied);
  EXPECT_EQ(*copied, 11u);
  EXPECT_TRUE(same_bytes(writer.bytes, "aaaaaaaaaaa", 11));
  const uint64_t want[] = {2, 4, 5, 7, 9, 10, 11};
  ASSERT_EQ(updates.len(), sizeof(want) / sizeof(want[0]));
  for (size_t i = 0; i < updates.len(); ++i)
    EXPECT_EQ(updates[i], want[i]);
}

TEST(IoTransferTest, LimitRequiresActualEofAndConsumesOnlyOneExcessByte) {
  for (uint64_t limit : {0u, 1u, 4u, 5u, 7u}) {
    io::Take<io::Repeat> input(io::repeat('x'), 10);
    LegacyShortWriter    writer(3);
    auto                 result = io::copy_counted<4>(input, writer, limit).await();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().kind(), io::ErrorKind::LimitExceeded);
    EXPECT_EQ(writer.bytes.len(), limit);
    EXPECT_EQ(input.remaining(), 10 - limit - 1);
  }
  io::Take<io::Repeat> empty(io::repeat('x'), 0);
  auto                 sink = io::sink();
  auto                 zero = io::copy_counted(empty, sink, 0).await();
  ASSERT_TRUE(zero);
  EXPECT_EQ(*zero, 0u);
  io::Take<io::Repeat> small(io::repeat('x'), 30);
  auto                 size = io::copy_counted(small, sink).await();
  ASSERT_TRUE(size);
  EXPECT_EQ(*size, 30u);
}

TEST(IoTransferTest, CountedCopyPropagatesProbeAndPartialWriteErrors) {
  const uint8_t    bytes[] = {0, 1};
  TightShortReader input(bytes, sizeof(bytes));
  input.terminal = io::Result<size_t>(err, io::Error::from_errno(ECONNRESET));
  auto sink      = io::sink();
  auto failed    = io::copy_counted(input, sink, 2).await();
  ASSERT_TRUE(failed.is_err());
  EXPECT_EQ(failed.unwrap_err().raw_os_error(), ECONNRESET);

  for (int failure : {0, -1}) {
    auto              source = io::repeat('b');
    LegacyShortWriter writer(2);
    writer.fail_on    = 2;
    writer.failure    = failure;
    uint64_t reported = 0;
    auto result = io::copy_counted(source, writer, 9, [&](uint64_t n) { reported = n; }).await();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().kind(),
              failure ? io::ErrorKind::Other : io::ErrorKind::WriteZero);
    EXPECT_EQ(reported, 2u);
    EXPECT_TRUE(same_bytes(writer.bytes, "bb", 2));
  }
}

TEST(IoTransferTest, CancelPendingCountedWriteAndResumeUsingTheSamePipe) {
  auto                    pipe  = io::simplex(2);
  auto                    input = io::repeat('c');
  sync::CancellationToken stop;
  uint64_t                written     = 0;
  auto                    copy        = io::copy_counted<4>(input, pipe.second, 8, [&](uint64_t n) {
    written = n;
    stop.cancel();
  });
  auto                    interrupted = race(stop.cancelled(), copy.discard());
  interrupted.await();
  EXPECT_EQ(written, 2u);
  char bytes[2];
  EXPECT_TRUE(io::read_exact(pipe.first, bytes, 2).await());
  EXPECT_TRUE(same_bytes(bytes, 2, "cc", 2));
  EXPECT_TRUE(io::write_all(pipe.second, "ok", 2).await());
  EXPECT_TRUE(io::read_exact(pipe.first, bytes, 2).await());
  EXPECT_TRUE(same_bytes(bytes, 2, "ok", 2));
}

TEST(IoTransferTest, ExactReadDistinguishesTruncationAndEmptyEof) {
  auto pipe = io::simplex(2);
  ASSERT_TRUE(transferred(pipe.second.write("ab", 2).await(), 2));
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
  LegacyShortWriter writer(1);
  EXPECT_TRUE(io::read_exact(reader, nullptr, 0).await().is_ok());
  EXPECT_TRUE(io::write_all(writer, nullptr, 0).await().is_ok());
  auto invalid_read  = io::read_exact(reader, nullptr, 1).await();
  auto invalid_write = io::write_all(writer, nullptr, 1).await();
  ASSERT_TRUE(invalid_read.is_err());
  ASSERT_TRUE(invalid_write.is_err());
  EXPECT_EQ(invalid_read.unwrap_err().kind(), io::ErrorKind::InvalidInput);
  EXPECT_EQ(invalid_write.unwrap_err().kind(), io::ErrorKind::InvalidInput);
  char byte;
  auto read  = io::read_exact(reader, &byte, 1);
  auto write = io::write_all(writer, "xy", 2);
  EXPECT_EQ(reader.calls, 0);
  EXPECT_EQ(writer.calls, 0);
  auto failed_read = read.await();
  ASSERT_TRUE(failed_read.is_err());
  EXPECT_EQ(failed_read.unwrap_err(), io::Error(io::ErrorKind::Other));
  reader.count = 2;
  EXPECT_THROW(io::read_exact(reader, &byte, 1).await(), std::logic_error);
  writer.fail_on = 2;
  auto stalled   = write.await();
  ASSERT_TRUE(stalled.is_err());
  EXPECT_EQ(stalled.unwrap_err().kind(), io::ErrorKind::WriteZero);
  EXPECT_TRUE(same_bytes(writer.bytes, "x", 1));
  writer.fail_on    = 3;
  writer.failure    = -1;
  auto failed_write = io::write_all(writer, "x", 1).await();
  ASSERT_TRUE(failed_write.is_err());
  EXPECT_EQ(failed_write.unwrap_err(), io::Error(io::ErrorKind::Other));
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
  EventLoop         loop;
  WaitScope         scope(loop);
  LegacyShortWriter writer(1);
  Vec<uint8_t>      payload;
  payload.resize(32769, static_cast<uint8_t>('y'));
  auto task =
    spawn_local([&] { return io::write_all(writer, payload.data(), payload.len()); }).join();
  auto other = spawn_local([&] {
                 EXPECT_GT(writer.calls, 0);
                 EXPECT_LT(writer.bytes.len(), payload.len());
               }).join();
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
  auto   read           = spawn_local([&] {
                return io::read_exact(reader, destination.data(), destination.len());
              }).join();
  auto   other          = spawn_local([&] {
                 observed_calls = reader.calls;
                 EXPECT_EQ(observed_calls, 64u);
                 EXPECT_EQ(reader.position, 64u);
                 EXPECT_TRUE(same_bytes(destination.data(), 64u, payload.data(), 64u));
                 EXPECT_EQ(destination[64], 0u);
               }).join();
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
  auto      sender   = spawn_local([&]() -> Promise<void> {
                  auto result = co_await io::write_all(pipe.second, "abc", 3);
                  EXPECT_TRUE(result.is_ok());
                  pipe.second.close();
                }).join();
  auto      receiver =
    spawn_local([&]() -> Promise<void> {
      char bytes[3] = {};
      auto result   = co_await io::read_exact(pipe.first, bytes, sizeof(bytes));
      EXPECT_TRUE(result.is_ok());
      EXPECT_TRUE(same_bytes(bytes, 3, "abc", 3));
      auto eof = co_await io::read_exact(pipe.first, bytes, 1);
      EXPECT_TRUE(eof.is_err() && eof.unwrap_err().kind() == io::ErrorKind::EndOfStream);
    }).join();
  all(std::move(sender), std::move(receiver)).await();
}
#endif

TEST(IoTransferTest, CopyAcceptsAnExplicitBufferSizeAndRetriesWithinEachChunk) {
  io::Take<io::Repeat> reader(io::repeat('a'), 10);
  LegacyShortWriter    writer(3);
  auto                 result = io::copy<4>(reader, writer).await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(writer.calls, 5); // 3+1, 3+1, 2
  EXPECT_TRUE(same_bytes(writer.bytes, "aaaaaaaaaa", 10));

  auto empty = io::copy<decltype(reader), LegacyShortWriter>(reader, writer).await();
  EXPECT_TRUE(empty.is_ok());
  EXPECT_EQ(writer.calls, 5);
}

TEST(IoTransferTest, CopyRetriesShortWritesWithBoundedStack) {
  EventLoop            loop;
  WaitScope            scope(loop);
  io::Take<io::Repeat> reader(io::repeat('a'), 32769);
  LegacyShortWriter    writer(1);
  auto                 task = spawn_local([&] { return io::copy(reader, writer); }).join();
  ASSERT_TRUE(task.await().is_ok());
  Vec<uint8_t> expected;
  expected.resize(32769, static_cast<uint8_t>('a'));
  EXPECT_TRUE(same_bytes(writer.bytes, expected.data(), expected.len()));
}

TEST(IoTransferTest, LegacySignedCountsSupportShortReadsWritesAndEof) {
  struct LegacyReader {
    Promise<ssize_t> read(void *dst, size_t len) {
      if (!len || position == 3) return resolve<ssize_t>(0);
      *static_cast<char *>(dst) = "abc"[position++];
      return resolve<ssize_t>(1);
    }
    size_t position = 0;
  } source;
  LegacyShortWriter writer(1);
  ASSERT_TRUE(io::copy(source, writer).await().is_ok());
  EXPECT_TRUE(same_bytes(writer.bytes, "abc", 3));
  LegacyReader reader;
  auto         data = io::read_all(reader).await();
  ASSERT_TRUE(data.is_ok());
  EXPECT_TRUE(same_bytes(*data, "abc", 3));
  LegacyReader exact;
  char         bytes[3] = {};
  ASSERT_TRUE(io::read_exact(exact, bytes, sizeof(bytes)).await().is_ok());
  EXPECT_TRUE(same_bytes(bytes, sizeof(bytes), "abc", 3));
}

TEST(IoTransferTest, CopyReportsFailedReadsAndWrites) {
  struct FailedReader {
    Promise<ssize_t> read(void *, size_t) {
      return resolve<ssize_t>(-1);
    }
  } failed;
  auto data = io::read_all(failed).await();
  ASSERT_TRUE(data.is_err());
  EXPECT_EQ(data.unwrap_err(), io::Error(io::ErrorKind::Other));
  LegacyShortWriter output(2);
  auto              read = io::copy(failed, output).await();
  ASSERT_TRUE(read.is_err());
  EXPECT_EQ(read.unwrap_err(), io::Error(io::ErrorKind::Other));
  EXPECT_EQ(output.calls, 0);
  for (int error : {0, -1}) {
    io::Take<io::Repeat> input(io::repeat('x'), 6);
    LegacyShortWriter    writer(2);
    writer.fail_on = 2;
    writer.failure = error;
    auto result    = io::copy(input, writer).await();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err(),
              io::Error(error ? io::ErrorKind::Other : io::ErrorKind::WriteZero));
    EXPECT_TRUE(same_bytes(writer.bytes, "xx", 2));
  }
}

TEST(IoTransferTest, NativeReadErrorSurvivesPartialProgress) {
  const uint8_t    prefix[] = {'a', 'b'};
  const auto       failure  = io::Error::from_errno(ECONNRESET);
  TightShortReader source(prefix, sizeof(prefix));
  source.terminal = err(failure);

  auto reader = source;
  auto data   = io::read_all(reader).await();
  ASSERT_TRUE(data.is_err());
  EXPECT_EQ(data.unwrap_err(), failure);
  EXPECT_EQ(reader.position, sizeof(prefix));

  auto    exact    = source;
  uint8_t bytes[3] = {};
  auto    read     = io::read_exact(exact, bytes, sizeof(bytes)).await();
  ASSERT_TRUE(read.is_err());
  EXPECT_EQ(read.unwrap_err(), failure);
  EXPECT_TRUE(same_bytes(bytes, sizeof(bytes), "ab\0", 3));

  auto pipe   = io::simplex(3);
  auto copied = io::copy(source, pipe.second).await();
  ASSERT_TRUE(copied.is_err());
  EXPECT_EQ(copied.unwrap_err(), failure);
  pipe.second.close();
  auto written = io::read_all(pipe.first).await();
  ASSERT_TRUE(written.is_ok());
  EXPECT_TRUE(same_bytes(*written, prefix, sizeof(prefix)));
}

TEST(IoTransferTest, RetryFlushKeepsOnlyTheUnwrittenSuffix) {
  for (int error : {0, -1}) {
    io::BufWriter<LegacyShortWriter> writer(LegacyShortWriter(2));
    writer.inner().fail_on = 2;
    writer.inner().failure = error;
    ASSERT_TRUE(transferred(writer.write("abcdef", 6).await(), 6));
    auto result = writer.flush().await();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err(),
              io::Error(error ? io::ErrorKind::Other : io::ErrorKind::WriteZero));
    EXPECT_TRUE(same_bytes(writer.inner().bytes, "ab", 2));
    ASSERT_TRUE(writer.flush().await().is_ok());
    ASSERT_TRUE(writer.flush().await().is_ok());
    EXPECT_TRUE(same_bytes(writer.inner().bytes, "abcdef", 6));
  }
}

TEST(IoTransferTest, ReturningBufferedOperationsFromSpawnWorksWithEitherFiberSetting) {
  EventLoop                        loop;
  WaitScope                        scope(loop);
  auto                             pipe = io::simplex(2);
  io::BufReader<io::SimplexReader> reader(std::move(pipe.first));
  io::BufWriter<io::SimplexWriter> writer(std::move(pipe.second));
  auto consumer = spawn_local([&] { return io::read_all(reader); }).join();
  auto producer = spawn_local([&] {
                    return writer.write("abcdef", 6).then([&](io::Result<size_t> n) {
                      EXPECT_TRUE(transferred(n, 6));
                      return writer.flush().then([&](io::Result<void> result) {
                        EXPECT_TRUE(result.is_ok());
                        writer.inner().close();
                      });
                    });
                  }).join();
  auto                             bytes    = consumer.await();
  producer.await();
  ASSERT_TRUE(bytes.is_ok());
  EXPECT_TRUE(same_bytes(*bytes, "abcdef", 6));
}

TEST(IoTransferTest, PendingFlushCanBeCancelledAndRetried) {
  auto                             pipe = io::simplex(2);
  io::BufWriter<io::SimplexWriter> writer(std::move(pipe.second));
  ASSERT_TRUE(transferred(writer.write("abcd", 4).await(), 4));
  ASSERT_FALSE(timeout(0, writer.flush()).await());
  char bytes[4] = {};
  ASSERT_TRUE(transferred(pipe.first.read(bytes, 2).await(), 2));
  EXPECT_TRUE(same_bytes(bytes, 2, "ab", 2));
  ASSERT_TRUE(writer.flush().await().is_ok());
  ASSERT_TRUE(transferred(pipe.first.read(bytes + 2, 2).await(), 2));
  EXPECT_TRUE(same_bytes(bytes, 4, "abcd", 4));
}

TEST(IoTransferTest, ConcurrentReadCannotReplaceFirstWaiter) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe  = io::duplex(1);
  char      first = 0, second = 0;
  auto      read = spawn_local([&] { return pipe.first.read(&first, 1); }).join();
  loop.run(RunMode::NoWait);
  EXPECT_THROW(pipe.first.read(&second, 1).await(), std::logic_error);
  ASSERT_TRUE(transferred(pipe.second.write("ab", 2).await(), 1));
  ASSERT_TRUE(transferred(read.await(), 1));
  EXPECT_EQ(first, 'a');
  pipe.second.close();
  auto closed = pipe.second.write("b", 1).await();
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().kind(), io::ErrorKind::BrokenPipe);
  EXPECT_TRUE(transferred(pipe.first.read(&second, 1).await(), 0));
}

TEST(IoTransferTest, DroppingAnEmptyReadReleasesItsSlot) {
  EXPECT_THROW(io::simplex(0), std::invalid_argument);
  EXPECT_THROW(io::duplex(0), std::invalid_argument);
  auto pipe = io::simplex(1);
  char byte = 0;
  EXPECT_TRUE(transferred(pipe.first.read(&byte, 0).await(), 0));
  auto fallback = resolve(io::Result<size_t>(err, io::Error(io::ErrorKind::TimedOut)));
  auto result   = race(pipe.first.read(&byte, 1), std::move(fallback)).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), io::ErrorKind::TimedOut);
  ASSERT_TRUE(transferred(pipe.second.write("x", 1).await(), 1));
  EXPECT_TRUE(transferred(pipe.first.read(&byte, 1).await(), 1));
  EXPECT_EQ(byte, 'x');
}

TEST(IoTransferTest, PendingTakeReadSurvivesMoveAndDestruction) {
  EventLoop                   loop;
  WaitScope                   scope(loop);
  auto                        pipe     = io::simplex(4);
  char                        bytes[4] = {};
  Promise<io::Result<size_t>> pending;
  {
    io::Take<io::SimplexReader> first(std::move(pipe.first), 2);
    pending = spawn_local([&] { return first.read(bytes, sizeof(bytes)); }).join();
    loop.run(RunMode::NoWait);
    auto second = std::move(first);
    EXPECT_EQ(second.remaining(), 2u);
    EXPECT_THROW(second.read(bytes, 1).await(), std::logic_error);
  }
  ASSERT_TRUE(transferred(pipe.second.write("abcd", 4).await(), 4));
  EXPECT_TRUE(transferred(pending.await(), 2));
  EXPECT_TRUE(same_bytes(bytes, 2, "ab", 2));
}

TEST(IoTransferTest, CancelledTakeReadReleasesSlotAndPreservesLimit) {
  auto                        pipe = io::simplex(4);
  io::Take<io::SimplexReader> reader(std::move(pipe.first), 2);
  char                        bytes[4] = {};
  EXPECT_TRUE(transferred(reader.read(bytes, 0).await(), 0));
  EXPECT_FALSE(timeout(0, reader.read(bytes, 4)).await());
  EXPECT_EQ(reader.remaining(), 2u);
  auto next = reader.read(bytes, 4);
  ASSERT_TRUE(transferred(pipe.second.write("abc", 3).await(), 3));
  EXPECT_TRUE(transferred(reader.read(bytes, 1).await(), 1));
  EXPECT_EQ(bytes[0], 'a');
  EXPECT_EQ(reader.remaining(), 1u);
  EXPECT_TRUE(transferred(next.await(), 1));
  EXPECT_EQ(bytes[0], 'b');
  EXPECT_TRUE(transferred(reader.read(bytes, 4).await(), 0));
  EXPECT_EQ(reader.remaining(), 0u);
}

TEST(IoTransferTest, AlwaysReadyCopyYieldsToOtherTasksAndAbort) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      executor = Executor::current();
  auto      source   = io::repeat();
  auto      sink     = io::sink();
  auto      task     = executor.spawn([&] { return io::copy(source, sink); });
  auto      stop     = spawn_local([&] { task.abort(); }).join();
  EXPECT_THROW(task.join().await(), TaskCancelled);
  stop.await();
}

TEST(IoTransferTest, DirectAndFiberWaitDispatchTimersDuringReadyCopy) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      check = [] {
    // Finite input keeps a regression from hanging the test runner.
    io::Take<io::Repeat> source(io::repeat(), 4096);
    auto                 sink     = io::sink();
    uint64_t             progress = 0;
    auto copy = io::copy_counted<1>(source, sink, UINT64_MAX, [&](uint64_t n) { progress = n; });
    auto deadline =
      after(0).then([] { return io::Result<uint64_t>(err, io::Error(io::ErrorKind::TimedOut)); });
    auto result = race(std::move(deadline), std::move(copy)).await();
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(result.unwrap_err().kind(), io::ErrorKind::TimedOut);
    EXPECT_GT(progress, 0u);
    EXPECT_LT(progress, 4096u);
  };
  check();
#if XPP_FIBER
  fiber(check).await();
#endif
}

} // namespace
} // namespace xpp
