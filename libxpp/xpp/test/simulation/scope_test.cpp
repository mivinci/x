/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/net/udp.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/promise/error.h>
#include <xpp/runtime/executor.h>
#include <xpp/task/budget.h>
#include <xpp/task/join.h>
#include <xpp/task/join_set.h>
#include <xpp/task/scope.h>
#include <xpp/test/simulation.h>

#include <x/base/error.h>

namespace xpp {
namespace {

constexpr uint64_t kDeadlineMs = 2;
constexpr uint64_t kDeadlineNs = kDeadlineMs * 1000000;
constexpr uint64_t kGraceMs    = 50;
constexpr uint64_t kMaxSteps   = 64;

void expect_deadline_cancellation(const test::Simulation              &sim,
                                  const task::JoinHandle<Option<int>> &root,
                                  const task::JoinHandle<int>         &child) {
  EXPECT_EQ(sim.now_ns(), kDeadlineNs);
  ASSERT_TRUE(root.is_finished());
  ASSERT_TRUE(child.is_finished());
  auto scope = root.join().into_result().await();
  ASSERT_TRUE(scope.is_ok());
  EXPECT_TRUE(scope.unwrap().is_none());
  auto result = child.join().into_result().await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), AsyncError::Cancelled);
}

TEST(SimulationScope, QueuedChildExpiresBeforeItsFirstPollEvenWithGrace) {
  auto                          pending = async<int>();
  bool                          entered = false;
  Option<task::JoinHandle<int>> child;
  test::Simulation              sim(42);
  ASSERT_EQ(sim.configure(test::Schedule::Fifo, kMaxSteps), xErrno_Ok);
  auto node = sim.node("server");
  auto root = node.spawn([&] {
    return task::scope_for(
      kDeadlineMs,
      [&](task::Scope group) {
        child = group.spawn([&] {
          entered = true;
          return std::move(pending.first);
        });
        return 7;
      },
      kGraceMs);
  });

  ASSERT_TRUE(sim.run_until([&] { return child.is_some(); })) << sim.message();
  ASSERT_EQ(sim.now_ns(), 0u);
  ASSERT_FALSE(root.is_finished());
  ASSERT_FALSE(child.unwrap().is_finished());
  ASSERT_FALSE(entered);
  ASSERT_TRUE(pending.first);
  ASSERT_TRUE(pending.second.is_pending());

  sim.elapse(kDeadlineMs);
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  expect_deadline_cancellation(sim, root, child.unwrap());
  EXPECT_FALSE(entered);
  ASSERT_TRUE(pending.first);
  EXPECT_TRUE(pending.second.is_pending());
  pending.first = Promise<int>();
  EXPECT_FALSE(pending.second.is_pending());
}

TEST(SimulationScope, SharedRootAndChildKeepTheDeadlineAcrossMigration) {
  auto                          pending = async<int>();
  Option<task::JoinHandle<int>> child;
  test::Simulation              sim(42);
  ASSERT_EQ(sim.configure(test::Schedule::RoundRobin), xErrno_Ok);
  auto node = sim.node("server", 2);
  auto root = node.spawn_shared([&] {
    return task::scope_for(kDeadlineMs, [&](task::Scope group) {
      auto parent = Executor::current();
      child       = group.spawn([&, parent] {
        // Round-robin gives the peer the first poll and the parent worker the retry.
        EXPECT_FALSE(parent.is_current());
        return task::yield_now().then([&, parent] {
          EXPECT_TRUE(parent.is_current());
          return std::move(pending.first);
        });
      });
      return 7;
    });
  });

  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_TRUE(child);
  ASSERT_FALSE(pending.first);
  ASSERT_TRUE(pending.second.is_pending());
  ASSERT_TRUE(sim.advance_ns(kDeadlineNs - 1)) << sim.message();
  EXPECT_FALSE(root.is_finished());
  EXPECT_FALSE(child.unwrap().is_finished());
  EXPECT_TRUE(pending.second.is_pending());

  ASSERT_TRUE(sim.advance_ns(1)) << sim.message();
  expect_deadline_cancellation(sim, root, child.unwrap());
  EXPECT_FALSE(pending.second.is_pending());
}

TEST(SimulationScope, ZeroGraceCancelsAChildSignalledAtTheDeadline) {
  auto                          signal    = async<Arc<int>>();
  auto                          payload   = Arc<int>::make(11);
  auto                          observer  = Arc<int>::downgrade(payload);
  bool                          completed = false;
  Option<task::JoinHandle<int>> child;
  test::Simulation              sim(42);
  ASSERT_EQ(sim.configure(test::Schedule::Fifo, kMaxSteps), xErrno_Ok);
  auto node = sim.node("server");
  auto root = node.spawn([&] {
    return task::scope_for(kDeadlineMs, [&](task::Scope group) {
      child = group.spawn([&] {
        return signal.first.then([&](Arc<int> value) {
          completed = true;
          return *value;
        });
      });
      return 7;
    });
  });

  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_TRUE(child);
  ASSERT_FALSE(signal.first);

  // Make both the wake and the deadline ready before dispatching either.
  sim.elapse_ns(kDeadlineNs);
  ASSERT_EQ(sim.now_ns(), kDeadlineNs);
  ASSERT_TRUE(signal.second.is_pending());
  signal.second.resolve(std::move(payload));
  ASSERT_FALSE(signal.second.is_pending());
  ASSERT_FALSE(observer.is_expired());
  ASSERT_FALSE(root.is_finished());
  ASSERT_FALSE(child.unwrap().is_finished());
  ASSERT_FALSE(completed);

  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  EXPECT_FALSE(completed);
  EXPECT_TRUE(observer.is_expired());
  expect_deadline_cancellation(sim, root, child.unwrap());
}

TEST(SimulationScope, SocketDeregistrationTimeDeterminesScopeTimeout) {
  for (uint64_t ack_ns = kDeadlineNs - 1; ack_ns <= kDeadlineNs + 1; ++ack_ns) {
    SCOPED_TRACE(ack_ns);
    net::UdpSocket                socket;
    Option<task::JoinHandle<int>> child;
    test::Simulation              sim(42);
    ASSERT_EQ(sim.configure(test::Schedule::Fifo, kMaxSteps), xErrno_Ok);
    auto node = sim.node("server", 2);
    auto bind = node.executor(1).spawn([] { return net::UdpSocket::bind("0.0.0.0:7000"); });
    ASSERT_TRUE(sim.run_until_idle()) << sim.message();
    ASSERT_TRUE(bind.is_finished());
    auto bound = sim.run_until(bind);
    ASSERT_TRUE(bound.is_ok());
    socket = std::move(bound).unwrap();
    ASSERT_TRUE(socket.is_open());

    // Grace lets the child publish its value even if the deadline timer runs first.
    auto root = node.spawn([&] {
      return task::scope_for(
        kDeadlineMs,
        [&](task::Scope group) {
          child = group.spawn_local([&] {
            socket.close();
            return 11;
          });
          return 7;
        },
        kGraceMs);
    });

    // Worker zero closes the socket. Worker one must still deregister it.
    ASSERT_TRUE(sim.run_until([&] { return !socket.is_open(); })) << sim.message();
    ASSERT_EQ(sim.now_ns(), 0u);
    ASSERT_EQ(sim.network().stats().sockets, 1u);
    ASSERT_TRUE(child);
    ASSERT_FALSE(child.unwrap().is_finished());
    ASSERT_FALSE(root.is_finished());

    sim.elapse_ns(ack_ns);
    ASSERT_TRUE(sim.run_until([&] { return child.unwrap().is_finished(); })) << sim.message();
    ASSERT_EQ(sim.now_ns(), ack_ns);
    ASSERT_EQ(sim.network().stats().sockets, 0u);
    ASSERT_FALSE(root.is_finished());
    auto result = child.unwrap().join().into_result().await();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(result.unwrap(), 11);

    // Observe every outcome after the deadline, including the on-time cleanup.
    sim.elapse_ns(kDeadlineNs + 2 - ack_ns);
    ASSERT_TRUE(sim.run_until_idle()) << sim.message();
    EXPECT_EQ(sim.now_ns(), kDeadlineNs + 2);
    ASSERT_TRUE(root.is_finished());
    auto value = sim.run_until(root);
    if (ack_ns < kDeadlineNs) {
      ASSERT_TRUE(value);
      EXPECT_EQ(value.unwrap(), 7);
    } else {
      EXPECT_TRUE(value.is_none());
    }
  }
}

TEST(SimulationScope, ScopedJoinSetSharesTheDeadlineWithAPinnedPeer) {
  task::JoinSet<int> jobs;
  auto               pending = async<int>();
  test::Simulation   sim(42);
  auto               node = sim.node("server", 2);
  auto               peer = node.executor(1);
  auto               root = node.spawn([&] {
    return task::scope_for(kDeadlineMs, [&](task::Scope group) {
      jobs = task::JoinSet<int>(group);
      jobs.spawn([&] { return std::move(pending.first); });
      jobs.spawn_on(peer, [peer] {
        EXPECT_TRUE(peer.is_current());
        return after(1).then([] { return 11; });
      });
      return jobs.join_next().then([](Option<int> value) {
        ASSERT_TRUE(value);
        EXPECT_EQ(value.unwrap(), 11);
      });
    });
  });

  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(pending.first);
  ASSERT_EQ(jobs.size(), 2u);
  ASSERT_TRUE(sim.advance(1)) << sim.message();
  EXPECT_FALSE(root.is_finished());
  EXPECT_EQ(jobs.size(), 1u);
  EXPECT_TRUE(pending.second.is_pending());

  ASSERT_TRUE(sim.advance(1)) << sim.message();
  EXPECT_EQ(sim.now_ns(), kDeadlineNs);
  ASSERT_TRUE(root.is_finished());
  EXPECT_TRUE(sim.run_until(root).is_none());
  ASSERT_FALSE(pending.second.is_pending());
  ASSERT_EQ(jobs.size(), 1u);
  auto result = jobs.join_next().into_result().await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), AsyncError::Cancelled);
  EXPECT_TRUE(jobs.empty());
}

TEST(SimulationScope, ScopedJoinSetCanTargetAnotherRuntimeOnTheSameClock) {
  task::JoinSet<int> jobs;
  test::Simulation   sim(42);
  auto               client = sim.node("client");
  auto               server = sim.node("server");
  auto               root   = client.spawn([&] {
    return task::scope_for(kDeadlineMs, [&](task::Scope group) {
      jobs = task::JoinSet<int>(group);
      jobs.spawn_on(server.runtime(), [&] {
        EXPECT_TRUE(server.executor().is_current());
        return after(1).then([] { return 17; });
      });
      return jobs.join_next();
    });
  });

  ASSERT_TRUE(sim.advance(1)) << sim.message();
  ASSERT_TRUE(root.is_finished());
  auto result = sim.run_until(root);
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap());
  EXPECT_EQ(result.unwrap().unwrap(), 17);
  EXPECT_TRUE(jobs.empty());
}

} // namespace
} // namespace xpp
