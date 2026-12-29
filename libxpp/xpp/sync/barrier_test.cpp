/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/promise/combinators.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/sync/barrier.h>
#include <xpp/vec.h>

namespace xpp {
namespace {
using sync::Barrier;
using sync::BarrierError;

using WaitOutcome = Result<Barrier::WaitResult, BarrierError>;
using WaitNode    = _::OwnPromiseNode<WaitOutcome>;

static_assert(!std::is_copy_constructible<Barrier::Participant>::value, "move only");
static_assert(!std::is_copy_assignable<Barrier::Participant>::value, "move only");
static_assert(std::is_nothrow_move_constructible<Barrier::Participant>::value, "nothrow move");
static_assert(std::is_nothrow_move_assignable<Barrier::Participant>::value, "nothrow assign");

struct WaitProbe {
  explicit WaitProbe(Barrier::Participant &participant)
      : node(_::_extract_node(participant.wait())) {}

  Option<WaitOutcome> poll(const PromiseContext &cx) {
    return node->poll(cx);
  }

  void cancel() noexcept {
    node.reset();
  }

  WaitNode node;
};

void expect_poll_error(const Option<WaitOutcome> &outcome, BarrierError error) {
  ASSERT_TRUE(outcome);
  const WaitOutcome &result = outcome.unwrap();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), error);
}

void expect_poll_ok(const Option<WaitOutcome> &outcome, bool leader) {
  ASSERT_TRUE(outcome);
  const WaitOutcome &result = outcome.unwrap();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(result.unwrap().is_leader(), leader);
}

void expect_drop_error(const Result<void, BarrierError> &result, BarrierError error) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err(), error);
}

void expect_drop_ok(const Result<void, BarrierError> &result) {
  EXPECT_TRUE(result.is_ok());
}

void expect_await_error(const WaitOutcome &outcome, BarrierError error) {
  ASSERT_TRUE(outcome.is_err());
  EXPECT_EQ(outcome.unwrap_err(), error);
}

TEST(BarrierTest, ZeroParticipantsAndParticipantIdentityIsMoveOnly) {
  EXPECT_TRUE(Barrier::participants(0).empty());

  auto participants = Barrier::participants(2);
  ASSERT_EQ(participants.len(), 2u);
  auto first  = std::move(participants[0]);
  auto second = std::move(participants[1]);

  expect_drop_error(std::move(participants[0]).arrive_and_drop(), BarrierError::Inactive);
  expect_await_error(participants[0].wait().await(), BarrierError::Inactive);
  expect_drop_ok(std::move(first).arrive_and_drop());
  expect_drop_ok(std::move(second).arrive_and_drop());
}

TEST(BarrierTest, WaitRegistersOnlyOnFirstPoll) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  auto           unpolled = a.wait();
  PromiseContext cx;
  WaitProbe      b_probe(b);
  WaitProbe      c_probe(c);
  ASSERT_FALSE(b_probe.poll(cx));
  ASSERT_FALSE(c_probe.poll(cx));

  // The unpolled wait did not claim a. Dropping a contributes this
  // generation's final arrival and leaves the old wait inactive.
  expect_drop_ok(std::move(a).arrive_and_drop());
  expect_await_error(std::move(unpolled).await(), BarrierError::Inactive);
  expect_poll_ok(b_probe.poll(cx), false);
  expect_poll_ok(c_probe.poll(cx), true);

  expect_drop_error(std::move(a).arrive_and_drop(), BarrierError::Inactive);
  expect_drop_ok(std::move(b).arrive_and_drop());
  expect_drop_ok(std::move(c).arrive_and_drop());
}

TEST(BarrierTest, RepeatPollAndDuplicateWaitShareOneArrival) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  PromiseContext first_context;
  PromiseContext second_context;
  WaitProbe      a_probe(a);
  WaitProbe      b_probe(b);
  ASSERT_FALSE(a_probe.poll(first_context));
  ASSERT_FALSE(a_probe.poll(second_context));
  ASSERT_FALSE(b_probe.poll(first_context));

  WaitProbe duplicate(a);
  expect_poll_error(duplicate.poll(first_context), BarrierError::AlreadyWaiting);
  duplicate.cancel();
  expect_drop_error(std::move(a).arrive_and_drop(), BarrierError::AlreadyWaiting);

  // Cancelling the rejected node must not disturb a's registered wait.
  expect_drop_ok(std::move(c).arrive_and_drop());
  expect_poll_ok(a_probe.poll(first_context), false);
  expect_poll_ok(b_probe.poll(first_context), true);

  expect_drop_ok(std::move(a).arrive_and_drop());
  expect_drop_ok(std::move(b).arrive_and_drop());
}

TEST(BarrierTest, ExhaustedBudgetDoesNotRegisterOrConsumeAnArrival) {
  auto           participants = Barrier::participants(2);
  PromiseContext empty;
  while (empty.remaining_budget())
    empty.consume_budget();
  WaitProbe first(participants[0]);
  WaitProbe other(participants[1]);
  ASSERT_FALSE(first.poll(empty));
  PromiseContext cx;
  const unsigned before = cx.remaining_budget();
  ASSERT_FALSE(other.poll(cx));
  EXPECT_EQ(cx.remaining_budget(), before);
  expect_poll_ok(first.poll(cx), true);
  ASSERT_FALSE(other.poll(empty));
  other.cancel();
  expect_drop_error(std::move(participants[1]).arrive_and_drop(), BarrierError::PendingResult);
  WaitProbe retry(participants[1]);
  expect_poll_ok(retry.poll(cx), false);
  EXPECT_EQ(cx.remaining_budget(), before - 2);
}

TEST(BarrierTest, ANewWakerReplacesTheOldOneWithoutReorderingArrivals) {
  EventLoop      loop;
  WaitScope      scope(loop);
  auto           participants = Barrier::participants(3);
  int            stale = 0, fresh = 0;
  auto           count = [](void *arg) { ++*static_cast<int *>(arg); };
  PromiseContext old(PromiseWaker::create_with_wake_cb(count, &stale));
  PromiseContext updated(PromiseWaker::create_with_wake_cb(count, &fresh));
  WaitProbe      first(participants[0]), second(participants[1]);
  ASSERT_FALSE(first.poll(old));
  ASSERT_FALSE(second.poll(updated));
  ASSERT_FALSE(first.poll(updated));
  expect_drop_ok(std::move(participants[2]).arrive_and_drop());
  loop.run(RunMode::NoWait);
  EXPECT_EQ(stale, 0);
  EXPECT_EQ(fresh, 2);
  expect_poll_ok(first.poll(updated), false);
  expect_poll_ok(second.poll(updated), true);
}

TEST(BarrierTest, ReleasingAWakerCanCancelAnotherAndReenterTheNextRound) {
  auto           participants = Barrier::participants(3);
  WaitProbe      first(participants[0]), second(participants[1]), next(participants[0]);
  PromiseContext cx;
  struct Reenter {
    WaitProbe      &first;
    WaitProbe      &second;
    WaitProbe      &next;
    PromiseContext &cx;
    bool            ran;
  } calls{first, second, next, cx, false};
  {
    auto waker = PromiseWaker::create();
    waker.attach_wake_arg(
      &calls, [](void *) {},
      [](void *arg) {
        auto &r = *static_cast<Reenter *>(arg);
        r.ran   = true;
        r.second.cancel();
        expect_poll_ok(r.first.poll(r.cx), false);
        EXPECT_FALSE(r.next.poll(r.cx));
      });
    PromiseContext initial(waker);
    ASSERT_FALSE(first.poll(initial));
  }
  ASSERT_FALSE(second.poll(cx));
  expect_drop_ok(std::move(participants[2]).arrive_and_drop());
  ASSERT_TRUE(calls.ran);
  WaitProbe retry(participants[1]), last(participants[1]);
  expect_poll_ok(retry.poll(cx), true);
  ASSERT_FALSE(next.poll(cx));
  expect_poll_ok(last.poll(cx), true);
  expect_poll_ok(next.poll(cx), false);
}

TEST(BarrierTest, CancellingBeforeReleaseAllowsRetry) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  PromiseContext cx;
  WaitProbe      b_probe(b);
  WaitProbe      a_probe(a);
  ASSERT_FALSE(b_probe.poll(cx));
  ASSERT_FALSE(a_probe.poll(cx));
  expect_drop_error(std::move(a).arrive_and_drop(), BarrierError::AlreadyWaiting);

  a_probe.cancel();
  expect_drop_ok(std::move(c).arrive_and_drop());

  WaitProbe retry(a);
  expect_poll_ok(retry.poll(cx), true);
  expect_poll_ok(b_probe.poll(cx), false);

  expect_drop_ok(std::move(a).arrive_and_drop());
  expect_drop_ok(std::move(b).arrive_and_drop());
}

TEST(BarrierTest, CancellingBeforeReleaseAllowsActiveExit) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  PromiseContext cx;
  WaitProbe      b_probe(b);
  WaitProbe      a_probe(a);
  ASSERT_FALSE(b_probe.poll(cx));
  ASSERT_FALSE(a_probe.poll(cx));

  a_probe.cancel();
  expect_drop_ok(std::move(c).arrive_and_drop());
  expect_drop_ok(std::move(a).arrive_and_drop());
  expect_poll_ok(b_probe.poll(cx), true);
  expect_drop_ok(std::move(b).arrive_and_drop());
}

TEST(BarrierTest, CancellingAfterReleaseRetainsResultAndLeader) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  PromiseContext cx;
  WaitProbe      b_probe(b);
  WaitProbe      a_probe(a);
  ASSERT_FALSE(b_probe.poll(cx));
  ASSERT_FALSE(a_probe.poll(cx));

  // c contributes the final arrival and exits. a was the last waiter to
  // register, so a's pending result carries the leader marker.
  expect_drop_ok(std::move(c).arrive_and_drop());
  a_probe.cancel();

  expect_drop_error(std::move(a).arrive_and_drop(), BarrierError::PendingResult);
  auto retained = a.wait().await();
  ASSERT_TRUE(retained.is_ok());
  EXPECT_TRUE(retained.unwrap().is_leader());
  expect_poll_ok(b_probe.poll(cx), false);

  // Cancelling after delivery must not disturb the next generation.
  b_probe.cancel();
  WaitProbe next_b(b);
  WaitProbe next_a(a);
  ASSERT_FALSE(next_b.poll(cx));
  expect_poll_ok(next_a.poll(cx), true);
  expect_poll_ok(next_b.poll(cx), false);

  expect_drop_ok(std::move(a).arrive_and_drop());
  expect_drop_ok(std::move(b).arrive_and_drop());
}

TEST(BarrierTest, LastArrivalIsTheOnlyLeaderEvenWhenExitReleases) {
  {
    auto participants = Barrier::participants(3);
    auto a            = std::move(participants[0]);
    auto b            = std::move(participants[1]);
    auto c            = std::move(participants[2]);

    PromiseContext cx;
    WaitProbe      a_probe(a);
    WaitProbe      b_probe(b);
    WaitProbe      c_probe(c);
    ASSERT_FALSE(a_probe.poll(cx));
    ASSERT_FALSE(b_probe.poll(cx));
    expect_poll_ok(c_probe.poll(cx), true);
    expect_poll_ok(a_probe.poll(cx), false);
    expect_poll_ok(b_probe.poll(cx), false);

    expect_drop_ok(std::move(a).arrive_and_drop());
    expect_drop_ok(std::move(b).arrive_and_drop());
    expect_drop_ok(std::move(c).arrive_and_drop());
  }
  {
    auto participants = Barrier::participants(3);
    auto a            = std::move(participants[0]);
    auto b            = std::move(participants[1]);
    auto c            = std::move(participants[2]);

    PromiseContext cx;
    WaitProbe      a_probe(a);
    WaitProbe      b_probe(b);
    ASSERT_FALSE(a_probe.poll(cx));
    ASSERT_FALSE(b_probe.poll(cx));
    expect_drop_ok(std::move(c).arrive_and_drop());
    expect_poll_ok(a_probe.poll(cx), false);
    expect_poll_ok(b_probe.poll(cx), true);

    expect_drop_ok(std::move(a).arrive_and_drop());
    expect_drop_ok(std::move(b).arrive_and_drop());
  }
}

TEST(BarrierTest, AllParticipantsCanExitNormallyWithoutALeader) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  auto old_a = a.wait();
  auto old_b = b.wait();
  auto old_c = c.wait();

  expect_drop_ok(std::move(a).arrive_and_drop());
  expect_drop_ok(std::move(b).arrive_and_drop());
  expect_drop_ok(std::move(c).arrive_and_drop());

  expect_await_error(std::move(old_a).await(), BarrierError::Inactive);
  expect_await_error(std::move(old_b).await(), BarrierError::Inactive);
  expect_await_error(std::move(old_c).await(), BarrierError::Inactive);
  expect_drop_error(std::move(a).arrive_and_drop(), BarrierError::Inactive);
  expect_await_error(a.wait().await(), BarrierError::Inactive);
}

TEST(BarrierTest, DestroyingLiveHandleBeforeReleaseBreaksWaiters) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  PromiseContext cx;
  WaitProbe      a_probe(a);
  WaitProbe      b_probe(b);
  ASSERT_FALSE(a_probe.poll(cx));
  ASSERT_FALSE(b_probe.poll(cx));

  { Barrier::Participant abandoned(std::move(c)); }

  expect_poll_error(a_probe.poll(cx), BarrierError::Broken);
  expect_poll_error(b_probe.poll(cx), BarrierError::Broken);
  expect_drop_error(std::move(a).arrive_and_drop(), BarrierError::Broken);
  expect_await_error(a.wait().await(), BarrierError::Broken);
  expect_drop_error(std::move(c).arrive_and_drop(), BarrierError::Inactive);
  expect_await_error(c.wait().await(), BarrierError::Inactive);
}

TEST(BarrierTest, BrokenBarrierKeepsExistingWaitAndReplyPriority) {
  {
    auto participants = Barrier::participants(3);
    auto x            = std::move(participants[0]);
    auto y            = std::move(participants[1]);
    auto z            = std::move(participants[2]);

    PromiseContext cx;
    WaitProbe      x_probe(x);
    ASSERT_FALSE(x_probe.poll(cx));
    { Barrier::Participant abandoned(std::move(z)); }

    expect_drop_error(std::move(x).arrive_and_drop(), BarrierError::AlreadyWaiting);
    x_probe.cancel();
    expect_drop_error(std::move(x).arrive_and_drop(), BarrierError::Broken);
  }
  {
    auto participants = Barrier::participants(3);
    auto a            = std::move(participants[0]);
    auto b            = std::move(participants[1]);
    auto c            = std::move(participants[2]);

    PromiseContext cx;
    WaitProbe      a_probe(a);
    WaitProbe      b_probe(b);
    ASSERT_FALSE(a_probe.poll(cx));
    ASSERT_FALSE(b_probe.poll(cx));
    expect_drop_ok(std::move(c).arrive_and_drop());
    expect_poll_ok(a_probe.poll(cx), false);

    // The completion reply was published before a broke the barrier. b
    // must still receive that reply before later operations report Broken.
    { auto gone = std::move(a); }
    expect_poll_ok(b_probe.poll(cx), true);
    expect_drop_error(std::move(b).arrive_and_drop(), BarrierError::Broken);
    expect_await_error(b.wait().await(), BarrierError::Broken);
  }
}

TEST(BarrierTest, MoveAssignmentOverValidHandleRetiresOldIdentity) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  PromiseContext cx;
  WaitProbe      b_probe(b);
  ASSERT_FALSE(b_probe.poll(cx));

  a = std::move(c);
  expect_poll_error(b_probe.poll(cx), BarrierError::Broken);
  expect_drop_error(std::move(c).arrive_and_drop(), BarrierError::Inactive);
  expect_await_error(c.wait().await(), BarrierError::Inactive);
  expect_await_error(a.wait().await(), BarrierError::Broken);
}

TEST(BarrierTest, MovingEmptyHandlesAndSelfAssignmentDoNotBreak) {
  auto participants = Barrier::participants(2);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  // `participants[0]` and `[1]` are now empty handles. Transferring one
  // empty handle into another must not break the live participants.
  participants[0] = std::move(participants[1]);
  participants[1] = std::move(participants[0]);

  PromiseContext cx;
  WaitProbe      a_probe(a);
  WaitProbe      b_probe(b);
  ASSERT_FALSE(a_probe.poll(cx));
  expect_poll_ok(b_probe.poll(cx), true);
  expect_poll_ok(a_probe.poll(cx), false);

  expect_drop_ok(std::move(a).arrive_and_drop());
  expect_drop_ok(std::move(b).arrive_and_drop());
}

TEST(BarrierTest, PublishedRepliesOutliveLaterHandleDestruction) {
  {
    auto participants = Barrier::participants(3);
    auto a            = std::move(participants[0]);
    auto b            = std::move(participants[1]);
    auto c            = std::move(participants[2]);

    PromiseContext cx;
    WaitProbe      a_probe(a);
    WaitProbe      b_probe(b);
    ASSERT_FALSE(a_probe.poll(cx));
    ASSERT_FALSE(b_probe.poll(cx));
    expect_drop_ok(std::move(c).arrive_and_drop());
    expect_poll_ok(a_probe.poll(cx), false);

    { auto gone = std::move(a); }
    expect_poll_ok(b_probe.poll(cx), true);
  }
  {
    auto participants = Barrier::participants(3);
    auto a            = std::move(participants[0]);
    auto b            = std::move(participants[1]);
    auto c            = std::move(participants[2]);

    PromiseContext cx;
    WaitProbe      a_probe(a);
    WaitProbe      b_probe(b);
    ASSERT_FALSE(a_probe.poll(cx));
    ASSERT_FALSE(b_probe.poll(cx));
    expect_drop_ok(std::move(c).arrive_and_drop());

    { auto gone = std::move(a); }
    expect_poll_ok(a_probe.poll(cx), false);
    expect_poll_ok(b_probe.poll(cx), true);
  }
}

constexpr size_t kThreadRounds = 256;

struct ThreadRunner {
  Barrier::Participant participant;
  size_t               id;
  size_t               rounds;
  int (*published)[3];
  std::atomic<unsigned> *leaders;
  std::atomic<bool>     *valid;

  ThreadRunner(Barrier::Participant &&p, size_t index, size_t count, int (*values)[3],
               std::atomic<unsigned> *leader_counts, std::atomic<bool> *ok)
      : participant(std::move(p)), id(index), rounds(count), published(values),
        leaders(leader_counts), valid(ok) {}

  void run() {
    for (size_t round = 0; round < rounds; ++round) {
      published[round][id] = 1;
      WaitOutcome outcome  = participant.wait().await();
      if (outcome.is_err()) {
        valid->store(false, std::memory_order_relaxed);
        return;
      }
      if (outcome.unwrap().is_leader()) leaders[round].fetch_add(1, std::memory_order_relaxed);
      for (size_t peer = 0; peer < 3; ++peer) {
        if (published[round][peer] != 1) valid->store(false, std::memory_order_relaxed);
      }
    }
  }
};

TEST(BarrierTest, ThreadsSynchronizePublishDataAndChooseOneLeader) {
  auto participants = Barrier::participants(3);
  auto a            = std::move(participants[0]);
  auto b            = std::move(participants[1]);
  auto c            = std::move(participants[2]);

  int                   published[kThreadRounds][3] = {};
  std::atomic<unsigned> leaders[kThreadRounds];
  std::atomic<bool>     valid{true};
  for (auto &leaders_for_round : leaders)
    leaders_for_round.store(0, std::memory_order_relaxed);

  ThreadRunner first(std::move(a), 0, kThreadRounds, published, leaders, &valid);
  ThreadRunner second(std::move(b), 1, kThreadRounds, published, leaders, &valid);
  ThreadRunner third(std::move(c), 2, kThreadRounds, published, leaders, &valid);

  std::thread thread_first(&ThreadRunner::run, &first);
  std::thread thread_second(&ThreadRunner::run, &second);
  std::thread thread_third(&ThreadRunner::run, &third);
  thread_first.join();
  thread_second.join();
  thread_third.join();

  EXPECT_TRUE(valid.load(std::memory_order_relaxed));
  for (auto &leaders_for_round : leaders)
    EXPECT_EQ(leaders_for_round.load(std::memory_order_relaxed), 1u);
}

constexpr unsigned kRuntimeRounds = 256;

struct RuntimeStep {
  Barrier::Participant participant;
  size_t               id;
  unsigned             phase;
  unsigned             rounds;
  int (*published)[3];
  std::atomic<unsigned> *leaders;
  std::atomic<bool>     *valid;

  RuntimeStep(Barrier::Participant &&p, size_t index, unsigned count, int (*values)[3],
              std::atomic<unsigned> *leader_counts, std::atomic<bool> *ok)
      : participant(std::move(p)), id(index), phase(0), rounds(count), published(values),
        leaders(leader_counts), valid(ok) {}

  RuntimeStep(RuntimeStep &&) noexcept            = default;
  RuntimeStep &operator=(RuntimeStep &&) noexcept = default;
  RuntimeStep(const RuntimeStep &)                = delete;
  RuntimeStep &operator=(const RuntimeStep &)     = delete;

  Promise<bool> operator()() {
    published[phase][id] = 1;
    return participant.wait().then([this](WaitOutcome outcome) {
      if (outcome.is_err()) {
        valid->store(false, std::memory_order_relaxed);
        return false;
      }
      if (outcome.unwrap().is_leader()) leaders[phase].fetch_add(1, std::memory_order_relaxed);
      for (size_t peer = 0; peer < 3; ++peer) {
        if (published[phase][peer] != 1) valid->store(false, std::memory_order_relaxed);
      }
      ++phase;
      return phase < rounds;
    });
  }
};

struct RuntimeTask {
  RuntimeStep step;

  explicit RuntimeTask(RuntimeStep &&value) : step(std::move(value)) {}
  RuntimeTask(RuntimeTask &&) noexcept            = default;
  RuntimeTask &operator=(RuntimeTask &&) noexcept = default;
  RuntimeTask(const RuntimeTask &)                = delete;
  RuntimeTask &operator=(const RuntimeTask &)     = delete;

  Promise<void> operator()() {
    return repeat_while(std::move(step));
  }
};

TEST(BarrierTest, RuntimeWorkersSynchronizePublishDataAndChooseOneLeader) {
  for (size_t workers : {size_t{1}, size_t{2}, size_t{3}}) {
    SCOPED_TRACE(workers);
    auto                  participants                 = Barrier::participants(3);
    int                   published[kRuntimeRounds][3] = {};
    std::atomic<unsigned> leaders[kRuntimeRounds];
    std::atomic<bool>     valid{true};
    for (auto &leaders_for_phase : leaders)
      leaders_for_phase.store(0, std::memory_order_relaxed);

    auto    runtime = Runtime::builder().workers(workers).build().expect("runtime setup");
    auto    first  = runtime.spawn(RuntimeTask(
      RuntimeStep(std::move(participants[0]), 0, kRuntimeRounds, published, leaders, &valid)));
    auto    second = runtime.spawn(RuntimeTask(
      RuntimeStep(std::move(participants[1]), 1, kRuntimeRounds, published, leaders, &valid)));
    auto    third  = runtime.spawn(RuntimeTask(
      RuntimeStep(std::move(participants[2]), 2, kRuntimeRounds, published, leaders, &valid)));

    first.join().await();
    second.join().await();
    third.join().await();
    runtime.shutdown();

    EXPECT_TRUE(valid.load(std::memory_order_relaxed));
    for (auto &leaders_for_phase : leaders)
      EXPECT_EQ(leaders_for_phase.load(std::memory_order_relaxed), 1u);
  }
}

constexpr unsigned kDropPhases = 10;

struct DropReport {
  unsigned published[kDropPhases + 1][3];
  unsigned leaders[kDropPhases + 1][3];
  unsigned exit_phase[3];

  DropReport(unsigned first_exit, unsigned second_exit, unsigned third_exit) {
    for (unsigned phase = 0; phase <= kDropPhases; ++phase) {
      for (size_t id = 0; id < 3; ++id) {
        published[phase][id] = 0;
        leaders[phase][id]   = 0;
      }
    }
    exit_phase[0] = first_exit;
    exit_phase[1] = second_exit;
    exit_phase[2] = third_exit;
  }
};

struct DropStep {
  Barrier::Participant participant;
  size_t               id;
  DropReport          *report;
  unsigned             phase;
  std::atomic<bool>   *valid;

  DropStep(Barrier::Participant &&p, size_t index, DropReport *result, std::atomic<bool> *ok)
      : participant(std::move(p)), id(index), report(result), phase(0), valid(ok) {}

  DropStep(DropStep &&) noexcept            = default;
  DropStep &operator=(DropStep &&) noexcept = default;
  DropStep(const DropStep &)                = delete;
  DropStep &operator=(const DropStep &)     = delete;

  Promise<bool> operator()() {
    report->published[phase][id] = 1;
    if (phase == report->exit_phase[id]) {
      auto dropped = std::move(participant).arrive_and_drop();
      if (dropped.is_err()) valid->store(false, std::memory_order_relaxed);
      return resolve(false);
    }
    return participant.wait().then([this](WaitOutcome outcome) {
      if (outcome.is_err()) {
        valid->store(false, std::memory_order_relaxed);
        return false;
      }
      if (outcome.unwrap().is_leader()) ++report->leaders[phase][id];
      for (size_t peer = 0; peer < 3; ++peer) {
        if (phase <= report->exit_phase[peer] && report->published[phase][peer] != 1)
          valid->store(false, std::memory_order_relaxed);
      }
      ++phase;
      return true;
    });
  }
};

struct DropTask {
  DropStep step;

  explicit DropTask(DropStep &&value) : step(std::move(value)) {}
  DropTask(DropTask &&) noexcept            = default;
  DropTask &operator=(DropTask &&) noexcept = default;
  DropTask(const DropTask &)                = delete;
  DropTask &operator=(const DropTask &)     = delete;

  Promise<void> operator()() {
    return repeat_while(std::move(step));
  }
};

TEST(BarrierTest, ActiveExitTransitionsPreservePublicationAndLeaderCount) {
  for (size_t workers : {size_t{1}, size_t{2}, size_t{3}}) {
    for (unsigned pattern = 0; pattern < 2; ++pattern) {
      for (unsigned iteration = 0; iteration < 8; ++iteration) {
        SCOPED_TRACE(workers);
        SCOPED_TRACE(pattern);
        SCOPED_TRACE(iteration);
        DropReport        report = pattern == 0 ? DropReport(10, 10, 2) : DropReport(10, 6, 2);
        std::atomic<bool> valid{true};
        auto              participants = Barrier::participants(3);

        auto    runtime = Runtime::builder().workers(workers).build().expect("runtime setup");
        auto    first =
          runtime.spawn(DropTask(DropStep(std::move(participants[0]), 0, &report, &valid)));
        auto second =
          runtime.spawn(DropTask(DropStep(std::move(participants[1]), 1, &report, &valid)));
        auto third =
          runtime.spawn(DropTask(DropStep(std::move(participants[2]), 2, &report, &valid)));
        first.join().await();
        second.join().await();
        third.join().await();
        runtime.shutdown();

        ASSERT_TRUE(valid.load(std::memory_order_relaxed));
        for (unsigned phase = 0; phase <= kDropPhases; ++phase) {
          unsigned total = 0;
          for (size_t id = 0; id < 3; ++id) {
            total += report.leaders[phase][id];
            if (phase >= report.exit_phase[id]) EXPECT_EQ(report.leaders[phase][id], 0u);
          }
          EXPECT_EQ(total, phase < kDropPhases ? 1u : 0u);
        }
      }
    }
  }
}

TEST(BarrierTest, ConcurrentReleaseAndCancellationPreserveSingleLeader) {
  constexpr unsigned kIterations           = 128;
  unsigned           release_before_cancel = 0;

  for (unsigned iteration = 0; iteration < kIterations; ++iteration) {
    SCOPED_TRACE(iteration);
    auto participants = Barrier::participants(3);
    auto a            = std::move(participants[0]);
    auto b            = std::move(participants[1]);
    auto c            = std::move(participants[2]);

    PromiseContext cx;
    WaitProbe      b_probe(b);
    WaitProbe      a_probe(a);
    ASSERT_FALSE(b_probe.poll(cx));
    ASSERT_FALSE(a_probe.poll(cx));

    std::atomic<bool> start{false};
    std::atomic<bool> exited{true};
    std::thread       exit_thread([&] {
      while (!start.load(std::memory_order_acquire))
        std::this_thread::yield();
      auto dropped = std::move(c).arrive_and_drop();
      if (dropped.is_err()) exited.store(false, std::memory_order_relaxed);
    });

    start.store(true, std::memory_order_release);
    if ((iteration & 1u) == 0) exit_thread.join();
    a_probe.cancel();
    if (exit_thread.joinable()) exit_thread.join();
    EXPECT_TRUE(exited.load(std::memory_order_relaxed));

    auto a_drop = std::move(a).arrive_and_drop();
    if (a_drop.is_err()) {
      ASSERT_EQ(a_drop.unwrap_err(), BarrierError::PendingResult);
      ++release_before_cancel;
      auto retained = a.wait().await();
      ASSERT_TRUE(retained.is_ok());
      EXPECT_TRUE(retained.unwrap().is_leader());
      expect_drop_ok(std::move(a).arrive_and_drop());
      expect_poll_ok(b_probe.poll(cx), false);
    } else {
      expect_poll_ok(b_probe.poll(cx), true);
    }
    expect_drop_ok(std::move(b).arrive_and_drop());
  }

  // Every even iteration joins the exiting thread before cancelling a.
  EXPECT_GE(release_before_cancel, kIterations / 2);
}

} // namespace
} // namespace xpp
