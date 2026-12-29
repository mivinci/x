/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * coroutine_test.cpp — Tests for C++20 coroutine support.
 *
 * Requires C++20 coroutine support.
 */

#include "coroutine.h"

#include <stdexcept>
#include <string>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/test_helper.h>
#include <xpp/runtime.h>
#include <xpp/tuple.h>

#include <x/base/event.h>

namespace xpp {
namespace {

/* ───────────────────── Coroutine functions ───────────────────── */

static Promise<int> simple_int() {
  co_return 42;
}

static Promise<std::string> simple_string() {
  co_return std::string("hello");
}

static Promise<void> simple_void() {
  co_return;
}

static Promise<int> await_resolve() {
  int x = co_await resolve(10);
  co_return x * 2;
}

static Promise<int> multiple_awaits() {
  int a = co_await resolve(1);
  int b = co_await resolve(2);
  int c = co_await resolve(3);
  co_return a + b + c;
}

static Promise<int> await_void() {
  co_await yield();
  co_return 42;
}

static Promise<int> await_after() {
  co_await after(10);
  co_return 99;
}

static Promise<int> await_work() {
  int x = co_await work([] { return 42; });
  co_return x + 1;
}

static Promise<int> await_async() {
  auto pr = async<int>();
  auto r  = std::move(pr.second);
  auto t  = schedule_resolve(r, 77, 10);
  int  x  = co_await std::move(pr.first);
  co_return x;
}

static Promise<int> inner_coro() {
  co_await after(10);
  co_return 100;
}

static Promise<int> outer_coro() {
  int x = co_await inner_coro();
  co_return x + 1;
}

static Promise<int> await_all() {
  auto t = co_await all(resolve(10), resolve(std::string("hi")));
  co_return xpp::get<0>(t) + static_cast<int>(xpp::get<1>(t).size());
}

static Promise<int> await_race() {
  int result = co_await race(resolve(42), after(100).then([] { return 0; }));
  co_return result;
}

static Promise<int> recover_from_failed_all(Promise<void> other_loop) {
  try {
    co_await all(std::move(other_loop), resolve().then([] { throw std::runtime_error("failed"); }));
  } catch (const std::runtime_error &) {
    // The failed all() no longer depends on its pending child.
  }
  co_await after(0);
  co_return 42;
}

TEST(PromiseCoroutine, CaughtExceptionDiscardsPendingLoopDependency) {
  EventLoop first, second;
  WaitScope outer(first);
  auto      pending = after(0);
  WaitScope inner(second);
  EXPECT_EQ(recover_from_failed_all(std::move(pending)).await(), 42);
}

static Promise<int> coro_for_then() {
  co_return 10;
}

static Promise<int> slow_coro() {
  co_await after(10000);
  co_return 42;
}

/* ── return_void() coverage ─────────────────────── */

/// Coroutine with no explicit co_return — compiler injects return_void().
static Promise<void> implicit_return_void() {
  // A coroutine keyword is required for this to be a coroutine at all.
  co_await yield();
}

/// Void coroutine with explicit co_return (branch A).
static Promise<void> return_void_explicit() {
  co_return;
}

/// Void coroutine that co_awaits yield() then co_returns — return_void()
/// called after an intermediate suspension, verifying m_done/m_result
/// are set correctly regardless of prior await state.
static Promise<void> return_void_after_yield() {
  co_await yield();
  co_return;
}

/// Void coroutine used in a .then() chain — verifies return_void()
/// properly sets m_done so the downstream transform node can consume the Void.
static Promise<std::string> void_coro_then_chain() {
  co_await simple_void();
  co_return "after_void";
}

/* ───────────────────── Tests ───────────────────── */

TEST(PromiseCoroutineTest, SimpleReturn) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(simple_int().await(), 42);
}

TEST(PromiseCoroutineTest, SimpleReturnString) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(simple_string().await(), "hello");
}

TEST(PromiseCoroutineTest, ReturnVoid) {
  EventLoop loop;
  WaitScope scope(loop);
  simple_void().await();
  SUCCEED();
}

/* ── return_void specific tests ────────────────── */

TEST(PromiseCoroutineTest, ImplicitReturnVoid) {
  // Coroutine with no co_return — falls off the end, compiler emits return_void().
  EventLoop loop;
  WaitScope scope(loop);
  implicit_return_void().await();
  SUCCEED();
}

TEST(PromiseCoroutineTest, ReturnVoidAfterYield) {
  // return_void() called after co_await yield() — verifies m_done/m_result
  // are set correctly even when the coroutine has prior await state.
  EventLoop loop;
  WaitScope scope(loop);
  return_void_after_yield().await();
  SUCCEED();
}

TEST(PromiseCoroutineTest, VoidCoroutineThenChain) {
  // Chain a .then() on a void coroutine — verifies return_void() sets m_done/m_result
  // so that TransformPromiseNode<void, void, Func>::poll() can consume the Void.
  EventLoop loop;
  WaitScope scope(loop);
  bool      flag = false;
  simple_void().then([&flag] { flag = true; }).await();
  EXPECT_TRUE(flag);
}

TEST(PromiseCoroutineTest, VoidCoroutineCoAwaitInChain) {
  // Co_await a void coroutine from within another coroutine, then chain further.
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(void_coro_then_chain().await(), "after_void");
}

TEST(PromiseCoroutineTest, AwaitResolve) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(await_resolve().await(), 20);
}

TEST(PromiseCoroutineTest, MultipleAwaits) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(multiple_awaits().await(), 6);
}

TEST(PromiseCoroutineTest, AwaitVoid) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(await_void().await(), 42);
}

TEST(PromiseCoroutineTest, ExplicitUnitValueRoundTripsThroughBothForms) {
  auto forward_unit = []() -> Promise<Void> { co_return co_await resolve(Void{}); };
  EXPECT_EQ(forward_unit().then([](Void) { return 42; }).await(), 42);
}

TEST(PromiseCoroutineTest, AwaitAfter) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(await_after().await(), 99);
}

TEST(PromiseCoroutineTest, AwaitWork) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(await_work().await(), 43);
}

TEST(PromiseCoroutineTest, BlockingWaitRejectedBeforeAndAfterSuspension) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      task = []() -> Promise<int> {
    EXPECT_THROW(resolve(1).await(), BlockingAwaitError);
    co_await after(1);
    auto pending = after(1);
    EXPECT_THROW(pending.await(), BlockingAwaitError);
    co_await std::move(pending);
    co_return 42;
  };
  EXPECT_EQ(task().await(), 42);
  EXPECT_EQ(spawn_local(task).join().await(), 42);
}

TEST(PromiseCoroutineTest, CanCatchTaskAndCancellationAtCoAwait) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      recover = []() -> Promise<int> {
    auto executor = Executor::current();
    auto failed   = executor.spawn([]() -> int { throw std::logic_error("task failed"); });
    int  caught   = 0;
    try {
      co_await failed.join();
    } catch (const std::logic_error &) {
      ++caught;
    }
    auto stopped = executor.spawn([] { return after(60000); });
    stopped.abort();
    try {
      co_await stopped.join();
    } catch (const TaskCancelled &) {
      ++caught;
    }
    co_await after(0);
    co_return caught;
  };
  EXPECT_EQ(recover().await(), 2);
}

TEST(PromiseCoroutineTest, AwaitAsync) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(await_async().await(), 77);
}

TEST(PromiseCoroutineTest, NestedCoroutines) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(outer_coro().await(), 101);
}

TEST(PromiseCoroutineTest, AwaitAll) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(await_all().await(), 12);
}

TEST(PromiseCoroutineTest, AwaitRace) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_EQ(await_race().await(), 42);
}

TEST(PromiseCoroutineTest, FailedCombinationsReleasePendingSiblingsBeforeCatch) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      check = [&loop](bool race_first) -> Promise<bool> {
    auto gate     = async<void>();
    auto failure  = resolve().then([] { throw std::range_error("failed branch"); });
    auto pending  = all(std::move(gate.first), after(60000));
    auto combined = race_first ? race(std::move(pending), std::move(failure))
                                    : all(std::move(pending), std::move(failure));
    try {
      co_await std::move(combined);
    } catch (const std::range_error &) {
      co_return !gate.second.is_pending() && xEventLoopNextTimeout(loop.handle()) == -1;
    }
    co_return false;
  };
  EXPECT_TRUE(check(false).await());
  EXPECT_TRUE(check(true).await());
}

TEST(PromiseCoroutineTest, CoroutineThenChain) {
  EventLoop loop;
  WaitScope scope(loop);
  int       result = coro_for_then().then([](int x) { return x * 3; }).await();
  EXPECT_EQ(result, 30);
}

TEST(PromiseCoroutineTest, EarlyDestruction) {
  EventLoop loop;
  WaitScope scope(loop);
  {
    auto p = slow_coro();
    (void)p;
  }
  SUCCEED();
}

TEST(PromiseCoroutineTest, EmptyPromiseRejectedAtCoAwaitBeforeCodeRuns) {
  auto task = []() -> Promise<int> {
    co_await Promise<int>();
    co_return 42;
  };
  EXPECT_THROW(task().await(), std::logic_error);
}

TEST(PromiseCoroutineTest, AbortDestroysSuspendedFrameBeforeItsClosureOnOwner) {
  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto               owner   = runtime.executor();
  auto               gate    = xpp::async<void>();
  auto               token   = Arc<int>::make(42);
  auto               capture = Arc<int>::downgrade(token);
  std::thread::id    destroyed_on;
  bool               capture_alive = false;

  auto task = owner.spawn([&, token = std::move(token)]() -> Promise<int> {
    struct Frame {
      ArcWeak<int>       capture;
      std::thread::id   &destroyed_on;
      bool              &capture_alive;
      ~Frame() {
        destroyed_on  = std::this_thread::get_id();
        capture_alive = !capture.is_expired();
      }
    } frame{Arc<int>::downgrade(token), destroyed_on, capture_alive};
    co_await std::move(gate.first);
    co_return *token;
  });
  // A second task on the same loop runs after the first has suspended.
  auto thread = owner.spawn([] { return std::this_thread::get_id(); }).join().await();
  task.abort();
  EXPECT_THROW(task.join().await(), TaskCancelled);
  EXPECT_EQ(destroyed_on, thread);
  EXPECT_TRUE(capture_alive);
  EXPECT_TRUE(capture.is_expired());
  EXPECT_FALSE(gate.second.is_pending());
  gate.second.resolve();
}

} // namespace
} // namespace xpp
