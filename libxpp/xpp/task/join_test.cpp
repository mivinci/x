/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <initializer_list>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/event.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/task/join.h>
#include <xpp/task/spawn.h>

namespace xpp {
namespace {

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

TEST(SpawnTest, ReusesTheFirstWaitSlotWhileAnotherWaitIsPending) {
  EventLoop      loop;
  WaitScope      scope(loop);
  auto           job     = spawn_local([] { return 42; });
  auto           first   = _::_extract_node(job.join());
  auto          *slot    = first.get();
  auto           pending = _::_extract_node(job.join());
  PromiseContext cx;
  EXPECT_NE(pending.get(), slot);
  EXPECT_FALSE(pending->poll(cx));
  first.reset();
  auto next = _::_extract_node(job.join());
  EXPECT_EQ(next.get(), slot);
  EXPECT_THROW(next->poll(cx), std::logic_error);
  pending.reset();
  loop.run();
  EXPECT_EQ(next->poll(cx).unwrap(), 42);
}

TEST(SpawnTest, DroppingAWaitRacingPublicationPreservesTheResult) {
  auto runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  for (int i = 0; i < 128; ++i) {
    auto gate  = async<int>();
    auto job   = runtime.spawn([](Promise<int> value) { return value; }, std::move(gate.first));
    auto first = _::_extract_node(job.join());
    PromiseContext cx;
    ASSERT_FALSE(first->poll(cx));
    // The worker can publish before, during or after the reservation is released.
    gate.second.resolve(i);
    first.reset();
    ASSERT_EQ(job.join().await(), i);
    EXPECT_THROW(job.join().await(), std::logic_error);
  }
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

TEST(SpawnTest, UnreadValueSeesAConsistentHandleOnDropOrAssignment) {
  struct Observer {
    task::JoinHandle<Own<Observer>> &handle;
    bool                             replacing;
    int                             &drops;

    ~Observer() {
      if (replacing) {
        handle.abort();
      } else {
        EXPECT_THROW(handle.join(), std::logic_error);
      }
      ++drops;
    }
  };
  EventLoop loop;
  WaitScope scope(loop);
  int       drops = 0;
  for (bool replacing : {false, true}) {
    task::JoinHandle<Own<Observer>> *handle = nullptr;
    auto job = spawn_local([&] { return Own<Observer>(new Observer{*handle, replacing, drops}); });
    handle   = &job;
    loop.run(RunMode::NoWait);
    if (replacing) {
      job = spawn_local([] { return Own<Observer>(); });
      EXPECT_THROW(job.join().await(), TaskCancelled);
    }
  }
  EXPECT_EQ(drops, 2);
}

TEST(SpawnTest, ConcurrentWaitsReleaseAnUnconsumedResultAfterDetach) {
  EventLoop         loop;
  WaitScope         scope(loop);
  auto              value = Arc<int>::make(42);
  auto              job   = spawn_local([value] { return value; });
  Promise<Arc<int>> first, second;
  auto              issue = [&](Promise<Arc<int>> &out) {
    for (int i = 0; i < 128; ++i) {
      auto discarded = job.join();
    }
    out = job.join();
  };
  std::thread thread([&] { issue(first); });
  issue(second);
  thread.join();

  // Either wait can occupy the inline slot. Both must remain valid when
  // owned by a continuation and dropped from a different thread.
  auto a = first.discard();
  auto b = second.discard();
  loop.run();
  job.detach();
  EXPECT_EQ(value.strong_count(), 2u);
  std::thread drop([&] {
    a = Promise<void>();
    EXPECT_EQ(value.strong_count(), 2u);
    b = Promise<void>();
  });
  drop.join();
  EXPECT_EQ(value.strong_count(), 1u);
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

#endif // XPP_HAS_COROUTINES

} // namespace
} // namespace xpp
