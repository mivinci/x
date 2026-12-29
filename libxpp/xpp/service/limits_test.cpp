/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/service.h>
#include <xpp/task.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

namespace xpp {
namespace {

using Kind = ServiceErrorKind;

TEST(ServiceLimits, RejectedCallDropsItsInputBeforeTheNextContinuation) {
  test::Runtime rt;
  auto          policy = ServicePolicy().concurrency_limit(1).load_shed();
  auto          holder = rt.spawn(policy.wrap([] { return after(3); }));
  rt.run_until_idle();
  auto gate = async<int>();
  auto read = policy.wrap([](Promise<int> value) { return value; });
  read(std::move(gate.first))
    .then([&](ServiceResult<int> reply) {
      EXPECT_EQ(reply.unwrap_err().kind(), Kind::Overloaded);
      EXPECT_FALSE(gate.second.is_pending());
    })
    .await();
  EXPECT_TRUE(holder.join().await());
}

TEST(ServiceLimits, FifoReleasesSpaceOnQueuedAndRunningCancellation) {
  test::Runtime rt;
  Vec<int>      entered;
  auto          run = service([&](int id) {
               entered.push(id);
               return after(5).then([id] { return id; });
             })
               .concurrency_limit(1)
               .buffer(2)
               .timeout(30)
               .load_shed();
  auto first  = rt.spawn(run, 1);
  auto second = rt.spawn(run, 2);
  auto third  = rt.spawn(run, 3);
  rt.run_until_idle();
  ASSERT_EQ(entered.len(), 1u);
  EXPECT_EQ(entered[0], 1);
  EXPECT_EQ(run(4).await().unwrap_err().kind(), Kind::Overloaded);

  second.abort();
  rt.run_until_idle();
  EXPECT_EQ(second.join().into_result().await().unwrap_err(), AsyncError::Cancelled);
  auto fifth = rt.spawn(run, 5);
  rt.run_until_idle();
  EXPECT_EQ(run(6).await().unwrap_err().kind(), Kind::Overloaded);
  first.abort();
  rt.run_until_idle();
  EXPECT_EQ(first.join().into_result().await().unwrap_err(), AsyncError::Cancelled);
  ASSERT_EQ(entered.len(), 2u);
  EXPECT_EQ(entered[1], 3);
  rt.advance(10);
  ASSERT_TRUE(third.is_finished());
  ASSERT_TRUE(fifth.is_finished());
  EXPECT_EQ(third.join().await().unwrap(), 3);
  EXPECT_EQ(fifth.join().await().unwrap(), 5);
  ASSERT_EQ(entered.len(), 3u);
  EXPECT_EQ(entered[2], 5);
}

TEST(ServiceLimits, DroppedReservationHandsOffBeforeNextPoll) {
  test::Runtime rt;
  auto          policy   = ServicePolicy().concurrency_limit(1).buffer(1);
  int           calls    = 0;
  auto          fast     = policy.wrap([&] { return ++calls; });
  auto          hold     = policy.wrap([] { return after(20); });
  auto          reserved = fast().into_operation();
  {
    auto active = hold().into_operation();
    EXPECT_FALSE(timeout(0, active.wait()).await());
    EXPECT_FALSE(timeout(0, reserved.wait()).await());
    EXPECT_FALSE(timeout(0, reserved.wait()).await());
    EXPECT_EQ(fast().await().unwrap_err().kind(), Kind::Overloaded);
    EXPECT_EQ(calls, 0);
  }
  // The reservation now owns the running slot but no longer occupies the FIFO.
  auto next = rt.spawn(fast);
  rt.run_until_idle();
  EXPECT_FALSE(next.is_finished());
  EXPECT_EQ(calls, 0);
  reserved = fast().into_operation();
  rt.run_until_idle();
  ASSERT_TRUE(next.is_finished());
  EXPECT_EQ(next.join().await().unwrap(), 1);
  EXPECT_EQ(fast().await().unwrap(), 2);
}

TEST(ServiceLimits, QueueAndBackoffSpendOneDeadline) {
  test::Runtime rt;
  auto          policy  = ServicePolicy().concurrency_limit(1).buffer(1);
  auto          blocker = rt.spawn(policy.wrap([] { return after(3); }));
  rt.run_until_idle();
  int  attempts = 0;
  auto run      = policy
               .wrap([&] {
                 ++attempts;
                 return after(2).then([] { return Result<int, int>(err, 9); });
               })
               .timeout(8)
               .retry(2, 4, [](int) { return true; });
  auto job = rt.spawn(run);
  rt.advance(2);
  EXPECT_EQ(attempts, 0);
  rt.advance(3);
  EXPECT_TRUE(blocker.join().await());
  EXPECT_EQ(attempts, 1);
  EXPECT_FALSE(job.is_finished());
  rt.advance(3);
  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await().unwrap_err().kind(), Kind::TimedOut);
  EXPECT_EQ(rt.now_ms(), 8u);
  rt.advance(20);
  EXPECT_EQ(attempts, 1);
}

TEST(ServiceLimits, AQueuedTimeoutNeverInvokesTheHandlerOrTripsTheCircuit) {
  test::Runtime rt;
  auto          policy  = ServicePolicy().concurrency_limit(1).buffer(1).circuit_breaker(1, 50);
  auto          blocker = rt.spawn(policy.wrap([] { return after(4); }));
  rt.run_until_idle();
  int  calls = 0;
  auto run   = policy.wrap([&] { return ++calls; }).timeout(3);
  EXPECT_EQ(run().await().unwrap_err().kind(), Kind::TimedOut);
  EXPECT_EQ(rt.now_ms(), 3u);
  EXPECT_EQ(calls, 0);
  EXPECT_EQ(run().await().unwrap(), 1);
  EXPECT_EQ(rt.now_ms(), 4u);
  EXPECT_TRUE(blocker.join().await());
}

TEST(ServiceLimits, RechecksDeadlineBeforeConsumingAReservedPermit) {
  test::Runtime rt;
  auto          policy = ServicePolicy().concurrency_limit(1).buffer(1);
  auto          hold   = policy.wrap([] { return after(100); });
  int           calls  = 0;
  auto          run    = policy.wrap([&] { return ++calls; }).timeout(3);
  auto          wait   = run().into_operation();
  {
    auto active = hold().into_operation();
    EXPECT_FALSE(timeout(0, active.wait()).await());
    EXPECT_FALSE(timeout(0, wait.wait()).await());
  }
  rt.elapse(3);
  EXPECT_EQ(wait.wait().await().unwrap_err().kind(), Kind::TimedOut);
  EXPECT_EQ(calls, 0);
  EXPECT_EQ(run().await().unwrap(), 1);
}

TEST(ServiceLimits, RateCountsEveryAdmittedAttemptAndResetsAtWindowBoundary) {
  test::Runtime rt;
  auto          policy   = ServicePolicy().rate_limit(2, 5);
  int           attempts = 0;
  auto          run =
    policy.wrap([&]() -> Result<int, int> { return err(++attempts); }).retry(5, 0, [](int) {
      return true;
    });
  EXPECT_EQ(run().await().unwrap_err().kind(), Kind::RateLimited);
  EXPECT_EQ(attempts, 2);
  auto other = policy.wrap([] { return 7; });
  rt.elapse_ns(4999999);
  EXPECT_EQ(other().await().unwrap_err().kind(), Kind::RateLimited);
  rt.elapse_ns(1);
  EXPECT_EQ(other().await().unwrap(), 7);
  EXPECT_EQ(other().await().unwrap(), 7);
  EXPECT_EQ(other().await().unwrap_err().kind(), Kind::RateLimited);
}

TEST(ServiceLimits, OnlyOneRecoveryProbeIgnoresOldCompletions) {
  test::Runtime rt;
  auto          policy = ServicePolicy().circuit_breaker(2, 10);
  auto          fail   = policy.wrap([]() -> Result<void, int> { return err(8); });
  auto          pass   = policy.wrap([] { return 7; });
  auto          old    = rt.spawn(policy.wrap([] { return after(11); }));
  rt.run_until_idle();
  EXPECT_EQ(fail().await().unwrap_err().kind(), Kind::Handler);
  EXPECT_TRUE(pass().await());
  EXPECT_EQ(fail().await().unwrap_err().kind(), Kind::Handler);
  EXPECT_EQ(fail().await().unwrap_err().kind(), Kind::Handler);
  rt.advance(9);
  EXPECT_EQ(pass().await().unwrap_err().kind(), Kind::CircuitOpen);
  rt.advance(1);

  auto probe = rt.spawn(policy.wrap([] { return after(2); }));
  rt.run_until_idle();
  EXPECT_FALSE(probe.is_finished());
  rt.advance(1);
  ASSERT_TRUE(old.is_finished());
  EXPECT_TRUE(old.join().await());
  EXPECT_EQ(pass().await().unwrap_err().kind(), Kind::CircuitOpen);
  rt.advance(1);
  EXPECT_TRUE(probe.join().await());
  EXPECT_EQ(pass().await().unwrap(), 7);
}

TEST(ServiceLimits, AbandonedProbesReleaseTheirTicketAndFailuresRestartCooldown) {
  test::Runtime rt;
  auto          policy = ServicePolicy().circuit_breaker(1, 4);
  auto          slow   = policy.wrap([] { return after(10); }).timeout(1);
  auto          pass   = policy.wrap([] {});
  EXPECT_EQ(slow().await().unwrap_err().kind(), Kind::TimedOut);
  EXPECT_EQ(pass().await().unwrap_err().kind(), Kind::CircuitOpen);
  rt.advance(4);
  EXPECT_FALSE(timeout(0, slow()).await());
  EXPECT_EQ(slow().await().unwrap_err().kind(), Kind::TimedOut);
  rt.advance(3);
  EXPECT_EQ(pass().await().unwrap_err().kind(), Kind::CircuitOpen);
  rt.advance(1);
  EXPECT_TRUE(pass().await());
}

TEST(ServiceLimits, PolicyEditsCannotChangeExistingCallsOrUnrelatedLimits) {
  test::Runtime rt;
  auto          run      = service([] { return after(5); }).rate_limit(2, 10).timeout(2);
  auto          original = run();
  auto          copy     = run;
  run.timeout(8);
  EXPECT_EQ(original.await().unwrap_err().kind(), Kind::TimedOut);
  EXPECT_TRUE(run().await());
  EXPECT_EQ(copy().await().unwrap_err().kind(), Kind::RateLimited);
  rt.advance(3);
  EXPECT_EQ(copy().await().unwrap_err().kind(), Kind::TimedOut);
}

TEST(ServiceLimits, CooperativeCancellationReachesRunningHandler) {
  test::Runtime rt;
  bool          started = false;
  auto          wait    = service([&] {
                started = true;
                return task::cancelled().then([] { return task::is_cancelled(); });
              }).timeout(50);
  auto          job     = rt.spawn(wait);
  rt.run_until_idle();
  ASSERT_TRUE(started);
  job.cancel();
  rt.run_until_idle();
  ASSERT_TRUE(job.is_finished());
  EXPECT_TRUE(job.join().await().unwrap());
  EXPECT_EQ(rt.now_ns(), 0u);
}

TEST(ServiceLimits, ContendedWorkersRespectTheSharedLimitAndReturnAllPermits) {
  constexpr int    kCount = 1000;
  constexpr int    kLimit = 3;
  auto             rt     = Runtime::builder().workers(4).build().expect("runtime setup");
  std::atomic<int> active{0};
  std::atomic<int> peak{0};
  auto             run = service([&](int input) {
               const int now  = ++active;
               int       seen = peak.load();
               while (seen < now && !peak.compare_exchange_weak(seen, now)) {}
               return task::yield_now().then([&, input] {
                 --active;
                 return input;
               });
             })
               .concurrency_limit(kLimit)
               .buffer(kCount);
  Vec<task::JoinHandle<ServiceResult<int>>> jobs;
  for (int i = 0; i < kCount; ++i)
    jobs.push(rt.spawn(run, i));
  int total = 0;
  for (auto &job : jobs) {
    auto value = job.join().await();
    ASSERT_TRUE(value);
    total += value.unwrap();
  }
  EXPECT_EQ(total, kCount * (kCount - 1) / 2);
  EXPECT_EQ(active.load(), 0);
  EXPECT_LE(peak.load(), kLimit);
  EXPECT_EQ(rt.spawn(run, 42).join().await().unwrap(), 42);
}

} // namespace
} // namespace xpp
