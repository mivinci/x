/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <chrono>
#include <cstddef>
#include <exception>
#include <future>
#include <stdexcept>
#include <utility>

#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/pair.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/stream/receiver.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sync/notify.h>
#include <xpp/test.h>

namespace xpp {
namespace net {
namespace {

constexpr unsigned kTimeoutMs = 5000;
using Accepted                = io::Result<xpp::Pair<TcpStream, SocketAddr>>;
using Sender                  = sync::mpsc::Sender<TcpStream>;
using Receiver                = sync::mpsc::Receiver<TcpStream>;

template <class T> typename Promise<T>::ValueType wait_for(Promise<T> promise) {
  auto result = timeout(kTimeoutMs, std::move(promise)).await();
  if (!result) throw std::runtime_error("TCP service timed out");
  return std::move(result).unwrap();
}

class RuntimeServiceTest : public xpp::test::Fixture {
protected:
  void start_listener(Sender sender) {
    auto ready  = async<SocketAddr>();
    auto listen = [this](Sender &&tx, PromiseResolver<SocketAddr> &&bound) {
      return TcpListener::bind("127.0.0.1:0").then([this, &tx, &bound](io::Result<TcpListener> r) {
        if (!r) {
          bound.reject(std::make_exception_ptr(std::runtime_error(r.unwrap_err().message())));
          return resolve();
        }
        bound.resolve(r->local_addr().unwrap());
        return incoming(std::move(r).unwrap()).for_each([this, &tx](Accepted item) {
          EXPECT_TRUE(owner.is_current());
          if (!item) throw std::runtime_error(item.unwrap_err().message());
          accepted.notify_one();
          return tx.send(std::move(item->first)).then([this] {
            EXPECT_TRUE(owner.is_current());
            ++sent;
          });
        });
      });
    };
    listener = owner.spawn(listen, std::move(sender), std::move(ready.second));
    address  = wait_for(std::move(ready.first));
  }

  Promise<io::Result<void>> echo(TcpStream &peer) {
    auto read = peer.read(&byte, 1);
    if (++handled == 1) {
      EXPECT_TRUE(other.is_current());
      reading.notify_one();
    }
    return read.and_then([this, &peer](size_t count) { return io::write_all(peer, &byte, count); });
  }

  void set_up() override {
    auto queue = sync::mpsc::channel<TcpStream>(1);
    start_listener(std::move(queue.first));
    for (auto &client : clients) {
      auto connected = wait_for(TcpStream::connect(address.unwrap()));
      ASSERT_TRUE(connected);
      client = std::move(connected).unwrap();
    }
    wait_for(accepted.notified());
    wait_for(accepted.notified());

    // The second send has yielded on a full queue. Keep its owner busy so
    // only the other worker can take the first connection and start reading.
    std::promise<void> release;
    auto               held = owner.spawn(
      [this](std::future<void> resume) {
        EXPECT_EQ(sent, 1u);
        paused.notify_one();
        EXPECT_EQ(resume.wait_for(std::chrono::milliseconds(2 * kTimeoutMs)),
                                std::future_status::ready);
      },
      release.get_future());
    wait_for(paused.notified());
    ASSERT_FALSE(timeout(0, accepted.notified()).await());
    auto serve = [this](Receiver rx) {
      return stream::from_receiver(std::move(rx)).for_each([this](TcpStream &&peer) {
        return echo(peer);
      });
    };
    service = runtime.spawn(serve, std::move(queue.second)).join();
    wait_for(reading.notified());
    // The peer worker has returned from the first poll with no client data.
    wait_for(other.spawn([] {}).join());
    release.set_value();
    wait_for(held.join());

    // Freeing one slot must restart acceptance without another connect.
    wait_for(accepted.notified());
    EXPECT_EQ(wait_for(owner.spawn([this] { return sent; }).join()), 2u);
  }

  void tear_down() override {
    runtime.shutdown();
  }

  void check_closed() {
    auto rebound = wait_for(TcpListener::bind(address.unwrap()));
    ASSERT_TRUE(rebound);
    EXPECT_EQ(rebound->local_addr().unwrap(), address.unwrap());
    for (auto &client : clients) {
      char data;
      auto eof = wait_for(client.read(&data, 1));
      ASSERT_TRUE(eof);
      EXPECT_EQ(eof.unwrap(), 0u);
    }
  }

  EventLoop                      loop;
  WaitScope                      scope{loop};
  Runtime runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  Executor                       owner = runtime.executor();
  Executor                       other = runtime.executor();
  Option<SocketAddr>             address;
  TcpStream                      clients[3];
  Option<task::JoinHandle<void>> listener;
  Promise<io::Result<void>>      service;
  sync::Notify                   accepted, paused, reading;
  unsigned                       sent = 0, handled = 0;
  char                           byte = 0;
};

TEST_F(RuntimeServiceTest, BacklogDrainsInOrderAndListenerAbortEndsService) {
  char request = 'a';
  for (auto &client : clients) {
    ASSERT_TRUE(wait_for(io::write_all(client, &request, 1)));
    char reply = 0;
    ASSERT_TRUE(wait_for(io::read_exact(client, &reply, 1)));
    EXPECT_EQ(reply, request);
    ++request;
  }
  EXPECT_EQ(wait_for(owner.spawn([this] { return sent; }).join()), 3u);
  listener.unwrap().abort();
  EXPECT_THROW(wait_for(listener.unwrap().join()), TaskCancelled);
  EXPECT_TRUE(wait_for(std::move(service)));
  EXPECT_EQ(handled, 3u);
  check_closed();
}

TEST_F(RuntimeServiceTest, ShutdownReclaimsReadingQueuedAndBlockedConnections) {
  runtime.shutdown();
  EXPECT_THROW(timeout(0, listener.unwrap().join()).await(), TaskCancelled);
  EXPECT_THROW(timeout(0, std::move(service)).await(), TaskCancelled);
  EXPECT_EQ(handled, 1u);
  check_closed();
}

} // namespace
} // namespace net
} // namespace xpp
