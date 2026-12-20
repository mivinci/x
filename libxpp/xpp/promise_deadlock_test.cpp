/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_deadlock_test.cpp - Deferred chains and independent fiber stacks.
 */

#include <chrono>
#include <thread>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/promise_test_helper.h>

#if XPP_FIBER
#include <xpp/fiber.h>
#endif

#include <x/base/event.h>

TEST(PromiseDeadlockTest, DeferredOuterCanReturnAnAlreadyResolvedChain) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           outer   = xpp::async<int>();
  auto           inner   = xpp::async<int>();
  auto           earlier = xpp::schedule_resolve(inner.second, 100, 1);
  auto           later   = xpp::schedule_resolve(outer.second, 7, 5);
  auto           result =
    outer.first.then([&](int a) { return inner.first.then([a](int b) { return a + b; }); });
  EXPECT_EQ(result.await(), 107);
}

TEST(PromiseDeadlockTest, BothResolversFireInTheLastTimer) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           outer = xpp::async<int>();
  auto           inner = xpp::async<int>();
  xpp::Timer     timer(1, 0, [&] {
    inner.second.resolve(42);
    outer.second.resolve(7);
  });
  auto           result =
    outer.first.then([&](int a) { return inner.first.then([a](int b) { return a + b; }); });
  EXPECT_EQ(result.await(), 49);
}

TEST(PromiseDeadlockTest, OuterResolvedByInnerThenCallback) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           outer = xpp::async<int>();
  auto           inner = xpp::async<void>();
  auto           timer = xpp::schedule_resolve(inner.second, 1);
  inner.first.then([&] { outer.second.resolve(42); }).await();
  EXPECT_EQ(outer.first.await(), 42);
}

#if XPP_FIBER

/* ═══════════════════════════════════════════════════════════════════════
 *  Fiber-mode deadlock tests
 *
 * Before the fix, same-thread fiber wake() did xFiberSwitch without
 * setting the woken flag, but park() still looped on while(!woken).
 * The fiber resumed, saw woken==false, xFiberYield'd again — wake
 * lost, deadlock.  These tests exercise the fixed protocol with
 * genuinely pending promises (timers / cross-thread resolve).
 * ═══════════════════════════════════════════════════════════════════════ */

/* Fiber parks on outer (30ms), then parks on inner (60ms).
 * Both promises are genuinely pending when awaited — the fiber
 * suspends twice via xFiberYield and is resumed twice via
 * xFiberSwitch.  Before the fix, the first resume would loop
 * forever (woken not set). */
TEST(PromiseDeadlockTest, FiberNestedAwaitBothPending) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr_outer = xpp::async<int>();
  auto outer_p  = std::move(pr_outer.first);
  auto outer_r  = std::move(pr_outer.second);
  auto pr_inner = xpp::async<int>();
  auto inner_p  = std::move(pr_inner.first);
  auto inner_r  = std::move(pr_inner.second);

  /* Outer resolves at 30ms — fiber parks, then resumes. */
  struct OuterCtx {
    xpp::PromiseResolver<int> *r;
    int                        v;
  };
  auto  *oc          = new OuterCtx{&outer_r, 7};
  xTimer outer_timer = xTimerStart(
    [](void *a) {
      auto *c = static_cast<OuterCtx *>(a);
      c->r->resolve(c->v);
      delete c;
    },
    oc, nullptr, 30, 0);

  /* Inner resolves at 60ms — fiber parks again, then resumes. */
  struct InnerCtx {
    xpp::PromiseResolver<int> *r;
    int                        v;
  };
  auto  *ic          = new InnerCtx{&inner_r, 100};
  xTimer inner_timer = xTimerStart(
    [](void *a) {
      auto *c = static_cast<InnerCtx *>(a);
      c->r->resolve(c->v);
      delete c;
    },
    ic, nullptr, 60, 0);

  auto p = xpp::fiber([&]() {
    int ov = outer_p.await(); /* park → 30ms → xFiberSwitch → resume */
    int iv = inner_p.await(); /* park → 60ms → xFiberSwitch → resume */
    return ov + iv;
  });

  EXPECT_EQ(std::move(p).await(), 107);

  if (inner_timer) xTimerStop(inner_timer);
  if (outer_timer) xTimerStop(outer_timer);
}

/* Fiber parks on outer. Single timer resolves both outer and inner
 * simultaneously. Fiber resumes, then inner.await() is immediate
 * (already resolved by the same timer fire). */
TEST(PromiseDeadlockTest, FiberNestedAwaitSimultaneousResolve) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr_outer = xpp::async<int>();
  auto outer_p  = std::move(pr_outer.first);
  auto outer_r  = std::move(pr_outer.second);
  auto pr_inner = xpp::async<int>();
  auto inner_p  = std::move(pr_inner.first);
  auto inner_r  = std::move(pr_inner.second);

  struct Ctx {
    xpp::PromiseResolver<int> *inner_r;
    xpp::PromiseResolver<int> *outer_r;
  };
  auto  *ctx   = new Ctx{&inner_r, &outer_r};
  xTimer timer = xTimerStart(
    [](void *a) {
      auto *c = static_cast<Ctx *>(a);
      c->inner_r->resolve(42);
      c->outer_r->resolve(7);
      delete c;
    },
    ctx, nullptr, 30, 0);

  auto p = xpp::fiber([&]() {
    int ov = outer_p.await(); /* park → 30ms → resume (both resolved) */
    int iv = inner_p.await(); /* already resolved — immediate */
    return ov + iv;
  });

  EXPECT_EQ(std::move(p).await(), 49);

  if (timer) xTimerStop(timer);
}

/* Cross-thread resolve wakes a parked fiber.
 *
 * A worker thread calls resolver.resolve() from a different thread.
 * PromiseWaker::wake() detects loop != xEventLoopCurrent() and posts
 * on_wake to the fiber's event loop. on_wake runs on the loop thread
 * and calls xFiberSwitch to resume the fiber.  This exercises the
 * cross-thread fiber wake path (on_wake's fiber branch). */
TEST(PromiseDeadlockTest, FiberCrossThreadResolve) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<int>();
  auto p  = std::move(pr.first);
  auto r  = std::move(pr.second);

  /* Worker thread resolves after 30ms — from a different thread. */
  std::thread worker([&r]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    r.resolve(42);
  });

  auto fiber_p = xpp::fiber([&]() {
    return p.await(); /* park → cross-thread resolve → on_wake → xFiberSwitch */
  });

  EXPECT_EQ(std::move(fiber_p).await(), 42);
  worker.join();
}

#endif // XPP_FIBER
