/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <future>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/fiber.h>
#include <xpp/own.h>
#include <xpp/sync/mutex.h>
#include <xpp/task.h>

#include <x/base/log.h>

namespace xpp {
namespace {

struct Exhaust : _::PromiseNode<int> {
  Option<int> poll(const PromiseContext &cx) override {
    while (cx.remaining_budget())
      cx.consume_budget();
    return none;
  }
};

TEST(TaskBudgetTest, RuntimeSharesCreditAcrossImmediatePollsAndResetsItOnYield) {
  struct Repeating : _::PromiseNode<unsigned> {
    Option<unsigned> poll(const PromiseContext &cx) override {
      switch (stage) {
      case Start:
        // The first dispatch can be a single blocking step on an idle worker.
        stage = Repeat;
        cx.reschedule();
        break;
      case Repeat:
        if (!polls) initial = cx.remaining_budget();
        EXPECT_EQ(cx.remaining_budget(), initial - polls);
        EXPECT_TRUE(cx.consume_budget());
        if (++polls == 8) stage = Exhaust;
        cx.waker().wake();
        break;
      case Exhaust:
        EXPECT_EQ(cx.remaining_budget(), initial);
        while (cx.remaining_budget())
          cx.consume_budget();
        stage = Yield;
        cx.waker().wake();
        break;
      case Yield:
        EXPECT_EQ(cx.remaining_budget(), initial);
        EXPECT_TRUE(cx.consume_budget());
        stage = Done;
        cx.reschedule();
        break;
      case Done:
        return cx.remaining_budget();
      }
      return none;
    }
    enum {
      Start,
      Repeat,
      Exhaust,
      Yield,
      Done
    } stage          = Start;
    unsigned initial = 0, polls = 0;
  };

  Runtime runtime(1);
  auto    job = runtime.spawn([] { return _::make_pending<unsigned, Repeating>(nullptr); });
  EXPECT_EQ(job.join().await(), PromiseContext().remaining_budget());
}

TEST(TaskBudgetTest, RaceResumesAtTheFirstUnpolledBranch) {
  auto work = race(_::make_pending<int, Exhaust>(nullptr), resolve(42));
  EXPECT_EQ(work.await(), 42);
}

struct ScanState {
  int                  polls = 0;
  bool                 ready = false;
  Option<PromiseWaker> wake;
};

struct Sleeper : _::PromiseNode<int> {
  explicit Sleeper(ScanState &state) : state(state) {}
  Option<int> poll(const PromiseContext &cx) override {
    ++state.polls;
    if (state.ready) return 1;
    state.wake = cx.waker();
    return none;
  }
  ScanState &state;
};

template <size_t... I> Promise<int> large_race(ScanState *states, _::IndexSequence<I...>) {
  return race(_::make_pending<int, Sleeper>(nullptr, states[I])...);
}

TEST(TaskBudgetTest, SlicedScanRevisitsAnEarlyWakeAndSleepsAfterAnIdleSweep) {
  EventLoop loop;
  WaitScope wait(loop);
  ScanState states[129];
  auto      work  = _::_extract_node(large_race(states, _::MakeIndexSequence<129>::Type{}));
  int       wakes = 0;
  auto      waker =
    PromiseWaker::create_with_wake_cb([](void *arg) { ++*static_cast<int *>(arg); }, &wakes);
  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  EXPECT_EQ(states[127].polls, 1);
  EXPECT_EQ(states[128].polls, 0);
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 1);
  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 1);
  EXPECT_EQ(states[128].polls, 1);

  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  states[0].ready = true;
  states[0].wake.unwrap().wake();
  loop.run(RunMode::NoWait);
  int before = wakes;
  ASSERT_FALSE(work->poll(PromiseContext(waker)));
  loop.run(RunMode::NoWait);
  EXPECT_GT(wakes, before);
  EXPECT_EQ(work->poll(PromiseContext(waker)).unwrap(), 1);
}

TEST(TaskBudgetTest, PendingAndGrantedLockOperationsChargeOnlyOnDelivery) {
  sync::Mutex<int> mutex(7);
  auto             held = mutex.try_lock();
  auto             lock = _::_extract_node(mutex.lock());
  PromiseContext   cx;
  unsigned         initial = cx.remaining_budget();
  ASSERT_FALSE(lock->poll(cx));
  EXPECT_EQ(cx.remaining_budget(), initial);
  held = none;
  while (cx.remaining_budget())
    cx.consume_budget();
  ASSERT_FALSE(lock->poll(cx));
  EXPECT_FALSE(mutex.try_lock());
  PromiseContext next;
  EXPECT_TRUE(lock->poll(next));
  EXPECT_EQ(next.remaining_budget(), initial - 1);
}

#if XPP_HAS_COROUTINES
TEST(TaskBudgetTest, CoroutineAndExplicitCheckpointsShareOneTurn) {
  EventLoop loop;
  WaitScope wait(loop);
  int       steps    = 0;
  auto      job      = task::spawn([&]() -> Promise<void> {
    for (int i = 0; i < 300; ++i) {
      if (i % 2)
        co_await task::consume_budget();
      else
        co_await resolve();
      ++steps;
    }
  });
  auto      snapshot = task::spawn([&] { return steps; });
  EXPECT_EQ(snapshot.join().await(), 128);
  job.join().await();
  EXPECT_EQ(steps, 300);
}
#endif

TEST(TaskTest, PassesOwnedArgumentsAndKeepsTheFactoryAlive) {
  struct Factory {
    int          factor;
    Promise<int> operator()(Own<int> value, int extra) {
      int n = *value;
      return task::yield_now().then([this, n, extra] { return factor * n + extra; });
    }
  };
  Runtime  runtime(2);
  Own<int> value(new int(8));
  auto     job = runtime.spawn(Factory{5}, std::move(value), 2);
  EXPECT_FALSE(value);
  EXPECT_EQ(job.join().await(), 42);
  EXPECT_EQ(runtime.executor().spawn(Factory{3}, Own<int>(new int(5)), 1).join().await(), 16);
}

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
    _::TaskCleanup   cleanup;
    JoinHandle<int> *handle = nullptr;
    auto             job    = task::spawn([&] {
      cleanup.begin();
      if (abort_in_poll) std::thread([&] { handle->abort(); }).join();
      return 43;
    });
    handle                  = &job;
    auto result             = job.join().into_operation();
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

TEST(TaskTest, JoinSetIsolatesFailuresWithinEachSubtree) {
  Runtime            runtime(2);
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

TEST(TaskTest, GroupAbortAlsoStopsAttachedSetEntries) {
  EventLoop            loop;
  WaitScope            wait(loop);
  auto                 gate = async<int>();
  Option<JoinSet<int>> jobs;
  auto                 result = task::scope([&](task::Scope group) {
    jobs = JoinSet<int>(group);
    jobs.unwrap().spawn_local([&] { return std::move(gate.first); });
    group.spawn([group] { group.abort(); });
    return after(60000);
  });
  EXPECT_THROW(result.await(), TaskCancelled);
  EXPECT_FALSE(gate.second.is_pending());
  EXPECT_THROW(jobs.unwrap().join_next().await(), TaskCancelled);
  EXPECT_TRUE(jobs.unwrap().empty());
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

TEST(TaskTest, AttachedJoinSetInheritsBindingsAndIsolatesFaults) {
  EventLoop            loop;
  WaitScope            wait(loop);
  task::Local<int>     key;
  Option<JoinSet<int>> attached;
  JoinSet<int>         independent;
  auto                 result = key.with(17, [&] {
    return task::scope([&](task::Scope group) {
      attached = JoinSet<int>(group);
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

TEST(TaskTest, DeadlineCoversBodyAndDescendantsAndZeroSkipsFactory) {
  EventLoop loop;
  WaitScope wait(loop);
  bool      called = false;
  EXPECT_FALSE(task::scope_for(0, [&](task::Scope) { called = true; }).await());
  EXPECT_FALSE(called);
  EXPECT_EQ(task::scope_for(UINT64_MAX, [](task::Scope) { return 7; }).await().unwrap(), 7);
  EXPECT_TRUE(task::scope_for(10000, [](task::Scope) {}).await());
  auto never  = async<int>();
  auto result = task::scope_for(2, [&](task::Scope group) {
    group.spawn([&] { return std::move(never.first); });
    return 8;
  });
  EXPECT_FALSE(result.await());
  EXPECT_FALSE(never.second.is_pending());
  EXPECT_FALSE(task::scope_for(2, [](task::Scope) {
                 return task::scope_for(60000, [](task::Scope) { return after(60000); });
               }).await());
}

TEST(TaskTest, DeadlineAllowsCooperativeCleanupBeforeAbortingStragglers) {
  EventLoop loop;
  WaitScope wait(loop);
  bool      cleaned = false;
  auto      never   = async<void>();
  auto      result  = task::scope_for(
    2,
    [&](task::Scope group) {
      group.spawn([&] { return std::move(never.first); });
      return task::cancelled().then(
        [&] { return task::yield_now().then([&] { cleaned = true; }); });
    },
    50);
  EXPECT_FALSE(result.await());
  EXPECT_TRUE(cleaned);
  EXPECT_FALSE(never.second.is_pending());
}

TEST(TaskTest, FirstFaultIsPreservedWhenCleanupOutlastsTheDeadline) {
  EventLoop loop;
  WaitScope wait(loop);
  auto      result = task::scope_for(
    30,
    [](task::Scope group) {
      group.spawn([] { return task::cancelled().then([] { return after(60); }); });
      group.spawn([] { throw std::underflow_error("first"); });
    },
    1000);
  EXPECT_THROW(result.await(), std::underflow_error);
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

// The real loop owns the alarms. Move the tree's clock past their deadlines
// without first letting the timer backend run.
class TaskDeadlineTest : public ::testing::Test {
protected:
  EventLoop                    loop;
  WaitScope                    wait{loop};
  _::TaskOptions               options;
  static std::atomic<uint64_t> now;
  static constexpr uint64_t    deadline = 60000ULL * 1000000;

  TaskDeadlineTest() {
    now                = 0;
    options.scope      = true;
    options.timeout_ms = 60000;
    options.clock.now  = [] { return now.load(); };
  }

  template <class F>
  auto submit(F fn) -> decltype(_::submit(_::LoopState::get(loop.handle()), lazy(std::move(fn)),
                                          options)) {
    return _::submit(_::LoopState::get(loop.handle()), lazy(std::move(fn)), options);
  }
};

std::atomic<uint64_t> TaskDeadlineTest::now{0};

TEST_F(TaskDeadlineTest, LastAcknowledgementSelectsSuccessOrTimeoutAtTheExactBoundary) {
  for (int offset = -1; offset <= 1; ++offset) {
    now = 0;
    _::TaskCleanup cleanup;
    auto           job = submit([&] {
      cleanup.begin();
      return 41;
    });
    loop.run(RunMode::NoWait);
    now = deadline + offset;
    std::thread done([&] { cleanup.finish(); });
    done.join();
    now = deadline + 1000;
    if (offset < 0) {
      EXPECT_EQ(job.join().await(), 41);
    } else {
      EXPECT_THROW(job.join().await(), _::ScopeExpired);
    }
  }
}

TEST_F(TaskDeadlineTest, FaultBeforeDeadlineSurvivesSlowCleanupAndLateTimer) {
  for (int offset = -1; offset <= 1; ++offset) {
    now = 0;
    _::TaskCleanup cleanup;
    auto           job = submit([&] {
      cleanup.begin();
      now = deadline + offset;
      throw std::range_error("operation");
    });
    loop.run(RunMode::NoWait);
    now = deadline + 1000;
    cleanup.finish();
    if (offset < 0) {
      EXPECT_THROW(job.join().await(), std::range_error);
    } else {
      EXPECT_THROW(job.join().await(), _::ScopeExpired);
    }
  }
}

TEST_F(TaskDeadlineTest, QueuedDescendantCannotStartAfterInheritedDeadlineEvenWithGrace) {
  options.grace_ms = 60000;
  bool invoked     = false;
  auto job         = submit([&] {
    _::TaskOptions child;
    child.parent = _::TaskContext::current_task();
    _::submit_current(lazy([&] { invoked = true; }), child);
    now = deadline;
  });
  EXPECT_THROW(job.join().await(), _::ScopeExpired);
  EXPECT_FALSE(invoked);
}

TEST_F(TaskDeadlineTest, ActiveWorkGetsOnlyTheUnexpiredPartOfGrace) {
  options.grace_ms = 60000;
  for (int offset = -1; offset <= 1; ++offset) {
    now          = 0;
    bool cleaned = false;
    auto job     = submit([&] {
      now = 2 * deadline + offset;
      return task::yield_now().then([&] {
        EXPECT_TRUE(task::is_cancelled());
        cleaned = true;
      });
    });
    EXPECT_THROW(job.join().await(), _::ScopeExpired);
    EXPECT_EQ(cleaned, offset < 0);
  }
}

TEST_F(TaskDeadlineTest, RegistrationFailureRejectsTheScopeAndSkipsItsFactory) {
  options.clock.start = [](xTimerFunc, void *, xTimerFunc, uint64_t, uint64_t) -> xTimer {
    return nullptr;
  };
  bool invoked = false;
  auto job     = submit([&] { invoked = true; });
  EXPECT_THROW(job.join().await(), std::bad_alloc);
  EXPECT_FALSE(invoked);
  EXPECT_EQ(task::spawn([] { return 19; }).join().await(), 19);
}

TEST(TaskTest, LocalBindingsAreBranchScopedAndInheritedAtSubmission) {
  EventLoop        loop;
  WaitScope        wait(loop);
  task::Local<int> id;
  auto             gate      = async<void>();
  int              inherited = 0;
  bool             detached  = false;
  auto             parent    = task::spawn([&] {
    return task::scope([&](task::Scope group) {
      return id.with(7, [&, group] {
        group.spawn(
          [&] { return std::move(gate.first).then([&] { inherited = id.get().unwrap(); }); });
        task::spawn([&] { detached = !id.get(); }).detach();
        return all(id.with(
                     9, [&] { return task::yield_now().then([&] { return id.get().unwrap(); }); }),
                                  id.with(
                     10, [&] { return task::yield_now().then([&] { return id.get().unwrap(); }); }))
          .then([&](std::tuple<int, int> values) {
            EXPECT_EQ(id.get().unwrap(), 7);
            return std::get<0>(values) + std::get<1>(values);
          });
      });
    });
  });
  loop.run(RunMode::NoWait);
  EXPECT_FALSE(id.get());
  EXPECT_TRUE(detached);
  gate.second.resolve();
  EXPECT_EQ(parent.join().await(), 19);
  EXPECT_EQ(inherited, 7);
}

TEST(TaskTest, LocalBytesFreezeTheBoundSlice) {
  task::Local<Bytes> payload;
  Vec<uint8_t>       input;
  input.push(1);
  input.push(2);
  auto *alias = input.data();
  auto  bytes = Bytes::from(std::move(input));
  auto  bound = payload.with(bytes, [&] { return payload.get().unwrap(); });
  alias[0]    = 8;
  EXPECT_EQ(bound.await().data()[0], 1);
  EXPECT_FALSE(payload.get());
}

#if XPP_FIBER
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
  Runtime            runtime(1);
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
