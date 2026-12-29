/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/fiber.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/task/local.h>
#include <xpp/task/scope.h>
#include <xpp/task/spawn.h>
#include <xpp/task/state.h>

#include <x/base/event.h>

namespace xpp {
namespace {

TEST(TaskTest, LocalRootInheritsCancellationBeforeItsFirstSignalWait) {
  EventLoop   loop;
  WaitScope   wait(loop);
  auto        job = task::spawn([] {
    EXPECT_TRUE(task::is_cancelled());
    return task::cancelled().then([] { return 17; });
  });
  std::thread sender([&] { job.cancel(); });
  sender.join();
  EXPECT_EQ(timeout(1000, job.join()).await().unwrap_or(-1), 17);
  EXPECT_FALSE(task::is_cancelled());
}

TEST(TaskTest, AbortDuringReadyPollAndAbortDuringCleanupHaveDifferentResults) {
  EventLoop loop;
  WaitScope wait(loop);
  for (bool abort_in_poll : {false, true}) {
    _::TaskCleanup         cleanup;
    task::JoinHandle<int> *handle = nullptr;
    auto                   job    = task::spawn([&] {
      cleanup.begin();
      if (abort_in_poll) std::thread([&] { handle->abort(); }).join();
      return 43;
    });
    handle                        = &job;
    auto result                   = job.join().into_operation();
    loop.run(RunMode::NoWait);
    if (!abort_in_poll) std::thread([&] { job.abort(); }).join();
    EXPECT_FALSE(timeout(0, result.wait()).await());
    cleanup.finish();
    if (abort_in_poll) {
      EXPECT_EQ(result.wait().await(), 43);
    } else {
      EXPECT_THROW(result.wait().await(), TaskCancelled);
    }
  }
}

TEST(TaskTest, DiscardedResultReleasesItsResourcesBeforeReportingTheGroupFailure) {
  struct Resource {
    explicit Resource(_::TaskCleanup &cleanup) : cleanup(cleanup) {}
    ~Resource() {
      cleanup.begin();
    }
    _::TaskCleanup &cleanup;
  };

  EventLoop loop;
  WaitScope wait(loop);
  for (bool child_fails : {true, false}) {
    _::TaskCleanup body, resource;
    auto           job    = task::spawn([&] {
      return task::scope([&](task::Scope group) {
        if (child_fails)
          group.spawn([] { throw std::domain_error("child failed"); });
        else
          body.begin();
        return Own<Resource>(new Resource(resource));
      });
    });
    auto           result = job.join().into_operation();
    loop.run(RunMode::NoWait);
    if (!child_fails) {
      job.abort();
      body.finish();
    }
    EXPECT_FALSE(timeout(0, result.wait()).await());
    resource.finish();
    if (child_fails) {
      EXPECT_THROW(result.wait().await(), std::domain_error);
    } else {
      EXPECT_THROW(result.wait().await(), TaskCancelled);
    }
  }
}

TEST(TaskTest, CleanupRegisteredBeforeFirstChildSurvivesBothCompletionOrders) {
  EventLoop loop;
  WaitScope wait(loop);
  for (bool child_first : {false, true}) {
    _::TaskCleanup early;
    auto           child = async<void>();
    auto           job   = task::spawn([&] {
      return task::scope([&](task::Scope group) {
        early.begin();
        group.spawn([&] { return std::move(child.first); });
        return 91;
      });
    });
    loop.run(RunMode::NoWait);
    auto result      = job.join().into_operation();
    auto acknowledge = [&] { std::thread([&] { early.finish(); }).join(); };
    if (child_first)
      child.second.resolve();
    else
      acknowledge();
    loop.run(RunMode::NoWait);
    EXPECT_FALSE(timeout(0, result.wait()).await());
    if (child_first)
      acknowledge();
    else
      child.second.resolve();
    EXPECT_EQ(result.wait().await(), 91);
  }
}

struct RegisterOnDrop : _::PromiseNode<int> {
  explicit RegisterOnDrop(_::TaskCleanup &cleanup) : cleanup(cleanup) {}
  ~RegisterOnDrop() override {
    cleanup.begin();
    EXPECT_TRUE(task::is_cancelled());
  }
  Option<int> poll(const PromiseContext &) override {
    return none;
  }
  _::TaskCleanup &cleanup;
};

TEST(TaskTest, FirstCleanupDuringLoopDestructionStillDefersTheJoin) {
  _::TaskCleanup cleanup;
  auto           job = [&] {
    EventLoop loop;
    WaitScope wait(loop);
    auto      pending =
      xpp::spawn_local([&] { return _::make_pending<int, RegisterOnDrop>(nullptr, cleanup); });
    loop.run(RunMode::NoWait);
    return pending.join();
  }();
  auto           result = _::_extract_node(std::move(job));
  PromiseContext cx;
  EXPECT_FALSE(result->poll(cx));
  cleanup.finish();
  EXPECT_THROW(result->poll(cx), TaskCancelled);
}

TEST(TaskTest, DroppedHandlesKeepTheSubtreeAndCleanupInTheJoin) {
  EventLoop      loop;
  WaitScope      wait(loop);
  auto           gate  = async<void>();
  bool           child = false;
  _::TaskCleanup cleanup;
  auto           parent = task::spawn([&] {
    return task::scope([&](task::Scope group) {
      group.spawn([&, group] {
        group.spawn([&] {
          cleanup.begin();
          return std::move(gate.first).then([&] { child = true; });
        });
      });
      return 42;
    });
  });
  auto           result = parent.join().into_operation();
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(timeout(0, result.wait()).await());
  gate.second.resolve();
  loop.run(RunMode::NoWait);
  EXPECT_TRUE(child);
  EXPECT_FALSE(timeout(0, result.wait()).await());
  cleanup.finish();
  EXPECT_EQ(result.wait().await(), 42);
}

#if XPP_FIBER
TEST(TaskTest, ShutdownUnwindsParkedFiberAfterSharedRunnableHasFinished) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  bool    unwound = false;
  auto    job     = runtime.spawn([&] {
    fiber([&] {
      auto never = async<void>();
      try {
        never.first.await();
      } catch (const TaskCancelled &) {
        // The deferred body still owns a worker use. The loop must be
        // available for cleanup until the parked stack has returned.
        EXPECT_NE(xEventLoopGetScheduler(xEventLoopCurrent()), nullptr);
        unwound = true;
      }
    });
    return 42;
  });
  // With one worker the next shared poll runs after the first finish.
  runtime.spawn([] {}).join().await();
  EXPECT_FALSE(job.is_finished());
  runtime.shutdown();
  EXPECT_TRUE(unwound);
  EXPECT_THROW(job.join().await(), TaskCancelled);
}

TEST(TaskTest, FactoryOutlivesASeparatelyParkedFiberOnReturnAndAbort) {
  EventLoop loop;
  WaitScope wait(loop);
  for (bool abort : {false, true}) {
    auto gate    = async<void>();
    auto value   = Arc<int>::make(7);
    auto marker  = Arc<int>::downgrade(value);
    bool unwound = false;
    auto job     = task::spawn(
      [&](Arc<int> &&) {
        fiber([&] {
          try {
            gate.first.await();
            EXPECT_FALSE(abort);
          } catch (const TaskCancelled &) {
            EXPECT_TRUE(abort);
          }
          EXPECT_FALSE(marker.is_expired());
          unwound = true;
        });
        return 42;
      },
      std::move(value));
    loop.run(RunMode::NoWait);
    EXPECT_FALSE(unwound);
    EXPECT_FALSE(marker.is_expired());
    if (abort) {
      job.abort();
      EXPECT_THROW(job.join().await(), TaskCancelled);
    } else {
      gate.second.resolve();
      EXPECT_EQ(job.join().await(), 42);
    }
    EXPECT_TRUE(unwound);
    EXPECT_TRUE(marker.is_expired());
  }
}

TEST(TaskTest, AbortUnwindsFiberAndReleasesItsCapturesBeforeJoin) {
  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  std::promise<void> entered;
  std::atomic<bool>  unwound{false};
  task::Local<int>   id;
  auto               parent = runtime.executor().spawn([&] {
    return id.with(23, [&] {
      return fiber([&] {
        auto never = async<void>();
        entered.set_value();
        try {
          never.first.await();
        } catch (const TaskCancelled &) {
          EXPECT_EQ(id.get().unwrap(), 23);
          unwound.store(true);
          throw;
        }
      });
    });
  });
  entered.get_future().wait();
  parent.abort();
  EXPECT_THROW(parent.join().await(), TaskCancelled);
  EXPECT_TRUE(unwound.load());
}
#endif

} // namespace
} // namespace xpp
