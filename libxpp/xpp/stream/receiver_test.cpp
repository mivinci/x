/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/context.h>
#include <xpp/stream.h>
#include <xpp/sync/broadcast.h>
#include <xpp/sync/mpsc.h>
#include <xpp/task/spawn.h>

namespace xpp {
namespace {

int unwrap_value(int value) {
  return value;
}

int unwrap_value(Result<int, sync::broadcast::RecvError> value) {
  return value.unwrap();
}

template <class Channel> void expect_waiter_lifecycle(EventLoop &loop, Channel channel) {
  auto           input      = stream::from_receiver(std::move(channel.second));
  int            old_wakes  = 0;
  int            new_wakes  = 0;
  auto           count_wake = [](void *arg) { ++*static_cast<int *>(arg); };
  PromiseContext old_context(PromiseWaker::create_with_wake_cb(count_wake, &old_wakes));
  PromiseContext new_context(PromiseWaker::create_with_wake_cb(count_wake, &new_wakes));

  {
    auto pending = _::_extract_node(input.next());
    ASSERT_FALSE(pending->poll(old_context));
  }
  ASSERT_TRUE(channel.first.try_send(20));
  loop.run(RunMode::NoWait);
  EXPECT_EQ(old_wakes, 0);
  EXPECT_EQ(unwrap_value(input.next().await().unwrap()), 20);

  {
    auto pending = _::_extract_node(input.next());
    ASSERT_FALSE(pending->poll(old_context));
    ASSERT_TRUE(channel.first.try_send(21));
  }
  EXPECT_EQ(unwrap_value(input.next().await().unwrap()), 21);

  auto waiting = _::_extract_node(input.next());
  ASSERT_FALSE(waiting->poll(new_context));
  loop.run(RunMode::NoWait);
  EXPECT_EQ(old_wakes, 1);
  EXPECT_EQ(new_wakes, 0);
  EXPECT_FALSE(waiting->poll(new_context));
  ASSERT_TRUE(channel.first.try_send(22));
  loop.run(RunMode::NoWait);
  EXPECT_EQ(old_wakes, 1);
  EXPECT_EQ(new_wakes, 1);
  EXPECT_EQ(unwrap_value(waiting->poll(new_context).unwrap().unwrap()), 22);

  channel.first.close();
  EXPECT_FALSE(input.next().await().is_some());
  loop.run(RunMode::NoWait);
  EXPECT_EQ(old_wakes, 1);
  EXPECT_EQ(new_wakes, 1);
}

TEST(StreamReceiverTest, BoundedReceiverStartsOnFirstPollAndDrainsToEof) {
  auto channel = sync::mpsc::channel<int>(2);
  ASSERT_TRUE(channel.first.try_send(1));
  ASSERT_TRUE(channel.first.try_send(2));

  auto input   = stream::from_receiver(std::move(channel.second));
  auto request = input.next();
  auto extra   = channel.first.try_send(3);
  ASSERT_TRUE(extra.is_err());
  EXPECT_EQ(extra.unwrap_err().kind, sync::mpsc::TrySendError<int>::Full);

  EXPECT_EQ(request.await().unwrap(), 1);
  ASSERT_TRUE(channel.first.try_send(3));
  channel.first.close();
  EXPECT_EQ(input.next().await().unwrap(), 2);
  EXPECT_EQ(input.next().await().unwrap(), 3);
  EXPECT_FALSE(input.next().await());
  EXPECT_FALSE(input.next().await());
}

TEST(StreamReceiverTest, UnboundedReceiverDrainsToEof) {
  auto channel = sync::mpsc::channel<int>();
  ASSERT_TRUE(channel.first.try_send(10));
  ASSERT_TRUE(channel.first.try_send(20));
  channel.first.close();

  auto input = stream::from_receiver(std::move(channel.second));
  EXPECT_EQ(input.next().await().unwrap(), 10);
  EXPECT_EQ(input.next().await().unwrap(), 20);
  EXPECT_FALSE(input.next().await());
  EXPECT_FALSE(input.next().await());
}

TEST(StreamReceiverTest, MoveOnlyValuesPassThroughBothMpscChannels) {
  {
    auto channel = sync::mpsc::channel<Own<int>>(1);
    ASSERT_TRUE(channel.first.try_send(Own<int>(new int(12))));
    channel.first.close();
    auto input = stream::from_receiver(std::move(channel.second));
    auto item  = input.next().await();
    ASSERT_TRUE(item);
    EXPECT_EQ(*item.unwrap(), 12);
    EXPECT_FALSE(input.next().await());
    EXPECT_FALSE(input.next().await());
  }
  {
    auto channel = sync::mpsc::channel<Own<int>>();
    ASSERT_TRUE(channel.first.try_send(Own<int>(new int(13))));
    channel.first.close();
    auto input = stream::from_receiver(std::move(channel.second));
    auto item  = input.next().await();
    ASSERT_TRUE(item);
    EXPECT_EQ(*item.unwrap(), 13);
    EXPECT_FALSE(input.next().await());
    EXPECT_FALSE(input.next().await());
  }
}

TEST(StreamReceiverTest, NestedOptionItemsDoNotLookLikeEof) {
  auto channel = sync::mpsc::channel<Option<int>>(2);
  ASSERT_TRUE(channel.first.try_send(Option<int>(none)));
  ASSERT_TRUE(channel.first.try_send(Option<int>(5)));
  channel.first.close();

  auto input = stream::from_receiver(std::move(channel.second));
  auto none  = input.next().await();
  ASSERT_TRUE(none);
  EXPECT_TRUE(none.unwrap().is_none());
  auto value = input.next().await();
  ASSERT_TRUE(value);
  EXPECT_EQ(value.unwrap().unwrap(), 5);
  EXPECT_FALSE(input.next().await());
  EXPECT_FALSE(input.next().await());
}

TEST(StreamReceiverTest, BroadcastLaggedRecoversAndClosedBecomesEof) {
  auto channel = sync::broadcast::channel<int>(2);
  auto input   = stream::from_receiver(std::move(channel.second));
  EXPECT_FALSE(timeout(0, input.next()).await());
  ASSERT_TRUE(channel.first.try_send(1));
  ASSERT_TRUE(channel.first.try_send(2));
  ASSERT_TRUE(channel.first.try_send(3));
  channel.first.close();

  auto lagged = input.next().await();
  ASSERT_TRUE(lagged);
  ASSERT_TRUE(lagged.unwrap().is_err());
  EXPECT_EQ(lagged.unwrap().unwrap_err(), sync::broadcast::RecvError::Lagged);
  EXPECT_EQ(input.next().await().unwrap().unwrap(), 2);
  EXPECT_EQ(input.next().await().unwrap().unwrap(), 3);
  EXPECT_FALSE(input.next().await());
  EXPECT_FALSE(input.next().await());
}

TEST(StreamReceiverTest, BroadcastNextResultSurfacesLaggedAndRecovers) {
  auto channel = sync::broadcast::channel<int>(2);
  auto input   = stream::from_receiver(std::move(channel.second));
  ASSERT_TRUE(channel.first.try_send(6));
  ASSERT_TRUE(channel.first.try_send(7));
  ASSERT_TRUE(channel.first.try_send(8));
  channel.first.close();

  auto miss = input.next_result().await();
  ASSERT_TRUE(miss.is_err());
  EXPECT_EQ(miss.unwrap_err(), sync::broadcast::RecvError::Lagged);
  auto first = input.next_result().await();
  ASSERT_TRUE(first.is_ok());
  EXPECT_EQ(first.unwrap().unwrap(), 7);
  auto second = input.next_result().await();
  ASSERT_TRUE(second.is_ok());
  EXPECT_EQ(second.unwrap().unwrap(), 8);
  auto end = input.next_result().await();
  ASSERT_TRUE(end.is_ok());
  EXPECT_FALSE(end.unwrap());
  EXPECT_FALSE(input.next().await());
}

TEST(StreamReceiverTest, SenderDropClosesBroadcastAfterQueuedValue) {
  auto channel = sync::broadcast::channel<int>(1);
  auto input   = stream::from_receiver(std::move(channel.second));
  EXPECT_FALSE(timeout(0, input.next()).await());
  {
    auto sender = std::move(channel.first);
    ASSERT_TRUE(sender.try_send(9).is_ok());
  }
  EXPECT_EQ(input.next().await().unwrap().unwrap(), 9);
  EXPECT_FALSE(input.next().await());
}

TEST(StreamReceiverTest, ZeroTimeoutCancellationPreservesQueuedMessage) {
  auto channel = sync::mpsc::channel<int>(1);
  auto input   = stream::from_receiver(std::move(channel.second));
  EXPECT_FALSE(timeout(0, input.next()).await());
  ASSERT_TRUE(channel.first.try_send(44));
  EXPECT_EQ(input.next().await().unwrap(), 44);
  channel.first.close();
  EXPECT_FALSE(input.next().await());
}

TEST(StreamReceiverTest, BoundedWaiterDetachesAndRereadsAfterQueuedWake) {
  EventLoop loop;
  WaitScope scope(loop);
  expect_waiter_lifecycle(loop, sync::mpsc::channel<int>(1));
}

TEST(StreamReceiverTest, UnboundedWaiterDetachesAndRereadsAfterQueuedWake) {
  EventLoop loop;
  WaitScope scope(loop);
  expect_waiter_lifecycle(loop, sync::mpsc::channel<int>());
}

TEST(StreamReceiverTest, BroadcastWaiterDetachesAndRereadsAfterQueuedWake) {
  EventLoop loop;
  WaitScope scope(loop);
  expect_waiter_lifecycle(loop, sync::broadcast::channel<int>(1));
}

TEST(StreamReceiverTest, CrossThreadBoundedSenderReachesEof) {
  EventLoop   loop;
  WaitScope   scope(loop);
  auto        channel = sync::mpsc::channel<int>(4);
  auto        input   = stream::from_receiver(std::move(channel.second));
  std::thread producer([&channel] {
    for (int i = 1; i <= 1024; ++i)
      channel.first.send(i).await();
    channel.first.close();
  });

  int expected = 0;
  std::move(input)
    .for_each([&](int value) {
      EXPECT_EQ(value, ++expected);
      return resolve();
    })
    .await();
  producer.join();
  EXPECT_EQ(expected, 1024);
}

TEST(StreamReceiverTest, CrossThreadUnboundedSenderReachesEof) {
  EventLoop   loop;
  WaitScope   scope(loop);
  auto        channel = sync::mpsc::channel<int>();
  auto        input   = stream::from_receiver(std::move(channel.second));
  std::thread producer([&channel] {
    for (int i = 1; i <= 1024; ++i)
      channel.first.send(i);
    channel.first.close();
  });

  int expected = 0;
  std::move(input)
    .for_each([&expected](int value) {
      EXPECT_EQ(value, ++expected);
      return resolve();
    })
    .await();
  producer.join();
  EXPECT_EQ(expected, 1024);
}

TEST(StreamReceiverTest, CrossThreadBroadcastSendWakesPendingRead) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      channel = sync::broadcast::channel<int>(4);
  auto      input   = stream::from_receiver(std::move(channel.second));

  int            wakes      = 0;
  auto           count_wake = [](void *arg) { ++*static_cast<int *>(arg); };
  PromiseContext cx(PromiseWaker::create_with_wake_cb(count_wake, &wakes));
  auto           pending = _::_extract_node(input.next());
  ASSERT_FALSE(pending->poll(cx));

  bool        sent = false;
  std::thread producer([&] {
    sent = channel.first.try_send(77).is_ok();
    channel.first.close();
  });
  producer.join();
  loop.run(RunMode::NoWait);
  ASSERT_TRUE(sent);
  EXPECT_EQ(wakes, 1);

  auto item = pending->poll(cx);
  ASSERT_TRUE(item);
  const auto &result = item.unwrap().unwrap();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.unwrap(), 77);
  EXPECT_FALSE(input.next().await());
  EXPECT_FALSE(input.next().await());
}

} // namespace
} // namespace xpp
