/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * watch_test.cpp — Tests for xpp::sync::watch.
 */
#include <thread>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/sync/watch.h>
#include <xpp/task/spawn.h>

using xpp::sync::watch::channel;
using xpp::sync::watch::RecvError;
using xpp::sync::watch::SendError;

// ── W-2: send returns old value ─────────────────────────────────────

TEST(WatchTest, SendReturnsOld) {
  auto [tx, rx] = channel(10);
  auto old      = tx.send(20);
  EXPECT_TRUE(old.is_ok());
  EXPECT_EQ(old.unwrap(), 10);
  (void)rx;
}

// ── W-8: send fails with no receivers ───────────────────────────────

TEST(WatchTest, SendFailsNoReceivers) {
  auto [tx, rx] = channel(0);
  { auto d = std::move(rx); }
  auto r = tx.send(1);
  EXPECT_TRUE(r.is_err());
  EXPECT_EQ(r.unwrap_err().kind, SendError<int>::NoReceiver);
}

// ── W-9: multi-producer ─────────────────────────────────────────────

TEST(WatchTest, MultiProducer) {
  auto [tx, rx] = channel(0);
  auto tx2      = tx;
  EXPECT_EQ(tx.send(10).unwrap(), 0);
  EXPECT_EQ(tx2.send(20).unwrap(), 10);
  (void)rx;
}

// ── W-4: borrow peek ────────────────────────────────────────────────

TEST(WatchTest, BorrowRead) {
  auto [tx, rx] = channel(42);
  auto r        = tx.borrow();
  EXPECT_EQ(*r, 42);
}

// ── W-3: changed() ready immediately ─────────────────────────────────

xpp::Promise<void> do_changed_ready() {
  auto [tx, rx] = channel(1);
  tx.send(2);
  co_await rx.changed();
  co_return;
}

TEST(WatchTest, ChangedReady) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_changed_ready().await();
}

// ── W-1: initial seen, changed() waits ───────────────────────────────

xpp::Promise<void> do_initial_seen() {
  auto [tx, rx] = channel(42);
  auto p        = rx.changed(); // suspends — 42 already seen
  tx.send(99);
  co_await std::move(p); // resumes after send
  co_return;
}

TEST(WatchTest, InitialSeen) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_initial_seen().await();
}

// ── W-5: borrow_and_update marks seen ───────────────────────────────

TEST(WatchTest, BorrowAndUpdate) {
  auto [tx, rx] = channel(0);
  tx.send(1);
  {
    auto r = rx.borrow_and_update();
    EXPECT_EQ(*r, 1);
  }
  EXPECT_FALSE(rx.has_changed().unwrap()); // seen → nothing new
}

// ── W-6: has_changed ────────────────────────────────────────────────

TEST(WatchTest, HasChanged) {
  auto [tx, rx] = channel(0);
  EXPECT_FALSE(rx.has_changed().unwrap());
  tx.send(1);
  EXPECT_TRUE(rx.has_changed().unwrap());
}

// ── W-7: subscribe ──────────────────────────────────────────────────

xpp::Promise<void> do_subscribe() {
  auto [tx, rx1] = channel(0);
  tx.send(1);
  auto rx2 = tx.subscribe();
  auto p   = rx2.changed();
  tx.send(2);
  co_await std::move(p);
  co_return;
}

TEST(WatchTest, Subscribe) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_subscribe().await();
}

// ── Multi-threaded tests ──────────────────────────────────────────

TEST(WatchMtTest, WorkerSendLoopChanged) {
  auto [tx, rx] = channel(0);

  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto pending = xpp::spawn_local([&] { return rx.changed(); }).join();
  loop.run(xpp::RunMode::NoWait);
  std::thread worker([&tx] {
    tx.send(1);
    tx.send(2);
    tx.send(3);
  });
  worker.join();
  // Watch coalesces updates made before the receiver polls again.
  EXPECT_TRUE(pending.await().is_ok());
  EXPECT_EQ(*rx.borrow(), 3);
  EXPECT_FALSE(rx.has_changed().unwrap());
}

TEST(WatchTest, BorrowSurvivesDroppingBothHandles) {
  auto borrow = [] {
    auto [tx, rx] = channel(42);
    return rx.borrow_and_update();
  }();
  EXPECT_EQ(*borrow, 42);
}

TEST(WatchTest, DropWakesRegisteredChangeAndClose) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto [tx, rx] = channel(1);
  auto changed  = xpp::spawn_local([&] { return rx.changed(); }).join();
  auto closed   = xpp::spawn_local([&] { return tx.closed(); }).join();
  loop.run(xpp::RunMode::NoWait);
  { auto dropped = std::move(rx); }
  EXPECT_TRUE(changed.await().is_err());
  closed.await();
  EXPECT_TRUE(tx.is_closed());
  auto receiver = tx.subscribe();
  EXPECT_FALSE(tx.is_closed());
  EXPECT_TRUE(tx.send(2).is_ok());
  EXPECT_TRUE(receiver.changed().await().is_ok());
}

TEST(WatchTest, ManyUnobservedUpdatesDoNotCreateStaleWakeups) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto [tx, rx] = channel(0);
  for (int i = 1; i <= 10000; ++i)
    tx.send(i);
  EXPECT_TRUE(rx.changed().await().is_ok());
  auto pending = xpp::spawn_local([&] { return rx.changed(); }).join();
  loop.run(xpp::RunMode::NoWait);
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
  tx.send(10001);
  EXPECT_TRUE(pending.await().is_ok());
}

TEST(WatchTest, PendingChangedFollowsMovedReceiver) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto [tx, rx] = channel(1);
  auto pending  = rx.changed();
  auto moved    = std::move(rx);
  tx.send(2);
  EXPECT_TRUE(pending.await().is_ok());
  EXPECT_FALSE(moved.has_changed().unwrap());
}

TEST(WatchTest, PendingChangedEndsWhenReceiverDropped) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto [tx, rx] = channel(1);
  xpp::Promise<xpp::Result<void, RecvError>> pending;
  {
    auto dropped = tx.subscribe();
    pending      = dropped.changed();
  }
  tx.send(2);
  EXPECT_TRUE(pending.await().is_err());
}
