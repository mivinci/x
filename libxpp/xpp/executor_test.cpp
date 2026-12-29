/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */
#ifndef _WIN32
#include <poll.h>
#endif

#include <array>
#include <atomic>
#include <cstdint>
#include <future>
#include <initializer_list>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/fiber.h>
#include <xpp/own.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/sys/mutex.h>
#include <xpp/timer.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

#include <x/base/log.h>

namespace xpp {
namespace {

TEST(ExecutorTest, CurrentDefersAndBindsToLoop) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      executor = Executor::current();
  EXPECT_TRUE(executor.is_current());
  bool called = false;
  auto task   = executor.spawn([&] {
    called = true;
    return after(1).then([] { return 42; });
  });
  EXPECT_FALSE(called);
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), 0);
  EXPECT_EQ(task.join().await(), 42);
  EXPECT_TRUE(called);
  {
    EventLoop other;
    WaitScope inner(other);
    EXPECT_FALSE(executor.is_current());
  }
  EXPECT_TRUE(executor.is_current());
}

TEST(ExecutorTest, PendingLocalResultRequiresItsOwnerLoopAndCanBeRetried) {
  EventLoop    loop;
  Promise<int> result;
  bool         ran = false;
  {
    WaitScope scope(loop);
    result = Executor::current()
               .spawn([&] {
                 ran = true;
                 return 41;
               })
               .join();
  }
  EXPECT_THROW(result.await(), BlockingAwaitError);
  ASSERT_TRUE(result);
  {
    EventLoop other;
    WaitScope scope(other);
    EXPECT_THROW(result.await(), BlockingAwaitError);
  }
  ASSERT_TRUE(result);
  EXPECT_FALSE(ran);
  WaitScope scope(loop);
  EXPECT_EQ(result.await(), 41);
  EXPECT_TRUE(ran);
}

TEST(ExecutorTest, CompletedLocalResultNeedsNoLoop) {
  EventLoop    loop;
  Promise<int> result;
  {
    WaitScope scope(loop);
    result = spawn([] { return 42; }).join();
    loop.run();
  }
  EXPECT_EQ(result.await(), 42);
}

struct LocalValue {
  explicit LocalValue(std::atomic<unsigned> &destroyed)
      : owner(std::this_thread::get_id()), destroyed(destroyed) {}
  ~LocalValue() {
    EXPECT_EQ(owner, std::this_thread::get_id());
    ++destroyed;
  }
  std::thread::id        owner;
  std::atomic<unsigned> &destroyed;
};

TEST(ExecutorTest, OnlyPinnedConsumersOnTheProducingLoopCanTakeLocalValues) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner = runtime.executor();
  auto    job   = owner.spawn([] { return Option<Rc<int>>(Rc<int>::make(42)); });
  owner.spawn([] {}).join().await();
  ASSERT_TRUE(job.is_finished());
  EXPECT_THROW(job.join().await(), std::logic_error);

  auto take = [&] {
    EXPECT_TRUE(owner.is_current());
    return job.join().then([](Option<Rc<int>> result) { return *result.take(); });
  };
  // Even a single-worker pool treats an unpinned consumer as migratable.
  EXPECT_THROW(runtime.spawn(take).join().await(), std::logic_error);
  EXPECT_EQ(owner.spawn(take).join().await(), 42);
  EXPECT_THROW(owner.spawn(take).join().await(), std::logic_error);
}

TEST(ExecutorTest, RemoteFinalCleanupAndAbandonmentReleaseLocalValuesOnTheOwner) {
  std::atomic<unsigned> destroyed{0};
  auto                  runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto                  owner = runtime.executor();
  auto                  peer  = runtime.executor();
  for (bool abort : {false, true}) {
    _::TaskCleanup cleanup;
    auto           job = owner.spawn([&] {
      cleanup.begin();
      return Rc<LocalValue>::make(destroyed);
    });
    owner.spawn([] {}).join().await();
    ASSERT_FALSE(job.is_finished());
    if (abort)
      job.abort();
    else
      job.detach();
    peer.spawn([&] { cleanup.finish(); }).join().await();
    owner.spawn([] {}).join().await();
    if (abort) EXPECT_THROW(job.join().await(), TaskCancelled);
    EXPECT_EQ(destroyed.load(), abort ? 2u : 1u);
  }
}

TEST(ExecutorTest, OwnerExitInvalidatesUnreadLocalResultsBeforeLateCleanup) {
  std::atomic<unsigned> destroyed{0};
  auto                  runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto                  owner = runtime.executor();
  _::TaskCleanup        cleanup;
  auto                  unfinished = owner.spawn([&] {
    cleanup.begin();
    return Rc<LocalValue>::make(destroyed);
  });
  auto                  unread     = owner.spawn([&] { return Rc<LocalValue>::make(destroyed); });
  owner.spawn([] {}).join().await();
  runtime.shutdown();
  EXPECT_EQ(destroyed.load(), 2u);
  EXPECT_THROW(unread.join().await(), TaskCancelled);
  EXPECT_FALSE(unfinished.is_finished());
  cleanup.finish();
  EXPECT_THROW(unfinished.join().await(), TaskCancelled);
  EXPECT_EQ(destroyed.load(), 2u);
}

TEST(ExecutorTest, DroppingALockResultOnAnotherThreadUnlocksOnTheOwner) {
  sys::Mutex<int> mutex(7);
  auto            runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto            owner = runtime.executor();
  auto            guard = owner.spawn([&] { return mutex.lock(); });
  owner.spawn([] {}).join().await();
  EXPECT_FALSE(mutex.try_lock());
  EXPECT_THROW(guard.join().await(), std::logic_error);
  guard.detach();
  owner.spawn([] {}).join().await();
  auto acquired = mutex.try_lock();
  ASSERT_TRUE(acquired);
  EXPECT_EQ(*acquired.unwrap(), 7);
}

TEST(ExecutorTest, BoundChildrenPropagateThroughChainsAndReleaseLosingBranches) {
  EventLoop    loop;
  Promise<int> chained, racing;
  {
    WaitScope scope(loop);
    chained = spawn([] { return 41; }).join().then([](int n) { return n + 1; });
    racing  = spawn([] { return 0; }).join();
  }
  EXPECT_THROW(chained.await(), BlockingAwaitError);
  ASSERT_TRUE(chained);
  {
    EventLoop other;
    WaitScope scope(other);
    auto      winner = race(std::move(racing), resolve(7)).then([](int value) {
      return after(0).then([value] { return value; });
    });
    EXPECT_EQ(winner.await(), 7);
  }
  WaitScope scope(loop);
  EXPECT_EQ(chained.await(), 42);
}

TEST(ExecutorTest, RaceOnlyNeedsOneRunnableBranch) {
  EventLoop    first, second;
  Promise<int> a, b, c;
  {
    WaitScope scope(first);
    a = spawn([] { return 1; }).join();
    b = spawn([] { return 2; }).join();
    c = spawn([] { return 3; }).join();
  }
  WaitScope scope(second);
  auto      winner = race(std::move(a), after(0).then([] { return 42; }));
  EXPECT_EQ(winner.await(), 42);
  auto stalled = race(std::move(b), std::move(c));
  EXPECT_THROW(stalled.await(), BlockingAwaitError);
  ASSERT_TRUE(stalled);
  WaitScope drive(first);
  EXPECT_EQ(stalled.await(), 2);
}

TEST(ExecutorTest, RacePreservesOtherRequiredChildrenAndRetryProgress) {
  EventLoop    first, second;
  Promise<int> required, optional;
  {
    WaitScope scope(first);
    required = spawn([] { return 1; }).join();
    optional = spawn([] { return 2; }).join();
  }
  int       calls = 0;
  WaitScope scope(second);
  auto      result = all(std::move(required), resolve().then([&] { return ++calls; }),
                         race(std::move(optional), resolve(3)));
  EXPECT_THROW(result.await(), BlockingAwaitError);
  ASSERT_TRUE(result);
  EXPECT_EQ(calls, 1);
  WaitScope drive(first);
  EXPECT_EQ(result.await(), xpp::make_tuple(1, 1, 3));
  EXPECT_EQ(calls, 1);
}

TEST(ExecutorTest, TaskCanObserveAnotherLoopDrivenByTheSameThread) {
  EventLoop    first, second;
  Promise<int> result, observer;
  {
    WaitScope scope(first);
    result = spawn([] { return 42; }).join();
  }
  {
    WaitScope scope(second);
    observer = spawn_local([&] { return std::move(result); }).join();
    second.run(RunMode::NoWait);
  }
  {
    WaitScope scope(first);
    first.run();
  }
  WaitScope scope(second);
  EXPECT_EQ(observer.await(), 42);
}

#if XPP_FIBER
TEST(ExecutorTest, SuspendedFiberResultRequiresItsOwnerLoop) {
  EventLoop    loop;
  Promise<int> result;
  {
    WaitScope scope(loop);
    result = fiber([] {
      after(0).await();
      return 42;
    });
  }
  EXPECT_THROW(result.await(), BlockingAwaitError);
  ASSERT_TRUE(result);
  WaitScope scope(loop);
  EXPECT_EQ(result.await(), 42);
}
#endif

TEST(ExecutorTest, BusyReadyQueueGivesPostsAndTimersATurn) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      executor = Executor::current();
  struct Progress {
    int tasks = 0;
    int post  = -1;
    int timer = -1;
  } progress;
  executor.spawn([&] {
    ASSERT_EQ(xEventLoopPost(
                loop.handle(),
                [](void *arg) {
                  auto &p = *static_cast<Progress *>(arg);
                  p.post  = p.tasks;
                },
                &progress),
              xErrno_Ok);
    ASSERT_NE(xTimerStart(
                [](void *arg) {
                  auto &p = *static_cast<Progress *>(arg);
                  p.timer = p.tasks;
                },
                &progress, nullptr, 0, 0),
              nullptr);
  });
  for (int i = 0; i < 257; ++i)
    executor.spawn([&] { ++progress.tasks; });
  executor.spawn([] {}).join().await();
  EXPECT_EQ(progress.tasks, 257);
  // The task that installed the post and timer already used one of the
  // 16 slots. Both callbacks must run before a second batch can start.
  EXPECT_GE(progress.post, 0);
  EXPECT_LT(progress.post, 16);
  EXPECT_GE(progress.timer, 0);
  EXPECT_LT(progress.timer, 16);
}

TEST(ExecutorTest, LastReadyTaskAtPollBoundaryReturnsWithoutAnotherWake) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      executor = Executor::current();
  Timer     guard(2000, 0, [] { ADD_FAILURE() << "wait slept after completing the last task"; });
  for (int i = 0; i < 15; ++i)
    executor.spawn([] {});
  EXPECT_EQ(executor.spawn([] { return 42; }).join().await(), 42);
}

#ifndef _WIN32
TEST(ExecutorTest, LocalSubmissionSignalsExternalPoller) {
  EventLoop loop;
  WaitScope scope(loop);
  pollfd    fd{xEventLoopFd(loop.handle()), POLLIN, 0};
  if (fd.fd < 0) GTEST_SKIP() << "backend has no pollable descriptor";
  auto task = Executor::current().spawn([] { return 42; });
  EXPECT_EQ(poll(&fd, 1, 1000), 1);
  EXPECT_NE(fd.revents & POLLIN, 0);
  loop.run(RunMode::NoWait);
  EXPECT_EQ(task.join().await(), 42);
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
}
#endif

TEST(ExecutorTest, LateRemoteWakeAndAbortAfterCloseAreHarmless) {
  auto gate = xpp::async<int>();
  auto task = [&] {
    EventLoop loop;
    WaitScope scope(loop);
    auto      pending = Executor::current().spawn([&] { return std::move(gate.first); });
    loop.run(RunMode::NoWait);
    return pending;
  }();
  std::thread late([&] {
    gate.second.resolve(42);
    task.abort();
  });
  late.join();
  EXPECT_THROW(task.join().await(), TaskCancelled);
}

TEST(ExecutorTest, ClosedLoopRejectsAndCancelsBothKindsOfTask) {
  Promise<int> queued, waiting;
  auto         executor = [&] {
    EventLoop loop;
    WaitScope scope(loop);
    auto      owner = Executor::current();
    waiting = owner.spawn([] { return after(60000).then([] { return 1; }); }).join();
    loop.run(RunMode::NoWait);
    queued = owner.spawn([] { return 2; }).join();
    return owner;
  }();
  EXPECT_TRUE(executor.is_closed());
  EXPECT_THROW(waiting.await(), TaskCancelled);
  EXPECT_THROW(queued.await(), TaskCancelled);
  EXPECT_THROW(executor.spawn([] {}).join().await(), ExecutorClosed);
}

TEST(ExecutorTest, LateCleanupCannotRecreateScheduler) {
  EventLoop outer;
  WaitScope scope(outer);
  bool      cleaned = false;
  {
    EventLoop inner;
    WaitScope binding(inner);
    auto      owner = Executor::current();
    EXPECT_FALSE(owner.is_closed());
    auto cleanup = [](void *context, void *) {
      *static_cast<bool *>(context) = true;
      // Work cleanup runs after the scheduler and timer heap are gone.
      EXPECT_THROW(Executor::current(), ExecutorClosed);
      EXPECT_THROW(spawn([] {}), ExecutorClosed);
      EXPECT_THROW(after(0), ExecutorClosed);
      EXPECT_THROW(resolve().await(), BlockingAwaitError);
    };
    ASSERT_NE(xWorkSubmit(
                nullptr, [](void *) -> void * { return nullptr; }, nullptr, cleanup, &cleaned),
              nullptr);
  }
  EXPECT_TRUE(cleaned);
  EXPECT_EQ(EventLoop::current(), outer.handle());
  EXPECT_EQ(spawn([] { return 7; }).join().await(), 7);
}

TEST(ExecutorTest, AbortBeforeFirstPollAndAfterSuspension) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      executor = Executor::current();
  auto      first    = executor.spawn([] { ADD_FAILURE() << "cancelled task ran"; });
  first.abort();
  first.abort();
  EXPECT_THROW(first.join().await(), TaskCancelled);
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
  auto         token   = Arc<int>::make(3);
  ArcWeak<int> watch   = Arc<int>::downgrade(token);
  auto         pending = executor.spawn([](Arc<int> &&) { return after(60000); }, std::move(token));
  loop.run(RunMode::NoWait);
  auto result = pending.join();
  pending.abort();
  EXPECT_THROW(result.await(), TaskCancelled);
  EXPECT_TRUE(watch.is_expired());
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);
}

TEST(ExecutorTest, MovedFromAbortAndEmptyCallableResult) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      owner    = Executor::current();
  auto      original = owner.spawn([] { return 42; });
  auto      task     = std::move(original);
  original.abort();
  EXPECT_EQ(task.join().await(), 42);

  auto empty = owner.spawn([] { return Promise<void>(); });
  EXPECT_THROW(empty.join().await(), std::logic_error);
}

TEST(ExecutorTest, NestedRunDefersAbortUntilActivePollReturns) {
  EventLoop               loop;
  WaitScope               scope(loop);
  auto                    gate   = xpp::async<void>();
  task::JoinHandle<void> *handle = nullptr;
  auto                    task   = Executor::current().spawn([&] {
    handle->abort();
    loop.run(RunMode::NoWait);
    EXPECT_TRUE(gate.second.is_pending());
    return std::move(gate.first);
  });
  handle                         = &task;
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(gate.second.is_pending());
  gate.second.resolve();
  EXPECT_THROW(task.join().await(), TaskCancelled);
}

TEST(ExecutorTest, HandlesLargeAndOverAlignedCallables) {
  EventLoop            loop;
  WaitScope            scope(loop);
  auto                 executor = Executor::current();
  std::array<int, 512> capture{};
  capture.back() = 71;
  auto task      = executor.spawn([capture] { return capture.back(); });
  EXPECT_EQ(task.join().await(), 71);
  task.abort();
  EXPECT_EQ(xEventLoopNextTimeout(loop.handle()), -1);

  struct alignas(64) Aligned {
    bool operator()() const {
      return reinterpret_cast<uintptr_t>(this) % alignof(Aligned) == 0;
    }
  };
  EXPECT_TRUE(executor.spawn(Aligned{}).join().await());
}

TEST(ExecutorTest, MoveOnlyCallableStaysAliveUntilItsArcResultIsPublished) {
  struct Job {
    Own<int>          input;
    Promise<Arc<int>> operator()() {
      return after(1).then([this] { return Arc<int>::make(*input); });
    }
  };
  EventLoop loop;
  WaitScope scope(loop);
  Job       job{Own<int>(new int(42))};
  auto      task = Executor::current().spawn(std::move(job));
  EXPECT_FALSE(job.input);
  auto value = task.join().await();
  EXPECT_EQ(*value, 42);
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    remote = runtime.spawn(Job{Own<int>(new int(17))});
  auto    result = remote.join().await();
  EXPECT_EQ(*result, 17);
}

TEST(ExecutorTest, FailedResultMoveSettlesThePromise) {
  struct Payload {
    Payload() = default;
    Payload(Payload &&) {
      throw std::logic_error("result move");
    }
  };
  auto pending = xpp::async<Payload>();
  pending.second.resolve(Payload{});
  EXPECT_FALSE(pending.second.is_pending());
  EXPECT_THROW(pending.first.await(), std::logic_error);
}

TEST(ExecutorTest, RemoteSubmissionAndNestedLocalSpawnStayOnOwner) {
  auto       runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto       a      = runtime.executor();
  auto       b      = runtime.executor();
  auto       first  = a.spawn([a] {
    EXPECT_TRUE(a.is_current());
    return xpp::spawn_local([a] {
             return after(1).then([a] {
               EXPECT_TRUE(a.is_current());
               return std::this_thread::get_id();
             });
           })
      .join();
  });
  auto       second = b.spawn([] { return std::this_thread::get_id(); });
  const auto owner  = first.join().await();
  EXPECT_NE(owner, second.join().await());
  EXPECT_NE(owner, std::this_thread::get_id());
  EXPECT_EQ(owner, a.spawn([] { return std::this_thread::get_id(); }).join().await());
  EXPECT_FALSE(a.is_current());
}

TEST(ExecutorTest, ExecutorSnapshotPreservesOrderAndRoundRobinAcrossThreads) {
  Vec<Executor> handles;
  {
    auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
    auto    first = runtime.executor();
    handles       = runtime.executors();
    ASSERT_EQ(handles.len(), 2u);
    auto check = [&runtime](size_t index) {
      auto snapshot = runtime.executors();
      ASSERT_EQ(snapshot.len(), 2u);
      EXPECT_TRUE(snapshot[index].is_current());
      EXPECT_FALSE(snapshot[1 - index].is_current());
    };
    auto a = first.spawn(check, 0u);
    auto b = runtime.executor().spawn(check, 1u);
    a.join().await();
    b.join().await();
    EXPECT_TRUE(runtime.executor().spawn([&] { return handles[0].is_current(); }).join().await());
  }
  for (const auto &handle : handles) {
    EXPECT_TRUE(handle.is_closed());
    EXPECT_THROW(handle.spawn([] {}).join().await(), ExecutorClosed);
  }
}

TEST(ExecutorTest, RemoteJoinWakesLoopAndPropagatesFailure) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto task  = runtime.spawn([] { return after(2).then([] { return Own<int>(new int(17)); }); });
  auto value = task.join().await();
  ASSERT_TRUE(value);
  EXPECT_EQ(*value, 17);
  auto failed = runtime.spawn([]() -> int { throw std::logic_error("task failed"); });
  EXPECT_THROW(failed.join().await(), std::logic_error);
  auto empty = runtime.spawn([] { return Promise<int>(); });
  EXPECT_THROW(empty.join().await(), std::logic_error);
  EXPECT_EQ(runtime.spawn([] { return 9; }).join().await(), 9);
}

TEST(ExecutorTest, DropDetachesAndCopiesLvalueCallable) {
  auto              runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  std::promise<int> signal;
  auto              done = signal.get_future();
  {
    auto fn = [&signal] { signal.set_value(42); };
    runtime.spawn(fn);
  }
  EXPECT_EQ(done.get(), 42);
}

TEST(ExecutorTest, BlockingAwaitErrorPropagatesThroughJoin) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    task = runtime.spawn([] { return resolve(42).await(); });
  EXPECT_THROW(task.join().await(), BlockingAwaitError);
  EXPECT_EQ(runtime.spawn([] { return resolve(7); }).join().await(), 7);
}

TEST(ExecutorTest, StandaloneTimerFailureIsReportedAndWorkerKeepsRunning) {
  int     reports = 0;
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    task = runtime.spawn([&reports] {
    xLogSetCallback([](const char *, const char *, void *arg) { ++*static_cast<int *>(arg); },
                    &reports);
    auto done   = xpp::async<void>();
    auto signal = Arc<PromiseResolver<void>>::make(std::move(done.second));
    auto timer  = Arc<Timer>::make(0, 0, [signal] {
      signal->resolve();
      resolve().await();
    });
    return done.first.then([timer] { xLogSetCallback(nullptr, nullptr); });
  });
  task.join().await();
  EXPECT_EQ(reports, 1);
  EXPECT_EQ(runtime.spawn([] { return 42; }).join().await(), 42);
}

TEST(ExecutorTest, AbortWakesPendingTask) {
  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  std::promise<void> entered;
  auto               ready = entered.get_future();
  auto               task  = runtime.spawn([&] {
    auto never = xpp::async<void>();
    entered.set_value();
    return std::move(never.first);
  });
  ready.get();
  task.abort();
  EXPECT_THROW(task.join().await(), TaskCancelled);
  EXPECT_EQ(runtime.spawn([] { return 1; }).join().await(), 1);
}

TEST(ExecutorTest, ShutdownReleasesPendingChainOnItsOwner) {
  auto               runtime  = Runtime::builder().workers(1).build().expect("runtime setup");
  auto               executor = runtime.executor();
  std::promise<void> entered;
  auto               ready = entered.get_future();
  std::thread::id    entered_on, released_on;
  auto               task = executor.spawn([&] {
    entered_on = std::this_thread::get_id();
    struct Guard {
      std::thread::id &released;
      explicit Guard(std::thread::id &released) : released(released) {}
      ~Guard() {
        released = std::this_thread::get_id();
      }
    };
    auto guard = Arc<Guard>::make(released_on);
    auto never = xpp::async<void>();
    entered.set_value();
    return never.first.then([guard] {});
  });
  ready.get();
  runtime.shutdown();
  EXPECT_THROW(task.join().await(), TaskCancelled);
  EXPECT_EQ(entered_on, released_on);
  EXPECT_TRUE(executor.is_closed());
  EXPECT_THROW(executor.spawn([] {}).join().await(), ExecutorClosed);
}

TEST(ExecutorTest, WorkerCanRequestShutdown) {
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    task = runtime.spawn([&] {
    runtime.shutdown();
    return 5;
  });
  EXPECT_EQ(task.join().await(), 5);
  runtime.shutdown();
  EXPECT_THROW(runtime.spawn([] {}).join().await(), ExecutorClosed);
}

TEST(ExecutorTest, ConcurrentSubmissionAndShutdownSettleEveryJoin) {
  for (int round = 0; round < 5; ++round) {
    auto             runtime = Runtime::builder().workers(2).build().expect("runtime setup");
    std::atomic<int> started{0};
    Vec<std::thread> submitters;
    for (int i = 0; i < 4; ++i) {
      submitters.push(std::thread([&] {
        Vec<Promise<int>> results;
        for (int n = 0; n < 128; ++n) {
          results.push(runtime.spawn([n] { return n; }).join());
          if (n == 15) ++started;
        }
        for (int n = 0; n < 128; ++n) {
          try {
            EXPECT_EQ(results[n].await(), n);
          } catch (const TaskCancelled &) {
          } catch (const ExecutorClosed &) {}
        }
      }));
    }
    while (started.load() < 4)
      std::this_thread::yield();
    std::thread stop([&] { runtime.shutdown(); });
    runtime.shutdown();
    stop.join();
    for (auto &thread : submitters)
      thread.join();
  }
}

#if XPP_FIBER
TEST(ExecutorTest, ShutdownUnwindsParkedFiberBeforeReleasingCaptures) {
  auto               runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  std::promise<void> entered;
  ArcWeak<int>       capture;
  auto               owner = runtime.executor();
  auto               task  = owner.spawn([&] {
    auto value = Arc<int>::make(17);
    capture    = Arc<int>::downgrade(value);
    return fiber([&entered, value] {
      auto never = xpp::async<void>();
      entered.set_value();
      never.first.await();
      return *value;
    });
  });
  entered.get_future().wait();
  runtime.shutdown();
  EXPECT_THROW(task.join().await(), TaskCancelled);
  EXPECT_TRUE(capture.is_expired());
}

TEST(ExecutorTest, FiberJoinAcrossLoops) {
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    first  = runtime.executor();
  auto    second = runtime.executor();
  auto    task   = first.spawn([=] {
    return fiber([=] {
      int value = second.spawn([] { return 42; }).join().await();
      EXPECT_TRUE(first.is_current());
      return value;
    });
  });
  EXPECT_EQ(task.join().await(), 42);
}
#endif

} // namespace
} // namespace xpp
