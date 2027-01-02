/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <sys/socket.h>

#include <cerrno>
#include <cstddef>
#include <cstring>
#include <utility>

#include <xpp/io/error.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/task/join.h>
#include <xpp/test.h>
#include <xpp/test/simulation.h>

#include <x/base/error.h>
#include <x/base/net_io.h>

namespace xpp {
namespace {

constexpr char   kPayload[] = "abcdefghijkl";
constexpr size_t kCapacity  = 4;

class SimulationTcp : public xpp::test::Fixture {
protected:
  // Pending reads borrow this storage through simulation shutdown.
  char             bytes[sizeof(kPayload) - 1] = {};
  net::TcpListener listener;
  net::TcpStream   client, peer;
  test::Simulation sim{42};
  test::Node       a = sim.node("a", 1);
  test::Node       b = sim.node("b", 2);

  template <class T, class U>
  bool finish(const task::JoinHandle<T> &left, const task::JoinHandle<U> &right) {
    return sim.run_until([&] { return left.is_finished() && right.is_finished(); });
  }

  void set_up() override {
    auto bind = b.spawn([] { return net::TcpListener::bind("0.0.0.0:9000"); });
    ASSERT_TRUE(sim.run_until_idle() && bind.is_finished()) << sim.message();
    auto bound = sim.run_until(bind);
    ASSERT_TRUE(bound.is_ok());
    listener = std::move(bound).unwrap();
    sim.network().dns_delay(3);
    ASSERT_EQ(sim.network().link(a, b).latency(5).buffer_size(kCapacity).status(), xErrno_Ok);
  }

  void connect() {
    auto accepting  = b.spawn([&] { return listener.accept(); });
    auto connecting = a.spawn([] { return net::TcpStream::connect("b:9000"); });
    // DNS has completed, but the first packet is still in flight.
    ASSERT_TRUE(sim.advance(7)) << sim.message();
    EXPECT_FALSE(connecting.is_finished());
    EXPECT_FALSE(accepting.is_finished());
    ASSERT_TRUE(finish(connecting, accepting)) << sim.message();
    auto connected = sim.run_until(connecting);
    ASSERT_TRUE(connected.is_ok());
    auto accepted = sim.run_until(accepting);
    ASSERT_TRUE(accepted.is_ok());
    EXPECT_EQ(accepted->second.ip().to_string(), a.ip());
    client = std::move(connected).unwrap();
    peer   = std::move(accepted->first);
  }

  void tear_down() override {
    b.spawn([&] {
      EXPECT_TRUE(b.executor(0).is_current());
      peer.close();
      listener = net::TcpListener();
    });
    a.spawn([&] { client.close(); });
    ASSERT_TRUE(sim.run_until_idle()) << sim.message();
    EXPECT_EQ(sim.network().stats().sockets, 0u);
  }
};

TEST_F(SimulationTcp, DnsRetryShortWritesAndHalfCloseAcrossWorkers) {
  ASSERT_EQ(sim.network().dns_fail("b", xErrno_DnsTempFail), xErrno_Ok);
  auto failed = a.spawn([] { return net::TcpStream::connect("b:9000"); });
  ASSERT_TRUE(sim.advance(2)) << sim.message();
  EXPECT_FALSE(failed.is_finished());
  sim.advance(1);
  ASSERT_TRUE(sim.ok() && failed.is_finished()) << sim.message();
  auto error = sim.run_until(failed);
  ASSERT_TRUE(error.is_err());
  EXPECT_EQ(error.unwrap_err().raw_xerrno(), xErrno_DnsTempFail);
  EXPECT_EQ(error.unwrap_err().kind(), io::ErrorKind::HostNotFound);
  EXPECT_EQ(sim.network().stats().sockets, 1u);
  ASSERT_EQ(sim.network().dns_fail("b", xErrno_Ok), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(connect());

  auto first = a.spawn([&] { return client.write(kPayload, sizeof(bytes)); });
  ASSERT_TRUE(sim.run_until_idle() && first.is_finished()) << sim.message();
  auto prefix = sim.run_until(first);
  ASSERT_TRUE(prefix.is_ok());
  ASSERT_EQ(*prefix, kCapacity);
  auto rest =
    a.spawn([&] { return io::write_all(client, kPayload + kCapacity, sizeof(bytes) - kCapacity); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(rest.is_finished());

  auto worker  = b.executor(1);
  auto reading = worker.spawn([this, worker] {
    EXPECT_TRUE(worker.is_current());
    return io::read_exact(peer, bytes, sizeof(bytes)).then([worker](io::Result<void> result) {
      EXPECT_TRUE(worker.is_current());
      return result;
    });
  });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(reading.is_finished());
  ASSERT_TRUE(finish(rest, reading)) << sim.message();
  ASSERT_TRUE(sim.run_until(rest).is_ok());
  ASSERT_TRUE(sim.run_until(reading).is_ok());
  EXPECT_EQ(std::memcmp(bytes, kPayload, sizeof(bytes)), 0);

  auto eof = worker.spawn([&] { return peer.read(bytes, 1); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(eof.is_finished());
  auto shutdown = a.spawn([&] { return xNetShutdown(client.fd(), SHUT_WR); });
  ASSERT_TRUE(finish(shutdown, eof)) << sim.message();
  ASSERT_EQ(sim.run_until(shutdown), 0);
  auto end = sim.run_until(eof);
  ASSERT_TRUE(end.is_ok());
  EXPECT_EQ(*end, 0u);

  auto response = a.spawn([&] { return client.read(bytes, 1); });
  auto reply    = worker.spawn([&] { return peer.write("!", 1); });
  ASSERT_TRUE(finish(response, reply)) << sim.message();
  auto sent     = sim.run_until(reply);
  auto received = sim.run_until(response);
  ASSERT_TRUE(sent.is_ok() && received.is_ok());
  EXPECT_EQ(*sent, 1u);
  EXPECT_EQ(*received, 1u);
  EXPECT_EQ(bytes[0], '!');
}

TEST_F(SimulationTcp, RepairResumesAStreamAndDisconnectResetsAPendingRead) {
  ASSERT_NO_FATAL_FAILURE(connect());
  ASSERT_EQ(sim.network().partition(a, b), xErrno_Ok);
  auto reading = b.spawn([&] { return peer.read(bytes, 1); });
  auto writing = a.spawn([&] { return client.write("p", 1); });
  ASSERT_TRUE(sim.advance(10)) << sim.message();
  EXPECT_FALSE(reading.is_finished());
  ASSERT_EQ(sim.network().repair(a, b), xErrno_Ok);
  ASSERT_TRUE(finish(reading, writing)) << sim.message();
  auto sent     = sim.run_until(writing);
  auto received = sim.run_until(reading);
  ASSERT_TRUE(sent.is_ok() && received.is_ok());
  EXPECT_EQ(*sent, 1u);
  EXPECT_EQ(*received, 1u);
  EXPECT_EQ(bytes[0], 'p');

  auto waiting = b.spawn([&] { return peer.read(bytes, 1); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(waiting.is_finished());
  ASSERT_EQ(sim.network().disconnect(a, b), xErrno_Ok);
  ASSERT_TRUE(sim.run_until([&] { return waiting.is_finished(); })) << sim.message();
  ASSERT_TRUE(sim.ok()) << sim.message();
  auto reset = sim.run_until(waiting);
  ASSERT_TRUE(reset.is_err());
  EXPECT_EQ(reset.unwrap_err().raw_os_error(), ECONNRESET);
  EXPECT_EQ(reset.unwrap_err().kind(), io::ErrorKind::ConnectionReset);
}

} // namespace
} // namespace xpp
