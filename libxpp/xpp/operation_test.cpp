/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <exception>
#include <stdexcept>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/arc.h>
#include <xpp/io/simplex.h>
#include <xpp/io/utils.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/operation.h>
#include <xpp/task/spawn.h>

namespace xpp {
namespace {

static_assert(!std::is_copy_constructible<Operation<int>>::value, "one operation handle");
static_assert(std::is_nothrow_move_constructible<Operation<int>>::value, "stable moves");
static_assert(std::is_same<decltype(std::declval<Operation<int> &>().wait()), Promise<int>>::value,
              "each wait is an ordinary promise");

TEST(OperationTest, ReadExactKeepsItsOffsetAndReadSlotAcrossTimeout) {
  auto pipe     = io::simplex(2);
  char bytes[3] = {};
  auto read     = io::read_exact(pipe.first, bytes, 2).into_operation();
  ASSERT_EQ(pipe.second.write("A", 1).await().unwrap(), 1u);
  ASSERT_FALSE(timeout(0, read.wait()).await());
  EXPECT_STREQ(bytes, "A");
  char tail = 0;
  EXPECT_THROW(timeout(0, pipe.first.read(&tail, 1)).await(), std::logic_error);
  ASSERT_EQ(pipe.second.write("BC", 2).await().unwrap(), 2u);
  ASSERT_TRUE(read.wait().await());
  ASSERT_STREQ(bytes, "AB");
  ASSERT_EQ(pipe.first.read(&tail, 1).await().unwrap(), 1u);
  EXPECT_EQ(tail, 'C');
}

TEST(OperationTest, WriteAllDoesNotReplayBytesAfterTimeout) {
  auto pipe  = io::simplex(1);
  auto write = io::write_all(pipe.second, "AB", 2).into_operation();
  race(write.wait().discard(), resolve()).await();
  ASSERT_FALSE(timeout(0, write.wait()).await());
  char bytes[3] = {};
  ASSERT_EQ(pipe.first.read(bytes, 1).await().unwrap(), 1u);
  auto done = timeout(0, write.wait()).await();
  ASSERT_TRUE(done);
  ASSERT_TRUE(done.unwrap());
  ASSERT_EQ(pipe.first.read(bytes + 1, 1).await().unwrap(), 1u);
  EXPECT_STREQ(bytes, "AB");
}

// Each byte completes on the loop before the parent polls its child again.
struct PostedBytes {
  io::SimplexReader &reader;
  io::SimplexWriter &writer;

  Promise<io::Result<size_t>> read(void *dst, size_t) {
    return spawn_local([this, dst] { return reader.read(dst, 1); }).join();
  }
  Promise<io::Result<size_t>> write(const void *src, size_t) {
    return spawn_local([this, src] { return writer.write(src, 1); }).join();
  }
};

TEST(OperationTest, DroppingWaitPreservesCompletedButUnclaimedChildTransfers) {
  EventLoop   loop;
  WaitScope   scope(loop);
  auto        pipe = io::simplex(3);
  PostedBytes stream{pipe.first, pipe.second};
  char        bytes[3] = {};
  auto        write    = io::write_all(stream, "AB", 2).into_operation();
  auto        read     = io::read_exact(stream, bytes, 2).into_operation();
  {
    PromiseContext cx;
    auto           writing = _::_extract_node(write.wait());
    ASSERT_FALSE(writing->poll(cx));
    loop.run(RunMode::NoWait);
    auto reading = _::_extract_node(read.wait());
    ASSERT_FALSE(reading->poll(cx));
    loop.run(RunMode::NoWait);
    // Both children transferred A. Neither parent has seen its byte count.
    ASSERT_STREQ(bytes, "A");
  }
  ASSERT_TRUE(write.wait().await());
  // Only B should occupy the pipe. A replayed A would leave one free slot.
  ASSERT_EQ(pipe.second.write("CD", 2).await().unwrap(), 2u);
  ASSERT_TRUE(read.wait().await());
  ASSERT_STREQ(bytes, "AB");
  ASSERT_EQ(pipe.first.read(bytes, 2).await().unwrap(), 2u);
  EXPECT_STREQ(bytes, "CD");
}

TEST(OperationTest, FirstPollClaimsTheWaitAndDroppingItAllowsHandoff) {
  auto           pending = async<Own<int>>();
  auto           op      = std::move(pending.first).into_operation();
  auto           earlier = op.wait();
  auto           owner   = _::_extract_node(op.wait());
  auto           next    = op.wait();
  PromiseContext cx;
  ASSERT_FALSE(owner->poll(cx));
  std::thread contender(
    [&] { EXPECT_THROW(timeout(0, std::move(earlier)).await(), std::logic_error); });
  contender.join();
  EXPECT_THROW(timeout(0, op.wait()).await(), std::logic_error);
  ASSERT_FALSE(owner->poll(cx));
  owner.reset();
  pending.second.resolve(Own<int>(new int(42)));
  auto value = next.await();
  EXPECT_EQ(*value, 42);
  EXPECT_THROW(op.wait().await(), std::logic_error);
}

TEST(OperationTest, OutstandingWaitSurvivesHandleMoveReplacementAndDestruction) {
  auto         pending = async<int>();
  Promise<int> saved;
  {
    auto op = std::move(pending.first).into_operation();
    EXPECT_THROW(std::move(pending.first).into_operation(), std::logic_error);
    saved      = op.wait();
    auto moved = std::move(op);
    EXPECT_THROW(op.wait(), std::logic_error);
    moved = resolve(7).into_operation();
    EXPECT_EQ(moved.wait().await(), 7);
  }
  ASSERT_TRUE(pending.second.is_pending());
  pending.second.resolve(9);
  EXPECT_EQ(saved.await(), 9);
}

TEST(OperationTest, LastOwnerCancelsPendingSource) {
  auto pending = async<void>();
  {
    auto op = std::move(pending.first).into_operation();
    ASSERT_FALSE(timeout(0, op.wait()).await());
    EXPECT_TRUE(pending.second.is_pending());
  }
  EXPECT_FALSE(pending.second.is_pending());
}

TEST(OperationTest, CompletedWaitKeepsTheProducerAliveForABorrowingContinuation) {
  struct Producer {
    Arc<int> value;
    int     &operator()() const {
      return *value;
    }
  };
  auto value = Arc<int>::make(42);
  auto owner = Arc<int>::downgrade(value);
  auto op    = lazy(Producer{std::move(value)}).into_operation();
  op.wait()
    .then([&](int &value) {
      ASSERT_FALSE(owner.is_expired());
      EXPECT_EQ(value, 42);
    })
    .await();
  EXPECT_TRUE(owner.is_expired());
}

TEST(OperationTest, EmptyOptionIsDeliveredOnceAsAReadyValue) {
  auto op       = resolve(Option<int>(none)).into_operation();
  auto unpolled = op.wait();
  auto result   = timeout(0, op.wait()).await();
  ASSERT_TRUE(result);
  EXPECT_FALSE(result.unwrap());
  EXPECT_THROW(unpolled.await(), std::logic_error);
}

TEST(OperationTest, OnlyContinuationsInsideTheOperationSurviveTimeout) {
  auto child = async<int>();
  int  calls = 0;
  auto whole = resolve()
                 .then([&] {
                   ++calls;
                   return std::move(child.first);
                 })
                 .into_operation();
  EXPECT_EQ(calls, 0);
  ASSERT_FALSE(timeout(0, whole.wait()).await());
  ASSERT_TRUE(child.second.is_pending());
  child.second.resolve(12);
  EXPECT_EQ(whole.wait().await(), 12);
  EXPECT_EQ(calls, 1);

  auto source = resolve().into_operation();
  auto other  = async<int>();
  auto chain  = source.wait().then([&] { return std::move(other.first); });
  EXPECT_FALSE(timeout(0, std::move(chain)).await());
  EXPECT_FALSE(other.second.is_pending());
  EXPECT_THROW(source.wait().await(), std::logic_error);
}

void count_wake(void *arg) {
  ++*static_cast<int *>(arg);
}

struct CachedSource final : _::PromiseNode<int> {
  Option<PromiseWaker> wake;
  Option<int>          value;

  Option<int> poll(const PromiseContext &cx) override {
    if (!wake) wake = cx.waker();
    return value;
  }
};

TEST(OperationTest, CachedFirstWakerFollowsTheCurrentWaitAndItsLatestPoll) {
  EventLoop      loop;
  WaitScope      scope(loop);
  int            stale = 0, fresh = 0;
  PromiseContext first(PromiseWaker::create_with_wake_cb(count_wake, &stale));
  PromiseContext second(PromiseWaker::create_with_wake_cb(count_wake, &fresh));
  auto          *source  = _::promise::allocate<CachedSource>(nullptr);
  auto           op      = Promise<int>(_::OwnPromiseNode<int>(source)).into_operation();
  auto           timed   = _::_extract_node(timeout(0, op.wait()));
  auto           expired = timed->poll(first);
  ASSERT_TRUE(expired);
  ASSERT_FALSE(expired.unwrap());
  ASSERT_TRUE(source->wake);
  auto signal = source->wake.unwrap();
  signal.wake();
  loop.run(RunMode::NoWait);
  EXPECT_EQ(stale, 0);

  auto next = _::_extract_node(op.wait());
  ASSERT_FALSE(next->poll(second));
  signal.wake();
  loop.run(RunMode::NoWait);
  EXPECT_EQ(fresh, 1);
  ASSERT_FALSE(next->poll(first));
  ASSERT_FALSE(next->poll(second));
  source->value = 42;
  signal.wake();
  loop.run(RunMode::NoWait);
  EXPECT_EQ(stale, 0);
  EXPECT_EQ(fresh, 2);
  EXPECT_EQ(next->poll(second).unwrap(), 42);
  signal.wake();
  loop.run(RunMode::NoWait);
  EXPECT_EQ(fresh, 2);
}

TEST(OperationTest, NestedWaitDeliversExceptionOnceAndRestoresOuterWaker) {
  EventLoop      loop;
  WaitScope      scope(loop);
  int            wakes = 0;
  PromiseContext cx(PromiseWaker::create_with_wake_cb(count_wake, &wakes));
  auto           pending = async<void>();
  auto           inner   = std::move(pending.first).into_operation();
  auto           outer   = inner.wait().into_operation();
  ASSERT_FALSE(timeout(0, outer.wait()).await());
  EXPECT_THROW(timeout(0, inner.wait()).await(), std::logic_error);
  auto wait = _::_extract_node(outer.wait());
  ASSERT_FALSE(wait->poll(cx));
  pending.second.reject(std::make_exception_ptr(std::runtime_error("failed")));
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 1);
  EXPECT_THROW(wait->poll(cx), std::runtime_error);
  cx.waker().wake();
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 2);
  EXPECT_THROW(inner.wait().await(), std::logic_error);
  EXPECT_THROW(outer.wait().await(), std::logic_error);
}

struct Budgeted : _::PromiseNode<int> {
  Option<int> poll(const PromiseContext &cx) override {
    if (!cx.consume_budget()) return none;
    return 1;
  }
};

TEST(OperationTest, NestedWaitSharesTheCallersBudgetAndReschedulesIt) {
  EventLoop      loop;
  WaitScope      scope(loop);
  int            wakes = 0;
  PromiseContext cx(PromiseWaker::create_with_wake_cb(count_wake, &wakes));
  while (cx.remaining_budget())
    cx.consume_budget();
  auto inner = _::make_pending<int, Budgeted>(nullptr).into_operation();
  auto outer = inner.wait().into_operation();
  auto wait  = _::_extract_node(outer.wait());
  ASSERT_FALSE(wait->poll(cx));
  loop.run(RunMode::NoWait);
  EXPECT_EQ(wakes, 1);
  PromiseContext next;
  auto           budget = next.remaining_budget();
  EXPECT_EQ(wait->poll(next).unwrap(), 1);
  EXPECT_EQ(next.remaining_budget(), budget - 1);
}

TEST(OperationTest, BlockingWaitCanRetryOnTheOwningLoop) {
  EventLoop owner, other;
  WaitScope scope(owner);
  auto      op   = after(0).into_operation();
  auto      wait = op.wait();
  {
    WaitScope foreign(other);
    EXPECT_THROW(wait.await(), BlockingAwaitError);
    EXPECT_TRUE(wait);
  }
  EXPECT_NO_THROW(wait.await());
  EXPECT_THROW(op.wait().await(), std::logic_error);
}

#if XPP_HAS_COROUTINES
TEST(OperationTest, CoroutineSuspendsOnRetryAndResumesOnTheNextByte) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      pipe     = io::simplex(2);
  char      bytes[3] = {};
  ASSERT_EQ(pipe.second.write("A", 1).await().unwrap(), 1u);
  auto read = [&]() -> Promise<io::Result<void>> {
    auto op    = io::read_exact(pipe.first, bytes, 2).into_operation();
    auto first = co_await timeout(0, op.wait());
    EXPECT_FALSE(first);
    co_return co_await op.wait();
  };
  auto task = spawn_local(read).join();
  loop.run(RunMode::NoWait);
  ASSERT_STREQ(bytes, "A");
  ASSERT_EQ(pipe.second.write("BC", 2).await().unwrap(), 2u);
  loop.run(RunMode::NoWait);
  auto result = timeout(0, std::move(task)).await();
  ASSERT_TRUE(result);
  EXPECT_TRUE(result.unwrap());
  EXPECT_STREQ(bytes, "AB");
}
#endif

} // namespace
} // namespace xpp
