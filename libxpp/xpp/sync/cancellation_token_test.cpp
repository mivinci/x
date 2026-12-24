/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/task/spawn.h>

namespace {

TEST(CancellationTokenTest, DefaultConstructsFreshAndCopiesShareState) {
  xpp::sync::CancellationToken first;
  xpp::sync::CancellationToken second;
  auto                         shared = first;

  EXPECT_FALSE(first.is_cancelled());
  EXPECT_FALSE(second.is_cancelled());
  EXPECT_FALSE(shared.is_cancelled());

  first.cancel();

  EXPECT_TRUE(first.is_cancelled());
  EXPECT_TRUE(shared.is_cancelled());
  EXPECT_FALSE(second.is_cancelled());
}

TEST(CancellationTokenTest, LateWaitIsReadyImmediately) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  int                          runs = 0;

  token.cancel();

  token.cancelled().then([&] { ++runs; }).await();
  token.cancelled().then([&] { ++runs; }).await();

  EXPECT_EQ(runs, 2);
}

TEST(CancellationTokenTest, WakerReleaseCanCancelTheSameToken) {
  for (bool replace : {false, true}) {
    xpp::sync::CancellationToken token;
    auto                         first = xpp::_::_extract_node(token.cancelled());
    auto                         other = xpp::_::_extract_node(token.cancelled());
    {
      auto wake = xpp::PromiseWaker::create();
      wake.attach_wake_arg(
        &token, [](void *) {},
        [](void *arg) { static_cast<xpp::sync::CancellationToken *>(arg)->cancel(); });
      xpp::PromiseContext initial(wake);
      ASSERT_FALSE(first->poll(initial));
    }
    xpp::PromiseContext next;
    ASSERT_FALSE(other->poll(next));
    if (replace) {
      ASSERT_FALSE(first->poll(next));
    } else {
      token.cancel();
    }
    ASSERT_TRUE(token.is_cancelled());
    EXPECT_TRUE(first->poll(next));
    EXPECT_TRUE(other->poll(next));
  }
}

TEST(CancellationTokenTest, ThenChainResolvesAfterCancel) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  bool                         done = false;

  auto task = xpp::spawn_local([&] { return token.cancelled().then([&] { done = true; }); }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_FALSE(done);

  token.cancel();
  task.await();

  EXPECT_TRUE(done);
}

TEST(CancellationTokenTest, EveryCurrentWaiterIsWoken) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  int                          hits[3] = {0, 0, 0};

  auto first  = xpp::spawn_local([&] { return token.cancelled().then([&] { ++hits[0]; }); }).join();
  auto second = xpp::spawn_local([&] { return token.cancelled().then([&] { ++hits[1]; }); }).join();
  auto third  = xpp::spawn_local([&] { return token.cancelled().then([&] { ++hits[2]; }); }).join();
  loop.run(xpp::RunMode::NoWait);

  EXPECT_EQ(hits[0], 0);
  EXPECT_EQ(hits[1], 0);
  EXPECT_EQ(hits[2], 0);

  token.cancel();

  first.await();
  second.await();
  third.await();
  EXPECT_EQ(hits[0], 1);
  EXPECT_EQ(hits[1], 1);
  EXPECT_EQ(hits[2], 1);
}

TEST(CancellationTokenTest, TimeoutDropsOnlyItsPendingWaiter) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  bool                         kept_runs = false;

  auto kept =
    xpp::spawn_local([&] { return token.cancelled().then([&] { kept_runs = true; }); }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_FALSE(kept_runs);

  auto timed_out = xpp::timeout(5, token.cancelled()).await();
  EXPECT_TRUE(timed_out.is_none());
  EXPECT_FALSE(token.is_cancelled());
  EXPECT_FALSE(kept_runs);

  token.cancel();
  kept.await();
  EXPECT_TRUE(kept_runs);
}

TEST(CancellationTokenTest, DroppedUnpolledWaitDoesNotAffectLaterWaiter) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  int                          runs = 0;

  auto kept = xpp::spawn_local([&] { return token.cancelled().then([&] { ++runs; }); }).join();
  {
    auto dropped = token.cancelled();
    (void)dropped;
  }
  loop.run(xpp::RunMode::NoWait);
  EXPECT_EQ(runs, 0);

  token.cancel();
  kept.await();
  EXPECT_EQ(runs, 1);
}

TEST(CancellationTokenMtTest, WorkerCancelsLoopWaiters) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  int                          runs = 0;

  auto first  = xpp::spawn_local([&] { return token.cancelled().then([&] { ++runs; }); }).join();
  auto second = xpp::spawn_local([&] { return token.cancelled().then([&] { ++runs; }); }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_EQ(runs, 0);

  std::thread worker([token] {
    token.cancel();
    token.cancel();
  });
  worker.join();

  first.await();
  second.await();
  EXPECT_EQ(runs, 2);
}

TEST(CancellationTokenMtTest, ConcurrentCancelsAreIdempotent) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  int                          runs = 0;
  std::atomic<int>             ready{0};
  std::atomic<int>             go{0};
  std::thread                  callers[8];

  auto waiter = xpp::spawn_local([&] { return token.cancelled().then([&] { ++runs; }); }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_EQ(runs, 0);

  for (int i = 0; i < 8; ++i) {
    callers[i] = std::thread([&] {
      ready.fetch_add(1, std::memory_order_relaxed);
      while (go.load(std::memory_order_acquire) == 0)
        std::this_thread::yield();
      token.cancel();
    });
  }
  while (ready.load(std::memory_order_acquire) < 8)
    std::this_thread::yield();
  go.store(1, std::memory_order_release);

  waiter.await();
  for (auto &caller : callers)
    caller.join();

  EXPECT_EQ(runs, 1);
  EXPECT_TRUE(token.is_cancelled());
}

TEST(CancellationTokenMtTest, WorkersWaitAndMainCancels) {
  const int                    kWorkers = 4;
  xpp::sync::CancellationToken token;
  std::atomic<int>             ready{0};
  std::atomic<int>             runs{0};
  std::thread                  workers[kWorkers];

  for (int i = 0; i < kWorkers; ++i) {
    workers[i] = std::thread([&] {
      auto wait = token.cancelled();
      ready.fetch_add(1, std::memory_order_release);
      wait.then([&] { runs.fetch_add(1, std::memory_order_relaxed); }).await();
    });
  }
  while (ready.load(std::memory_order_acquire) < kWorkers)
    std::this_thread::yield();

  token.cancel();
  for (int i = 0; i < kWorkers; ++i)
    workers[i].join();

  EXPECT_EQ(runs.load(), kWorkers);
}

TEST(CancellationTokenMtTest, CancelRacesWaitRegistration) {
  for (int round = 0; round < 128; ++round) {
    xpp::sync::CancellationToken token;
    std::thread                  worker([&token] { token.cancel(); });
    token.cancelled().await();
    worker.join();
    EXPECT_TRUE(token.is_cancelled());
  }
}

TEST(CancellationTokenMtTest, RemoteCancelRacesTimeoutWithoutLosingOtherWaiters) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  for (int round = 0; round < 64; ++round) {
    xpp::sync::CancellationToken token;
    int                          resumed = 0;
    auto kept = xpp::spawn_local([&] { return token.cancelled().then([&] { ++resumed; }); }).join();
    loop.run(xpp::RunMode::NoWait);
    ASSERT_EQ(resumed, 0);

    // A zero deadline polls the signal once and immediately unlinks a
    // pending waiter. The original waiter must survive either ordering.
    std::thread cancel([token] { token.cancel(); });
    auto        raced = xpp::timeout(0, token.cancelled()).await();
    if (raced) EXPECT_TRUE(token.is_cancelled());
    cancel.join();
    ASSERT_TRUE(xpp::timeout(1000, std::move(kept)).await());
    ASSERT_EQ(resumed, 1);
  }
}

#if XPP_HAS_COROUTINES
xpp::Promise<void> wait_for_cancel(xpp::sync::CancellationToken token, int &runs) {
  co_await token.cancelled();
  ++runs;
  co_return;
}

TEST(CancellationTokenCoroutineTest, CoAwaitPendingAndLate) {
  xpp::EventLoop               loop;
  xpp::WaitScope               scope(loop);
  xpp::sync::CancellationToken token;
  int                          runs = 0;

  auto task = xpp::spawn_local([&] { return wait_for_cancel(token, runs); }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_EQ(runs, 0);

  token.cancel();
  task.await();
  EXPECT_EQ(runs, 1);

  wait_for_cancel(token, runs).await();
  EXPECT_EQ(runs, 2);
}
#endif

} // namespace
