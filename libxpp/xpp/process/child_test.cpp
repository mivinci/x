/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef _WIN32
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <cstring>
#include <future>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/io/utils.h>
#include <xpp/process.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/task/budget.h>
#include <xpp/tuple.h>

namespace xpp {
namespace process {
namespace {

void expect_reaped(int pid) {
  ASSERT_GT(pid, 0);
  int  status = 0;
  auto result = waitpid(pid, &status, WNOHANG);
  int  error  = errno;
  EXPECT_EQ(result, -1);
  EXPECT_EQ(error, ECHILD);
}

Command echo_command() {
  return Command("/bin/cat").stdin_mode(Stdio::Piped).stdout_mode(Stdio::Piped);
}

TEST(ChildTest, TimedOutWaitAndWithdrawalOfOneObserverKeepTheExitStatus) {
  auto          runtime = Runtime::builder().build().expect("runtime setup");
  Option<Child> child;
  auto          statuses = runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      child      = echo_command().spawn(group).unwrap();
      auto first = child.unwrap().wait();
      return timeout(0, std::move(first)).then([&](Option<io::Result<ExitStatus>> value) {
        EXPECT_FALSE(value);
        auto &job   = child.unwrap();
        auto  input = job.take_stdin().unwrap();
        EXPECT_FALSE(job.take_stdin());
        input.close();
        return all(job.wait(), job.wait());
      });
    });
  });
  for (const auto *status : {&xpp::get<0>(statuses), &xpp::get<1>(statuses)}) {
    ASSERT_TRUE(*status);
    EXPECT_TRUE((*status)->success());
  }
  EXPECT_TRUE(child.unwrap().wait().await().unwrap().success());
  expect_reaped(child.unwrap().id());
  child.unwrap().detach();
  EXPECT_THROW(child.unwrap().wait(), std::logic_error);
}

TEST(ChildTest, HandlesDroppedImmediatelyStillBelongToTheParent) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  int     plain = -1, service = -1;
  int     value = runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      plain      = Command("/bin/sh").arg("-c").arg("exit 17").spawn(group).unwrap().id();
      auto child = Command("/bin/sleep").arg("60").spawn_service(group).unwrap();
      service    = child.id();
      child.detach();
      return 37;
    });
  });
  EXPECT_EQ(value, 37);
  expect_reaped(plain);
  expect_reaped(service);
}

TEST(ChildTest, StatusDrainsExplicitPipesWithoutTruncatingTheCommand) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope_for(5000, [](task::Scope group) {
      return Command("/bin/sh")
        .arg("-c")
        .arg("dd if=/dev/zero bs=16384 count=32 2>/dev/null && "
                   "dd if=/dev/zero bs=16384 count=32 >&2 2>/dev/null && exit 42")
        .stdout_mode(Stdio::Piped)
        .stderr_mode(Stdio::Piped)
        .status(group);
    });
  });
  ASSERT_TRUE(result);
  ASSERT_TRUE(result.unwrap());
  EXPECT_EQ(result.unwrap()->code().unwrap(), 42);
}

TEST(ChildTest, WithdrawingABlockedWriteLeavesOnlyAcceptedBytes) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope([](task::Scope group) {
      auto child = echo_command().spawn(group).unwrap();
      auto input = child.take_stdin().unwrap();
      // The pinned driver cannot drain the first write during this poll.
      PromiseContext cx;
      auto           accepted = xpp::_::_extract_node(input.write("a", 1));
      auto           blocked  = xpp::_::_extract_node(input.write("b", 1));
      auto           retry    = xpp::_::_extract_node(input.write("c", 1));
      EXPECT_EQ(accepted->poll(cx).unwrap().unwrap(), 1u);
      EXPECT_FALSE(blocked->poll(cx));
      EXPECT_THROW(retry->poll(cx), std::logic_error);
      blocked.reset();
      EXPECT_FALSE(retry->poll(cx));
      retry.reset();
      input.close();
      return child.wait_with_output();
    });
  });
  ASSERT_TRUE(result);
  EXPECT_TRUE(result->status.success());
  EXPECT_EQ(result->out, Bytes::from("a"));
}

TEST(ChildTest, AbortBeforeDriverPollStillReapsAndPreservesTheParentValue) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    child = runtime.block_on([] {
    return task::scope([](task::Scope group) {
      auto child = Command("/bin/sleep").arg("60").spawn(group).unwrap();
      child.abort();
      return child;
    });
  });
  expect_reaped(child.id());
  auto status = child.wait().await().unwrap();
  EXPECT_FALSE(status.code());
  EXPECT_EQ(status.signal().unwrap(), SIGKILL);
}

TEST(ChildTest, ServiceStopsWhenOrdinaryWorkIsDoneAndKeepsItsExitCode) {
  auto                runtime = Runtime::builder().build().expect("runtime setup");
  char                ready = 0;
  Option<Child>       service;
  Option<ChildReader> reader;
  auto                result = runtime.block_on([&] {
    return task::scope(
      [&](task::Scope group) {
        service = Command("/bin/sh")
                    .arg("-c")
                    .arg("trap 'exit 23' TERM; printf R; read x")
                    .stdin_mode(Stdio::Piped)
                    .stdout_mode(Stdio::Piped)
                    .spawn_service(group)
                    .unwrap();
        reader = service.unwrap().take_stdout();
        group
          .spawn([&] {
            return reader.unwrap().read(&ready, 1).then(
              [](io::Result<size_t> n) { EXPECT_EQ(n.unwrap(), 1u); });
          })
          .detach();
        return 42;
      },
      2000);
  });
  EXPECT_EQ(result, 42);
  EXPECT_EQ(ready, 'R');
  expect_reaped(service.unwrap().id());
  EXPECT_EQ(service.unwrap().wait().await().unwrap().code().unwrap(), 23);
}

TEST(ChildTest, UncooperativeServiceIsKilledAfterGrace) {
  auto                runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  char                ready = 0;
  Option<Child>       service;
  Option<ChildReader> reader;
  runtime.block_on([&] {
    return task::scope(
      [&](task::Scope group) {
        service = Command("/bin/sh")
                    .arg("-c")
                    .arg("trap '' TERM; printf R; read x")
                    .stdin_mode(Stdio::Piped)
                    .stdout_mode(Stdio::Piped)
                    .spawn_service(group)
                    .unwrap();
        reader = service.unwrap().take_stdout();
        return reader.unwrap().read(&ready, 1).discard();
      },
      20);
  });
  EXPECT_EQ(ready, 'R');
  expect_reaped(service.unwrap().id());
  EXPECT_EQ(service.unwrap().wait().await().unwrap().signal().unwrap(), SIGKILL);
}

TEST(ChildTest, CancelAndAbortAreIndependentOfTheWait) {
  auto runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  for (bool force : {false, true}) {
    auto status = runtime.block_on([&] {
      return task::scope([&](task::Scope group) {
        auto child = Command("/bin/sleep").arg("60").spawn(group).unwrap();
        auto wait  = child.wait();
        if (force)
          child.abort();
        else
          child.cancel();
        child.detach();
        return wait;
      });
    });
    ASSERT_TRUE(status);
    ASSERT_TRUE(status->signal());
    EXPECT_EQ(status->signal().unwrap(), force ? SIGKILL : SIGTERM);
  }
}

TEST(ChildTest, ScopeDeadlineReapsBeforeReturningNone) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  int     pid    = -1;
  auto    result = runtime.block_on([&] {
    return task::scope_for(
      50,
      [&](task::Scope group) {
        auto child = Command("/bin/sleep").arg("60").spawn(group).unwrap();
        pid        = child.id();
        return child.wait();
      },
      100);
  });
  EXPECT_FALSE(result);
  expect_reaped(pid);
}

TEST(ChildTest, SiblingFailureStopsChildBeforeRethrowing) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  int     pid = -1;
  EXPECT_THROW(runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      pid = Command("/bin/sleep").arg("60").spawn(group).unwrap().id();
      group.spawn([] { throw std::range_error("work failed"); }).detach();
    });
  }),
               std::range_error);
  expect_reaped(pid);
}

TEST(ChildTest, ShutdownKeepsReactorRunningThroughTheLastReap) {
  for (unsigned grace : {0, 100}) {
    auto              runtime = Runtime::builder().workers(2).build().expect("runtime setup");
    std::promise<int> started;
    auto              root = runtime.spawn([&] {
      return task::scope([&](task::Scope group) {
        auto child = Command("/bin/sleep").arg("60").spawn(group).unwrap();
        started.set_value(child.id());
        return child.wait();
      });
    });
    int               pid  = started.get_future().get();
    runtime.shutdown(grace);
    expect_reaped(pid);
    EXPECT_TRUE(root.is_finished());
  }
}

TEST(ChildTest, DestructionOfManuallyDrivenLoopAlsoReapsLiveChildren) {
  int           pid = -1;
  Option<Child> child;
  {
    EventLoop loop;
    WaitScope wait(loop);
    spawn_local([&] {
      return task::scope([&](task::Scope group) {
        child = Command("/bin/sleep").arg("60").spawn(group).unwrap();
        pid   = child.unwrap().id();
        return child.unwrap().wait();
      });
    }).detach();
    loop.run(RunMode::NoWait);
    ASSERT_GT(pid, 0);
  }
  expect_reaped(pid);
  EXPECT_FALSE(child.unwrap().wait().await());
}

TEST(ChildTest, PipeRetryCrossesWorkersAndPreservesAllBytesUnderBackpressure) {
  auto                runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto                workers = runtime.executors();
  Option<ChildStdin>  writer;
  Option<ChildReader> reader;
  Vec<uint8_t>        input, output;
  input.resize(512 * 1024, 0);
  output.resize(input.len(), 0);
  for (size_t i = 0; i < input.len(); ++i)
    input[i] = static_cast<uint8_t>(i);
  auto result = workers[0]
                  .spawn([&] {
                    return task::scope([&](task::Scope group) {
                      auto child = echo_command().spawn(group).unwrap();
                      writer     = child.take_stdin();
                      reader     = child.take_stdout();
                      EXPECT_FALSE(child.take_stdout());
                      EXPECT_FALSE(child.take_stderr());
                      auto io_job = workers[1].spawn([&] {
                        EXPECT_TRUE(workers[1].is_current());
                        return timeout(0, reader.unwrap().read(output.data(), 1))
                          .then([&](Option<io::Result<size_t>> first) {
                            EXPECT_FALSE(first);
                            auto send = io::write_all(writer.unwrap(), input.data(), input.len())
                                          .then([&](io::Result<void> status) {
                                            EXPECT_TRUE(status);
                                            writer.unwrap().close();
                                          });
                            auto receive =
                              io::read_exact(reader.unwrap(), output.data(), output.len())
                                .then([&](io::Result<void> status) {
                                  EXPECT_TRUE(status);
                                  return reader.unwrap().read(output.data(), 1);
                                });
                            return all(std::move(send), std::move(receive));
                          });
                      });
                      return all(child.wait(), io_job.join());
                    });
                  })
                  .join()
                  .await();
  ASSERT_TRUE(xpp::get<0>(result));
  EXPECT_TRUE(xpp::get<0>(result)->success());
  EXPECT_EQ(xpp::get<1>(xpp::get<1>(result)).unwrap(), 0u);
  EXPECT_EQ(std::memcmp(input.data(), output.data(), input.len()), 0);
}

TEST(ChildTest, WaitWithOutputClosesInputAndIncludesAnAlreadyBufferedPrefix) {
  auto          runtime = Runtime::builder().build().expect("runtime setup");
  Option<Child> child;
  auto          output = runtime.block_on([&] {
    return task::scope([&](task::Scope group) {
      child = Command("/bin/sh")
                .arg("-c")
                .arg("printf before; read x; printf after >&2")
                .stdin_mode(Stdio::Piped)
                .stdout_mode(Stdio::Piped)
                .stderr_mode(Stdio::Piped)
                .spawn(group)
                .unwrap();
      return task::yield_now().then([&] {
        auto output = child.unwrap().wait_with_output();
        EXPECT_FALSE(child.unwrap().take_stdin());
        EXPECT_FALSE(child.unwrap().take_stdout());
        EXPECT_THROW(child.unwrap().wait_with_output(), std::logic_error);
        return output;
      });
    });
  });
  ASSERT_TRUE(output);
  EXPECT_TRUE(output->status.success());
  EXPECT_EQ(output->out, Bytes::from("before"));
  EXPECT_EQ(output->err, Bytes::from("after"));
}

} // namespace
} // namespace process
} // namespace xpp
#endif
