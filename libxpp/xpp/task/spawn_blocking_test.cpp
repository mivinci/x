/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <chrono>
#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

#include <xpp/arc.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/task.h>
#include <xpp/test.h>

namespace xpp {
namespace {

constexpr unsigned                  kTimeoutMs = 5000;
constexpr std::chrono::milliseconds kTimeout(kTimeoutMs);

class SpawnBlockingTest : public xpp::test::Fixture {
protected:
  EventLoop loop;
  WaitScope scope{loop};
};

struct HeldWorker {
  explicit HeldWorker(Runtime &runtime)
      : job(runtime.spawn_blocking(hold, std::move(entered), release.get_future())) {}

  static bool hold(std::promise<void> entered, std::future<void> gate) {
    EXPECT_FALSE(task::is_cancelled());
    entered.set_value();
    EXPECT_EQ(gate.wait_for(2 * kTimeout), std::future_status::ready);
    return task::is_cancelled();
  }

  bool running() {
    return started.wait_for(kTimeout) == std::future_status::ready && !job.is_finished();
  }

  std::promise<void> entered;
  std::future<void>  started = entered.get_future();
  // Abandoning the promise on an early assertion wakes the worker before runtime teardown.
  std::promise<void>     release;
  task::JoinHandle<bool> job;
};

template <class T> void expect_error(const task::JoinHandle<T> &job, AsyncError expected) {
  auto result = timeout(kTimeoutMs, job.join().into_result()).await();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap().is_err());
  EXPECT_EQ(result.unwrap().unwrap_err(), expected);
}

void expect_value(Promise<int> pending, int expected) {
  auto result = timeout(kTimeoutMs, std::move(pending).into_result()).await();
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap().is_ok());
  EXPECT_EQ(result.unwrap().unwrap(), expected);
}

void unexpected_job() {
  ADD_FAILURE() << "Rejected or cancelled job ran";
}

TEST_F(SpawnBlockingTest, MovesCallableArgumentsAndResultWithDefaultLimits) {
  struct Add {
    Own<int> delta;
    Own<int> operator()(Own<int> value, int extra) {
      *value += *delta + extra;
      return value;
    }
  };
  auto runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  Own<int>                   input(new int(37));
  auto                      *original = input.get();
  task::JoinHandle<Own<int>> job =
    runtime.spawn_blocking(Add{Own<int>(new int(3))}, std::move(input), 2);
  EXPECT_FALSE(input);
  auto result = job.join().into_result().await();
  ASSERT_TRUE(result.is_ok());
  ASSERT_EQ(result.unwrap().get(), original);
  EXPECT_EQ(*result.unwrap(), 42);
}

TEST_F(SpawnBlockingTest, CallerDrivenRuntimeJoinsVoidWorkOffTheCallerThread) {
  std::thread::id        worker;
  auto                   runtime = Runtime::builder().build().expect("runtime setup");
  task::JoinHandle<void> job =
    runtime.spawn_blocking([&worker] { worker = std::this_thread::get_id(); });
  auto done = runtime.block_on([&job] { return job.join().into_result(); });
  ASSERT_TRUE(done.is_ok());
  EXPECT_NE(worker, std::thread::id());
  EXPECT_NE(worker, std::this_thread::get_id());

  auto result =
    runtime.block_on([] { return xpp::spawn_blocking([] { return 21; }).join().into_result(); });
  EXPECT_EQ(result.unwrap_or(-1), 21);
}

TEST_F(SpawnBlockingTest, DefaultBlockingLimitFollowsTheFinalWorkerCount) {
  auto runtime = Runtime::builder().workers(1).blocking_queue_capacity(1).workers(2).build();
  ASSERT_TRUE(runtime);
  HeldWorker first(*runtime);
  ASSERT_TRUE(first.running());
  HeldWorker second(*runtime);
  ASSERT_TRUE(second.running());
  auto queued   = runtime->spawn_blocking([] { return 17; });
  auto rejected = runtime->spawn_blocking([] { return 23; });
  expect_error(rejected, AsyncError::WorkPoolFull);
  first.release.set_value();
  second.release.set_value();
  expect_value(queued.join(), 17);
}

TEST_F(SpawnBlockingTest, ScopeJoinsBlockingChildWithArguments) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    root = runtime.spawn([] {
    return task::scope([](task::Scope group) {
      task::JoinHandle<int> job = group.spawn_blocking([](int n) { return n * 2; }, 21);
      return job.join();
    });
  });
  expect_value(root.join(), 42);
}

#if XPP_HAS_COROUTINES
TEST_F(SpawnBlockingTest, AwaitReturnsToTheSubmittingLoop) {
  auto runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  auto    result = runtime.block_on([]() -> Promise<int> {
    auto owner = Executor::current();
    auto value = co_await xpp::spawn_blocking([owner] {
      EXPECT_FALSE(owner.is_current());
      return 41;
    });
    EXPECT_TRUE(owner.is_current());
    co_return value + 1;
  });
  EXPECT_EQ(result, 42);
}
#endif

#if XPP_HAS_EXCEPTIONS
TEST_F(SpawnBlockingTest, RejectsNestedBlockingWaits) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    job = runtime.spawn_blocking([&] {
    EXPECT_THROW(resolve(1).await(), BlockingAwaitError);
    EXPECT_THROW(runtime.block_on([] {}), BlockingAwaitError);
  });
  job.join().await();
}

TEST_F(SpawnBlockingTest, PreservesUserExceptionsAndReusesTheWorker) {
  struct Failure {};
  auto runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  auto    failed = runtime.spawn_blocking([]() -> int { throw Failure{}; });
  EXPECT_THROW(failed.join().into_result().await(), Failure);
  EXPECT_TRUE(runtime.spawn_blocking([] {}).join().into_result().await().is_ok());
}

TEST_F(SpawnBlockingTest, DetachedChildFailureReachesTheEnclosingScope) {
  struct Failure {};
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    parent = runtime.spawn([] {
    return task::scope([](task::Scope group) {
      group.spawn_blocking([] { throw Failure{}; }).detach();
      return 7;
    });
  });
  EXPECT_THROW(parent.join().await(), Failure);
}
#endif

TEST_F(SpawnBlockingTest, QueuedCancelAndAbortEachFreeTheOnlySlotBeforeJoin) {
  auto runtime =
    Runtime::builder().workers(3).blocking_threads(1).blocking_queue_capacity(1).build().expect(
      "runtime setup");
  HeldWorker worker(runtime);
  ASSERT_TRUE(worker.running());

  auto first = runtime.spawn_blocking(unexpected_job);
  expect_error(runtime.spawn_blocking(unexpected_job), AsyncError::WorkPoolFull);
  first.cancel();
  auto second = runtime.spawn_blocking(unexpected_job);
  first.cancel();
  first.abort();
  EXPECT_FALSE(second.is_finished());
  second.abort();
  auto replacement = runtime.spawn_blocking([] { return 42; });
  second.abort();
  second.cancel();

  expect_error(first, AsyncError::Cancelled);
  expect_error(second, AsyncError::Cancelled);
  expect_error(runtime.spawn_blocking(unexpected_job), AsyncError::WorkPoolFull);
  EXPECT_FALSE(replacement.is_finished());
  worker.release.set_value();
  EXPECT_FALSE(worker.job.join().into_result().await().unwrap_or(true));
  expect_value(replacement.join(), 42);
}

TEST_F(SpawnBlockingTest, DroppedJobStaysQueuedWhileAsyncWorkerUsesTheSamePool) {
  auto runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  HeldWorker worker(runtime);
  ASSERT_TRUE(worker.running());

  auto ran  = Arc<std::promise<void>>::make();
  auto done = ran->get_future();
  runtime.spawn_blocking([ran] { ran->set_value(); });
  auto overflow = runtime.spawn([] { return xpp::spawn_blocking(unexpected_job).join(); });
  expect_error(overflow, AsyncError::WorkPoolFull);
  EXPECT_EQ(done.wait_for(std::chrono::milliseconds::zero()), std::future_status::timeout);

  worker.release.set_value();
  EXPECT_EQ(done.wait_for(kTimeout), std::future_status::ready);
}

TEST_F(SpawnBlockingTest, QueuedCaptureCanReuseTheSlotDuringWithdrawal) {
  struct Replace {
    Runtime      &runtime;
    Promise<int> &result;
    ~Replace() {
      result = runtime.spawn_blocking([] { return 42; }).join();
    }
  };
  Promise<int> replacement;
  auto         runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  HeldWorker   worker(runtime);
  ASSERT_TRUE(worker.running());
  auto queued = runtime.spawn_blocking([](Own<Replace>) { unexpected_job(); },
                                       Own<Replace>(new Replace{runtime, replacement}));
  queued.cancel();
  ASSERT_TRUE(replacement);
  worker.release.set_value();
  expect_value(std::move(replacement), 42);
  expect_error(queued, AsyncError::Cancelled);
}

TEST_F(SpawnBlockingTest, SaturatedRuntimeLeavesOtherPoolsAvailable) {
  auto runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  HeldWorker worker(runtime);
  ASSERT_TRUE(worker.running());
  auto queued = runtime.spawn_blocking([] {});
  expect_value(runtime.spawn([] { return 6; }).join(), 6);

  auto other =
    Runtime::builder().workers(3).blocking_threads(1).blocking_queue_capacity(64).build().expect(
      "runtime setup");
  EXPECT_EQ(other.executors().len(), 3u);
  auto peer = other.spawn([] {
    task::JoinHandle<int> job = xpp::spawn_blocking([](int n) { return n + 1; }, 41);
    return job.join();
  });
  expect_value(peer.join(), 42);
  WorkPool pool(1, 1);
  expect_value(pool.submit([] { return 7; }), 7);
  expect_value(work([] { return 8; }), 8);
  EXPECT_FALSE(queued.is_finished());
  worker.release.set_value();
  EXPECT_TRUE(queued.join().into_result().await().is_ok());
}

TEST_F(SpawnBlockingTest, RunningCancelLetsTheFunctionReturnItsOwnResult) {
  auto runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  HeldWorker worker(runtime);
  ASSERT_TRUE(worker.running());
  worker.job.cancel();
  EXPECT_FALSE(worker.job.is_finished());
  worker.release.set_value();
  EXPECT_TRUE(worker.job.join().into_result().await().unwrap_or(false));
}

TEST_F(SpawnBlockingTest, RunningAbortWaitsForReturnThenDiscardsTheValue) {
  auto runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  HeldWorker worker(runtime);
  ASSERT_TRUE(worker.running());
  worker.job.abort();
  EXPECT_FALSE(worker.job.is_finished());
  ASSERT_FALSE(timeout(0, worker.job.join().into_result()).await());
  worker.release.set_value();
  expect_error(worker.job, AsyncError::Cancelled);
}

TEST_F(SpawnBlockingTest, ShutdownClosesAdmissionAndCancelsQueuedWork) {
  auto unused = Runtime::builder().workers(1).build().expect("runtime setup");
  unused.shutdown();
  expect_error(unused.spawn_blocking(unexpected_job), AsyncError::ExecutorClosed);

  auto runtime =
    Runtime::builder().workers(1).blocking_queue_capacity(1).build().expect("runtime setup");
  HeldWorker worker(runtime);
  ASSERT_TRUE(worker.running());
  auto queued = runtime.spawn_blocking(unexpected_job);
  runtime.request_stop();
  expect_error(queued, AsyncError::Cancelled);
  expect_error(runtime.spawn_blocking(unexpected_job), AsyncError::ExecutorClosed);
  worker.release.set_value();
  runtime.shutdown();
  expect_error(runtime.spawn_blocking(unexpected_job), AsyncError::ExecutorClosed);
}

} // namespace
} // namespace xpp
