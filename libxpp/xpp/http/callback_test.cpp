/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "callback.h"

#include <cstdint>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/compiler.h>
#include <xpp/event.h>
#include <xpp/http/router.h>

namespace xpp {
namespace http {
namespace {

TEST(HttpCallbackTest, HandlerCopiesOwnIndependentMutableCaptures) {
  EventLoop         loop;
  WaitScope         scope(loop);
  uint16_t          next    = 200;
  Router::HandlerFn handler = [next](Request) mutable {
    return xpp::resolve(Result<Response>(ok, Response::builder().status(next++).body()));
  };
  const auto worker = handler;
  auto       moved  = std::move(handler);
  EXPECT_FALSE(handler);
  EXPECT_EQ(moved(Request()).await().unwrap().status_code(), 200);
  EXPECT_EQ(moved(Request()).await().unwrap().status_code(), 201);
  EXPECT_EQ(worker(Request()).await().unwrap().status_code(), 200);
}

TEST(HttpCallbackTest, MoveAndResetReleaseOverAlignedTargetsOnce) {
  struct alignas(128) Counter {
    Arc<int> token;
    int      calls;
    int      operator()() {
      EXPECT_EQ(reinterpret_cast<uintptr_t>(this) % alignof(Counter), 0u);
      return ++calls;
    }
  };
  auto            token  = Arc<int>::make(0);
  Callback<int()> first  = Counter{token, 0};
  auto            second = first;
  EXPECT_EQ(first(), 1);
  EXPECT_EQ(second(), 1);
  EXPECT_EQ(token.strong_count(), 3u);
  first = std::move(second);
  EXPECT_FALSE(second);
  EXPECT_EQ(token.strong_count(), 2u);
  EXPECT_EQ(first(), 2);
  first.reset();
  EXPECT_FALSE(first);
  EXPECT_EQ(token.strong_count(), 1u);
}

#if XPP_HAS_EXCEPTIONS
TEST(HttpCallbackTest, FailedCopyAssignmentPreservesBothTargets) {
  struct CopyError {};
  struct Target {
    explicit Target(Arc<int> token) : token(std::move(token)) {}
    Target(const Target &other) : token(other.token) {
      throw CopyError();
    }
    Target(Target &&) noexcept(false) = default;
    int operator()() const {
      return *token;
    }
    Arc<int> token;
  };
  auto            token  = Arc<int>::make(7);
  Callback<int()> source = Target(token);
  Callback<int()> dest   = [] { return 42; };
  EXPECT_THROW(dest = source, CopyError);
  EXPECT_EQ(dest(), 42);
  EXPECT_EQ(source(), 7);
  EXPECT_EQ(token.strong_count(), 2u);
}
#endif

TEST(HttpCallbackTest, NullFunctionPointerClearsAndEmptyCallPanics) {
  int (*increment)(int) = [](int n) { return n + 1; };
  Callback<int(int)> fn = increment;
  EXPECT_EQ(fn(2), 3);
  increment = nullptr;
  fn        = increment;
  EXPECT_EQ(fn, nullptr);
  EXPECT_DEATH_IF_SUPPORTED(fn(2), "empty HTTP callback");
}

} // namespace
} // namespace http
} // namespace xpp
