/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/box.h>
#include <xpp/pair.h>
#include <xpp/stream.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/spawn.h>

namespace xpp {
namespace {

Stream<int> sequence(int first, int count) {
  auto channel = sync::mpsc::channel<int>(count ? count : 1);
  for (int i = 0; i < count; ++i)
    EXPECT_TRUE(channel.first.try_send(first + i));
  channel.first.close();
  return stream::from_receiver(std::move(channel.second));
}

TEST(StreamCombineTest, MergeAlternatesAndDrainsTheLongerSide) {
  auto merged = stream::merge(sequence(1, 5), sequence(11, 3));
  for (int expected : {1, 11, 2, 12, 3, 13, 4, 5}) {
    auto item = merged.next().await();
    ASSERT_TRUE(item);
    EXPECT_EQ(item.unwrap(), expected);
  }
  EXPECT_FALSE(merged.next().await());
  EXPECT_FALSE(merged.next().await());
}

TEST(StreamCombineTest, AlreadyExhaustedInputsAreSafeToCombine) {
  auto empty = sequence(0, 0);
  ASSERT_FALSE(empty.next().await());
  auto merged = stream::merge(std::move(empty), sequence(7, 1));
  EXPECT_EQ(merged.next().await().unwrap(), 7);
  ASSERT_FALSE(merged.next().await());

  auto left = stream::zip(std::move(merged), sequence(1, 1));
  ASSERT_FALSE(left.next().await());

  int  pulled = 0;
  auto other  = sequence(1, 1).map([&](int i) {
    ++pulled;
    return i;
  });
  auto right  = stream::zip(std::move(other), std::move(left));
  EXPECT_FALSE(right.next().await());
  EXPECT_EQ(pulled, 0);
}

TEST(StreamCombineTest, MergeDetachesTheLosingWaitAndAcceptsNewMessages) {
  auto channel = sync::mpsc::channel<int>(1);
  auto merged  = stream::merge(stream::from_receiver(std::move(channel.second)), sequence(8, 2));
  EXPECT_EQ(merged.next().await().unwrap(), 8);
  ASSERT_TRUE(channel.first.try_send(123));
  EXPECT_EQ(merged.next().await().unwrap(), 123);
  EXPECT_EQ(merged.next().await().unwrap(), 9);
  EXPECT_FALSE(timeout(0, merged.next()).await());
  ASSERT_TRUE(channel.first.try_send(456));
  EXPECT_EQ(merged.next().await().unwrap(), 456);
  channel.first.close();
  EXPECT_FALSE(merged.next().await());
}

TEST(StreamCombineTest, AReadyBranchCannotReplenishItsFilteredSibling) {
  EventLoop loop;
  WaitScope scope(loop);
  int       rejected  = 0;
  int       delivered = 0;
  auto      filtered  = sequence(1, 8192).filter([&](int) {
    ++rejected;
    return false;
  });
  auto      merged    = stream::merge(std::move(filtered), sequence(1, 512));
  auto      snapshot  = spawn_local([&] { return xpp::make_pair(rejected, delivered); }).join();
  std::move(merged)
    .for_each([&](int value) {
      ++delivered;
      EXPECT_EQ(value, delivered);
      return resolve();
    })
    .await();
  EXPECT_EQ(snapshot.await(), xpp::make_pair(64, 64));
  EXPECT_EQ(rejected, 8192);
  EXPECT_EQ(delivered, 512);
}

TEST(StreamCombineTest, ZipRetainsOnlyOneUnpairedItemAcrossTimeouts) {
  auto left   = sync::mpsc::channel<int>(1);
  auto right  = sync::mpsc::channel<int>(1);
  auto zipped = stream::zip(
    stream::from_receiver(std::move(left.second)).map([](int i) { return Arc<int>::make(i); }),
    stream::from_receiver(std::move(right.second)).map([](int i) {
      return Box<int>::from_raw(new int(i));
    }));
  ASSERT_TRUE(left.first.try_send(10));
  EXPECT_FALSE(timeout(0, zipped.next()).await());
  ASSERT_TRUE(left.first.try_send(20));
  EXPECT_FALSE(timeout(0, zipped.next()).await());
  EXPECT_FALSE(left.first.try_send(30));
  for (int i = 1; i <= 2; ++i) {
    ASSERT_TRUE(right.first.try_send(90 - i));
    auto pair = zipped.next().await();
    ASSERT_TRUE(pair);
    EXPECT_EQ(*pair.unwrap().first, i * 10);
    EXPECT_EQ(*pair.unwrap().second, 90 - i);
  }
  ASSERT_TRUE(right.first.try_send(33));
  EXPECT_FALSE(timeout(0, zipped.next()).await());
  ASSERT_TRUE(right.first.try_send(44));
  EXPECT_FALSE(timeout(0, zipped.next()).await());
  EXPECT_FALSE(right.first.try_send(55));
  left.first.close();
  EXPECT_FALSE(zipped.next().await());
  EXPECT_FALSE(zipped.next().await());
  auto reservation = right.first.try_reserve();
  ASSERT_TRUE(reservation.is_err());
  EXPECT_EQ(reservation.unwrap_err(), sync::mpsc::ReserveError::Closed);
}

struct OnOwner final : _::StreamSource<int> {
  _::StreamStep<int> poll_next(const PromiseContext &cx, _::StreamBudget &) override {
    if (!cx.require_loop(owner)) return none;
    if (sent) return Option<int>(none);
    sent = true;
    return Option<int>(17);
  }
  void       detach() noexcept override {}
  xEventLoop owner = xEventLoopCurrent();
  bool       sent  = false;
};

TEST(StreamCombineTest, OnlyPendingBranchesConstrainBlockingWaits) {
  EventLoop            home, other;
  WaitScope            scope(home);
  auto                 merged = stream::merge(_::make_stream<int, OnOwner>(), sequence(6, 1));
  auto                 zipped = stream::zip(sequence(12, 1), _::make_stream<int, OnOwner>());
  auto                 ended  = stream::zip(_::make_stream<int, OnOwner>(), sequence(0, 0));
  auto                 pair   = zipped.next();
  Promise<Option<int>> next;
  {
    WaitScope foreign(other);
    EXPECT_EQ(merged.next().await().unwrap(), 6);
    EXPECT_FALSE(ended.next().await());
    next = merged.next();
    EXPECT_THROW(next.await(), BlockingAwaitError);
    EXPECT_THROW(pair.await(), BlockingAwaitError);
  }
  EXPECT_EQ(next.await().unwrap(), 17);
  EXPECT_EQ(pair.await().unwrap(), xpp::make_pair(12, 17));
  EXPECT_FALSE(zipped.next().await());
  EXPECT_FALSE(merged.next().await());
}

TEST(StreamCombineTest, ValidatesBothInputsBeforeMovingEither) {
  auto a      = sequence(1, 2);
  auto b      = sequence(5, 2);
  auto active = b.next();
  EXPECT_THROW(stream::merge(std::move(a), std::move(b)), std::logic_error);
  EXPECT_THROW(stream::zip(std::move(a), std::move(b)), std::logic_error);
  EXPECT_THROW(stream::merge(std::move(a), std::move(a)), std::logic_error);
  EXPECT_THROW(stream::zip(std::move(a), std::move(a)), std::logic_error);
  EXPECT_EQ(a.next().await().unwrap(), 1);
  EXPECT_EQ(active.await().unwrap(), 5);
  EXPECT_EQ(b.next().await().unwrap(), 6);
}

} // namespace
} // namespace xpp
