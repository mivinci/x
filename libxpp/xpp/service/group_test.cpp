/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/option.h>
#include <xpp/pair.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service/group.h>
#include <xpp/task/join.h>
#include <xpp/test/runtime.h>

namespace xpp {
namespace {

using Status  = Result<void, int>;
using Outcome = Result<void, ServiceGroupError<int>>;
using Kind    = ServiceGroupErrorKind;

class ServiceGroupTest : public ::testing::Test {
protected:
  void SetUp() override {
    group.on_ready([this] { ++ready; });
  }

  Promise<Status> wait_for_shutdown(const ServiceContext &ctx) {
    return ctx.shutdown().then([this] {
      ++stopped;
      return Status(ok);
    });
  }

  void add_service() {
    group.add([this](ServiceContext ctx) {
      ++started;
      ctx.ready();
      ctx.ready();
      return wait_for_shutdown(ctx);
    });
  }

  void add_blocked_service() {
    group.add([this](ServiceContext ctx) {
      auto pending = async<Status>();
      blocked      = std::move(pending.second);
      ctx.ready();
      return std::move(pending.first);
    });
  }

  task::JoinHandle<Outcome> start(uint64_t grace_ms = 5) {
    auto job = rt.spawn([this, grace_ms] {
      return std::move(group).run(std::move(stop.first), grace_ms).then([this](Outcome result) {
        // Check at publication, before another turn can finish late cleanup.
        EXPECT_FALSE(blocked.is_pending());
        EXPECT_FALSE(stop.second.is_pending());
        return result;
      });
    });
    rt.run_until_idle();
    return job;
  }

  void expect_error(const task::JoinHandle<Outcome> &job, Kind kind, int cause = 0) {
    ASSERT_TRUE(job.is_finished());
    auto result = job.join().await();
    ASSERT_TRUE(result.is_err());
    const auto &failure = result.unwrap_err();
    EXPECT_EQ(failure.kind, kind);
    EXPECT_EQ(failure.cause.is_some(), kind == Kind::Service);
    XPP_IF_SOME(value, failure.cause) {
      EXPECT_EQ(*value, cause);
    }
  }

  int started = 0;
  int ready   = 0;
  int stopped = 0;

  Pair<Promise<void>, PromiseResolver<void>> stop = async<void>();
  PromiseResolver<Status>                    blocked;
  test::Runtime                              rt;
  ServiceGroup<int>                          group;
};

TEST_F(ServiceGroupTest, EmptyGroupFailsWithoutAnnouncingReadiness) {
  expect_error(start(), Kind::Empty);
  EXPECT_EQ(ready, 0);
}

TEST_F(ServiceGroupTest, DroppingUnpolledRunReleasesShutdownWithoutStarting) {
  add_service();
  std::move(group).run(std::move(stop.first), 5);
  rt.run_until_idle();
  EXPECT_FALSE(stop.second.is_pending());
  EXPECT_EQ(started, 0);
  EXPECT_EQ(ready, 0);
}

TEST_F(ServiceGroupTest, AlreadyRequestedShutdownSkipsStartup) {
  add_service();
  stop.second.resolve();
  auto job = start();
  ASSERT_TRUE(job.is_finished());
  EXPECT_TRUE(job.join().await());
  EXPECT_EQ(started, 0);
  EXPECT_EQ(ready, 0);
}

TEST_F(ServiceGroupTest, SingleServiceDisarmsStartupDeadlineAndDrainsNormally) {
  group.startup_timeout(3);
  add_service();
  auto job = start();
  EXPECT_EQ(started, 1);
  EXPECT_EQ(ready, 1);
  rt.advance(20);
  EXPECT_FALSE(job.is_finished());
  EXPECT_EQ(stopped, 0);
  stop.second.resolve();
  rt.run_until_idle();
  ASSERT_TRUE(job.is_finished());
  EXPECT_TRUE(job.join().await());
  EXPECT_EQ(stopped, 1);
  EXPECT_EQ(ready, 1);
}

TEST_F(ServiceGroupTest, DuplicateSignalsCannotReplaceTheLastServiceOrAnnounceTwice) {
  constexpr int kPeers = 64;
  for (int i = 0; i < kPeers; ++i)
    add_service();
  group.add([this](ServiceContext ctx) {
    return after(60001).then([this, ctx] {
      ctx.ready();
      ctx.ready();
      return wait_for_shutdown(ctx);
    });
  });
  auto job = start();
  EXPECT_EQ(started, kPeers);
  rt.advance(60000);
  EXPECT_FALSE(job.is_finished());
  EXPECT_EQ(ready, 0);
  EXPECT_EQ(stopped, 0);
  rt.advance(1);
  EXPECT_EQ(ready, 1);
  stop.second.resolve();
  rt.run_until_idle();
  ASSERT_TRUE(job.is_finished());
  EXPECT_TRUE(job.join().await());
  EXPECT_EQ(stopped, kPeers + 1);
  EXPECT_EQ(ready, 1);
}

TEST_F(ServiceGroupTest, ZeroStartupTimeoutSkipsFactories) {
  group.startup_timeout(0);
  add_service();
  expect_error(start(), Kind::StartupTimeout);
  EXPECT_EQ(started, 0);
  EXPECT_EQ(ready, 0);
}

TEST_F(ServiceGroupTest, StartupTimeoutRollsBackReadyAndUnreadyServices) {
  group.startup_timeout(8);
  add_service();
  group.add([this](ServiceContext ctx) { return wait_for_shutdown(ctx); });
  auto job = start();
  rt.advance(7);
  EXPECT_FALSE(job.is_finished());
  EXPECT_EQ(stopped, 0);
  rt.advance(1);
  expect_error(job, Kind::StartupTimeout);
  EXPECT_EQ(stopped, 2);
  EXPECT_EQ(ready, 0);
}

TEST_F(ServiceGroupTest, StartupFailureWaitsForRollbackAndKeepsTheFirstError) {
  add_service();
  group.add([this](ServiceContext ctx) {
    ctx.ready();
    return ctx.shutdown().then([this] {
      ++stopped;
      return after(2).then([] { return Status(err, 42); });
    });
  });
  group.add([](ServiceContext) { return after(1).then([] { return Status(err, 17); }); });
  auto job = start();
  rt.advance(1);
  EXPECT_EQ(stopped, 2);
  EXPECT_FALSE(job.is_finished());
  rt.advance(2);
  expect_error(job, Kind::Service, 17);
  EXPECT_EQ(ready, 0);
}

TEST_F(ServiceGroupTest, ImmediateReturnBeforeReadinessIsAnExit) {
  group.add([](ServiceContext) { return resolve(Status(ok)); });
  expect_error(start(), Kind::Exited);
  EXPECT_EQ(ready, 0);
}

TEST_F(ServiceGroupTest, PrematureSuccessStopsSiblings) {
  add_service();
  group.add([](ServiceContext ctx) {
    ctx.ready();
    return after(1).then([] { return Status(ok); });
  });
  auto job = start();
  EXPECT_EQ(ready, 1);
  rt.advance(1);
  expect_error(job, Kind::Exited);
  EXPECT_EQ(stopped, 1);
}

TEST_F(ServiceGroupTest, ShutdownReportsServiceFailureDuringDrain) {
  group.add([](ServiceContext ctx) {
    ctx.ready();
    return ctx.shutdown().then([] { return Status(err, 23); });
  });
  auto job = start();
  stop.second.resolve();
  rt.run_until_idle();
  expect_error(job, Kind::Service, 23);
}

TEST_F(ServiceGroupTest, GraceStartsAtShutdownAndCleanupPrecedesPublication) {
  add_blocked_service();
  auto job = start(5);
  ASSERT_EQ(ready, 1);
  rt.advance(100);
  EXPECT_FALSE(job.is_finished());
  stop.second.resolve();
  rt.advance(4);
  EXPECT_FALSE(job.is_finished());
  EXPECT_TRUE(blocked.is_pending());
  rt.advance(1);
  expect_error(job, Kind::DrainTimeout);
}

TEST_F(ServiceGroupTest, ZeroGraceAbortsBlockedServiceImmediately) {
  add_blocked_service();
  auto job = start(0);
  ASSERT_EQ(ready, 1);
  EXPECT_TRUE(blocked.is_pending());
  EXPECT_FALSE(job.is_finished());
  stop.second.resolve();
  rt.run_until_idle();
  expect_error(job, Kind::DrainTimeout);
}

TEST_F(ServiceGroupTest, FailureSurvivesSiblingDrainTimeout) {
  add_blocked_service();
  group.add([](ServiceContext ctx) {
    ctx.ready();
    return after(12).then([] { return Status(err, 31); });
  });
  auto job = start(5);
  rt.advance(16);
  EXPECT_FALSE(job.is_finished());
  EXPECT_TRUE(blocked.is_pending());
  rt.advance(1);
  expect_error(job, Kind::Service, 31);
}

TEST_F(ServiceGroupTest, DroppingRunningGroupReleasesPendingWaits) {
  add_blocked_service();
  EXPECT_FALSE(timeout(1, std::move(group).run(std::move(stop.first), 5)).await());
  ASSERT_EQ(ready, 1);
  rt.advance(5);
  EXPECT_FALSE(stop.second.is_pending());
  EXPECT_FALSE(blocked.is_pending());
}

} // namespace
} // namespace xpp
