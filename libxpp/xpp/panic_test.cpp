/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * panic_test.cpp - Tests for XPP_PANIC / XPP_ASSERT / XPP_DEBUG_ASSERT.
 *
 * Panics terminate the process, so we rely on gtest's death tests with
 * "threadsafe" style (re-exec rather than fork, ASan-safe).
 */

#include <csignal>
#include <cstddef>
#include <cstdlib>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/enum.h>
#include <xpp/panic.h>
#include <xpp/promise.h>

extern "C" {
#include <x/base/log.h>
}

/* ── XPP_PANIC ── */

TEST(PanicDeathTest, UnconditionalPanicAborts) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH({ XPP_PANIC("boom"); }, "boom");
}

TEST(PanicDeathTest, PanicMessageIncludesFileAndLine) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  // The default xLog fallback prints "panic at <file>:<line>: <msg>".
  EXPECT_DEATH({ XPP_PANIC("custom message"); }, "panic at .*panic_test\\.cpp:.*custom message");
}

TEST(PanicDeathTest, PanicFormatsArguments) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH(
    { XPP_PANIC("idx %d out of range (size=%d)", 7, 4); }, "idx 7 out of range \\(size=4\\)");
}

/* ── XPP_ASSERT ── */

TEST(PanicTest, AssertPassesWhenTrue) {
  // Should not panic; reaches the next line.
  XPP_ASSERT(1 + 1 == 2, "math holds");
  SUCCEED();
}

TEST(PanicDeathTest, AssertAbortsWhenFalse) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH({ XPP_ASSERT(false, "should fail"); }, "assertion failed: false .* should fail");
}

TEST(PanicDeathTest, AssertIncludesStringifiedCondition) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  int x = 0;
  EXPECT_DEATH({ XPP_ASSERT(x > 0, "x must be positive"); }, "x > 0");
  EXPECT_DEATH({ XPP_ASSERT(x % 2 == 1, "odd: %d", x); }, "x % 2 == 1 .* odd: 0");
}

TEST(PanicDeathTest, AssertFormatsArguments) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  std::size_t idx = 7, size = 4;
  EXPECT_DEATH(
    { XPP_ASSERT(idx < size, "idx=%zu size=%zu", idx, size); },
    "assertion failed: idx < size .* idx=7 size=4");
}

/* ── XPP_DEBUG_ASSERT ── */

#if XPP_DEBUG
TEST(PanicDeathTest, DebugAssertAbortsInDebugBuild) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH({ XPP_DEBUG_ASSERT(false, "debug check"); }, "debug check");
}
#else
TEST(PanicTest, DebugAssertCompiledOutInReleaseBuild) {
  // With NDEBUG defined, XPP_DEBUG_ASSERT(false, ...) must be a no-op.
  XPP_DEBUG_ASSERT(false, "this must not abort");
  SUCCEED();
}
#endif

/* ── Throw handlers ── */

TEST(PanicTest, EmptyPromiseThrowsLogicErrorByDefault) {
  EXPECT_THROW(xpp::Promise<int>().await(), std::logic_error);
}

TEST(PanicDeathTest, RestoredThrowHandlerReceivesMessageAndLocation) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_EXIT(
    {
      xpp::ThrowHandler handler = [](const char *message, const char *file, int line) {
        if (message && *message && file && *file && line > 0) std::_Exit(42);
        std::_Exit(1);
      };
      auto previous = xpp::set_throw_handler(handler);
      auto saved    = xpp::set_throw_handler(previous);
      auto restored = xpp::set_throw_handler(saved);
      if (previous || saved != handler || restored != previous) std::_Exit(2);
      xpp::Promise<int>().await();
    },
    ::testing::ExitedWithCode(42), "");
}

TEST(PanicDeathTest, ReturningThrowHandlerAborts) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  auto run = [] {
    xpp::set_throw_handler([](const char *, const char *, int) {});
    xpp::Promise<int>().await();
  };
#if defined(GTEST_OS_WINDOWS) || defined(GTEST_OS_FUCHSIA)
  EXPECT_DEATH(run(), "");
#else
  EXPECT_EXIT(run(), ::testing::KilledBySignal(SIGABRT), "");
#endif
}

/* ── Integration with xLog callback ── */

namespace {
struct CapturedPanic {
  std::string msg;
  bool        had_backtrace = false;
  int         count         = 0;
};

void capture_panic(const char *msg, const char *backtrace, void *ud) {
  auto *cap          = static_cast<CapturedPanic *>(ud);
  cap->msg           = msg ? msg : "";
  cap->had_backtrace = (backtrace != nullptr);
  cap->count++;
  // Don't return — the contract says fatal callbacks must abort. Calling
  // std::abort() here is harmless; xLog will call it after we return too.
  std::abort();
}
} // namespace

TEST(PanicDeathTest, RoutesThroughXLogCallback) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH(
    {
      static CapturedPanic cap;
      xLogSetCallback(capture_panic, &cap);
      XPP_PANIC("routed");
    },
    "");
}

/* ── Enum panic paths ── */

TEST(PanicDeathTest, EnumGetWrongType) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH(([] {
                 xpp::Enum<int, double> v(3.14);
                 (void)v.get<int>();
               }()),
               "get<T>\\(\\) on Enum holding a different type");
}

TEST(PanicTest, EnumGetCorrectType) {
  xpp::Enum<int, double> v(42);
  EXPECT_EQ(v.get<int>(), 42);
}

TEST(EnumTest, FailedReplacementLeavesNoActiveAlternativeAndAllowsReassignment) {
  struct Payload {
    explicit Payload(int &live) : live(live) {
      ++live;
    }
    Payload(Payload &&other) : live(other.live) {
      throw std::runtime_error("move");
    }
    ~Payload() {
      --live;
    }
    int &live;
  };
  using Value = xpp::Enum<int, Payload>;
  static_assert(!std::is_constructible<Value, double>::value, "only declared alternatives fit");
  int live = 0;
  {
    Value source(xpp::InPlaceIndex<1>{}, live);
    Value target(42);
    EXPECT_THROW(target = std::move(source), std::runtime_error);
    EXPECT_FALSE(target.is<int>());
    EXPECT_FALSE(target.is<Payload>());
    EXPECT_FALSE(target.is<double>());
    target = Value(7);
    EXPECT_EQ(target.get<int>(), 7);
    EXPECT_EQ(live, 1);
  }
  EXPECT_EQ(live, 0);
}

TEST(PanicDeathTest, EnumGetWrongIndex) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  EXPECT_DEATH(([] {
                 xpp::Enum<int, double> v(xpp::InPlaceIndex<1>{}, 3.14);
                 (void)v.get<0>();
               }()),
               "get<N>\\(\\) on Enum holding a different alternative");
}
