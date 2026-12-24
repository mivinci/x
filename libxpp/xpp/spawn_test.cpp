/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * spawn_test.cpp — xpp::spawn(): waker-driven promise chains without
 * fibers. A callable and its arguments belong to the submitted task.
 */

#include <atomic>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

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
 *  Take over a previously constructed chain on its owning loop
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, LocalFactoryTakesOverAnExistingPromise) {
  EventLoop loop;
  WaitScope scope(loop);

  auto              channel = sync::mpsc::channel<int>(8);
  auto             &tx      = channel.first;
  auto             &rx      = channel.second;
  std::atomic<bool> done{false};

  auto received = rx.recv().then([&done](Option<int> v) {
    EXPECT_EQ(v.unwrap(), 7);
    done.store(true, std::memory_order_release);
  });
  spawn_local([](Promise<void> read) { return read; }, std::move(received)).detach();
  EXPECT_FALSE(received);

  tx.try_send(7);
  tx.close();

  for (int i = 0; i < 1000 && !done.load(std::memory_order_acquire); ++i) {
    xEventLoopRun(loop.handle(), X_RUN_ONCE);
  }
  EXPECT_TRUE(done.load(std::memory_order_acquire));
}

/* ───────────────────────────────────────────────────────────────────
 *  Named functions and owned arguments
 * ─────────────────────────────────────────────────────────────────── */

Promise<int> add(int a, int b) {
  return resolve(a + b);
}

TEST(SpawnTest, NamedFunctionWithArguments) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      job = spawn(add, 1, 2);
  EXPECT_EQ(job.join().await(), 3);
}

TEST(SpawnTest, JoinHandleAwaitResult) {
  EventLoop loop;
  WaitScope scope(loop);

  auto handle =
    spawn([]() -> Promise<int> { return xpp::resolve(21).then([](int v) { return v * 2; }); });
  EXPECT_EQ(handle.join().await(), 42);

  auto h2 = spawn([](int v) { return v + 5; }, 10);
  EXPECT_EQ(h2.join().await(), 15);
}

TEST(SpawnTest, JoinHandleVoid) {
  EventLoop loop;
  WaitScope scope(loop);

  std::atomic<bool> ran{false};
  auto              handle = spawn([&ran] { ran.store(true, std::memory_order_release); });
  handle.join().await();
  EXPECT_TRUE(ran.load(std::memory_order_acquire));
}

TEST(SpawnTest, FirstPollReservesTheJoinUntilItIsDropped) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      gate = async<int>();
  auto      job  = spawn_local([](Promise<int> value) { return value; }, std::move(gate.first));
  static_assert(std::is_same<decltype(job), task::JoinHandle<int>>::value, "shared API");
  static_assert(!std::is_copy_constructible<decltype(job)>::value, "unique control handle");
  auto           later = job.join();
  auto           first = _::_extract_node(job.join());
  PromiseContext cx;
  EXPECT_FALSE(first->poll(cx));
  EXPECT_THROW(job.join().await(), std::logic_error);
  EXPECT_FALSE(job.is_finished());
  gate.second.resolve(42);
  loop.run(RunMode::NoWait);
  EXPECT_TRUE(job.is_finished());
  EXPECT_THROW(job.join().await(), std::logic_error);
  first.reset();
  EXPECT_EQ(later.await(), 42);
  EXPECT_THROW(job.join().await(), std::logic_error);
}

TEST(SpawnTest, TimeoutAndLosingRaceReleaseOnlyTheWait) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      gate = async<int>();
  auto      job  = spawn_local([](Promise<int> value) { return value; }, std::move(gate.first));
  EXPECT_FALSE(timeout(0, job.join()).await());
  EXPECT_EQ(race(job.join(), resolve(7)).await(), 7);
  EXPECT_TRUE(gate.second.is_pending());
  gate.second.resolve(42);
  EXPECT_EQ(job.join().await(), 42);
  auto failed = spawn([]() -> int { throw std::range_error("task failed"); });
  EXPECT_FALSE(timeout(0, failed.join()).await());
  EXPECT_THROW(failed.join().await(), std::range_error);
  EXPECT_THROW(failed.join().await(), std::logic_error);
}

TEST(SpawnTest, IssuedWaitSurvivesMoveDetachAndHandleDestruction) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      job   = spawn(add, 19, 23);
  auto      wait  = job.join();
  auto      owner = std::move(job);
  EXPECT_THROW(job.join(), std::logic_error);
  owner.detach();
  owner.abort();
  EXPECT_THROW(owner.join(), std::logic_error);
  EXPECT_EQ(wait.await(), 42);
  auto lone = spawn(add, 5, 6).join();
  EXPECT_EQ(lone.await(), 11);
}

#if XPP_HAS_COROUTINES

TEST(SpawnTest, CoroutineAwaitsTheHandleAfterAPendingJoinTimesOut) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      run = []() -> Promise<int> {
    auto job   = spawn(add, 40, 2);
    auto first = co_await timeout(0, job.join());
    EXPECT_FALSE(first);
    int value = co_await job;
    co_await spawn_local([] {});
    co_return value;
  };
  EXPECT_EQ(run().await(), 42);
}

/* ───────────────────────────────────────────────────────────────────
 *  Nested spawn of a capturing-lambda coroutine (regression).
 *
 *  A lambda coroutine's frame stores the *closure pointer* (`this`),
 *  not a copy of the closure — the closure object must therefore
 *  outlive the spawned chain (issues/coro-nested-spawn-capture-lambda-crash.md).
 *
 *  Passing the factory itself keeps the closure in the task node until
 *  its coroutine has returned.
 * ─────────────────────────────────────────────────────────────────── */

TEST(SpawnTest, NestedSpawnCaptureLambdaCoroutine) {
  EventLoop loop;
  WaitScope scope(loop);

  bool ran       = false;
  bool inner_ran = false;

  auto make = [&inner_ran]() -> Promise<void> {
    inner_ran = true;
    co_return;
  };

  // Outer chain: a plain lambda running inside a poll callback spawns
  // the capturing-lambda coroutine — nested spawn on the same scheduler.
  spawn([&ran, &make]() -> Promise<void> {
    spawn(make);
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
  EXPECT_THROW(consumer.join().await(), BlockingAwaitError);
  EXPECT_THROW(producer.join().await(), BlockingAwaitError);
  EXPECT_EQ(spawn([] { return 42; }).join().await(), 42);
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
  EXPECT_EQ(task.join().await(), 7);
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
  EXPECT_EQ(consumer.join().await(), 3);
  producer.join().await();
}

TEST(SpawnTest, ReturnedPromiseWakesFromAnotherTask) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pending = xpp::async<int>();
  auto      reader  = spawn([&] { return std::move(pending.first); });
  auto      writer  = spawn([&] { return after(1).then([&] { pending.second.resolve(7); }); });
  EXPECT_EQ(reader.join().await(), 7);
  writer.join().await();
}

} // namespace
} // namespace xpp
