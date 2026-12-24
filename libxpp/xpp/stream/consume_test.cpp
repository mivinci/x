/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/stream.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/spawn.h>

#include <x/base/event.h>

namespace xpp {
namespace {

using sync::mpsc::ReserveError;

Stream<int> numbers(int count) {
  auto channel = sync::mpsc::channel<int>(count);
  for (int i = 0; i < count; ++i)
    EXPECT_TRUE(channel.first.try_send(i));
  channel.first.close();
  return stream::from_receiver(std::move(channel.second));
}

void expect_reserve_error(sync::mpsc::Sender<int> &sender, ReserveError expected) {
  auto result = sender.try_reserve();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), expected);
}

TEST(StreamConsumeTest, ForEachWaitsBeforePullingAndLetsTheVisitorRecover) {
  using Item = Result<int, int>;
  EventLoop loop;
  WaitScope scope(loop);
  int       pulled = 0, completed = 0;
  auto      input = numbers(3).map([&](int i) {
    EXPECT_EQ(completed, i);
    ++pulled;
    return i == 1 ? Item(err, 42) : Item(ok, i);
  });
  auto      batch = std::move(input).for_each([&](const Item &item) {
    return after(0).then([&] {
      EXPECT_EQ(item.is_err(), completed == 1);
      if (item.is_err()) {
        EXPECT_EQ(item.unwrap_err(), 42);
      } else {
        EXPECT_EQ(*item, completed);
      }
      ++completed;
      return Result<void, int>(ok);
    });
  });
  EXPECT_EQ(pulled, 0);
  EXPECT_TRUE(batch.await().is_ok());
  EXPECT_EQ(completed, 3);
}

TEST(StreamConsumeTest, FullWindowStopsPullsAndEofWaitsForTheSlowFirstVisitor) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<int>(1);
  ASSERT_TRUE(channel.first.try_send(1));
  auto input  = stream::from_receiver(std::move(channel.second));
  auto first  = async<void>();
  auto second = async<void>();
  int  calls  = 0;
  bool done   = false;
  auto visit  = [&](int item) {
    ++calls;
    EXPECT_EQ(item, calls);
    if (item < 3) EXPECT_TRUE(channel.first.try_send(item + 1));
    if (item == 1) return std::move(first.first);
    if (item == 2) return std::move(second.first);
    return resolve();
  };
  EXPECT_THROW(std::move(input).for_each_concurrent(0, visit), std::invalid_argument);
  auto batch = std::move(input).for_each_concurrent(2, visit).then([&] { done = true; });
  EXPECT_EQ(calls, 0);

  // Unrelated wakes must leave item 3 in the one-slot channel.
  int  wakes   = 0;
  auto noise   = repeat_while([&] {
    return after(0).then([&] {
      EXPECT_EQ(calls, 2);
      expect_reserve_error(channel.first, ReserveError::Full);
      return ++wakes < 8;
    });
  });
  auto release = noise
                   .then([&] {
                     channel.first.close();
                     second.second.resolve();
                     return after(0);
                   })
                   .then([&] {
                     EXPECT_EQ(calls, 3);
                     EXPECT_FALSE(done);
                     first.second.resolve();
                   });
  ASSERT_TRUE(timeout(1500, all(std::move(batch), std::move(release))).await());
  EXPECT_TRUE(done);
  EXPECT_EQ(calls, 3);
}

TEST(StreamConsumeTest, CancellationDropsPendingReceiveAndActiveVisitor) {
  // Both the item and the callable must outlive the child borrowing them.
  struct Borrowed {
    PromiseResolver<void> &child;
    int                   &drops;
    ~Borrowed() {
      EXPECT_FALSE(child.is_pending());
      ++drops;
    }
  };
  struct Visitor {
    Own<Borrowed>  state;
    Promise<void> &child;

    Promise<void> operator()(const Own<Borrowed> &item) {
      EXPECT_TRUE(item);
      EXPECT_TRUE(state);
      return std::move(child);
    }
  };

  auto channel = sync::mpsc::channel<int>(2);
  ASSERT_TRUE(channel.first.try_send(1));
  ASSERT_TRUE(channel.first.try_send(2));
  auto pending = async<void>();
  int  drops = 0, seen = 0;
  auto borrowed = [&] { return Own<Borrowed>(new Borrowed{pending.second, drops}); };
  auto input    = stream::from_receiver(std::move(channel.second)).filter([&](int item) {
    ++seen;
    return item == 1;
  });
  auto batch    = std::move(input)
                 .map([&](int) { return borrowed(); })
                 .for_each_concurrent(2, Visitor{borrowed(), pending.first});
  EXPECT_FALSE(timeout(0, std::move(batch)).await());
  EXPECT_EQ(seen, 2); // The second pull filtered item 2 and is waiting for more.
  EXPECT_FALSE(pending.first);
  EXPECT_FALSE(pending.second.is_pending());
  EXPECT_EQ(drops, 2);
  expect_reserve_error(channel.first, ReserveError::Closed);
}

TEST(StreamConsumeTest, VisitorErrorWhileReceivingReleasesSiblingsAndSourceBeforeContinuation) {
  using Outcome = Result<void, Own<int>>;
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<int>(2);
  ASSERT_TRUE(channel.first.try_send(1));
  ASSERT_TRUE(channel.first.try_send(2));
  auto hold  = async<Outcome>();
  auto fail  = async<Outcome>();
  auto batch = stream::from_receiver(std::move(channel.second)).for_each_concurrent(3, [&](int i) {
    return i == 1 ? std::move(hold.first) : std::move(fail.first);
  });
  auto check = batch.then([&](Outcome result) {
    ASSERT_TRUE(result.is_err());
    EXPECT_EQ(*result.unwrap_err(), 86);
    EXPECT_FALSE(hold.second.is_pending());
    expect_reserve_error(channel.first, ReserveError::Closed);
  });
  // The channel stays open and silent. Only the failing child can wake the consumer.
  auto trigger = lazy([&] {
    EXPECT_FALSE(hold.first);
    EXPECT_FALSE(fail.first);
    EXPECT_TRUE(hold.second.is_pending());
    fail.second.resolve(Outcome(err, Own<int>(new int(86))));
  });
  ASSERT_TRUE(timeout(1500, all(std::move(check), std::move(trigger))).await());
}

TEST(StreamConsumeTest, UpstreamExceptionDuringReceiveDropsTheActiveVisitor) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::mpsc::channel<int>(1);
  ASSERT_TRUE(channel.first.try_send(1));
  auto pending = async<void>();
  auto input   = stream::from_receiver(std::move(channel.second)).map([](int item) {
    if (item == 2) throw std::domain_error("invalid item");
    return item;
  });
  auto batch =
    std::move(input).for_each_concurrent(2, [&](int) { return std::move(pending.first); });
  auto send = lazy([&] {
    EXPECT_FALSE(pending.first);
    EXPECT_TRUE(channel.first.try_send(2));
  });
  EXPECT_THROW(timeout(1500, all(std::move(batch), std::move(send))).await(), std::domain_error);
  EXPECT_FALSE(pending.second.is_pending());
  expect_reserve_error(channel.first, ReserveError::Closed);
}

TEST(StreamConsumeTest, ImmediateErrorStopsBeforeAnotherPull) {
  using Outcome = Result<void, int>;
  int  pulled   = 0;
  auto input    = numbers(4).map([&](int item) {
    ++pulled;
    return item;
  });
  auto result =
    std::move(input)
      .for_each_concurrent(
        8, [](int item) { return resolve(item == 1 ? Outcome(err, item) : Outcome(ok)); })
      .await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), 1);
  EXPECT_EQ(pulled, 2);
}

TEST(StreamConsumeTest, OverAlignedMoveOnlyBorrowsSurviveGrowthAndSwapRemoval) {
  struct alignas(128) Item {
    explicit Item(int i) : value(new int(i)) {}
    Own<int> value;
  };
  struct Counts {
    int peak      = 0;
    int completed = 0;
    int dropped   = 0;
  } counts;
  struct alignas(128) Visitor {
    explicit Visitor(Counts &counts) : counts(counts), active(new int(0)) {}
    Visitor(Visitor &&) = default;
    ~Visitor() {
      if (!active) return;
      EXPECT_EQ(*active, 0);
      ++counts.dropped;
    }

    Promise<void> operator()(const Item &item) & {
      EXPECT_EQ(reinterpret_cast<std::uintptr_t>(this) % alignof(Visitor), 0u);
      EXPECT_EQ(reinterpret_cast<std::uintptr_t>(&item) % alignof(Item), 0u);
      const int expected = *item.value;
      ++*active;
      if (*active > counts.peak) counts.peak = *active;
      return after(0).then([this, &item, expected] {
        ASSERT_TRUE(item.value);
        EXPECT_EQ(*item.value, expected);
        --*active;
        ++counts.completed;
      });
    }

    Counts  &counts;
    Own<int> active;
  };

  EventLoop loop;
  WaitScope scope(loop);
  auto      input = numbers(300).map([](int i) { return Item(i); });
  auto      batch = std::move(input).for_each_concurrent(17, Visitor(counts));
  batch
    .then([&] {
      EXPECT_EQ(counts.peak, 17);
      EXPECT_EQ(counts.completed, 300);
      EXPECT_EQ(counts.dropped, 1);
    })
    .await();
}

TEST(StreamConsumeTest, RetriesOnOwnerAfterLocalReceiveReachesEof) {
  EventLoop owner, local;
  WaitScope home(owner);
  auto      foreign = after(0);
  auto      channel = sync::mpsc::channel<int>(1);
  ASSERT_TRUE(channel.first.try_send(1));
  int  calls = 0;
  auto batch = stream::from_receiver(std::move(channel.second)).for_each_concurrent(2, [&](int) {
    ++calls;
    return std::move(foreign);
  });
  {
    WaitScope other(local);
    bool      closed = false;
    auto      close  = spawn_local([&] {
                   channel.first.close();
                   closed = true;
                 }).join();
    EXPECT_THROW(batch.await(), BlockingAwaitError);
    EXPECT_TRUE(closed);
    close.await();
  }
  ASSERT_TRUE(batch);
  batch.await();
  EXPECT_EQ(calls, 1);
}

TEST(StreamConsumeTest, SpawnedReadyVisitorsLetTheWorkerCompletionQueueDrain) {
  EventLoop loop;
  WaitScope scope(loop);
  int       outstanding = 0, peak = 0, calls = 0;
  auto      batch = numbers(512).for_each_concurrent(8, [&](int) {
    // A worker can publish its result before the owner releases its captures.
    // Model that order as in ForEachConcurrentTest, independent of worker timing.
    auto release = [](void *arg) { --*static_cast<int *>(arg); };
    EXPECT_EQ(xEventLoopPost(loop.handle(), release, &outstanding), xErrno_Ok);
    ++calls;
    ++outstanding;
    if (outstanding > peak) peak = outstanding;
    return resolve();
  });
  spawn_local([&] { return std::move(batch); }).join().await();
  loop.run();
  EXPECT_EQ(calls, 512);
  EXPECT_LE(peak, 64); // At most one stream turn of deferred releases.
  EXPECT_EQ(outstanding, 0);
}

#if XPP_HAS_COROUTINES
TEST(StreamConsumeTest, CoroutineBorrowsItemAndVisitorAcrossSuspension) {
  EventLoop loop;
  WaitScope scope(loop);
  int       sum   = 0;
  auto      batch = numbers(3).for_each_concurrent(
    2, [extra = Own<int>(new int(7)), &sum](const int &item) -> Promise<Result<void, int>> {
      co_await after(0);
      sum += item + *extra;
      co_return ok;
    });
  EXPECT_TRUE(batch.await().is_ok());
  EXPECT_EQ(sum, 24);
}
#endif

} // namespace
} // namespace xpp
