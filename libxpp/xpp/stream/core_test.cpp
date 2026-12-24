/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/box.h>
#include <xpp/own.h>
#include <xpp/stream/core.h>
#include <xpp/task/spawn.h>

namespace xpp {
namespace {

struct Numbers final : _::StreamSource<int> {
  explicit Numbers(int count) : count(count) {}

  _::StreamStep<int> poll_next(const PromiseContext &cx, _::StreamBudget &budget) override {
    if (seen == count) return Option<int>(none);
    if (!budget.allow(cx)) return none;
    budget.consumed(cx);
    return Option<int>(++seen);
  }

  void detach() noexcept override {}

  int count;
  int seen = 0;
};

Stream<int> numbers(int count) {
  return _::make_stream<int, Numbers>(count);
}

static_assert(!std::is_copy_constructible<Stream<int>>::value, "one cursor owns the source");
static_assert(std::is_nothrow_move_constructible<Stream<int>>::value,
              "a move transfers the cursor");

TEST(StreamTest, PollOrderAndOutstandingRequestsSurviveMoves) {
  auto source = numbers(5);
  auto first  = source.next();
  auto second = source.next();
  EXPECT_EQ(second.await().unwrap(), 1);
  EXPECT_THROW(std::move(source).take(1), std::logic_error);
  auto moved = std::move(source);
  EXPECT_THROW(source.next(), std::logic_error);
  EXPECT_EQ(first.await().unwrap(), 2);
  auto next = moved.next();
  moved     = numbers(1);
  EXPECT_EQ(next.await().unwrap(), 3);
  EXPECT_EQ(moved.next().await().unwrap(), 1);
  EXPECT_FALSE(moved.next().await());
  EXPECT_FALSE(moved.next().await());
  EXPECT_FALSE(std::move(moved).take(8).next().await());
  EXPECT_EQ(numbers(1).next().await().unwrap(), 1);
}

TEST(StreamTest, ACompletedChildStopsBorrowingWhileAllStillWaits) {
  auto           stream = numbers(3);
  auto           gate   = async<void>();
  auto           both   = _::_extract_node(all(stream.next(), std::move(gate.first)));
  PromiseContext cx;
  ASSERT_FALSE(both->poll(cx));
  EXPECT_EQ(stream.next().await().unwrap(), 2);
  auto end = std::move(stream).take(1);
  both.reset();
  EXPECT_FALSE(gate.second.is_pending());
  EXPECT_EQ(end.next().await().unwrap(), 3);
  EXPECT_FALSE(end.next().await());
}

TEST(StreamTest, OverlapRejectsOnlyTheSecondRequestAndPreservesTheFirst) {
  auto stream = numbers(66).filter([](int value) { return value > 64; });
  auto first  = _::_extract_node(stream.next());
  auto second = stream.next();
  ASSERT_FALSE(first->poll(PromiseContext{}));
  EXPECT_THROW(second.await(), std::logic_error);
  EXPECT_THROW(std::move(stream).take(0), std::logic_error);
  auto result = first->poll(PromiseContext{});
  ASSERT_TRUE(result && result.unwrap());
  EXPECT_EQ(result.unwrap().unwrap(), 65);
  auto tail = std::move(stream).take(1);
  EXPECT_EQ(tail.next().await().unwrap(), 66);
  EXPECT_FALSE(tail.next().await());
}

TEST(StreamTest, DroppingAnUnpolledPullAllowsTheStreamToBeTransformed) {
  auto stream = numbers(2);
  {
    auto request = stream.next();
    EXPECT_THROW(std::move(stream).map([](int i) { return i; }), std::logic_error);
  }
  auto tail = std::move(stream).map([](int i) { return 3 * i; });
  EXPECT_EQ(tail.next().await().unwrap(), 3);
  EXPECT_EQ(tail.next().await().unwrap(), 6);
}

TEST(StreamTest, FilterMapAndTakeAreLazyAndReleaseAtTheLimit) {
  int  examined = 0;
  int  mapped   = 0;
  auto owner    = Arc<int>::make(3);
  auto weak     = Arc<int>::downgrade(owner);
  auto stream   = numbers(6)
                  .filter([&](const int &n) {
                    ++examined;
                    return n % 2 == 0;
                  })
                  .map([owner, &mapped](int n) {
                    ++mapped;
                    return n * *owner;
                  })
                  .take(2);
  owner = Arc<int>::make(0);
  EXPECT_EQ(examined, 0);
  EXPECT_EQ(mapped, 0);
  EXPECT_EQ(stream.next().await().unwrap(), 6);
  EXPECT_FALSE(weak.is_expired());
  EXPECT_EQ(stream.next().await().unwrap(), 12);
  EXPECT_TRUE(weak.is_expired());
  EXPECT_FALSE(stream.next().await());
  EXPECT_EQ(examined, 4);
  EXPECT_EQ(mapped, 2);
  auto empty = numbers(1)
                 .map([&](int value) {
                   ++mapped;
                   return value;
                 })
                 .take(0);
  EXPECT_FALSE(empty.next().await());
  EXPECT_EQ(mapped, 2);
}

TEST(StreamTest, PreservesNestedOptionsAndNativeOwners) {
  auto nested = numbers(1).map([](int) { return Option<int>(none); });
  auto item   = nested.next().await();
  ASSERT_TRUE(item);
  EXPECT_FALSE(item.unwrap());
  EXPECT_FALSE(nested.next().await());

  auto stream = numbers(5)
                  .map([](int i) { return Arc<int>::make(i); })
                  .filter([](const Arc<int> &i) { return *i > 2; })
                  .map([](Arc<int> i) { return Box<int>::from_raw(new int(*i)); })
                  .filter([](const Box<int> &i) { return *i < 5; });
  EXPECT_EQ(*stream.next().await().unwrap(), 3);
  EXPECT_EQ(*stream.next().await().unwrap(), 4);
  EXPECT_FALSE(stream.next().await());
}

TEST(StreamTest, NextResultContinuesAfterAnErrorAndReleasesBeforeThen) {
  using Item  = Result<Own<int>, Own<int>>;
  auto stream = numbers(3).map([](int n) {
    if (n == 2) return Item(err, Own<int>(new int(n)));
    return Item(ok, Own<int>(new int(n)));
  });
  auto second = stream.next_result().then([&](Result<Option<Own<int>>, Own<int>> first) {
    EXPECT_EQ(*first.unwrap().unwrap(), 1);
    return stream.next_result();
  });
  EXPECT_EQ(*second.await().unwrap_err(), 2);
  auto last = std::move(stream).take(1);
  EXPECT_EQ(*last.next_result().await().unwrap().unwrap(), 3);
  EXPECT_FALSE(last.next_result().await().unwrap());

  auto events = numbers(2).map(
    [](int n) { return n == 1 ? Result<void, int>(ok) : Result<void, int>(err, n); });
  EXPECT_TRUE(events.next_result().await().unwrap());
  EXPECT_EQ(events.next_result().await().unwrap_err(), 2);
  EXPECT_FALSE(events.next_result().await().unwrap());
}

TEST(StreamTest, CallbackFailureReleasesInputAndFusesTheStream) {
  auto stream = numbers(3).map([](int value) {
    if (value == 2) throw std::domain_error("mapper failed");
    return value;
  });
  EXPECT_EQ(stream.next().await().unwrap(), 1);
  EXPECT_THROW(stream.next().await(), std::domain_error);
  EXPECT_FALSE(stream.next().await());
}

TEST(StreamTest, FoldPreservesOrderWithMoveOnlyValuesAndAnEmptySeed) {
  auto empty = numbers(0).fold(42, [](int total, int item) { return total + item; });
  EXPECT_EQ(empty.await(), 42);
  auto sum = numbers(3)
               .map([](int value) { return Own<int>(new int(value)); })
               .fold(Own<int>(new int(0)), [](Own<int> state, Own<int> item) {
                 *state = *state * 10 + *item;
                 return state;
               });
  EXPECT_EQ(*sum.await(), 123);
}

TEST(StreamTest, FoldKeepsAnOwnedAccumulatorAcrossTurns) {
  auto sum = numbers(257).fold(Arc<int>::make(1), [](Arc<int> counter, int item) {
    *counter += item;
    return counter;
  });
  EXPECT_EQ(*sum.await(), 1 + 257 * 258 / 2);
}

TEST(StreamTest, FilteringYieldsButIndependentSinglePollReadsGetFreshBudgets) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      stream = numbers(257);
  for (int i = 1; i <= 257; ++i) {
    auto item = timeout(0, stream.next()).await();
    ASSERT_TRUE(item && item.unwrap());
    EXPECT_EQ(item.unwrap().unwrap(), i);
  }
  auto eof = timeout(0, stream.next()).await();
  ASSERT_TRUE(eof);
  EXPECT_FALSE(eof.unwrap());

  int  seen    = 0;
  auto skipped = numbers(512).filter([&](const int &) {
    ++seen;
    return false;
  });
  EXPECT_FALSE(timeout(0, skipped.next()).await());
  EXPECT_EQ(seen, 64);
  auto other = spawn_local([&] { return seen; }).join();
  EXPECT_FALSE(skipped.next().await());
  EXPECT_EQ(other.await(), 128);
  EXPECT_EQ(seen, 512);
}

#if XPP_HAS_COROUTINES
Promise<int> sum_stream(Stream<int> input, int &seen) {
  int total = 0;
  while (auto item = co_await input.next()) {
    ++seen;
    total += item.unwrap();
  }
  co_return total;
}

TEST(StreamTest, ConsecutiveCoroutinePullsShareATurn) {
  EventLoop loop;
  WaitScope scope(loop);
  int       seen   = 0;
  auto      reader = spawn_local([&] { return sum_stream(numbers(512), seen); }).join();
  auto      other  = spawn_local([&] { return seen; }).join();
  EXPECT_EQ(reader.await(), 512 * 513 / 2);
  EXPECT_EQ(other.await(), 64);
  EXPECT_EQ(seen, 512);
}
#endif

} // namespace
} // namespace xpp
