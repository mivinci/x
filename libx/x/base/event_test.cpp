/*
 * Copyright 2025 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * event_test.cpp - Unit tests for xEventLoop
 */

#include <atomic>
#include <chrono>
#include <cstring>
#include <ctime>
#include <future>
#include <thread>
#include <vector>

#include <x/base/event.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <pthread.h>
#include <unistd.h>
#endif

#include "event_private.h"

#include <gtest/gtest.h>

#include <x/base/task.h>
#include <x/base/test_helper.h>

/* ───────────────────── Helpers ───────────────────── */

using ms = std::chrono::milliseconds;

static void sleep_ms(int n) {
  std::this_thread::sleep_for(ms(n));
}

/* Create a non-blocking socket pair (cross-platform). Returns 0 on success. */
static int make_pipe(int fds[2]) {
#ifdef _WIN32
  /* Ensure Winsock is initialized */
  static bool wsa_init = false;
  if (!wsa_init) {
    WSADATA d;
    WSAStartup(MAKEWORD(2, 2), &d);
    wsa_init = true;
  }
  /* Create a loopback socket pair */
  SOCKET listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (listener == INVALID_SOCKET) return -1;

  struct sockaddr_in addr;
  memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = 0;
  if (bind(listener, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    closesocket(listener);
    return -1;
  }
  if (listen(listener, 1) != 0) {
    closesocket(listener);
    return -1;
  }
  int addrlen = sizeof(addr);
  if (getsockname(listener, (struct sockaddr *)&addr, &addrlen) != 0) {
    closesocket(listener);
    return -1;
  }

  SOCKET conn = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (conn == INVALID_SOCKET) {
    closesocket(listener);
    return -1;
  }
  if (connect(conn, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
    closesocket(listener);
    closesocket(conn);
    return -1;
  }

  SOCKET acceptor = accept(listener, NULL, NULL);
  closesocket(listener);
  if (acceptor == INVALID_SOCKET) {
    closesocket(conn);
    return -1;
  }

  /* Set non-blocking */
  u_long mode = 1;
  ioctlsocket(acceptor, FIONBIO, &mode);
  ioctlsocket(conn, FIONBIO, &mode);

  fds[0] = static_cast<int>(acceptor);
  fds[1] = static_cast<int>(conn);
  return 0;
#else
  if (pipe(fds) != 0) return -1;
  fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL, 0) | O_NONBLOCK);
  fcntl(fds[1], F_SETFL, fcntl(fds[1], F_GETFL, 0) | O_NONBLOCK);
  return 0;
#endif
}

static void close_fd(int fd) {
#ifdef _WIN32
  closesocket((SOCKET)fd);
#else
  close(fd);
#endif
}

/* Drain all data from a non-blocking fd. */
static void drain_fd(int fd) {
  char buf[256];
#ifdef _WIN32
  while (recv((SOCKET)fd, buf, sizeof(buf), 0) > 0)
    ;
#else
  while (read(fd, buf, sizeof(buf)) > 0)
    ;
#endif
}

static void write_fd(int fd, const char *data, size_t len) {
#ifdef _WIN32
  send((SOCKET)fd, data, static_cast<int>(len), 0);
#else
  write(fd, data, len);
#endif
}

/* ───────────────────── Create / Destroy ───────────────────── */

TEST(EventLifecycle, CreateAndDestroy) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventLifecycle, DestroyNull) {
  xEventLoopDestroy(NULL); /* must not crash */
}

TEST(EventLifecycle, DestroyWithRegisteredSources) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xEventSource src = xEventAdd(fds[0], xEvent_Read, [](int, xEventMask, void *) {}, nullptr);
  ASSERT_NE(src, nullptr);

  /* Destroy without removing source — must not crash or leak */
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

/* ───────────────────── Add / Del ───────────────────── */

TEST(EventAddDel, AddAndDel) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xEventSource src = xEventAdd(fds[0], xEvent_Read, [](int, xEventMask, void *) {}, nullptr);
  ASSERT_NE(src, nullptr);

  EXPECT_EQ(xEventDel(src), xErrno_Ok);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST(EventAddDel, AddNullCallback) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xEventSource src = xEventAdd(fds[0], xEvent_Read, NULL, nullptr);
  EXPECT_EQ(src, nullptr);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST(EventAddDel, DelNullArgs) {
  EXPECT_EQ(xEventDel(NULL), xErrno_InvalidArg);
}

TEST(EventAddDel, AddMultipleSources) {
  const int    N = 8;
  int          pipes[N][2];
  xEventSource srcs[N];

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  for (int i = 0; i < N; i++) {
    ASSERT_EQ(make_pipe(pipes[i]), 0);
    srcs[i] = xEventAdd(pipes[i][0], xEvent_Read, [](int, xEventMask, void *) {}, nullptr);
    ASSERT_NE(srcs[i], nullptr);
  }

  /* Remove in reverse order */
  for (int i = N - 1; i >= 0; i--) {
    EXPECT_EQ(xEventDel(srcs[i]), xErrno_Ok);
    close_fd(pipes[i][0]);
    close_fd(pipes[i][1]);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* ───────────────────── Read events ───────────────────── */

TEST(EventRead, SingleReadEvent) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  struct Ctx {
    int        fd;
    xEventMask mask;
    int        count;
  } ctx = {-1, 0, 0};

  xEventSource src = xEventAdd(
    fds[0], xEvent_Read,
    [](int fd, xEventMask mask, void *arg) {
      auto *c = static_cast<Ctx *>(arg);
      c->fd   = fd;
      c->mask = mask;
      c->count++;
      drain_fd(fd);
    },
    &ctx);
  ASSERT_NE(src, nullptr);

  /* Write data to trigger read event */
  write_fd(fds[1], "hello", 5);

  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(ctx.fd, fds[0]);
  EXPECT_TRUE(ctx.mask & xEvent_Read);
  EXPECT_EQ(ctx.count, 1);

  xEventDel(src);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST(EventRead, MultipleReadEvents) {
  const int N = 4;
  int       pipes[N][2];
  int       counts[N] = {};

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  struct Ctx {
    int *count;
    int  rfd;
  };
  std::vector<Ctx> ctxs(N);
  xEventSource     srcs[N];

  for (int i = 0; i < N; i++) {
    ASSERT_EQ(make_pipe(pipes[i]), 0);
    ctxs[i] = {&counts[i], pipes[i][0]};
    srcs[i] = xEventAdd(
      pipes[i][0], xEvent_Read,
      [](int fd, xEventMask, void *arg) {
        auto *c = static_cast<Ctx *>(arg);
        (*c->count)++;
        drain_fd(fd);
      },
      &ctxs[i]);
    ASSERT_NE(srcs[i], nullptr);
  }

  /* Write to all pipes */
  for (int i = 0; i < N; i++)
    write_fd(pipes[i][1], "x", 1);

  xEventLoopRun(loop, X_RUN_ONCE);

  for (int i = 0; i < N; i++) {
    EXPECT_EQ(counts[i], 1);
    xEventDel(srcs[i]);
    close_fd(pipes[i][0]);
    close_fd(pipes[i][1]);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* ───────────────────── Write events ───────────────────── */

TEST(EventWrite, WriteReady) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  std::atomic<int> fired{0};

  xEventSource src = xEventAdd(
    fds[1], xEvent_Write,
    [](int, xEventMask mask, void *arg) {
      auto *f = static_cast<std::atomic<int> *>(arg);
      if (mask & xEvent_Write) f->fetch_add(1);
    },
    &fired);
  ASSERT_NE(src, nullptr);

  /* Pipe write end should be immediately writable */
  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_GE(fired.load(), 1);

  xEventDel(src);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

/* ───────────────────── Mod ───────────────────── */

TEST(EventMod, SwitchReadToWrite) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xEventMask last_mask = 0;

  xEventSource src = xEventAdd(
    fds[1], xEvent_Read,
    [](int, xEventMask mask, void *arg) { *static_cast<xEventMask *>(arg) = mask; }, &last_mask);
  ASSERT_NE(src, nullptr);

  /* No data to read — wait briefly, no read event expected */
  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 50, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }

  /* Switch to write — pipe write end is writable */
  EXPECT_EQ(xEventMod(src, xEvent_Write), xErrno_Ok);

  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 50, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }
  EXPECT_TRUE(last_mask & xEvent_Write);

  xEventDel(src);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST(EventMod, NullArgs) {
  EXPECT_EQ(xEventMod(NULL, xEvent_Read), xErrno_InvalidArg);
}

/* ───────────────────── Timeout ───────────────────── */

TEST(EventTimeout, ZeroTimeoutReturnsImmediately) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  auto start   = std::chrono::steady_clock::now();
  int  n       = xEventLoopRun(loop, X_RUN_NOWAIT);
  auto elapsed = std::chrono::steady_clock::now() - start;

  EXPECT_EQ(n, 0);
  EXPECT_LT(std::chrono::duration_cast<ms>(elapsed).count(), 50);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventTimeout, TimesOutWhenNoEvents) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  auto   start = std::chrono::steady_clock::now();
  xTimer t =
    xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop, NULL, 80, 0);
  xEventLoopRun(loop, X_RUN_DEFAULT);
  if (t) xTimerStop(t);
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();

  EXPECT_GE(elapsed, 50); /* should have waited ~80ms */

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* ───────────────────── Wake ───────────────────── */

TEST(EventWake, WakeFromAnotherThread) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  std::thread waker([&]() {
    sleep_ms(50);
    xEventLoopWake(loop);
  });

  auto start = std::chrono::steady_clock::now();
  xEventLoopRun(loop, X_RUN_ONCE); /* long timeout, should be woken early */
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();

  /* Should have returned well before the 5s timeout */
  EXPECT_LT(elapsed, 2000);

  waker.join();
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventWake, MultipleWakesCoalesce) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  /* Send multiple wakes before waiting */
  for (int i = 0; i < 10; i++)
    EXPECT_EQ(xEventLoopWake(loop), xErrno_Ok);

  /* Should return immediately, not hang */
  xEventLoopRun(loop, X_RUN_ONCE);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventWake, NullArg) {
  EXPECT_EQ(xEventLoopWake(nullptr), xErrno_InvalidArg);
}

/* ───────────────────── X_RUN_WAIT ───────────────────── */

/* An idle loop (no sources, no timers): X_RUN_WAIT must block until a
 * post from another thread arrives — and must not spin meanwhile. */
TEST(EventRunWait, BlocksOnIdleLoopUntilPost) {
  auto cpu_millis = []() -> long long {
#ifdef _WIN32
    FILETIME create, exit, kernel, user;
    if (!GetThreadTimes(GetCurrentThread(), &create, &exit, &kernel, &user)) return -1;
    auto ticks = [](FILETIME time) {
      return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    };
    return (ticks(kernel) + ticks(user)) / 10000;
#else
    return static_cast<long long>(clock()) * 1000 / CLOCKS_PER_SEC;
#endif
  };
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  std::atomic<bool> ran{false};
  std::thread       poster([&]() {
    sleep_ms(100);
    xEventLoopPost(loop, [](void *a) { static_cast<std::atomic<bool> *>(a)->store(true); }, &ran);
  });

  auto start = std::chrono::steady_clock::now();
  auto cpu0  = cpu_millis();
  EXPECT_GE(cpu0, 0);
  while (!ran.load())
    xEventLoopRun(loop, X_RUN_WAIT);
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();
  auto cpu_ms  = cpu_millis() - cpu0;
  EXPECT_GE(cpu_ms, 0);

  EXPECT_GE(elapsed, 80);
  EXPECT_LT(elapsed, 2000);
  EXPECT_LT(cpu_ms, 50) << "X_RUN_WAIT spun instead of blocking";

  poster.join();
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventRunWait, ReturnsOnWake) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  std::thread waker([&]() {
    sleep_ms(50);
    xEventLoopWake(loop);
  });

  auto start = std::chrono::steady_clock::now();
  xEventLoopRun(loop, X_RUN_WAIT);
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();
  EXPECT_GE(elapsed, 30);
  EXPECT_LT(elapsed, 2000);

  waker.join();
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* Queued posts are drained without blocking. */
TEST(EventRunWait, DoesNotBlockWithPendingPost) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  bool ran = false;
  xEventLoopPost(loop, [](void *a) { *static_cast<bool *>(a) = true; }, &ran);
  auto start = std::chrono::steady_clock::now();
  xEventLoopRun(loop, X_RUN_WAIT);
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();
  EXPECT_TRUE(ran);
  EXPECT_LT(elapsed, 500);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* A waiter parking inside a callback (nested X_RUN_WAIT) must not
 * swallow a stop aimed at the outer X_RUN_DEFAULT run. */
TEST(EventRunWait, NestedWaitKeepsOuterStop) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  /* Guard: a long timer keeps the outer run alive; if the stop is
   * swallowed the outer run only returns when this fires. */
  bool   guard_fired = false;
  xTimer guard =
    xTimerStart([](void *a) { *static_cast<bool *>(a) = true; }, &guard_fired, nullptr, 3000, 0);
  ASSERT_NE(guard, nullptr);

  struct Ctx {
    xEventLoop loop;
  } ctx{loop};
  xEventLoopPost(
    loop,
    [](void *a) {
      auto *c = static_cast<Ctx *>(a);
      xEventLoopStop(c->loop);
      xEventLoopRun(c->loop, X_RUN_WAIT); /* nested park step */
    },
    &ctx);

  auto start = std::chrono::steady_clock::now();
  xEventLoopRun(loop, X_RUN_DEFAULT);
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();
  EXPECT_FALSE(guard_fired);
  EXPECT_LT(elapsed, 1500) << "outer run did not stop: nested WAIT swallowed the stop";

  xTimerStop(guard);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* A nested run inside an I/O callback must not sweep (free) a source
 * that the outer dispatch still holds in its current event batch. */
TEST(EventRunWait, NestedRunDoesNotSweepOuterBatch) {
  int a[2], b[2];
  ASSERT_EQ(make_pipe(a), 0);
  ASSERT_EQ(make_pipe(b), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  struct Ctx {
    xEventLoop   loop;
    xEventSource src_a = nullptr, src_b = nullptr;
    int          hits = 0;
  } ctx;
  ctx.loop = loop;

  auto cb = [](int, xEventMask, void *arg) {
    auto *c = static_cast<Ctx *>(arg);
    if (++c->hits > 1) return; /* the other source must not fire after Del */
    /* Delete both sources (whichever fired first), then run the loop
     * nested — the other source may still sit in the outer batch. */
    xEventDel(c->src_a);
    xEventDel(c->src_b);
    xEventLoopWake(c->loop);
    xEventLoopRun(c->loop, X_RUN_WAIT);
  };
  ctx.src_a = xEventAdd(a[0], xEvent_Read, cb, &ctx);
  ctx.src_b = xEventAdd(b[0], xEvent_Read, cb, &ctx);
  ASSERT_NE(ctx.src_a, nullptr);
  ASSERT_NE(ctx.src_b, nullptr);

  write_fd(a[1], "x", 1);
  write_fd(b[1], "x", 1);
  xEventLoopRun(loop, X_RUN_ONCE); /* ASan: use-after-free if swept early */
  EXPECT_EQ(ctx.hits, 1);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(a[0]);
  close_fd(a[1]);
  close_fd(b[0]);
  close_fd(b[1]);
}

/* The caller may do work between runs: an overdue timer must fire on
 * the next run, not after a timeout computed from a stale clock. */
TEST(EventRunWait, OverdueTimerFiresPromptlyAfterCallerWork) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  bool   fired = false;
  xTimer t = xTimerStart([](void *a) { *static_cast<bool *>(a) = true; }, &fired, nullptr, 200, 0);
  ASSERT_NE(t, nullptr);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  sleep_ms(300); /* caller work: timer is now overdue */

  auto start = std::chrono::steady_clock::now();
  xEventLoopRun(loop, X_RUN_WAIT);
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();
  EXPECT_TRUE(fired);
  EXPECT_LT(elapsed, 50) << "overdue timer waited on a stale clock";

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* With only a timer pending, X_RUN_WAIT blocks until its deadline. */
TEST(EventRunWait, WakesForTimer) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  bool   fired = false;
  xTimer t = xTimerStart([](void *a) { *static_cast<bool *>(a) = true; }, &fired, nullptr, 50, 0);
  ASSERT_NE(t, nullptr);
  auto start = std::chrono::steady_clock::now();
  while (!fired)
    xEventLoopRun(loop, X_RUN_WAIT);
  auto elapsed = std::chrono::duration_cast<ms>(std::chrono::steady_clock::now() - start).count();
  EXPECT_GE(elapsed, 40);
  EXPECT_LT(elapsed, 2000);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

class EventRunRegression : public ::testing::Test {
protected:
  xEventLoop loop = nullptr;

  void SetUp() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void TearDown() override {
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }

  void run_with_watchdog(int mode) {
    std::promise<void> finished;
    auto               signal = finished.get_future();
    std::thread        watchdog([&] {
      if (signal.wait_for(ms(2000)) == std::future_status::timeout) {
        ADD_FAILURE() << "event loop blocked with work ready or all handles closed";
        xEventLoopStop(loop);
      }
    });
    xEventLoopRun(loop, mode);
    finished.set_value();
    watchdog.join();
  }

  static void nested_wait(void *arg) {
    auto loop = static_cast<xEventLoop>(arg);
    xEventLoopWake(loop);
    xEventLoopRun(loop, X_RUN_WAIT);
  }
};

#ifndef _WIN32
TEST_F(EventRunRegression, WakeDescriptorsAreNonblockingAndCloseOnExec) {
  auto *impl = static_cast<xEventLoop_ *>(loop);
  // poll has a pipe, epoll uses one eventfd and kqueue has a user event.
  if (xEventLoopFd(loop) < 0) {
    ASSERT_GE(impl->wake_rfd, 0);
    ASSERT_GE(impl->wake_wfd, 0);
  }
  for (int fd : {impl->wake_rfd, impl->wake_wfd}) {
    if (fd < 0) continue;
    int descriptor = fcntl(fd, F_GETFD);
    int status     = fcntl(fd, F_GETFL);
    ASSERT_GE(descriptor, 0);
    ASSERT_GE(status, 0);
    EXPECT_NE(descriptor & FD_CLOEXEC, 0);
    EXPECT_NE(status & O_NONBLOCK, 0);
  }
}
#endif

TEST_F(EventRunRegression, DrainsCoalescedPostsAcrossBatches) {
  // With a batch size of 16, the first iteration drains 48 posts. The
  // next pre-poll drain either empties the queue or leaves one more post.
  for (int total : {49, 65, 257}) {
    SCOPED_TRACE(total);
    int calls = 0;
    for (int index = 0; index < total; ++index) {
      ASSERT_EQ(
        xEventLoopPost(loop, [](void *arg) { ++*static_cast<int *>(arg); }, &calls), xErrno_Ok);
    }
    run_with_watchdog(X_RUN_DEFAULT);
    EXPECT_EQ(calls, total);
  }
}

TEST_F(EventRunRegression, RemainingPostsKeepExternalPollRunnable) {
  int calls = 0;
  for (int index = 0; index < 257; ++index) {
    ASSERT_EQ(
      xEventLoopPost(loop, [](void *arg) { ++*static_cast<int *>(arg); }, &calls), xErrno_Ok);
  }
  // The single backend wake has been consumed, but callbacks still remain.
  ASSERT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
  EXPECT_EQ(xEventLoopNextTimeout(loop), 0);
  run_with_watchdog(X_RUN_DEFAULT);
  EXPECT_EQ(calls, 257);
  EXPECT_EQ(xEventLoopNextTimeout(loop), -1);
}

TEST_F(EventRunRegression, NestedWaitConsumesLastPostWake) {
  ASSERT_EQ(xEventLoopPost(loop, nested_wait, loop), xErrno_Ok);
  run_with_watchdog(X_RUN_DEFAULT);
}

TEST_F(EventRunRegression, LastTimerFinishesAtDefaultEntry) {
  ASSERT_NE(xTimerStart(nested_wait, loop, nullptr, 0, 0), nullptr);
  run_with_watchdog(X_RUN_DEFAULT);
}

TEST_F(EventRunRegression, NestedWaitDispatchesRemainingTimers) {
  int  calls = 0;
  auto fire  = [](void *arg) {
    auto &count = *static_cast<int *>(arg);
    if (++count == 1) {
      xEventLoopRun(xEventLoopCurrent(), X_RUN_WAIT);
      EXPECT_EQ(count, 2);
    }
  };
  ASSERT_NE(xTimerStart(fire, &calls, nullptr, 0, 0), nullptr);
  ASSERT_NE(xTimerStart(fire, &calls, nullptr, 0, 0), nullptr);
  run_with_watchdog(X_RUN_NOWAIT);
  EXPECT_EQ(calls, 2);
}

TEST_F(EventRunRegression, NestedWaitDispatchesRemainingIO) {
  int  pipes[2][2];
  int  calls      = 0;
  auto read_ready = [](int fd, xEventMask, void *arg) {
    drain_fd(fd);
    auto &count = *static_cast<int *>(arg);
    if (++count == 1) {
      xEventLoopRun(xEventLoopCurrent(), X_RUN_WAIT);
      EXPECT_EQ(count, 2);
    }
  };
  xEventSource sources[2];
  for (int index = 0; index < 2; ++index) {
    ASSERT_EQ(make_pipe(pipes[index]), 0);
    sources[index] = xEventAdd(pipes[index][0], xEvent_Read, read_ready, &calls);
    ASSERT_NE(sources[index], nullptr);
    write_fd(pipes[index][1], "x", 1);
  }
  run_with_watchdog(X_RUN_WAIT);
  EXPECT_EQ(calls, 2);
  for (int index = 0; index < 2; ++index) {
    xEventDel(sources[index]);
    close_fd(pipes[index][0]);
    close_fd(pipes[index][1]);
  }
}

TEST_F(EventRunRegression, WakeCallbackCanWaitForAlreadyPolledIO) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);
  bool read = false;
  auto src  = xEventAdd(
    fds[0], xEvent_Read,
    [](int fd, xEventMask, void *arg) {
      drain_fd(fd);
      *static_cast<bool *>(arg) = true;
    },
    &read);
  ASSERT_NE(src, nullptr);

  // Queue the read first. Fill the pre-poll batch so the last post runs
  // when the wake and the read have both been collected by the backend.
  write_fd(fds[1], "x", 1);
  for (int i = 0; i < EVENT_DONE_BATCH_MAX; ++i)
    ASSERT_EQ(xEventLoopPost(loop, [](void *) {}, nullptr), xErrno_Ok);
  auto on_wake = [](void *arg) {
    auto &read = *static_cast<bool *>(arg);
    ASSERT_FALSE(read);
    xEventLoopRun(xEventLoopCurrent(), X_RUN_WAIT);
    EXPECT_TRUE(read);
  };
  ASSERT_EQ(xEventLoopPost(loop, on_wake, &read), xErrno_Ok);
  run_with_watchdog(X_RUN_ONCE);
  EXPECT_TRUE(read);
  xEventDel(src);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST_F(EventRunRegression, ExplicitDisableSurvivesCallbackReturn) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);
  struct Context {
    xEventSource source = nullptr;
    int          calls  = 0;
  } ctx;
  auto disable = [](int fd, xEventMask, void *arg) {
    auto *ctx = static_cast<Context *>(arg);
    ++ctx->calls;
    drain_fd(fd);
    EXPECT_EQ(xEventMod(ctx->source, 0), xErrno_Ok);
  };
  ctx.source = xEventAdd(fds[0], xEvent_Read, disable, &ctx);
  ASSERT_NE(ctx.source, nullptr);
  write_fd(fds[1], "a", 1);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(ctx.calls, 1);
  write_fd(fds[1], "b", 1);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(ctx.calls, 1);
  ASSERT_EQ(xEventMod(ctx.source, xEvent_Read), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(ctx.calls, 2);
  xEventDel(ctx.source);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST_F(EventRunRegression, CancelsTimerAlreadyInReadyBatch) {
  xTimer pending = nullptr;
  auto   cancel  = [](void *arg) { EXPECT_EQ(xTimerStop(*static_cast<xTimer *>(arg)), xErrno_Ok); };
  ASSERT_NE(xTimerStart(cancel, &pending, nullptr, 0, 0), nullptr);
  pending =
    xTimerStart([](void *) { ADD_FAILURE() << "cancelled timer fired"; }, nullptr, nullptr, 1, 0);
  ASSERT_NE(pending, nullptr);
  sleep_ms(5);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
}

TEST_F(EventRunRegression, FiresBatchLargerThanTimerPool) {
  int calls = 0;
  for (int index = 0; index < 300; ++index) {
    ASSERT_NE(xTimerStart([](void *arg) { ++*static_cast<int *>(arg); }, &calls, nullptr, 0, 0),
              nullptr);
  }
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  EXPECT_EQ(calls, 300);
}

TEST_F(EventRunRegression, PendingStopAllowsWaitToSleepUntilTimer) {
  bool fired = false;
  ASSERT_NE(
    xTimerStart([](void *arg) { *static_cast<bool *>(arg) = true; }, &fired, nullptr, 50, 0),
    nullptr);
  std::thread stopper([&] { xEventLoopStop(loop); });
  stopper.join();
  for (int iteration = 0; !fired && iteration < 8; ++iteration) {
    xEventLoopRun(loop, X_RUN_WAIT);
  }
  EXPECT_TRUE(fired);
  bool ran = false;
  ASSERT_EQ(
    xEventLoopPost(loop, [](void *arg) { *static_cast<bool *>(arg) = true; }, &ran), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_DEFAULT), 1);
  EXPECT_FALSE(ran);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_TRUE(ran);
}

TEST_F(EventRunRegression, CrossThreadStopInterruptsDefaultRun) {
  std::promise<void> started;
  auto               signal = started.get_future();
  auto notify = [](void *arg) { static_cast<std::promise<void> *>(arg)->set_value(); };
  ASSERT_EQ(xEventLoopPost(loop, notify, &started), xErrno_Ok);
  auto guard = xTimerStart([](void *) { ADD_FAILURE() << "stop did not interrupt poll"; }, nullptr,
                           nullptr, 2000, 0);
  ASSERT_NE(guard, nullptr);
  std::thread stopper([&] {
    signal.wait();
    xEventLoopStop(loop);
  });
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_DEFAULT), 1);
  stopper.join();
  EXPECT_EQ(xTimerStop(guard), xErrno_Ok);
}

class EventNowait : public EventRunRegression {
protected:
  void SetUp() override {
    ASSERT_NO_FATAL_FAILURE(EventRunRegression::SetUp());
    // Keep NOWAIT alive without a wake, before any call to xEventLoopFd().
    ASSERT_NE(xTimerStartManaged([](void *) {}, nullptr, nullptr, UINT64_MAX, 0), nullptr);
  }

  int run_and_count_polls() {
    struct CountingPoll : xEventBackend_ {
      const xEventBackend_ *original;
      mutable int           calls = 0;

      explicit CountingPoll(const xEventBackend_ *backend)
          : xEventBackend_(*backend), original(backend) {
        poll = [](xEventLoop_ *loop, xPollEvent_ *events, int capacity, int timeout_ms) {
          auto *self = static_cast<const CountingPoll *>(loop->backend);
          ++self->calls;
          EXPECT_EQ(timeout_ms, 0);
          return self->original->poll(loop, events, capacity, 0);
        };
      }
    };

    auto        *impl = static_cast<xEventLoop_ *>(loop);
    CountingPoll counter(impl->backend);
    impl->backend = &counter;
    int alive     = xEventLoopRun(loop, X_RUN_NOWAIT);
    impl->backend = counter.original;
    EXPECT_EQ(alive, 1);
    return counter.calls;
  }
};

TEST_F(EventNowait, SkipsIdlePollUntilWake) {
  EXPECT_EQ(run_and_count_polls(), 0);
  ASSERT_EQ(xEventLoopWake(loop), xErrno_Ok);
  EXPECT_EQ(run_and_count_polls(), 1);
}

TEST_F(EventNowait, SharedWorkerSkipsOnlyAfterAFullBatch) {
  xScheduler       scheduler = xSchedulerCreate();
  xSchedulerWorker worker    = nullptr;
  ASSERT_EQ(xSchedulerAttach(scheduler, loop, &worker), xErrno_Ok);
  ASSERT_EQ(xSchedulerInstall(worker), xErrno_Ok);
  int       steps = 0;
  xRunnable task  = nullptr;
  auto      poll  = [](void *arg, xRunnable) -> xPoll {
    int &count = *static_cast<int *>(arg);
    return ++count <= EVENT_READY_BATCH_MAX ? xPoll_Yield : xPoll_Ready;
  };
  ASSERT_EQ(xSchedulerSubmit(scheduler, poll, [](void *, bool) {}, &steps, &task), xErrno_Ok);
  xRunnableRelease(task);
  xSchedulerRelease(scheduler);
  EXPECT_EQ(run_and_count_polls(), 0);
  EXPECT_EQ(steps, EVENT_READY_BATCH_MAX);
  EXPECT_EQ(run_and_count_polls(), 1);
  EXPECT_EQ(steps, EVENT_READY_BATCH_MAX + 1);
}

TEST_F(EventNowait, PollsWithRegisteredFd) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);
  auto src = xEventAdd(fds[0], xEvent_Read, [](int, xEventMask, void *) {}, nullptr);
  EXPECT_NE(src, nullptr);
  EXPECT_EQ(run_and_count_polls(), 1);
  EXPECT_EQ(xEventDel(src), xErrno_Ok);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST_F(EventNowait, PollsWhenBackendFdIsExposed) {
  const int fd = xEventLoopFd(loop);
  EXPECT_EQ(run_and_count_polls(), fd >= 0 ? 1 : 0);
}

/* ───────────────────── Edge-triggered semantics ───────────────────── */

TEST(EventEdgeTriggered, NoRenotifyWithoutDrain) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int count = 0;

  xEventSource src = xEventAdd(
    fds[0], xEvent_Read,
    [](int, xEventMask, void *arg) {
      /* Intentionally do NOT drain the fd */
      (*static_cast<int *>(arg))++;
    },
    &count);
  ASSERT_NE(src, nullptr);

  /* Write once */
  write_fd(fds[1], "x", 1);

  /* First wait: should fire */
  int n = xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(n, 1);
  EXPECT_EQ(count, 1);

  /* Second wait: edge-triggered should NOT re-fire (no new data) */
  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(count, 1);

  xEventDel(src);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

TEST(EventEdgeTriggered, RefiresOnNewData) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int count = 0;

  xEventSource src = xEventAdd(
    fds[0], xEvent_Read,
    [](int fd, xEventMask, void *arg) {
      (*static_cast<int *>(arg))++;
      drain_fd(fd);
    },
    &count);
  ASSERT_NE(src, nullptr);

  /* First write + wait */
  write_fd(fds[1], "a", 1);
  int n = xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(n, 1);
  EXPECT_EQ(count, 1);

  /* Second write + wait: should fire again */
  write_fd(fds[1], "b", 1);
  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(count, 2);

  xEventDel(src);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

#ifndef _WIN32
TEST_F(EventRunRegression, PipeHangupDoesNotRepeatWhileIdle) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);
  int  calls = 0;
  auto src   = xEventAdd(
    fds[0], xEvent_Read,
    [](int, xEventMask mask, void *arg) {
      EXPECT_TRUE(mask & xEvent_Read);
      ++*static_cast<int *>(arg);
    },
    &calls);
  ASSERT_NE(src, nullptr);
  close_fd(fds[1]);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(calls, 1);
  // A read can itself generate a new event on kqueue. Leave the pipe
  // untouched between polls to isolate a persistent hangup notification.
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(calls, 1);
  char byte;
  EXPECT_EQ(read(fds[0], &byte, 1), 0);
  xEventDel(src);
  close_fd(fds[0]);
}
#endif

/* ───────────────────── Concurrent usage ───────────────────── */

TEST(EventConcurrent, WakeWhileWaiting) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  std::atomic<int> read_count{0};

  xEventSource src = xEventAdd(
    fds[0], xEvent_Read,
    [](int fd, xEventMask, void *arg) {
      static_cast<std::atomic<int> *>(arg)->fetch_add(1);
      drain_fd(fd);
    },
    &read_count);
  ASSERT_NE(src, nullptr);

  /* Writer thread: write data and wake */
  std::thread writer([&]() {
    sleep_ms(30);
    write_fd(fds[1], "data", 4);
    xEventLoopWake(loop);
  });

  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 500, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }
  EXPECT_EQ(read_count.load(), 1);

  writer.join();
  xEventDel(src);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

/* ───────────────────── Stress test ───────────────────── */

TEST(EventStress, ManySourcesManyEvents) {
  const int N = 16;
  int       pipes[N][2];
  int       counts[N] = {};

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  struct Ctx {
    int *count;
  };
  std::vector<Ctx> ctxs(N);
  xEventSource     srcs[N];

  for (int i = 0; i < N; i++) {
    ASSERT_EQ(make_pipe(pipes[i]), 0);
    ctxs[i] = {&counts[i]};
    srcs[i] = xEventAdd(
      pipes[i][0], xEvent_Read,
      [](int fd, xEventMask, void *arg) {
        (*static_cast<Ctx *>(arg)->count)++;
        drain_fd(fd);
      },
      &ctxs[i]);
    ASSERT_NE(srcs[i], nullptr);
  }

  /* Multiple rounds of writes */
  const int ROUNDS = 5;
  for (int r = 0; r < ROUNDS; r++) {
    for (int i = 0; i < N; i++)
      write_fd(pipes[i][1], "x", 1);

    {
      xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                             NULL, 500, 0);
      xEventLoopRun(loop, X_RUN_DEFAULT);
      if (t) xTimerStop(t);
    }

    for (int i = 0; i < N; i++)
      EXPECT_EQ(counts[i], r + 1) << "round " << r;
  }

  for (int i = 0; i < N; i++) {
    EXPECT_EQ(counts[i], ROUNDS);
    xEventDel(srcs[i]);
    close_fd(pipes[i][0]);
    close_fd(pipes[i][1]);
  }

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

/* ───────────────────── Add/Del during wait ───────────────────── */

TEST(EventDynamic, AddSourceBetweenWaits) {
  int fds1[2], fds2[2];
  ASSERT_EQ(make_pipe(fds1), 0);
  ASSERT_EQ(make_pipe(fds2), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int count1 = 0, count2 = 0;

  xEventSource src1 = xEventAdd(
    fds1[0], xEvent_Read,
    [](int fd, xEventMask, void *arg) {
      (*static_cast<int *>(arg))++;
      drain_fd(fd);
    },
    &count1);
  ASSERT_NE(src1, nullptr);

  /* First event on src1 */
  write_fd(fds1[1], "a", 1);
  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(count1, 1);

  /* Add second source between waits */
  xEventSource src2 = xEventAdd(
    fds2[0], xEvent_Read,
    [](int fd, xEventMask, void *arg) {
      (*static_cast<int *>(arg))++;
      drain_fd(fd);
    },
    &count2);
  ASSERT_NE(src2, nullptr);

  /* Trigger both */
  write_fd(fds1[1], "b", 1);
  write_fd(fds2[1], "c", 1);

  run_for(loop, 500);
  EXPECT_EQ(count1, 2);
  EXPECT_EQ(count2, 1);

  xEventDel(src1);
  xEventDel(src2);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds1[0]);
  close_fd(fds1[1]);
  close_fd(fds2[0]);
  close_fd(fds2[1]);
}

TEST(EventDynamic, DelSourceBetweenWaits) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int count = 0;

  xEventSource src = xEventAdd(
    fds[0], xEvent_Read,
    [](int fd, xEventMask, void *arg) {
      (*static_cast<int *>(arg))++;
      drain_fd(fd);
    },
    &count);
  ASSERT_NE(src, nullptr);

  /* Fire once */
  write_fd(fds[1], "a", 1);
  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(count, 1);

  /* Remove source */
  xEventDel(src);

  /* Write again — should not fire */
  write_fd(fds[1], "b", 1);
  xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(count, 1);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

/* ───────────────────── Read + Write combined ───────────────────── */

TEST(EventReadWrite, BothReadAndWrite) {
  int fds[2];
  ASSERT_EQ(make_pipe(fds), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  xEventMask got_mask = 0;
  int        count    = 0;

  /* Monitor write end for both read and write.
   * Write end of a pipe is always writable. */
  auto        *ctx_pair = new std::pair<xEventMask *, int *>(&got_mask, &count);
  xEventSource src      = xEventAdd(
    fds[1], static_cast<xEventMask>(xEvent_Read | xEvent_Write),
    [](int, xEventMask mask, void *arg) {
      auto *ctx = static_cast<std::pair<xEventMask *, int *> *>(arg);
      *ctx->first |= mask;
      (*ctx->second)++;
    },
    ctx_pair);
  ASSERT_NE(src, nullptr);

  /* Should get at least a write event */
  run_for(loop, 500);
  EXPECT_TRUE(got_mask & xEvent_Write);

  xEventDel(src);
  delete ctx_pair;
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  close_fd(fds[0]);
  close_fd(fds[1]);
}

/* ───────────────────── Signal watch (POSIX only) ───────────────────── */

#ifndef _WIN32
#include <sys/types.h>

#include <csignal>

TEST_F(EventNowait, CountsEachWatchedSignalOnce) {
  auto *impl = static_cast<xEventLoop_ *>(loop);
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(xSignal(SIGUSR1, [](int, void *) {}, nullptr), xErrno_Ok);
    EXPECT_EQ(impl->sources.len, 1u);
    EXPECT_EQ(run_and_count_polls(), 1);
  }
  for (int i = 0; i < 2; ++i) {
    EXPECT_EQ(xSignal(SIGUSR1, nullptr, nullptr), xErrno_Ok);
    EXPECT_EQ(impl->sources.len, 0u);
    EXPECT_EQ(run_and_count_polls(), 0);
  }
}

TEST_F(EventRunRegression, OnlyIndependentSubscriptionsKeepAnIdleLoopAlive) {
  auto callback = [](int, void *) {};
  ASSERT_EQ(xSignal(SIGUSR1, callback, nullptr), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  xSignalSubscription subscription = nullptr;
  ASSERT_EQ(xSignalSubscribe(SIGUSR1, callback, nullptr, &subscription), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
  ASSERT_EQ(xSignalUnsubscribe(subscription), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  ASSERT_EQ(xSignal(SIGUSR1, nullptr, nullptr), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
}

TEST(EventSignal, BasicRegisterAndTrigger) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  struct Ctx {
    int signo;
    int count;
  } ctx = {0, 0};

  EXPECT_EQ(xSignal(
              SIGUSR1,
              [](int signo, void *arg) {
                auto *c  = static_cast<Ctx *>(arg);
                c->signo = signo;
                c->count++;
              },
              &ctx),
            xErrno_Ok);

  kill(getpid(), SIGUSR1);

  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 500, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }

  EXPECT_GE(ctx.count, 1);
  EXPECT_EQ(ctx.signo, SIGUSR1);

  /* Cleanup */
  xSignal(SIGUSR1, NULL, NULL);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventSignal, CancelStopsCallback) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int count = 0;

  EXPECT_EQ(
    xSignal(SIGUSR1, [](int, void *arg) { (*static_cast<int *>(arg))++; }, &count), xErrno_Ok);

  kill(getpid(), SIGUSR1);
  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 500, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }
  EXPECT_GE(count, 1);

  EXPECT_EQ(xSignal(SIGUSR1, NULL, NULL), xErrno_Ok);

  signal(SIGUSR1, SIG_IGN);
  int saved = count;
  kill(getpid(), SIGUSR1);
  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 500, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }
  signal(SIGUSR1, SIG_DFL);

  EXPECT_EQ(count, saved);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventSignal, ReplaceCallback) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int count1 = 0, count2 = 0;

  EXPECT_EQ(
    xSignal(SIGUSR1, [](int, void *arg) { (*static_cast<int *>(arg))++; }, &count1), xErrno_Ok);

  EXPECT_EQ(
    xSignal(SIGUSR1, [](int, void *arg) { (*static_cast<int *>(arg))++; }, &count2), xErrno_Ok);

  kill(getpid(), SIGUSR1);

  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 500, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }

  EXPECT_EQ(count1, 0);
  EXPECT_GE(count2, 1);

  xSignal(SIGUSR1, NULL, NULL);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventSignal, InvalidArgs) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  auto dummy = [](int, void *) {};

  EXPECT_EQ(xSignal(SIGKILL, dummy, NULL), xErrno_InvalidArg);
  EXPECT_EQ(xSignal(SIGSTOP, dummy, NULL), xErrno_InvalidArg);
  EXPECT_EQ(xSignal(-1, dummy, NULL), xErrno_InvalidArg);
  EXPECT_EQ(xSignal(0, dummy, NULL), xErrno_InvalidArg);

  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventSignal, MultipleSignals) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);

  int count1 = 0, count2 = 0;

  EXPECT_EQ(
    xSignal(SIGUSR1, [](int, void *arg) { (*static_cast<int *>(arg))++; }, &count1), xErrno_Ok);

  EXPECT_EQ(
    xSignal(SIGUSR2, [](int, void *arg) { (*static_cast<int *>(arg))++; }, &count2), xErrno_Ok);

  kill(getpid(), SIGUSR1);
  kill(getpid(), SIGUSR2);

  {
    xTimer t = xTimerStart([](void *arg) { xEventLoopStop(static_cast<xEventLoop>(arg)); }, loop,
                           NULL, 500, 0);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    if (t) xTimerStop(t);
  }

  EXPECT_GE(count1, 1);
  EXPECT_GE(count2, 1);

  xSignal(SIGUSR1, NULL, NULL);
  xSignal(SIGUSR2, NULL, NULL);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST_F(EventRunRegression, StopLoopFromSignalCallback) {
  int  calls = 0;
  auto stop  = [](int, void *arg) {
    ++*static_cast<int *>(arg);
    xEventLoopStop(xEventLoopCurrent());
  };
  ASSERT_EQ(xSignal(SIGUSR1, stop, &calls), xErrno_Ok);
  // A legacy signal watch observes an active loop. Leave a timer pending so
  // only the callback (or the watchdog on failure) can end the default run.
  auto timer = xTimerStart([](void *) {}, nullptr, nullptr, UINT64_MAX, 0);
  ASSERT_NE(timer, nullptr);
  ASSERT_EQ(raise(SIGUSR1), 0);
  run_with_watchdog(X_RUN_DEFAULT);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(xTimerStop(timer), xErrno_Ok);
  EXPECT_EQ(xSignal(SIGUSR1, nullptr, nullptr), xErrno_Ok);
}
#endif /* _WIN32 */

/* ───────────────────── xEventLoopFd / xEventLoopNextTimeout ──────────────────── */

TEST(EventLoopFd, ReturnsNonNegativeForFdBackends) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  int fd = xEventLoopFd(loop);
  EXPECT_TRUE(fd >= 0 || fd == -1);
  xEventLoopDestroy(loop);
}

TEST(EventLoopFd, NullLoopReturnsNegOne) {
  EXPECT_EQ(xEventLoopFd(nullptr), -1);
}

TEST(EventLoopNextTimeout, NoTimersReturnsNegOne) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  EXPECT_EQ(xEventLoopNextTimeout(loop), -1);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventLoopNextTimeout, ReturnsMillisUntilNextTimer) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  xTimer t = xTimerStart([](void *) {}, nullptr, NULL, 500, 0);
  ASSERT_NE(t, nullptr);
  int timeout = xEventLoopNextTimeout(loop);
  EXPECT_GE(timeout, 0);
  EXPECT_LE(timeout, 500);
  xTimerStop(t);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventLoopNextTimeout, ReturnsZeroForExpiredTimer) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  xTimer t = xTimerStart([](void *) {}, nullptr, NULL, 0, 0);
  ASSERT_NE(t, nullptr);
  int timeout = xEventLoopNextTimeout(loop);
  EXPECT_EQ(timeout, 0);
  xTimerStop(t);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventLoopNextTimeout, NullLoopReturnsNegOne) {
  EXPECT_EQ(xEventLoopNextTimeout(nullptr), -1);
}

/* ───────────────────── EventLoopConf ───────────────────── */

TEST(EventLoopConf, CreateWithNullConf) {
  xEventLoop loop = xEventLoopCreateWithConf(NULL);
  ASSERT_NE(loop, nullptr);

  /* Default name is "xEventLoop" */
  xEventLoopEnter(loop);
#if defined(__linux__) || defined(__APPLE__)
  char name[32] = {0};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  EXPECT_STREQ(name, "xEventLoop");
#endif
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventLoopConf, CreateWithGroupAndName) {
  xEventLoopConf conf = {};
  conf.name           = "test-looper";
  xEventLoop loop     = xEventLoopCreateWithConf(&conf);
  ASSERT_NE(loop, nullptr);

  xEventLoopEnter(loop);
#if defined(__linux__)
  char name[32] = {0};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  EXPECT_STREQ(name, "test-looper");
#elif defined(__APPLE__)
  char name[32] = {0};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  EXPECT_STREQ(name, "test-looper");
#endif
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventLoopConf, NameTruncation) {
  xEventLoopConf conf = {};
  conf.name           = "this-name-is-way-too-long-for-a-thread";
  xEventLoop loop     = xEventLoopCreateWithConf(&conf);
  ASSERT_NE(loop, nullptr);

  xEventLoopEnter(loop);
#if defined(__linux__)
  char name[32] = {0};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  /* Should be truncated to 15 chars */
  EXPECT_LE(strlen(name), 15);
  EXPECT_EQ(strncmp(name, "this-name-is-wa", 15), 0);
#elif defined(__APPLE__)
  char name[32] = {0};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  EXPECT_LE(strlen(name), 15);
  EXPECT_EQ(strncmp(name, "this-name-is-wa", 15), 0);
#endif
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventLoopConf, WrappersWorkIdentically) {
  /* xEventLoopCreate() should be equivalent to CreateWithConf(NULL) */
  xEventLoop loop1 = xEventLoopCreate();
  ASSERT_NE(loop1, nullptr);
  xEventLoopDestroy(loop1);

  /* xEventLoopCreateWithGroup should set the group */
  xTaskGroupConf tgconf = {};
  tgconf.nthreads       = 1;
  xTaskGroup tg         = xTaskGroupCreate(&tgconf);
  ASSERT_NE(tg, nullptr);

  xEventLoopConf conf = {};
  conf.group          = tg;
  xEventLoop loop2    = xEventLoopCreateWithConf(&conf);
  ASSERT_NE(loop2, nullptr);
  xEventLoopDestroy(loop2);

  /* xEventLoopCreateWithGroup should behave identically */
  xEventLoop loop3 = xEventLoopCreateWithGroup(tg);
  ASSERT_NE(loop3, nullptr);
  xEventLoopDestroy(loop3);

  xTaskGroupDestroy(tg);
}

TEST(EventLoopConf, ThreadNameClearedAfterLeave) {
  xEventLoopConf conf = {};
  conf.name           = "restore-loop";
  xEventLoop loop     = xEventLoopCreateWithConf(&conf);
  ASSERT_NE(loop, nullptr);

  xEventLoopEnter(loop);
  xEventLoopLeave();
  xEventLoopDestroy(loop);

  /* Thread name should be cleared after outermost Leave */
#if defined(__linux__) || defined(__APPLE__)
  char name[32] = {0};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  EXPECT_STREQ(name, "") << "Thread name should be cleared after outermost Leave";
#endif
}

TEST(EventLoopConf, DestroyClearsCurrentAndSavedBindingsUntilLeave) {
  xEventLoop outer = xEventLoopCreate();
  xEventLoop inner = xEventLoopCreate();
  ASSERT_NE(outer, nullptr);
  ASSERT_NE(inner, nullptr);
  xEventLoopEnter(outer);
  for (int i = 0; i < 40; ++i)
    xEventLoopEnter(inner);
  xEventLoopDestroy(inner);
  for (int i = 0; i < 40; ++i) {
    EXPECT_EQ(xEventLoopCurrent(), nullptr);
    xEventLoopLeave();
  }
  EXPECT_EQ(xEventLoopCurrent(), outer);
  xEventLoopLeave();
  xEventLoopDestroy(outer);
}

TEST(EventLoopConf, CleanupRejectsNewWorkBeforeReleasingTheBackend) {
  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  bool cancelled = false;
  auto cleanup   = [](void *arg) {
    *static_cast<bool *>(arg) = true;
    auto current              = xEventLoopCurrent();
    ASSERT_NE(current, nullptr);
    EXPECT_GT(xEventLoopRunDepth(), 0u);
    EXPECT_EQ(xEventLoopGetScheduler(current), nullptr);
    EXPECT_EQ(xTimerStart([](void *) {}, nullptr, nullptr, 1000, 0), nullptr);
    EXPECT_EQ(xWorkSubmit(
                nullptr, [](void *) -> void   *{ return nullptr; }, nullptr, nullptr, nullptr),
                nullptr);
    EXPECT_EQ(xEventLoopPost(current, [](void *) {}, nullptr), xErrno_InvalidState);
    EXPECT_EQ(xEventLoopRun(current, X_RUN_NOWAIT), 0);
  };
  ASSERT_NE(xTimerStart([](void *) {}, &cancelled, cleanup, 60000, 0), nullptr);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  EXPECT_TRUE(cancelled);
  EXPECT_EQ(xEventLoopRunDepth(), 0u);
}

TEST(EventLoopConf, DeepBindingsRestoreEveryPreviousLoop) {
  xEventLoop previous = xEventLoopCurrent();
  xEventLoop loops[]  = {xEventLoopCreate(), xEventLoopCreate()};
  ASSERT_NE(loops[0], nullptr);
  ASSERT_NE(loops[1], nullptr);

  for (int i = 0; i < 97; ++i)
    xEventLoopEnter(loops[i % 2]);
  for (int i = 96; i >= 0; --i) {
    EXPECT_EQ(xEventLoopCurrent(), loops[i % 2]) << "at depth " << i + 1;
    xEventLoopLeave();
  }
  EXPECT_EQ(xEventLoopCurrent(), previous);
  xEventLoopDestroy(loops[1]);
  xEventLoopDestroy(loops[0]);
}

TEST(EventLoopConf, ThreadNameRestoredOnNestedLeave) {
  xEventLoopConf outer_conf = {};
  outer_conf.name           = "outer-loop";
  xEventLoop outer          = xEventLoopCreateWithConf(&outer_conf);
  ASSERT_NE(outer, nullptr);

  xEventLoopConf inner_conf = {};
  inner_conf.name           = "inner-loop";
  xEventLoop inner          = xEventLoopCreateWithConf(&inner_conf);
  ASSERT_NE(inner, nullptr);

  xEventLoopEnter(outer);
#if defined(__linux__) || defined(__APPLE__)
  {
    char name[32] = {0};
    pthread_getname_np(pthread_self(), name, sizeof(name));
    EXPECT_STREQ(name, "outer-loop");
  }
#endif

  xEventLoopEnter(inner);
#if defined(__linux__) || defined(__APPLE__)
  {
    char name[32] = {0};
    pthread_getname_np(pthread_self(), name, sizeof(name));
    EXPECT_STREQ(name, "inner-loop");
  }
#endif

  /* Leave inner — should restore outer's name */
  xEventLoopLeave();
#if defined(__linux__) || defined(__APPLE__)
  {
    char name[32] = {0};
    pthread_getname_np(pthread_self(), name, sizeof(name));
    EXPECT_STREQ(name, "outer-loop");
  }
#endif

  /* Leave outer — should clear */
  xEventLoopLeave();
#if defined(__linux__) || defined(__APPLE__)
  {
    char name[32] = {0};
    pthread_getname_np(pthread_self(), name, sizeof(name));
    EXPECT_STREQ(name, "");
  }
#endif

  xEventLoopDestroy(inner);
  xEventLoopDestroy(outer);
}

TEST(EventLoopConf, DefaultNameIsSet) {
  /* Set a different name first */
#if defined(__APPLE__)
  pthread_setname_np("before");
#elif defined(__linux__)
  pthread_setname_np(pthread_self(), "before");
#endif

  xEventLoop loop = xEventLoopCreate(); /* default name "xEventLoop" */
  ASSERT_NE(loop, nullptr);

  xEventLoopEnter(loop);
  /* Default name "xEventLoop" should overwrite "before" */
#if defined(__linux__) || defined(__APPLE__)
  char name[32] = {0};
  pthread_getname_np(pthread_self(), name, sizeof(name));
  EXPECT_STREQ(name, "xEventLoop");
#endif
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}
