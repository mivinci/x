/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * spawn_test.cpp — xpp::spawn(): waker-driven promise chains without
 * fibers. Primary coverage uses the tokio-style lambda overload; a few
 * tests exercise the raw Promise overload directly.
 */

#include <atomic>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/spawn.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace {

/* ───────────────────────────────────────────────────────────────────
 *  Synchronous lambda — runs on the first poll step
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, SyncLambda) {
  EventLoop loop;
  WaitScope scope(loop);

  std::atomic<bool> done{false};
  spawn([&done] { done.store(true, std::memory_order_release); });

  for (int i = 0; i < 100 && !done.load(std::memory_order_acquire); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(done.load(std::memory_order_acquire));
}

/* ───────────────────────────────────────────────────────────────────
 *  Lambda returning a chain that suspends on a channel, then completes
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, LambdaWithChannelWake) {
  EventLoop loop;
  WaitScope scope(loop);

  auto              channel = sync::mpsc::channel<int>(8);
  auto             &tx      = channel.first;
  auto             &rx      = channel.second;
  std::atomic<bool> done{false};

  spawn([&rx, &done]() -> Promise<void> {
    return rx.recv().then([&done](Option<int> v) {
      EXPECT_TRUE(v.is_some());
      EXPECT_EQ(v.unwrap(), 42);
      done.store(true, std::memory_order_release);
    });
  });

  tx.try_send(42);
  tx.close();

  for (int i = 0; i < 1000 && !done.load(std::memory_order_acquire); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(done.load(std::memory_order_acquire)) << "spawned lambda did not complete";
}

/* ───────────────────────────────────────────────────────────────────
 *  Lambda with two suspensions (recv twice, chained)
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, LambdaMultipleSuspensions) {
  EventLoop loop;
  WaitScope scope(loop);

  auto              channel = sync::mpsc::channel<int>(8);
  auto             &tx      = channel.first;
  auto             &rx      = channel.second;
  std::atomic<bool> done{false};

  spawn([&rx, &done]() -> Promise<void> {
    return rx.recv()
      .then([&rx](Option<int> a) -> Promise<int> {
        EXPECT_EQ(a.unwrap(), 1);
        return rx.recv().then([](Option<int> b) { return b.unwrap(); });
      })
      .then([&done](int v) {
        EXPECT_EQ(v, 2);
        done.store(true, std::memory_order_release);
      });
  });

  tx.try_send(1);
  tx.try_send(2);
  tx.close();

  for (int i = 0; i < 2000 && !done.load(std::memory_order_acquire); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(done.load(std::memory_order_acquire));
}

/* ───────────────────────────────────────────────────────────────────
 *  Wake from another thread (cross-thread waker path)
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, LambdaCrossThreadWake) {
  EventLoop loop;
  WaitScope scope(loop);

  auto              channel = sync::mpsc::channel<int>(8);
  auto             &tx      = channel.first;
  auto             &rx      = channel.second;
  std::atomic<bool> done{false};

  spawn([&rx, &done]() -> Promise<void> {
    return rx.recv().then([&done](Option<int> v) {
      EXPECT_TRUE(v.is_some());
      done.store(true, std::memory_order_release);
    });
  });

  std::thread t([&tx] { tx.try_send(99); });
  t.join();

  for (int i = 0; i < 1000 && !done.load(std::memory_order_acquire); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(done.load(std::memory_order_acquire));
}

/* ───────────────────────────────────────────────────────────────────
 *  Raw Promise overload (spawn(promise) directly)
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, RawPromiseOverload) {
  EventLoop loop;
  WaitScope scope(loop);

  auto              channel = sync::mpsc::channel<int>(8);
  auto             &tx      = channel.first;
  auto             &rx      = channel.second;
  std::atomic<bool> done{false};

  auto p_ = rx.recv().then([&done](Option<int> v) {
    EXPECT_EQ(v.unwrap(), 7);
    done.store(true, std::memory_order_release);
  });
  spawn(std::move(p_));

  tx.try_send(7);
  tx.close();

  for (int i = 0; i < 1000 && !done.load(std::memory_order_acquire); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(done.load(std::memory_order_acquire));
}

/* ───────────────────────────────────────────────────────────────────
 *  Overload resolution: Promise value picks the Promise overload
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, PromiseOverloadResolution) {
  EventLoop loop;
  WaitScope scope(loop);

  std::atomic<bool> done{false};
  spawn(xpp::resolve(3).then([&done](int v) {
    EXPECT_EQ(v, 3);
    done.store(true, std::memory_order_release);
  }));

  for (int i = 0; i < 100 && !done.load(std::memory_order_acquire); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(done.load(std::memory_order_acquire));
}

/* ───────────────────────────────────────────────────────────────────
 *  JoinHandle: await the returned Promise for the chain's result
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, JoinHandleAwaitResult) {
  EventLoop loop;
  WaitScope scope(loop);

  // Spawn a chain that computes a value; await the returned Promise.
  auto handle =
    spawn([]() -> Promise<int> { return xpp::resolve(21).then([](int v) { return v * 2; }); });
  EXPECT_EQ(handle.await(), 42);

  // Same via the raw Promise overload.
  auto h2 = spawn(xpp::resolve(10).then([](int v) { return v + 5; }));
  EXPECT_EQ(h2.await(), 15);
}

TEST(SpawnTest, JoinHandleVoid) {
  EventLoop loop;
  WaitScope scope(loop);

  std::atomic<bool> ran{false};
  auto              handle = spawn([&ran] { ran.store(true, std::memory_order_release); });
  handle.await();
  EXPECT_TRUE(ran.load(std::memory_order_acquire));
}

#if XPP_HAS_COROUTINES

/* ───────────────────────────────────────────────────────────────────
 *  Nested spawn of a capturing-lambda coroutine (regression).
 *
 *  A lambda coroutine's frame stores the *closure pointer* (`this`),
 *  not a copy of the closure — the closure object must therefore
 *  outlive the spawned chain (issues/coro-nested-spawn-capture-lambda-crash.md).
 *
 *  Safe: passing the lambda directly to spawn() — the lazy node keeps
 *  a heap copy of the closure for the chain's lifetime — or keeping the
 *  closure alive where it is declared (as below).
 *  Unsafe: `auto make = [&]{...}; spawn(make());` where `make` lives on
 *  a stack frame that dies before the chain is polled (e.g. a plain
 *  outer lambda running inside a poll callback): the deferred
 *  scheduler resumes the coroutine after that frame is gone and reads
 *  the capture through a dangling closure pointer.
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, NestedSpawnCaptureLambdaCoroutine) {
  EventLoop loop;
  WaitScope scope(loop);

  bool ran       = false;
  bool inner_ran = false;

  // The closure lives in this frame, which outlives the loop run below.
  auto make = [&inner_ran]() -> Promise<void> {
    inner_ran = true;
    co_return;
  };

  // Outer chain: a plain lambda running inside a poll callback spawns
  // the capturing-lambda coroutine — nested spawn on the same scheduler.
  spawn([&ran, &make]() -> Promise<void> {
    spawn(make());
    ran = true;
    return xpp::resolve();
  });

  for (int i = 0; i < 100 && !(ran && inner_ran); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(ran);
  EXPECT_TRUE(inner_ran);
}

TEST(SpawnTest, SpawnedLambdaCoroutineClosureSafe) {
  EventLoop loop;
  WaitScope scope(loop);

  // Passing the coroutine lambda directly to spawn(): the closure is
  // copied into the lazy node (heap) and stays alive for the chain.
  bool ran = false;
  spawn([&ran]() -> Promise<void> {
    ran = true;
    co_return;
  });

  for (int i = 0; i < 100 && !ran; ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(ran);
}

#endif // XPP_HAS_COROUTINES

TEST(SpawnTest, BlockingAwaitRejectsBothSidesOfBoundedChannel) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel  = sync::mpsc::channel<int>(1);
  auto      consumer = spawn([&] {
    int a = channel.second.recv().await().unwrap();
    return a + channel.second.recv().await().unwrap();
  });
  auto      producer = spawn([&] {
    channel.first.send(1).await();
    channel.first.send(2).await();
  });
  EXPECT_THROW(consumer.await(), BlockingAwaitError);
  EXPECT_THROW(producer.await(), BlockingAwaitError);
  EXPECT_EQ(spawn([] { return 42; }).await(), 42);
}

TEST(SpawnTest, RejectedWaitLeavesThePromiseAvailableToReturn) {
  EventLoop loop;
  WaitScope scope(loop);
  bool      polled = false;
  auto      task   = spawn([&] {
    auto pending = lazy([&] {
      polled = true;
      return 7;
    });
    EXPECT_THROW(pending.await(), BlockingAwaitError);
    EXPECT_FALSE(polled);
    EXPECT_TRUE(pending);
    return pending;
  });
  EXPECT_EQ(task.await(), 7);
  EXPECT_TRUE(polled);
}

TEST(SpawnTest, ReturnedChainsMakeProgressOnBoundedChannel) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel  = sync::mpsc::channel<int>(1);
  auto      consumer = spawn([&] {
    return channel.second.recv().then([&](Option<int> first) {
      int a = first.unwrap();
      return channel.second.recv().then([a](Option<int> second) { return a + second.unwrap(); });
    });
  });
  auto      producer =
    spawn([&] { return channel.first.send(1).then([&] { return channel.first.send(2); }); });
  EXPECT_EQ(consumer.await(), 3);
  producer.await();
}

TEST(SpawnTest, ReturnedPromiseWakesFromAnotherTask) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pending = xpp::async<int>();
  auto      reader  = spawn([&] { return std::move(pending.first); });
  auto      writer  = spawn([&] { return after(1).then([&] { pending.second.resolve(7); }); });
  EXPECT_EQ(reader.await(), 7);
  writer.await();
}

} // namespace
} // namespace xpp
