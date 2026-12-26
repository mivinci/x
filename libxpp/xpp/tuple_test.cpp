/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/enum.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/tuple.h>

namespace {

using xpp::get;
using xpp::Tuple;
using Owner = xpp::Own<int>;

struct Empty {};
struct Immovable {
  Immovable()                  = default;
  Immovable(const Immovable &) = delete;
};
struct ThrowingMove {
  ThrowingMove(ThrowingMove &&) noexcept(false) {}
};
struct ExplicitMove {
  ExplicitMove()                     = default;
  ExplicitMove(const ExplicitMove &) = delete;
  explicit ExplicitMove(ExplicitMove &&) noexcept {}
};
struct ExplicitCopy {
  ExplicitCopy() = default;
  explicit ExplicitCopy(const ExplicitCopy &) noexcept {}
  ExplicitCopy(ExplicitCopy &&) = default;
};

template <class T, class = void> struct CanMakeTuple : std::false_type {};
template <class T>
struct CanMakeTuple<T, decltype(void(xpp::make_tuple(std::declval<T>())))> : std::true_type {};

static_assert(sizeof(Tuple<Empty, Owner>) == sizeof(Owner), "empty element adds no storage");
static_assert(!std::is_default_constructible<Tuple<int &>>::value, "references need a value");
static_assert(!std::is_constructible<Tuple<int &>, int>::value, "mutable reference to temporary");
static_assert(!std::is_constructible<Tuple<const int &>, int>::value, "temporary would dangle");
static_assert(!std::is_constructible<Tuple<const int &>, short &>::value, "converted temporary");
static_assert(std::is_constructible<Tuple<const int &>, int &>::value, "const borrow");
static_assert(!std::is_constructible<Tuple<int &&>, int>::value, "rvalue would dangle");
static_assert(!std::is_assignable<Tuple<const int &> &, Tuple<const int &>>::value, "read only");
static_assert(!std::is_constructible<xpp::Pair<const int &, int>, int, int>::value,
              "pair cannot borrow a temporary");
static_assert(!std::is_constructible<xpp::Pair<int &&, int>, int, int>::value, "rvalue borrow");
static_assert(!std::is_default_constructible<xpp::Pair<int &, int>>::value, "unbound reference");
static_assert(!std::is_constructible<Tuple<int, int>, int>::value, "wrong arity");
static_assert(!std::is_constructible<Tuple<Owner>, Owner &>::value, "cannot copy an owner");
static_assert(!CanMakeTuple<Owner &>::value, "factory cannot copy an owner");
static_assert(!std::is_copy_constructible<Tuple<Owner>>::value, "move-only tuple");
static_assert(!std::is_move_constructible<Tuple<Immovable>>::value, "immovable tuple");
static_assert(std::is_nothrow_move_constructible<Tuple<Owner, int &>>::value, "nothrow move");
static_assert(!std::is_nothrow_move_constructible<Tuple<int, ThrowingMove>>::value,
              "throwing move");
static_assert(!std::is_default_constructible<Tuple<ThrowingMove>>::value, "no default constructor");

TEST(PairTest, MembersAndFactoryPreserveValueSemantics) {
  constexpr xpp::Pair<int, int *> empty;
  static_assert(empty.first == 0 && empty.second == nullptr, "value initialization");
  ExplicitCopy source;
  auto         pair = xpp::make_pair(ExplicitMove{}, source);
  static_assert(std::is_same<decltype(pair), xpp::Pair<ExplicitMove, ExplicitCopy>>::value,
                "directly construct move-only and explicitly copyable elements");
  constexpr auto bounds = xpp::make_pair(3, 7);
  static_assert(bounds == xpp::make_pair(3L, 7L), "heterogeneous pair comparison");
  static_assert(noexcept(xpp::make_pair(1, 2)), "infallible elements");
  static_assert(!noexcept(xpp::make_pair(std::declval<ThrowingMove>(), 0)), "throwing element");
  int                           n      = bounds.first;
  auto                          values = xpp::make_pair(n, Owner(new int(bounds.second)));
  xpp::Pair<int &, const int &> refs{n, *values.second};
  refs.first = refs.second;
  EXPECT_EQ(n, 7);
  EXPECT_EQ(values.first, 3);
  auto moved = std::move(values);
  EXPECT_FALSE(values.second);
  ASSERT_TRUE(moved.second);
  EXPECT_EQ(*moved.second, 7);
}

TEST(TupleTest, EmptyAndDefaultConstructedValues) {
  static_assert(std::tuple_size<Tuple<>>::value == 0, "empty tuple");
  EXPECT_EQ(xpp::make_tuple(), Tuple<>());
  Tuple<int, int *, Owner> values;
  EXPECT_EQ(get<0>(values), 0);
  EXPECT_EQ(get<1>(values), nullptr);
  EXPECT_FALSE(get<2>(values));
}

TEST(TupleTest, RepeatedTypesAndConstAccess) {
  int  value       = 3;
  auto values      = xpp::make_tuple(value, value);
  get<1>(values)   = 5;
  const auto &view = values;
  static_assert(std::is_same<decltype(get<0>(view)), const int &>::value, "const element");
  static_assert(std::is_same<decltype(get<1>(std::move(view))), const int &&>::value,
                "const rvalue");
  EXPECT_EQ(view, xpp::make_tuple(3L, 5L));
  EXPECT_NE(view, xpp::make_tuple(3, 3));
  EXPECT_EQ(value, 3);
  Tuple<Empty, Empty> empty;
  EXPECT_NE(&get<0>(empty), &get<1>(empty));
}

TEST(TupleTest, MovesOwnershipOutOfAnRvalue) {
  Owner owner(new int(42));
  auto  values = xpp::make_tuple(std::move(owner));
  EXPECT_FALSE(owner);
  Owner result = get<0>(std::move(values));
  EXPECT_FALSE(get<0>(values));
  ASSERT_TRUE(result);
  EXPECT_EQ(*result, 42);
}

TEST(TupleTest, ConstTuplesPreserveMutableReferences) {
  int                value = 1;
  const Tuple<int &> refs(value);
  static_assert(std::is_same<decltype(get<0>(std::move(refs))), int &>::value, "borrowed element");
  get<0>(refs) = 9;
  EXPECT_EQ(value, 9);

  auto                      handler = [value](int n) mutable { return ++value + n; };
  const xpp::Enum<int, int> choice(xpp::InPlaceIndex<1>{}, 1);
  EXPECT_EQ(xpp::match(choice, handler), 11);
  EXPECT_EQ(xpp::match(choice, handler), 12);
}

TEST(TupleTest, AssignsThroughReferencesWithoutRebinding) {
  int          a = 1;
  int          b = 2;
  Tuple<int &> target(a), source(b);
  target = source;
  EXPECT_EQ(a, 2);
  b      = 3;
  target = std::move(source);
  EXPECT_EQ(a, 3);
  EXPECT_EQ(&get<0>(target), &a);
}

#if defined(__cpp_structured_bindings)
TEST(PairTest, StructuredBindingsBorrowMembers) {
  auto values          = xpp::make_pair(4, Owner(new int(5)));
  auto &[count, owner] = values;
  count                = *owner;
  EXPECT_EQ(values.first, 5);
}

TEST(TupleTest, StructuredBindingsPreserveReferencesAndMoveValues) {
  int                     value = 3;
  const Tuple<int &, int> refs(value, 7);
  static_assert(std::tuple_size<decltype(refs)>::value == 2, "arity");
  static_assert(std::is_same<std::tuple_element<0, decltype(refs)>::type, int &>::value,
                "reference");
  auto &[borrowed, number] = refs;
  borrowed                 = number;
  EXPECT_EQ(value, 7);
  auto [owner] = xpp::make_tuple(Owner(new int(11)));
  EXPECT_EQ(*owner, 11);
}
#endif

} // namespace
