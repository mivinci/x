/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <future>
#include <initializer_list>
#include <stdexcept>
#include <thread>
#include <utility>

#include <xpp/arc.h>
#include <xpp/io/async_fd.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/net/udp.h>
#include <xpp/own.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/operation.h>
#include <xpp/runtime.h>
#include <xpp/sync/notify.h>
#include <xpp/task.h>
#include <xpp/test.h>
#include <xpp/vec.h>

#include <x/base/event.h>

namespace xpp {
namespace net {
namespace {

constexpr unsigned kTimeoutMs = 5000;
using Transfer                = io::Result<size_t>;

template <class T> typename Promise<T>::ValueType wait_for(Promise<T> promise) {
  auto result = timeout(kTimeoutMs, std::move(promise)).await();
  if (!result) throw std::runtime_error("socket operation timed out");
  return std::move(result).unwrap();
}

// This gate must block a worker without dispatching any more callbacks on it.
// A failed assertion on the test thread releases it during stack unwinding.
class Hold {
  struct Gate {
    std::promise<void> entered, release;
  };

public:
  explicit Hold(const Executor &worker) {
    auto gate    = m_gate;
    auto entered = gate->entered.get_future();
    worker.spawn([gate] {
      auto release = gate->release.get_future();
      gate->entered.set_value();
      EXPECT_EQ(release.wait_for(std::chrono::milliseconds(2 * kTimeoutMs)),
                std::future_status::ready);
    });
    if (entered.wait_for(std::chrono::milliseconds(kTimeoutMs)) != std::future_status::ready) {
      gate->release.set_value();
      throw std::runtime_error("worker did not reach the gate");
    }
  }

  ~Hold() {
    m_gate->release.set_value();
  }
  Hold(const Hold &)            = delete;
  Hold &operator=(const Hold &) = delete;

private:
  Arc<Gate> m_gate = Arc<Gate>::make();
};

Promise<Transfer> read_one(TcpStream &socket, char &byte) {
  return socket.read(&byte, 1);
}

Promise<Transfer> read_one(UdpSocket &socket, char &byte) {
  return socket.recv(&byte, 1);
}

ssize_t try_read_one(TcpStream &socket, char &byte) {
  return socket.try_read(&byte, 1);
}

ssize_t try_read_one(UdpSocket &socket, char &byte) {
  return socket.try_recv(&byte, 1);
}

ssize_t send_one(TcpStream &peer, char byte) {
  return peer.try_write(&byte, 1);
}

ssize_t send_one(UdpSocket &peer, char byte) {
  return peer.try_send(&byte, 1);
}

template <class Socket> class SocketMigrationTest : public xpp::test::Fixture {
protected:
  void set_up() override;

  // Dispatch the first poll on this loop. Only the socket can queue the next
  // turn. Observe the wake without running the retry or touching its buffer.
  task::JoinHandle<Transfer> start_read() {
    auto task = Executor::current().spawn([this] { return read_one(socket, byte); });
    loop.run(RunMode::NoWait);
    return task;
  }

  bool retry_queued() {
    auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kTimeoutMs);
    while (xEventLoopNextTimeout(loop.handle()) != 0) {
      if (std::chrono::steady_clock::now() >= deadline) return false;
      std::this_thread::yield();
    }
    return true;
  }

  // Keep the handles and buffers alive through worker shutdown, including
  // when an older implementation rejects the very first off-loop operation.
  char      byte = '?', other_byte = '!';
  Socket    socket, peer;
  EventLoop loop;
  WaitScope scope{loop};
  Runtime   runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  Executor  owner = runtime.executor();
  Executor  other = runtime.executor();
};

using TcpMigrationTest = SocketMigrationTest<TcpStream>;
using UdpMigrationTest = SocketMigrationTest<UdpSocket>;

template <> void TcpMigrationTest::set_up() {
  auto bound = wait_for(TcpListener::bind("127.0.0.1:0"));
  ASSERT_TRUE(bound);
  auto address   = bound->local_addr().unwrap();
  auto accepted  = bound->accept();
  auto connected = wait_for(owner.spawn([address] { return TcpStream::connect(address); }).join());
  ASSERT_TRUE(connected);
  socket      = std::move(connected).unwrap();
  auto result = wait_for(std::move(accepted));
  ASSERT_TRUE(result);
  peer = std::move(result).unwrap().first;
}

template <> void UdpMigrationTest::set_up() {
  auto bound = wait_for(owner.spawn([] { return UdpSocket::bind("127.0.0.1:0"); }).join());
  ASSERT_TRUE(bound);
  socket     = std::move(bound).unwrap();
  auto local = wait_for(UdpSocket::bind("127.0.0.1:0"));
  ASSERT_TRUE(local);
  peer = std::move(local).unwrap();
  ASSERT_EQ(socket.connect(peer.local_addr().unwrap()), xErrno_Ok);
  ASSERT_EQ(peer.connect(socket.local_addr().unwrap()), xErrno_Ok);
}

using PlainSockets = xpp::test::Types<TcpStream, UdpSocket>;
TYPED_TEST_SUITE(SocketMigrationTest, PlainSockets);

TYPED_TEST(SocketMigrationTest, RemoteContendersCannotTakeTheOwnersReadSlot) {
  auto reading = this->owner.spawn([this] { return read_one(this->socket, this->byte); });
  auto joining = reading.join().into_operation();
  {
    Hold held(this->owner);
    ASSERT_FALSE(timeout(0, joining.wait()).await());
    EXPECT_THROW(timeout(0, this->socket.peek(&this->other_byte, 1)).await(), std::logic_error);
    auto count = try_read_one(this->socket, this->other_byte);
    EXPECT_EQ(errno, EBUSY);
    EXPECT_EQ(count, -1);
    ASSERT_EQ(send_one(this->peer, 'a'), 1);
  }
  auto result = wait_for(joining.wait());
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap(), 1u);
  EXPECT_EQ(this->byte, 'a');
  EXPECT_EQ(this->other_byte, '!');
}

TYPED_TEST(SocketMigrationTest, ReadStartsOnOneWorkerAndResumesOnAnotherAfterLateArm) {
  sync::Notify started;
  auto         workers = Runtime::builder().workers(2).build().expect("runtime setup");
  auto         first = workers.executor();
  auto         next  = workers.executor();
  Own<Hold>    held_owner(new Hold(this->owner)), held_next(new Hold(next));
  int          fd      = this->socket.fd();
  auto         reading = workers.spawn(
    [this, first, next, fd, &started](TypeParam incoming) {
      EXPECT_TRUE(first.is_current());
      EXPECT_FALSE(this->socket.is_open());
      EXPECT_EQ(incoming.fd(), fd);
      this->socket = std::move(incoming);
      EXPECT_FALSE(incoming.is_open());
      auto pending = read_one(this->socket, this->byte);
      started.notify_one();
      return pending.then([next](Transfer result) {
        EXPECT_TRUE(next.is_current());
        return result;
      });
    },
    std::move(this->socket));
  wait_for(started.notified());
  Hold held_first(first);
  auto joining = reading.join().into_operation();
  ASSERT_FALSE(timeout(0, joining.wait()).await());
  ASSERT_EQ(send_one(this->peer, 'm'), 1);
  // The byte is already in the kernel when the owner first installs interest.
  pollfd readable{fd, POLLIN, 0};
  ASSERT_EQ(::poll(&readable, 1, kTimeoutMs), 1);
  ASSERT_NE(readable.revents & POLLIN, 0);
  held_next.reset();
  held_owner.reset();
  auto result = wait_for(joining.wait());
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap(), 1u);
  EXPECT_EQ(this->byte, 'm');
  EXPECT_EQ(this->socket.fd(), fd);
  EXPECT_EQ(this->socket.peer_addr().unwrap(), this->peer.local_addr().unwrap());
}

TYPED_TEST(SocketMigrationTest, ReplacementWinsBeforeOwnerProcessesCancellation) {
  for (bool armed : {false, true}) {
    SCOPED_TRACE(armed);
    Own<Hold> held(new Hold(this->owner));
    auto      first   = this->start_read();
    auto      joining = first.join().into_operation();
    ASSERT_FALSE(timeout(0, joining.wait()).await());
    if (armed) {
      held.reset();
      held.reset(new Hold(this->owner));
    }
    first.abort();
    EXPECT_THROW(wait_for(joining.wait()), TaskCancelled);
    this->byte       = '!';
    this->other_byte = '?';
    auto replacement =
      Executor::current().spawn([this] { return read_one(this->socket, this->other_byte); });
    this->loop.run(RunMode::NoWait);
    auto fresh = replacement.join().into_operation();
    ASSERT_FALSE(timeout(0, fresh.wait()).await());
    ASSERT_EQ(send_one(this->peer, 'r'), 1);
    held.reset();
    auto result = wait_for(fresh.wait());
    ASSERT_TRUE(result);
    EXPECT_EQ(result.unwrap(), 1u);
    EXPECT_EQ(this->other_byte, 'r');
    EXPECT_EQ(this->byte, '!');
  }
}

TYPED_TEST(SocketMigrationTest, AbortAfterWakeLeavesTheByteForANewReader) {
  auto first   = this->start_read();
  auto joining = first.join().into_operation();
  ASSERT_FALSE(timeout(0, joining.wait()).await());
  ASSERT_EQ(xEventLoopNextTimeout(this->loop.handle()), -1);
  ASSERT_EQ(send_one(this->peer, 'c'), 1);
  ASSERT_TRUE(this->retry_queued());
  EXPECT_EQ(this->byte, '?');
  EXPECT_THROW(timeout(0, read_one(this->socket, this->other_byte)).await(), std::logic_error);
  auto count = try_read_one(this->socket, this->other_byte);
  EXPECT_EQ(errno, EBUSY);
  ASSERT_EQ(count, -1);
  first.abort();
  EXPECT_THROW(wait_for(joining.wait()), TaskCancelled);
  auto result =
    wait_for(this->other.spawn([this] { return read_one(this->socket, this->other_byte); }).join());
  ASSERT_TRUE(result);
  EXPECT_EQ(result.unwrap(), 1u);
  EXPECT_EQ(this->other_byte, 'c');
  EXPECT_EQ(this->byte, '?');
  count = try_read_one(this->socket, this->other_byte);
  EXPECT_TRUE(errno == EAGAIN || errno == EWOULDBLOCK);
  EXPECT_EQ(count, -1);
}

TYPED_TEST(SocketMigrationTest, QueuedRetryCannotReadAReusedDescriptor) {
  auto replacement = wait_for(UdpSocket::bind("127.0.0.1:0"));
  ASSERT_TRUE(replacement);
  ASSERT_EQ(replacement->try_send_to("n", 1, replacement->local_addr().unwrap()), 1);
  pollfd readable{replacement->fd(), POLLIN, 0};
  ASSERT_EQ(::poll(&readable, 1, kTimeoutMs), 1);
  ASSERT_NE(readable.revents & POLLIN, 0);
  auto reading = this->start_read();
  auto joining = reading.join().into_operation();
  ASSERT_FALSE(timeout(0, joining.wait()).await());
  ASSERT_EQ(xEventLoopNextTimeout(this->loop.handle()), -1);
  ASSERT_EQ(send_one(this->peer, 'q'), 1);
  ASSERT_TRUE(this->retry_queued());
  int fd = this->socket.fd();
  this->socket.close();
  // A fence on the owner lets it unregister without dispatching this loop.
  Hold held(this->owner);
  ASSERT_EQ(::fcntl(fd, F_GETFD), -1);
  ASSERT_EQ(errno, EBADF);
  // F_DUPFD takes the now-free number without overwriting an unrelated fd.
  int reused = ::fcntl(replacement->fd(), F_DUPFD, fd);
  ASSERT_GE(reused, 0);
  io::AsyncFd guard(reused, true);
  ASSERT_EQ(reused, fd);
  auto result = wait_for(joining.wait());
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().raw_os_error(), EBADF);
  EXPECT_EQ(this->byte, '?');
  ASSERT_EQ(::recv(reused, &this->other_byte, 1, MSG_DONTWAIT), 1);
  EXPECT_EQ(this->other_byte, 'n');
}

TYPED_TEST(SocketMigrationTest, JoinWaitsForOwnerToCloseAfterRemoteTaskReturns) {
  int       fd = this->socket.fd();
  Own<Hold> held(new Hold(this->owner));
  auto      reading     = this->start_read();
  auto      read_result = reading.join().into_operation();
  // A loop-bound implementation rejects this poll. Fail before attempting
  // remote close on a registration that still requires its owning thread.
  ASSERT_FALSE(timeout(0, read_result.wait()).await());
  auto closing = this->other.spawn(
    [](TypeParam socket) {
      socket.close();
      EXPECT_FALSE(socket.is_open());
      EXPECT_EQ(socket.fd(), -1);
      char unused;
      auto count = try_read_one(socket, unused);
      EXPECT_EQ(errno, EBADF);
      EXPECT_EQ(count, -1);
    },
    std::move(this->socket));
  auto joined = closing.join().into_operation();
  // A later pinned task proves that the close task has left its body.
  wait_for(this->other.spawn([] {}).join());
  EXPECT_FALSE(this->socket.is_open());
  // Closing must wake a pending read even while the owner cannot unregister.
  auto result = wait_for(read_result.wait());
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().raw_os_error(), EBADF);
  EXPECT_EQ(this->byte, '?');
  EXPECT_GE(::fcntl(fd, F_GETFD), 0);
  ASSERT_FALSE(timeout(0, joined.wait()).await());
  held.reset();
  wait_for(joined.wait());
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}

TYPED_TEST(SocketMigrationTest, AbortingTheLastHandleWaitsForOwnerCleanup) {
  // Verify that off-loop I/O is supported before transferring the last handle.
  ASSERT_FALSE(timeout(0, read_one(this->socket, this->byte)).await());
  int       fd = this->socket.fd();
  Own<Hold> held(new Hold(this->owner));
  // The task owns the argument until its pending read has been destroyed.
  auto task = this->other.spawn([this](TypeParam &&owned) { return read_one(owned, this->byte); },
                                std::move(this->socket));
  auto joining = task.join().into_operation();
  wait_for(this->other.spawn([] {}).join());
  ASSERT_FALSE(this->socket.is_open());
  ASSERT_FALSE(timeout(0, joining.wait()).await());
  task.abort();
  wait_for(this->other.spawn([] {}).join());
  EXPECT_GE(::fcntl(fd, F_GETFD), 0);
  ASSERT_FALSE(timeout(0, joining.wait()).await());
  held.reset();
  EXPECT_THROW(wait_for(joining.wait()), TaskCancelled);
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  EXPECT_EQ(this->byte, '?');
}

TYPED_TEST(SocketMigrationTest, RuntimeCanStopWhileTheCallersLoopOwnsAClosingSocket) {
  // The calling thread can be inside Runtime::shutdown() while this worker
  // releases the only handle. The standalone loop cannot dispatch until then.
  int  fd      = this->peer.fd();
  auto closing = this->other.spawn([](TypeParam socket) { socket.close(); }, std::move(this->peer));
  std::promise<void> fence;
  auto               reached = fence.get_future();
  this->other.spawn([](std::promise<void> signal) { signal.set_value(); }, std::move(fence));
  ASSERT_EQ(reached.wait_for(std::chrono::milliseconds(kTimeoutMs)), std::future_status::ready);
  auto result = closing.join().into_operation();
  // The caller has not driven its loop. A successful join here would let
  // another socket race the still-live registration when rebinding.
  ASSERT_FALSE(timeout(0, result.wait()).await());
  EXPECT_GE(::fcntl(fd, F_GETFD), 0);
  this->runtime.shutdown();
  EXPECT_FALSE(timeout(0, result.wait()).await());
  this->loop.run(RunMode::NoWait);
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  EXPECT_THROW(wait_for(result.wait()), TaskCancelled);
}

TEST_F(UdpMigrationTest, DestroyingAnIndependentLoopCompletesTheChildAndParentAfterShutdown) {
  struct CloseOnWorker {
    UdpSocket          socket;
    std::promise<void> signal;

    int operator()(task::Scope group) {
      group.spawn(
        [](UdpSocket owned, std::promise<void> closed) {
          owned.close();
          closed.set_value();
        },
        std::move(socket), std::move(signal));
      return 42;
    }
  };

  Option<Operation<int>> result;
  int                    fd = -1;
  {
    EventLoop independent;
    WaitScope binding(independent);
    auto      bound = wait_for(UdpSocket::bind("127.0.0.1:0"));
    ASSERT_TRUE(bound);
    fd = bound->fd();

    std::promise<void> closing;
    auto               started = closing.get_future();
    auto parent = runtime.spawn([](CloseOnWorker body) { return task::scope(std::move(body)); },
                                CloseOnWorker{std::move(bound).unwrap(), std::move(closing)});
    result      = parent.join().into_operation();
    ASSERT_EQ(started.wait_for(std::chrono::milliseconds(kTimeoutMs)), std::future_status::ready);
    runtime.shutdown();
    EXPECT_FALSE(timeout(0, result.unwrap().wait()).await());
    EXPECT_GE(::fcntl(fd, F_GETFD), 0);
  }
  EXPECT_EQ(::fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  EXPECT_THROW(timeout(0, result.unwrap().wait()).await(), TaskCancelled);
}

TEST_F(UdpMigrationTest, RemoteReceiveConsumesExactlyOneEmptyDatagram) {
  auto sender  = peer.local_addr().unwrap();
  auto reading = other.spawn([this] { return socket.recv_from(&byte, 1); });
  auto joining = reading.join().into_operation();
  {
    Hold held(other);
    ASSERT_FALSE(timeout(0, joining.wait()).await());
    auto busy = socket.try_recv_from(&other_byte, 1);
    EXPECT_EQ(errno, EBUSY);
    EXPECT_EQ(busy.first, -1);
    EXPECT_FALSE(busy.second);
    auto sent = wait_for(owner.spawn([this] { return peer.send(nullptr, 0); }).join());
    ASSERT_TRUE(sent);
    ASSERT_EQ(sent.unwrap(), 0u);
  }
  auto received = wait_for(joining.wait());
  ASSERT_TRUE(received);
  EXPECT_EQ(received->first, 0u);
  EXPECT_EQ(received->second, sender);
  EXPECT_EQ(byte, '?');
  ASSERT_EQ(peer.try_send("d", 1), 1);
  auto next = wait_for(socket.recv_from(&byte, 1));
  ASSERT_TRUE(next);
  ASSERT_EQ(next->first, 1u);
  EXPECT_EQ(next->second, sender);
  EXPECT_EQ(byte, 'd');
}

TEST_F(TcpMigrationTest, BackpressuredWriterMigratesWhileReadCompletes) {
  int send_size = 16384, receive_size = 65536;
  ASSERT_EQ(::setsockopt(socket.fd(), SOL_SOCKET, SO_SNDBUF, &send_size, sizeof(send_size)), 0);
  ASSERT_EQ(::setsockopt(peer.fd(), SOL_SOCKET, SO_RCVBUF, &receive_size, sizeof(receive_size)), 0);
  // The whole payload cannot fit in the two windows even if an ACK arrives
  // between the first EAGAIN and the read in the opposite direction.
  auto payload = Arc<Vec<char>>::make();
  payload->resize(1024 * 1024, 0);
  for (size_t i = 0; i < payload->len(); ++i)
    (*payload)[i] = static_cast<char>(i % 127);

  Own<Hold> held_owner(new Hold(owner));
  auto      started = async<void>();
  auto      writing = runtime.spawn(
    [this, payload](PromiseResolver<void> ready) {
      EXPECT_TRUE(other.is_current());
      ready.resolve();
      return io::write_all(socket, payload->data(), payload->len())
        .then([this](io::Result<void> r) {
          EXPECT_TRUE(owner.is_current());
          return r;
        });
    },
    std::move(started.second));
  wait_for(std::move(started.first));
  Hold held_writer(other);
  auto joined = writing.join().into_operation();
  ASSERT_FALSE(timeout(0, joined.wait()).await());
  EXPECT_THROW(timeout(0, socket.write("x", 1)).await(), std::logic_error);
  auto count = socket.try_write("y", 1);
  EXPECT_EQ(errno, EBUSY);
  EXPECT_EQ(count, -1);

  auto reading = start_read();
  ASSERT_EQ(peer.try_write("b", 1), 1);
  held_owner.reset();
  auto read = wait_for(reading.join());
  ASSERT_TRUE(read);
  ASSERT_EQ(read.unwrap(), 1u);
  EXPECT_EQ(byte, 'b');
  ASSERT_FALSE(timeout(0, joined.wait()).await());

  Vec<char> bytes;
  bytes.resize(payload->len(), '?');
  ASSERT_TRUE(wait_for(io::read_exact(peer, bytes.data(), bytes.len())));
  ASSERT_TRUE(wait_for(joined.wait()));
  EXPECT_TRUE(std::equal(bytes.begin(), bytes.end(), payload->begin()));
}

} // namespace
} // namespace net
} // namespace xpp
