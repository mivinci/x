/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <initializer_list>
#include <stdexcept>
#include <thread>
#include <utility>

#include <xpp/arc.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/core.h>
#include <xpp/rc.h>
#include <xpp/runtime.h>
#include <xpp/sys/internal.h>
#include <xpp/task.h>
#include <xpp/test.h>
#include <xpp/vec.h>

#include <x/base/event.h>

namespace xpp {
namespace {

constexpr unsigned kTimeoutMs = 5000;

class Signal {
public:
  void set() {
    sys::_::Lock lock(mutex);
    signalled = true;
    changed.notify_all();
  }

  bool wait() {
    sys::_::Lock lock(mutex);
    return changed.wait_for(lock, std::chrono::milliseconds(kTimeoutMs), [&] { return signalled; });
  }

private:
  sys::_::Mutex               mutex;
  std::condition_variable_any changed;
  bool                        signalled = false;
};

struct Gate {
  void hold() {
    worker = std::this_thread::get_id();
    entered.set();
    EXPECT_TRUE(release.wait()) << "worker gate timed out";
  }

  std::thread::id worker;
  Signal          entered, release;
};

// Keep observations and a copy of the real task waker beyond the node's lifetime.
struct Probe {
  struct Node : _::PromiseNode<int> {
    Node(Probe &probe, int ready_on, Gate *gate) : probe(probe), ready_on(ready_on), gate(gate) {}

    ~Node() override {
      EXPECT_EQ(probe.active.load(), 0);
      probe.destroyed_on = std::this_thread::get_id();
      EXPECT_EQ(++probe.drops, 1);
    }

    Option<int> poll(const PromiseContext &cx) override {
      EXPECT_EQ(++probe.active, 1);
      int turn = ++probe.polls;
      if (turn == 1) {
        probe.first = std::this_thread::get_id();
        probe.waker = cx.waker();
        probe.started.set();
        if (gate) gate->hold();
      } else if (turn == 2) {
        probe.second = std::this_thread::get_id();
      }
      --probe.active;
      if (turn == ready_on) return 42;
      return none;
    }

    Probe &probe;
    int    ready_on;
    Gate  *gate;
  };

  Promise<int> promise(int ready_on = 2, Gate *gate = nullptr) {
    return _::make_pending<int, Node>(nullptr, *this, ready_on, gate);
  }

  void wake_repeatedly() const {
    for (int i = 0; i < 128; ++i)
      waker.unwrap().wake();
  }

  void check(int expected_polls) const {
    EXPECT_EQ(polls.load(), expected_polls);
    EXPECT_EQ(active.load(), 0);
    EXPECT_EQ(drops.load(), 1);
  }

  Signal               started;
  Option<PromiseWaker> waker;
  std::thread::id      first, second, destroyed_on;
  std::atomic<int>     polls{0}, active{0}, drops{0};
};

class RuntimeTest : public xpp::test::Fixture {
protected:
  // Only the test thread drives the fallback timers for bounded joins.
  EventLoop loop;
  WaitScope scope{loop};
};

TEST_F(RuntimeTest, BlockOnDrivesItsOwnLoopAndRestoresTheCaller) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    caller = Executor::current();
  auto    owner  = runtime.executor();
  auto    value  = runtime.block_on(
    [&](Own<int> input) {
      EXPECT_TRUE(owner.is_current());
      EXPECT_FALSE(caller.is_current());
      int n = *input;
      return task::yield_now().then([&owner, n] {
        EXPECT_TRUE(owner.is_current());
        return n + 1;
      });
    },
    Own<int>(new int(41)));
  EXPECT_EQ(value, 42);
  EXPECT_TRUE(caller.is_current());
  EXPECT_THROW(runtime.block_on([] { throw std::runtime_error("root"); }), std::runtime_error);
  EXPECT_TRUE(caller.is_current());
  auto local = runtime.block_on([] { return Rc<int>::make(17); });
  EXPECT_EQ(*local, 17);
}

TEST_F(RuntimeTest, CurrentThreadPausesIndependentWorkUntilDrivenAgain) {
  auto    runtime    = Runtime::builder().build().expect("runtime setup");
  auto    release    = xpp::async<void>();
  bool    completed  = false;
  bool    child_done = false;
  runtime.block_on([&] {
    xpp::spawn([&] { return release.first.then([&] { completed = true; }); }).detach();
    return task::scope([&](task::Scope group) {
      group.spawn_local([&] { return task::yield_now().then([&] { child_done = true; }); });
    });
  });
  EXPECT_TRUE(child_done);
  release.second.resolve();
  task::yield_now().await();
  EXPECT_FALSE(completed);
  runtime.block_on([] { return task::yield_now(); });
  EXPECT_TRUE(completed);
}

TEST_F(RuntimeTest, OneWorkerStillDrivesBackgroundTasksAndPinsTheRoot) {
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner   = runtime.executor();
  auto    release = xpp::async<int>();
  auto    job     = runtime.block_on([&] {
    EXPECT_TRUE(owner.is_current());
    return xpp::spawn_local([&] { return std::move(release.first); });
  });
  release.second.resolve(23);
  EXPECT_EQ(timeout(kTimeoutMs, job.join()).await().unwrap_or(-1), 23);
  bool entered = false;
  EXPECT_THROW(runtime.block_on([&] {
    entered = true;
    return Rc<int>::make(1);
  }),
               std::logic_error);
  EXPECT_FALSE(entered);
}

TEST_F(RuntimeTest, InvalidBlockOnIsRejectedBeforeMovingArgumentsOrSubmitting) {
  auto        local = Runtime::builder().build().expect("runtime setup");
  auto        pool  = Runtime::builder().workers(1).build().expect("runtime setup");
  Own<int>    input(new int(41));
  auto        consume = [](Own<int>) { ADD_FAILURE() << "unexpected submission"; };
  std::thread other(
    [&] { EXPECT_THROW(local.block_on(consume, std::move(input)), std::logic_error); });
  other.join();
  ASSERT_TRUE(input);
  local.block_on([&] {
    EXPECT_THROW(pool.block_on(consume, std::move(input)), BlockingAwaitError);
    EXPECT_THROW(local.block_on(consume, std::move(input)), BlockingAwaitError);
  });
  ASSERT_TRUE(input);
  local.shutdown();
  EXPECT_THROW(local.block_on(consume, std::move(input)), ExecutorClosed);
  ASSERT_TRUE(input);
  EXPECT_EQ(*input, 41);
}

void check_grace(Runtime &runtime) {
  auto owner       = runtime.executor();
  auto cooperative = runtime.spawn([owner] {
    return task::cancelled().then([owner] {
      EXPECT_TRUE(owner.is_closed());
      EXPECT_TRUE(task::is_cancelled());
      return task::yield_now().then([] { return 31; });
    });
  });
  auto stubborn    = owner.spawn([] { return after(60000); });
  auto before      = std::chrono::steady_clock::now();
  runtime.shutdown(40);
  auto elapsed = std::chrono::steady_clock::now() - before;
  EXPECT_GE(elapsed, std::chrono::milliseconds(39));
  EXPECT_LT(elapsed, std::chrono::milliseconds(kTimeoutMs));
  EXPECT_EQ(cooperative.join().await(), 31);
  EXPECT_THROW(stubborn.join().await(), TaskCancelled);
  EXPECT_THROW(owner.spawn([] {}).join().await(), ExecutorClosed);
  EXPECT_THROW(runtime.spawn([] {}).join().await(), ExecutorClosed);
}

TEST_F(RuntimeTest, ShutdownCancelsCooperativelyThenAbortsOnlyTheRemainingWork) {
  auto local = Runtime::builder().build().expect("runtime setup");
  check_grace(local);
  auto pool = Runtime::builder().workers(2).build().expect("runtime setup");
  check_grace(pool);
}

TEST_F(RuntimeTest, ConcurrentShutdownShortensTheDeadlineAndWorkersNeverSelfJoin) {
  auto    pool     = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    owner    = pool.executor();
  auto    stubborn = owner.spawn([] { return after(60000); });
  auto    shutdown = pool.spawn([&] {
    pool.shutdown(UINT64_MAX);
    return 42;
  });
  EXPECT_EQ(timeout(kTimeoutMs, shutdown.join()).await().unwrap_or(-1), 42);
  ASSERT_TRUE(owner.is_closed());
  std::thread patient([&] { pool.shutdown(60000); });
  auto        before = std::chrono::steady_clock::now();
  pool.shutdown(5);
  patient.join();
  EXPECT_LT(std::chrono::steady_clock::now() - before, std::chrono::milliseconds(kTimeoutMs));
  EXPECT_THROW(stubborn.join().await(), TaskCancelled);
}

TEST_F(RuntimeTest, ForcedStopReachesTasksAcrossShardsAfterCooperativeCancellation) {
  // Sixteen consecutive admissions cover all sixteen shards without reading
  // private runtime layout.
  constexpr unsigned         kTasks = 16;
  Probe                      probes[kTasks];
  auto runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Vec<task::JoinHandle<int>> jobs(kTasks);
  for (unsigned i = 0; i < kTasks; ++i) {
    jobs.push(runtime.spawn([&, i] {
      return task::cancelled().then([&, i] {
        EXPECT_TRUE(task::is_cancelled());
        return probes[i].promise(0);
      });
    }));
  }
  std::thread stopped([&] { runtime.shutdown(60000); });
  for (unsigned i = 0; i < kTasks; ++i) {
    const bool started = probes[i].started.wait();
    EXPECT_TRUE(started);
    if (!started) break;
  }
  runtime.request_stop();
  stopped.join();
  for (unsigned i = 0; i < kTasks; ++i) {
    EXPECT_THROW(timeout(kTimeoutMs, jobs[i].join()).await(), TaskCancelled);
    probes[i].check(1);
  }
  EXPECT_THROW(timeout(kTimeoutMs, runtime.spawn([] { return 0; }).join()).await(), ExecutorClosed);
}

TEST_F(RuntimeTest, ConcurrentExternalSubmissionAndShutdownSettleEveryJoin) {
  constexpr unsigned kSubmitters = 4, kTasks = 64;
  auto               runtime = Runtime::builder().workers(4).build().expect("runtime setup");
  Signal             ready[kSubmitters], go;
  Vec<Promise<int>>  results[kSubmitters];
  Vec<std::thread>   submitters;
  for (unsigned i = 0; i < kSubmitters; ++i) {
    submitters.push(std::thread([&, i] {
      results[i].push(runtime.spawn([] { return 17; }).join());
      ready[i].set();
      EXPECT_TRUE(go.wait());
      for (unsigned n = 0; n < kTasks; ++n)
        results[i].push(runtime.spawn([n] { return static_cast<int>(n); }).join());
    }));
  }
  for (unsigned i = 0; i < kSubmitters; ++i)
    EXPECT_TRUE(ready[i].wait());
  go.set();
  runtime.shutdown(60000);
  for (auto &thread : submitters)
    thread.join();
  for (unsigned i = 0; i < kSubmitters; ++i) {
    ASSERT_EQ(results[i].len(), kTasks + 1);
    for (size_t n = 0; n < results[i].len(); ++n) {
      try {
        auto value = timeout(kTimeoutMs, std::move(results[i][n])).await();
        ASSERT_TRUE(value) << "submitter " << i << " task " << n;
        EXPECT_EQ(value.unwrap(), n == 0 ? 17 : static_cast<int>(n - 1));
      } catch (const ExecutorClosed &) {
        EXPECT_NE(n, 0u) << "submitter " << i << " seed";
      }
    }
  }
  EXPECT_TRUE(runtime.executor().is_closed());
}

Vec<Promise<int>> submit_batch(Runtime &runtime, Executor b) {
  Vec<Promise<int>> results(64);
  for (int i = 0; i < 64; ++i) {
    results.push(runtime
                   .spawn([b, i] {
                     EXPECT_TRUE(b.is_current());
                     return i;
                   })
                   .join());
  }
  return results;
}

TEST_F(RuntimeTest, PinnedProducersGetABoundedHeadStartOnlyWithPeers) {
  for (int threads : {1, 2}) {
    Gate    start, peer;
    auto    runtime = Runtime::builder().workers(threads).build().expect("runtime setup");
    auto    owner = runtime.executor();
    if (threads == 2) {
      runtime.executor().spawn([&] { peer.hold(); });
      ASSERT_TRUE(peer.entered.wait());
    }
    owner.spawn([&] { start.hold(); });
    ASSERT_TRUE(start.entered.wait());

    // Hold every worker until the whole burst is queued. Only the owner
    // can execute these children, so the first one observes the exact
    // number of producers dispatched before the shared queue got a turn.
    auto              started = Arc<std::atomic<int>>::make(0);
    Vec<Promise<int>> results(16);
    for (int i = 0; i < 16; ++i) {
      results.push(owner
                     .spawn([&runtime, started] {
                       ++*started;
                       return runtime.spawn([started] { return started->load(); }).join();
                     })
                     .join());
    }
    start.release.set();
    auto first = timeout(kTimeoutMs, std::move(results[0])).await();
    peer.release.set();
    EXPECT_EQ(first.unwrap_or(-1), threads == 1 ? 1 : 8);
    for (size_t i = 1; i < results.len(); ++i)
      EXPECT_TRUE(timeout(kTimeoutMs, std::move(results[i])).await());
    EXPECT_EQ(started->load(), 16);
  }
}

TEST_F(RuntimeTest, RootCarriesCancellationIntoItsFirstChildOrWait) {
  for (bool shared : {false, true}) {
    for (bool before_child : {false, true}) {
      Gate    gate;
      auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
      auto    owner = runtime.executor();
      auto    body  = [&] {
        if (before_child) {
          gate.hold();
          EXPECT_TRUE(task::is_cancelled());
          return task::cancelled().then([] { return 17; });
        }
        return task::scope([&](task::Scope scope) {
          auto child = scope.spawn([&] {
            gate.entered.set();
            return task::cancelled().then([] { return 17; });
          });
          return child.join();
        });
      };
      auto job = shared ? runtime.spawn(body) : owner.spawn(body);
      ASSERT_TRUE(gate.entered.wait());
      job.cancel();
      gate.release.set();
      EXPECT_EQ(timeout(kTimeoutMs, job.join()).await().unwrap_or(-1), 17);
    }
  }
}

TEST_F(RuntimeTest, StopBeforeFirstTreeReachesSharedRootAndEscalationCancelsJoin) {
  Probe   probe;
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    job = runtime.spawn([&]() -> Promise<int> {
    // No task tree or cleanup registration exists on the root's first poll.
    runtime.shutdown(60000);
    EXPECT_TRUE(task::is_cancelled());
    return task::cancelled().then([&] { return probe.promise(); });
  });
  ASSERT_TRUE(probe.started.wait());
  runtime.request_stop();
  EXPECT_THROW(timeout(kTimeoutMs, job.join()).await(), TaskCancelled);
  probe.check(1);
}

TEST_F(RuntimeTest, StopCancelsRootAwaitingExternalCleanupAfterBodyExit) {
  for (bool shared : {false, true}) {
    for (bool promote : {false, true}) {
      _::TaskCleanup cleanup;
      auto           runtime = Runtime::builder().workers(1).build().expect("runtime setup");
      auto           owner = runtime.executor();
      auto           body  = [&] {
        cleanup.begin();
        if (promote) task::cancelled();
        return 41;
      };
      auto job = shared ? runtime.spawn(body) : owner.spawn(body);
      // Every earlier poll on this loop has returned. Only the outside
      // acknowledgement should now stand between the root and its result.
      if (shared)
        runtime.spawn([] {}).join().await();
      else
        owner.spawn([] {}).join().await();
      auto result = job.join().into_operation();
      EXPECT_FALSE(timeout(0, result.wait()).await());
      runtime.shutdown();
      EXPECT_FALSE(timeout(0, result.wait()).await());
      cleanup.finish();
      EXPECT_THROW(result.wait().await(), TaskCancelled);
    }
  }
}

TEST_F(RuntimeTest, BusyWorkerLeavesBothBatchesToPeerAndKeepsItsPost) {
  Gate              busy;
  Vec<Promise<int>> local;
  auto              post  = async<std::thread::id>();
  xEventLoop        owner = nullptr;
  auto              runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto              a       = runtime.executor();
  auto              b       = runtime.executor();
  auto              blocked = a.spawn([&, b] {
    owner = EventLoop::current();
    local = submit_batch(runtime, b);
    busy.hold();
  });
  ASSERT_TRUE(busy.entered.wait());
  ASSERT_EQ(xEventLoopPost(
              owner,
              [](void *arg) {
                static_cast<PromiseResolver<std::thread::id> *>(arg)->resolve(
                  std::this_thread::get_id());
              },
              &post.second),
            xErrno_Ok);

  // Finish the local queue before an external submission can wake an idle thief.
  for (int batch = 0; batch < 2; ++batch) {
    auto results = batch == 0 ? std::move(local) : submit_batch(runtime, b);
    ASSERT_EQ(results.len(), 64u);
    for (int i = 0; i < 64; ++i) {
      auto result = timeout(kTimeoutMs, std::move(results[i])).await();
      ASSERT_TRUE(result) << "batch " << batch << ", task " << i;
      EXPECT_EQ(result.unwrap(), i);
    }
  }
  EXPECT_TRUE(post.second.is_pending());
  busy.release.set();
  EXPECT_TRUE(timeout(kTimeoutMs, blocked.join()).await());
  auto posted = timeout(kTimeoutMs, std::move(post.first)).await();
  ASSERT_TRUE(posted);
  EXPECT_EQ(posted.unwrap(), busy.worker);
}

TEST_F(RuntimeTest, RemoteWakeMigratesOnlyTheRuntimeTask) {
  Gate             busy_a, busy_b;
  Probe            shared, directed, local;
  task::Local<int> request;
  auto             runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto             a       = runtime.executor();
  auto             b       = runtime.executor();
  auto             block_b = b.spawn([&] { busy_b.hold(); });
  ASSERT_TRUE(busy_b.entered.wait());
  auto movable = runtime.spawn([&] {
    auto bound = request.with(17, [&] {
      EXPECT_TRUE(a.is_current());
      EXPECT_EQ(request.get().unwrap_or(-1), 17);
      return shared.promise().then([&](int value) {
        EXPECT_TRUE(b.is_current());
        EXPECT_EQ(request.get().unwrap_or(-1), 17);
        return value;
      });
    });
    return bound.then([&](int value) {
      EXPECT_FALSE(request.get());
      return value;
    });
  });
  auto pinned  = a.spawn([&] { return directed.promise(); });
  auto parent  = a.spawn([&] { return task::spawn_local([&] { return local.promise(); }).join(); });
  ASSERT_TRUE(shared.started.wait());
  ASSERT_TRUE(directed.started.wait());
  ASSERT_TRUE(local.started.wait());

  // Entering another callback on A proves all three first polls returned Pending.
  auto block_a = a.spawn([&] { busy_a.hold(); });
  ASSERT_TRUE(busy_a.entered.wait());
  EXPECT_NE(busy_a.worker, busy_b.worker);
  EXPECT_NE(busy_a.worker, std::this_thread::get_id());
  EXPECT_NE(busy_b.worker, std::this_thread::get_id());
  directed.wake_repeatedly();
  local.wake_repeatedly();
  shared.wake_repeatedly();
  busy_b.release.set();
  EXPECT_TRUE(timeout(kTimeoutMs, block_b.join()).await());
  ASSERT_EQ(timeout(kTimeoutMs, movable.join()).await().unwrap_or(-1), 42);
  shared.check(2);
  EXPECT_EQ(shared.first, busy_a.worker);
  EXPECT_EQ(shared.second, busy_b.worker);
  EXPECT_EQ(shared.destroyed_on, busy_b.worker);
  EXPECT_EQ(directed.polls.load(), 1);
  EXPECT_EQ(local.polls.load(), 1);
  busy_a.release.set();
  EXPECT_TRUE(timeout(kTimeoutMs, block_a.join()).await());
  ASSERT_EQ(timeout(kTimeoutMs, pinned.join()).await().unwrap_or(-1), 42);
  ASSERT_EQ(timeout(kTimeoutMs, parent.join()).await().unwrap_or(-1), 42);
  for (auto *probe : {&directed, &local}) {
    probe->check(2);
    EXPECT_EQ(probe->first, busy_a.worker);
    EXPECT_EQ(probe->second, busy_a.worker);
    EXPECT_EQ(probe->destroyed_on, busy_a.worker);
  }
}

TEST_F(RuntimeTest, WakesAndAbortDuringPollRespectItsResult) {
  enum Outcome {
    Repoll,
    AbortPending,
    AbortReady
  };
  for (auto outcome : {Repoll, AbortPending, AbortReady}) {
    SCOPED_TRACE(outcome);
    Gate    inside;
    Probe   probe;
    auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
    auto    handle =
      runtime.spawn([&] { return probe.promise(outcome == AbortReady ? 1 : 2, &inside); });
    ASSERT_TRUE(inside.entered.wait());
    probe.wake_repeatedly();
    if (outcome != Repoll) {
      handle.abort();
      handle.abort();
    }
    // Give the other worker a turn while the first still owns the poll.
    auto peer   = runtime.spawn([] { return std::this_thread::get_id(); });
    auto worker = timeout(kTimeoutMs, peer.join()).await();
    ASSERT_TRUE(worker);
    EXPECT_NE(worker.unwrap(), inside.worker);
    EXPECT_EQ(probe.polls.load(), 1);
    EXPECT_EQ(probe.drops.load(), 0);
    inside.release.set();
    auto result = timeout(kTimeoutMs, handle.join());
    if (outcome == AbortPending) {
      EXPECT_THROW(result.await(), TaskCancelled);
    } else {
      EXPECT_EQ(result.await().unwrap_or(-1), 42);
    }
    probe.wake_repeatedly();
    handle.abort();
    runtime.shutdown();
    probe.check(outcome == Repoll ? 2 : 1);
  }
}

TEST_F(RuntimeTest, StaleWakerOutlivesTheRuntimeWithoutKeepingCapturesAlive) {
  for (bool shared : {false, true}) {
    for (bool abort : {false, true}) {
      Probe probe;
      auto  capture = Arc<int>::make(2);
      {
        auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
        auto    body = [&probe, capture] { return probe.promise(*capture); };
        auto    job =
          shared ? runtime.spawn(std::move(body)) : runtime.executor().spawn(std::move(body));
        ASSERT_TRUE(probe.started.wait());
        if (abort) {
          job.abort();
          EXPECT_THROW(timeout(kTimeoutMs, job.join()).await(), TaskCancelled);
        } else {
          probe.wake_repeatedly();
          EXPECT_EQ(timeout(kTimeoutMs, job.join()).await().unwrap_or(-1), 42);
        }
        EXPECT_EQ(capture.strong_count(), 1u);
      }
      std::thread late([&] {
        probe.wake_repeatedly();
        probe.waker = none;
      });
      late.join();
      probe.check(abort ? 1 : 2);
    }
  }
}

TEST_F(RuntimeTest, StaleWakerDoesNotRetainAnUnconsumedResult) {
  for (bool shared : {false, true}) {
    Probe   probe;
    auto    value  = Arc<int>::make(42);
    auto    marker = Arc<int>::downgrade(value);
    auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
    auto    body = [&probe](Arc<int> result) {
      return probe.promise(1).then([result](int) { return result; });
    };
    auto job = shared ? runtime.spawn(body, std::move(value))
                      : runtime.executor().spawn(body, std::move(value));
    ASSERT_TRUE(probe.started.wait());
    // Wait through the current poll on the only worker without taking the result.
    runtime.block_on([] {});
    ASSERT_TRUE(job.is_finished());
    runtime.shutdown();
    EXPECT_EQ(marker.strong_count(), 1u);
    job.detach();
    EXPECT_TRUE(marker.is_expired());
    probe.wake_repeatedly();
    probe.check(1);
  }
}

TEST_F(RuntimeTest, PromiseStorageCanBeReleasedByALateThreadDestructor) {
  struct LateDrop {
    Probe       *last;
    Promise<int> pending;

    ~LateDrop() {
      // The cache has already drained. Allocate and drop another node
      // before the pending member returns its own storage.
      last->promise();
    }
  };
  Probe warmup, pending, last;
  std::thread([&] {
    static thread_local LateDrop late{&last, {}};
    warmup.promise();
    late.pending = pending.promise();
    resolve(42);
  }).join();
  warmup.check(0);
  pending.check(0);
  last.check(0);
}

TEST_F(RuntimeTest, ReusedPromiseNodeOutlivesItsWorker) {
  Probe        dropped, saved;
  Promise<int> late;
  {
    auto runtime = Runtime::builder().workers(1).build().expect("runtime setup");
    runtime.block_on([&] {
      auto value = Arc<int>::make(17);
      for (int i = 0; i < 2; ++i) {
        resolve(value);
        EXPECT_EQ(value.strong_count(), 1u);
      }
      // Reuse the larger probe node and cycle the small size again while it is live.
      dropped.promise();
      dropped.check(0);
      late = saved.promise(1);
      resolve(value);
      EXPECT_EQ(value.strong_count(), 1u);
    });
  }
  EXPECT_EQ(saved.drops.load(), 0);
  EXPECT_EQ(late.await(), 42);
  saved.check(1);
  EXPECT_EQ(saved.destroyed_on, std::this_thread::get_id());
}

#if XPP_HAS_COROUTINES
static Promise<int> deferred_value(Arc<int> value) {
  co_await task::yield_now();
  co_return *value;
}

TEST_F(RuntimeTest, ReusedCoroutineFramesOutliveTheirWorker) {
  auto              value = Arc<int>::make(42);
  Vec<Promise<int>> pending;
  {
    auto runtime = Runtime::builder().workers(1).build().expect("runtime setup");
    runtime.block_on([&] {
      // Overflow the small-block cache, then reuse it for another batch.
      for (int i = 0; i < 256; ++i)
        pending.push(deferred_value(value));
      pending.clear();
      EXPECT_EQ(value.strong_count(), 1u);
      for (int i = 0; i < 32; ++i)
        pending.push(deferred_value(value));
    });
  }
  EXPECT_EQ(value.strong_count(), 33u);
  EXPECT_EQ(pending[0].await(), 42);
  pending.clear();
  EXPECT_EQ(value.strong_count(), 1u);
}
#endif

TEST_F(RuntimeTest, MixedWorkerResultsCanBeConsumedAfterPoolDestruction) {
  struct alignas(64) Aligned {
    explicit Aligned(int value) : value(value) {}
    Aligned(Aligned &&other) noexcept : value(other.value) {
      EXPECT_EQ(reinterpret_cast<uintptr_t>(&other) % alignof(Aligned), 0u);
      EXPECT_EQ(reinterpret_cast<uintptr_t>(this) % alignof(Aligned), 0u);
    }
    int value;
  };
  struct Pair {
    int64_t first, second;
  };

  Vec<Promise<int>>     small;
  Vec<Promise<Pair>>    larger;
  Vec<Promise<Aligned>> aligned;
  {
    auto runtime = Runtime::builder().workers(1).build().expect("runtime setup");
    runtime.block_on([&] {
      // The first wave drops its last weak references on the worker.
      // A FIFO barrier makes that storage available for the second wave.
      for (int i = 0; i < 96; ++i)
        runtime.spawn([] { return 1; }).detach();
      return runtime.spawn([] {}).join();
    });
    runtime.block_on([&] {
      for (int i = 0; i < 32; ++i) {
        small.push(runtime.spawn([i] { return i; }).join());
        larger.push(runtime.spawn([i] { return Pair{i, i + 1}; }).join());
        aligned.push(runtime.spawn([i] { return Aligned(i); }).join());
      }
      return runtime.spawn([] {}).join();
    });
  }
  for (int i = 0; i < 32; ++i) {
    EXPECT_EQ(small[i].await(), i);
    auto pair = larger[i].await();
    EXPECT_EQ(pair.first, i);
    EXPECT_EQ(pair.second, i + 1);
    EXPECT_EQ(aligned[i].await().value, i);
  }
}

TEST_F(RuntimeTest, StopClosesAdmissionAndDrainsSuspendedRunningAndQueuedTasks) {
  Gate    inside;
  Probe   suspended, running;
  auto    runtime = Runtime::builder().workers(1).build().expect("runtime setup");
  auto    owner = runtime.executor();
  auto    idle  = runtime.spawn([&] { return suspended.promise(); });
  ASSERT_TRUE(suspended.started.wait());
  auto active = runtime.spawn([&] { return running.promise(2, &inside); });
  ASSERT_TRUE(inside.entered.wait());
  auto calls  = Arc<std::atomic<int>>::make(0);
  auto queued = runtime.spawn([calls] { ++*calls; });
  auto fixed  = owner.spawn([calls] { ++*calls; });

  runtime.request_stop();
  EXPECT_TRUE(owner.is_closed());
  EXPECT_THROW(timeout(0, runtime.spawn([calls] { ++*calls; }).join()).await(), ExecutorClosed);
  EXPECT_THROW(timeout(0, owner.spawn([calls] { ++*calls; }).join()).await(), ExecutorClosed);
  EXPECT_EQ(running.drops.load(), 0);
  inside.release.set();
  runtime.shutdown();
  // A zero timeout polls once. Shutdown must have settled every accepted join.
  EXPECT_THROW(timeout(0, idle.join()).await(), TaskCancelled);
  EXPECT_THROW(timeout(0, active.join()).await(), TaskCancelled);
  EXPECT_THROW(timeout(0, queued.join()).await(), TaskCancelled);
  EXPECT_THROW(timeout(0, fixed.join()).await(), TaskCancelled);
  EXPECT_EQ(calls->load(), 0);
  EXPECT_EQ(calls.strong_count(), 1u);
  suspended.wake_repeatedly();
  running.wake_repeatedly();
  idle.abort();
  suspended.check(1);
  running.check(1);
}

} // namespace
} // namespace xpp
