/*
 * Copyright 2026 The libx Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef _WIN32
#include <errno.h>
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/base/process.h>

namespace {

class ProcessTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void tear_down() override {
    xProcessDestroy(process);
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }

  xErrno start(const char *script) {
    const char  *args[] = {"-c", script, nullptr};
    xProcessConf conf{};
    conf.program = "/bin/sh";
    conf.args    = args;
    conf.in = conf.out = conf.err = xProcessStdio_Piped;
    return xProcessSpawn(&conf, ready, exited, this, &process);
  }

  static void ready(xProcess process, xProcessPipe pipe, void *arg) {
    auto &test = *static_cast<ProcessTest *>(arg);
    EXPECT_EQ(test.process, process);
    test.notified = pipe;
    if (test.destroy_on_ready) {
      xProcessDestroy(test.process);
      test.process = nullptr;
    }
    xEventLoopStop(test.loop);
  }

  static void exited(xProcess process, const xProcessStatus *status, void *arg) {
    auto &test = *static_cast<ProcessTest *>(arg);
    EXPECT_EQ(test.process, process);
    test.status = *status;
    ++test.exits;
    if (test.destroy_on_exit) {
      xProcessDestroy(test.process);
      test.process = nullptr;
    }
    xEventLoopStop(test.loop);
  }

  void dispatch() {
    notified   = -1;
    auto timer = xTimerStart(
      [](void *arg) {
        ADD_FAILURE() << "no process notification";
        xEventLoopStop(static_cast<xEventLoop>(arg));
      },
      loop, nullptr, 5000, 0);
    ASSERT_NE(timer, nullptr);
    xEventLoopRun(loop, X_RUN_DEFAULT);
    xTimerStop(timer);
  }

  xEventLoop     loop    = nullptr;
  xProcess       process = nullptr;
  xProcessStatus status{};
  int            notified         = -1;
  int            exits            = 0;
  bool           destroy_on_ready = false;
  bool           destroy_on_exit  = false;
};

TEST_F(ProcessTest, ReadinessIsOneShotAndCanBeRearmed) {
  ASSERT_EQ(start("while read line; do printf %s \"$line\"; done"), xErrno_Ok);
  for (const char *text : {"a\n", "b\n"}) {
    size_t count = 0;
    char   byte  = 0;
    ASSERT_EQ(xProcessRead(process, xProcessPipe_Stdout, &byte, 1, &count), xErrno_Again);
    EXPECT_EQ(count, 0u);
    ASSERT_EQ(xProcessWrite(process, text, 2, &count), xErrno_Ok);
    ASSERT_EQ(count, 2u);
    dispatch();
    ASSERT_EQ(notified, xProcessPipe_Stdout);
    ASSERT_EQ(xProcessRead(process, xProcessPipe_Stdout, &byte, 1, &count), xErrno_Ok);
    EXPECT_EQ(count, 1u);
    EXPECT_EQ(byte, text[0]);
  }
  xProcessClosePipe(process, xProcessPipe_Stdin);
  dispatch();
  EXPECT_EQ(exits, 1);
  EXPECT_EQ(status.code, 0);
}

TEST_F(ProcessTest, RestoringMissingParentStreamPreservesPipesAndExitWatch) {
  const char  *args[] = {"-c", "printf discarded && printf tail >&2", nullptr};
  xProcessConf conf{};
  conf.program = "/bin/sh";
  conf.args    = args;
  conf.out     = xProcessStdio_Inherit;
  conf.err     = xProcessStdio_Piped;
  int saved    = dup(STDOUT_FILENO);
  ASSERT_GE(saved, 0);
  close(STDOUT_FILENO);
  auto rc       = xProcessSpawn(&conf, ready, exited, this, &process);
  int  restored = dup2(saved, STDOUT_FILENO);
  close(saved);
  ASSERT_EQ(restored, STDOUT_FILENO);
  ASSERT_EQ(rc, xErrno_Ok);
  dispatch();
  ASSERT_EQ(exits, 1);
  ASSERT_EQ(status.code, 0);
  char   bytes[5]{};
  size_t count;
  ASSERT_EQ(xProcessRead(process, xProcessPipe_Stderr, bytes, 4, &count), xErrno_Ok);
  EXPECT_EQ(count, 4u);
  EXPECT_STREQ(bytes, "tail");
}

TEST_F(ProcessTest, DestroyInReadinessCallbackWithdrawsExitWatchAndReaps) {
  ASSERT_EQ(start("read line; printf R; read line"), xErrno_Ok);
  int pid          = xProcessPid(process);
  destroy_on_ready = true;
  char   byte;
  size_t count;
  ASSERT_EQ(xProcessRead(process, xProcessPipe_Stdout, &byte, 1, &count), xErrno_Again);
  ASSERT_EQ(xProcessWrite(process, "\n", 1, &count), xErrno_Ok);
  dispatch();
  ASSERT_EQ(process, nullptr);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(exits, 0);
  EXPECT_EQ(waitpid(pid, nullptr, WNOHANG), -1);
  EXPECT_EQ(errno, ECHILD);
}

TEST_F(ProcessTest, DestroyInExitCallbackFiresOnce) {
  destroy_on_exit = true;
  ASSERT_EQ(start("exit 127"), xErrno_Ok);
  dispatch();
  EXPECT_EQ(process, nullptr);
  EXPECT_EQ(status.code, 127);
  EXPECT_EQ(status.signal, 0);
  EXPECT_EQ(status.error, 0);
  xEventLoopRun(loop, X_RUN_NOWAIT);
  EXPECT_EQ(exits, 1);
}

TEST_F(ProcessTest, LastBytesAreReadableAfterReaping) {
  ASSERT_EQ(start("printf abc; printf def >&2"), xErrno_Ok);
  dispatch();
  ASSERT_EQ(exits, 1);
  for (auto pipe : {xProcessPipe_Stdout, xProcessPipe_Stderr}) {
    char   bytes[4]{};
    size_t count;
    ASSERT_EQ(xProcessRead(process, pipe, bytes, 1, &count), xErrno_Ok);
    ASSERT_EQ(count, 1u);
    ASSERT_EQ(xProcessRead(process, pipe, bytes + 1, 3, &count), xErrno_Ok);
    ASSERT_EQ(count, 2u);
    EXPECT_STREQ(bytes, pipe == xProcessPipe_Stdout ? "abc" : "def");
    EXPECT_EQ(xProcessRead(process, pipe, bytes, 4, &count), xErrno_Ok);
    EXPECT_EQ(count, 0u);
  }
}

TEST_F(ProcessTest, ClosedStdinReturnsBrokenPipeAndPreservesHostSignalDisposition) {
  struct sigaction before {};
  struct sigaction after {};
  ASSERT_EQ(sigaction(SIGPIPE, nullptr, &before), 0);
  ASSERT_EQ(start("exec 0<&-; printf R; exec sleep 60"), xErrno_Ok);
  char   byte;
  size_t count;
  auto   rc = xProcessRead(process, xProcessPipe_Stdout, &byte, 1, &count);
  if (rc == xErrno_Again) {
    dispatch();
    rc = xProcessRead(process, xProcessPipe_Stdout, &byte, 1, &count);
  }
  ASSERT_EQ(rc, xErrno_Ok);
  ASSERT_EQ(count, 1u);
  ASSERT_EQ(xProcessWrite(process, "x", 1, &count), xErrno_SysError);
  EXPECT_EQ(errno, EPIPE);
  EXPECT_EQ(count, 0u);
  ASSERT_EQ(sigaction(SIGPIPE, nullptr, &after), 0);
  EXPECT_EQ(before.sa_handler, after.sa_handler);
  ASSERT_EQ(xProcessTerminate(process, 1), xErrno_Ok);
  dispatch();
  EXPECT_EQ(status.signal, SIGKILL);
}

} // namespace
#endif
