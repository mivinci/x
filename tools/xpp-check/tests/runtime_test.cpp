#include "owned_tasks.h"

#include <chrono>
#include <thread>
#include <utility>

#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/test.h>
#include <xpp/test/runtime.h>

namespace {

constexpr unsigned kTimeoutMs = 5000;

class CheckedSubmission : public xpp::test::Fixture {
protected:
  xpp::test::Runtime owner{xpp::test::Clock::Real};
  xpp::Runtime     runtime = xpp::Runtime::builder().workers(1).build().expect("runtime setup");
  checked::Counter count = checked::Counter::make(0);

  // Keep the owner loop idle until the worker has suspended in recv().
  bool suspended() const {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTimeoutMs);
    while (!count->load()) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }
};

TEST_F(CheckedSubmission, TcpOwnershipReturnsThroughContinuation) {
  auto listener = xpp::net::TcpListener::bind("127.0.0.1:0").await();
  ASSERT_TRUE(listener);
  auto accepted = listener->accept();
  auto client   = xpp::net::TcpStream::connect(listener->local_addr().unwrap()).await();
  ASSERT_TRUE(client);
  auto peer = std::move(accepted).await();
  ASSERT_TRUE(peer);
  auto task   = runtime.spawn(checked::relay, std::move(client).unwrap(), count, 2);
  auto stream = xpp::timeout(kTimeoutMs, task.join()).await();
  ASSERT_TRUE(stream);
  EXPECT_TRUE(stream.unwrap().is_open());
  EXPECT_EQ(count->load(), 2);
  ASSERT_EQ(stream.unwrap().try_write("x", 1), 1);
  char byte     = 0;
  auto received = xpp::timeout(kTimeoutMs, peer->first.read(&byte, 1)).await();
  ASSERT_TRUE(received);
  ASSERT_TRUE(received.unwrap());
  EXPECT_EQ(byte, 'x');
}

TEST_F(CheckedSubmission, CapturesOutliveSuspendedFactoryAndContinuation) {
  auto task = runtime.spawn([total = count]() -> xpp::Promise<int> {
    co_await xpp::task::yield_now();
    co_return co_await xpp::resolve(3).then([total](int n) -> xpp::Promise<int> {
      co_await xpp::task::yield_now();
      co_return total->fetch_add(n);
    });
  });
  EXPECT_EQ(xpp::timeout(kTimeoutMs, task.join()).await().unwrap_or(-1), 0);
  EXPECT_EQ(count->load(), 3);
  EXPECT_EQ(count.strong_count(), 1u);
}

TEST_F(CheckedSubmission, ScopedChildInheritsTheLocalBinding) {
  xpp::task::Local<int> request;
  auto                  task = runtime.spawn([request] {
    return request.with(17, [request] {
      return xpp::task::scope([request](xpp::task::Scope group) -> xpp::Promise<int> {
        auto child = group.spawn([request] { return request.get().unwrap_or(-1); });
        co_return co_await child;
      });
    });
  });
  EXPECT_EQ(xpp::timeout(kTimeoutMs, task.join()).await().unwrap_or(-1), 17);
  EXPECT_FALSE(request.get());
}

TEST_F(CheckedSubmission, DatagramArrivesBeforeOwnerArmsRead) {
  auto socket = xpp::net::UdpSocket::bind("127.0.0.1:0").await();
  auto peer   = xpp::net::UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(socket);
  ASSERT_TRUE(peer);
  auto address = socket->local_addr().unwrap();
  auto task    = runtime.spawn(checked::receive, std::move(socket).unwrap(), count);
  ASSERT_TRUE(suspended());
  ASSERT_EQ(peer->try_send_to("a", 1, address), 1);
  auto result = xpp::timeout(kTimeoutMs, task.join()).await();
  EXPECT_EQ(result.unwrap_or(-1), 'a');
  EXPECT_EQ(count->load(), 1);
}

TEST_F(CheckedSubmission, AbortReleasesRegistrationBeforeJoin) {
  auto socket = xpp::net::UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(socket);
  auto address = socket->local_addr().unwrap();
  auto task    = runtime.spawn(checked::receive, std::move(socket).unwrap(), count);
  ASSERT_TRUE(suspended());
  task.abort();
  auto cancelled = xpp::timeout(kTimeoutMs, task.join()).into_result().await();
  ASSERT_TRUE(cancelled.is_err());
  EXPECT_EQ(cancelled.unwrap_err(), xpp::AsyncError::Cancelled);
  EXPECT_TRUE(xpp::net::UdpSocket::bind(address).await());
  EXPECT_EQ(count->load(), 1);
}

} // namespace
