/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * fiber_test.cpp — Tests for xpp::fiber() stackful coroutine integration.
 */

#include <cstdint>
#include <limits>
#include <stdexcept>

#include <gtest/gtest.h>
#include <xpp/fiber.h>
#include <xpp/own.h>
#include <xpp/promise.h>

namespace {

/* ═══════════════════════════════════════════════════════════════════
 *  Basic fiber lifecycle
 * ═══════════════════════════════════════════════════════════════════ */

TEST(FiberTest, ImmediateReturn) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() { return 42; });
  EXPECT_EQ(std::move(p).await(), 42);
}

TEST(FiberTest, ImmediateReturnVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  bool called = false;
  auto p      = xpp::fiber([&called]() { called = true; });
  std::move(p).await();
  EXPECT_TRUE(called);
}

TEST(FiberTest, OverAlignedCallbackSurvivesSuspension) {
  struct alignas(128) Job {
    xpp::Own<int> value;

    std::uintptr_t operator()() & {
      xpp::after(1).await();
      EXPECT_EQ(*value, 42);
      return reinterpret_cast<std::uintptr_t>(this);
    }
  };
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           task = xpp::fiber(Job{xpp::Own<int>(new int(42))});
  EXPECT_EQ(task.await() % alignof(Job), 0u);
}

TEST(FiberTest, DefaultStackSize) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() { return std::string("hello"); });
  EXPECT_EQ(std::move(p).await(), "hello");
}

#ifndef _WIN32
TEST(FiberTest, ImpossibleStackSizeRejectsPromise) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  bool           called = false;
  auto           p      = xpp::fiber(std::numeric_limits<size_t>::max(), [&] { called = true; });
  ASSERT_TRUE(p);
  EXPECT_THROW(p.await(), std::runtime_error);
  EXPECT_FALSE(called);
}
#endif

TEST(FiberTest, CustomStackSize) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber(32768, []() { return 99; });
  EXPECT_EQ(std::move(p).await(), 99);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Fiber with Promise::await()
 * ═══════════════════════════════════════════════════════════════════ */

TEST(FiberTest, WaitOnResolvedPromise) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    auto r = xpp::resolve(7).await();
    return r * 2;
  });
  EXPECT_EQ(std::move(p).await(), 14);
}

TEST(FiberTest, WaitOnPendingPromise) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    auto r = xpp::yield().then([]() { return 10; });
    return r.await();
  });
  EXPECT_EQ(std::move(p).await(), 10);
}

/* Fiber awaits a genuinely pending same-thread promise (timer).
 * Regression test for the deadlock where same-thread fiber wake()
 * didn't set the done flag, causing park() to loop forever. */
TEST(FiberTest, AwaitTimer) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    xpp::after(10).await();
    return 42;
  });
  EXPECT_EQ(std::move(p).await(), 42);
}

TEST(FiberTest, AwaitTimerMultiple) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    xpp::after(10).await();
    xpp::after(10).await();
    xpp::after(10).await();
    return 7;
  });
  EXPECT_EQ(std::move(p).await(), 7);
}

TEST(FiberTest, ChainWaitMultiple) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    int a = xpp::resolve(1).await();
    int b = xpp::resolve(2).await();
    int c = xpp::resolve(3).await();
    return a + b + c;
  });
  EXPECT_EQ(std::move(p).await(), 6);
}

TEST(FiberTest, WaitInsideThen) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    return xpp::yield().then([]() { return 5; }).then([](int x) { return x * 2; }).await();
  });
  EXPECT_EQ(std::move(p).await(), 10);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Multiple fibers
 * ═══════════════════════════════════════════════════════════════════ */

TEST(FiberTest, TwoFibersSequential) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p1 = xpp::fiber([]() { return xpp::resolve(1).await(); });
  auto p2 = xpp::fiber([]() { return xpp::resolve(2).await(); });

  EXPECT_EQ(std::move(p1).await(), 1);
  EXPECT_EQ(std::move(p2).await(), 2);
}

TEST(FiberTest, TenFibersInSequence) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int sum = 0;
  for (int i = 0; i < 10; i++) {
    auto p = xpp::fiber([i]() { return i * 10; });
    sum += std::move(p).await();
  }
  EXPECT_EQ(sum, 450);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Fiber with complex types
 * ═══════════════════════════════════════════════════════════════════ */

TEST(FiberTest, StringReturn) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    std::string a = xpp::resolve(std::string("hello")).await();
    std::string b = xpp::resolve(std::string(" world")).await();
    return a + b;
  });
  EXPECT_EQ(std::move(p).await(), "hello world");
}

TEST(FiberTest, MoveOnlyType) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto p = xpp::fiber([]() {
    auto a = xpp::resolve(xpp::Own<int>(new int(42))).await();
    return *a;
  });
  EXPECT_EQ(std::move(p).await(), 42);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Lambda captures
 * ═══════════════════════════════════════════════════════════════════ */

TEST(FiberTest, CaptureByValue) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int  x = 100;
  auto p = xpp::fiber([x]() { return x + 1; });
  EXPECT_EQ(std::move(p).await(), 101);
}

TEST(FiberTest, CaptureByReference) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int  value = 0;
  auto p     = xpp::fiber([&value]() { value = 42; });
  std::move(p).await();
  EXPECT_EQ(value, 42);
}

/* ═══════════════════════════════════════════════════════════════════
 *  Recursive fibers — spawn fiber inside fiber
 * ═══════════════════════════════════════════════════════════════════ */

TEST(FiberTest, NestedFiberChildReturnsToParent) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto outer = xpp::fiber(65536, []() {
    // Spawn inner fiber — it yields back to us, not to main
    auto inner = xpp::fiber(32768, []() { return 42; });
    // .await() on inner: inner suspends, yields back to outer
    // When inner resolves, outer resumes and gets the value
    return std::move(inner).await() + 1;
  });

  EXPECT_EQ(std::move(outer).await(), 43);
}

TEST(FiberTest, NestedFiberPendingPromises) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto outer = xpp::fiber(65536, []() {
    auto inner = xpp::fiber(32768, []() {
      int a = xpp::resolve(3).await();
      int b = xpp::resolve(4).await();
      return a + b;
    });
    int  x     = std::move(inner).await();
    int  y     = xpp::resolve(10).await();
    return x + y;
  });

  EXPECT_EQ(std::move(outer).await(), 17);
}

TEST(FiberTest, NestedFiberVoid) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  bool inner_called = false;
  bool outer_called = false;

  auto outer = xpp::fiber(65536, [&]() {
    auto inner = xpp::fiber(32768, [&]() {
      inner_called = true;
      // void fiber — no return value
    });
    std::move(inner).await();
    outer_called = true;
  });

  std::move(outer).await();
  EXPECT_TRUE(inner_called);
  EXPECT_TRUE(outer_called);
}

TEST(FiberTest, TripleNestedFiber) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto level1 = xpp::fiber(65536, []() {
    auto level2 = xpp::fiber(32768, []() {
      auto level3 = xpp::fiber(16384, []() { return xpp::resolve(100).await(); });
      return std::move(level3).await() + 10;
    });
    return std::move(level2).await() + 1;
  });

  EXPECT_EQ(std::move(level1).await(), 111); /* 100 + 10 + 1 */
}

} // namespace
