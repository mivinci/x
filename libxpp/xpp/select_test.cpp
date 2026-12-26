/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "select.h"

#include <algorithm>
#include <cstddef>
#include <stdexcept>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/own.h>
#include <xpp/pair.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace {

TEST(SelectTest, FirstReadyPrioritySkipsOrdinaryInputsAndRandomDraws) {
  auto inbox = sync::mpsc::channel<int>(1);
  inbox.first.try_send(7).unwrap();
  sync::CancellationToken stop;
  stop.cancel();
  auto before = _::select_seed();
  auto result =
    XPP_SELECT((inbox.second.recv(), [](Option<int> message) { return message.unwrap(); }),
               (priority(stop.cancelled()), [] { return resolve(1); }),
               (priority(resolve()), [] { return 2; }));
  EXPECT_EQ(result.await(), 1);
  EXPECT_EQ(_::select_seed(), before);
  EXPECT_EQ(inbox.second.try_recv().unwrap(), 7);
  EXPECT_EQ(race(resolve(1), resolve(2)).await(), 1);
}

TEST(SelectTest, OrdinaryInputsIncludeTheFirstAndSkipSleepingBranches) {
  _::select_seed() = 619;
  unsigned wins[3] = {};
  for (int i = 0; i < 3000; ++i) {
    auto blocked = async<int>();
    auto chosen =
      XPP_SELECT((resolve(), [] { return 0; }), (std::move(blocked.first), [](int) { return -1; }),
                 (resolve(1), [](int v) { return v; }), (resolve(), [] { return 2; }))
        .await();
    ASSERT_GE(chosen, 0);
    ASSERT_LT(chosen, 3);
    ++wins[chosen];
    EXPECT_FALSE(blocked.second.is_pending());
  }
  for (auto count : wins) {
    EXPECT_GT(count, 850u);
    EXPECT_LT(count, 1150u);
  }
}

TEST(SelectTest, FirstReadyOrdinaryInputNeedsOnlyOneDraw) {
  _::select_seed() = 71;
  auto expected    = _::select_seed();
  auto index       = _::select_index(expected, 3);
  auto chosen   = XPP_SELECT((resolve(), [] { return 0u; }), (resolve(), [] { return 1u; }),
                             (resolve(), [] { return 2u; }));
  EXPECT_EQ(chosen.await(), index);
  EXPECT_EQ(_::select_seed(), expected);
}

TEST(SelectTest, ReleasesLosersBeforeTheOnlyHandlerStartsAndSuspends) {
  auto pending = async<void>();
  auto done    = async<int>();
  auto inbox   = sync::mpsc::channel<int>(1);
  inbox.first.try_send(42).unwrap();
  unsigned       calls  = 0;
  auto           chosen = XPP_SELECT((priority(std::move(pending.first)), [] { return -1; }),
                                     (priority(resolve(7)),
                            [&](int value) {
                              ++calls;
                              EXPECT_FALSE(pending.second.is_pending());
                              EXPECT_EQ(value, 7);
                              return std::move(done.first);
                            }),
                                     (inbox.second.recv(), [](Option<int> n) { return n.unwrap(); }));
  auto           node   = _::_extract_node(std::move(chosen));
  PromiseContext cx;
  ASSERT_FALSE(node->poll(cx));
  ASSERT_FALSE(node->poll(cx));
  EXPECT_EQ(inbox.second.try_recv().unwrap(), 42);
  done.second.resolve(9);
  EXPECT_EQ(node->poll(cx).unwrap(), 9);
  EXPECT_EQ(calls, 1u);
}

TEST(SelectTest, CancellationDropsWaitersAndThenTheChosenContinuation) {
  auto left  = sync::mpsc::channel<int>(1);
  auto right = sync::mpsc::channel<int>(1);
  auto take  = [](Option<int> value) { return value.unwrap(); };
  auto wait  = XPP_SELECT((left.second.recv(), take), (right.second.recv(), take));
  ASSERT_FALSE(timeout(0, std::move(wait)).await());
  left.first.try_send(1).unwrap();
  right.first.try_send(2).unwrap();
  auto done     = async<int>();
  auto selected = XPP_SELECT((priority(left.second.recv()),
                              [&](Option<int> v) {
                                EXPECT_EQ(v.unwrap(), 1);
                                return std::move(done.first);
                              }),
                             (right.second.recv(), take));
  EXPECT_FALSE(timeout(0, std::move(selected)).await());
  EXPECT_FALSE(done.second.is_pending());
  EXPECT_EQ(right.second.try_recv().unwrap(), 2);
}

TEST(SelectTest, MoveOnlyHandlerInputAndResultCanBeNested) {
  struct MoveHandler {
    Own<int>          increment;
    Promise<Own<int>> operator()(Own<int> input) {
      *input += *increment;
      return resolve(std::move(input));
    }
  };
  auto operand  = resolve(Own<int>(new int(40)));
  auto selected = XPP_SELECT((std::move(operand), MoveHandler{Own<int>(new int(2))}));
  EXPECT_EQ(*selected.await(), 42);
  int  a = 2, b = 3;
  auto nested = XPP_SELECT((resolve(), [a, b] {
    return XPP_SELECT((resolve<xpp::Pair<int, int>>({a, b}),
                       [](xpp::Pair<int, int> p) { return p.first + p.second; }));
  }));
  EXPECT_EQ(nested.await(), 5);
  XPP_SELECT((resolve<int &>(a), [](int &i) { ++i; })).await();
  EXPECT_EQ(a, 3);
}

TEST(SelectTest, InputHandlerAndContinuationFailuresEachReleaseSiblings) {
  auto sibling = async<int>();
  auto failed =
    XPP_SELECT((priority(lazy([]() -> int { throw std::domain_error("input"); })), [](int) {}),
               (std::move(sibling.first), [](int) {}));
  EXPECT_THROW(failed.await(), std::domain_error);
  EXPECT_FALSE(sibling.second.is_pending());
  auto thrown = XPP_SELECT((resolve(), [] { throw std::range_error("handler"); }));
  EXPECT_THROW(thrown.await(), std::range_error);
  auto asynchronous =
    XPP_SELECT((resolve(), [] { return lazy([] { throw std::overflow_error("continuation"); }); }));
  EXPECT_THROW(asynchronous.await(), std::overflow_error);
  auto empty = XPP_SELECT((resolve(), [] { return Promise<void>(); }));
  EXPECT_THROW(empty.await(), std::logic_error);
}

struct Trace {
  int      order[12] = {};
  unsigned count     = 0;
  int      ready     = -1;
};

struct Probe : _::PromiseNode<int> {
  Probe(Trace &trace, int id) : trace(trace), id(id) {}
  Option<int> poll(const PromiseContext &cx) override {
    trace.order[trace.count++] = id;
    if (trace.ready == id) return id;
    cx.consume_budget();
    cx.reschedule();
    return none;
  }
  Trace &trace;
  int    id;
};

TEST(SelectTest, SplitPassResumesOnAnotherThreadAndPreservesThePermutation) {
  Trace trace;
  auto  input = [&](int id) {
    return xpp::make_pair(_::make_pending<int, Probe>(nullptr, trace, id), [](int v) { return v; });
  };
  auto node = _::_extract_node(xpp::select(input(0), input(1), input(2), input(3)));
  auto part = [&](unsigned credits) {
    PromiseContext cx;
    while (cx.remaining_budget() > credits)
      cx.consume_budget();
    EXPECT_FALSE(node->poll(cx));
  };
  part(1);
  ASSERT_EQ(trace.count, 1u);
  std::thread(part, 3).join();
  ASSERT_EQ(trace.count, 4u);
  part(4);
  ASSERT_EQ(trace.count, 8u);
  EXPECT_TRUE(std::equal(trace.order, trace.order + 4, trace.order + 4));
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(std::count(trace.order, trace.order + 4, i), 1);
  trace.ready = trace.order[3];
  EXPECT_EQ(node->poll(PromiseContext()).unwrap(), trace.ready);
  EXPECT_EQ(trace.count, 12u);
}

#if XPP_HAS_COROUTINES
TEST(SelectTest, CoroutineHandlerRetainsItsClosureAcrossSuspension) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      operation = []() -> Promise<int> {
    // End the temporary closure's lifetime before suspension. GCC 12 can
    // destroy an init-capture twice when constructed inside co_await.
    auto choice = XPP_SELECT((resolve(3), [add = Own<int>(new int(4))](int v) -> Promise<int> {
      co_await after(1);
      co_return v + *add;
    }));
    co_return co_await std::move(choice);
  };
  EXPECT_EQ(operation().await(), 7);
}
#endif

} // namespace
} // namespace xpp
