/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstdint>
#include <new>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/context.h>
#include <xpp/promise/core.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/sync/semaphore.h>
#include <xpp/task/join_set.h>
#include <xpp/task/scope.h>
#include <xpp/task/state.h>
#include <xpp/test/runtime.h>

namespace xpp {
namespace {

TEST(JoinSetTest, PublishesInCompletionOrderAndAcceptsMoreWork) {
  EventLoop          loop;
  WaitScope          scope(loop);
  task::JoinSet<int> jobs;
  EXPECT_FALSE(jobs.join_next().await());
  auto slow = async<int>();
  jobs.spawn([&] { return std::move(slow.first); });
  jobs.spawn([] { return 2; });
  loop.run(RunMode::NoWait);
  slow.second.resolve(1);
  loop.run(RunMode::NoWait);
  EXPECT_EQ(jobs.size(), 2u);
  EXPECT_EQ(jobs.join_next().await().unwrap(), 2);
  jobs.spawn([] { return 3; });
  EXPECT_EQ(jobs.join_next().await().unwrap(), 1);
  EXPECT_EQ(jobs.join_next().await().unwrap(), 3);
  EXPECT_TRUE(jobs.empty());
}

TEST(JoinSetTest, OlderBatchPrecedesNewCompletionsThroughAbort) {
  test::Runtime      runtime;
  task::JoinSet<int> jobs;
  for (int i = 0; i < 3; ++i)
    jobs.spawn_local([i] { return i; });
  runtime.run_until_idle();
  EXPECT_EQ(jobs.join_next().await().unwrap(), 0);

  // Two entries are already on the consumer side when the next batch arrives.
  jobs.spawn_local([] { return 3; });
  jobs.spawn_local([] { return 4; });
  runtime.run_until_idle();
  jobs.spawn_local([] { return 5; });
  jobs.abort_all();
  runtime.run_until_idle();
  for (int i = 1; i < 5; ++i)
    EXPECT_EQ(jobs.join_next().await().unwrap(), i);
  EXPECT_THROW(jobs.join_next().await(), TaskCancelled);
  EXPECT_TRUE(jobs.empty());
}

TEST(JoinSetTest, SharedProducersPublishEachJobOnceWhileTheConsumerRefills) {
  // Separate pools guarantee that two workers publish to the same set.
  auto               first  = Runtime::builder().workers(1).build().expect("runtime setup");
  auto               second = Runtime::builder().workers(1).build().expect("runtime setup");
  task::JoinSet<int> jobs;
  const int          kCount       = 256;
  const int          kWindow      = 16;
  bool               seen[kCount] = {};
  auto submit = [&](int id) { jobs.spawn_on(id % 2 ? first : second, [id] { return id; }); };
  for (int i = 0; i < kWindow; ++i)
    submit(i);
  for (int i = 0; i < kCount; ++i) {
    auto next = jobs.join_next().await();
    ASSERT_TRUE(next);
    int id = next.unwrap();
    ASSERT_GE(id, 0);
    ASSERT_LT(id, kCount);
    EXPECT_FALSE(seen[id]) << id;
    seen[id] = true;
    if (i + kWindow < kCount) submit(i + kWindow);
  }
  ASSERT_TRUE(jobs.empty());
  EXPECT_FALSE(jobs.join_next().await());
}

TEST(JoinSetTest, CancelledNextDoesNotLoseAResultOrAbortItsProducer) {
  EventLoop          loop;
  WaitScope          scope(loop);
  task::JoinSet<int> jobs;
  auto               signal = async<int>();
  jobs.spawn([&] { return std::move(signal.first); });
  EXPECT_FALSE(timeout(1, jobs.join_next()).await());
  EXPECT_TRUE(signal.second.is_pending());
  signal.second.resolve(12);
  EXPECT_EQ(jobs.join_next().await().unwrap(), 12);
}

TEST(JoinSetTest, ReplacedAndDroppedWakersCanObserveTheSet) {
  EventLoop          loop;
  WaitScope          scope(loop);
  task::JoinSet<int> jobs;
  jobs.spawn([] { return 7; });
  struct Observer {
    task::JoinSet<int> &jobs;
    int                 releases;
  } observer{jobs, 0};
  auto next = _::_extract_node(jobs.join_next());
  for (int i = 0; i < 2; ++i) {
    auto wake = PromiseWaker::create();
    wake.attach_wake_arg(
      &observer, [](void *) {},
      [](void *arg) {
        auto &current = *static_cast<Observer *>(arg);
        EXPECT_EQ(current.jobs.size(), 1u);
        ++current.releases;
      });
    PromiseContext cx(wake);
    ASSERT_FALSE(next->poll(cx));
    EXPECT_EQ(observer.releases, i);
  }
  next.reset();
  EXPECT_EQ(observer.releases, 2);
  EXPECT_EQ(jobs.join_next().await().unwrap(), 7);
}

TEST(JoinSetTest, ASecondWaitCannotStealTheFirstOne) {
  EventLoop           loop;
  WaitScope           scope(loop);
  task::JoinSet<void> jobs;
  auto                signal = async<void>();
  jobs.spawn([&] { return std::move(signal.first); });
  auto first = spawn_local([&] { return jobs.join_next(); });
  loop.run(RunMode::NoWait);
  EXPECT_THROW(jobs.join_next().await(), std::logic_error);
  signal.second.resolve();
  EXPECT_TRUE(first.join().await());
  EXPECT_FALSE(jobs.join_next().await());
}

TEST(JoinSetTest, AWaitDroppedAfterPublicationLeavesTheResultForTheNextWait) {
  test::Runtime      runtime;
  task::JoinSet<int> jobs;
  jobs.spawn_local([] { return 17; });
  // Reserve the inline slot. The other wait polls first using separate storage.
  auto           first = _::_extract_node(jobs.join_next());
  auto          *slot  = first.get();
  auto           other = _::_extract_node(jobs.join_next());
  PromiseContext cx;
  EXPECT_NE(other.get(), slot);
  ASSERT_FALSE(other->poll(cx));
  first.reset();
  auto next = _::_extract_node(jobs.join_next());
  EXPECT_EQ(next.get(), slot);
  runtime.run_until_idle();
  EXPECT_THROW(next->poll(cx), std::logic_error);
  other.reset();
  EXPECT_EQ(next->poll(cx).unwrap().unwrap(), 17);
  EXPECT_TRUE(jobs.empty());
}

TEST(JoinSetTest, AFailedTaskConsumesOnlyItsEntry) {
  EventLoop          loop;
  WaitScope          scope(loop);
  task::JoinSet<int> jobs;
  jobs.spawn([]() -> int { throw std::domain_error("bad request"); });
  jobs.spawn([] { return Promise<int>(); });
  jobs.spawn([] { return 7; });
  EXPECT_THROW(jobs.join_next().await(), std::domain_error);
  EXPECT_THROW(jobs.join_next().await(), std::logic_error);
  EXPECT_EQ(jobs.join_next().then([](Option<int> n) { return n.unwrap(); }).await(), 7);
  EXPECT_TRUE(jobs.empty());
}

TEST(JoinSetTest, FailedMoveAtPublicationCompletesExactlyOnce) {
  struct Payload {
    explicit Payload(bool &fail) : fail(fail) {}
    Payload(Payload &&other) : fail(other.fail) {
      if (fail) throw std::domain_error("publish");
    }
    bool &fail;
  };

  test::Runtime          runtime;
  _::TaskCleanup         cleanup;
  bool                   fail = false;
  task::JoinSet<Payload> jobs;
  jobs.spawn_local([&] {
    cleanup.begin();
    return Payload(fail);
  });
  runtime.run_until_idle();
  fail = true;
  cleanup.finish();
  fail = false;
  EXPECT_THROW(jobs.join_next().await(), std::domain_error);
  EXPECT_FALSE(jobs.join_next().await());
}

TEST(JoinSetTest, ThrowingWakeCannotRepublishOrLoseAnEntry) {
  EventLoop          loop;
  WaitScope          scope(loop);
  task::JoinSet<int> jobs;
  jobs.spawn_local([] { return 42; });
  bool posted = false;
  auto wake   = PromiseWaker::create_with_wake_cb([](void *) {}, &posted);
  wake.attach_wake_arg(
    &posted,
    [](void *arg) {
      if (*static_cast<bool *>(arg)) throw std::domain_error("post");
    },
    [](void *) {});
  auto           next = _::_extract_node(jobs.join_next());
  PromiseContext cx(wake);
  ASSERT_FALSE(next->poll(cx));
  posted = true;
  EXPECT_THROW(loop.run(RunMode::NoWait), std::domain_error);
  EXPECT_EQ(next->poll(cx).unwrap().unwrap(), 42);
  EXPECT_TRUE(jobs.empty());
}

TEST(JoinSetTest, FailedConstructionAndRejectedSubmissionLeaveNoOrphanedEntry) {
  struct Job {
    Job() = default;
    Job(Job &&) {
      throw std::bad_alloc();
    }
    int operator()() const {
      return 0;
    }
  };

  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  task::JoinSet<int> jobs;
  EXPECT_THROW(jobs.spawn_on(runtime, Job()), std::bad_alloc);
  EXPECT_TRUE(jobs.empty());
  jobs.spawn_on(runtime, [] { return 7; });
  EXPECT_EQ(jobs.join_next().await().unwrap(), 7);
  runtime.shutdown();

  auto owner = Arc<int>::make(42);
  jobs.spawn_on(runtime, [owner] { return *owner; });
  EXPECT_EQ(owner.strong_count(), 1);
  EXPECT_EQ(jobs.size(), 1u);
  EXPECT_THROW(jobs.join_next().await(), ExecutorClosed);
  EXPECT_FALSE(jobs.join_next().await());
}

TEST(JoinSetTest, AbortBeforeStartAndAfterSuspensionRetainsCompletions) {
  EventLoop           loop;
  WaitScope           scope(loop);
  task::JoinSet<void> jobs;
  bool                started = false;
  jobs.spawn([] {});
  jobs.spawn([] { return after(60000); });
  loop.run(RunMode::NoWait);
  jobs.spawn([&] { started = true; });
  jobs.abort_all();
  jobs.abort_all();
  EXPECT_TRUE(jobs.join_next().await());
  EXPECT_THROW(jobs.join_next().await(), TaskCancelled);
  EXPECT_THROW(jobs.join_next().await(), TaskCancelled);
  EXPECT_FALSE(started);
  jobs.spawn([] {});
  EXPECT_TRUE(jobs.join_next().await());
}

TEST(JoinSetTest, DroppingSharedJobsReleasesUnreadResultsAndAbortsPendingWork) {
  auto            runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  sync::Semaphore limit(1);
  auto            owner     = Arc<int>::make(42);
  auto            returning = async<void>();
  auto            started   = async<void>();
  auto            pending   = async<Arc<int>>();
  {
    task::JoinSet<Arc<int>> jobs;
    jobs.spawn_on(runtime, [&] {
      returning.second.resolve();
      return owner;
    });
    returning.first.await();
    // The sole worker must publish the first result before starting this job.
    jobs.spawn_on(runtime, [&] {
      return limit.with_permit([&] {
        started.second.resolve();
        return std::move(pending.first);
      });
    });
    started.first.await();
    EXPECT_EQ(owner.strong_count(), 2u);
    EXPECT_TRUE(pending.second.is_pending());
  }
  // The permit is returned after cancellation drops the pending operation.
  limit.acquire().await();
  EXPECT_FALSE(pending.second.is_pending());
  runtime.shutdown();
  EXPECT_EQ(owner.strong_count(), 1u);
}

TEST(JoinSetTest, LastWaitReleasesBothBatchesBeforeLateCleanupFinishes) {
  test::Runtime  runtime;
  _::TaskCleanup cleanup;
  auto           ready = Arc<int>::make(7);
  auto           late  = Arc<int>::make(8);
  {
    Promise<Option<Arc<int>>> wait;
    {
      task::JoinSet<Arc<int>> jobs;
      jobs.spawn_local([&] { return ready; });
      jobs.spawn_local([&] { return ready; });
      runtime.run_until_idle();
      EXPECT_TRUE(jobs.join_next().await());
      jobs.spawn_local([&] { return ready; });
      jobs.spawn_local([&] {
        cleanup.begin();
        return late;
      });
      runtime.run_until_idle();
      wait = jobs.join_next();
    }
    EXPECT_EQ(ready.strong_count(), 3u);
  }
  EXPECT_EQ(ready.strong_count(), 1u);
  EXPECT_EQ(late.strong_count(), 2u);
  cleanup.finish();
  EXPECT_EQ(late.strong_count(), 1u);
}

TEST(JoinSetTest, AbortingSharedSubtreeWaitsForCleanupRegisteredBeforeTheScope) {
  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  _::TaskCleanup     cleanup;
  auto               started = async<void>();
  auto               child   = async<void>();
  Promise<void>      child_exit;
  task::JoinSet<int> jobs;
  jobs.spawn_on(runtime, [&] {
    cleanup.begin();
    return task::scope([&](task::Scope group) {
      auto handle = group.spawn([&] {
        started.second.resolve();
        return std::move(child.first);
      });
      child_exit  = handle.join();
      return 7;
    });
  });
  started.first.await();
  jobs.abort_all();
  EXPECT_THROW(child_exit.await(), TaskCancelled);
  EXPECT_FALSE(child.second.is_pending());
  EXPECT_FALSE(timeout(0, jobs.join_next()).await());
  cleanup.finish();
  EXPECT_THROW(jobs.join_next().await(), TaskCancelled);
  EXPECT_TRUE(jobs.empty());
}

TEST(JoinSetTest, DroppingParentCancelsChildrenAndReturnsPermits) {
  test::Runtime   runtime;
  sync::Semaphore limit(1);
  auto            pending = async<void>();
  auto            parent  = Executor::current().spawn([&] {
    auto jobs = Arc<task::JoinSet<void>>::make();
    jobs->spawn([&] { return limit.with_permit([&] { return std::move(pending.first); }); });
    jobs->spawn([&] { return limit.with_permit([] { return after(60000); }); });
    return jobs->join_next().then([jobs](Option<Void>) {});
  });
  runtime.run_until_idle();
  EXPECT_FALSE(limit.try_acquire());
  parent.abort();
  EXPECT_THROW(parent.join().await(), TaskCancelled);
  // The first cancellation can hand the permit to the queued waiter.
  // Drain both children before observing the semaphore.
  runtime.run_until_idle();
  EXPECT_FALSE(pending.second.is_pending());
  EXPECT_EQ(limit.available_permits(), 1u);
}

TEST(JoinSetTest, MoveAssignmentAbortsOldGroupAndTransfersNewGroup) {
  EventLoop          loop;
  WaitScope          scope(loop);
  task::JoinSet<int> old;
  task::JoinSet<int> replacement;
  old.spawn([] { return 5; });
  auto outstanding = old.join_next();
  replacement.spawn([] { return 7; });
  old = std::move(replacement);
  EXPECT_THROW(outstanding.await(), TaskCancelled);
  EXPECT_EQ(old.join_next().await().unwrap(), 7);
  EXPECT_TRUE(replacement.empty());
  replacement.spawn([] { return 9; });
  EXPECT_EQ(replacement.join_next().await().unwrap(), 9);
}

TEST(JoinSetTest, UnreadResultCanInspectTheSetDuringReplacementAndDestruction) {
  struct Observer {
    task::JoinSet<Own<Observer>> &jobs;
    int                          &drops;

    ~Observer() {
      EXPECT_TRUE(jobs.empty());
      jobs.abort_all();
      if (++drops == 2) {
        jobs.spawn_local([] {
          ADD_FAILURE() << "a job submitted during destruction escaped cancellation";
          return Own<Observer>();
        });
      }
    }
  };
  test::Runtime runtime;
  int           drops = 0;
  {
    task::JoinSet<Own<Observer>> jobs;
    auto                         make = [&] { return Own<Observer>(new Observer{jobs, drops}); };
    jobs.spawn_local(make);
    runtime.run_until_idle();
    jobs = task::JoinSet<Own<Observer>>();
    EXPECT_EQ(drops, 1);
    jobs.spawn_local(make);
    runtime.run_until_idle();
  }
  runtime.run_until_idle();
  EXPECT_EQ(drops, 2);
}

TEST(JoinSetTest, QueuesOverAlignedMoveOnlyResults) {
  struct alignas(64) Payload {
    Payload() = default;
    Payload(Payload &&other) noexcept {
      EXPECT_EQ(reinterpret_cast<uintptr_t>(&other) % alignof(Payload), 0u);
      EXPECT_EQ(reinterpret_cast<uintptr_t>(this) % alignof(Payload), 0u);
    }
  };
  EventLoop              loop;
  WaitScope              scope(loop);
  task::JoinSet<Payload> jobs;
  for (int i = 0; i < 64; ++i)
    jobs.spawn([] { return Payload(); });
  while (!jobs.empty())
    EXPECT_TRUE(jobs.join_next().await());
}

TEST(JoinSetTest, DroppingGroupsRacingWithCompletionReleasesEveryCapture) {
  auto    runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  auto    owner = Arc<int>::make(42);
  for (int i = 0; i < 32; ++i) {
    task::JoinSet<int> jobs;
    for (int j = 0; j < 32; ++j) {
      jobs.spawn_on(runtime.executor(), [owner, j] {
        if (j % 2) return resolve(*owner);
        return after(60000).then([owner] { return *owner; });
      });
    }
    EXPECT_EQ(jobs.join_next().await().unwrap(), 42);
    jobs.abort_all();
  }
  runtime.shutdown();
  EXPECT_EQ(owner.strong_count(), 1);
}

TEST(JoinSetTest, WrongLoopCanRetryAndATaskOnAnotherThreadCanWin) {
  EventLoop          owner;
  WaitScope          scope(owner);
  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  task::JoinSet<int> jobs;
  jobs.spawn([] { return 1; });
  auto pending = jobs.join_next();
  {
    EventLoop other;
    WaitScope nested(other);
    EXPECT_THROW(pending.await(), BlockingAwaitError);
    jobs.spawn_on(runtime.executor(), [] { return 2; });
    EXPECT_EQ(pending.await().unwrap(), 2);
    EXPECT_THROW(jobs.join_next().await(), BlockingAwaitError);
  }
  EXPECT_EQ(jobs.join_next().await().unwrap(), 1);
}

TEST(JoinSetTest, WrongLocalConsumerPreservesTheEntryAndClosedOwnersDoNotBlockTheQueue) {
  EventLoop              owner;
  WaitScope              scope(owner);
  task::JoinSet<Rc<int>> jobs;
  jobs.spawn_local([] { return Rc<int>::make(1); });
  owner.run(RunMode::NoWait);
  {
    EventLoop other;
    WaitScope nested(other);
    EXPECT_THROW(jobs.join_next().await(), std::logic_error);
    EXPECT_EQ(jobs.size(), 1u);
  }
  EXPECT_EQ(*jobs.join_next().await().unwrap(), 1);
  {
    EventLoop other;
    WaitScope nested(other);
    jobs.spawn_local([] { return Rc<int>::make(2); });
    other.run(RunMode::NoWait);
  }
  jobs.spawn_local([] { return Rc<int>::make(3); });
  EXPECT_THROW(jobs.join_next().await(), TaskCancelled);
  EXPECT_EQ(*jobs.join_next().await().unwrap(), 3);
  EXPECT_TRUE(jobs.empty());
}

TEST(JoinSetTest, CrossThreadCompletionsAndShutdownSettleEveryEntry) {
  auto                    runtime = Runtime::builder().workers(3).build().expect("runtime setup");
  task::JoinSet<Own<int>> jobs;
  const int               count = 300;
  for (int i = 0; i < count; ++i) {
    jobs.spawn_on(runtime.executor(), [i] { return Own<int>(new int(i)); });
  }
  int total = 0;
  while (auto value = jobs.join_next().await())
    total += *value.unwrap();
  EXPECT_EQ(total, count * (count - 1) / 2);
  jobs.spawn_on(runtime.executor(), [] { return after(60000).then([] { return Own<int>(); }); });
  runtime.shutdown();
  jobs.spawn_on(runtime.executor(), [] { return Own<int>(); });
  EXPECT_THROW(jobs.join_next().await(), TaskCancelled);
  EXPECT_THROW(jobs.join_next().await(), ExecutorClosed);
  EXPECT_TRUE(jobs.empty());
}

#if XPP_HAS_COROUTINES
TEST(JoinSetTest, CoroutineDrainsAndReleasesWorkers) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      sum = []() -> Promise<int> {
    task::JoinSet<int> jobs;
    for (int i = 1; i <= 8; ++i) {
      jobs.spawn([i]() -> Promise<int> {
        co_await after(1);
        co_return i;
      });
    }
    int total = 0;
    while (auto value = co_await jobs.join_next())
      total += value.unwrap();
    co_return total;
  };
  EXPECT_EQ(sum().await(), 36);
}
#endif

} // namespace
} // namespace xpp
