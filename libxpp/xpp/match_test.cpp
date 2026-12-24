/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * match_test.cpp - Typed dispatch over Enum alternatives.
 */

#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/enum.h>

namespace {

TEST(MatchTest, SelectsExactTypeInAnyOrderAndCallsOnlyOneHandler) {
  using Number = xpp::Enum<int, short, double>;
  Number value(xpp::InPlaceIndex<1>{}, 7);
  int    calls = 0;
  xpp::match(
    value, [](double) { FAIL(); },
    [&calls](short &n) {
      ++calls;
      ++n;
    },
    [](int) { FAIL(); });
  EXPECT_EQ(calls, 1);
  EXPECT_EQ(value.get<1>(), 8);
}

TEST(MatchTest, RepeatedTypesShareOneHandlerAndUseTheActiveIndex) {
  using Value = xpp::Enum<int, int>;
  Value first(xpp::InPlaceIndex<0>{}, 10);
  Value second(xpp::InPlaceIndex<1>{}, 20);
  int   calls    = 0;
  auto  add_call = [calls](int n) mutable noexcept { return n + ++calls; };
  EXPECT_EQ(xpp::match(first, add_call), 11);
  EXPECT_EQ(xpp::match(second, add_call), 22);
}

using Pointer = std::unique_ptr<int>;
using Choice  = xpp::Enum<int, Pointer>;

TEST(MatchTest, PreservesMutableAndConstReferences) {
  Choice        value(Pointer(new int(3)));
  const Choice &view = value;

  auto &&ref =
    xpp::match(value, [](Pointer &p) -> int & { return *p; }, [](int &n) -> int & { return n; });
  static_assert(std::is_same<decltype(ref), int &>::value, "mutable reference");
  ref = 9;

  auto &&read = xpp::match(
    view, [](const int &n) -> const int & { return n; },
    [](const Pointer &p) -> const int & { return *p; });
  static_assert(std::is_same<decltype(read), const int &>::value, "const reference");
  EXPECT_EQ(&read, value.get<Pointer>().get());
  EXPECT_EQ(read, 9);
}

TEST(MatchTest, MovesPayloadIntoByValueHandlerAndReturnsMoveOnlyResult) {
  Choice value(Pointer(new int(42)));
  int   *original = value.get<Pointer>().get();
  auto   result   = xpp::match(
    std::move(value), [](Pointer p) { return p; }, [](int n) { return Pointer(new int(n)); });
  EXPECT_EQ(result.get(), original);
  EXPECT_EQ(value.get<Pointer>(), nullptr);
}

TEST(MatchTest, PreservesRvalueReferences) {
  Choice value(42);
  auto &&ref = xpp::match(
    std::move(value), [](Pointer &&p) -> int && { return std::move(*p); },
    [](int &&n) -> int && { return std::move(n); });
  static_assert(std::is_same<decltype(ref), int &&>::value, "rvalue reference");
  EXPECT_EQ(&ref, &value.get<int>());
}

TEST(MatchTest, PreservesConstRvalueReferences) {
  const xpp::Enum<int, int> value(xpp::InPlaceIndex<1>{}, 42);

  auto &&ref =
    xpp::match(std::move(value), [](const int &&n) -> const int && { return std::move(n); });
  static_assert(std::is_same<decltype(ref), const int &&>::value, "const rvalue reference");
  EXPECT_EQ(&ref, &value.get<1>());
}

TEST(MatchDeathTest, PanicsOnValuelessEnum) {
  GTEST_FLAG_SET(death_test_style, "threadsafe");
  struct ThrowOnMove {
    ThrowOnMove() = default;
    ThrowOnMove(ThrowOnMove &&) {
      throw std::runtime_error("move");
    }
  };
  using Value = xpp::Enum<int, ThrowOnMove>;
  Value value(1);
  Value source(xpp::InPlaceIndex<1>{});
  ASSERT_THROW(value = std::move(source), std::runtime_error);
  EXPECT_DEATH(xpp::match(value, [](int) {}, [](ThrowOnMove &) {}), "match on a valueless Enum");
}

} // namespace
