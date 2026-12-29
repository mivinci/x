/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <chrono>
#include <future>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/runtime.h>
#include <xpp/task/blocking.h>
#include <xpp/task/local.h>
#include <xpp/task/scope.h>
#include <xpp/test/runtime.h>
#if X_SIMULATION
#include <xpp/test/simulation.h>
#endif

namespace xpp {
namespace {

constexpr std::chrono::seconds kTimeout(5);

TEST(BlockingScope, DeadlineWaitsForDetachedChildAndItsCaptures) {
  task::Local<int>   id;
  std::atomic<bool>  stopped{false};
  std::promise<void> entered;
  auto               started = entered.get_future();
  ArcWeak<int>       weak;
  test::Runtime      runtime;
  std::promise<void> release;
  auto               gate   = release.get_future().share();
  auto               parent = runtime.spawn([&] {
    return id.with(7, [&] {
      return task::scope_for(10, [&](task::Scope group) {
        auto owner = Arc<int>::make(42);
        weak       = Arc<int>::downgrade(owner);
        group
          .spawn_blocking([&, gate, owner] {
            EXPECT_EQ(id.get().unwrap_or(0), 7);
            EXPECT_EQ(*owner, 42);
            entered.set_value();
            EXPECT_EQ(gate.wait_for(2 * kTimeout), std::future_status::ready);
            stopped = task::is_cancelled();
          })
          .detach();
        return 15;
      });
    });
  });
  runtime.run_until_idle();
  ASSERT_EQ(started.wait_for(kTimeout), std::future_status::ready);
  runtime.advance(10);
  EXPECT_FALSE(parent.is_finished());
  EXPECT_FALSE(weak.is_expired());
  release.set_value();
  EXPECT_FALSE(parent.join().await());
  EXPECT_TRUE(stopped);
  EXPECT_TRUE(weak.is_expired());
}

TEST(BlockingScope, ExpiredQueuedJobNeverRuns) {
  std::atomic<bool>  ran{false};
  std::promise<void> entered;
  test::Runtime      runtime;
  std::promise<void> release;
  auto               gate = release.get_future().share();
  auto               busy = runtime.spawn_blocking([&, gate] {
    entered.set_value();
    EXPECT_EQ(gate.wait_for(2 * kTimeout), std::future_status::ready);
  });
  ASSERT_EQ(entered.get_future().wait_for(kTimeout), std::future_status::ready);
  auto parent = runtime.spawn([&] {
    return task::scope_for(10,
                           [&](task::Scope group) { group.spawn_blocking([&] { ran = true; }); });
  });
  runtime.run_until_idle();
  ASSERT_FALSE(parent.is_finished());
  runtime.advance(10);
  ASSERT_TRUE(parent.is_finished());
  EXPECT_FALSE(parent.join().await());
  release.set_value();
  busy.join().await();
  runtime.spawn_blocking([] {}).join().await();
  EXPECT_FALSE(ran);
}

TEST(BlockingScope, FullQueueCanBeHandledWithoutFailingTheScope) {
  std::promise<void> entered;
  auto               runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  std::promise<void> release;
  auto               gate = release.get_future().share();
  auto               busy = runtime.spawn_blocking([&, gate] {
    entered.set_value();
    EXPECT_EQ(gate.wait_for(2 * kTimeout), std::future_status::ready);
  });
  ASSERT_EQ(entered.get_future().wait_for(kTimeout), std::future_status::ready);
  auto queued = runtime.spawn_blocking([] { return 7; });
  auto result = runtime.block_on([] {
    return task::scope([](task::Scope scope) {
             return scope.spawn_blocking([] {}).join().into_result().then(
               [](Result<void, AsyncError> r) {
                 return r.is_err() && r.unwrap_err() == AsyncError::WorkPoolFull &&
                        !task::is_cancelled();
               });
           })
      .into_result();
  });
  release.set_value();
  EXPECT_TRUE(result.unwrap_or(false));
  busy.join().await();
  EXPECT_EQ(queued.join().await(), 7);
}

TEST(BlockingScope, WorkerCanInitiateShutdownWithoutJoiningItself) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    job    = runtime.spawn_blocking([&] {
    runtime.shutdown();
    EXPECT_TRUE(task::is_cancelled());
  });
  auto    result = job.join().into_result().await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), AsyncError::Cancelled);
  runtime.shutdown();
}

#if X_SIMULATION
TEST(BlockingScope, SimulationRejectsExternalThreadsOnBothSidesOfDispatch) {
  test::Simulation simulation(7);
  auto             node     = simulation.node("test");
  auto             work     = [] { ADD_FAILURE() << "simulated jobs must stay in their world"; };
  auto             external = node.runtime().spawn_blocking(work).join().into_result().await();
  ASSERT_TRUE(external.is_err());
  EXPECT_EQ(external.unwrap_err(), AsyncError::SubmissionFailed);
  auto job = node.spawn([&] {
    return task::scope(
      [&](task::Scope group) { return group.spawn_blocking(work).join().into_result(); });
  });
  ASSERT_TRUE(simulation.run_until_idle());
  ASSERT_TRUE(job.is_finished());
  auto internal = job.join().await();
  ASSERT_TRUE(internal.is_err());
  EXPECT_EQ(internal.unwrap_err(), AsyncError::SubmissionFailed);
}
#endif

} // namespace
} // namespace xpp
