/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/signal.h>

#ifndef _WIN32
#include <signal.h>

#include <chrono>
#include <future>
#include <initializer_list>
#include <thread>
#include <type_traits>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/io/error.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/tuple.h>
#include <xpp/void.h>

#include <x/base/error.h>

namespace xpp {
namespace {

static_assert(!std::is_copy_constructible<signal::Signal>::value, "one subscription owner");
static_assert(!std::is_copy_assignable<signal::Signal>::value, "one subscription owner");

constexpr unsigned kTimeoutMs = 3000;
constexpr int      kSignals[] = {SIGUSR1, SIGINT, SIGTERM};

class SignalTest : public ::testing::Test {
  void SetUp() override {
    struct sigaction ignore = {};
    ignore.sa_handler       = SIG_IGN;
    ASSERT_EQ(sigemptyset(&ignore.sa_mask), 0);
    for (int signo : kSignals) {
      ASSERT_EQ(sigaction(signo, &ignore, &m_previous[m_saved]), 0);
      ++m_saved;
    }
  }

  void TearDown() override {
    while (m_saved) {
      --m_saved;
      EXPECT_EQ(sigaction(kSignals[m_saved], &m_previous[m_saved], nullptr), 0);
    }
  }

  struct sigaction m_previous[sizeof(kSignals) / sizeof(kSignals[0])];
  int              m_saved = 0;
};

bool send_signal(int signo) {
  struct sigaction action;
  return sigaction(signo, nullptr, &action) == 0 && action.sa_handler != SIG_DFL &&
         action.sa_handler != SIG_IGN && raise(signo) == 0;
}

void expect_released(int signo) {
  struct sigaction action;
  ASSERT_EQ(sigaction(signo, nullptr, &action), 0);
  EXPECT_EQ(action.sa_handler, SIG_IGN) << signo;
}

// A zero deadline polls once. The operation keeps that receive registered
// after the temporary wait is dropped.
bool is_pending(Operation<int> &receive) {
  return timeout(0, receive.wait().into_result()).await().is_none();
}

template <class T> Option<Result<T, AsyncError>> wait_for(Promise<T> operation) {
  return timeout(kTimeoutMs, std::move(operation).into_result()).await();
}

void expect_signal(Promise<int> receive, int expected) {
  XPP_IF_SOME(result, wait_for(std::move(receive))) {
    XPP_IF_OK(signo, *result) {
      EXPECT_EQ(*signo, expected);
      return;
    }
    FAIL() << "receive failed with AsyncError " << static_cast<int>(result->unwrap_err());
  }
  FAIL() << "timed out waiting for signal " << expected;
}

void expect_cancelled(Promise<int> receive) {
  XPP_IF_SOME(result, wait_for(std::move(receive))) {
    ASSERT_TRUE(result->is_err());
    EXPECT_EQ(result->unwrap_err(), AsyncError::Cancelled);
    return;
  }
  FAIL() << "timed out waiting for cancellation";
}

bool completes(Promise<void> wait) {
  XPP_IF_SOME(result, wait_for(std::move(wait))) {
    return result->is_ok();
  }
  return false;
}

TEST_F(SignalTest, RejectsMissingLoopAndInvalidSignals) {
  auto unbound = signal::listen(SIGUSR1);
  ASSERT_TRUE(unbound.is_err());
  EXPECT_EQ(unbound.unwrap_err().raw_xerrno(), xErrno_InvalidContext);

  EventLoop loop;
  WaitScope scope(loop);
  for (int signo : {-1, 0, SIGKILL, SIGSTOP}) {
    auto result = signal::listen(signo);
    ASSERT_TRUE(result.is_err()) << signo;
    EXPECT_EQ(result.unwrap_err().raw_xerrno(), xErrno_InvalidArg) << signo;
  }
}

TEST_F(SignalTest, RetainsOneDeliveryUntilConsumed) {
  EventLoop  loop;
  WaitScope  scope(loop);
  const auto listener = signal::listen(SIGUSR1);
  ASSERT_TRUE(listener) << listener.unwrap_err().message();
  auto token = listener->token();
  auto copy  = token;
  EXPECT_FALSE(copy.is_cancelled());

  // Wait for each dispatch on a second subscription so the OS cannot
  // merge both signals before the first listener sees them.
  auto observer = signal::listen(SIGUSR1);
  ASSERT_TRUE(observer) << observer.unwrap_err().message();
  for (int i = 0; i < 2; ++i) {
    ASSERT_TRUE(send_signal(SIGUSR1));
    ASSERT_TRUE(completes(copy.cancelled()));
    ASSERT_NO_FATAL_FAILURE(expect_signal(observer->recv(), SIGUSR1));
    EXPECT_TRUE(token.is_cancelled());
    EXPECT_TRUE(listener->token().is_cancelled());
  }
  ASSERT_NO_FATAL_FAILURE(expect_signal(listener->recv(), SIGUSR1));
  auto next = listener->recv().into_operation();
  ASSERT_TRUE(is_pending(next));
  ASSERT_TRUE(send_signal(SIGUSR1));
  expect_signal(next.wait(), SIGUSR1);
}

TEST_F(SignalTest, DroppingOneListenerCancelsOnlyItsPendingReceive) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      kept = signal::listen(SIGUSR1);
  ASSERT_TRUE(kept) << kept.unwrap_err().message();
  Promise<int> pending;
  XPP_IF_OK(dropped, signal::listen(SIGUSR1)) {
    auto receive = dropped->recv().into_operation();
    ASSERT_TRUE(is_pending(receive));
    pending = receive.wait();
  }
  else {
    FAIL() << "second subscription failed";
  }
  expect_cancelled(std::move(pending));
  ASSERT_TRUE(send_signal(SIGUSR1));
  expect_signal(kept->recv(), SIGUSR1);
}

TEST_F(SignalTest, TwoLoopsReceiveOneSignalAndSurvivePeerDrop) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      worker = Runtime::builder().workers(1).build();
  ASSERT_TRUE(worker);

  // The join publishes the worker's live subscription before the first raise.
  auto opened = worker->spawn([] { return signal::listen(SIGUSR1); });
  XPP_IF_SOME(result, wait_for(opened.join())) {
    ASSERT_TRUE(result->is_ok());
    auto &kept = result->unwrap();
    ASSERT_TRUE(kept) << kept.unwrap_err().message();
    {
      auto local = signal::listen(SIGUSR1);
      ASSERT_TRUE(local) << local.unwrap_err().message();
      ASSERT_TRUE(send_signal(SIGUSR1));
      ASSERT_NO_FATAL_FAILURE(expect_signal(local->recv(), SIGUSR1));
      ASSERT_NO_FATAL_FAILURE(expect_signal(kept->recv(), SIGUSR1));
    }

    auto next = kept->recv().into_operation();
    ASSERT_TRUE(is_pending(next));
    ASSERT_TRUE(send_signal(SIGUSR1));
    expect_signal(next.wait(), SIGUSR1);
  }
  else {
    FAIL() << "worker subscription timed out";
  }
}

TEST_F(SignalTest, WorkerSharesDeliveryAndClosesPendingReceive) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = signal::listen(SIGUSR1);
  ASSERT_TRUE(listener) << listener.unwrap_err().message();
  auto local = listener->recv().into_operation();
  ASSERT_TRUE(is_pending(local));

  sync::CancellationToken ready;
  auto                    worker = Runtime::builder().workers(1).build();
  ASSERT_TRUE(worker);
  auto remote = worker->spawn([&listener, ready] {
    // all() polls in order. Publish readiness after the worker's first receive poll.
    return all(listener->recv(), lazy([ready] { ready.cancel(); }))
      .then([](Tuple<int, Void> values) { return xpp::get<0>(values); });
  });
  ASSERT_TRUE(completes(ready.cancelled()));
  ASSERT_TRUE(send_signal(SIGUSR1));
  ASSERT_NO_FATAL_FAILURE(expect_signal(local.wait(), SIGUSR1));
  ASSERT_NO_FATAL_FAILURE(expect_signal(remote.join(), SIGUSR1));

  auto next = listener->recv().into_operation();
  ASSERT_TRUE(is_pending(next));
  auto closing = worker->spawn([&listener] { listener->close(); });
  expect_cancelled(next.wait());
  ASSERT_TRUE(completes(closing.join()));
  expect_released(SIGUSR1);
}

TEST_F(SignalTest, RemoteCloseSurvivesLastReceiverReleaseDuringDeregistration) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      peer = signal::listen(SIGUSR1);
  ASSERT_TRUE(peer);
  auto first = signal::listen(SIGUSR1);
  ASSERT_TRUE(first);

  struct Drop {
    Option<signal::Signal> watch;
    _::OwnPromiseNode<int> receive;
    std::promise<void>     dropped;
    std::promise<void>     resume;

    static void release(void *arg) {
      auto &self = *static_cast<Drop *>(arg);
      self.receive.reset();
      self.watch = none;
      self.dropped.set_value();
      EXPECT_EQ(self.resume.get_future().wait_for(std::chrono::milliseconds(2 * kTimeoutMs)),
                std::future_status::ready);
    }
  } drop;
  drop.receive = _::_extract_node(first->recv());
  drop.watch   = std::move(*first);
  {
    auto waker = PromiseWaker::create();
    waker.attach_wake_arg(&drop, [](void *) {}, Drop::release);
    PromiseContext cx(waker);
    ASSERT_FALSE(drop.receive->poll(cx));
  }
  // The last waker release can drop the receiver and its Signal on the
  // closing thread. Let the owner retire both native and queued references
  // before the closing thread can resume its walk of the wait queue.
  auto        dropped = drop.dropped.get_future();
  std::thread closer([&] { drop.watch.unwrap().close(); });
  EXPECT_EQ(dropped.wait_for(std::chrono::milliseconds(kTimeoutMs)), std::future_status::ready);
  EXPECT_TRUE(send_signal(SIGUSR1));
  loop.run(RunMode::NoWait);
  drop.resume.set_value();
  closer.join();
  EXPECT_FALSE(drop.watch);
  expect_signal(peer->recv(), SIGUSR1);
  peer->close();
  expect_released(SIGUSR1);
}

TEST_F(SignalTest, OwnerTeardownCancelsReceiveWhileSignalSurvives) {
  EventLoop              loop;
  WaitScope              scope(loop);
  Option<signal::Signal> survivor;
  Promise<int>           pending;
  {
    EventLoop owner;
    WaitScope binding(owner);
    XPP_IF_OK(listener, signal::listen(SIGUSR1)) {
      auto receive = listener->recv().into_operation();
      ASSERT_TRUE(is_pending(receive));
      pending  = receive.wait();
      survivor = std::move(*listener);
    }
    else {
      FAIL() << "subscription failed";
    }
  }
  expect_cancelled(std::move(pending));
  expect_released(SIGUSR1);
}

TEST_F(SignalTest, ShutdownListenerReceivesBothSignalsInOrder) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      listener = signal::listen_shutdown();
  ASSERT_TRUE(listener) << listener.unwrap_err().message();
  for (int signo : {SIGINT, SIGTERM}) {
    auto receive = listener->recv().into_operation();
    ASSERT_TRUE(is_pending(receive));
    ASSERT_TRUE(send_signal(signo));
    expect_signal(receive.wait(), signo);
  }
}

TEST_F(SignalTest, ShutdownOwnsBothRegistrationsUntilDeliveryOrDrop) {
  EventLoop loop;
  WaitScope scope(loop);
  ASSERT_FALSE(timeout(0, signal::shutdown().into_result()).await());
  expect_released(SIGINT);
  expect_released(SIGTERM);
  for (int signo : {SIGINT, SIGTERM}) {
    // Both handlers must already be active before the promise's first poll.
    auto shutdown = signal::shutdown();
    ASSERT_TRUE(send_signal(signo));
    ASSERT_TRUE(completes(std::move(shutdown)));
    expect_released(SIGINT);
    expect_released(SIGTERM);
  }
}

} // namespace
} // namespace xpp
#endif // !_WIN32
