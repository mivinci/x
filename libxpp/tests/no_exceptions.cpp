/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdlib>
#include <cstring>
#include <utility>

#include <xpp/compiler.h>
#include <xpp/fiber.h>
#include <xpp/panic.h>
#include <xpp/process/command.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/runtime.h>
#include <xpp/stream/core.h>
#include <xpp/string.h>
#include <xpp/sync/once.h>
#include <xpp/sys/internal.h>
#include <xpp/task.h>
#include <xpp/test/runtime.h>
#include <xpp/vec.h>

#include <x/base/log.h>

#if XPP_HAS_EXCEPTIONS
#error "Build this consumer with exceptions disabled"
#endif

namespace {

template <class T> void expect_error(xpp::Promise<T> promise, xpp::AsyncError expected) {
  xpp::Result<T, xpp::AsyncError> result = std::move(promise).into_result().await();
  XPP_ASSERT(result.is_err(), "expected an async error");
  XPP_ASSERT(result.unwrap_err() == expected, "expected async error %d, got %d",
             static_cast<int>(expected), static_cast<int>(result.unwrap_err()));
}

void check_rejection() {
  xpp::Promise<int> rejected;
  {
    auto pair = xpp::async<int>();
    pair.second.reject(xpp::AsyncError::Cancelled);
    rejected = std::move(pair.first);
  }

  // Attach the continuation after the resolver has gone away.
  bool called = false;
  auto chain  = rejected.then([&called](int value) {
    called = true;
    return value;
  });
  expect_error(std::move(chain), xpp::AsyncError::Cancelled);
  XPP_ASSERT(!called, "then ran on a rejected promise");

  int  value = 9;
  auto ref   = xpp::async<int &>();
  ref.second.resolve(value);
  auto checked = std::move(ref.first).into_result().await();
  XPP_ASSERT(checked.is_ok() && checked.unwrap() == &value, "borrowed value lost its identity");
  auto domain = xpp::resolve(xpp::Result<int, int>(xpp::err, 7)).into_result().await();
  XPP_ASSERT(domain.is_ok() && domain.unwrap().unwrap_err() == 7, "domain error was flattened");
}

void check_combinators() {
  int  left   = 1;
  int  right  = 2;
  auto values = xpp::all(xpp::resolve<int &>(left)).await();
  values      = xpp::all(xpp::resolve<int &>(right)).await();
  XPP_ASSERT(left == 2 && &xpp::get<0>(values) == &left, "all() rebound a borrowed value");

  auto first = xpp::async<int>();
  auto other = xpp::async<int>();
  first.second.reject(xpp::AsyncError::OutOfMemory);
  auto race  = xpp::race(std::move(other.first), std::move(first.first), xpp::resolve(42));
  auto after = std::move(race).into_result().then([&](xpp::Result<int, xpp::AsyncError> result) {
    XPP_ASSERT(!other.second.is_pending(), "race retained a pending sibling");
    return result.unwrap_err();
  });
  XPP_ASSERT(after.await() == xpp::AsyncError::OutOfMemory, "race ignored a rejection");

  auto promise   = xpp::async<void>();
  auto operation = std::move(promise.first).into_operation();
  promise.second.reject(xpp::AsyncError::SubmissionFailed);
  expect_error(xpp::timeout(0, operation.wait()), xpp::AsyncError::SubmissionFailed);

  xpp::sync::Once<int> once;
  auto                 attempt = once.get_or_init([] {
    auto job = xpp::async<int>();
    job.second.reject(xpp::AsyncError::Cancelled);
    return std::move(job.first);
  });
  expect_error(std::move(attempt), xpp::AsyncError::Cancelled);
  auto retry = once.get_or_init([] { return xpp::resolve(19); });
  XPP_ASSERT(*retry.await() == 19, "failed initializer blocked the next one");

  // Comparing a single-pass iterator to its end can fetch the next item.
  struct Input {
    int   index;
    bool &failed;
    bool  operator!=(const Input &end) const {
      XPP_ASSERT(!failed, "input inspected after a child failed");
      return index != end.index;
    }
    int operator*() const {
      return index;
    }
    Input &operator++() {
      ++index;
      return *this;
    }
  };
  bool failed = false;
  auto batch  = xpp::for_each_concurrent(Input{0, failed}, Input{1, failed}, 2, [&failed](int) {
    return xpp::lazy([&failed] {
      auto step = xpp::async<void>();
      step.second.reject(xpp::AsyncError::SubmissionFailed);
      failed = true;
      return std::move(step.first);
    });
  });
  expect_error(std::move(batch), xpp::AsyncError::SubmissionFailed);
}

void check_stream() {
  struct Source final : xpp::_::StreamSource<int> {
    xpp::_::StreamStep<int> poll_next(const xpp::PromiseContext &cx,
                                      xpp::_::StreamBudget &) override {
      return cx.cancel();
    }
    void detach() noexcept override {}
  };
  auto stream = xpp::_::make_stream<int, Source>();
  expect_error(stream.next(), xpp::AsyncError::Cancelled);
  XPP_ASSERT(stream.next().await().is_none(), "a failed source was polled twice");
}

void check_scope_failures() {
  xpp::task::scope([](xpp::task::Scope group) {
    group.cancel();
    auto child = xpp::process::Command("xpp-missing-program").spawn(group);
    XPP_ASSERT(!child && child.unwrap_err().raw_xerrno() == xErrno_Cancelled,
               "a closed scope must decline the process before launch");
  }).await();

  int reports = 0;
  xLogSetCallback(
    [](const char *message, const char *, void *data) {
      if (std::strstr(message, "xpp submission failed")) ++*static_cast<int *>(data);
    },
    &reports);
  auto fail = [] {
    auto pair = xpp::async<void>();
    pair.second.reject(xpp::AsyncError::SubmissionFailed);
    return std::move(pair.first);
  };
  auto joined =
    xpp::task::scope([fail](xpp::task::Scope group) { return group.spawn(fail).join(); }, 60000);
  expect_error(std::move(joined), xpp::AsyncError::SubmissionFailed);
  XPP_ASSERT(reports == 0, "a joined child failure was reported twice");

  // Equal errors from independent siblings must still be reported separately.
  auto job = xpp::task::scope(
    [fail](xpp::task::Scope group) {
      group.spawn([fail] { return xpp::task::cancelled().then(fail); });
      group.spawn(fail);
    },
    60000);
  expect_error(std::move(job), xpp::AsyncError::SubmissionFailed);
  xLogSetCallback(nullptr, nullptr);
  XPP_ASSERT(reports == 1, "expected exactly one unobserved sibling failure");
}

void check_tasks(xpp::test::Runtime &runtime) {
  auto pair = xpp::async<int>();
  auto job  = runtime.spawn([&] { return std::move(pair.first); });
  runtime.run_until_idle();
  XPP_ASSERT(!job.is_finished(), "expected the task to be suspended");
  pair.second.reject(xpp::AsyncError::SubmissionFailed);
  expect_error(job.join(), xpp::AsyncError::SubmissionFailed);

  xpp::task::JoinSet<int> set;
  set.spawn_local([] {
    auto failed = xpp::async<int>();
    failed.second.reject(xpp::AsyncError::WorkPoolFull);
    return std::move(failed.first);
  });
  expect_error(set.join_next(), xpp::AsyncError::WorkPoolFull);
  XPP_ASSERT(set.empty(), "failed join left a stale entry");
  set.spawn_local([] { return 42; });
  XPP_ASSERT(set.join_next().await().unwrap() == 42, "join set did not recover");

#if XPP_FIBER
  auto pending   = xpp::async<void>();
  bool cancelled = false;
  auto parent    = runtime.spawn([&] {
    return xpp::fiber([&] {
      auto result = std::move(pending.first).into_result().await();
      cancelled   = result.is_err() && result.unwrap_err() == xpp::AsyncError::Cancelled;
    });
  });
  runtime.run_until_idle();
  XPP_ASSERT(!pending.first && pending.second.is_pending(), "fiber did not park");
  parent.abort();
  expect_error(parent.join(), xpp::AsyncError::Cancelled);
  XPP_ASSERT(cancelled && !pending.second.is_pending(), "fiber did not release its waiter");
#endif
}

void check_workers() {
  auto builder = xpp::Runtime::builder();
  auto invalid = builder.workers(0).build();
  XPP_ASSERT(!invalid && invalid.unwrap_err() == xpp::RuntimeError::InvalidArgument,
             "invalid worker count must be recoverable");
  auto runtime = builder.workers(2).build();
  XPP_ASSERT(runtime, "runtime setup");
  auto job = runtime->spawn([] {
    return xpp::task::yield_now().then([] {
      auto result = xpp::async<int>();
      result.second.reject(xpp::AsyncError::Cancelled);
      return std::move(result.first);
    });
  });
  expect_error(job.join(), xpp::AsyncError::Cancelled);
  runtime->shutdown();
  expect_error(runtime->spawn([] {}).join(), xpp::AsyncError::ExecutorClosed);
}

void check_deadline(xpp::test::Runtime &runtime) {
  auto pending = xpp::async<int>();
  auto job     = runtime.spawn([&pending] {
    return xpp::task::scope_for(2, [&pending](xpp::task::Scope group) {
      group.spawn([&pending] { return std::move(pending.first); });
      return 7;
    });
  });
  runtime.run_until_idle();
  XPP_ASSERT(!pending.first && pending.second.is_pending(), "child did not suspend");
  runtime.advance(1);
  XPP_ASSERT(!job.is_finished() && pending.second.is_pending(), "scope expired early");
  runtime.advance(1);
  XPP_ASSERT(job.is_finished() && !pending.second.is_pending(), "child outlived the deadline");
  XPP_ASSERT(job.join().await().is_none(), "expired scope returned a value");
}

void check_work_pool() {
  xpp::sys::_::Mutex   mutex;
  xpp::sys::_::Condvar changed;
  bool                 started = false;
  bool                 release = false;
  xpp::WorkPool        pool(1, 1);
  auto                 running = pool.submit([&] {
    xpp::sys::_::Lock lock(mutex);
    started = true;
    changed.notify_one();
    changed.wait(lock, [&] { return release; });
  });
  xpp::sys::_::Lock    lock(mutex);
  changed.wait(lock, [&] { return started; });

  // Hold the only worker through stop so the queued job cannot start.
  auto queued = pool.submit([] {});
  auto full   = pool.submit([] { return 1; });
  pool.request_stop();
  auto closed = pool.submit([] { return 2; });
  release     = true;
  changed.notify_one();
  lock.unlock();

  expect_error(std::move(full), xpp::AsyncError::WorkPoolFull);
  expect_error(std::move(closed), xpp::AsyncError::ExecutorClosed);
  expect_error(std::move(queued), xpp::AsyncError::Cancelled);
  xpp::Result<void, xpp::AsyncError> done = std::move(running).into_result().await();
  XPP_ASSERT(done.is_ok(), "stop cancelled the running job");
}

#if XPP_HAS_COROUTINES
xpp::Promise<void> reject_in_coroutine(bool &continued) {
  auto pair = xpp::async<void>();
  pair.second.reject(xpp::AsyncError::ExecutorClosed);
  co_await std::move(pair.first);
  continued = true;
}

xpp::Promise<int> check_coroutine() {
  auto executor = xpp::Executor::current();
  auto job      = executor.spawn([] {});
  job.abort();
  auto result = co_await job.join().into_result();
  XPP_ASSERT(result.is_err() && result.unwrap_err() == xpp::AsyncError::Cancelled,
             "co_await lost the cancellation");
  int value = co_await executor.spawn([] { return 41; }).join();
  co_return value + 1;
}
#endif

} // namespace

int main(int argc, char **argv) {
  if (argc == 2 && std::strcmp(argv[1], "--fatal") == 0) {
    xpp::set_throw_handler([](const char *message, const char *file, int line) {
      bool ok = message && std::strstr(message, "empty promise") && file && *file && line > 0;
      std::_Exit(ok ? 0 : 1);
    });
    xpp::Promise<int>().await();
    return 2;
  }
  xpp::Vec<xpp::String> values;
  auto                  text = xpp::String::from_utf8("xpp");
  XPP_ASSERT(text.is_ok(), "valid UTF-8 rejected");
  values.push(std::move(text).unwrap());
  auto item = values.pop();
  XPP_ASSERT(item.is_some() && item.unwrap() == "xpp", "string did not survive push and pop");

  check_workers();
  xpp::test::Runtime runtime;
  auto               joined  = runtime.spawn([] { return xpp::resolve(21); }).join();
  auto               doubled = joined.then([](int n) { return n * 2; });
  XPP_ASSERT(doubled.await() == 42, "unexpected task result");
  check_rejection();
  check_combinators();
  check_stream();
  check_scope_failures();
  check_tasks(runtime);
  check_deadline(runtime);

  xpp::Result<int, xpp::AsyncError> result = xpp::work([] { return 42; }).into_result().await();
  XPP_ASSERT(result.is_ok() && result.unwrap() == 42, "unexpected work result");
  check_work_pool();
#if XPP_HAS_COROUTINES
  bool continued = false;
  expect_error(reject_in_coroutine(continued), xpp::AsyncError::ExecutorClosed);
  XPP_ASSERT(!continued, "coroutine resumed after a failed await");
  XPP_ASSERT(check_coroutine().await() == 42, "unexpected coroutine result");
#endif
  return 0;
}
