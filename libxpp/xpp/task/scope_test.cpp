/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstring>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime/executor.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>

#include <x/base/log.h>

namespace xpp {
namespace {

TEST(TaskTest, CooperativeStopReachesChildrenAndAllowsCleanup) {
  EventLoop loop;
  WaitScope wait(loop);
  bool      cleaned = false;
  auto      parent  = task::spawn([&] {
    return task::scope([&](task::Scope group) {
      group.spawn([&] {
        return task::cancelled().then([&] {
          EXPECT_TRUE(task::is_cancelled());
          return task::yield_now().then([&] { cleaned = true; });
        });
      });
      return task::cancelled().then([] {
        EXPECT_TRUE(task::is_cancelled());
        return 17;
      });
    });
  });
  loop.run(RunMode::NoWait);
  parent.cancel();
  parent.cancel();
  EXPECT_EQ(parent.join().await(), 17);
  EXPECT_TRUE(cleaned);
  EXPECT_FALSE(task::is_cancelled());
}

TEST(TaskTest, AbortingParentAfterBodyReturnCancelsTheRemainingChildren) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      never  = async<void>();
  auto      parent = task::spawn([&] {
    return task::scope([&](task::Scope group) {
      group.spawn([&] { return std::move(never.first); });
      return 7;
    });
  });
  loop.run(RunMode::NoWait);
  ASSERT_TRUE(never.second.is_pending());
  parent.cancel();
  loop.run(RunMode::NoWait);
  EXPECT_TRUE(never.second.is_pending());
  parent.abort();
  parent.cancel();
  EXPECT_THROW(parent.join().await(), TaskCancelled);
  EXPECT_FALSE(never.second.is_pending());
}

TEST(TaskTest, AChildFaultCancelsSiblingsEvenWhenNobodyJoinsTheChild) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      sibling = async<void>();
  auto      parent  = task::spawn([&] {
    return task::scope([&](task::Scope group) {
      group.spawn([&] { return std::move(sibling.first); });
      group.spawn([group] { group.spawn([] { throw std::range_error("nested fault"); }); });
      return task::cancelled();
    });
  });
  EXPECT_THROW(parent.join().await(), std::range_error);
  EXPECT_FALSE(sibling.second.is_pending());
}

TEST(TaskTest, CancellingAChildIsNotAFaultButThrowingTaskCancelledIs) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      parent = task::spawn([] {
    return task::scope([](task::Scope group) {
      auto child = group.spawn([] { return after(60000); });
      child.abort();
      return task::yield_now().then([] { return !task::is_cancelled(); });
    });
  });
  EXPECT_TRUE(parent.join().await());
  auto failing = task::spawn([] {
    return task::scope([](task::Scope group) {
      group.spawn([] { throw TaskCancelled(); });
      return 7;
    });
  });
  EXPECT_THROW(failing.join().await(), TaskCancelled);
}

TEST(TaskTest, ScopeWaitsForChildrenAndIsolatesErrors) {
  EventLoop loop;
  WaitScope wait(loop);
  bool      child  = false;
  auto      scoped = task::scope([&](task::Scope group) {
    group.spawn([&] { return task::yield_now().then([&] { child = true; }); });
    return Own<int>(new int(42));
  });
  EXPECT_FALSE(child);
  EXPECT_EQ(*scoped.await(), 42);
  EXPECT_TRUE(child);
  EXPECT_THROW(task::scope([](task::Scope group) {
                 group.spawn([] { throw std::out_of_range("child"); });
               }).await(),
               std::out_of_range);
}

TEST(TaskTest, ScopeChecksMembershipAndExpiresAfterItsSubtreeExits) {
  EventLoop           loop;
  WaitScope           wait(loop);
  Option<task::Scope> saved;
  auto                gate = async<int>();
  auto                work = task::scope([&](task::Scope group) {
    saved = group;
    EXPECT_FALSE(group.is_cancelled());
    auto outsider = spawn_local([group] {
      EXPECT_EQ(_::TaskContext::current_task(), nullptr);
      EXPECT_THROW(group.spawn([] {}), std::logic_error);
      EXPECT_THROW(group.cancel(), std::logic_error);
      EXPECT_EQ(_::TaskContext::current_task(), nullptr);
    });
    return outsider.join()
      .then([group] {
        return task::scope([group](task::Scope inner) {
          EXPECT_THROW(group.spawn_local([] {}), std::logic_error);
          EXPECT_THROW(group.abort(), std::logic_error);
          EXPECT_FALSE(inner.is_cancelled());
        });
      })
      .then([&] { return std::move(gate.first); });
  });
  EXPECT_FALSE(saved);
  auto root = spawn_local([&] { return std::move(work); });
  loop.run(RunMode::NoWait);
  ASSERT_TRUE(saved);
  EXPECT_THROW(saved.unwrap().is_cancelled(), std::logic_error);
  EXPECT_THROW(saved.unwrap().spawn([] {}), std::logic_error);
  gate.second.resolve(42);
  EXPECT_EQ(root.join().await(), 42);
  EXPECT_THROW(saved.unwrap().spawn_local([] {}), ExecutorClosed);
}

TEST(TaskTest, AChildCanCancelItsScopeAndCloseAdmissionWithoutStoppingIndependentRoots) {
  EventLoop     loop;
  WaitScope     wait(loop);
  auto          gate = async<int>();
  Promise<int>  independent;
  Promise<void> rejected;
  bool          cancelled = false;
  auto          result    = task::scope([&](task::Scope group) {
    independent = spawn([&] { return std::move(gate.first); }).join();
    group
      .spawn_local([&, group] {
        return task::cancelled().then([&, group] {
          cancelled = group.is_cancelled();
          rejected  = group.spawn([] { ADD_FAILURE() << "late submission ran"; }).join();
        });
      })
      .detach();
    group.spawn([group] { group.cancel(); });
    return 7;
  });
  EXPECT_EQ(result.await(), 7);
  EXPECT_TRUE(cancelled);
  EXPECT_THROW(rejected.await(), ExecutorClosed);
  EXPECT_TRUE(gate.second.is_pending());
  gate.second.resolve(13);
  EXPECT_EQ(independent.await(), 13);
}

TEST(TaskTest, DetachedChildFaultStillReachesTheScopeAfterTheBodyReturns) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      result = task::scope([](task::Scope group) {
    group
      .spawn([group] {
        return task::yield_now().then(
          [group] { group.spawn_local([] { throw std::range_error("grandchild"); }).detach(); });
      })
      .detach();
    return 19;
  });
  EXPECT_THROW(result.await(), std::range_error);
}

TEST(TaskTest, SecondaryFailuresAreReportedExactlyOnceWhenTheirJoinIsDropped) {
  EventLoop loop;
  WaitScope wait(loop);
  struct Reports {
    Reports() {
      xLogSetCallback(
        [](const char *message, const char *, void *arg) {
          auto &reports = *static_cast<Reports *>(arg);
          if (std::strstr(message, "early drop"))
            ++reports.early;
          else if (std::strstr(message, "late drop"))
            ++reports.late;
          else
            ++reports.unexpected;
        },
        this);
    }
    ~Reports() {
      xLogSetCallback(nullptr, nullptr);
    }
    int early      = 0;
    int late       = 0;
    int unexpected = 0;
  } reports;
  {
    Promise<void> observed, dropped;
    auto          sibling = [](const char *message) {
      return task::cancelled().then([message] { throw std::range_error(message); });
    };
    auto job = task::scope(
      [&](task::Scope group) {
        group.spawn(sibling, "early drop");
        dropped  = group.spawn(sibling, "late drop").join();
        observed = group.spawn(sibling, "caught").join();
        group.spawn([] { throw std::underflow_error("first"); });
      },
      60000);
    EXPECT_THROW(job.await(), std::underflow_error);
    EXPECT_EQ(reports.early, 1);
    EXPECT_EQ(reports.late, 0);
    EXPECT_THROW(observed.await(), std::range_error);
  }
  EXPECT_EQ(reports.early, 1);
  EXPECT_EQ(reports.late, 1);
  EXPECT_EQ(reports.unexpected, 0);
}

TEST(TaskTest, DroppingAScopeWaitBeginsCancellationButParentWaitsForCleanup) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      gate    = async<void>();
  bool      cleaned = false;
  auto      outer   = task::spawn([&] {
    auto work = task::scope(
      [&](task::Scope) {
        return task::cancelled().then(
          [&] { return std::move(gate.first).then([&] { cleaned = true; }); });
      },
      60000);
    return race(std::move(work), task::yield_now());
  });
  loop.run(RunMode::NoWait);
  auto result = outer.join().into_operation();
  EXPECT_FALSE(timeout(0, result.wait()).await());
  gate.second.resolve();
  result.wait().await();
  EXPECT_TRUE(cleaned);
}

} // namespace
} // namespace xpp
