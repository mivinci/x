/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * async_fd_test.cpp — Tests for xpp::io::AsyncFd.
 */
#include <fcntl.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <stdexcept>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/io/async_fd.h>
#include <xpp/promise.h>
#include <xpp/spawn.h>

#include <x/base/event.h>

/* ── Test fixture: socketpair ───────────────────────────────────────── */

class IoAsyncFdTest : public ::testing::Test {
protected:
  int sv[2] = {-1, -1};

  void SetUp() override {
    ASSERT_EQ(socketpair(AF_UNIX, SOCK_STREAM, 0, sv), 0);
    // Set non-blocking
    for (int i = 0; i < 2; ++i) {
      int flags = fcntl(sv[i], F_GETFL, 0);
      fcntl(sv[i], F_SETFL, flags | O_NONBLOCK);
    }
  }

  void TearDown() override {
    for (int i = 0; i < 2; ++i) {
      if (sv[i] >= 0) close(sv[i]);
    }
  }
};

/* ── Basic registration ────────────────────────────────────────────── */

TEST_F(IoAsyncFdTest, CreateAndDestroy) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  {
    xpp::io::AsyncFd fd(sv[0]);
    EXPECT_EQ(fd.fd(), sv[0]);
    EXPECT_FALSE(fd.is_closed());
  }
  // ~AsyncFd deregisters but does NOT close fd
  EXPECT_EQ(write(sv[1], "x", 1), 1); // sv[0] still usable
}

/* ── readable() ────────────────────────────────────────────────────── */

TEST_F(IoAsyncFdTest, ReadableImmediate) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);
  write(sv[1], "hello", 5); // make sv[0] readable

  // Should resolve immediately — data already available
  fd.readable().await();
  SUCCEED();
}

TEST_F(IoAsyncFdTest, ReadableDeferred) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);

  // Write from another thread after 50ms
  std::thread t([this]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    write(sv[1], "data", 4);
  });

  // readable() should block until data arrives
  fd.readable().await();
  t.join();
  SUCCEED();
}

/* ── read() ────────────────────────────────────────────────────────── */

TEST_F(IoAsyncFdTest, ReadFastPath) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);
  write(sv[1], "hello", 5);

  char    buf[64] = {};
  ssize_t n       = xpp::io::read(fd, buf, sizeof(buf)).await();
  EXPECT_EQ(n, 5);
  buf[n] = '\0';
  EXPECT_STREQ(buf, "hello");
}

TEST_F(IoAsyncFdTest, ReadSlowPath) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);

  std::thread t([this]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    write(sv[1], "deferred", 8);
  });

  char    buf[64] = {};
  ssize_t n       = xpp::io::read(fd, buf, sizeof(buf)).await();
  EXPECT_EQ(n, 8);
  buf[n] = '\0';
  EXPECT_STREQ(buf, "deferred");
  t.join();
}

/* ── write() ───────────────────────────────────────────────────────── */

TEST_F(IoAsyncFdTest, WriteFastPath) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);

  ssize_t n = xpp::io::write(fd, "write test", 10).await();
  EXPECT_EQ(n, 10);

  // Verify on other end
  char    buf[64] = {};
  ssize_t r       = read(sv[1], buf, sizeof(buf));
  EXPECT_EQ(r, 10);
  buf[r] = '\0';
  EXPECT_STREQ(buf, "write test");
}

TEST_F(IoAsyncFdTest, WriteSlowPath) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);

  // Fill the send buffer to trigger EAGAIN
  char big[65536];
  memset(big, 'x', sizeof(big));
  size_t total_sent = 0;
  while (true) {
    ssize_t n = ::send(sv[0], big, sizeof(big), MSG_DONTWAIT);
    if (n < 0) break;
    total_sent += static_cast<size_t>(n);
  }

  // Now write() should hit EAGAIN, wait for writable
  std::thread t([this]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    // Drain the other end to make sv[0] writable again
    char buf[65536];
    while (::recv(sv[1], buf, sizeof(buf), MSG_DONTWAIT) > 0) {}
  });

  ssize_t n = xpp::io::write(fd, "ok", 2).await();
  EXPECT_EQ(n, 2);
  t.join();
}

/* ── close() ───────────────────────────────────────────────────────── */

TEST_F(IoAsyncFdTest, CloseWakesReadable) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);

  auto waiting = fd.readable();
  fd.close();
  waiting.await();
  EXPECT_TRUE(fd.is_closed());
}

TEST_F(IoAsyncFdTest, ReadRearmsWhenReadinessHasBeenConsumed) {
  xpp::EventLoop      loop;
  xpp::WaitScope      scope(loop);
  xpp::io::AsyncFd    fd(sv[0]);
  char                byte    = 0;
  auto                pending = xpp::_::_extract_node(xpp::io::read(fd, &byte, 1));
  xpp::PromiseContext cx;
  ASSERT_FALSE(pending->poll(cx));
  for (int i = 0; i < 256; ++i) {
    // Another nonblocking user of the borrowed descriptor can consume the
    // byte between a readiness notification and the next poll.
    ASSERT_EQ(::write(sv[1], "a", 1), 1);
    xEventLoopRun(loop.handle(), X_RUN_NOWAIT);
    char consumed;
    ASSERT_EQ(::read(sv[0], &consumed, 1), 1);
    ASSERT_FALSE(pending->poll(cx));
  }
  ASSERT_EQ(::write(sv[1], "b", 1), 1);
  xEventLoopRun(loop.handle(), X_RUN_NOWAIT);
  auto result = pending->poll(cx);
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap(), 1);
  EXPECT_EQ(byte, 'b');
}

TEST_F(IoAsyncFdTest, ReadKeepsItsSlotUntilCompletionOrDrop) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);
  char             byte    = 0;
  auto             pending = xpp::io::read(fd, &byte, 1);
  ASSERT_EQ(::write(sv[1], "a", 1), 1);
  xEventLoopRun(loop.handle(), X_RUN_NOWAIT);
  ASSERT_THROW(xpp::io::read(fd, &byte, 1).await(), std::logic_error);
  ASSERT_THROW(fd.readable().await(), std::logic_error);
  pending = {};
  ASSERT_EQ(xpp::io::read(fd, &byte, 1).await(), 1);
  EXPECT_EQ(byte, 'a');
}

TEST_F(IoAsyncFdTest, ReadRetriesInItsOwningWaitScope) {
  xpp::EventLoop        loop;
  char                  byte = 0;
  xpp::io::AsyncFd      fd(-1);
  xpp::Promise<ssize_t> pending;
  {
    xpp::WaitScope scope(loop);
    fd      = xpp::io::AsyncFd(sv[0]);
    pending = xpp::io::read(fd, &byte, 1);
  }
  EXPECT_THROW(pending.await(), xpp::BlockingAwaitError);
  xpp::WaitScope scope(loop);
  ASSERT_EQ(::write(sv[1], "x", 1), 1);
  ASSERT_EQ(pending.await(), 1);
  EXPECT_EQ(byte, 'x');
}

TEST_F(IoAsyncFdTest, DeliveredReadinessStillRequiresTheOwnerForTheSyscall) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);
  char             byte    = 0;
  auto             pending = xpp::io::read(fd, &byte, 1);
  ASSERT_EQ(::write(sv[1], "x", 1), 1);
  loop.run(xpp::RunMode::NoWait);
  {
    xpp::EventLoop other;
    xpp::WaitScope nested(other);
    EXPECT_THROW(pending.await(), xpp::BlockingAwaitError);
    EXPECT_EQ(byte, 0);
  }
  ASSERT_TRUE(pending);
  EXPECT_EQ(pending.await(), 1);
  EXPECT_EQ(byte, 'x');
}

TEST_F(IoAsyncFdTest, ForeignTaskCannotDrivePendingDescriptor) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);
  char             byte    = 0;
  auto             pending = xpp::io::read(fd, &byte, 1);
  {
    xpp::EventLoop other;
    xpp::WaitScope nested(other);
    auto           task = xpp::spawn(std::move(pending));
    other.run(xpp::RunMode::NoWait);
    // Complete the original I/O if a faulty implementation left it pending.
    ASSERT_EQ(::write(sv[1], "y", 1), 1);
    {
      xpp::WaitScope drive(loop);
      loop.run(xpp::RunMode::NoWait);
    }
    EXPECT_THROW(task.await(), std::logic_error);
  }
  ASSERT_EQ(byte, 0);
  EXPECT_EQ(xpp::io::read(fd, &byte, 1).await(), 1);
  EXPECT_EQ(byte, 'y');
}

TEST_F(IoAsyncFdTest, SecondReadableRejectsWithoutReplacingFirst) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);

  auto first  = fd.readable();
  auto second = fd.readable();

  EXPECT_THROW(second.await(), std::logic_error);
  ASSERT_EQ(write(sv[1], "data", 4), 4);
  first.await();
  SUCCEED();
}

TEST_F(IoAsyncFdTest, SecondReadableThenCloseSettlesBothPromises) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);

  auto first  = fd.readable();
  auto second = fd.readable();

  EXPECT_THROW(second.await(), std::logic_error);
  fd.close();
  first.await();
  SUCCEED();
}

TEST_F(IoAsyncFdTest, SecondWritableRejectsWithoutReplacingFirst) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);

  auto first  = fd.writable();
  auto second = fd.writable();

  EXPECT_THROW(second.await(), std::logic_error);
  first.await();
  SUCCEED();
}

TEST_F(IoAsyncFdTest, ParallelReadAndWriteWaitersAreIndependent) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);

  auto read_wait  = fd.readable();
  auto write_wait = fd.writable();

  ASSERT_EQ(write(sv[1], "parallel", 8), 8);
  read_wait.await();
  write_wait.await();
  SUCCEED();
}

TEST_F(IoAsyncFdTest, DestroyingFirstWaiterAllowsNewWaiter) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);

  {
    auto wait = fd.readable();
    (void)wait;
  }

  auto replacement = fd.readable();
  ASSERT_EQ(write(sv[1], "again", 5), 5);
  replacement.await();
  SUCCEED();
}

TEST_F(IoAsyncFdTest, CloseSettlesPendingWaitersInBothDirections) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);

  auto read_wait  = fd.readable();
  auto write_wait = fd.writable();

  fd.close();

  read_wait.await();
  write_wait.await();
  EXPECT_TRUE(fd.is_closed());
}

TEST_F(IoAsyncFdTest, CloseOwnershipControlsDescriptor) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  {
    xpp::io::AsyncFd borrowed(sv[0], false);
    borrowed.close();
    EXPECT_GE(::fcntl(sv[0], F_GETFD), 0);
  }

  {
    xpp::io::AsyncFd owned(sv[1], true);
    owned.close();
    errno = 0;
    EXPECT_EQ(::fcntl(sv[1], F_GETFD), -1);
    EXPECT_EQ(errno, EBADF);
    sv[1] = -1;
  }
}

TEST_F(IoAsyncFdTest, RegistrationFailureRejectsReadinessWaits) {
  ASSERT_EQ(xEventLoopCurrent(), nullptr);
  xpp::io::AsyncFd fd(sv[0]);

  EXPECT_THROW(fd.readable().await(), std::runtime_error);
  EXPECT_THROW(fd.writable().await(), std::runtime_error);
}

TEST_F(IoAsyncFdTest, MoveWhileWaitingKeepsTheRegistration) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd original(sv[0]);
  auto             waiting = original.readable();
  xpp::io::AsyncFd moved(std::move(original));
  ASSERT_EQ(::write(sv[1], "a", 1), 1);
  waiting.await();
  char byte;
  ASSERT_EQ(::read(moved.fd(), &byte, 1), 1);
  auto again = moved.readable();
  ASSERT_EQ(::write(sv[1], "b", 1), 1);
  again.await();
  ASSERT_EQ(::read(moved.fd(), &byte, 1), 1);
  EXPECT_EQ(byte, 'b');
}

TEST_F(IoAsyncFdTest, ClosedReadDoesNotConsumeDataFromBorrowedDescriptor) {
  xpp::EventLoop   loop;
  xpp::WaitScope   scope(loop);
  xpp::io::AsyncFd fd(sv[0]);
  char             byte    = 0;
  auto             pending = xpp::io::read(fd, &byte, 1);
  fd.close();
  ASSERT_EQ(::write(sv[1], "a", 1), 1);
  EXPECT_EQ(pending.await(), -1);
  EXPECT_EQ(byte, 0);
  EXPECT_EQ(::read(sv[0], &byte, 1), 1);
}

TEST_F(IoAsyncFdTest, LoopShutdownReleasesOutstandingWaiters) {
  xpp::io::AsyncFd   fd(-1);
  xpp::Promise<void> pending;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    fd      = xpp::io::AsyncFd(sv[0]);
    pending = fd.readable();
  }
  EXPECT_TRUE(fd.is_closed());
  EXPECT_THROW(pending.await(), xpp::TaskCancelled);
  EXPECT_GE(::fcntl(sv[0], F_GETFD), 0);
}

TEST_F(IoAsyncFdTest, MoveConstruct) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd a(sv[0]);
  xpp::io::AsyncFd b(std::move(a));

  EXPECT_EQ(b.fd(), sv[0]);
  EXPECT_TRUE(a.is_closed());
  EXPECT_FALSE(b.is_closed());

  // b should still work
  write(sv[1], "moved", 5);
  char    buf[64] = {};
  ssize_t n       = xpp::io::read(b, buf, sizeof(buf)).await();
  EXPECT_EQ(n, 5);
}

/* ── Promise destroyed before event ────────────────────────────────── */

TEST_F(IoAsyncFdTest, PromiseDestroyedBeforeEvent) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::io::AsyncFd fd(sv[0]);

  {
    auto p = fd.readable();
    (void)p;
    // p destroyed — PromiseResolver's ArcWeak fails to upgrade
  }

  // Write data — on_event should try to resolve, but waiter is gone
  write(sv[1], "safe", 4);

  // Should not crash, readiness is tracked
  fd.readable().await();
  SUCCEED();
}
