/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/service.h>
#include <xpp/string.h>
#include <xpp/task.h>
#include <xpp/test/runtime.h>

#include <x/base/event.h>

namespace xpp {
namespace {

TEST(Service, LazyCaptureAndOwnedValues) {
  struct Handler {
    Own<int> offset;
    int     *calls;
    Own<int> operator()(Own<int> value, int delta) {
      ++*calls;
      *value += delta + *offset;
      return value;
    }
  };
  int  calls   = 0;
  int  input   = 3;
  auto add     = service(Handler{Own<int>(new int(1)), &calls});
  auto copy    = add;
  auto pending = copy(Own<int>(new int(5)), input);
  input        = 10;
  EXPECT_EQ(calls, 0);
  auto reply = pending.await();
  ASSERT_TRUE(reply);
  EXPECT_EQ(*reply.unwrap(), 9);
  EXPECT_EQ(calls, 1);
  add(Own<int>(new int(0)), input);
  EXPECT_EQ(calls, 1);
}

TEST(Service, PreservesVoidAndMoveOnlyApplicationErrors) {
  auto done = service([] {})().await();
  static_assert(std::is_same<decltype(done), ServiceResult<void>>::value, "void response");
  EXPECT_TRUE(done);
  EXPECT_TRUE(service([] { return resolve(); })().await());

  auto perform = service([](bool fail) -> Result<void, Own<int>> {
    if (fail) return err(Own<int>(new int(9)));
    return ok;
  });
  EXPECT_TRUE(perform(false).await());
  auto failure = perform(true).await();
  ASSERT_TRUE(failure.is_err());
  ASSERT_EQ(failure.unwrap_err().kind(), ServiceErrorKind::Handler);
  auto cause = std::move(failure).unwrap_err().cause();
  EXPECT_EQ(*cause, 9);
}

TEST(Service, OneErrorBoundaryAcrossNestedServices) {
  auto inner = service([](int input) -> Result<int, int> { return err(input); }).rate_limit(1, 10);
  auto outer = service(inner).concurrency_limit(1);
  test::Runtime rt;
  auto          bad = outer(42).await();
  static_assert(std::is_same<decltype(bad), ServiceResult<int, int>>::value, "flat response");
  EXPECT_EQ(bad.unwrap_err().cause(), 42);
  EXPECT_EQ(outer(10).await().unwrap_err().kind(), ServiceErrorKind::RateLimited);
}

TEST(Service, BudgetStartsAtFirstPollAndBoundsSynchronousWork) {
  test::Runtime rt;
  int           calls = 0;
  auto          slow  = service([&](uint64_t delay) {
                ++calls;
                rt.elapse(delay);
                return 5;
              }).timeout(3);
  auto          first = slow(2);
  rt.elapse(100);
  EXPECT_EQ(first.await().unwrap(), 5);
  EXPECT_EQ(slow(3).await().unwrap_err().kind(), ServiceErrorKind::TimedOut);
  EXPECT_EQ(slow.timeout(0)(0).await().unwrap_err().kind(), ServiceErrorKind::TimedOut);
  EXPECT_EQ(calls, 2);
  EXPECT_EQ(xEventLoopNextTimeout(EventLoop::current()), -1);
}

TEST(Service, FactoryCanExpireBeforeTheReturnedPromiseStarts) {
  test::Runtime rt;
  int           starts = 0;
  auto          run    = service([&] {
               rt.elapse(3);
               return lazy([&] { return ++starts; });
             }).timeout(3);
  EXPECT_EQ(run().await().unwrap_err().kind(), ServiceErrorKind::TimedOut);
  EXPECT_EQ(starts, 0);
}

TEST(Service, DeadlineIncludesWorkBeforeFirstSuspension) {
  test::Runtime rt;
  auto          parked = async<int>();
  auto          call   = service([&] {
                rt.elapse_ns(2750000);
                return std::move(parked.first);
              }).timeout(4)();
  auto          job    = rt.spawn([&] { return std::move(call); });
  rt.run_until_idle();
  ASSERT_TRUE(parked.second.is_pending());
  rt.elapse_ns(1249999);
  rt.run_until_idle();
  ASSERT_FALSE(job.is_finished());
  rt.elapse_ns(1);
  rt.run_until_idle();
  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await().unwrap_err().kind(), ServiceErrorKind::TimedOut);
  EXPECT_EQ(rt.now_ns(), 4000000u);
  EXPECT_FALSE(parked.second.is_pending());
}

TEST(Service, DeadlinePropagatesToNestedPollsAndRestoresSiblings) {
  test::Runtime rt;
  auto          inner = service([] {
                 EXPECT_EQ(service_deadline_ns().unwrap(), 7000000u);
                 return after(2).then([] { return service_deadline_ns().unwrap(); });
               }).timeout(100);
  auto outer = service([inner] { return after(1).then([inner] { return inner(); }); }).timeout(7);
  auto job   = rt.spawn(outer);
  rt.advance(1);
  ASSERT_FALSE(job.is_finished());
  EXPECT_FALSE(service_deadline_ns());
  EXPECT_FALSE(rt.block_on([] { return service_deadline_ns(); }));
  rt.advance(2);
  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await().unwrap(), 7000000u);
  EXPECT_EQ(xEventLoopNextTimeout(EventLoop::current()), -1);
  EXPECT_FALSE(service_deadline_ns());
}

TEST(Service, EarlierParentDeadlineWinsAndDropsTheHandler) {
  test::Runtime rt;
  auto          gate    = async<int>();
  auto          wait    = service([&] {
                EXPECT_EQ(service_deadline_ns().unwrap(), 4000000u);
                return std::move(gate.first);
              }).timeout(20);
  auto          outcome = task::scope_for(4, [&](task::Scope) { return wait(); }).await();
  EXPECT_FALSE(outcome);
  EXPECT_FALSE(gate.second.is_pending());
  EXPECT_EQ(rt.now_ms(), 4u);
  EXPECT_EQ(xEventLoopNextTimeout(EventLoop::current()), -1);
}

TEST(Service, TimeoutStopsOnlyItsOwnScopedChildren) {
  test::Runtime rt;
  auto          gate      = async<void>();
  auto          sibling   = async<void>();
  bool          started   = false;
  bool          unrelated = false;
  auto          group     = rt.spawn([&] {
    return task::scope([&](task::Scope owner) {
      owner.spawn_local([&] {
        EXPECT_FALSE(service_deadline_ns());
        return std::move(sibling.first).then([&] { unrelated = true; });
      });
      return service([&, owner] {
               auto child = owner.spawn_local([&] {
                 started = true;
                 EXPECT_EQ(service_deadline_ns().unwrap(), 3000000u);
                 return std::move(gate.first);
               });
               return child.join();
             })
        .timeout(3)();
    });
  });
  rt.run_until_idle();
  ASSERT_TRUE(started);
  rt.advance(3);
  EXPECT_FALSE(gate.second.is_pending());
  EXPECT_TRUE(sibling.second.is_pending());
  EXPECT_FALSE(group.is_finished());
  sibling.second.resolve();
  rt.run_until_idle();
  ASSERT_TRUE(group.is_finished());
  EXPECT_TRUE(unrelated);
  EXPECT_EQ(group.join().await().unwrap_err().kind(), ServiceErrorKind::TimedOut);
}

TEST(Service, SuccessLeavesScopedChildrenWithTheirParent) {
  test::Runtime rt;
  bool          completed = false;
  auto          result =
    task::scope([&](task::Scope owner) {
      return service([&, owner] {
               owner.spawn_local([&] { return after(5).then([&] { completed = true; }); });
               return 7;
             })
        .timeout(3)();
    }).await();
  EXPECT_EQ(result.unwrap(), 7);
  EXPECT_TRUE(completed);
  EXPECT_EQ(rt.now_ms(), 5u);
}

TEST(Service, RuntimeFailureReleasesSlotAndSkipsRetry) {
  test::Runtime rt;
  int           calls = 0;
  auto          run   = service([&]() -> Promise<Result<int, int>> {
               if (++calls > 1) return resolve(Result<int, int>(ok, 7));
               auto signal = async<Result<int, int>>();
               signal.second.reject(AsyncError::SubmissionFailed);
               return std::move(signal.first);
             })
               .concurrency_limit(1)
               .load_shed()
               .circuit_breaker(1, 10)
               .retry(2, 10, [](int) { return true; });

  auto result = run().into_result().await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), AsyncError::SubmissionFailed);
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(run().await().unwrap(), 7);
  EXPECT_EQ(rt.now_ns(), 0u);
}

TEST(Service, NoLoopTimerFailureUnregistersPendingHandler) {
  auto gate   = async<void>();
  auto wait   = service([&] { return std::move(gate.first); }).timeout(2);
  auto result = wait().into_result().await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), AsyncError::SubmissionFailed);
  EXPECT_FALSE(gate.second.is_pending());
}

TEST(Service, RetryReplaysInputAndReleasesCapacityDuringBackoff) {
  test::Runtime rt;
  auto          policy   = ServicePolicy().concurrency_limit(1).load_shed();
  int           attempts = 0;
  auto          run      = policy
               .wrap([&](String input) -> Result<String, int> {
                 ++attempts;
                 EXPECT_EQ(input, "read");
                 if (attempts < 3) return err(8);
                 return ok(std::move(input));
               })
               .retry(2, 5, [](int error) { return error == 8; });
  auto job = rt.spawn(run, String::from_utf8("read").unwrap());
  rt.run_until_idle();
  EXPECT_EQ(attempts, 1);
  EXPECT_TRUE(policy.wrap([] {})().await());
  rt.advance(14);
  ASSERT_FALSE(job.is_finished());
  EXPECT_EQ(attempts, 2);
  rt.advance(1);
  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await().unwrap(), "read");
  EXPECT_EQ(attempts, 3);
  EXPECT_EQ(rt.now_ms(), 15u);
}

TEST(Service, RetryPredicateAndAttemptLimitPreserveLastFailure) {
  int  attempts  = 0;
  auto transient = service([&]() -> Result<void, int> { return err(++attempts); });
  auto stop      = transient.retry(8, 0, [](int error) { return error < 2; });
  EXPECT_EQ(stop().await().unwrap_err().cause(), 2);
  auto bounded = transient.retry(2, 0, [](int) { return true; });
  EXPECT_EQ(bounded().await().unwrap_err().cause(), 5);
  EXPECT_EQ(attempts, 5);
}

TEST(Service, FastRetriesYieldToAnAlreadyRunnableSibling) {
  test::Runtime rt;
  int           attempts = 0;
  auto          run      = service([&]() -> Result<void, int> {
               ++attempts;
               return err(1);
             }).retry(1024, 0, [](int) { return true; });
  auto          job      = rt.spawn(run);
  auto          sibling  = rt.spawn([&] { return attempts; });
  rt.run_until_idle();
  ASSERT_TRUE(sibling.is_finished());
  auto observed = sibling.join().await();
  EXPECT_GT(observed, 0);
  EXPECT_LT(observed, 1025);
  ASSERT_TRUE(job.is_finished());
  EXPECT_EQ(job.join().await().unwrap_err().cause(), 1);
  EXPECT_EQ(attempts, 1025);
}

#if XPP_HAS_COROUTINES
TEST(Service, CoroutineBorrowsHandlerAndArgumentsUntilCompletion) {
  test::Runtime rt;
  auto          name    = String::from_utf8("stable").unwrap();
  auto          pending = service([name](const String &arg) -> Promise<String> {
    co_await after(1);
    String result = name;
    result.push_str(arg);
    co_return result;
  })(String::from_utf8(" bytes").unwrap());
  EXPECT_EQ(pending.await().unwrap(), "stable bytes");
}
#endif

#if XPP_HAS_EXCEPTIONS
TEST(Service, ThrowingHandlerReleasesAdmissionAndRestoresContext) {
  test::Runtime rt;
  auto          policy = ServicePolicy().concurrency_limit(1).load_shed().timeout(50);
  auto          call   = policy.wrap([]() -> int { throw std::runtime_error("failed"); });
  EXPECT_THROW(call().await(), std::runtime_error);
  EXPECT_FALSE(service_deadline_ns());
  EXPECT_TRUE(policy.wrap([] {})().await());
}
#endif

} // namespace
} // namespace xpp
