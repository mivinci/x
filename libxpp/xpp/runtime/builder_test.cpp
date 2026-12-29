/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "builder.h"

#include <cstddef>
#include <limits>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/runtime.h>
#include <xpp/task/work_group.h>
#include <xpp/tracing/context.h>
#include <xpp/tracing/subscriber.h>

namespace xpp {
namespace {

using Subscriber = tracing::Subscriber;
static_assert(!std::is_default_constructible<Runtime>::value, "use Runtime::builder()");
static_assert(!std::is_constructible<Runtime, size_t>::value, "workers belong to the builder");
static_assert(!std::is_constructible<Runtime, Subscriber>::value, "use subscriber()");
static_assert(!std::is_constructible<Runtime, size_t, Subscriber>::value, "use subscriber()");
static_assert(!std::is_constructible<Runtime, Blocking>::value, "use blocking_threads()");
static_assert(!std::is_constructible<Runtime, Blocking, Subscriber>::value, "use the builder");
static_assert(!std::is_constructible<Runtime, size_t, Blocking>::value, "use the builder");
static_assert(!std::is_constructible<Runtime, size_t, Blocking, Subscriber>::value,
              "use blocking_threads() and subscriber()");
static_assert(!std::is_copy_constructible<Runtime>::value, "one owner per runtime");
static_assert(!std::is_copy_assignable<Runtime>::value, "one owner per runtime");
static_assert(std::is_nothrow_move_constructible<Runtime>::value, "move out of a Result");
static_assert(std::is_nothrow_move_assignable<Runtime>::value, "replace a running runtime");
static_assert(noexcept(Runtime::builder().build()), "startup reports errors through Result");

TEST(RuntimeBuilder, InvalidLimitsAreRecoverableAndCanBeCorrected) {
  auto builder = Runtime::builder();
  auto invalid = builder.workers(0).build();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err(), RuntimeError::InvalidArgument);
  auto threads = builder.workers(1).blocking_threads(0).build();
  ASSERT_TRUE(threads.is_err());
  EXPECT_EQ(threads.unwrap_err(), RuntimeError::InvalidArgument);
  auto queue = builder.blocking_threads(1).blocking_queue_capacity(0).build();
  ASSERT_TRUE(queue.is_err());
  EXPECT_EQ(queue.unwrap_err(), RuntimeError::InvalidArgument);
  const auto maximum       = std::numeric_limits<size_t>::max();
  auto       pool_overflow = builder.blocking_queue_capacity(1).workers(maximum).build();
  ASSERT_TRUE(pool_overflow.is_err());
  EXPECT_EQ(pool_overflow.unwrap_err(), RuntimeError::CapacityOverflow);
  auto capacity = builder.workers(1).blocking_threads(std::numeric_limits<long>::max()).build();
  ASSERT_TRUE(capacity.is_err());
  EXPECT_EQ(capacity.unwrap_err(), RuntimeError::CapacityOverflow);
  auto fixed = builder.blocking_threads(1).build();
  ASSERT_TRUE(fixed);
  EXPECT_EQ(fixed->block_on([] { return 42; }), 42);
}

TEST(RuntimeBuilder, ReuseRetainsTheSelectedSubscriberAndCreatesIndependentLoops) {
  auto builder         = Runtime::builder();
  auto make_subscriber = [] { return tracing::registry().build().expect("tracing setup"); };
  builder.subscriber(make_subscriber());
  const auto snapshot = builder;
  auto       local    = snapshot.build();
  ASSERT_TRUE(local);
  auto       loop  = local->executor();
  const auto first = local->block_on([&] {
    EXPECT_TRUE(loop.is_current());
    return tracing::current().id();
  });
  EXPECT_NE(first, 0u);

  auto pooled = builder.workers(1).subscriber(make_subscriber()).build();
  ASSERT_TRUE(pooled);
  auto worker = pooled->executor();
  EXPECT_NE(pooled->block_on([&] {
    EXPECT_TRUE(worker.is_current());
    EXPECT_FALSE(loop.is_current());
    return tracing::current().id();
  }),
            first);
  local->shutdown();
  EXPECT_TRUE(loop.is_closed());
  EXPECT_FALSE(worker.is_closed());
  auto another = snapshot.build();
  ASSERT_TRUE(another);
  EXPECT_EQ(another->block_on([] { return tracing::current().id(); }), first);
}

TEST(RuntimeBuilder, MoveTransfersLiveTasksAndReplacesThePreviousOwner) {
  auto to = Runtime::builder().build();
  ASSERT_TRUE(to);
  auto previous = to->executor();
  auto from     = Runtime::builder().workers(2).build();
  ASSERT_TRUE(from);
  auto    first = from->executor();
  auto    job   = first.spawn([first] { return first.is_current(); });
  Runtime moved(std::move(*from));
  *to = std::move(moved);
  EXPECT_TRUE(previous.is_closed());
  EXPECT_FALSE(first.is_closed());
  EXPECT_TRUE(job.join().await());
  // Assignment transfers the round-robin cursor as well as the workers.
  EXPECT_FALSE(to->block_on([first] { return first.is_current(); }));
  to->shutdown();
  EXPECT_TRUE(first.is_closed());
}

TEST(RuntimeBuilder, CallerDrivenOwnerCanMoveWithPendingWork) {
  auto built = Runtime::builder().build();
  ASSERT_TRUE(built);
  auto loop = built->executor();
  auto task = built->spawn([] { return 42; });
  ASSERT_FALSE(task.is_finished());
  Runtime owner(std::move(*built));
  EXPECT_EQ(owner.block_on([&] { return task.join(); }), 42);
  EXPECT_FALSE(loop.is_closed());
  owner.shutdown();
  EXPECT_TRUE(loop.is_closed());
}

} // namespace
} // namespace xpp
