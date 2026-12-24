/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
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

#endif // XPP_HAS_COROUTINES

} // namespace
} // namespace xpp
