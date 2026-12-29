/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/runtime.h>
#include <xpp/task/budget.h>
#include <xpp/task/scope.h>
#include <xpp/test/runtime.h>

namespace xpp {
namespace {

TEST(ServiceTest, HandleAndOwnedArgumentsMatchSpawn) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    value = runtime.block_on([] {
    return task::scope([](task::Scope group) {
      auto service =
        group.spawn_service([](Own<int> arg) { return *arg + 1; }, Own<int>(new int(41)));
      static_assert(std::is_same<decltype(service), task::JoinHandle<int>>::value,
                    "service submission returns a JoinHandle");
      return service.join();
    });
  });
  EXPECT_EQ(value, 42);
}

TEST(ServiceTest, DetachedServiceCanBeStoppedBeforeItsFirstPoll) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  bool    invoked = false;
  EXPECT_EQ(runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      group.spawn_local_service([&] { invoked = true; }).detach();
      return 7;
    });
  }),
            7);
  EXPECT_FALSE(invoked);
}

TEST(ServiceTest, BodyReturnsBeforeOrdinarySubtreeAndServiceCleanup) {
  test::Runtime runtime;
  auto          work     = async<void>();
  auto          stop     = async<void>();
  int           serving  = 0;
  int           stopping = 0;
  auto          parent   = runtime.spawn([&] {
    return task::scope(
      [&](task::Scope group) {
        // Submit services on both sides of the ordinary subtree. Both must
        // observe the same stop request even if one finishes immediately.
        group
          .spawn_service([&] {
            ++serving;
            return task::cancelled().then([&] { ++stopping; });
          })
          .detach();
        group.spawn([&, group] { group.spawn([&] { return std::move(work.first); }).detach(); })
          .detach();
        group
          .spawn_local_service([&] {
            ++serving;
            return task::cancelled().then([&] {
              ++stopping;
              return std::move(stop.first);
            });
          })
          .detach();
        return 11;
      },
      60000);
  });
  runtime.run_until_idle();
  ASSERT_EQ(serving, 2);
  EXPECT_EQ(stopping, 0);
  EXPECT_FALSE(parent.is_finished());
  work.second.resolve();
  // Both cancellation callbacks can span more than one scheduler batch.
  runtime.run_until_idle();
  ASSERT_EQ(stopping, 2);
  EXPECT_FALSE(parent.is_finished());
  stop.second.resolve();
  runtime.run_until_idle();
  ASSERT_TRUE(parent.is_finished());
  EXPECT_EQ(parent.join().await(), 11);
}

TEST(ServiceTest, PermanentDescendantStopsWithItsService) {
  auto    runtime    = Runtime::builder().build().expect("runtime setup");
  auto    started    = async<void>();
  auto    grandchild = async<void>();
  auto    result     = runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      group
        .spawn_service([&, group] {
          group
            .spawn([&] {
              started.second.resolve();
              return std::move(grandchild.first);
            })
            .detach();
        })
        .detach();
      return std::move(started.first).then([] { return 13; });
    });
  });
  EXPECT_EQ(result, 13);
  EXPECT_FALSE(grandchild.second.is_pending());
}

TEST(ServiceTest, ServiceBelongsToItsDirectParentAndLeavesSiblingsRunning) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    started = async<void>();
  auto    stopped = async<void>();
  bool    alive   = false;
  runtime.block_on([&] {
    return task::scope(
      [&](task::Scope group) {
        group
          .spawn([&, group] {
            group
              .spawn_service([&] {
                started.second.resolve();
                return task::cancelled().then([&] { stopped.second.resolve(); });
              })
              .detach();
            return std::move(started.first);
          })
          .detach();
        group
          .spawn(
            [&] { return std::move(stopped.first).then([&] { alive = !task::is_cancelled(); }); })
          .detach();
      },
      2000);
  });
  EXPECT_TRUE(alive);
}

TEST(ServiceTest, MigratingParentEscalatesAnUncooperativeLocalService) {
  auto              runtime  = Runtime::builder().workers(2).build().expect("runtime setup");
  auto              started  = async<void>();
  auto              stubborn = async<void>();
  std::atomic<bool> cooperative{false};
  auto              result = runtime.block_on([&] {
    return task::scope(
      [&](task::Scope group) {
        return group
          .spawn([&, group] {
            EXPECT_TRUE(_::TaskContext::current_task()->migratable());
            auto owner = std::this_thread::get_id();
            group
              .spawn_local_service([&, owner] {
                EXPECT_EQ(owner, std::this_thread::get_id());
                started.second.resolve();
                return task::cancelled().then([&] {
                  cooperative = true;
                  return std::move(stubborn.first);
                });
              })
              .detach();
            return std::move(started.first).then([] { return 29; });
          })
          .join();
      },
      100);
  });
  EXPECT_EQ(result, 29);
  EXPECT_TRUE(cooperative.load());
  EXPECT_FALSE(stubborn.second.is_pending());
}

TEST(ServiceTest, ServiceFaultCancelsTheGroupAndPreservesItsType) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    pending = async<void>();
  EXPECT_THROW(runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      group.spawn_service([] { throw std::range_error("service failed"); }).detach();
      return std::move(pending.first);
    });
  }),
               std::range_error);
  EXPECT_FALSE(pending.second.is_pending());
}

TEST(ServiceTest, CleanupFailureSupersedesSuccessfulBody) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    started = async<void>();
  EXPECT_THROW(runtime.block_on([&] {
    return task::scope(
      [&](task::Scope group) {
        group
          .spawn_service([&] {
            started.second.resolve();
            return task::cancelled().then([] { throw std::underflow_error("cleanup"); });
          })
          .detach();
        return std::move(started.first).then([] { return 19; });
      },
      2000);
  }),
               std::underflow_error);
}

TEST(ServiceTest, DeadlineStillAppliesWhileServicesStop) {
  test::Runtime runtime;
  auto          started = async<void>();
  auto          pending = async<void>();
  auto          result  = runtime.block_on([&] {
    return task::scope_for(
      25,
      [&](task::Scope group) {
        group
          .spawn_local_service([&] {
            started.second.resolve();
            return std::move(pending.first);
          })
          .detach();
        return std::move(started.first).then([] { return 41; });
      },
      75);
  });
  EXPECT_FALSE(result);
  EXPECT_FALSE(pending.second.is_pending());
  // The service's grace started when the body returned at t=0.
  EXPECT_EQ(runtime.now_ms(), 75u);
}

TEST(ServiceTest, ForcedStopWaitsForAsynchronousCleanup) {
  EventLoop      loop;
  WaitScope      wait(loop);
  _::TaskCleanup cleanup;
  auto           pending = async<void>();
  auto           started = async<void>();
  auto           parent  = task::spawn([&] {
    return task::scope([&](task::Scope group) {
      group
        .spawn_service([&] {
          cleanup.begin();
          started.second.resolve();
          return std::move(pending.first);
        })
        .detach();
      return std::move(started.first).then([] { return 23; });
    });
  });
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(pending.second.is_pending());
  EXPECT_FALSE(parent.is_finished());
  std::thread([&] { cleanup.finish(); }).join();
  EXPECT_EQ(parent.join().await(), 23);
}

TEST(ServiceTest, FailureToArmGraceAbortsServicesAndKeepsTheBodyResult) {
  EventLoop      loop;
  WaitScope      wait(loop);
  _::TaskOptions options;
  // A lazy local root would create its tree with the default timer registration.
  options.scope       = true;
  options.start_timer = [](xTimerFunc, void *, xTimerFunc, uint64_t) -> xTimer { return nullptr; };
  auto started        = async<void>();
  auto pending        = async<void>();
  auto scope          = task::scope(
    [&](task::Scope group) {
      group
        .spawn_local_service([&] {
          started.second.resolve();
          return std::move(pending.first);
        })
        .detach();
      return std::move(started.first).then([] { return 31; });
    },
    60000);
  auto parent = _::submit(_::LoopState::get(loop.handle()), std::move(scope), options);
  loop.run(RunMode::NoWait);
  ASSERT_TRUE(parent.is_finished());
  EXPECT_EQ(parent.join().await(), 31);
  EXPECT_FALSE(pending.second.is_pending());
}

} // namespace
} // namespace xpp
