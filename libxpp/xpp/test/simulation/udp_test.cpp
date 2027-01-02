/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cerrno>
#include <utility>

#include <xpp/net/addr.h>
#include <xpp/net/udp.h>
#include <xpp/test.h>
#include <xpp/test/simulation.h>

#include <x/base/error.h>
#include <x/base/event.h>

namespace xpp {
namespace {

class SimulationUdp : public xpp::test::Fixture {
protected:
  char             byte = '?';
  net::UdpSocket   sender, receiver;
  test::Simulation sim{42};
  test::Node       a = sim.node("a", 1);
  test::Node       b = sim.node("b", 1);

  void set_up() override {
    auto source = a.spawn([] { return net::UdpSocket::bind("a:7000"); });
    auto target = b.spawn([] { return net::UdpSocket::bind("b:7000"); });
    ASSERT_TRUE(sim.run_until_idle() && source.is_finished() && target.is_finished())
      << sim.message();
    auto from = sim.run_until(source);
    auto to   = sim.run_until(target);
    ASSERT_TRUE(from.is_ok() && to.is_ok());
    sender   = std::move(from).unwrap();
    receiver = std::move(to).unwrap();
    ASSERT_EQ(sim.network().link(a, b).latency(5).status(), xErrno_Ok);
  }

  void tear_down() override {
    a.spawn([&] { sender.close(); });
    b.spawn([&] { receiver.close(); });
    ASSERT_TRUE(sim.run_until_idle()) << sim.message();
    EXPECT_EQ(sim.network().stats().sockets, 0u);
  }
};

TEST(SimulationUdpFifo, RepostedCallbacksCannotOvertakeAnAlreadyReadyPacketForever) {
  struct Producer {
    unsigned    turns = 0;
    static void tick(void *arg) {
      auto &self = *static_cast<Producer *>(arg);
      if (++self.turns < 128) xEventLoopPost(xEventLoopCurrent(), tick, arg);
    }
  } producer;
  char             byte = 0;
  test::Simulation sim(30);
  ASSERT_EQ(sim.configure(test::Schedule::Fifo, 64), xErrno_Ok);
  auto a        = sim.node("a");
  auto b        = sim.node("b");
  auto sender   = sim.run_until(a.spawn([] { return net::UdpSocket::bind("a:5000"); })).unwrap();
  auto receiver = sim.run_until(b.spawn([] { return net::UdpSocket::bind("b:6000"); })).unwrap();
  auto dest     = receiver.local_addr().unwrap();
  auto read     = b.spawn([&] { return receiver.recv_from(&byte, 1); });
  ASSERT_TRUE(sim.run_until_idle());
  a.spawn([&] {
    Producer::tick(&producer);
    return sender.send_to("a", 1, dest);
  });
  ASSERT_TRUE(sim.run_until([&] { return read.is_finished(); })) << sim.message();
  EXPECT_TRUE(sim.run_until(read).is_ok());
  EXPECT_EQ(byte, 'a');
  EXPECT_LT(producer.turns, 64u);
}

TEST_F(SimulationUdp, EmptyDatagramArrivesWithItsSenderAtTheLinkDeadline) {
  auto address = receiver.local_addr();
  ASSERT_TRUE(address.is_some());
  auto pending = b.spawn([&] { return receiver.recv_from(&byte, 1); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  ASSERT_FALSE(pending.is_finished());
  auto send = a.spawn([this, address] { return sender.send_to(nullptr, 0, address.unwrap()); });
  ASSERT_TRUE(sim.advance(4) && send.is_finished()) << sim.message();
  auto sent = sim.run_until(send);
  ASSERT_TRUE(sent.is_ok());
  EXPECT_EQ(*sent, 0u);
  EXPECT_FALSE(pending.is_finished());
  ASSERT_TRUE(sim.advance(1) && pending.is_finished()) << sim.message();
  auto packet = sim.run_until(pending);
  ASSERT_TRUE(packet.is_ok());
  EXPECT_EQ(packet->first, 0u);
  EXPECT_EQ(packet->second.ip().to_string(), a.ip());
  EXPECT_EQ(packet->second.port(), 7000);
  EXPECT_EQ(byte, '?');
}

TEST_F(SimulationUdp, LossHoldAndDuplicationPreserveDatagramBoundaries) {
  auto from = sender.local_addr();
  auto to   = receiver.local_addr();
  ASSERT_TRUE(from.is_some() && to.is_some());
  a.spawn([this, to] { EXPECT_EQ(sender.connect(to.unwrap()), xErrno_Ok); });
  b.spawn([this, from] { EXPECT_EQ(receiver.connect(from.unwrap()), xErrno_Ok); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  auto send = [&](const char *data) {
    auto writing = a.spawn([this, data] { return sender.send(data, 1); });
    ASSERT_TRUE(sim.run_until_idle() && writing.is_finished()) << sim.message();
    auto result = sim.run_until(writing);
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(*result, 1u);
  };
  auto receive = [&] { return receiver.recv(&byte, 1); };
  auto pending = b.spawn(receive);
  ASSERT_EQ(sim.network().link(a, b).loss(1.0).status(), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(send("x"));
  ASSERT_TRUE(sim.advance(10)) << sim.message();
  EXPECT_FALSE(pending.is_finished());

  ASSERT_EQ(sim.network().link(a, b).loss(0.0).duplicate(1.0).status(), xErrno_Ok);
  ASSERT_EQ(sim.network().hold(a, b), xErrno_Ok);
  ASSERT_NO_FATAL_FAILURE(send("d"));
  ASSERT_TRUE(sim.advance(10)) << sim.message();
  EXPECT_FALSE(pending.is_finished());
  ASSERT_EQ(sim.network().release(a, b), xErrno_Ok);
  for (int copy = 0; copy < 2; ++copy) {
    ASSERT_TRUE(sim.run_until([&] { return pending.is_finished(); })) << sim.message();
    auto packet = sim.run_until(pending);
    ASSERT_TRUE(packet.is_ok());
    EXPECT_EQ(*packet, 1u);
    EXPECT_EQ(byte, 'd');
    byte    = '?';
    pending = b.spawn(receive);
  }
  ASSERT_TRUE(sim.advance(10)) << sim.message();
  ASSERT_FALSE(pending.is_finished());
  b.spawn([&] { receiver.close(); });
  sim.run_until_idle();
  ASSERT_TRUE(sim.ok() && pending.is_finished()) << sim.message();
  auto closed = sim.run_until(pending);
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().raw_os_error(), EBADF);
}

TEST_F(SimulationUdp, ReorderDelaysTheFirstDatagramAndPartitionDropsAnInflightCopy) {
  auto net = sim.network();
  ASSERT_EQ(net.link(a, b).reorder(1).status(), xErrno_Ok);
  auto dest = receiver.local_addr().unwrap();
  auto pair = a.spawn([&] {
    EXPECT_EQ(sender.try_send_to("a", 1, dest), 1);
    EXPECT_EQ(sender.try_send_to("b", 1, dest), 1);
  });
  auto read = b.spawn([&] { return receiver.recv_from(&byte, 1); });
  ASSERT_TRUE(sim.advance(5) && pair.is_finished() && read.is_finished()) << sim.message();
  ASSERT_TRUE(sim.run_until(read).is_ok());
  EXPECT_EQ(byte, 'b');
  EXPECT_EQ(net.stats().pending, 1u);
  EXPECT_EQ(net.stats().buffered, 1u);
  ASSERT_EQ(net.partition(a, b), xErrno_Ok);
  ASSERT_EQ(net.repair(a, b), xErrno_Ok);
  ASSERT_TRUE(sim.advance(5));
  EXPECT_EQ(net.stats().pending, 0u);
  EXPECT_EQ(net.stats().buffered, 0u);
  EXPECT_EQ(net.stats().dropped, 1u);
  EXPECT_EQ(net.stats().delivered, 1u);
}

TEST_F(SimulationUdp, SerializationUsesPerDirectionBandwidthAndEmptyMessagesHaveBoundedCost) {
  auto dest = receiver.local_addr().unwrap();
  auto src  = sender.local_addr().unwrap();
  auto net  = sim.network();
  ASSERT_EQ(net.link(a, b).bandwidth(1000).buffer_size(2).status(), xErrno_Ok);
  a.spawn([&] {
    EXPECT_EQ(sender.try_send_to("a", 1, dest), 1);
    EXPECT_EQ(sender.try_send_to("b", 1, dest), 1);
  });
  b.spawn([&] { EXPECT_EQ(receiver.try_send_to("x", 1, src), 1); });
  ASSERT_TRUE(sim.advance_ns(5999999));
  EXPECT_EQ(net.stats().delivered, 0u);
  ASSERT_TRUE(sim.advance_ns(1));
  EXPECT_EQ(net.stats().delivered, 2u);
  EXPECT_EQ(net.stats().pending, 1u);
  ASSERT_TRUE(sim.advance(1));
  EXPECT_EQ(net.stats().delivered, 3u);
  b.spawn([&] {
    EXPECT_EQ(receiver.try_recv(&byte, 1), 1);
    EXPECT_EQ(byte, 'a');
    EXPECT_EQ(receiver.try_recv(&byte, 1), 1);
    EXPECT_EQ(byte, 'b');
  });
  ASSERT_TRUE(sim.run_until_idle());
  ASSERT_EQ(net.hold(a, b), xErrno_Ok);
  a.spawn([&] {
    for (int i = 0; i < 5; ++i)
      EXPECT_EQ(sender.try_send_to(nullptr, 0, dest), 0);
  });
  ASSERT_TRUE(sim.run_until_idle());
  EXPECT_EQ(net.stats().pending, 2u);
  EXPECT_EQ(net.stats().dropped, 3u);
}

} // namespace
} // namespace xpp
