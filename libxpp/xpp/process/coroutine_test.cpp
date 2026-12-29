/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/io/utils.h>
#include <xpp/process.h>
#include <xpp/promise.h>
#include <xpp/runtime.h>

namespace xpp {
namespace process {
namespace {

static_assert(io::AsyncReader<ChildReader>);
static_assert(io::AsyncWriter<ChildStdin>);

#ifndef _WIN32
TEST(ProcessCoroutineTest, TransferOwnershipAndRetryCancelledPipeOperations) {
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  auto    status = runtime.block_on([] {
    return task::scope_for(5000, [](task::Scope group) -> Promise<ExitStatus> {
      auto child = Command("/bin/cat")
                     .stdin_mode(Stdio::Piped)
                     .stdout_mode(Stdio::Piped)
                     .spawn(group)
                     .unwrap();
      auto input  = child.take_stdin().unwrap();
      auto reader = child.take_stdout().unwrap();
      char byte   = 0;
      EXPECT_FALSE(co_await timeout(0, reader.read(&byte, 1)));
      EXPECT_FALSE(co_await timeout(0, child.wait()));
      auto sink = group.spawn(
        [](ChildStdin writer) -> Promise<void> {
          auto result = co_await writer.write("Q", 1);
          EXPECT_EQ(result.unwrap(), 1u);
          // A cancelled flush leaves previously accepted bytes in the driver.
          auto first = co_await timeout(0, writer.flush());
          if (first) EXPECT_TRUE(first.unwrap());
          EXPECT_TRUE(co_await writer.flush());
          writer.close();
        },
        std::move(input));
      auto read = co_await reader.read(&byte, 1);
      EXPECT_EQ(read.unwrap(), 1u);
      EXPECT_EQ(byte, 'Q');
      co_await sink.join();
      EXPECT_EQ((co_await reader.read(&byte, 1)).unwrap(), 0u);
      auto result = co_await child.wait();
      EXPECT_TRUE(result.unwrap().success());
      co_return (co_await child.wait()).unwrap();
    });
  });
  ASSERT_TRUE(status);
  EXPECT_TRUE(status.unwrap().success());
}

TEST(ProcessCoroutineTest, WithdrawalAfterWakePreservesBytesForTheNextRead) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope_for(5000, [](task::Scope group) -> Promise<char> {
      auto child = Command("/bin/cat")
                     .stdin_mode(Stdio::Piped)
                     .stdout_mode(Stdio::Piped)
                     .spawn(group)
                     .unwrap();
      auto           reader  = child.take_stdout().unwrap();
      auto           input   = child.take_stdin().unwrap();
      char           byte    = 0;
      auto           retry   = reader.read(&byte, 1);
      auto           pending = xpp::_::_extract_node(reader.read(&byte, 1));
      PromiseContext cx;
      EXPECT_FALSE(pending->poll(cx));
      EXPECT_EQ((co_await input.write("z", 1)).unwrap(), 1u);
      input.close();
      auto captured = co_await child.wait_with_output(0);
      EXPECT_TRUE(captured.unwrap().out.empty());
      EXPECT_EQ(byte, 0);
      // Readiness reserves the turn until the original transfer is dropped.
      auto other = xpp::_::_extract_node(reader.read(&byte, 1));
      EXPECT_THROW(other->poll(cx), std::logic_error);
      pending.reset();
      EXPECT_EQ((co_await std::move(retry)).unwrap(), 1u);
      EXPECT_EQ((co_await reader.read(&byte, 1)).unwrap(), 0u);
      co_return byte;
    });
  });
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap(), 'z');
}

TEST(ProcessCoroutineTest, FlushReportsFailureAfterAcceptingBufferedInput) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope_for(5000, [](task::Scope group) -> Promise<io::Result<void>> {
      auto child = Command("/bin/sh")
                     .arg("-c")
                     .arg("exec 0<&-; printf R; exec sleep 60")
                     .stdin_mode(Stdio::Piped)
                     .stdout_mode(Stdio::Piped)
                     .spawn(group)
                     .unwrap();
      auto input  = child.take_stdin().unwrap();
      auto reader = child.take_stdout().unwrap();
      char ready  = 0;
      EXPECT_EQ((co_await reader.read(&ready, 1)).unwrap(), 1u);
      EXPECT_EQ(ready, 'R');
      EXPECT_EQ((co_await input.write("x", 1)).unwrap(), 1u);
      auto flushed = co_await input.flush();
      child.abort();
      co_return flushed;
    });
  });
  ASSERT_TRUE(result);
  ASSERT_FALSE(result.unwrap());
  EXPECT_EQ(result.unwrap().unwrap_err().kind(), io::ErrorKind::BrokenPipe);
}

TEST(ProcessCoroutineTest, LateCaptureChecksBufferedPrefixAndReapsWithoutAnotherWrite) {
  auto    runtime = Runtime::builder().build().expect("runtime setup");
  auto    result = runtime.block_on([] {
    return task::scope_for(5000, [](task::Scope group) -> Promise<io::Result<Output>> {
      auto child = Command("/bin/sh")
                     .arg("-c")
                     .arg("printf prefix; printf A >&2; read x; printf B >&2; exec sleep 60")
                     .stdin_mode(Stdio::Piped)
                     .stdout_mode(Stdio::Piped)
                     .stderr_mode(Stdio::Piped)
                     .spawn(group)
                     .unwrap();
      auto input  = child.take_stdin().unwrap();
      auto events = child.take_stderr().unwrap();
      char mark   = 0;
      EXPECT_EQ((co_await events.read(&mark, 1)).unwrap(), 1u);
      EXPECT_EQ(mark, 'A');
      EXPECT_EQ((co_await input.write("\n", 1)).unwrap(), 1u);
      // The driver transfers stdin and pumps stdout before delivering B.
      // The child's only stdout write is now in the streaming buffer.
      EXPECT_EQ((co_await events.read(&mark, 1)).unwrap(), 1u);
      EXPECT_EQ(mark, 'B');
      auto output = co_await child.wait_with_output(5);
      EXPECT_TRUE((co_await child.wait()).unwrap().signal());
      co_return output;
    });
  });
  ASSERT_TRUE(result);
  ASSERT_FALSE(result.unwrap());
  EXPECT_EQ(result.unwrap().unwrap_err().kind(), io::ErrorKind::LimitExceeded);
}
#endif

} // namespace
} // namespace process
} // namespace xpp
