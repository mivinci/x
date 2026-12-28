/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/promise.h>
#include <xpp/promise/error.h>
#include <xpp/task/budget.h>
#include <xpp/task/state.h>
#include <xpp/test/runtime.h>
#include <xpp/test/simulation.h>
#include <xpp/vec.h>

#include <x/base/event.h>
#include <x/base/time.h>

namespace xpp {
namespace {

TEST(SimulationDriver, OneActionPerStepRestoresTheOuterLoopAndDrainsBeforeAdvancing) {
  EventLoop        outer;
  WaitScope        binding(outer);
  unsigned         count = 0;
  test::Simulation sim(17);
  auto             first  = sim.node("first", 2);
  auto             second = sim.node("second");
  auto             action = [](void *state) {
    EXPECT_EQ(xEventLoopRunDepth(), 1u);
    EXPECT_EQ(xMonoNs(), 0u);
    ++*static_cast<unsigned *>(state);
  };
  first.spawn([&] {
    action(&count);
    EXPECT_EQ(xEventLoopPost(xEventLoopCurrent(), action, &count), xErrno_Ok);
    EXPECT_EQ(xEventLoopPost(xEventLoopCurrent(), action, &count), xErrno_Ok);
    EXPECT_TRUE(xTimerStart(action, &count, nullptr, 0, 0));
    EXPECT_TRUE(xTimerStart(action, &count, nullptr, 0, 0));
  });
  second.spawn([&] { action(&count); });
  for (unsigned n = 1; n <= 6; ++n) {
    ASSERT_TRUE(sim.step()) << sim.message();
    EXPECT_EQ(count, n);
    EXPECT_EQ(xEventLoopCurrent(), outer.handle());
    EXPECT_EQ(xEventLoopRunDepth(), 0u);
  }
  EXPECT_FALSE(sim.step());
  EXPECT_TRUE(sim.ok());
  EXPECT_EQ(sim.now_ns(), 0u);
  EXPECT_EQ(sim.steps(), count);
}

TEST(SimulationDriver, IntermediateDeadlinesWakeAPeerBeforeALaterTimer) {
  auto             signal   = async<int>();
  uint64_t         received = 0;
  test::Simulation sim(4);
  auto             node     = sim.node("one", 2);
  auto             peer     = node.executor(1);
  auto             consumer = peer.spawn([&] {
    return signal.first.then([&](int value) {
      EXPECT_TRUE(peer.is_current());
      received = xMonoNs();
      return value;
    });
  });
  auto             producer = node.spawn([&] {
    return after(3).then([&] {
      signal.second.resolve(9);
      return after(2);
    });
  });
  ASSERT_TRUE(sim.run_until_idle());
  sim.elapse(3);
  EXPECT_FALSE(consumer.is_finished());
  ASSERT_TRUE(sim.advance_ns(1999999));
  ASSERT_TRUE(consumer.is_finished());
  EXPECT_EQ(sim.run_until(consumer), 9);
  EXPECT_EQ(received, 3000000u);
  EXPECT_FALSE(producer.is_finished());
  ASSERT_TRUE(sim.advance_ns(1));
  EXPECT_TRUE(producer.is_finished());
  EXPECT_EQ(sim.now_ms(), 5u);
}

TEST(SimulationDriver, OverrunningAPollDrainsTheNewlyDuePeerAtTheCurrentTime) {
  test::Simulation sim(33);
  auto             node = sim.node("work");
  auto             slow = node.spawn([&] { return after(1).then([&] { sim.elapse(3); }); });
  auto             peer = node.spawn([] { return after(2); });
  ASSERT_TRUE(sim.advance(2)) << sim.message();
  EXPECT_EQ(sim.now_ms(), 4u);
  EXPECT_TRUE(slow.is_finished());
  EXPECT_TRUE(peer.is_finished());
  EXPECT_FALSE(sim.step());
}

TEST(SimulationDriver, SaturatedTimerAndEmptyWorldHaveDifferentHorizons) {
  test::Simulation sim;
  auto             node = sim.node("node");
  sim.elapse_ns(UINT64_MAX - 300);
  auto timer = node.spawn([] { return after(1); });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_FALSE(timer.is_finished());
  EXPECT_TRUE(sim.step());
  EXPECT_EQ(sim.now_ns(), UINT64_MAX);
  EXPECT_TRUE(sim.run_until_idle());
  EXPECT_TRUE(timer.is_finished());
  test::Simulation empty;
  EXPECT_FALSE(empty.step());
  EXPECT_EQ(empty.now_ns(), 0u);
  EXPECT_TRUE(empty.advance_ns(UINT64_MAX));
  EXPECT_EQ(empty.now_ns(), UINT64_MAX);
}

TEST(SimulationDriver, CrashClosesOldExecutorsAndCancelsEachOutstandingTaskOnce) {
  auto             signal = async<int>();
  test::Simulation sim(8);
  auto             a       = sim.node("a", 2);
  auto             old     = a.executor(1);
  auto             waiting = old.spawn([&] { return std::move(signal.first); });
  auto             shared  = a.spawn_shared([] { return after(200); });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_TRUE(signal.second.is_pending());
  bool entered = false;
  auto queued  = a.spawn([&] { entered = true; });
  ASSERT_EQ(a.crash(), xErrno_Ok);
  EXPECT_FALSE(entered);
  EXPECT_FALSE(signal.second.is_pending());
  EXPECT_TRUE(old.is_closed());
  ASSERT_TRUE(waiting.is_finished() && shared.is_finished() && queued.is_finished());
  EXPECT_EQ(waiting.join().into_result().await().unwrap_err(), AsyncError::Cancelled);
  EXPECT_EQ(shared.join().into_result().await().unwrap_err(), AsyncError::Cancelled);
  EXPECT_EQ(queued.join().into_result().await().unwrap_err(), AsyncError::Cancelled);
  ASSERT_EQ(a.restart(), xErrno_Ok);
  auto stale = old.spawn([&] { entered = true; });
  ASSERT_TRUE(stale.is_finished());
  EXPECT_EQ(stale.join().into_result().await().unwrap_err(), AsyncError::ExecutorClosed);
  EXPECT_FALSE(entered);
  auto next = a.executor(1).spawn([] { return after(1).then([] { return 7; }); });
  ASSERT_TRUE(sim.run_until([&] { return next.is_finished(); })) << sim.message();
  EXPECT_EQ(sim.run_until(next), 7);
  EXPECT_EQ(sim.now_ms(), 1u);
  EXPECT_FALSE(sim.step());
}

TEST(SimulationDriver, ControllerKeepsIndependentWorldsAndOrdinaryLoopsIsolated) {
  test::Runtime    local;
  test::Simulation left(10), right(10);
  auto             a = left.node("a");
  auto             b = right.node("b");
  EXPECT_EQ(left.network().partition(a, b), xErrno_InvalidArg);
  EXPECT_EQ(left.network().hold(b, b), xErrno_InvalidArg);
  EXPECT_TRUE(left.try_node("A", 1).is_err());
  EXPECT_TRUE(left.try_node("zero", 0).is_err());
  EXPECT_TRUE(left.try_node("LOCALHOST", 1).is_err());
  EXPECT_TRUE(left.try_node("127.0.0.1", 1).is_err());
  EXPECT_TRUE(left.try_node("::1", 1).is_err());
  auto job    = a.spawn([] { return after(3); });
  auto remote = b.spawn([] { return after(4); });
  ASSERT_TRUE(left.advance(5));
  EXPECT_TRUE(job.is_finished());
  EXPECT_FALSE(remote.is_finished());
  EXPECT_EQ(right.now_ms(), 0u);
  EXPECT_EQ(local.now_ms(), 0u);
  EXPECT_EQ(b.runtime().block_on([] { return after(7).then([] { return xMonoMs(); }); }), 7u);
  EXPECT_TRUE(remote.is_finished());
  EXPECT_EQ(left.now_ms(), 5u);
  EXPECT_EQ(local.now_ms(), 0u);
}

TEST(SimulationDriver, RejectedCrashDoesNotStopTheRuntime) {
  test::Simulation sim;
  auto             node = sim.node("node", 2);
  auto             job  = node.spawn_shared([&] {
    EXPECT_EQ(node.crash(), xErrno_InvalidContext);
    auto nested = sim.try_node("nested", 1);
    EXPECT_TRUE(nested.is_err());
    if (!nested) EXPECT_EQ(nested.unwrap_err(), xErrno_InvalidContext);
    return after(1);
  });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_FALSE(job.is_finished());
  xErrno      result = xErrno_Ok;
  xErrno      link   = xErrno_Ok;
  std::thread other([&] {
    link   = sim.network().partition(node, node);
    result = node.crash();
  });
  other.join();
  EXPECT_EQ(result, xErrno_InvalidContext);
  EXPECT_EQ(link, xErrno_InvalidContext);
  EXPECT_FALSE(node.executor().is_closed());
  ASSERT_TRUE(sim.advance(1)) << sim.message();
  ASSERT_TRUE(job.is_finished());
  EXPECT_TRUE(job.join().into_result().await());
}

TEST(SimulationDriver, RuntimeShutdownDrainsQueuedWakesAndUsesVirtualGrace) {
  auto             signal = async<int>();
  test::Simulation sim(9);
  auto             node        = sim.node("workers", 3);
  auto             peer        = sim.node("peer");
  auto             cooperative = node.spawn_shared(
    [] { return task::cancelled().then([] { return after(2); }).then([] { return 31; }); });
  auto stubborn = node.executor(1).spawn([] { return after(60000); });
  auto wake     = node.executor(2).spawn([&] { return std::move(signal.first); });
  auto later    = peer.spawn([] { return after(100); });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_FALSE(signal.first);
  signal.second.resolve(7);
  ASSERT_FALSE(wake.is_finished());
  node.runtime().shutdown(40);
  ASSERT_TRUE(sim.ok()) << sim.message();
  ASSERT_TRUE(wake.is_finished());
  EXPECT_EQ(sim.run_until(wake), 7);
  ASSERT_TRUE(cooperative.is_finished());
  EXPECT_EQ(sim.run_until(cooperative), 31);
  ASSERT_TRUE(stubborn.is_finished());
  EXPECT_EQ(stubborn.join().into_result().await().unwrap_err(), AsyncError::Cancelled);
  EXPECT_EQ(sim.now_ms(), 40u);
  EXPECT_TRUE(node.executor().is_closed());
  EXPECT_FALSE(later.is_finished());
  node.runtime().shutdown();
  EXPECT_EQ(sim.now_ms(), 40u);
  ASSERT_TRUE(sim.advance(60));
  EXPECT_TRUE(later.is_finished());
}

TEST(SimulationDriver, PendingCountsInspectTheReadyListWithoutDrivingIt) {
  unsigned         fired = 0;
  test::Simulation sim;
  auto             node = sim.node("node", 3);
  auto             wake = [](void *arg) { ++*static_cast<unsigned *>(arg); };
  node.spawn([&] {
    EXPECT_NE(xTimerStart(wake, &fired, nullptr, 1, 0), nullptr);
    EXPECT_NE(xTimerStart(wake, &fired, nullptr, 1, 0), nullptr);
  });
  auto waiting = node.spawn_shared([] { return after(8); });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_EQ(sim.stats().timers, 3u);
  ASSERT_TRUE(sim.step());
  ASSERT_EQ(fired, 1u);
  node.executor(2).spawn([&] { ++fired; });
  ASSERT_EQ(xEventLoopPost(xSimNodeLoop(node.handle(), 0), wake, &fired), xErrno_Ok);
  auto decisions = sim.decisions();
  auto pending   = sim.stats();
  EXPECT_EQ(pending.online_nodes, 1u);
  EXPECT_EQ(pending.workers, 3u);
  EXPECT_EQ(pending.timers, 2u);
  EXPECT_EQ(pending.posts, 1u);
  EXPECT_EQ(pending.pinned_ready, 1u);
  EXPECT_EQ(pending.shared_tasks, 1u);
  EXPECT_EQ(sim.decisions(), decisions);
  EXPECT_EQ(sim.now_ms(), 1u);
  EXPECT_EQ(fired, 1u);
  ASSERT_TRUE(sim.run_until_idle());
  EXPECT_EQ(fired, 4u);
  EXPECT_EQ(sim.stats().timers, 1u);
  ASSERT_EQ(node.crash(), xErrno_Ok);
  EXPECT_TRUE(waiting.is_finished());
  EXPECT_EQ(sim.stats().online_nodes, 0u);
  EXPECT_EQ(sim.stats().timers, 0u);
  EXPECT_EQ(sim.stats().shared_tasks, 0u);
}

TEST(SimulationDriver, TimerStoppedOnPeerCleansUpOnOwner) {
  struct Record {
    xTimer   timer   = nullptr;
    uint64_t owner   = 0;
    uint64_t cleanup = 0;
  } record;
  test::Simulation sim(7);
  auto             node = sim.node("node", 2);
  node.spawn([&] {
    record.owner = xSimWorkerId();
    record.timer = xTimerStartManaged(
      [](void *) { ADD_FAILURE(); }, &record,
      [](void *raw) { static_cast<Record *>(raw)->cleanup = xSimWorkerId(); }, 5, 0);
  });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_NE(record.timer, nullptr);
  node.executor(1).spawn([&] {
    ASSERT_NE(xSimWorkerId(), record.owner);
    EXPECT_EQ(xTimerStop(record.timer), xErrno_Ok);
    EXPECT_EQ(record.cleanup, 0u);
  });
  ASSERT_TRUE(sim.advance(10));
  EXPECT_EQ(record.owner, record.cleanup);
}

TEST(SimulationDriver, ZeroVoluntarySwitchesKeepTheCurrentWorkerUntilItBlocks) {
  Vec<unsigned>    order;
  test::Simulation sim(111);
  ASSERT_EQ(sim.configure(test::Schedule::Bounded, 32, 0), xErrno_Ok);
  auto node = sim.node("app", 2);
  for (unsigned i = 0; i < 8; ++i) {
    unsigned worker = i % 2;
    node.executor(worker).spawn([&, worker] { order.push(worker); });
  }
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_EQ(order.len(), 8u);
  for (unsigned i = 0; i < 4; ++i) {
    EXPECT_EQ(order[i], order[0]);
    EXPECT_NE(order[i + 4], order[0]);
  }
}

TEST(SimulationDriver, BoundedStepCountDistinguishesQuiescenceFromLivelock) {
  test::Simulation sim;
  ASSERT_EQ(sim.configure(test::Schedule::Fifo, 4), xErrno_Ok);
  auto node = sim.node("hot");
  EXPECT_FALSE(sim.run_until([] { return false; }));
  EXPECT_TRUE(sim.ok());
  unsigned fired = 0;
  node.spawn(
    [&] { xTimerStart([](void *p) { ++*static_cast<unsigned *>(p); }, &fired, nullptr, 0, 1); });
  EXPECT_FALSE(sim.advance(20));
  EXPECT_EQ(sim.status(), xErrno_Timeout);
  EXPECT_EQ(fired, 3u);
  EXPECT_EQ(sim.steps(), 4u);
}

} // namespace
} // namespace xpp
