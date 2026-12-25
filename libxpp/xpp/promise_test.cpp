/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_test.cpp - Tests for xpp::Promise
 *
 * All tests run inside a WaitScope — no runtime layer needed.
 */

#include <chrono>
#include <stdexcept>
#include <string>
#include <thread>
#include <type_traits>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/promise.h>
#include <xpp/promise/test_helper.h>
#include <xpp/task/spawn.h>
#include <xpp/vec.h>

#include <x/base/event.h>

/* ───────────────────── Immediate resolve ───────────────────── */

TEST(PromiseTest, ResolveImmediateInt) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::resolve(42);
  EXPECT_EQ(p.await(), 42);
}

TEST(PromiseTest, ResolveImmediateVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::yield();
  p.await();
  SUCCEED();
}

TEST(PromiseTest, ResolveImmediateString) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::resolve(std::string("hello"));
  EXPECT_EQ(p.await(), "hello");
}

/* ───────────────────── then() chain ───────────────────── */

TEST(PromiseTest, ThenTransformInt) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::resolve(1).then([](int x) { return x + 1; }).await();
  EXPECT_EQ(result, 2);
}

TEST(PromiseTest, ThenChainedTransforms) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result =
    xpp::resolve(10).then([](int x) { return x * 2; }).then([](int x) { return x - 5; }).await();
  EXPECT_EQ(result, 15);
}

TEST(PromiseTest, ThenVoidToInt) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::yield().then([]() { return 42; }).await();
  EXPECT_EQ(result, 42);
}

TEST(PromiseTest, ThenIntToVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::resolve(42).then([](int) {}).await();
  SUCCEED();
}

TEST(PromiseTest, ThenReturnsPromise) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::resolve(1).then([](int x) { return xpp::resolve(x * 10); }).await();
  EXPECT_EQ(result, 10);
}

/* ───────────────────── Deferred resolve ───────────────────── */

TEST(PromiseTest, DeferredResolveInt) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto       pr = xpp::async<int>();
  auto       p  = std::move(pr.first);
  auto       r  = std::move(pr.second);
  xpp::Timer t  = schedule_resolve(r, 99, 50);

  EXPECT_EQ(p.await(), 99);
}

TEST(PromiseTest, DeferredResolveVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto       pr = xpp::async<void>();
  auto       p  = std::move(pr.first);
  auto       r  = std::move(pr.second);
  xpp::Timer t  = schedule_resolve(r, 50);

  p.await();
}

TEST(PromiseTest, DeferredResolveWithThen) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto       pr = xpp::async<int>();
  auto       p  = std::move(pr.first);
  auto       r  = std::move(pr.second);
  xpp::Timer t  = schedule_resolve(r, 7, 50);

  int result = p.then([](int x) { return x * 3; }).await();
  EXPECT_EQ(result, 21);
}

/* ───────────────────── defer / yield ───────────────────── */

TEST(PromiseTest, EvalSynchronous) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::lazy([] { return 42; }).await();
  EXPECT_EQ(result, 42);
}

TEST(PromiseTest, YieldThenTransform) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::yield().then([] { return 1; }).await();
  EXPECT_EQ(result, 1);
}

/* ───────────────────── discard ───────────────────── */

TEST(PromiseTest, DiscardValue) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::resolve(42).discard().await();
  SUCCEED();
}

/* ───────────────────── empty promise ───────────────────── */

TEST(PromiseTest, ThenConsumesOnlyOnce) {
  auto root    = xpp::resolve(7);
  auto doubled = root.then([](int x) { return 2 * x; });
  EXPECT_FALSE(root);
  EXPECT_THROW(root.then([](int x) { return 3 * x; }), std::logic_error);
  EXPECT_EQ(doubled.await(), 14);

  xpp::Promise<void> empty;
  EXPECT_THROW(empty.discard(), std::logic_error);
  EXPECT_THROW(empty.await(), std::logic_error);
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto job = xpp::spawn_local([](xpp::Promise<void> value) { return value; }, std::move(empty));
  EXPECT_THROW(job.join().await(), std::logic_error);
}

/* ───────────────────── Resolver ───────────────────── */

TEST(PromiseTest, ResolverIsPendingBeforeResolve) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<int>();
  auto p  = std::move(pr.first);
  auto r  = std::move(pr.second);
  EXPECT_TRUE(r.is_pending());
  r.resolve(1);
  EXPECT_FALSE(r.is_pending());
  EXPECT_EQ(p.await(), 1);
}

TEST(PromiseTest, ResolveBeforePollIsImmediate) {
  /* resolve() before await() — poll should see ready immediately,
   * no event loop iteration needed. */
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<int>();
  auto p  = std::move(pr.first);
  auto r  = std::move(pr.second);
  r.resolve(77);
  EXPECT_EQ(p.await(), 77);
}

TEST(PromiseTest, ResolveVoidBeforePoll) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<void>();
  auto p  = std::move(pr.first);
  auto r  = std::move(pr.second);
  r.resolve();
  p.await();
  SUCCEED();
}

/* ───────────────────── void → void then ───────────────────── */

TEST(PromiseTest, ThenVoidToVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  bool called = false;
  xpp::yield().then([&called]() { called = true; }).await();
  EXPECT_TRUE(called);
}

TEST(PromiseTest, ThenVoidToVoidChained) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int counter = 0;
  xpp::yield()
    .then([&counter]() { counter++; })
    .then([&counter]() { counter++; })
    .then([&counter]() { counter++; })
    .await();
  EXPECT_EQ(counter, 3);
}

/* ───────────────────── Promise move ───────────────────── */

TEST(PromiseTest, MovePromise) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto              p1 = xpp::resolve(5);
  xpp::Promise<int> p2 = std::move(p1);
  EXPECT_FALSE(p1);
  EXPECT_TRUE(p2);
  EXPECT_EQ(p2.await(), 5);
}

TEST(PromiseTest, NestedWaitRejectsBeforePollEvenWithoutLoop) {
  bool ran   = false;
  auto inner = xpp::lazy([&] {
    ran = true;
    return 100;
  });
  auto outer = xpp::resolve().then([&] { return inner.await(); });
  EXPECT_THROW(outer.await(), xpp::BlockingAwaitError);
  EXPECT_FALSE(ran);
  ASSERT_TRUE(inner);
  EXPECT_EQ(inner.await(), 100);
}

TEST(PromiseTest, NestedWaitRejectsAfterSuspensionAndRestoresGuard) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           pending = xpp::async<int>();
  auto           outer   = xpp::after(1).then([&] { return pending.first.await(); });
  EXPECT_THROW(outer.await(), xpp::BlockingAwaitError);
  ASSERT_TRUE(pending.first);
  pending.second.resolve(42);
  EXPECT_EQ(pending.first.await(), 42);
  xpp::after(0).await();
}

TEST(PromiseTest, NestedReturnedPromisesFlattenAcrossTimers) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           result = xpp::resolve(1).then([](int a) {
    return xpp::after(1).then([a] {
      int b = a * 2;
      return xpp::after(1).then([b] { return b + 300; });
    });
  });
  EXPECT_EQ(result.await(), 302);
}

/* ───────────────────── Cross-thread resolve ───────────────────── */

/**
 * Resolver::resolve() is thread-safe — may be called from any thread.
 * These tests verify that a worker thread can resolve a promise while
 * the WaitScope thread blocks in await().
 */

TEST(PromiseTest, CrossThreadResolveInt) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<int>();
  auto r  = std::move(pr.second);

  std::thread worker([&r]() {
    /* Simulate async work — resolve from another thread */
    r.resolve(77);
  });

  EXPECT_EQ(pr.first.await(), 77);
  worker.join();
}

TEST(PromiseTest, CrossThreadResolveVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<void>();
  auto r  = std::move(pr.second);

  std::thread worker([&r]() { r.resolve(); });

  pr.first.await();
  worker.join();
  SUCCEED();
}

TEST(PromiseTest, CrossThreadResolveString) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<std::string>();
  auto r  = std::move(pr.second);

  std::thread worker([&r]() { r.resolve(std::string("from another thread")); });

  EXPECT_EQ(pr.first.await(), "from another thread");
  worker.join();
}

TEST(PromiseTest, CrossThreadResolveWithThen) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<int>();
  auto r  = std::move(pr.second);

  std::thread worker([&r]() { r.resolve(21); });

  int result = pr.first.then([](int x) { return x * 2; }).await();
  EXPECT_EQ(result, 42);
  worker.join();
}

TEST(PromiseTest, CrossThreadResolveDelayed) {
  /* Worker thread sleeps before resolving — verifies that await()
   * blocks and the event loop runs while waiting. */
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<int>();
  auto r  = std::move(pr.second);

  std::thread worker([&r]() {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    r.resolve(99);
  });

  EXPECT_EQ(pr.first.await(), 99);
  worker.join();
}

TEST(PromiseTest, CrossThreadResolveBeforePoll) {
  /* Worker resolves before await() is even called — poll should see
   * the value immediately without running the event loop. */
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pr = xpp::async<int>();
  auto r  = std::move(pr.second);

  std::thread worker([&r]() { r.resolve(42); });
  worker.join();

  /* Now wait — promise is already resolved. */
  EXPECT_EQ(pr.first.await(), 42);
}

/* ───────────────────── after() — timer-based deferred promise ───────────────────── */

TEST(PromiseTest, AfterZeroDelayResolves) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  bool fired = false;
  xpp::after(0).then([&]() { fired = true; }).await();
  EXPECT_TRUE(fired);
}

TEST(PromiseTest, AfterApproximateDelay) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto t0 = std::chrono::steady_clock::now();
  xpp::after(30).await();
  auto ms =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
      .count();

  EXPECT_GE(ms, 25) << "should wait at least ~25ms, got " << ms;
  EXPECT_LE(ms, 500) << "should not take too long, got " << ms;
}

TEST(PromiseTest, AfterThenVoidChain) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int step = 0;
  xpp::after(10).then([&]() { step = 1; }).then([&]() { step = 2; }).await();

  EXPECT_EQ(step, 2);
}

TEST(PromiseTest, AfterThenReturnValue) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result = xpp::after(10).then([]() -> int { return 42; }).await();
  EXPECT_EQ(result, 42);
}

TEST(PromiseTest, AfterComposeWithImmediatePromise) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int result =
    xpp::after(10).then([]() { return xpp::resolve(7); }).then([](int x) { return x * 6; }).await();

  EXPECT_EQ(result, 42);
}

TEST(PromiseTest, AfterSequentialWaitsInOrder) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::Vec<int> order;

  xpp::after(10).then([&]() { order.push(0); }).await();
  xpp::after(10).then([&]() { order.push(1); }).await();
  xpp::after(10).then([&]() { order.push(2); }).await();

  ASSERT_EQ(order.size(), 3u);
  EXPECT_EQ(order[0], 0);
  EXPECT_EQ(order[1], 1);
  EXPECT_EQ(order[2], 2);
}

TEST(PromiseTest, AfterNestedAfter) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto t0 = std::chrono::steady_clock::now();
  xpp::after(10).then([]() { return xpp::after(20); }).await();

  auto ms =
    std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
      .count();
  EXPECT_GE(ms, 25) << "nested 10+20ms should take at least ~25ms, got " << ms;
}

TEST(PromiseTest, AfterIndependentTimersAllFire) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int  a = 0, b = 0;
  auto pa = xpp::after(10).then([&]() { a = 42; });
  auto pb = xpp::after(20).then([&]() { b = 99; });

  pa.await();
  pb.await();

  EXPECT_EQ(a, 42);
  EXPECT_EQ(b, 99);
}

/* ───────────────────── after() — lifecycle safety tests ───────────────────── */

TEST(PromiseTest, AfterDestroyedBeforeFire) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  /* Construct a promise that won't fire for a long time, then drop it
   * immediately. ~TimerPromiseNode should call xTimerStop and no
   * use-after-free should occur. Pumping the loop briefly should not
   * crash. */
  {
    auto p = xpp::after(60000);
    (void)p;
  } // ← ~Promise here

  /* Run the loop briefly to confirm no deferred callback fires. */
  loop.run(xpp::RunMode::NoWait);
}

TEST(PromiseTest, AfterLoopDestroyedBeforeFire) {
  /* Construct a promise with a long delay, then destroy the loop
   * without firing. The on_cancel_cb should mark the node as fired
   * and null m_handle. Then dropping the promise should not crash. */
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  {
    auto p = xpp::after(60000);
    (void)p;
  } // Drop the promise first — ~TimerPromiseNode calls xTimerStop

  /* If we hadn't dropped the promise, destroying the loop would
   * trigger on_cancel_cb. Test that variant too: */
  {
    xpp::EventLoop loop2;
    xpp::WaitScope scope2(loop2);
    auto           p = xpp::after(60000);
    (void)p;
    /* ~WaitScope leaves; ~EventLoop destroys loop; on_cancel_cb fires */
  }
}

TEST(PromiseTest, AfterStillResolvesOnFire) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  /* Regression: the happy path must still work. */
  bool fired = false;
  xpp::after(10).then([&]() { fired = true; }).await();
  EXPECT_TRUE(fired);
}

TEST(PromiseTest, DeducesTheResultOfTheStoredCallable) {
  struct Fetch {
    int operator()() & {
      return 21;
    }
  };
  struct Double {
    xpp::Promise<int> operator()(int n) & {
      return xpp::resolve(n * 2);
    }
    double operator()(int) && = delete;
  };
  auto chain = xpp::resolve().then(Fetch{}).then(Double{});
  static_assert(std::is_same<decltype(chain), xpp::Promise<int>>::value, "flatten the lvalue call");
  EXPECT_EQ(chain.await(), 42);
  EXPECT_EQ(xpp::lazy(Fetch{}).await(), 21);
}

TEST(PromiseTest, AfterThenChain) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  /* Composition with then() must still work. */
  int result = xpp::after(10).then([]() { return 42; }).then([](int x) { return x * 2; }).await();
  EXPECT_EQ(result, 84);
}

/* ── Arena integration tests ───────────────────────────────────────── */

TEST(PromiseTest, ThrowingContinuationReleasesItsArenaAndPredecessor) {
  struct ThrowOnMove {
    ThrowOnMove() = default;
    ThrowOnMove(ThrowOnMove &&) {
      throw std::runtime_error("move");
    }
    xpp::Promise<int> operator()(int n) const {
      return xpp::resolve(n);
    }
  };

  xpp::ArcWeak<int> capture;
  xpp::Promise<int> chain;
  {
    auto token = xpp::Arc<int>::make(42);
    capture    = xpp::Arc<int>::downgrade(token);
    chain      = xpp::resolve().then([token] { return *token; });
  }
  EXPECT_THROW(chain.then(ThrowOnMove{}), std::runtime_error);
  EXPECT_FALSE(chain);
  EXPECT_TRUE(capture.is_expired());

  auto long_chain = xpp::resolve(0);
  for (int i = 0; i < 12; ++i)
    long_chain = long_chain.then([i](int n) { return n + i; });
  EXPECT_THROW(long_chain.then(ThrowOnMove{}), std::runtime_error);
  EXPECT_FALSE(long_chain);
}

// 4.2: Arena hit — a .then() chain of small nodes fits in one 256B arena.
// Each TransformPromiseNode is ~40B (16B header + 24B data). A chain of
// 5 nodes = ~200B, fits in 256B. If arena allocation is broken (misaligned,
// corrupted, etc.), the chain would crash or produce wrong results.
TEST(PromiseTest, ArenaHitShortChain) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // 5 .then() calls — all TransformPromiseNodes should fit in one arena.
  int result = xpp::resolve(1)
                 .then([](int x) { return x + 1; }) // 2
                 .then([](int x) { return x + 1; }) // 3
                 .then([](int x) { return x + 1; }) // 4
                 .then([](int x) { return x + 1; }) // 5
                 .then([](int x) { return x + 1; }) // 6
                 .await();
  EXPECT_EQ(result, 6);
}

// 4.2b: Longer chain still works — exercises arena bump pointer.
TEST(PromiseTest, ArenaHitLongChain) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // 8 .then() calls — ~320B of nodes. First few in arena, rest overflow
  // to heap. Either way, the chain must produce the correct result.
  auto p = xpp::resolve(0);
  for (int i = 0; i < 8; ++i) {
    p = p.then([](int x) { return x + 1; });
  }
  EXPECT_EQ(p.await(), 8);
}

// 4.3: Arena overflow — lambdas with large captures exceed 256B arena.
// Nodes that don't fit fall back to heap. The chain must still work.
TEST(PromiseTest, ArenaOverflowLargeCaptures) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // Each lambda captures a 64-byte array, making each TransformPromiseNode
  // ~80B (16 header + 24 base + 64 capture). Three nodes = ~240B, fits.
  // Four nodes = ~320B, overflows — last node goes to heap.
  char buf1[64] = {};
  buf1[0]       = 1;
  char buf2[64] = {};
  buf2[0]       = 2;
  char buf3[64] = {};
  buf3[0]       = 3;
  char buf4[64] = {};
  buf4[0]       = 4;

  int result = xpp::resolve(0)
                 .then([buf1](int x) { return x + static_cast<int>(buf1[0]); })
                 .then([buf2](int x) { return x + static_cast<int>(buf2[0]); })
                 .then([buf3](int x) { return x + static_cast<int>(buf3[0]); })
                 .then([buf4](int x) { return x + static_cast<int>(buf4[0]); })
                 .await();
  EXPECT_EQ(result, 10); // 0 + 1 + 2 + 3 + 4
}

// 4.4: Destruction routing — arena-allocated nodes skip ::operator delete,
// heap-allocated nodes don't. Verified by creating and destroying many
// chains in a loop. If routing is wrong (double-free or leak), ASan/LSan
// in CI would catch it. Here we verify no crash.
TEST(PromiseTest, ArenaDestructionRoutingManyChains) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // Create and destroy 100 short chains. If arena deallocation is broken
  // (use-after-free, double-free), this would crash.
  for (int i = 0; i < 100; ++i) {
    auto p = xpp::resolve(i)
               .then([](int x) { return x + 1; })
               .then([](int x) { return x * 2; })
               .then([](int x) { return x - 3; });
    // p destroyed here — triggers arena deallocation.
  }

  // Also test mixed: some chains short (arena), some long (overflow).
  for (int i = 0; i < 50; ++i) {
    char big[64] = {};
    big[0]       = static_cast<char>(i);
    auto p       = xpp::resolve(0)
               .then([big](int x) { return x + static_cast<int>(big[0]); })
               .then([big](int x) { return x + static_cast<int>(big[0]); })
               .then([big](int x) { return x + static_cast<int>(big[0]); })
               .then([big](int x) { return x + static_cast<int>(big[0]); })
               .then([big](int x) { return x + static_cast<int>(big[0]); });
    // p destroyed — mix of arena and heap nodes.
  }

  SUCCEED(); // No crash = routing is correct.
}

// 4.4b: Destruction with await() — verify arena is freed after await()
// consumes the promise.
TEST(PromiseTest, ArenaDestructionAfterWait) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  // await() consumes the promise — arena must be freed in the process.
  for (int i = 0; i < 50; ++i) {
    int result =
      xpp::resolve(i).then([](int x) { return x + 1; }).then([](int x) { return x * 2; }).await();
    EXPECT_EQ(result, (i + 1) * 2);
  }
}
