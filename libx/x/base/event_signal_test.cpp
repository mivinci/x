/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef _WIN32

#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include <gtest/gtest.h>

#include <x/base/event.h>

namespace {

#if GTEST_HAS_DEATH_TEST
void check_blocked_sigterm() {
  sigset_t blocked;
  ASSERT_EQ(sigemptyset(&blocked), 0);
  ASSERT_EQ(sigaddset(&blocked, SIGTERM), 0);
  ASSERT_EQ(pthread_sigmask(SIG_BLOCK, &blocked, nullptr), 0);
  struct sigaction action = {};
  action.sa_handler       = SIG_DFL;
  ASSERT_EQ(sigemptyset(&action.sa_mask), 0);
  ASSERT_EQ(sigaction(SIGTERM, &action, nullptr), 0);

  xEventLoop loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  int calls = 0;
  ASSERT_EQ(
    xSignal(SIGTERM, [](int, void *arg) { ++*static_cast<int *>(arg); }, &calls), xErrno_Ok);

  // Legacy watches need another source of work for each poll.
  ASSERT_EQ(xEventLoopPost(loop, [](void *) {}, nullptr), xErrno_Ok);
  ASSERT_EQ(kill(getpid(), SIGTERM), 0);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  sigset_t pending;
  ASSERT_EQ(sigpending(&pending), 0);
  ASSERT_EQ(sigismember(&pending, SIGTERM), 1);
  ASSERT_EQ(calls, 0) << "SIGTERM is still blocked and pending";

  ASSERT_EQ(pthread_sigmask(SIG_UNBLOCK, &blocked, nullptr), 0);
  ASSERT_EQ(calls, 0) << "The loop has not polled since SIGTERM was unblocked";
  ASSERT_EQ(xEventLoopPost(loop, [](void *) {}, nullptr), xErrno_Ok);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  ASSERT_EQ(calls, 1);
  ASSERT_EQ(sigpending(&pending), 0);
  ASSERT_EQ(sigismember(&pending, SIGTERM), 0);
  ASSERT_EQ(xSignal(SIGTERM, nullptr, nullptr), xErrno_Ok);
  ASSERT_EQ(sigaction(SIGTERM, nullptr, &action), 0);
  ASSERT_EQ(action.sa_handler, SIG_DFL);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
}

TEST(EventSignalDeathTest, WaitsForDeliveryBeforeRestoringDefault) {
  // A process-directed signal can go to any unblocked thread. Only the child receives SIGTERM.
  ASSERT_EXIT(
    {
      check_blocked_sigterm();
      // GoogleTest suppresses the child's normal assertion output.
      const auto *result = ::testing::UnitTest::GetInstance()->current_test_info()->result();
      if (result->Failed()) {
        fprintf(stderr, "%s\n", result->GetTestPartResult(0).message());
        _exit(1);
      }
      _exit(0);
    },
    ::testing::ExitedWithCode(0), "");
}
#endif

void original_handler(int) {}

struct Watch {
  xSignalSubscription handle = nullptr;
  Watch              *cancel = nullptr;
  int                 calls  = 0;

  static void receive(int signo, void *arg) {
    EXPECT_EQ(signo, SIGUSR1);
    auto *watch = static_cast<Watch *>(arg);
    ++watch->calls;
    if (watch->cancel) {
      xSignalSubscription target = watch->cancel->handle;
      watch->cancel              = nullptr;
      EXPECT_EQ(xSignalUnsubscribe(target), xErrno_Ok);
    }
  }
};

class EventSignalSubscription : public ::testing::Test {
protected:
  xEventLoop loop = nullptr;
  Watch      first;
  Watch      second;

  void SetUp() override {
    struct sigaction action = {};
    action.sa_handler       = original_handler;
    ASSERT_EQ(sigemptyset(&action.sa_mask), 0);
    ASSERT_EQ(sigaddset(&action.sa_mask, SIGUSR2), 0);
    ASSERT_EQ(sigaction(SIGUSR1, &action, &m_old_action), 0);
    m_action_saved = true;

    sigset_t set;
    ASSERT_EQ(sigemptyset(&set), 0);
    ASSERT_EQ(sigaddset(&set, SIGUSR1), 0);
    ASSERT_EQ(pthread_sigmask(SIG_UNBLOCK, &set, &m_old_mask), 0);
    m_mask_saved = true;

    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void TearDown() override {
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
    if (m_mask_saved) EXPECT_EQ(pthread_sigmask(SIG_SETMASK, &m_old_mask, nullptr), 0);
    if (m_action_saved) {
      struct sigaction restored = {};
      ASSERT_EQ(sigaction(SIGUSR1, &m_old_action, &restored), 0);
      EXPECT_EQ(restored.sa_handler, original_handler);
      EXPECT_EQ(sigismember(&restored.sa_mask, SIGUSR2), 1);
    }
  }

private:
  struct sigaction m_old_action   = {};
  sigset_t         m_old_mask     = {};
  bool             m_action_saved = false;
  bool             m_mask_saved   = false;
};

TEST_F(EventSignalSubscription, UnsubscribeLeavesLegacyWatchUntilLoopDestruction) {
  ASSERT_EQ(xSignal(SIGUSR1, Watch::receive, &first), xErrno_Ok);
  ASSERT_EQ(xSignalSubscribe(SIGUSR1, Watch::receive, &second, &second.handle), xErrno_Ok);
  ASSERT_EQ(raise(SIGUSR1), 0);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
  EXPECT_EQ(first.calls, 1);
  EXPECT_EQ(second.calls, 1);

  ASSERT_EQ(xSignalUnsubscribe(second.handle), xErrno_Ok);
  ASSERT_EQ(raise(SIGUSR1), 0);
  ASSERT_EQ(xEventLoopPost(loop, [](void *) {}, nullptr), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  EXPECT_EQ(first.calls, 2);
  EXPECT_EQ(second.calls, 1);
}

TEST_F(EventSignalSubscription, DestroyingAnotherLoopDiscardsOnlyItsPendingCallback) {
  ASSERT_EQ(xSignalSubscribe(SIGUSR1, Watch::receive, &first, &first.handle), xErrno_Ok);
  xSignalSubscription rejected = first.handle;
  EXPECT_EQ(xSignalSubscribe(SIGUSR1, nullptr, nullptr, &rejected), xErrno_InvalidArg);
  EXPECT_EQ(rejected, nullptr);

  xEventLoop other = xEventLoopCreate();
  ASSERT_NE(other, nullptr);
  xEventLoopEnter(other);
  EXPECT_EQ(xSignalUnsubscribe(first.handle), xErrno_InvalidContext);
  EXPECT_EQ(xSignalSubscribe(SIGUSR1, Watch::receive, &second, &second.handle), xErrno_Ok);
  EXPECT_EQ(raise(SIGUSR1), 0);
  xEventLoopLeave();
  xEventLoopDestroy(other);

  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
  EXPECT_EQ(first.calls, 1);
  ASSERT_EQ(raise(SIGUSR1), 0);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
  EXPECT_EQ(first.calls, 2);
  EXPECT_EQ(second.calls, 0);
}

TEST_F(EventSignalSubscription, SelfCancellationKeepsOtherSubscriberActive) {
  first.cancel = &first;
  ASSERT_EQ(xSignalSubscribe(SIGUSR1, Watch::receive, &first, &first.handle), xErrno_Ok);
  ASSERT_EQ(xSignalSubscribe(SIGUSR1, Watch::receive, &second, &second.handle), xErrno_Ok);
  for (int i = 0; i < 2; ++i) {
    ASSERT_EQ(raise(SIGUSR1), 0);
    EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
    EXPECT_EQ(first.calls, 1);
    EXPECT_EQ(second.calls, i + 1);
  }

  ASSERT_EQ(xSignalUnsubscribe(second.handle), xErrno_Ok);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 0);
  struct sigaction restored = {};
  ASSERT_EQ(sigaction(SIGUSR1, nullptr, &restored), 0);
  EXPECT_EQ(restored.sa_handler, original_handler);
}

TEST_F(EventSignalSubscription, FirstCallbackRemovesQueuedPeer) {
  // Either source can be first in the poll batch.
  first.cancel  = &second;
  second.cancel = &first;
  ASSERT_EQ(xSignalSubscribe(SIGUSR1, Watch::receive, &first, &first.handle), xErrno_Ok);
  ASSERT_EQ(xSignalSubscribe(SIGUSR1, Watch::receive, &second, &second.handle), xErrno_Ok);
  ASSERT_EQ(raise(SIGUSR1), 0);
  EXPECT_EQ(xEventLoopRun(loop, X_RUN_NOWAIT), 1);
  EXPECT_EQ(first.calls + second.calls, 1);
}

} // namespace

#endif // !_WIN32
