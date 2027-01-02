/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <utility>

#include <xpp/net/udp.h>
#include <xpp/promise.h>
#include <xpp/select.h>
#include <xpp/task/budget.h>
#include <xpp/task/spawn.h>
#include <xpp/test.h>
#include <xpp/test/simulation.h>
#include <xpp/vec.h>

#if X_TRACING
#include <x/json/json.h>
#endif

namespace xpp {
namespace {

class SimulationReplay : public xpp::test::Fixture {
protected:
  void set_up() override {
    ASSERT_NE(mkdtemp(directory), nullptr);
    std::snprintf(journal, sizeof(journal), "%s/test.xsim", directory);
    std::snprintf(trace, sizeof(trace), "%s/test.json", directory);
  }

  void tear_down() override {
    if (!*journal) return;
    std::remove(journal);
    std::remove(trace);
    EXPECT_EQ(rmdir(directory), 0);
  }

  char directory[64] = "/tmp/xpp-sim-XXXXXX";
  char journal[96]   = {};
  char trace[96]     = {};
};

static Vec<uint64_t> schedule(test::Simulation &sim) {
  Vec<uint64_t> order;
  auto          node = sim.node("app", 3);
  for (unsigned i = 0; i < 10; ++i) {
    node.spawn_shared([&, i] {
      order.push(100 * xSimWorkerId() + i);
      return task::yield_now().then([&, i] {
        order.push(100 * xSimWorkerId() + i + 10);
        return select(make_pair(resolve(1), [](int v) { return v; }),
                      make_pair(resolve(2), [](int v) { return v; }))
          .then([&](int value) { order.push(value); });
      });
    });
  }
  EXPECT_TRUE(sim.run_until_idle()) << sim.message();
  return order;
}

TEST_F(SimulationReplay, SameSeedAndJournalReproduceTaskMigrationAndSelect) {
  test::Simulation sim(535);
  auto             first = schedule(sim);
  ASSERT_EQ(first.len(), 30u);
  auto same = [&](const Vec<uint64_t> &run) {
    return run.len() == first.len() && std::equal(run.begin(), run.end(), first.begin());
  };
  ASSERT_EQ(sim.save(journal), xErrno_Ok);
  test::Simulation other(1234);
  EXPECT_FALSE(same(schedule(other)));
  test::Simulation again(535);
  EXPECT_TRUE(same(schedule(again)));
  auto replay = test::Simulation::replay(journal);
  ASSERT_TRUE(replay);
  EXPECT_EQ(replay->seed(), sim.seed());
  EXPECT_TRUE(same(schedule(*replay)));
  EXPECT_EQ(replay->finish(), xErrno_Ok) << replay->message();
  EXPECT_EQ(replay->steps(), sim.steps());
  EXPECT_EQ(replay->decisions(), sim.decisions());
}

TEST_F(SimulationReplay, DifferentCandidatesStopBeforeDispatchAndReportTheFirstMismatch) {
  test::Simulation sim(7);
  auto             node = sim.node("node", 2);
  node.executor(0).spawn([] {});
  ASSERT_TRUE(sim.step());
  ASSERT_EQ(sim.save(journal), xErrno_Ok);
  auto replay = test::Simulation::replay(journal);
  ASSERT_TRUE(replay);
  bool entered = false;
  replay->node("node", 2).executor(1).spawn([&] { entered = true; });
  EXPECT_FALSE(replay->step());
  EXPECT_FALSE(entered);
  EXPECT_EQ(replay->status(), xErrno_InvalidState);
  EXPECT_NE(std::strstr(replay->message(), "candidates"), nullptr);
  EXPECT_EQ(replay->steps(), 0u);
  EXPECT_EQ(replay->decisions(), 1u);
}

TEST_F(SimulationReplay, ExploreStopsAtFirstFailureAndReplaysOneSeed) {
  auto scenario = [](test::Simulation &sim) {
    auto node = sim.node("machine");
    EXPECT_EQ(node.workers(), 2u);
    auto job = node.spawn([] { return after(4); });
    return sim.run_until([&] { return job.is_finished(); }) && sim.seed() != 43;
  };
  auto runner = test::explore().seeds(50).start_at(40).workers(2).on_failure(journal);
  auto run    = runner.run(scenario);
  ASSERT_TRUE(run.is_err());
  const auto &failure = run.unwrap_err();
  EXPECT_EQ(failure.seed, 43u);
  EXPECT_EQ(failure.now_ns, 4000000u);
  EXPECT_EQ(failure.save_error, xErrno_Ok);
  int  times  = 0;
  auto result = runner.replay(journal).run([&](test::Simulation &sim) {
    ++times;
    return scenario(sim);
  });
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(times, 1);
  EXPECT_EQ(result.unwrap_err().seed, failure.seed);
  EXPECT_EQ(result.unwrap_err().steps, failure.steps);
  EXPECT_EQ(result.unwrap_err().decisions, failure.decisions);
  EXPECT_STREQ(result.unwrap_err().message.c_str(), failure.message.c_str());
}

TEST_F(SimulationReplay, ChangedStepBudgetDivergesBeforeTheFirstCallback) {
  unsigned entered  = 0;
  auto     scenario = [&](test::Simulation &sim) {
    sim.node("app").spawn([&] { ++entered; });
    sim.run_until_idle();
    return false;
  };
  auto first = test::explore().max_steps(2).on_failure(journal).run(scenario);
  ASSERT_TRUE(first.is_err());
  ASSERT_EQ(first.unwrap_err().save_error, xErrno_Ok);
  ASSERT_EQ(entered, 1u);
  auto changed = test::explore().max_steps(3).replay(journal).run(scenario);
  ASSERT_TRUE(changed.is_err());
  EXPECT_EQ(changed.unwrap_err().steps, 0u);
  EXPECT_NE(std::strstr(changed.unwrap_err().message.c_str(), "candidates"), nullptr);
  EXPECT_EQ(entered, 1u);
}

TEST_F(SimulationReplay, DifferentWakeWithTheSameQueueDepthStopsBeforeTheContinuation) {
  for (bool shared : {false, true}) {
    SCOPED_TRACE(shared);
    unsigned resumed  = 0;
    auto     scenario = [&](test::Simulation &sim, bool wake_first) {
      auto first  = async<int>();
      auto second = async<int>();
      auto node   = sim.node("queue");
      auto resume = [&](int) { ++resumed; };
      auto left   = [&] { return first.first.then(resume); };
      auto right  = [&] { return second.first.then(resume); };
      auto a      = shared ? node.spawn_shared(left) : node.spawn(left);
      auto b      = shared ? node.spawn_shared(right) : node.spawn(right);
      ASSERT_TRUE(sim.run_until_idle()) << sim.message();
      ASSERT_FALSE(a.is_finished() || b.is_finished());
      ASSERT_FALSE(first.first || second.first);
      (wake_first ? first : second).second.resolve(1);
      sim.run_until_idle();
    };
    test::Simulation record(7);
    scenario(record, true);
    ASSERT_EQ(resumed, 1u);
    ASSERT_EQ(record.save(journal), xErrno_Ok);
    auto replay = test::Simulation::replay(journal);
    ASSERT_TRUE(replay);
    scenario(*replay, false);
    EXPECT_EQ(replay->finish(), xErrno_InvalidState);
    EXPECT_NE(std::strstr(replay->message(), "candidates"), nullptr);
    EXPECT_EQ(resumed, 1u);
  }
}

TEST_F(SimulationReplay, LosingASharedCandidateStopsBeforeFallingBackToAPinnedTask) {
  auto run = [](test::Simulation &sim, bool shared) {
    bool entered = false;
    EXPECT_EQ(sim.configure(test::Schedule::Fifo, 128), xErrno_Ok);
    auto server = sim.node("server", 2);
    server.spawn([&] {
      if (shared)
        xpp::spawn([] {});
      else
        server.executor(1).spawn([] {});
    });
    EXPECT_TRUE(sim.step());
    server.spawn([&] { entered = true; });
    sim.step();
    if (!shared) EXPECT_FALSE(entered);
  };
  test::Simulation sim(42);
  run(sim, true);
  ASSERT_TRUE(sim.ok());
  ASSERT_EQ(sim.save(journal), xErrno_Ok);
  auto replay = test::Simulation::replay(journal);
  ASSERT_TRUE(replay);
  run(*replay, false);
  EXPECT_EQ(replay->finish(), xErrno_InvalidState);
}

TEST_F(SimulationReplay, LaterDriverErrorsPreserveTheFirstReplayDivergence) {
  auto scenario = [](test::Simulation &sim, uint64_t bound) {
    sim.node("n").spawn([&] {
      sim.random(bound);
      return work([] {}).into_result();
    });
    sim.run_until_idle();
  };
  auto runner = test::explore().on_failure(journal);
  auto first  = runner.run([&](test::Simulation &sim) { scenario(sim, 2); });
  ASSERT_TRUE(first.is_err());
  EXPECT_EQ(first.unwrap_err().error, xErrno_NotSupported);
  auto replay = runner.replay(journal).run([&](test::Simulation &sim) { scenario(sim, 3); });
  ASSERT_TRUE(replay.is_err());
  EXPECT_EQ(replay.unwrap_err().error, xErrno_InvalidState);
  EXPECT_NE(std::strstr(replay.unwrap_err().message.c_str(), "bound"), nullptr);
}

TEST(SimulationExplore, IndependentSeedsAndBothKindsOfScenario) {
  uint64_t total  = 0;
  auto     result = test::explore().seeds(128).workers(2).run([&](test::Simulation &sim) {
    EXPECT_EQ(sim.seed(), total++);
    auto node = sim.node("one");
    auto job  = node.spawn_shared([] { return after(1).then([] { return 42; }); });
    EXPECT_EQ(sim.run_until(job), 42);
  });
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(*result, 128u);
  EXPECT_EQ(total, 128u);
  auto stalled = test::explore().max_steps(1).run([](test::Simulation &sim) {
    sim.node("hot").spawn([] { return after(10); });
    sim.advance(10);
  });
  ASSERT_TRUE(stalled.is_err());
  EXPECT_EQ(stalled.unwrap_err().error, xErrno_Timeout);
  EXPECT_EQ(stalled.unwrap_err().pending.online_nodes, 1u);
  EXPECT_EQ(stalled.unwrap_err().pending.timers, 1u);
}

#if X_TRACING
// All four children share a shard. The first one suspends last, so lazy
// insertion on the first suspension changes the order in which stop wakes them.
struct RecordDrop {
  RecordDrop(Vec<unsigned> &order, unsigned index) : order(&order), index(index) {}
  RecordDrop(RecordDrop &&other) noexcept : order(other.order), index(other.index) {
    other.order = nullptr;
  }
  ~RecordDrop() {
    if (order) order->push(index);
  }

  Promise<void> operator()() {
    if (index == 0) return task::yield_now().then([] { return after(100); });
    return after(100);
  }

  Vec<unsigned> *order;
  unsigned       index;
};

TEST_F(SimulationReplay, CrashReplaysTheSameCleanupOrderWithoutTheRecorder) {
  Vec<unsigned> order;
  auto          scenario = [&](test::Simulation &sim) {
    auto node = sim.node("n");
    node.spawn_shared([&] {
      for (unsigned i = 0; i < 4; ++i)
        xpp::spawn(RecordDrop(order, i));
    });
    EXPECT_TRUE(sim.run_until_idle()) << sim.message();
    EXPECT_TRUE(order.empty());
    EXPECT_EQ(node.crash(), xErrno_Ok);
    return false;
  };
  auto first = test::explore().on_failure(journal, trace).run(scenario);
  ASSERT_TRUE(first.is_err());
  ASSERT_EQ(first.unwrap_err().save_error, xErrno_Ok);
  ASSERT_FALSE(first.unwrap_err().snapshot_error);
  ASSERT_EQ(order.len(), 4u);
  auto recorded = std::move(order);
  auto replay   = test::explore().replay(journal).run(scenario);
  ASSERT_TRUE(replay.is_err());
  EXPECT_STREQ(replay.unwrap_err().message.c_str(), "simulation invariant failed");
  ASSERT_EQ(order.len(), recorded.len());
  EXPECT_TRUE(std::equal(order.begin(), order.end(), recorded.begin()));
}

TEST_F(SimulationReplay, ControllerNotificationsStayWithinTheVirtualSnapshot) {
  enum Action {
    Resolve,
    Abort,
    Stop,
    Crash,
    OtherWorld
  };
  for (bool shared : {false, true}) {
    for (auto action : {Resolve, Abort, Stop, Crash, OtherWorld}) {
      SCOPED_TRACE(xpp::test::Message() << "shared=" << shared << " action=" << action);
      auto recorder = tracing::flight_recorder();
      recorder.history_ms(0);
      auto built = tracing::registry().with(recorder).build();
      ASSERT_TRUE(built);
      auto             signal = async<int>();
      test::Simulation sim(42, *built);
      auto             node = sim.node("server", 2);
      auto             body = [&] { return std::move(signal.first); };
      auto             job  = shared ? node.spawn_shared(body) : node.executor(1).spawn(body);
      ASSERT_TRUE(sim.advance(3));
      ASSERT_FALSE(job.is_finished());
      switch (action) {
      case Resolve:
        signal.second.resolve(5);
        break;
      case Abort:
        job.abort();
        break;
      case Stop:
        node.runtime().request_stop();
        break;
      case Crash:
        ASSERT_EQ(node.crash(), xErrno_Ok);
        break;
      case OtherWorld: {
        test::Simulation other;
        other.elapse(20);
        other.node("notifier").spawn([&] { signal.second.resolve(5); });
        ASSERT_TRUE(other.run_until_idle());
        break;
      }
      }
      ASSERT_TRUE(sim.run_until_idle()) << sim.message();
      ASSERT_TRUE(job.is_finished());
      auto result = job.join().into_result().await();
      if (action == Resolve || action == OtherWorld) {
        ASSERT_TRUE(result);
        EXPECT_EQ(*result, 5);
      } else {
        ASSERT_TRUE(result.is_err());
        EXPECT_EQ(result.unwrap_err(), AsyncError::Cancelled);
      }
      auto snapshot = sim.snapshot(recorder, trace).await();
      ASSERT_TRUE(snapshot);
      EXPECT_EQ(snapshot->end_ns, 3000000u);
      EXPECT_GT(snapshot->records, 0u);
      EXPECT_EQ(snapshot->records, recorder.counters().recorded);
    }
  }
}

TEST_F(SimulationReplay, FailureTimelineUsesVirtualTimeAndLinksBackToDecisions) {
  auto result = test::explore().on_failure(journal, trace).run([](test::Simulation &sim) {
    net::UdpSocket sender, receiver;
    auto           a = sim.node("a");
    auto           b = sim.node("b");
    a.spawn_shared([] {});
    b.executor().spawn([] {});
    sim.network().latency(a, b, 3);
    auto source  = a.spawn([] { return net::UdpSocket::bind("a:7000"); });
    auto target  = b.spawn([] { return net::UdpSocket::bind("b:7000"); });
    sender       = sim.run_until(source).unwrap();
    receiver     = sim.run_until(target).unwrap();
    auto address = receiver.local_addr().unwrap();
    auto send    = a.spawn([&] { return sender.send_to("a", 1, address); });
    char byte    = 0;
    auto receive = b.spawn([&] { return receiver.recv_from(&byte, 1); });
    EXPECT_TRUE(sim.run_until(send).is_ok());
    EXPECT_TRUE(sim.run_until(receive).is_ok());
    EXPECT_EQ(byte, 'a');
    sender.close();
    receiver.close();
    sim.run_until_idle();
    EXPECT_EQ(a.crash(), xErrno_Ok);
    EXPECT_EQ(b.crash(), xErrno_Ok);
    return false;
  });
  ASSERT_TRUE(result.is_err());
  auto &failure = result.unwrap_err();
  ASSERT_FALSE(failure.snapshot_error);
  ASSERT_EQ(failure.save_error, xErrno_Ok);
  ASSERT_EQ(failure.now_ns, 3000000u);

  FILE *file = std::fopen(trace, "rb");
  ASSERT_TRUE(file);
  Vec<char> json;
  int       c;
  while ((c = std::fgetc(file)) != EOF)
    json.push(static_cast<char>(c));
  ASSERT_EQ(std::fclose(file), 0);
  auto *root = xJsonParseCopy(json.data(), json.len());
  ASSERT_NE(root, nullptr);
  auto *events = xJsonObjectGet(root, "traceEvents");
  auto *stats  = xJsonObjectGet(root, "flightRecorder");
  EXPECT_EQ(xJsonInt(xJsonObjectGet(stats, "end_ns")), 3000000);
  EXPECT_EQ(xJsonInt(xJsonObjectGet(stats, "dropped")), 0);
  uint64_t steps = 0, packets = 0, polls = 0;
  unsigned nodes = 0;
  for (int i = 0; i < xJsonArraySize(events); ++i) {
    auto *event = xJsonArrayGet(events, i);
    auto *args  = xJsonObjectGet(event, "args");
    auto *kind  = xJsonString(xJsonObjectGet(args, "kind"));
    if (!kind) continue;
    EXPECT_LE(xJsonInt(xJsonObjectGet(args, "timestamp_ns")), 3000000);
    if (!std::strcmp(kind, "task.poll.begin")) ++polls;
    if (!std::strcmp(kind, "sim.packet")) {
      ++packets;
      EXPECT_EQ(xJsonInt(xJsonObjectGet(args, "timestamp_ns")), 3000000);
    } else if (std::strcmp(kind, "sim.step")) {
      continue;
    } else {
      const auto node = xJsonInt(xJsonObjectGet(event, "pid"));
      EXPECT_EQ(xJsonInt(xJsonObjectGet(event, "tid")), 1);
      if (node == 1 || node == 2) nodes |= 1u << node;
    }
    ++steps;
    EXPECT_LT(static_cast<uint64_t>(xJsonInt(xJsonObjectGet(args, "value"))), failure.decisions);
  }
  EXPECT_EQ(steps, failure.steps);
  EXPECT_EQ(packets, 1u);
  EXPECT_GT(polls, 0u);
  EXPECT_EQ(nodes, 6u);
  xJsonFree(root);
}
#endif

} // namespace
} // namespace xpp
