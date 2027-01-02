/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <type_traits>
#include <utility>

#include <xpp/promise/combinators.h>
#include <xpp/promise/core.h>
#include <xpp/runtime.h>
#include <xpp/sync/mutex.h>
#include <xpp/task/budget.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>
#include <xpp/test.h>

#if XPP_HAS_COROUTINES
#include <x/base/event_private.h>
#endif

namespace xpp {
namespace {

struct Exhaust : _::PromiseNode<int> {
  Option<int> poll(const PromiseContext &cx) override {
    while (cx.remaining_budget())
      cx.consume_budget();
    return none;
  }
};

TEST(TaskBudgetTest, RuntimeSharesCreditAcrossImmediatePollsAndResetsItOnYield) {
  struct Repeating : _::PromiseNode<unsigned> {
    Option<unsigned> poll(const PromiseContext &cx) override {
      switch (stage) {
      case Repeat:
        EXPECT_EQ(cx.remaining_budget(), initial - polls);
        EXPECT_TRUE(cx.consume_budget());
        if (++polls == 8) stage = Exhaust;
        cx.waker().wake();
        break;
      case Exhaust:
        EXPECT_EQ(cx.remaining_budget(), initial);
        while (cx.remaining_budget())
          cx.consume_budget();
        stage = Yield;
        cx.waker().wake();
        break;
      case Yield:
        EXPECT_EQ(cx.remaining_budget(), initial);
        EXPECT_TRUE(cx.consume_budget());
        stage = Done;
        cx.reschedule();
        break;
      case Done:
        return cx.remaining_budget();
      }
      return none;
    }
    enum {
      Repeat,
      Exhaust,
      Yield,
      Done
    } stage                = Repeat;
    const unsigned initial = PromiseContext().remaining_budget();
    unsigned       polls   = 0;
  };

  EventLoop loop;
  WaitScope wait(loop);
  auto      runtime = _::RuntimeState::create();
  _::LoopState::get(loop.handle())->attach(runtime);
  auto job = _::submit_shared(runtime, _::make_pending<unsigned, Repeating>(nullptr));

  // Give the shared scheduler room for all eight immediate polls and the
  // subsequent yields, independent of the event loop's adaptive batch size.
  auto *hook = xEventLoopGetScheduler(loop.handle());
  hook->run(hook->context, 16);
  runtime->request_stop();

  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await(), PromiseContext().remaining_budget());
}

TEST(TaskBudgetTest, RaceResumesAtTheFirstUnpolledBranch) {
  auto work = race(_::make_pending<int, Exhaust>(nullptr), resolve(42));
  EXPECT_EQ(work.await(), 42);
}

struct ScanState {
  int                  polls = 0;
  bool                 ready = false;
  bool                 yield_once = false;
  Option<PromiseWaker> wake;
};

struct Sleeper : _::PromiseNode<int> {
  explicit Sleeper(ScanState &state) : state(state) {}
  Option<int> poll(const PromiseContext &cx) override {
    ++state.polls;
    if (state.ready) return 1;
    if (state.yield_once) {
      state.ready = true;
      cx.reschedule();
      return none;
    }
    state.wake = cx.waker();
    return none;
  }
  ScanState &state;
};

template <size_t... I> Promise<int> large_race(ScanState *states, _::IndexSequence<I...>) {
  return race(_::make_pending<int, Sleeper>(nullptr, states[I])...);
}

PromiseWaker counting_waker(int &wakes) {
  return PromiseWaker::create_with_wake_cb([](void *arg) { ++*static_cast<int *>(arg); }, &wakes);
}

TEST(TaskBudgetTest, SlicedScanRevisitsAnEarlyWakeAndSleepsAfterAnIdleSweep) {
  EventLoop loop;
  WaitScope wait(loop);
  ScanState states[129];
  auto      work  = _::_extract_node(large_race(states, _::MakeIndexSequence<129>::Type{}));
  int       wakes = 0;
  auto      waker = counting_waker(wakes);
  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  EXPECT_EQ(states[127].polls, 1);
  EXPECT_EQ(states[128].polls, 0);
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 1);
  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 1);
  EXPECT_EQ(states[128].polls, 1);

  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  states[0].ready = true;
  states[0].wake.unwrap().wake();
  loop.run(RunMode::NoWait);
  int before = wakes;
  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  loop.run(RunMode::NoWait);
  EXPECT_GT(wakes, before);
  EXPECT_EQ(work->poll(PromiseContext(waker)).unwrap(), 1);
}

TEST(TaskBudgetTest, SharedYieldInsideASlicedRaceRevisitsTheYieldingBranch) {
  EventLoop loop;
  WaitScope wait(loop);
  ScanState states[129];
  states[0].yield_once = true;
  auto runtime         = _::RuntimeState::create();
  _::LoopState::get(loop.handle())->attach(runtime);
  auto job = _::submit_shared(runtime, large_race(states, _::MakeIndexSequence<129>::Type{}));

  // The first branch yields under the relay. After scanning the last
  // branch the scheduler must revisit it without another external wake.
  auto *hook = xEventLoopGetScheduler(loop.handle());
  hook->run(hook->context, 8);
  runtime->request_stop();
  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await(), 1);
  EXPECT_EQ(states[0].polls, 2);
  EXPECT_EQ(states[128].polls, 1);
}

TEST(TaskBudgetTest, PendingAndGrantedLockOperationsChargeOnlyOnDelivery) {
  sync::Mutex<int> mutex(7);
  auto             held = mutex.try_lock();
  auto             lock = _::_extract_node(mutex.lock());
  PromiseContext   cx;
  unsigned         initial = cx.remaining_budget();
  ASSERT_FALSE(lock->poll(cx));
  EXPECT_EQ(cx.remaining_budget(), initial);
  held = none;
  while (cx.remaining_budget())
    cx.consume_budget();
  ASSERT_FALSE(lock->poll(cx));
  EXPECT_FALSE(mutex.try_lock());
  PromiseContext next;
  EXPECT_TRUE(lock->poll(next));
  EXPECT_EQ(next.remaining_budget(), initial - 1);
}

TEST(TaskBudgetTest, MovedCheckpointsSupportThenAndBlockingAwait) {
  static_assert(sizeof(Promise<void>) == sizeof(void *), "inline checkpoints must fit in one word");
  static_assert(std::is_same<decltype(task::consume_budget()), Promise<void>>::value,
                "consume_budget() must return Promise<void>");
  static_assert(std::is_same<decltype(task::yield_now()), Promise<void>>::value,
                "yield_now() must return Promise<void>");

  EventLoop     loop;
  WaitScope     wait(loop);
  auto          budget = task::consume_budget();
  Promise<void> checkpoint(std::move(budget));
  EXPECT_FALSE(budget);
  ASSERT_TRUE(checkpoint);
  auto chain = _::_extract_node(checkpoint.then([] { return 42; }));
  EXPECT_FALSE(checkpoint);
  PromiseContext cx;
  const auto     initial = cx.remaining_budget();
  auto           result  = chain->poll(cx);
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap(), 42);
  EXPECT_EQ(cx.remaining_budget(), initial - 1);

  auto pause = task::yield_now();
  checkpoint = std::move(pause);
  EXPECT_FALSE(pause);
  ASSERT_TRUE(checkpoint);
  auto job = task::spawn([] {});
  EXPECT_FALSE(job.is_finished());
  checkpoint.await();
  EXPECT_TRUE(job.is_finished());
  EXPECT_FALSE(checkpoint);
}

#if XPP_HAS_COROUTINES
struct MixedProducerTest : xpp::test::Fixture {
  struct Worker {
    EventLoop loop;
    WaitScope wait{loop};

    explicit Worker(const _::RuntimeRef &runtime) {
      _::LoopState::get(loop.handle())->attach(runtime);
    }
  };

  _::RuntimeRef runtime = _::RuntimeState::create();
  Worker        peer{runtime};
  Worker        owner{runtime};

  void set_up() override {
    // Supply the same samples as a busy loop, then drive one poll at a time.
    auto *native = static_cast<xEventLoop_ *>(owner.loop.handle());
    loop_sample_ready_batch(native, 16, 1000);
    loop_sample_ready_batch(native, 16, 100000);
    loop_sample_ready_batch(native, 16, 100000);
  }

  int run(int steps) {
    auto *hook = xEventLoopGetScheduler(owner.loop.handle());
    return hook->run(hook->context, steps);
  }

  void tear_down() override {
    runtime->request_stop();
  }
};

TEST_F(MixedProducerTest, ManualYieldAndOneReadyChildSpendTheShortTurn) {
  int  completed = 0;
  auto job       = _::submit_shared(runtime, [&]() -> Promise<void> {
    _::submit_shared(runtime, [] {});
    co_await task::yield_now();
    for (int i = 0; i < 3; ++i)
      co_await lazy([&] { ++completed; });
  });

  ASSERT_EQ(run(2), 2);
  EXPECT_EQ(completed, 0);
  ASSERT_EQ(run(1), 1);
  EXPECT_EQ(completed, 1);
  // The producer submitted no more children. Its next turn uses the full budget.
  ASSERT_EQ(run(1), 1);
  EXPECT_EQ(completed, 3);
  job.join().await();
}

TEST_F(MixedProducerTest, YieldsBetweenAwaitsWithoutSplittingAReadyOperation) {
  int  completed = 0;
  auto ready     = [&] { return lazy([&] { ++completed; }); };
  auto nested    = [&]() -> Promise<void> { co_await ready(); };
  auto job       = _::submit_shared(runtime, [&]() -> Promise<void> {
    _::submit_shared(runtime, [] {});
    co_await task::yield_now();
    auto result = co_await timeout(0, all(ready(), ready(), ready(), ready(), nested()));
    EXPECT_TRUE(result);
    co_await ready();
  });

  ASSERT_EQ(run(2), 2); // Producer and child.
  EXPECT_EQ(completed, 0);
  ASSERT_EQ(run(1), 1);
  EXPECT_EQ(completed, 5);
  ASSERT_EQ(run(1), 1);
  EXPECT_EQ(completed, 6);
  job.join().await();
}

TEST_F(MixedProducerTest, AReadyCancellationBranchStillRunsOnTheNextPoll) {
  bool stopped = false;
  auto pump    = [&]() -> Promise<void> {
    for (int i = 0; i < 4; ++i) {
      _::submit_shared(runtime, [] {});
      for (int j = 0; j < 4; ++j)
        co_await task::consume_budget();
      co_await task::yield_now();
    }
  };
  auto stop = [&]() -> Promise<void> {
    co_await task::cancelled();
    stopped = true;
  };
  auto job = _::submit_shared(runtime, race(pump(), stop()));
  ASSERT_EQ(run(2), 2); // Arm the cancellation waiter and finish the first child.
  EXPECT_FALSE(stopped);
  job.cancel();
  ASSERT_EQ(run(1), 1);
  EXPECT_TRUE(stopped);
  EXPECT_TRUE(job.is_finished());
  run(10);
  job.join().await();
}

TEST_F(MixedProducerTest, AContinuationKeepsTheFullBudgetInsideATimeout) {
  auto child = []() -> Promise<int> {
    for (int i = 0; i < 5; ++i)
      co_await resolve();
    co_return 42;
  };
  auto job = _::submit_shared(runtime, [&] {
    _::submit_shared(runtime, [] {});
    return task::yield_now().then([&] { return timeout(0, child()); });
  });
  ASSERT_EQ(run(2), 2);
  ASSERT_EQ(run(1), 1);
  EXPECT_EQ(job.join().await().unwrap_or(-1), 42);
}

TEST(TaskBudgetTest, ExhaustedCheckpointAndManualYieldChargeOnceOnEachResume) {
  EventLoop loop;
  WaitScope wait(loop);
  int       wakes   = 0;
  auto      waker   = counting_waker(wakes);
  bool      charged = false;
  auto      run     = [&]() -> Promise<void> {
    co_await task::consume_budget();
    charged = true;
    co_await task::yield_now();
    co_await task::consume_budget();
  };
  auto work = _::_extract_node(run());

  PromiseContext exhausted(waker);
  Exhaust{}.poll(exhausted);
  ASSERT_FALSE(work->poll(exhausted));
  EXPECT_FALSE(charged);
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 1);

  PromiseContext resumed(waker);
  const auto     initial = resumed.remaining_budget();
  ASSERT_FALSE(work->poll(resumed));
  EXPECT_TRUE(charged);
  EXPECT_EQ(resumed.remaining_budget(), initial - 1);
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 2);

  PromiseContext after_yield(waker);
  EXPECT_TRUE(work->poll(after_yield));
  EXPECT_EQ(after_yield.remaining_budget(), initial - 2);
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 2);
}

TEST(TaskBudgetTest, CoroutineAndExplicitCheckpointsShareOneTurn) {
  EventLoop loop;
  WaitScope wait(loop);
  int       steps    = 0;
  auto      job      = task::spawn([&]() -> Promise<void> {
    for (int i = 0; i < 300; ++i) {
      if (i % 2)
        co_await task::consume_budget();
      else
        co_await resolve();
      ++steps;
    }
  });
  auto      snapshot = task::spawn([&] { return steps; });
  EXPECT_EQ(snapshot.join().await(), 128);
  job.join().await();
  EXPECT_EQ(steps, 300);
}
#endif

} // namespace
} // namespace xpp
