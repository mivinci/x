/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * promise_utils_test.cpp - Tests for xpp::try_next()
 */
#include <initializer_list>
#include <stdexcept>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/promise_test_helper.h>
#include <xpp/promise_utils.h>
#include <xpp/spawn.h>
#include <xpp/string.h>
#include <xpp/vec.h>

#include <x/base/event.h>

namespace xpp {
namespace {

Vec<int> integers(std::initializer_list<int> values) {
  Vec<int> items(values.size());
  for (int value : values)
    items.push(value);
  return items;
}

TEST(TryNextTest, EmptyInputFailsBeforeCallingFunction) {
  int  calls = 0;
  auto next  = xpp::try_next(Vec<int>(), [&](int) {
    ++calls;
    return xpp::resolve(Result<int, int>(err, -1));
  });
  EXPECT_THROW(next(), std::invalid_argument);
  EXPECT_EQ(calls, 0);
}

TEST(TryNextTest, CopiesLvaluesAndStartsFirstAttemptImmediately) {
  auto             items = integers({2, 3});
  int              calls = 0;
  auto             fn    = [&](int value) {
    ++calls;
    return xpp::resolve(Result<int, int>(err, value));
  };
  auto next = xpp::try_next(items, fn);
  EXPECT_EQ(items.size(), 2u);
  EXPECT_EQ(calls, 0);
  auto result = next();
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(result.await().unwrap_err(), 3);
  EXPECT_EQ(calls, 2);
}

TEST(TryNextTest, LongSequenceYieldsAndSupportsMoveOnlyResults) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  using Value          = Result<Own<int>, int>;
  const int attempts   = 20000;
  int       calls      = 0;
  Vec<int>  values;
  values.resize(attempts, 7);
  auto      candidates = xpp::try_next(std::move(values), [&](int value) {
    if (++calls == attempts) return xpp::resolve(Value(ok, Own<int>(new int(value))));
    return xpp::resolve(Value(err, calls));
  })();
  auto      trial      = xpp::spawn_local([&] { return std::move(candidates); }).join();
  auto      sibling    = xpp::spawn_local([&] { return calls; }).join();
  int       seen       = sibling.await();
  EXPECT_GT(seen, 1);
  EXPECT_LT(seen, attempts);
  auto result = trial.await().unwrap();
  EXPECT_EQ(*result, 7);
  EXPECT_EQ(calls, attempts);
}

/* ───────────────────── try_next: immediate ───────────────────── */

TEST(TryNextTest, FirstSucceedsImmediate) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto             items = integers({10, 20, 30});
  int              count = 0;

  auto r      = xpp::try_next(std::move(items), [&](int x) -> Promise<Result<int, int>> {
    count++;
    return xpp::resolve(Result<int, int>(ok, x * 2));
  })();
  int  result = r.await().unwrap();
  EXPECT_EQ(result, 20);
  EXPECT_EQ(count, 1);
}

TEST(TryNextTest, SecondSucceeds) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto             items = integers({10, 20, 30});
  int              count = 0;

  auto r      = xpp::try_next(std::move(items), [&](int x) -> Promise<Result<int, int>> {
    count++;
    if (x == 10) {
      return xpp::resolve(Result<int, int>(err, -x));
    }
    return xpp::resolve(Result<int, int>(ok, x));
  })();
  int  result = r.await().unwrap();
  EXPECT_EQ(result, 20);
  EXPECT_EQ(count, 2);
}

TEST(TryNextTest, AllFailReturnsLastError) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto             items = integers({10, 20, 30});
  int              count = 0;

  auto r      = xpp::try_next(std::move(items), [&](int x) -> Promise<Result<int, int>> {
    count++;
    return xpp::resolve(Result<int, int>(err, -x));
  })();
  int  errval = r.await().unwrap_err();
  EXPECT_EQ(errval, -30); // last error
  EXPECT_EQ(count, 3);
}

TEST(TryNextTest, SingleItemSucceeds) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto items = integers({99});

  auto r = xpp::try_next(std::move(items), [&](int x) -> Promise<Result<int, int>> {
    return xpp::resolve(Result<int, int>(ok, x));
  })();
  EXPECT_EQ(r.await().unwrap(), 99);
}

TEST(TryNextTest, SingleItemFails) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto items = integers({7});

  auto r = xpp::try_next(std::move(items), [&](int x) -> Promise<Result<int, int>> {
    return xpp::resolve(Result<int, int>(err, x));
  })();
  EXPECT_EQ(r.await().unwrap_err(), 7);
}

/* ───────────────────── try_next: deferred ───────────────────── */

TEST(TryNextTest, DeferredFirstSucceeds) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto items = integers({10, 20, 30});

  auto async_result = xpp::async<Result<int, int>>();
  auto t            = schedule_resolve(async_result.second, Result<int, int>(ok, 42), 10);

  auto result =
    xpp::try_next(std::move(items), [&](int) { return std::move(async_result.first); })();
  EXPECT_EQ(result.await().unwrap(), 42);
}

TEST(TryNextTest, DeferredSecondSucceeds) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto             items = integers({10, 20, 30});
  int              count = 0;

  auto ar1 = xpp::async<Result<int, int>>();
  auto ar2 = xpp::async<Result<int, int>>();

  // r1 returns error at 10ms, r2 returns success at 20ms
  auto t1 = schedule_resolve(ar1.second, Result<int, int>(err, -1), 10);
  auto t2 = schedule_resolve(ar2.second, Result<int, int>(ok, 99), 20);

  auto result = xpp::try_next(std::move(items), [&](int) -> Promise<Result<int, int>> {
    if (++count == 1) return std::move(ar1.first);
    return std::move(ar2.first);
  })();
  EXPECT_EQ(result.await().unwrap(), 99);
  EXPECT_EQ(count, 2);
}

/* ───────────────────── try_next: string items ───────────────────── */

TEST(TryNextTest, StringItems) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  Vec<String> items;
  for (auto text : {"a", "b", "c"})
    items.push(String::from_utf8(text).unwrap());

  auto r = xpp::try_next(std::move(items), [](const String &s) -> Promise<Result<String, int>> {
    if (s == "b") {
      return xpp::resolve(Result<String, int>(ok, s));
    }
    return xpp::resolve(Result<String, int>(err, 0));
  })();
  EXPECT_EQ(r.await().unwrap(), "b");
}

/* ───────────────────── try_next: multi-type Result ───────────────── */

TEST(TryNextTest, OkAndErrDifferentTypes) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto items = integers({1, 2, 3});

  // Ok = String, Err = int
  auto r = xpp::try_next(std::move(items), [](int x) -> Promise<Result<String, int>> {
    if (x == 2) {
      return xpp::resolve(Result<String, int>(ok, String::from_utf8("success").unwrap()));
    }
    return xpp::resolve(Result<String, int>(err, x));
  })();
  EXPECT_EQ(r.await().unwrap(), "success");
}

} // namespace
} // namespace xpp
