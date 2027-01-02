/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "pool.h"

#include <atomic>
#include <cstddef>
#include <utility>

#include <xpp/box.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>
#include <xpp/sql/query.h>
#include <xpp/sys/internal.h>
#include <xpp/task/join.h>
#include <xpp/test.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

#include <x/sql/driver.h>

namespace {

namespace sql = xpp::sql;
using sql::ErrorKind;
using xpp::none;
using xpp::timeout;

// Connect a known number of sessions, then fail. A commit can also stay
// in the worker until the test releases it. No server or real-time sleeps.
struct Probe {
  static std::atomic<size_t>        attempts;
  static std::atomic<size_t>        retired;
  static size_t                     fail_at;
  static xpp::PromiseResolver<void> committing;
  static xpp::sys::_::Mutex         acknowledgement;

  static xSqlStep step(xSqlSession *session, const xSqlRequest *req, xSqlReply *out) {
    if (req->op == xSqlOp_Connect) {
      if (++attempts == fail_at) {
        out->error.kind = xSqlError_Connect;
        return xSqlStep_Error;
      }
      *session = &retired;
    }
    if (req->op == xSqlOp_Commit) {
      committing.resolve();
      xpp::sys::_::Lock wait(acknowledgement);
    }
    out->reusable       = true;
    out->in_transaction = req->op == xSqlOp_Begin;
    return xSqlStep_Done;
  }

  static void destroy(xSqlSession) {
    ++retired;
  }

  static const xSqlDriver *driver() {
    static const xSqlDriver value = {"probe", true, step, nullptr, destroy, nullptr};
    return &value;
  }
  static sql::_::Dialect dialect() {
    return sql::_::Dialect::Sqlite;
  }
};

std::atomic<size_t>        Probe::attempts{0};
std::atomic<size_t>        Probe::retired{0};
size_t                     Probe::fail_at;
xpp::PromiseResolver<void> Probe::committing;
xpp::sys::_::Mutex         Probe::acknowledgement;

using Pool = sql::Pool<Probe>;

class SqlPool : public xpp::test::Fixture {
protected:
  void set_up() override {
    Probe::attempts = 0;
    Probe::retired  = 0;
    Probe::fail_at  = 0;
  }

  xpp::EventLoop loop;
  xpp::WaitScope scope{loop};
};

template <class T> void expect_error(const sql::Result<T> &result, ErrorKind kind) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), kind);
}

TEST_F(SqlPool, RejectsInvalidConfigurationBeforeOpening) {
  expect_error(Pool::builder().max_connections(0).connect("test").await(),
               ErrorKind::InvalidArgument);
  expect_error(Pool::builder().max_connections(1).min_connections(2).connect("test").await(),
               ErrorKind::InvalidArgument);
  expect_error(Pool::builder().acquire_timeout(0).connect("test").await(),
               ErrorKind::InvalidArgument);
  expect_error(Pool::builder().query_timeout(0).connect("test").await(),
               ErrorKind::InvalidArgument);
  expect_error(Pool::builder().max_row_bytes(0).connect("test").await(),
               ErrorKind::InvalidArgument);
  expect_error(Pool::builder().prefetch_rows(0).connect("test").await(),
               ErrorKind::InvalidArgument);
  expect_error(Pool::connect(nullptr).await(), ErrorKind::InvalidArgument);
  EXPECT_EQ(Probe::attempts.load(), 0u);
}

TEST_F(SqlPool, FailedWarmupRetiresAllEarlierConnectionsBeforeJoin) {
  Probe::fail_at = 3;
  auto job       = xpp::spawn_local(
    [] { return Pool::builder().min_connections(4).max_connections(4).connect("test"); });
  expect_error(job.join().await(), ErrorKind::Connect);
  EXPECT_EQ(Probe::attempts.load(), 3u);
  EXPECT_EQ(Probe::retired.load(), 2u);
}

TEST_F(SqlPool, QueuedWaitersKeepOrderWhenOneIsCancelledAndOneHasAGrant) {
  auto pool =
    Pool::builder().max_connections(1).min_connections(0).max_waiters(2).connect("test").await();
  ASSERT_TRUE(pool);
  EXPECT_EQ(Probe::attempts.load(), 0u);
  auto copy = *pool;
  auto held = copy.acquire().await().ok();
  ASSERT_TRUE(held);
  auto first = pool->acquire().into_operation();
  EXPECT_FALSE(timeout(0, first.wait()).await());
  EXPECT_FALSE(timeout(0, copy.acquire()).await());
  auto second = copy.acquire().into_operation();
  EXPECT_FALSE(timeout(0, second.wait()).await());
  expect_error(pool->acquire().await(), ErrorKind::PoolFull);
  held = none;
  EXPECT_FALSE(timeout(0, second.wait()).await());
  EXPECT_TRUE(first.wait().await());
  EXPECT_TRUE(second.wait().await());
  EXPECT_EQ(Probe::attempts.load(), 1u);
  EXPECT_TRUE(pool->close().await());
  EXPECT_EQ(Probe::retired.load(), 1u);
}

TEST_F(SqlPool, PoolCopiesShareOneCapacityAcrossWorkers) {
  auto runtime = xpp::Runtime::builder().workers(4).build();
  ASSERT_TRUE(runtime);
  auto pool = Pool::builder().max_connections(2).min_connections(2).connect("test").await();
  ASSERT_TRUE(pool);
  xpp::Vec<xpp::task::JoinHandle<bool>> jobs;
  for (int i = 0; i < 96; ++i) {
    jobs.push(runtime->spawn(
      [](Pool copy) {
        return sql::query("command").execute(copy).then(
          [](sql::Result<sql::ExecuteResult> result) { return result.is_ok(); });
      },
      *pool));
  }
  for (auto &job : jobs)
    EXPECT_TRUE(job.join().await());
  EXPECT_EQ(Probe::attempts.load(), 2u);
  EXPECT_TRUE(pool->close().await());
  EXPECT_EQ(Probe::retired.load(), 2u);
}

TEST_F(SqlPool, WaitTimeoutReleasesQueuePosition) {
  auto pool =
    Pool::builder().max_connections(1).max_waiters(1).acquire_timeout(5000).connect("test").await();
  ASSERT_TRUE(pool);
  auto held = pool->acquire().await().ok();
  ASSERT_TRUE(held);
  {
    xpp::test::Runtime clock;
    auto               waiter = clock.spawn([&] { return pool->acquire(); });
    clock.run_until_idle();
    clock.advance(4999);
    EXPECT_FALSE(waiter.is_finished());
    clock.advance(1);
    ASSERT_TRUE(waiter.is_finished());
    expect_error(waiter.join().await(), ErrorKind::Timeout);
    auto next = pool->acquire().into_operation();
    EXPECT_FALSE(timeout(0, next.wait()).await());
    held = none;
    EXPECT_TRUE(next.wait().await());
  }
  EXPECT_TRUE(pool->close().await());
}

TEST_F(SqlPool, CloseWakesWaitersAndWaitsForTheLastLease) {
  auto pool = Pool::builder().max_connections(1).connect("test").await();
  ASSERT_TRUE(pool);
  auto copy = *pool;
  auto held = pool->acquire().await().ok();
  ASSERT_TRUE(held);
  auto waiting = copy.acquire().into_operation();
  EXPECT_FALSE(timeout(0, waiting.wait()).await());
  auto closing = pool->close();
  EXPECT_TRUE(copy.is_closed());
  expect_error(waiting.wait().await(), ErrorKind::PoolClosed);
  expect_error(copy.acquire().await(), ErrorKind::PoolClosed);
  EXPECT_FALSE(timeout(0, copy.close()).await());
  EXPECT_EQ(Probe::retired.load(), 0u);
  held = none;
  EXPECT_TRUE(closing.await());
  EXPECT_TRUE(copy.close().await());
  EXPECT_EQ(Probe::retired.load(), 1u);
}

TEST_F(SqlPool, PendingAcquireKeepsItsLastPoolHandleUntilDelivery) {
  auto owner = Pool::connect("test").await().ok();
  ASSERT_TRUE(owner);
  auto pending = owner.unwrap().acquire();
  owner        = none;
  // Joining the task also waits for disposal of its lease.
  auto task = xpp::spawn_local([&] {
    return std::move(pending).then(
      [](sql::Result<sql::Connection<Probe>> value) { return value.is_ok(); });
  });
  EXPECT_TRUE(task.join().await());
  EXPECT_EQ(Probe::retired.load(), 1u);
}

TEST_F(SqlPool, ScopedTransactionWaitsForCommitBeforePublishingMoveOnlyValue) {
  auto pool = Pool::builder().max_connections(1).connect("test").await();
  ASSERT_TRUE(pool);
  using Output = sql::Result<xpp::Box<int>>;
  auto write   = pool
                 ->with_transaction([](const sql::Transaction<Probe> &) {
                   return xpp::resolve(Output(xpp::ok, xpp::Box<int>::from_raw(new int(42))));
                 })
                 .into_operation();

  auto entered      = xpp::async<void>();
  Probe::committing = std::move(entered.second);
  xpp::sys::_::Lock hold(Probe::acknowledgement);
  auto              committing = entered.first.then([] { return true; });
  auto              early      = write.wait().then([](Output) { return false; });
  auto first = timeout(5000, xpp::race(std::move(committing), std::move(early))).await();
  hold.unlock();
  ASSERT_TRUE(first && first.unwrap());
  auto result = write.wait().await();
  ASSERT_TRUE(result);
  EXPECT_EQ(**result, 42);
  EXPECT_TRUE(pool->close().await());
}

TEST_F(SqlPool, CommitTimeoutDoesNotReplayOrRecycleALateAcknowledgement) {
  auto pool =
    Pool::builder().max_connections(1).max_waiters(0).query_timeout(5000).connect("test").await();
  ASSERT_TRUE(pool);
  auto tx = pool->begin().await();
  ASSERT_TRUE(tx);
  {
    auto entered      = xpp::async<void>();
    Probe::committing = std::move(entered.second);
    xpp::test::Runtime clock;
    xpp::sys::_::Lock  hold(Probe::acknowledgement);
    auto               commit = tx->commit().into_operation();
    EXPECT_FALSE(timeout(0, commit.wait()).await());
    entered.first.await();
    clock.advance(5000);
    auto result  = timeout(0, commit.wait()).await();
    auto blocked = pool->acquire().await();
    hold.unlock();
    ASSERT_TRUE(result);
    expect_error(result.unwrap(), ErrorKind::CommitUnknown);
    expect_error(blocked, ErrorKind::PoolFull);
  }
  expect_error(tx->commit().await(), ErrorKind::TransactionClosed);
  EXPECT_TRUE(pool->close().await());
  EXPECT_EQ(Probe::retired.load(), 1u);
  EXPECT_EQ(Probe::attempts.load(), 1u);
}

} // namespace
