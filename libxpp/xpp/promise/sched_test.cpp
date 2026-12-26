/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * sched_test.cpp — Scheduling correctness regressions for the
 * single-threaded executor: fiber wake/resume protocol, parking without
 * busy-waiting, owner-thread wake routing, spawn/work resource release.
 *
 * C++11-compatible.
 */

#include <atomic>
#include <chrono>
#include <ctime>
#include <stdexcept>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/event.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/task/spawn.h>
#include <xpp/timer.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

#if XPP_FIBER
#include <xpp/fiber.h>
#endif

#include <x/base/event.h>

namespace xpp {
namespace {

using Clock = std::chrono::steady_clock;

int64_t elapsed_ms(Clock::time_point since) {
  return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now() - since).count();
}

/// Process CPU time (all threads) in milliseconds.
int64_t cpu_ms() {
  return static_cast<int64_t>(std::clock()) * 1000 / CLOCKS_PER_SEC;
}

void drain(EventLoop &loop, int iterations = 20) {
  for (int i = 0; i < iterations; ++i)
    xEventLoopRun(loop.handle(), X_RUN_NOWAIT);
}

TEST(PromiseSchedTest, DispatchRejectsWaitAcrossReboundScopes) {
  EventLoop loop;
  WaitScope scope(loop);
  bool      posted = false;
  xEventLoopPost(
    loop.handle(),
    [](void *arg) {
      EXPECT_EQ(xEventLoopRunDepth(), 1u);
      EventLoop other;
      WaitScope rebound(other);
      EXPECT_THROW(resolve(3).await(), BlockingAwaitError);
      EXPECT_THROW(PromiseContext().park(), BlockingAwaitError);
      *static_cast<bool *>(arg) = true;
    },
    &posted);
  bool  fired = false;
  Timer timer(0, 0, [&] {
    EXPECT_THROW(after(0).await(), BlockingAwaitError);
    fired = true;
  });
  loop.run();
  EXPECT_TRUE(posted);
  EXPECT_TRUE(fired);
  EXPECT_EQ(xEventLoopRunDepth(), 0u);
  EXPECT_EQ(resolve(7).await(), 7);
}

TEST(PromiseSchedTest, ExplicitWaiterRequiresItsOwnLoop) {
  EventLoop      first;
  WaitScope      first_scope(first);
  PromiseContext cx;
  cx.waker().wake();
  {
    EventLoop second;
    WaitScope second_scope(second);
    EXPECT_THROW(cx.park(), BlockingAwaitError);
  }
  cx.park();
}

TEST(PromiseSchedTest, ResetWakerCopiesAreEmptyAndOtherCopiesStillWake) {
  PromiseContext cx;
  auto           original = cx.waker();
  auto           retained = original;
  original.reset();
  auto empty = original;
  EXPECT_FALSE(empty);
  empty.wake();
  empty.reset();
  EXPECT_THROW(PromiseContext{empty}, std::invalid_argument);
  original = retained;
  retained = empty;
  EXPECT_FALSE(retained);
  ASSERT_TRUE(original);
  original.wake();
  cx.park();
}

TEST(PromiseSchedTest, UncaughtTimerWaitLeavesDispatchUsable) {
  EventLoop loop;
  WaitScope scope(loop);
  bool      sibling = false;
  Timer     bad(0, 1000, [] { resolve().await(); });
  Timer     other(0, 0, [&] { sibling = true; });
  EXPECT_THROW(loop.run(), BlockingAwaitError);
  EXPECT_EQ(xEventLoopRunDepth(), 0u);
  EXPECT_FALSE(bad.is_active());
  EXPECT_TRUE(sibling);
  after(0).await();

  Timer next(0, 0, [] { throw 42; });
  EXPECT_THROW(after(60000).await(), int);
  EXPECT_EQ(xEventLoopRunDepth(), 0u);
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
}

TEST(PromiseSchedTest, WakeCallbackFailureReturnsToItsOwnRun) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      waker = PromiseWaker::create_with_wake_cb([](void *) { resolve().await(); }, nullptr);
  Timer     timer(0, 0, [&] {
    waker.wake();
    EXPECT_THROW(loop.run(RunMode::NoWait), BlockingAwaitError);
    EXPECT_EQ(xEventLoopRunDepth(), 1u);
  });
  loop.run();
  EXPECT_EQ(xEventLoopRunDepth(), 0u);
}

#if XPP_FIBER
TEST(PromiseSchedTest, IndependentFiberWaitsInsideDispatchButNestedPollCannotWait) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      task =
    spawn_local([&] {
      return fiber([&] {
        EXPECT_THROW(resolve().then([] { resolve().await(); }).await(), BlockingAwaitError);
        auto child = fiber([] {
          after(1).await();
          return 42;
        });
        after(0).await();
        return child.await();
      });
    }).join();
  EXPECT_EQ(task.await(), 42);
}

TEST(PromiseSchedTest, FiberRejectsCallbackOnItsStackAndWaitOnAnotherLoop) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      task = fiber([&] {
    {
      EventLoop other;
      WaitScope rebound(other);
      EXPECT_THROW(after(0).await(), BlockingAwaitError);
    }
    bool posted = false;
    xEventLoopPost(
      loop.handle(),
      [](void *arg) {
        EXPECT_THROW(resolve().await(), BlockingAwaitError);
        *static_cast<bool *>(arg) = true;
      },
      &posted);
    loop.run(RunMode::NoWait);
    EXPECT_TRUE(posted);
    after(1).await();
  });
  task.await();
}
#endif

/* ═══════════════════════════════════════════════════════════════════
 *  Parking: non-fiber await must block in poll, not spin
 * ═══════════════════════════════════════════════════════════════════ */

/* The only event source is a cross-thread resolve: the loop has no
 * handles or timers, so a naive X_RUN_ONCE poll loop spins at 100% CPU. */
TEST(PromiseSchedTest, AwaitCrossThreadResolveDoesNotSpin) {
  EventLoop loop;
  WaitScope scope(loop);

  auto                  pair = async<int>();
  PromiseResolver<int> *r    = &pair.second;
  std::thread           t([r] {
    std::this_thread::sleep_for(std::chrono::milliseconds(300));
    r->resolve(42);
  });

  int64_t cpu0 = cpu_ms();
  auto    t0   = Clock::now();
  EXPECT_EQ(pair.first.await(), 42);
  int64_t cpu  = cpu_ms() - cpu0;
  int64_t wall = elapsed_ms(t0);
  t.join();

  EXPECT_GE(wall, 250);
  EXPECT_LT(cpu, 100) << "await() burned " << cpu << "ms CPU over " << wall << "ms";
}

TEST(PromiseSchedTest, RepeatedWakeRacingWithPark) {
  EventLoop        loop;
  WaitScope        scope(loop);
  PromiseContext   cx;
  auto             waker  = cx.waker();
  constexpr int    rounds = 2000;
  std::atomic<int> request{0};
  std::thread      producer([&] {
    for (int i = 1; i <= rounds; ++i) {
      while (request.load(std::memory_order_acquire) < i)
        std::this_thread::yield();
      waker.wake();
    }
  });
  for (int i = 1; i <= rounds; ++i) {
    request.store(i, std::memory_order_release);
    if (i % 2 == 0) std::this_thread::yield();
    cx.park();
  }
  producer.join();
}

TEST(PromiseSchedTest, CallbackWakerReleasesEachQueuedReference) {
  struct Target {
    int         calls = 0;
    int         refs  = 0;
    static void retain(void *p) {
      ++static_cast<Target *>(p)->refs;
    }
    static void release(void *p) {
      --static_cast<Target *>(p)->refs;
    }
    static void run(void *p) {
      ++static_cast<Target *>(p)->calls;
      release(p);
    }
  } target;
  {
    EventLoop loop;
    WaitScope scope(loop);
    auto      waker = PromiseWaker::create_with_wake_cb(Target::run, &target);
    waker.attach_wake_arg(&target, Target::retain, Target::release);
    waker.wake();
    waker.wake();
    PromiseContext(waker).park(); // Consume the notification before dispatch.
    EXPECT_EQ(target.refs, 3);
    loop.run(RunMode::NoWait);
    EXPECT_EQ(target.calls, 2);
    EXPECT_EQ(target.refs, 1);
    waker.wake(); // The loop must release this entry on shutdown.
    EXPECT_EQ(target.refs, 2);
  }
  EXPECT_EQ(target.calls, 2);
  EXPECT_EQ(target.refs, 0);
}

/* A far-off timer keeps the loop alive but must not turn the wait into
 * a spin either, nor delay the cross-thread wake until it fires. */
TEST(PromiseSchedTest, AwaitWithUnrelatedTimerDoesNotSpin) {
  EventLoop loop;
  WaitScope scope(loop);

  Promise<void> far = after(5000);
  (void)far;

  auto                  pair = async<int>();
  PromiseResolver<int> *r    = &pair.second;
  std::thread           t([r] {
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    r->resolve(7);
  });

  int64_t cpu0 = cpu_ms();
  auto    t0   = Clock::now();
  EXPECT_EQ(pair.first.await(), 7);
  int64_t cpu  = cpu_ms() - cpu0;
  int64_t wall = elapsed_ms(t0);
  t.join();

  EXPECT_LT(wall, 1500);
  EXPECT_LT(cpu, 100) << "await() burned " << cpu << "ms CPU over " << wall << "ms";
}

/* ═══════════════════════════════════════════════════════════════════
 *  Owner-thread routing: a foreign thread that merely *entered* the
 *  loop (xEventLoopEnter) is still a foreign thread.
 * ═══════════════════════════════════════════════════════════════════ */

TEST(PromiseSchedTest, WakeFromThreadThatEnteredLoopIsDelivered) {
  EventLoop loop;
  WaitScope scope(loop);

  Promise<void> far = after(3000); // parks main in poll for up to 3s
  (void)far;

  auto                  pair = async<int>();
  PromiseResolver<int> *r    = &pair.second;
  xEventLoop            h    = loop.handle();
  std::thread           t([r, h] {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    xEventLoopEnter(h); // binds TLS only — this is NOT the loop thread
    r->resolve(1);
    xEventLoopLeave();
  });

  auto t0 = Clock::now();
  EXPECT_EQ(pair.first.await(), 1);
  int64_t wall = elapsed_ms(t0);
  t.join();
  EXPECT_LT(wall, 1500) << "wake was not delivered until an unrelated timer fired";
}

/* ═══════════════════════════════════════════════════════════════════
 *  Fiber wake protocol
 * ═══════════════════════════════════════════════════════════════════ */

#if XPP_FIBER

/* Fiber B resolves the promise fiber A is parked on. Waking A must not
 * switch away from B's stack for good: both fibers must finish. */
TEST(PromiseSchedTest, FiberWakeFromSiblingFiberKeepsWakerStack) {
  EventLoop loop;
  WaitScope scope(loop);

  auto                  pair = async<int>();
  Promise<int>         *p    = &pair.first;
  PromiseResolver<int> *r    = &pair.second;
  int                   a    = 0;
  bool                  b    = false;

  Promise<void> fa = fiber([p, &a] { a = p->await(); });
  Promise<void> fb = fiber([r, &b] {
    r->resolve(7);
    b = true;
  });

  drain(loop);
  EXPECT_EQ(a, 7);
  EXPECT_TRUE(b) << "waker fiber was stranded inside wake()";
  fa.await();
  fb.await();
}

/* Two fibers hand control back and forth through two promises. */
TEST(PromiseSchedTest, FiberPingPong) {
  EventLoop loop;
  WaitScope scope(loop);

  auto p1    = async<int>();
  auto p2    = async<int>();
  int  got_a = 0, got_b = 0;

  Promise<int>         *p1p = &p1.first;
  PromiseResolver<int> *r1  = &p1.second;
  Promise<int>         *p2p = &p2.first;
  PromiseResolver<int> *r2  = &p2.second;

  Promise<void> fa = fiber([p1p, r2, &got_a] {
    got_a = p1p->await(); // parked until B resolves p1
    r2->resolve(got_a + 1);
  });
  Promise<void> fb = fiber([r1, p2p, &got_b] {
    r1->resolve(10);
    got_b = p2p->await();
  });

  fa.await();
  fb.await();
  EXPECT_EQ(got_a, 10);
  EXPECT_EQ(got_b, 11);
}

/* Many fibers all parked on one timer chain, woken in sequence by each
 * other: exercises wake-while-running and repeated resume of the same
 * fiber without stack loss. */
TEST(PromiseSchedTest, FiberChainOfWakes) {
  EventLoop loop;
  WaitScope scope(loop);

  const int                                          N = 16;
  Vec<xpp::Pair<Promise<int>, PromiseResolver<int>>> links(N + 1);
  for (int i = 0; i <= N; ++i)
    links.push(async<int>());

  Vec<Promise<void>> fibers(N);
  for (int i = 0; i < N; ++i) {
    Promise<int>         *in  = &links[i].first;
    PromiseResolver<int> *out = &links[i + 1].second;
    fibers.push(fiber([in, out] { out->resolve(in->await() + 1); }));
  }

  links[0].second.resolve(0);
  EXPECT_EQ(links[N].first.await(), N);
  for (size_t i = 0; i < fibers.size(); ++i)
    fibers[i].await();
}

/* A fiber woken by a foreign thread (even one that entered the loop)
 * must resume on the loop thread, never on the waking thread. */
TEST(PromiseSchedTest, FiberResumesOnLoopThread) {
  EventLoop loop;
  WaitScope scope(loop);

  auto                  pair = async<int>();
  Promise<int>         *p    = &pair.first;
  PromiseResolver<int> *r    = &pair.second;
  std::thread::id       resumed_on;

  Promise<void> f = fiber([p, &resumed_on] {
    p->await();
    resumed_on = std::this_thread::get_id();
  });

  xEventLoop  h = loop.handle();
  std::thread t([r, h] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    xEventLoopEnter(h);
    r->resolve(1);
    xEventLoopLeave();
  });

  f.await();
  t.join();
  EXPECT_EQ(resumed_on, std::this_thread::get_id());
}

/* Nested fibers: a child created inside a parent fiber is woken from
 * the main stack. The child must return control to whoever resumed it
 * (main), not spuriously resume its creator. */
TEST(PromiseSchedTest, NestedFiberWakeReturnsToResumer) {
  EventLoop loop;
  WaitScope scope(loop);

  int                    order      = 0;
  int                    child_done = 0, parent_done = 0;
  auto                   gate = async<void>();
  Promise<void>         *gp   = &gate.first;
  PromiseResolver<void> *gr   = &gate.second;

  Promise<void> parent = fiber([&] {
    Promise<void> child = fiber([&] {
      after(10).await();
      child_done = ++order;
    });
    gp->await(); // must stay parked until gr->resolve() below
    parent_done = ++order;
    child.await();
  });

  after(50).await();
  EXPECT_EQ(child_done, 1);
  EXPECT_EQ(parent_done, 0) << "parent fiber was resumed by its child's wake";
  gr->resolve();
  parent.await();
  EXPECT_EQ(parent_done, 2);
}

#endif // XPP_FIBER

/* ═══════════════════════════════════════════════════════════════════
 *  Resource release
 * ═══════════════════════════════════════════════════════════════════ */

/* Once a spawned chain completes, its driver state (and the closure it
 * captured) must be released — no SpawnState↔waker reference cycle. */
TEST(PromiseSchedTest, SpawnReleasesCapturesAfterCompletion) {
  ArcWeak<int> watch;
  {
    EventLoop loop;
    WaitScope scope(loop);

    Promise<void> h;
    {
      auto token = Arc<int>::make(1);
      watch      = Arc<int>::downgrade(token);
      h          = spawn_local([token] { return after(5); }).join();
    }
    h.await();
    drain(loop);
    EXPECT_TRUE(watch.is_expired()) << "spawned chain still alive after completion";
  }
  EXPECT_TRUE(watch.is_expired());
}

/* Destroying a work() promise after its work completed must not cancel
 * an unrelated work item that reused the recycled xWork slot. */
TEST(PromiseSchedTest, CompletedWorkPromiseDoesNotCancelRecycledSlot) {
  EventLoop loop;
  WaitScope scope(loop);

  bool ran = false;
  {
    Promise<int> p = work([] { return 1; });
    EXPECT_EQ(p.await(), 1);
    drain(loop); // let done_fn run: the xWork returns to the freelist
    xEventLoopPost(loop.handle(), [](void *a) { *static_cast<bool *>(a) = true; }, &ran);
  } // ~WorkAdapter
  drain(loop);
  EXPECT_TRUE(ran) << "posted callback was cancelled through a stale xWork handle";
}

/* ═══════════════════════════════════════════════════════════════════
 *  API
 * ═══════════════════════════════════════════════════════════════════ */

TEST(PromiseSchedTest, NamedRaceDropsPendingLoserOnReturn) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      race_result = race(after(60000), resolve());
  race_result.await();
  EXPECT_FALSE(race_result);
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
}

TEST(PromiseSchedTest, RaceDropsPendingLosersBeforeContinuation) {
  EventLoop loop;
  WaitScope scope(loop);
  race(after(60000), resolve(), after(60000))
    .then([&] {
      EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
      return after(0);
    })
    .await();
}

TEST(PromiseSchedTest, FailedCombinationsReleasePendingSiblingsBeforeRethrow) {
  EventLoop loop;
  WaitScope scope(loop);
  for (bool race_first : {false, true}) {
    auto gate     = async<void>();
    auto failure  = resolve().then([] { throw std::range_error("failed branch"); });
    auto pending  = all(std::move(gate.first), after(60000));
    auto combined = race_first ? race(std::move(pending), std::move(failure))
                               : all(std::move(pending), std::move(failure));
    auto next     = combined.then([] { ADD_FAILURE() << "failed chain continued"; });
    EXPECT_THROW(next.await(), std::range_error);
    EXPECT_FALSE(gate.second.is_pending());
    EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
  }
}

TEST(PromiseSchedTest, ReferencesAndMoveOnlyValuesSurviveAll) {
  int  value   = 40;
  auto pending = async<int &>();
  pending.second.resolve(value);
  auto results =
    all(resolve<int &>(value), std::move(pending.first), resolve(Own<int>(new int(2)))).await();
  EXPECT_EQ(&xpp::get<0>(results), &value);
  EXPECT_EQ(&xpp::get<1>(results), &value);
  xpp::get<0>(results) += *xpp::get<2>(results);
  EXPECT_EQ(value, 42);
}

TEST(PromiseSchedTest, DiscardVoidAndValue) {
  EventLoop loop;
  WaitScope scope(loop);

  bool ran = false;
  resolve().then([&ran] { ran = true; }).discard().await();
  EXPECT_TRUE(ran);
  resolve(5).discard().await();
}

TEST(PromiseSchedTest, ExplicitUnitValueIsAContinuationArgument) {
  EXPECT_EQ(resolve(Void{}).then([](Void) { return 42; }).await(), 42);
  resolve(Void{}).discard().await();
}

} // namespace
} // namespace xpp
