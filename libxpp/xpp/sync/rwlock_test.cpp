/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/executor.h>
#include <xpp/sync/rwlock.h>
#include <xpp/vec.h>

namespace xpp {
namespace {
using Lock = sync::RwLock<int>;

static_assert(std::is_same<decltype(*std::declval<Lock::ReadGuard>()), const int &>::value,
              "read guards give shared const access");
static_assert(!std::is_copy_constructible<Lock::WriteGuard>::value, "guards are move-only");
static_assert(!std::is_copy_constructible<Lock::ReadGuard>::value, "guards are move-only");

TEST(AsyncRwLockTest, ReadBatchCannotPassAQueuedWriter) {
  EventLoop loop;
  WaitScope scope(loop);
  Lock      value(1);
  auto      copy = value;
  auto      held = value.try_read();
  EXPECT_TRUE(copy.try_read());
  auto writer = spawn(copy.write());
  auto first  = spawn(value.read());
  auto second = spawn(copy.read());
  auto tail   = spawn(value.write());
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(value.try_read());
  EXPECT_FALSE(value.try_write());
  held = none;
  EXPECT_FALSE(value.try_read());
  {
    auto guard = writer.await();
    *guard     = 42;
  }
  EXPECT_FALSE(value.try_read());
  {
    auto a = first.await();
    auto b = second.await();
    EXPECT_EQ(*a, 42);
    EXPECT_EQ(*b, 42);
    a = std::move(b);
    EXPECT_FALSE(copy.try_write());
  }
  EXPECT_FALSE(copy.try_write());
  EXPECT_EQ(*tail.await(), 42);
  EXPECT_TRUE(value.try_write());
}

TEST(AsyncRwLockTest, RemovingAWriterLetsQueuedReadersJoinActiveReaders) {
  EventLoop loop;
  WaitScope scope(loop);
  Lock      lock(7);
  auto      held   = lock.read().await();
  auto      writer = Executor::current().spawn([&] { return lock.write(); });
  auto      reader = spawn(lock.read());
  loop.run(RunMode::NoWait);
  ASSERT_FALSE(lock.try_read());
  writer.abort();
  EXPECT_THROW(writer.join().await(), TaskCancelled);
  auto result = timeout(1000, std::move(reader)).await();
  ASSERT_TRUE(result);
  EXPECT_EQ(*result.unwrap(), *held);
  EXPECT_TRUE(lock.try_read());
  EXPECT_FALSE(lock.try_write());
}

TEST(AsyncRwLockTest, DroppingGrantedReadersAndWriterReturnsEachReservation) {
  EventLoop loop;
  WaitScope scope(loop);
  Lock      lock(7);
  auto      held     = lock.try_write();
  auto      executor = Executor::current();
  auto      a        = executor.spawn([&] { return lock.read(); });
  auto      b        = executor.spawn([&] { return lock.read(); });
  auto      writer   = executor.spawn([&] { return lock.write(); });
  auto      last     = spawn(lock.read());
  loop.run(RunMode::NoWait);
  held = none;
  a.abort();
  b.abort();
  writer.abort();
  EXPECT_THROW(a.join().await(), TaskCancelled);
  EXPECT_THROW(b.join().await(), TaskCancelled);
  EXPECT_THROW(writer.join().await(), TaskCancelled);
  EXPECT_EQ(*last.await(), 7);
  EXPECT_TRUE(lock.try_write());

  auto read    = lock.try_read();
  auto next    = executor.spawn([&] { return lock.write(); });
  auto waiting = spawn(lock.read());
  loop.run(RunMode::NoWait);
  read = none;
  EXPECT_FALSE(lock.try_read());
  next.abort();
  EXPECT_THROW(next.join().await(), TaskCancelled);
  EXPECT_EQ(*waiting.await(), 7);
  EXPECT_TRUE(lock.try_write());
}

TEST(AsyncRwLockTest, ConcurrentReadersAndWritersKeepTheValueConsistent) {
  struct Pair {
    int x = 0;
    int y = 0;
  };
  using Shared = sync::RwLock<Pair>;
  Runtime               runtime(4);
  Shared                lock;
  Vec<JoinHandle<void>> jobs;
  for (int i = 0; i < 128; ++i) {
    jobs.push(runtime.spawn([lock] {
      return lock.write().then([](Shared::WriteGuard guard) {
        ++guard->x;
        ++guard->y;
      });
    }));
    jobs.push(runtime.spawn([lock] {
      return lock.read().then([](Shared::ReadGuard guard) { EXPECT_EQ(guard->x, guard->y); });
    }));
  }
  for (auto &job : jobs)
    job.join().await();
  auto result = lock.read().await();
  EXPECT_EQ(result->x, 128);
  EXPECT_EQ(result->y, 128);
}

} // namespace
} // namespace xpp
