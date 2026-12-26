/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <chrono>
#include <future>
#include <memory>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/task/work_pool.h>

namespace xpp {
namespace {

constexpr std::chrono::seconds kTimeout(5);

struct HeldWorker {
  explicit HeldWorker(WorkPool &pool) {
    auto entered = std::make_shared<std::promise<void>>();
    auto done    = std::make_shared<std::promise<bool>>();
    auto gate    = release.get_future().share();
    started      = entered->get_future();
    finished     = done->get_future();
    job          = pool.submit([entered, gate, done] {
      entered->set_value();
      auto status = gate.wait_for(2 * kTimeout);
      done->set_value(status == std::future_status::ready);
    });
  }

  bool drop_on_another_thread(Promise<void> pending) {
    dropped = std::async(std::launch::async, [](Promise<void> p) { p = {}; }, std::move(pending));
    return dropped.wait_for(kTimeout) == std::future_status::ready;
  }

  bool finish() {
    release.set_value();
    return finished.wait_for(kTimeout) == std::future_status::ready && finished.get();
  }

  Promise<void>     job;
  std::future<void> started;
  std::future<bool> finished;
  std::future<void> dropped;
  // On early return, abandoning this promise wakes the worker before the async drop joins.
  std::promise<void> release;
};

TEST(WorkPoolCancelTest, CrossThreadDropReleasesQueuedCaptureAndSlotImmediately) {
  WorkPool   pool(1, 1);
  HeldWorker worker(pool);
  ASSERT_EQ(worker.started.wait_for(kTimeout), std::future_status::ready);

  auto               value   = std::make_shared<int>(42);
  std::weak_ptr<int> capture = value;
  auto queued = pool.submit([value] { ADD_FAILURE() << "Cancelled job ran with " << *value; });
  value.reset();
  ASSERT_FALSE(capture.expired());

  ASSERT_TRUE(worker.drop_on_another_thread(std::move(queued)));
  EXPECT_TRUE(capture.expired());

  auto ran         = std::make_shared<std::promise<void>>();
  auto ready       = ran->get_future();
  auto replacement = pool.submit([ran] { ran->set_value(); });
  EXPECT_TRUE(worker.finish());
  EXPECT_EQ(ready.wait_for(kTimeout), std::future_status::ready);
}

TEST(WorkPoolCancelTest, DropReturnsWhileRunningJobCanStillFinish) {
  WorkPool   pool(1, 1);
  HeldWorker worker(pool);
  ASSERT_EQ(worker.started.wait_for(kTimeout), std::future_status::ready);

  ASSERT_TRUE(worker.drop_on_another_thread(std::move(worker.job)));
  EXPECT_EQ(worker.finished.wait_for(std::chrono::seconds::zero()), std::future_status::timeout);
  EXPECT_TRUE(worker.finish());
}

TEST(WorkPoolCancelTest, RequestStopCancelsOnlyQueuedWorkWithoutALoop) {
  // Keep the pool and its teardown inside the timed task in case cleanup deadlocks.
  std::packaged_task<void()> check([] {
    WorkPool   pool(1, 1);
    HeldWorker worker(pool);
    ASSERT_EQ(worker.started.wait_for(kTimeout), std::future_status::ready);

    std::shared_ptr<void> on_drop(nullptr, [&pool](void *) { pool.request_stop(); });
    std::weak_ptr<void>   capture = on_drop;
    auto                  queued = pool.submit([on_drop] { ADD_FAILURE() << "Cancelled job ran"; });
    on_drop.reset();
    ASSERT_FALSE(capture.expired());

    pool.request_stop();
    EXPECT_TRUE(capture.expired());
    pool.request_stop();
    auto rejected = pool.submit([] { ADD_FAILURE() << "Rejected job ran"; });
    EXPECT_THROW(timeout(0, std::move(queued)).await(), TaskCancelled);
    EXPECT_THROW(timeout(0, std::move(rejected)).await(), ExecutorClosed);

    ASSERT_TRUE(worker.finish());
    EXPECT_NO_THROW(worker.job.await());
  });

  auto        done = check.get_future();
  std::thread runner(std::move(check));
  if (done.wait_for(kTimeout) != std::future_status::ready) {
    runner.detach();
    FAIL() << "Timed out stopping the pool or awaiting its jobs";
  }
  runner.join();
  done.get();
}

TEST(WorkPoolCancelTest, StopCallbackCanReleaseLastPoolOwner) {
  auto       pool = std::make_shared<WorkPool>(1, 2);
  HeldWorker worker(*pool);
  ASSERT_EQ(worker.started.wait_for(kTimeout), std::future_status::ready);

  std::shared_ptr<void> on_drop(nullptr, [&pool](void *) { pool.reset(); });
  auto                  first  = pool->submit([on_drop] { ADD_FAILURE() << "Stopped job ran"; });
  auto                  second = pool->submit([] { ADD_FAILURE() << "Stopped job ran"; });
  on_drop.reset();
  pool->request_stop();

  EXPECT_FALSE(pool);
  EXPECT_THROW(first.await(), TaskCancelled);
  EXPECT_THROW(second.await(), TaskCancelled);
  EXPECT_TRUE(worker.finish());
  EXPECT_NO_THROW(worker.job.await());
}

TEST(WorkPoolCancelTest, WorkerCanReleaseLastPoolOwner) {
  auto                    pool  = std::make_shared<WorkPool>(1, 1);
  std::weak_ptr<WorkPool> owner = pool;
  std::promise<void>      release;
  auto                    gate     = release.get_future().share();
  auto                    done     = std::make_shared<std::promise<bool>>();
  auto                    finished = done->get_future();
  auto                    job      = pool->submit([pool, owner, gate, done]() mutable {
    if (gate.wait_for(kTimeout) != std::future_status::ready) return;
    pool.reset();
    done->set_value(owner.expired());
  });

  pool.reset();
  release.set_value();
  ASSERT_EQ(finished.wait_for(kTimeout), std::future_status::ready);
  EXPECT_TRUE(finished.get());
}

} // namespace
} // namespace xpp
