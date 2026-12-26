/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * result_test.cpp - Result-aware Promise continuations.
 */

#include <exception>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/own.h>
#include <xpp/promise.h>
#include <xpp/result.h>

namespace {

using Number = xpp::Result<int, int>;
using Done   = xpp::Result<void, int>;

struct Incomplete;
static_assert(sizeof(xpp::Promise<Incomplete>) == sizeof(void *), "opaque promise");
static_assert(sizeof(xpp::Promise<xpp::Result<Incomplete, Incomplete>>) == sizeof(void *),
              "matching a Result must not instantiate its storage");

TEST(PromiseResult, IntoResultWrapsValuesAndVoid) {
  xpp::Result<int, xpp::AsyncError> value = xpp::resolve(42).into_result().await();
  ASSERT_TRUE(value.is_ok());
  EXPECT_EQ(value.unwrap(), 42);

  xpp::Result<void, xpp::AsyncError> done = xpp::resolve().into_result().await();
  EXPECT_TRUE(done.is_ok());
}

TEST(PromiseResult, IntoResultPreservesDomainErrorAsSuccessfulPayload) {
  auto result = xpp::resolve(Number(xpp::err, 7)).into_result().await();
  ASSERT_TRUE(result.is_ok());
  ASSERT_TRUE(result.unwrap().is_err());
  EXPECT_EQ(result.unwrap().unwrap_err(), 7);
}

TEST(PromiseResult, IntoResultReportsRuntimeRejections) {
  using Error          = xpp::AsyncError;
  const Error errors[] = {Error::Cancelled, Error::ExecutorClosed, Error::WorkPoolFull,
                          Error::OutOfMemory, Error::SubmissionFailed};
  for (auto error : errors) {
    auto pending = xpp::async<int>();
    pending.second.reject(error);
    auto result = std::move(pending.first).into_result().await();
    ASSERT_TRUE(result.is_err()) << "expected AsyncError " << static_cast<int>(error);
    EXPECT_EQ(result.unwrap_err(), error);
  }
}

TEST(PromiseResult, IntoResultRethrowsUserExceptionsWithTheirOriginalType) {
  struct UserError {};
  auto failed = xpp::resolve().then([] { throw UserError{}; }).into_result();
  EXPECT_THROW(failed.await(), UserError);

  auto pending = xpp::async<int>();
  pending.second.reject(std::make_exception_ptr(std::range_error("user error")));
  auto rejected = std::move(pending.first).into_result();
  EXPECT_THROW(rejected.await(), std::range_error);
}

TEST(PromiseResult, ConsumesImmediatelyAndCallsOnlyWhenPolled) {
  int  calls  = 0;
  auto source = xpp::resolve(Number(xpp::ok, 21));
  auto chain  = source.and_then([&](int n) {
    ++calls;
    return xpp::Result<long, int>(xpp::ok, 2L * n);
  });
  static_assert(std::is_same<decltype(chain), xpp::Promise<xpp::Result<long, int>>>::value,
                "and_then changes the success type");
  EXPECT_FALSE(source);
  EXPECT_EQ(calls, 0);
  auto result = chain.await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.unwrap(), 42);
  EXPECT_EQ(calls, 1);
}

TEST(PromiseResult, ErrorSkipsBothKindsOfBindAndReachesThen) {
  int  calls = 0;
  auto chain = xpp::resolve(Number(xpp::err, 7))
                 .and_then([&](int) {
                   ++calls;
                   return Done(xpp::ok);
                 })
                 .and_then([&] {
                   ++calls;
                   return xpp::Promise<Number>();
                 })
                 .map_ok([&](int) { ++calls; })
                 .map_err([](int error) { return 10L * error; })
                 .then([](xpp::Result<void, long> result) { return result.unwrap_err(); });
  EXPECT_EQ(chain.await(), 70);
  EXPECT_EQ(calls, 0);
}

TEST(PromiseResult, FlattensPendingChildOnceAndForwardsItsError) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  int            calls = 0;
  auto           chain = xpp::resolve(Done(xpp::ok)).and_then([&] {
    ++calls;
    return xpp::after(1).then([] { return Number(xpp::err, 4); });
  });
  static_assert(std::is_same<decltype(chain), xpp::Promise<Number>>::value, "flatten one level");
  auto result = chain.await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), 4);
  EXPECT_EQ(calls, 1);
}

TEST(PromiseResult, MapsToAndFromVoid) {
  int  seen = 0;
  auto done =
    xpp::resolve(Number(xpp::ok, 21)).map_ok([&](int n) { seen = n; }).map_ok([&] { seen *= 2; });
  static_assert(std::is_same<decltype(done), xpp::Promise<Done>>::value, "keep the error type");
  EXPECT_EQ(seen, 0);
  auto result = done
                  .map_err([](int) {
                    ADD_FAILURE();
                    return 0L;
                  })
                  .map_ok([&] { return seen; })
                  .await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.unwrap(), 42);
}

using Owner = xpp::Own<int>;
using Owned = xpp::Result<Owner, Owner>;

struct Add {
  Owner delta;

  Owner operator()(Owner n) & {
    *n += *delta;
    return n;
  }
};

TEST(PromiseResult, MovesValuesErrorsAndLvalueQualifiedCallables) {
  auto value = xpp::resolve(Owned(xpp::ok, Owner(new int(40))))
                 .map_ok(Add{Owner(new int(2))})
                 .map_err(Add{Owner(new int(1))})
                 .and_then([](Owner n) { return Owned(xpp::ok, std::move(n)); })
                 .await();
  ASSERT_TRUE(value.is_ok());
  EXPECT_EQ(*value.unwrap(), 42);

  Owner error(new int(5));
  auto *original = error.get();
  auto  failure  = xpp::resolve(Owned(xpp::err, std::move(error)))
                   .and_then([](Owner) { return xpp::Promise<Owned>(); })
                   .map_ok(Add{Owner(new int(1))})
                   .map_err(Add{Owner(new int(2))})
                   .await();
  ASSERT_TRUE(failure.is_err());
  EXPECT_EQ(failure.unwrap_err().get(), original);
  EXPECT_EQ(*failure.unwrap_err(), 7);
}

TEST(PromiseResult, VoidSuccessCanStartAMoveOnlyContinuation) {
  struct Next {
    Owner value;
    Owned operator()() & {
      return Owned(xpp::ok, std::move(value));
    }
  };
  using Status = xpp::Result<void, Owner>;
  auto result =
    xpp::resolve(Status(xpp::ok))
      .and_then(Next{Owner(new int(42))})
      .and_then([](Owner value) { return xpp::resolve(Status(xpp::err, std::move(value))); })
      .map_err([](Owner error) { return *error; })
      .await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), 42);
}

TEST(PromiseResult, EmptySourceFailsImmediatelyAndEmptyChildFailsOnPoll) {
  xpp::Promise<Number> empty;
  auto                 bind = [](int) { return xpp::Promise<Done>(); };
  EXPECT_THROW(empty.and_then(bind), std::logic_error);
  EXPECT_THROW(empty.map_ok([](int) {}), std::logic_error);
  EXPECT_THROW(empty.map_err([](int n) { return n; }), std::logic_error);

  auto chain = xpp::resolve(Number(xpp::ok, 1)).and_then(bind);
  EXPECT_THROW(chain.await(), std::logic_error);
  EXPECT_FALSE(chain);
}

TEST(PromiseResult, ExceptionsAndCancellationBypassDomainErrors) {
  int  calls = 0;
  auto count = [&](int error) {
    ++calls;
    return error;
  };
  auto chain = xpp::resolve(Number(xpp::ok, 1))
                 .map_ok([](int) { throw std::runtime_error("map"); })
                 .map_err(count);
  EXPECT_THROW(chain.await(), std::runtime_error);

  auto child = xpp::async<Number>();
  auto task =
    xpp::resolve(Done(xpp::ok)).and_then([&] { return std::move(child.first); }).map_err(count);
  child.second.reject(std::make_exception_ptr(xpp::TaskCancelled()));
  EXPECT_THROW(task.await(), xpp::TaskCancelled);
  EXPECT_EQ(calls, 0);
}

TEST(PromiseResult, DroppingChainReleasesSourceAndPendingChild) {
  auto source = xpp::async<Number>();
  {
    auto chain = source.first.map_ok([](int) { ADD_FAILURE(); });
    EXPECT_TRUE(source.second.is_pending());
  }
  EXPECT_FALSE(source.second.is_pending());

  auto child = xpp::async<Done>();
  auto chain =
    xpp::resolve(Number(xpp::ok, 1)).and_then([&](int) { return std::move(child.first); });
  auto winner = xpp::race(std::move(chain), xpp::resolve(Done(xpp::ok))).await();
  EXPECT_TRUE(winner.is_ok());
  EXPECT_FALSE(child.first);
  EXPECT_FALSE(child.second.is_pending());
}

TEST(PromiseResult, ThrowingMoveConsumesOnlyValidSource) {
  struct ThrowOnMove {
    ThrowOnMove() = default;
    ThrowOnMove(ThrowOnMove &&) {
      throw std::runtime_error("move");
    }
    Number operator()(int n) & {
      return Number(xpp::ok, n);
    }
  };
  auto source = xpp::async<Number>();
  auto chain  = source.first.map_ok([](int n) { return n; });
  EXPECT_THROW(chain.and_then(ThrowOnMove{}), std::runtime_error);
  EXPECT_FALSE(chain);
  EXPECT_FALSE(source.second.is_pending());
  EXPECT_THROW(chain.and_then(ThrowOnMove{}), std::logic_error);
}

#if XPP_HAS_COROUTINES
TEST(PromiseResult, CancellingSuspendedCoroutineReleasesFrameBeforeClosure) {
  auto gate            = xpp::async<void>();
  auto token           = xpp::Arc<int>::make(42);
  auto weak            = xpp::Arc<int>::downgrade(token);
  bool frame_destroyed = false;
  auto chain           = xpp::resolve(Done(xpp::ok))
                 .and_then([&, capture = std::move(token),
                            owner = Owner(new int(1))]() -> xpp::Promise<Number> {
                   struct Frame {
                     xpp::ArcWeak<int> token;
                     bool             &destroyed;
                     ~Frame() {
                       EXPECT_FALSE(token.is_expired());
                       destroyed = true;
                     }
                   } frame{xpp::Arc<int>::downgrade(capture), frame_destroyed};
                   co_await std::move(gate.first);
                   co_return Number(xpp::ok, *capture + *owner);
                 });
  auto winner = xpp::race(std::move(chain), xpp::resolve(Number(xpp::err, 9))).await();
  EXPECT_TRUE(winner.is_err());
  EXPECT_TRUE(frame_destroyed);
  EXPECT_TRUE(weak.is_expired());
  EXPECT_FALSE(gate.second.is_pending());
}
#endif

} // namespace
