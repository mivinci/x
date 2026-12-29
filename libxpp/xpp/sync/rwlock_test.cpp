/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/runtime.h>
#include <xpp/sync/rwlock.h>
#include <xpp/vec.h>

namespace xpp {
namespace {
using Lock = sync::RwLock<int>;

static_assert(std::is_same<decltype(*std::declval<Lock::ReadGuard>()), const int &>::value,
              "read guards give shared const access");
static_assert(!std::is_copy_constructible<Lock::WriteGuard>::value, "guards are move-only");
static_assert(!std::is_copy_constructible<Lock::ReadGuard>::value, "guards are move-only");

static_assert(sync::_::IsOwnedResult<void>::value, "a callback can return nothing");
static_assert(sync::_::IsOwnedResult<Own<int>>::value, "a callback can return a move-only value");
static_assert(!sync::_::IsOwnedResult<int &>::value, "a reference would outlive the lock");
static_assert(!sync::_::IsOwnedResult<const int &&>::value, "a reference would outlive the lock");
static_assert(!sync::_::IsOwnedResult<Promise<int>>::value, "a promise runs without the lock");
static_assert(!sync::_::IsOwnedResult<const Promise<void>>::value, "a promise runs without it");

TEST(AsyncRwLockTest, ReadBatchCannotPassAQueuedWriter) {
  EventLoop loop;
  WaitScope scope(loop);
  Lock      value(1);
  auto      copy = value;
  auto      held = value.try_read();
  EXPECT_TRUE(copy.try_read());
  auto writer = spawn_local([&] { return copy.write(); }).join();
  auto first  = spawn_local([&] { return value.read(); }).join();
  auto second = spawn_local([&] { return copy.read(); }).join();
  auto tail   = spawn_local([&] { return value.write(); }).join();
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
  auto      reader = spawn_local([&] { return lock.read(); }).join();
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
  auto      last     = spawn_local([&] { return lock.read(); }).join();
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
  auto waiting = spawn_local([&] { return lock.read(); }).join();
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
  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Shared                      lock;
  Vec<task::JoinHandle<void>> jobs;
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

TEST(AsyncRwLockTest, CallbacksReleaseBeforeDeliveringTheirOutcome) {
  EventLoop loop;
  WaitScope scope(loop);
  Lock      lock(3);
  auto      update = lock.with_write([&](int &value) {
    EXPECT_FALSE(lock.try_read());
    value *= 2;
  });
  EXPECT_EQ(*lock.try_read().unwrap(), 3); // Nothing happens before the first poll.
  std::move(update).then([&] { EXPECT_TRUE(lock.try_write()); }).await();
  auto shared = lock.try_read();
  auto result = lock
                  .with_read([&](const int &value) {
                    EXPECT_TRUE(lock.try_read());
                    EXPECT_FALSE(lock.try_write());
                    return Own<int>(new int(value + 1));
                  })
                  .await();
  EXPECT_EQ(*result, 7);
  shared = none;
  EXPECT_TRUE(lock.try_write());
  EXPECT_THROW(lock
                 .with_write([](int &value) -> int {
                   value = 9;
                   throw std::runtime_error("test");
                 })
                 .await(),
               std::runtime_error);
  EXPECT_EQ(*lock.try_write().unwrap(), 9);
}

TEST(AsyncRwLockTest, CancelledCallbackNeverRunsAndKeepsTheQueueMoving) {
  EventLoop loop;
  WaitScope scope(loop);
  Lock      lock(0);
  auto      held   = lock.try_write();
  bool      called = false;
  auto      first =
    Executor::current().spawn([&] { return lock.with_write([&](int &) { called = true; }); });
  auto second =
    spawn_local([&] { return lock.with_write([](int &value) { return ++value; }); }).join();
  loop.run(RunMode::NoWait);
  held = none; // Grants first, which is cancelled before it runs.
  first.abort();
  EXPECT_THROW(first.join().await(), TaskCancelled);
  EXPECT_EQ(second.await(), 1);
  EXPECT_FALSE(called);
  EXPECT_TRUE(lock.try_write());
}

// The last copy of a waker can release arbitrary state. Run a full contended
// acquisition from there: it would deadlock under the queue's thread lock.
struct ReentrantRelease {
  explicit ReentrantRelease(const Lock &lock) : lock(lock) {}

  PromiseWaker waker() {
    auto result = PromiseWaker::create_with_wake_cb([](void *) {}, nullptr);
    result.attach_wake_arg(
      this, [](void *) {}, [](void *arg) { static_cast<ReentrantRelease *>(arg)->run(); });
    return result;
  }

  void run() {
    ++drops;
    PromiseContext cx;
    auto           node = xpp::_::_extract_node(lock.write());
    EXPECT_FALSE(node->poll(cx));
  }

  Lock lock;
  int  drops = 0;
};

TEST(AsyncRwLockTest, WakersAreDroppedOutsideTheThreadLock) {
  EventLoop        loop;
  WaitScope        scope(loop);
  Lock             lock(0);
  ReentrantRelease state(lock);
  auto             held = lock.try_write();
  auto             node = xpp::_::_extract_node(lock.write());
  EXPECT_FALSE(node->poll(PromiseContext(state.waker())));
  EXPECT_EQ(state.drops, 0);
  EXPECT_FALSE(node->poll(PromiseContext(state.waker()))); // Replaces the first waker.
  EXPECT_EQ(state.drops, 1);
  node.reset(); // Cancels with the second.
  EXPECT_EQ(state.drops, 2);
  held = none;
  EXPECT_TRUE(lock.try_write());
}

TEST(AsyncRwLockTest, ContendedCancellationKeepsOwnershipExclusive) {
  struct Pair {
    int x = 0;
    int y = 0;
  };
  using Shared = sync::RwLock<Pair>;
  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Shared                      lock;
  std::atomic<int>            writes{0};
  Vec<task::JoinHandle<void>> jobs;
  for (int i = 0; i < 2048; ++i) {
    jobs.push(runtime.spawn([lock, i, &writes]() -> Promise<void> {
      auto write = lock.with_write([&writes](Pair &value) {
        ++value.x;
        writes.fetch_add(1, std::memory_order_relaxed);
        ++value.y;
      });
      auto read  = lock.with_read([](const Pair &value) { EXPECT_EQ(value.x, value.y); });
      if (i % 4 == 0) return race(std::move(write), std::move(read));
      if (i % 4 == 1) return timeout(0, std::move(write)).then([](Option<Void>) {});
      return i % 4 == 2 ? std::move(write) : std::move(read);
    }));
  }
  for (auto &job : jobs)
    job.join().await();
  auto result = lock.try_write();
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap()->x, writes.load());
  EXPECT_EQ(result.unwrap()->y, writes.load());
}

} // namespace
} // namespace xpp
