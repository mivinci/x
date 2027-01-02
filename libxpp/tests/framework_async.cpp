/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/sync/notify.h>
#include <xpp/task/budget.h>
#include <xpp/task/join_set.h>
#include <xpp/test.h>
#include <xpp/test/runtime.h>
#if X_SIMULATION
#include <xpp/test/simulation/check.h>
#endif

#include <x/base/event.h>

namespace {

using Done = xpp::Promise<void>;

uint64_t now_ms() {
  return xTestClockNowNs(xEventLoopTestClock(xEventLoopCurrent())) / 1000000;
}

struct Guard {
  ~Guard() {
    std::puts("guard destroyed");
  }
};

Done reject() {
  Guard guard;
  REQUIRE(false, return);
  std::puts("unreachable");
  return xpp::resolve();
}

struct Clock : xpp::test::AsyncFixture {
  unsigned calls = 0;
  Done     tear_down_async() override {
    std::printf("cleanup at %llu, calls=%u\n", static_cast<unsigned long long>(now_ms()), calls);
    return xpp::after(1).then([] { std::puts("async cleanup complete"); });
  }
};

TEST_F(Clock, WaitForDetachedChild, paused, 10) {
  REQUIRE(now_ms() == 0);
  xpp::test::tasks()
    .spawn([this] {
      return xpp::after(7).then([this] {
        ++calls;
        EXPECT_EQ(now_ms(), 7u);
      });
    })
    .detach();
  return xpp::resolve();
}

TEST_F(Clock, Timeout, paused, 5) {
  xpp::test::tasks().spawn([this] { return xpp::after(60000).then([this] { ++calls; }); }).detach();
  return xpp::resolve();
}

TEST_F(Clock, Simultaneous, paused, 5) {
  return xpp::after(5).then([this] { ++calls; });
}

TEST_F(Clock, UnreadJoinSet, paused, 5000) {
  auto jobs = xpp::Arc<xpp::task::JoinSet<void>>::make(xpp::test::tasks());
  jobs->spawn(reject);
  return xpp::after(60000).then([jobs] { std::puts("unreachable"); });
}

TEST(Async, Checked, async) {
  return xpp::resolve().then(reject).into_result().then(
    [](xpp::Result<void, xpp::AsyncError>) { std::puts("unreachable"); });
}

TEST(Async, ReadySibling, async) {
  return xpp::race(xpp::lazy(reject), xpp::lazy([] { std::puts("unreachable"); }));
}

TEST(Async, ZeroTimeout, async) {
  return xpp::timeout(0, xpp::lazy(reject)).then([](xpp::Option<xpp::Void>) {
    std::puts("unreachable");
  });
}

TEST(Async, Recoverable, async) {
  auto pair = xpp::async<void>();
  pair.second.reject(xpp::AsyncError::Cancelled);
  return std::move(pair.first).into_result().then([](xpp::Result<void, xpp::AsyncError> result) {
    ASSERT_FALSE(result);
    EXPECT_EQ(result.unwrap_err(), xpp::AsyncError::Cancelled);
  });
}

TEST(Async, Rejected, async) {
  auto pair = xpp::async<void>();
  pair.second.reject(xpp::AsyncError::WorkPoolFull);
  return std::move(pair.first);
}

TEST(Async, Skip, async) {
  SKIP() << "optional async";
  std::puts("unreachable");
  return xpp::resolve();
}

TEST(Async, RealClock) {
  xpp::test::Runtime controller(xpp::test::Clock::Real);
  EXPECT_EQ(xEventLoopTestClock(xEventLoopCurrent()), nullptr);
  EXPECT_EQ(controller.block_on([] { return xpp::resolve(42); }), 42);
#if XPP_HAS_EXCEPTIONS
  EXPECT_THROW(controller.advance(1), std::logic_error);
  EXPECT_THROW(controller.elapse(1), std::logic_error);
#endif
}

#if X_SIMULATION
TEST(Simulation, Record) {
  xpp::test::simulate(29, [](xpp::test::Simulation &sim) {
    std::printf("decision=%llu\n", static_cast<unsigned long long>(sim.random(100)));
    REQUIRE(false);
  });
}

TEST(Simulation, Mismatch) {
  xpp::test::simulate(29, [](xpp::test::Simulation &sim) { sim.random(101); });
}
#endif

struct Workers : xpp::test::AsyncFixture {
  xpp::sync::Notify ready;

  Done wait() {
    auto guard  = xpp::Arc<Guard>::make();
    auto parked = xpp::after(60000).then([guard] { std::puts("unreachable"); });
    ready.notify_one();
    return parked;
  }

  Done tear_down_async() override {
    EXPECT_EQ(xpp::test::executors().len(), 4u);
    xpp::test::tasks().spawn([] { std::puts("cleanup child"); }).detach();
    return xpp::resolve();
  }
};

TEST_F(Workers, ParentFailure, workers(4), 5000) {
  xpp::test::tasks().spawn([this] { return wait(); }).detach();
  return ready.notified().then([]() -> Done {
    REQUIRE(false) << "parent assertion";
    std::puts("unreachable");
    return xpp::resolve();
  });
}

TEST_F(Workers, ChildFailure, workers(4), 5000) {
  xpp::test::tasks()
    .spawn([this] {
      return ready.notified().then([]() -> Done {
        REQUIRE(false) << "child assertion";
        std::puts("unreachable");
        return xpp::resolve();
      });
    })
    .detach();
  return wait();
}

struct Partial : xpp::test::AsyncFixture {
  Done set_up_async() override {
    return reject();
  }
  Done tear_down_async() override {
    return xpp::after(1).then([] { std::puts("partial setup cleaned"); });
  }
};

TEST_F(Partial, Failure, paused) {
  std::puts("unreachable");
  return xpp::resolve();
}

struct LateReport : xpp::test::AsyncFixture {
  xpp::sync::Notify                        ready;
  xpp::Option<xpp::task::JoinHandle<void>> root;

  Done tear_down_async() override {
    ready.notify_one();
    return root.unwrap().join().then([] { return xpp::after(1); }).then([] {
      std::puts("independent root joined");
    });
  }
};

TEST_F(LateReport, DuringTeardown, paused) {
  root = xpp::spawn_local(
    [this] { return ready.notified().then([] { ASSERT_TRUE(false) << "late assertion"; }); });
  return xpp::resolve();
}

struct CleanupError : xpp::test::AsyncFixture {
  Done tear_down_async() override {
    auto pair = xpp::async<void>();
    pair.second.reject(xpp::AsyncError::ExecutorClosed);
    return std::move(pair.first);
  }
};

TEST_F(CleanupError, AfterTimeout, paused, 3) {
  return xpp::after(100);
}

#if XPP_HAS_COROUTINES
TEST(Coroutine, StandaloneTraces, paused) {
  auto first  = xpp::spawn_local([]() -> Done {
    SCOPED_TRACE("suspended root");
    co_await xpp::after(2);
  });
  auto second = xpp::spawn_local([]() -> Done {
    co_await xpp::after(1);
    SCOPED_TRACE("reporting root");
    EXPECT(false);
  });
  co_await xpp::all(first.join(), second.join());
}

TEST(Coroutine, IndependentTraces, async) {
  // Both frames live on the same thread until the child finishes.
  SCOPED_TRACE("suspended parent");
  auto child = xpp::test::tasks().spawn_local([] {
    SCOPED_TRACE("reporting task");
    EXPECT(false);
  });
  co_await child.join();
}

Done fail_in_coroutine() {
  Guard guard;
  co_await xpp::task::yield_now();
  REQUIRE(co_await xpp::resolve(false), co_await);
  std::puts("unreachable");
}

TEST(Coroutine, Checked, async) {
  co_await fail_in_coroutine().into_result();
  std::puts("unreachable");
}
#endif

#if XPP_HAS_EXCEPTIONS
TEST(Async, Exception, async) {
  return xpp::resolve().then([] { throw std::runtime_error("case error"); });
}
#endif

} // namespace
