/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/task.h>

namespace xpp {
namespace {

TEST(TaskTest, JoinSetIsolatesFailuresWithinEachSubtree) {
  auto               runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  task::JoinSet<int> set;
  auto               gate = async<int>();
  set.spawn_on(runtime, [&] { return std::move(gate.first); });
  set.spawn_on(runtime, [] {
    return task::scope([](task::Scope group) {
      group.spawn([] { throw std::domain_error("subtask"); });
      return 1;
    });
  });
  EXPECT_THROW(set.join_next().await(), std::domain_error);
  gate.second.resolve(9);
  EXPECT_EQ(set.join_next().await().unwrap(), 9);
  EXPECT_FALSE(set.join_next().await());
}

TEST(TaskTest, GroupAbortAlsoStopsAttachedSetEntries) {
  EventLoop                  loop;
  WaitScope                  wait(loop);
  auto                       gate = async<int>();
  Option<task::JoinSet<int>> jobs;
  auto                       result = task::scope([&](task::Scope group) {
    jobs = task::JoinSet<int>(group);
    jobs.unwrap().spawn_local([&] { return std::move(gate.first); });
    group.spawn([group] { group.abort(); });
    return after(60000);
  });
  EXPECT_THROW(result.await(), TaskCancelled);
  EXPECT_FALSE(gate.second.is_pending());
  EXPECT_THROW(jobs.unwrap().join_next().await(), TaskCancelled);
  EXPECT_TRUE(jobs.unwrap().empty());
}

TEST(TaskTest, AttachedJoinSetInheritsBindingsAndIsolatesFaults) {
  EventLoop                  loop;
  WaitScope                  wait(loop);
  task::Local<int>           key;
  Option<task::JoinSet<int>> attached;
  task::JoinSet<int>         independent;
  auto                       result = key.with(17, [&] {
    return task::scope([&](task::Scope group) {
      attached = task::JoinSet<int>(group);
      attached.unwrap().spawn([]() -> int { throw std::runtime_error("isolated"); });
      attached.unwrap().spawn_local([&] { return key.get().unwrap_or(0); });
      independent.spawn([&] { return key.get().unwrap_or(0); });
      return 42;
    });
  });
  EXPECT_EQ(result.await(), 42);
  EXPECT_THROW(attached.unwrap().join_next().await(), std::runtime_error);
  EXPECT_EQ(attached.unwrap().join_next().await().unwrap(), 17);
  EXPECT_EQ(independent.join_next().await().unwrap(), 0);
  EXPECT_THROW(attached.unwrap().spawn([] { return 1; }), ExecutorClosed);
  EXPECT_TRUE(attached.unwrap().empty());
}

} // namespace
} // namespace xpp
