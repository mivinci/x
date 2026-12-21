/*
 * mutex_test.cpp — Tests for xpp::sys::Mutex<T>.
 */
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/sys/mutex.h>

// ── Basic lock/unlock ────────────────────────────────────────────────

TEST(MutexTest, BasicLock) {
  xpp::sys::Mutex<int> m(0);
  {
    auto g = m.lock();
    *g     = 42;
  }
  auto g2 = m.lock();
  EXPECT_EQ(*g2, 42);
}

// ── Struct data ──────────────────────────────────────────────────────

struct Foo {
  int x;
  int y;
};

TEST(MutexTest, StructData) {
  xpp::sys::Mutex<Foo> m(Foo{1, 2});
  {
    auto g = m.lock();
    g->x   = 42;
    g->y   = 99;
  }
  auto g = m.lock();
  EXPECT_EQ(g->x, 42);
  EXPECT_EQ(g->y, 99);
}

// ── move-only guard ──────────────────────────────────────────────────

TEST(MutexTest, GuardIsMoveOnly) {
  xpp::sys::Mutex<int> m(0);
  auto                 g = m.lock();
  *g                     = 7;
  auto g2                = std::move(g); // move to another guard
  EXPECT_EQ(*g2, 7);
}

TEST(MutexTest, TryLockTransfersOwnershipToGuard) {
  xpp::sys::Mutex<int> value(1);
  {
    auto acquired = value.try_lock();
    ASSERT_TRUE(acquired);
    auto guard            = std::move(acquired).unwrap();
    *guard                = 42;
    bool        contended = false;
    std::thread contender([&] { contended = value.try_lock().is_none(); });
    contender.join();
    EXPECT_TRUE(contended);
  }
  auto again = value.try_lock();
  ASSERT_TRUE(again);
  EXPECT_EQ(*again.unwrap(), 42);
}
