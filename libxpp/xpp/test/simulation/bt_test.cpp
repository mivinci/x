/*
 * Copyright 2027 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/bt.h>
#include <xpp/bt/test_helper.h>
#include <xpp/test.h>
#include <xpp/test/simulation/check.h>

namespace {

void reconnect(xpp::test::Simulation &sim) {
  Sample sample;
  auto   meta = xpp::bt::Metainfo::parse(torrent_bytes(sample));
  ASSERT_TRUE(meta);
  auto a = sim.node("client", 2);
  auto b = sim.node("peer", 1);
  ASSERT_EQ(sim.network().link(a, b).latency(2).buffer_size(13).status(), xErrno_Ok);
  auto client = sim.run_until(a.spawn([] { return xpp::bt::Client::builder().build(); }));
  auto remote = sim.run_until(b.spawn([] { return xpp::bt::Client::builder().build(); }));
  ASSERT_TRUE(client && remote);
  auto listener = sim.run_until(b.spawn([&] { return remote->listening(); }));
  ASSERT_TRUE(listener);
  auto address = xpp::net::Ipv4Addr::parse(b.ip());
  ASSERT_TRUE(address);
  auto endpoint =
    xpp::net::SocketAddr::from(xpp::net::SocketAddrV4::from(*address, listener->port()));
  auto peer = sim.run_until(
    b.spawn([&] { return remote->add_torrent(*meta, memory(xpp::Arc<StoreState>::make())); }));
  ASSERT_TRUE(peer);
  auto task = sim.run_until(a.executor(1).spawn([&] {
    auto options = memory(xpp::Arc<StoreState>::make());
    options.mode = xpp::bt::Mode::OnDemand;
    options.peers.push(xpp::bt::Peer(endpoint));
    return client->add_torrent(*meta, std::move(options));
  }));
  ASSERT_TRUE(task);
  auto read = a.executor(1).spawn([&] { return task->read_at(1, 0, 128); });
  ASSERT_TRUE(sim.advance(100)) << sim.message();
  ASSERT_EQ(peer->stats().connections, 1u);
  ASSERT_EQ(sim.network().disconnect(a, b), xErrno_Ok);
  ASSERT_TRUE(sim.advance(100)) << sim.message();
  EXPECT_EQ(peer->stats().connections, 0u);
  EXPECT_FALSE(read.is_finished());
  ASSERT_TRUE(sim.advance(3000)) << sim.message();
  EXPECT_EQ(peer->stats().connections, 1u);
  ASSERT_TRUE(sim.run_until(a.spawn([&] { return task->pause(); })));
  auto cancelled = sim.run_until(read);
  ASSERT_FALSE(cancelled);
  EXPECT_EQ(cancelled.unwrap_err().kind, xpp::bt::ErrorKind::Paused);
  client->close();
  remote->close();
  EXPECT_TRUE(sim.run_until(a.spawn([&] { return client->closed(); })));
  EXPECT_TRUE(sim.run_until(b.spawn([&] { return remote->closed(); })));
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  EXPECT_EQ(sim.network().stats().sockets, 0u);
}

TEST(SimulationBt, ReconnectAfterDisconnectAndDrainPendingReader) {
  xpp::test::simulate(42, reconnect);
}

} // namespace
