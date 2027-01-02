/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "ice_transport.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include <xpp/arc.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/net/tcp.h>
#include <xpp/net/udp.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc/types.h>
#include <xpp/string.h>
#include <xpp/test.h>
#if X_SIMULATION
#include <xpp/test/simulation.h>
#endif
#include <xpp/vec.h>

#include <x/base/net_io.h>
#include <x/base/socket.h>

namespace {
using namespace xpp::rtc;
using xpp::Bytes;
using xpp::Option;
using xpp::String;
using xpp::timeout;
using xpp::net::SocketAddr;
using xpp::net::UdpSocket;

IceOptions loopback(bool ipv6 = false) {
  IceOptions options;
  options.loopback_only = true;
  options.enable_ipv6   = ipv6;
  return options;
}

IceServer server(const char *scheme, uint16_t port, const char *query = "") {
  char url[128];
  std::snprintf(url, sizeof(url), "%s:127.0.0.1:%u%s", scheme, static_cast<unsigned>(port), query);
  IceServer entry;
  entry.urls.push(String::from_utf8(url).unwrap());
  if (std::strcmp(scheme, "stun")) {
    entry.username = String::from_utf8("local").unwrap();
    entry.password = String::from_utf8("fixture").unwrap();
  }
  return entry;
}

template <class T> Option<T> next(xpp::Stream<Result<T>> &stream) {
  auto received = timeout(2000, stream.next_result()).await();
  if (!received || !received.unwrap()) {
    ADD_FAILURE() << (received ? "stream error" : "stream timeout");
    return xpp::none;
  }
  return std::move(received).unwrap().unwrap();
}

TEST(IceTransportTest, ValidatesConfigurationAndAddresses) {
  auto outside = IceTransport::builder().build();
  ASSERT_FALSE(outside);
  EXPECT_EQ(outside.unwrap_err().kind, ErrorKind::WrongLoop);
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  EXPECT_TRUE(IceTransport::builder().build());
  auto options   = loopback();
  options.policy = IcePolicy::RelayOnly;
  EXPECT_FALSE(IceTransport::builder().ice(options).build());
  options.servers.push(server("turn", 3478));
  EXPECT_TRUE(IceTransport::builder().ice(options).build());
  options.servers[0].password = String{};
  EXPECT_FALSE(IceTransport::builder().ice(options).build());
  Limits invalid;
  invalid.max_datagram_size = 65508;
  EXPECT_FALSE(IceTransport::builder().limits(invalid).build());
  invalid             = Limits{};
  invalid.max_signals = 0;
  EXPECT_FALSE(IceTransport::builder().limits(invalid).build());

  auto tls = parse_ice_url(String::from_utf8("TuRnS:[::1]?transport=tcp").unwrap());
  ASSERT_TRUE(tls);
  EXPECT_TRUE(tls->tls);
  EXPECT_TRUE(tls->stream);
  EXPECT_EQ(tls->port, 5349);
  for (const auto *url :
       {"stun:", "stun:host:0", "stun:host:65536", "turn:[bad]", "turn:host?transport=tcpjunk",
        "turns:host?transport=udp", "turn:host/path", "turn:host:1:2", "stun:[]:1"}) {
    EXPECT_FALSE(parse_ice_url(String::from_utf8(url).unwrap())) << url;
  }
  auto addr = SocketAddr::parse("[fe80::1]:3478").unwrap();
  addr.as_v6().set_scope_id(17);
  auto native = to_native_address(addr);
  ASSERT_TRUE(native);
  EXPECT_EQ(from_native_address(*native).unwrap(), addr);
  sockaddr_storage storage;
  auto             len    = _::write_address(*native, storage);
  auto             parsed = _::read_address(reinterpret_cast<sockaddr *>(&storage), len);
  EXPECT_EQ(parsed.scope, 17u);
  EXPECT_EQ(reinterpret_cast<sockaddr_in6 *>(&storage)->sin6_scope_id, 17u);
  IceSignal malformed;
  malformed.ufrag = String::from_utf8("abcd\0x", 6).unwrap();
  EXPECT_FALSE(to_native(malformed));
}

TEST(IceTransportTest, PortStrategyIsOffByDefaultAndValidatedByTheBuilder) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           options = loopback();
  EXPECT_EQ(0u, options.ports.predicted);
  EXPECT_EQ(0u, options.ports.birthday);
  options.ports.birthday = 512;
  EXPECT_TRUE(IceTransport::builder().ice(options).build());
  options.ports.birthday = XRTC_ICE_BIRTHDAY_MAX + 1;
  EXPECT_FALSE(IceTransport::builder().ice(options).build());
  options.ports.birthday  = 0;
  options.ports.predicted = XRTC_ICE_PREDICTED_PORTS_MAX + 1;
  auto invalid            = IceTransport::builder().ice(options).build();
  ASSERT_FALSE(invalid);
  EXPECT_EQ(ErrorKind::InvalidArgument, invalid.unwrap_err().kind);
  options.ports.predicted = 1;
  options.policy          = IcePolicy::RelayOnly;
  options.servers.push(server("turn", 3478));
  EXPECT_FALSE(IceTransport::builder().ice(options).build());
}

struct IceLoop : xpp::test::Fixture {
  xpp::EventLoop loop;
  xpp::WaitScope scope{loop};
};

using Signals = xpp::Stream<Result<IceSignal>>;

void forward_host(Signals &from, const IceTransport &to, bool ipv6, SocketAddr &bound) {
  auto credentials = next(from);
  ASSERT_TRUE(credentials);
  ASSERT_EQ(credentials.unwrap().kind, IceSignal::Kind::Credentials);
  ASSERT_TRUE(to.apply_remote_signal(credentials.unwrap()));
  for (;;) {
    auto value = next(from);
    ASSERT_TRUE(value);
    auto &signal = value.unwrap();
    ASSERT_EQ(signal.kind, IceSignal::Kind::Candidate);
    auto &address = signal.candidate.address;
    if (address.is_ipv6() != ipv6) continue;
    ASSERT_EQ(signal.candidate.type, IceCandidateType::Host);
    ASSERT_GT(address.port(), 0u);
    EXPECT_TRUE(ipv6 ? address.as_v6().ip().is_loopback() : address.as_v4().ip().is_loopback());
    bound = address;
    ASSERT_TRUE(to.apply_remote_signal(signal));
    return;
  }
}

void through_end(Signals &signals) {
  for (;;) {
    auto signal = next(signals);
    ASSERT_TRUE(signal);
    if (signal.unwrap().kind == IceSignal::Kind::End) break;
    ASSERT_EQ(signal.unwrap().kind, IceSignal::Kind::Candidate);
  }
  EXPECT_FALSE(timeout(0, signals.next_result()).await());
}

void connect_pair(IceTransport &a, IceTransport &b, Signals &left, Signals &right, bool ipv6) {
  ASSERT_TRUE(a.gather(IceRole::Controlling));
  ASSERT_TRUE(b.gather(IceRole::Controlled));
  auto local  = SocketAddr::unspecified();
  auto remote = SocketAddr::unspecified();
  ASSERT_NO_FATAL_FAILURE(forward_host(left, b, ipv6, local));
  ASSERT_NO_FATAL_FAILURE(forward_host(right, a, ipv6, remote));
  auto connected = timeout(2000, xpp::all(a.connected(), b.connected(), a.connected())).await();
  ASSERT_TRUE(connected);
  ASSERT_TRUE(xpp::get<0>(connected.unwrap()));
  ASSERT_TRUE(xpp::get<1>(connected.unwrap()));
  ASSERT_TRUE(xpp::get<2>(connected.unwrap()));
  auto first  = a.stats();
  auto second = b.stats();
  ASSERT_TRUE(first.selected_path);
  ASSERT_TRUE(second.selected_path);
  EXPECT_EQ(first.selected_path.unwrap().local.address, local);
  EXPECT_EQ(first.selected_path.unwrap().remote.address, remote);
  EXPECT_EQ(second.selected_path.unwrap().local.address, remote);
  EXPECT_EQ(second.selected_path.unwrap().remote.address, local);
  EXPECT_EQ(first.state, IceState::Completed);
  EXPECT_EQ(second.state, IceState::Completed);
  ASSERT_NO_FATAL_FAILURE(through_end(left));
  ASSERT_NO_FATAL_FAILURE(through_end(right));
}

TEST_F(IceLoop, SilentStunDirectRoundTripCancellationAndRestart) {
  auto silent = UdpSocket::bind("127.0.0.1:0").await();
  ASSERT_TRUE(silent);
  auto options = loopback();
  options.servers.push(server("stun", silent->local_addr().unwrap().port()));
  options.gather_timeout_ms = 10000;
  Limits limits;
  limits.max_datagram_size = 2300;
  auto built               = IceTransport::builder().ice(options).limits(limits);
  auto first               = built.build();
  auto second              = built.build();
  ASSERT_TRUE(first);
  ASSERT_TRUE(second);
  auto a     = std::move(first).unwrap();
  auto b     = std::move(second).unwrap();
  auto left  = a.local_signals();
  auto right = b.local_signals();
  EXPECT_FALSE(timeout(0, a.connected()).await());
  EXPECT_FALSE(timeout(0, left.next_result()).await());
  ASSERT_NO_FATAL_FAILURE(connect_pair(a, b, left, right, false));

  auto inbound = b.datagrams();
  auto replies = a.datagrams();
  EXPECT_FALSE(timeout(0, inbound.next_result()).await());
  auto busy   = b.datagrams();
  auto denied = timeout(0, busy.next_result()).await();
  ASSERT_TRUE(denied);
  ASSERT_FALSE(denied.unwrap());
  EXPECT_EQ(denied.unwrap().unwrap_err().kind, ErrorKind::Busy);
  EXPECT_FALSE(next(busy));
  EXPECT_EQ(a.max_datagram_size(), limits.max_datagram_size);
  xpp::Vec<uint8_t> data;
  data.resize(limits.max_datagram_size, 0);
  for (size_t i = 0; i < data.len(); ++i)
    data[i] = static_cast<uint8_t>(i);
  data[0]     = 0x16;
  auto packet = Bytes::from(std::move(data));
  auto wake   = xpp::async<void>();
  auto notify = [](void *arg) { static_cast<xpp::PromiseResolver<void> *>(arg)->resolve(); };
  xpp::PromiseContext cx(xpp::PromiseWaker::create_with_wake_cb(notify, &wake.second));
  auto                pending = xpp::_::_extract_node(inbound.next_result());
  ASSERT_FALSE(pending->poll(cx));
  ASSERT_TRUE(a.try_send_datagram(packet));
  ASSERT_TRUE(timeout(1000, std::move(wake.first)).await());
  // Cancel after readiness but before polling the value.
  pending.reset();
  ASSERT_TRUE(a.try_send_datagram(Bytes{}));
  ASSERT_TRUE(b.try_send_datagram(Bytes::from("\x80\0", 2)));
  auto payload = next(inbound);
  auto empty   = next(inbound);
  auto reply   = next(replies);
  ASSERT_TRUE(payload && empty && reply);
  EXPECT_EQ(payload.unwrap(), packet);
  EXPECT_TRUE(empty.unwrap().empty());
  EXPECT_EQ(reply.unwrap(), Bytes::from("\x80\0", 2));
  auto too_large = a.try_send_datagram(Bytes::from(std::string(2301, 'x').data(), 2301));
  ASSERT_FALSE(too_large);
  EXPECT_EQ(too_large.unwrap_err().kind, ErrorKind::TooLarge);
  EXPECT_FALSE(timeout(0, inbound.next_result()).await());

  auto original = a.stats();
  ASSERT_NO_FATAL_FAILURE(connect_pair(a, b, left, right, false));
  EXPECT_EQ(original.generation, 1u);
  EXPECT_EQ(a.stats().selected_path.unwrap().generation, 2u);
  ASSERT_TRUE(a.try_send_datagram(Bytes::from("after restart")));
  auto restarted = next(inbound);
  ASSERT_TRUE(restarted);
  EXPECT_EQ(restarted.unwrap(), Bytes::from("after restart"));
  auto copy = a;
  copy.close();
  a.close();
  EXPECT_TRUE(a.closed().await());
  EXPECT_FALSE(next(left));
  EXPECT_FALSE(next(replies));
  EXPECT_EQ(a.stats().state, IceState::Closed);
  EXPECT_FALSE(a.try_send_datagram(packet));
  EXPECT_EQ(payload.unwrap(), packet);
}

#if X_SIMULATION
TEST(IceSimulation, VirtualInterfacesAndConsentLossReleaseSockets) {
  xpp::test::Simulation sim(731);
  auto                  left  = sim.node("left", 1);
  auto                  right = sim.node("right", 1);
  ASSERT_EQ(xErrno_Ok, sim.network().link(left, right).latency(5).status());
  auto build = [](IceRole role) {
    auto peer = IceTransport::builder().build().unwrap();
    EXPECT_TRUE(peer.gather(role));
    return peer;
  };
  auto a       = sim.run_until(left.spawn([&] { return build(IceRole::Controlling); }));
  auto b       = sim.run_until(right.spawn([&] { return build(IceRole::Controlled); }));
  auto offers  = a.local_signals();
  auto answers = b.local_signals();
  auto forward = [&](xpp::test::Node &from, Signals &signals, xpp::test::Node &to,
                     IceTransport &receiver) {
    for (size_t i = 0; i < 3; ++i) {
      auto got = sim.run_until(from.spawn([&] { return signals.next_result(); }));
      ASSERT_TRUE(got && got.unwrap());
      auto &item = got.unwrap().unwrap();
      if (i == 1) {
        ASSERT_EQ(IceSignal::Kind::Candidate, item.kind);
        EXPECT_EQ(item.candidate.address.ip().to_string(), from.ip());
      }
      ASSERT_TRUE(sim.run_until(to.spawn([&] { return receiver.apply_remote_signal(item); })));
    }
  };
  ASSERT_NO_FATAL_FAILURE(forward(left, offers, right, b));
  ASSERT_NO_FATAL_FAILURE(forward(right, answers, left, a));
  ASSERT_TRUE(sim.run_until(left.spawn([&] { return a.connected(); })));
  ASSERT_TRUE(sim.run_until(right.spawn([&] { return b.connected(); })));
  auto inbox = b.datagrams();
  auto wait  = right.spawn([&] { return inbox.next_result(); });
  ASSERT_TRUE(sim.run_until(left.spawn([&] { return a.try_send_datagram(Bytes::from("hello")); })));
  ASSERT_TRUE(sim.advance(4));
  EXPECT_FALSE(wait.is_finished());
  ASSERT_TRUE(sim.advance(1));
  ASSERT_TRUE(wait.is_finished());
  auto data = sim.run_until(wait);
  ASSERT_TRUE(data && data.unwrap());
  EXPECT_EQ(Bytes::from("hello"), data.unwrap().unwrap());
  ASSERT_TRUE(sim.advance(12500)) << sim.message();
  EXPECT_GT(a.stats().consent_requests, 0u);
  EXPECT_GT(a.stats().consent_responses, 0u);
  ASSERT_EQ(xErrno_Ok, sim.network().link(left, right).loss(1.0).status());
  ASSERT_TRUE(sim.advance(31500)) << sim.message();
  EXPECT_EQ(IceState::Failed, a.stats().state);
  EXPECT_EQ(1u, a.stats().last_consent_lost);
  left.spawn([&] { a.close(); });
  right.spawn([&] { b.close(); });
  ASSERT_TRUE(sim.run_until_idle());
  EXPECT_EQ(0u, sim.network().stats().sockets);
  EXPECT_EQ(0u, sim.stats().timers);
}
#endif

TEST_F(IceLoop, Ipv6LoopbackKeepsEmptyDatagramDistinctFromEof) {
  auto options = loopback(true);
  auto a       = IceTransport::builder().ice(options).build().unwrap();
  auto b       = IceTransport::builder().ice(options).build().unwrap();
  auto left    = a.local_signals();
  auto right   = b.local_signals();
  ASSERT_NO_FATAL_FAILURE(connect_pair(a, b, left, right, true));
  auto packets = a.datagrams();
  ASSERT_TRUE(b.try_send_datagram(Bytes{}));
  auto empty = next(packets);
  ASSERT_TRUE(empty);
  EXPECT_TRUE(empty.unwrap().empty());
  a.close();
  EXPECT_FALSE(next(packets));
}

TEST_F(IceLoop, StreamAndNextOwnLeaseButClosedIsOnlyAnObserver) {
  auto built = IceTransport::builder().ice(loopback()).build();
  ASSERT_TRUE(built);
  Option<IceTransport> handle  = std::move(built).unwrap();
  auto                 closed  = handle.unwrap().closed();
  auto                 pending = handle.unwrap().local_signals().next_result();
  ASSERT_TRUE(handle.unwrap().gather(IceRole::Controlled));
  handle   = xpp::none;
  auto got = timeout(1000, std::move(pending)).await();
  ASSERT_TRUE(got && got.unwrap() && got.unwrap().unwrap());
  EXPECT_EQ(got.unwrap().unwrap().unwrap().kind, IceSignal::Kind::Credentials);
  auto ended = timeout(1000, std::move(closed)).await();
  ASSERT_TRUE(ended);
  EXPECT_TRUE(ended.unwrap());
}

TEST_F(IceLoop, RejectsOtherLoopAndPostsLastDropToOwner) {
  Option<IceTransport> handle = IceTransport::builder().ice(loopback()).build().unwrap();
  auto                 closed = handle.unwrap().closed();
  {
    xpp::EventLoop other;
    xpp::WaitScope entered(other);
    auto           start = handle.unwrap().gather(IceRole::Controlled);
    ASSERT_FALSE(start);
    EXPECT_EQ(start.unwrap_err().kind, ErrorKind::WrongLoop);
    auto wait = handle.unwrap().connected().await();
    ASSERT_FALSE(wait);
    EXPECT_EQ(wait.unwrap_err().kind, ErrorKind::WrongLoop);
  }
  ASSERT_TRUE(handle.unwrap().gather(IceRole::Controlled));
  std::thread drop([&] { handle = xpp::none; });
  drop.join();
  auto ended = timeout(1000, std::move(closed)).await();
  ASSERT_TRUE(ended);
  EXPECT_TRUE(ended.unwrap());
}

TEST(IceTransportTest, ShutdownCancelsEscapedWaitAndRead) {
  Option<IceTransport> escaped;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    escaped = IceTransport::builder().ice(loopback()).build().unwrap();
    ASSERT_TRUE(escaped.unwrap().gather(IceRole::Controlled));
  }
  auto wait = escaped.unwrap().connected().into_result().await();
  auto read = escaped.unwrap().datagrams().next_result().into_result().await();
  EXPECT_FALSE(wait);
  EXPECT_FALSE(read);
}

// A loopback STUN/TURN fixture. Echo the transaction ID and return the
// address attributes and lifetime appropriate to the selected method.
Bytes mapped_reply(const uint8_t *request, uint16_t port, bool relay) {
  uint8_t response[52] = {};
  response[0]          = 1;
  response[1]          = relay ? 3 : 1;
  response[3]          = relay ? 32 : 12;
  std::memcpy(response + 4, request + 4, 16);
  response[21]            = relay ? 0x16 : 0x20;
  response[23]            = 8;
  response[25]            = 1;
  response[26]            = static_cast<uint8_t>(port >> 8) ^ request[4];
  response[27]            = static_cast<uint8_t>(port) ^ request[5];
  const uint8_t address[] = {127, 0, 0, 1};
  for (size_t i = 0; i < sizeof(address); ++i)
    response[28 + i] = address[i] ^ request[4 + i];
  if (!relay) return Bytes::from(response, 32);
  // An Allocate success has both address attributes and a nonzero lifetime.
  std::memcpy(response + 32, response + 20, 12);
  response[33] = 0x20;
  response[43] ^= 1;
  response[45] = 0x0d;
  response[47] = 4;
  response[50] = 2;
  response[51] = 88;
  return Bytes::from(response, sizeof(response));
}

TEST_F(IceLoop, StunPublishesMappingWhileAnotherServerIsSilent) {
  auto ready   = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  auto silent  = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  auto options = loopback();
  options.servers.push(server("stun", silent.local_addr().unwrap().port()));
  auto port = ready.local_addr().unwrap().port();
  options.servers.push(server("stun", port));
  auto peer    = IceTransport::builder().ice(options).build().unwrap();
  auto signals = peer.local_signals();
  ASSERT_TRUE(peer.gather(IceRole::Controlling));
  uint8_t packet[512];
  auto    received = timeout(1000, ready.recv_from(packet, sizeof(packet))).await();
  ASSERT_TRUE(received && received.unwrap());
  auto &request = received.unwrap().unwrap();
  ASSERT_GE(request.first, 20u);
  ASSERT_EQ(packet[1], 1);
  auto response = mapped_reply(packet, port, false);
  ASSERT_TRUE(ready.send_to(response.data(), response.size(), request.second).await());
  auto first  = next(signals);
  auto host   = next(signals);
  auto mapped = next(signals);
  ASSERT_TRUE(first && host && mapped);
  EXPECT_EQ(first.unwrap().kind, IceSignal::Kind::Credentials);
  EXPECT_EQ(host.unwrap().candidate.address, request.second);
  EXPECT_EQ(mapped.unwrap().candidate.type, IceCandidateType::ServerReflexive);
  EXPECT_EQ(mapped.unwrap().candidate.address, ready.local_addr().unwrap());
  EXPECT_EQ(mapped.unwrap().candidate.related, request.second);
  EXPECT_EQ(peer.stats().mappings, 1u);
  EXPECT_FALSE(peer.stats().gathering_done);
  peer.close();
}

TEST_F(IceLoop, OneStunObservationOnlyPublishesTheRealMapping) {
  auto       stun    = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  auto       options = loopback();
  const auto mapped  = stun.local_addr().unwrap();
  options.servers.push(server("stun", mapped.port()));
  options.ports.predicted = XRTC_ICE_PREDICTED_PORTS_MAX;
  options.ports.birthday  = XRTC_ICE_BIRTHDAY_MAX;
  auto peer               = IceTransport::builder().ice(options).build().unwrap();
  auto signals            = peer.local_signals();
  ASSERT_TRUE(peer.gather(IceRole::Controlled));
  uint8_t packet[512];
  auto    received = timeout(1000, stun.recv_from(packet, sizeof(packet))).await();
  ASSERT_TRUE(received && received.unwrap());
  const auto &request = received.unwrap().unwrap();
  ASSERT_GE(request.first, 20u);
  auto reply = mapped_reply(packet, mapped.port(), false);
  ASSERT_TRUE(stun.send_to(reply.data(), reply.size(), request.second).await());
  auto credentials = next(signals);
  auto host        = next(signals);
  auto observed    = next(signals);
  ASSERT_TRUE(credentials && host && observed);
  EXPECT_EQ(IceSignal::Kind::Credentials, credentials.unwrap().kind);
  EXPECT_EQ(IceCandidateType::Host, host.unwrap().candidate.type);
  EXPECT_EQ(IceCandidateType::ServerReflexive, observed.unwrap().candidate.type);
  EXPECT_EQ(mapped, observed.unwrap().candidate.address);
  auto end = next(signals);
  ASSERT_TRUE(end);
  EXPECT_EQ(IceSignal::Kind::End, end.unwrap().kind);
  EXPECT_EQ(2u, peer.stats().local_candidates);
  peer.close();
}

TEST(IceTransportTest, PortPredictionsRoundTripWithTheSupportingMapping) {
  IceSignal signal;
  signal.kind          = IceSignal::Kind::Candidate;
  auto &candidate      = signal.candidate;
  candidate.type       = IceCandidateType::PredictedPort;
  candidate.address    = SocketAddr::parse("192.0.2.1:41002").unwrap();
  candidate.related    = SocketAddr::parse("192.0.2.1:41001").unwrap();
  candidate.priority   = 1;
  candidate.foundation = String::from_utf8("port").unwrap();
  EXPECT_FALSE(to_native(signal));
  candidate.has_related = true;
  auto native           = to_native(signal);
  ASSERT_TRUE(native);
  auto roundtrip = from_native(native.unwrap());
  ASSERT_TRUE(roundtrip);
  EXPECT_EQ(candidate.type, roundtrip->candidate.type);
  EXPECT_EQ(candidate.address, roundtrip->candidate.address);
  EXPECT_EQ(candidate.related, roundtrip->candidate.related);
}

TEST(IceTransportTest, BirthdayPortBoundsApplyInBothSignalDirections) {
  IceSignal signal;
  signal.kind   = IceSignal::Kind::Birthday;
  auto &offer   = signal.birthday;
  offer.address = SocketAddr::parse("192.0.2.1:41000").unwrap();
  offer.mapping = IceMapping::Varies;
  offer.limit   = 2;
  offer.ports.push(1024);
  offer.ports.push(65535);
  auto native = to_native(signal);
  ASSERT_TRUE(native);
  auto roundtrip = from_native(native.unwrap());
  ASSERT_TRUE(roundtrip);
  ASSERT_EQ(2u, roundtrip->birthday.ports.len());
  EXPECT_EQ(1024u, roundtrip->birthday.ports[0]);
  EXPECT_EQ(65535u, roundtrip->birthday.ports[1]);
  for (uint16_t bad : {0, 1023, 41000, 65535}) {
    offer.ports[0]            = bad;
    native->birthday.ports[0] = bad;
    EXPECT_FALSE(to_native(signal));
    EXPECT_FALSE(from_native(native.unwrap()));
  }
}

#if X_SIMULATION
TEST(IceSimulation, BirthdayBindsDistinctSocketsOnlyAfterAgreementAndClosesThemAll) {
  xpp::test::Simulation sim(412);
  auto                  client = sim.node("client");
  auto                  first  = sim.node("first");
  auto                  second = sim.node("second");
  auto                  remote = sim.node("remote");
  auto one  = sim.run_until(first.spawn([] { return UdpSocket::bind("first:3478"); }));
  auto two  = sim.run_until(second.spawn([] { return UdpSocket::bind("second:3478"); }));
  auto sink = sim.run_until(remote.spawn([] { return UdpSocket::bind("remote:42000"); }));
  ASSERT_TRUE(one && two && sink);
  auto target = sink->local_addr().unwrap();
  auto peer   = sim.run_until(client.spawn([] {
    IceServer servers;
    servers.urls.push(String::from_utf8("stun:first:3478").unwrap());
    servers.urls.push(String::from_utf8("stun:second:3478").unwrap());
    IceOptions options;
    options.servers.push(std::move(servers));
    options.ports.birthday = 512;
    return IceTransport::builder().ice(std::move(options)).build();
  }));
  ASSERT_TRUE(peer);
  ASSERT_TRUE(sim.run_until(client.spawn([&] { return peer->gather(IceRole::Controlled); })));
  auto reply = [&](xpp::test::Node &node, UdpSocket &server, uint16_t port) {
    uint8_t packet[512];
    auto    request =
      sim.run_until(node.spawn([&] { return server.recv_from(packet, sizeof(packet)); }));
    ASSERT_TRUE(request);
    ASSERT_GE(request->first, 20u);
    auto bytes = mapped_reply(packet, port, false);
    ASSERT_TRUE(sim.run_until(
      node.spawn([&] { return server.send_to(bytes.data(), bytes.size(), request->second); })));
  };
  ASSERT_NO_FATAL_FAILURE(reply(first, *one, 41000));
  ASSERT_NO_FATAL_FAILURE(reply(second, *two, 41100));
  auto signals  = peer->local_signals();
  bool proposed = false;
  for (unsigned i = 0; i < 6; ++i) {
    auto next = sim.run_until(client.spawn([&] { return signals.next_result(); }));
    ASSERT_TRUE(next && next.unwrap());
    const auto &item = next.unwrap().unwrap();
    if (item.kind == IceSignal::Kind::Birthday) {
      proposed = true;
      EXPECT_EQ(IceMapping::Varies, item.birthday.mapping);
      EXPECT_EQ(512u, item.birthday.limit);
      ASSERT_EQ(XRTC_ICE_BIRTHDAY_INLINE_MAX, item.birthday.ports.len());
      auto native = to_native(item);
      ASSERT_TRUE(native);
      auto decoded = from_native(native.unwrap());
      ASSERT_TRUE(decoded);
      EXPECT_EQ(item.birthday.limit, decoded->birthday.limit);
      ASSERT_EQ(item.birthday.ports.len(), decoded->birthday.ports.len());
      for (size_t j = 0; j < item.birthday.ports.len(); ++j)
        EXPECT_EQ(item.birthday.ports[j], decoded->birthday.ports[j]);
    }
    if (i == 5) EXPECT_EQ(IceSignal::Kind::End, item.kind);
  }
  ASSERT_TRUE(proposed);
  EXPECT_EQ(4u, sim.network().stats().sockets);

  IceSignal signal;
  signal.ufrag    = String::from_utf8("peer").unwrap();
  signal.kind     = IceSignal::Kind::Credentials;
  signal.password = String::from_utf8("abcdefghijklmnopqrstuvwx").unwrap();
  auto apply      = [&] {
    return sim.run_until(client.spawn([&] { return peer->apply_remote_signal(signal); }));
  };
  ASSERT_TRUE(apply());
  signal.kind                 = IceSignal::Kind::Candidate;
  signal.candidate.type       = IceCandidateType::ServerReflexive;
  signal.candidate.address    = target;
  signal.candidate.priority   = 1234;
  signal.candidate.foundation = String::from_utf8("one").unwrap();
  ASSERT_TRUE(apply());
  signal.kind             = IceSignal::Kind::Birthday;
  signal.birthday.address = target;
  signal.birthday.mapping = IceMapping::Consistent;
  signal.birthday.limit   = 512;
  ASSERT_TRUE(apply());
  ASSERT_TRUE(sim.advance(100));
  EXPECT_EQ(4u, sim.network().stats().sockets);
  signal.kind = IceSignal::Kind::End;
  ASSERT_TRUE(apply());
  ASSERT_TRUE(sim.advance(200)) << sim.message();
  EXPECT_EQ(8u, sim.network().stats().sockets);
  EXPECT_EQ(5u, peer->stats().pairs);
  EXPECT_LE(peer->stats().checks_sent, 6u);
  EXPECT_EQ(0u, peer->stats().gather_errors);
  // Drain the paced checks after the round, including retransmissions
  // from the original socket. Each added socket submits one datagram.
  ASSERT_TRUE(sim.advance(30000)) << sim.message();
  auto stats = peer->stats();
  EXPECT_EQ(516u, sim.network().stats().sockets);
  EXPECT_EQ(513u, stats.pairs);
  EXPECT_EQ(0u, stats.gather_errors);
  ASSERT_EQ(513u, stats.checks_sent - stats.retransmissions);
  std::vector<uint16_t> ports;
  for (unsigned i = 0; i < stats.checks_sent; ++i) {
    uint8_t packet[512];
    auto    result =
      sim.run_until(remote.spawn([&] { return sink->try_recv_from(packet, sizeof(packet)); }));
    ASSERT_TRUE(result.first >= 20 && result.second);
    EXPECT_EQ(result.second.unwrap().ip().to_string(), client.ip());
    ports.push_back(result.second.unwrap().port());
  }
  std::sort(ports.begin(), ports.end());
  EXPECT_EQ(513, std::unique(ports.begin(), ports.end()) - ports.begin());
  client.spawn([&] { peer->close(); });
  first.spawn([&] { one->close(); });
  second.spawn([&] { two->close(); });
  remote.spawn([&] { sink->close(); });
  ASSERT_TRUE(sim.run_until_idle()) << sim.message();
  EXPECT_EQ(0u, sim.network().stats().sockets);
  EXPECT_EQ(0u, sim.stats().timers);
}
#endif

void check_relay(Signals &signals, uint16_t port) {
  auto credentials = next(signals);
  auto relay       = next(signals);
  auto end         = next(signals);
  ASSERT_TRUE(credentials && relay && end);
  EXPECT_EQ(credentials.unwrap().kind, IceSignal::Kind::Credentials);
  EXPECT_EQ(relay.unwrap().kind, IceSignal::Kind::Candidate);
  auto &candidate = relay.unwrap().candidate;
  EXPECT_EQ(candidate.type, IceCandidateType::Relay);
  EXPECT_EQ(candidate.address.port(), port);
  ASSERT_TRUE(candidate.has_related);
  EXPECT_EQ(candidate.related.port(), 9u);
  EXPECT_TRUE(candidate.related.as_v4().ip().is_unspecified());
  EXPECT_TRUE(to_native(relay.unwrap()));
  EXPECT_EQ(end.unwrap().kind, IceSignal::Kind::End);
}

TEST_F(IceLoop, UdpTurnAllocatesAndReleasesDedicatedEndpoint) {
  auto local     = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  auto port      = local.local_addr().unwrap().port();
  auto options   = loopback();
  options.policy = IcePolicy::RelayOnly;
  options.servers.push(server("turn", port));
  auto peer    = IceTransport::builder().ice(options).build().unwrap();
  auto signals = peer.local_signals();
  ASSERT_TRUE(peer.gather(IceRole::Controlling));
  uint8_t packet[512];
  auto    received = timeout(1000, local.recv_from(packet, sizeof(packet))).await();
  ASSERT_TRUE(received && received.unwrap());
  auto &request = received.unwrap().unwrap();
  ASSERT_GE(request.first, 20u);
  ASSERT_EQ(packet[1], 3);
  auto response = mapped_reply(packet, port, true);
  ASSERT_TRUE(local.send_to(response.data(), response.size(), request.second).await());
  ASSERT_NO_FATAL_FAILURE(check_relay(signals, port));
  peer.close();
  auto release = timeout(1000, local.recv_from(packet, sizeof(packet))).await();
  ASSERT_TRUE(release && release.unwrap());
  EXPECT_EQ(release.unwrap().unwrap().second, request.second);
  ASSERT_GE(release.unwrap().unwrap().first, 28u);
  EXPECT_EQ(packet[1], 4);
  EXPECT_EQ(packet[21], 0x0d);
  EXPECT_EQ(std::memcmp(packet + 24, "\0\0\0\0", 4), 0);
  auto reused = UdpSocket::bind(request.second).await();
  EXPECT_TRUE(reused);
}

void read_frame(xpp::net::TcpStream &stream, uint8_t (&data)[512]) {
  size_t count = 0;
  size_t total = 20;
  while (count < total) {
    auto n = timeout(1000, stream.read(data + count, total - count)).await();
    ASSERT_TRUE(n && n.unwrap());
    ASSERT_GT(n.unwrap().unwrap(), 0u);
    count += n.unwrap().unwrap();
    if (count == 20) total += (data[2] << 8) + data[3];
    ASSERT_LE(total, sizeof(data));
  }
}

TEST_F(IceLoop, TcpTurnConsumesSplitResponseAndSendsFinalRefresh) {
  auto listener  = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto port      = listener.local_addr().unwrap().port();
  auto options   = loopback();
  options.policy = IcePolicy::RelayOnly;
  options.servers.push(server("turn", port, "?transport=tcp"));
  auto peer    = IceTransport::builder().ice(options).build().unwrap();
  auto signals = peer.local_signals();
  ASSERT_TRUE(peer.gather(IceRole::Controlling));
  auto accepted = timeout(1000, listener.accept()).await();
  ASSERT_TRUE(accepted && accepted.unwrap());
  auto   &stream = accepted.unwrap().unwrap().first;
  uint8_t packet[512];
  ASSERT_NO_FATAL_FAILURE(read_frame(stream, packet));
  ASSERT_EQ(packet[1], 3);
  auto response = mapped_reply(packet, port, true);
  ASSERT_EQ(stream.write(response.data(), 7).await().unwrap(), 7u);
  loop.run(xpp::RunMode::NoWait);
  const size_t tail = response.size() - 7;
  ASSERT_EQ(stream.write(response.data() + 7, tail).await().unwrap(), tail);
  ASSERT_NO_FATAL_FAILURE(check_relay(signals, port));
  peer.close();
  ASSERT_NO_FATAL_FAILURE(read_frame(stream, packet));
  EXPECT_EQ(packet[1], 4);
  auto eof = timeout(1000, stream.read(packet, sizeof(packet))).await();
  ASSERT_TRUE(eof && eof.unwrap());
  EXPECT_EQ(eof.unwrap().unwrap(), 0u);
  // The client has sent FIN. A TURN server can still have its Refresh
  // response and a TLS close alert to send before closing its own direction.
  EXPECT_FALSE(timeout(0, peer.closed()).await());
  packet[0] = 1;
  packet[2] = packet[3] = 0;
  auto reply            = stream.write(packet, 20).await();
  ASSERT_TRUE(reply);
  EXPECT_EQ(20u, reply.unwrap());
  stream.close();
  auto closed = timeout(1000, peer.closed()).await();
  ASSERT_TRUE(closed && closed.unwrap());
}

TEST_F(IceLoop, FailedGatherDeliversTailThenErrorOnceAndEof) {
  auto silent               = UdpSocket::bind("127.0.0.1:0").await().unwrap();
  auto options              = loopback();
  options.policy            = IcePolicy::RelayOnly;
  options.gather_timeout_ms = 40;
  options.servers.push(server("turn", silent.local_addr().unwrap().port()));
  auto peer    = IceTransport::builder().ice(options).build().unwrap();
  auto signals = peer.local_signals();
  ASSERT_TRUE(peer.gather(IceRole::Controlling));
  auto failed = timeout(1500, peer.connected()).await();
  ASSERT_TRUE(failed);
  ASSERT_FALSE(failed.unwrap());
  EXPECT_EQ(failed.unwrap().unwrap_err().kind, ErrorKind::Timeout);
  EXPECT_EQ(failed.unwrap().unwrap_err().generation, 1u);
  auto credentials = next(signals);
  auto end         = next(signals);
  ASSERT_TRUE(credentials && end);
  EXPECT_EQ(credentials.unwrap().kind, IceSignal::Kind::Credentials);
  EXPECT_EQ(end.unwrap().kind, IceSignal::Kind::End);
  auto error = signals.next_result().await();
  ASSERT_FALSE(error);
  EXPECT_EQ(error.unwrap_err().kind, ErrorKind::Timeout);
  EXPECT_FALSE(next(signals));
  EXPECT_EQ(peer.stats().state, IceState::Failed);
  EXPECT_FALSE(peer.closed().await());
}

TEST_F(IceLoop, PartialStreamWritesKeepTheBorrowedFrameUntilFullySent) {
  auto listener = xpp::net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  auto options  = loopback();
  options.servers.push(server("turn", listener.local_addr().unwrap().port(), "?transport=tcp"));
  auto urls      = _::servers(options).unwrap();
  auto connected = xpp::async<void>();
  auto notify    = [](void *arg) { static_cast<xpp::PromiseResolver<void> *>(arg)->resolve(); };
  auto job       = xpp::Arc<_::GatherRequest>::make(&urls[0], notify, &connected.second);
  job->start(job, options);
  auto accepted = timeout(1500, xpp::all(listener.accept(), std::move(connected.first))).await();
  if (!accepted) job->cancel();
  ASSERT_TRUE(accepted);
  ASSERT_EQ(job->status, xErrno_Ok);
  auto &client = xpp::get<0>(accepted.unwrap());
  ASSERT_TRUE(client);
  auto       &receiver = client->first;
  _::Endpoint endpoint(1, 1);
  auto        flush = [](xSocket, xEventMask mask, void *arg) {
    auto &ep = *static_cast<_::Endpoint *>(arg);
    if (mask & ep.write_mask) ep.failed = !ep.flush();
  };
  auto conn       = job->connection;
  job->connection = nullptr;
  ASSERT_TRUE(endpoint.adopt(conn, flush, &endpoint));
  int capacity = 8192;
  ASSERT_EQ(
    xNetSetSockOpt(xSocketFd(endpoint.socket), SOL_SOCKET, SO_SNDBUF, &capacity, sizeof(capacity)),
    0);
  ASSERT_EQ(xNetSetSockOpt(receiver.fd(), SOL_SOCKET, SO_RCVBUF, &capacity, sizeof(capacity)), 0);
  xpp::Vec<uint8_t> data;
  data.resize(61440, 0);
  xRtcIceWrite packet = {};
  packet.data         = data.data();
  packet.size         = data.len();
  unsigned count      = 0;
  while (!endpoint.write_mask && count < 128) {
    std::memset(data.data(), ++count, data.len());
    ASSERT_EQ(endpoint.submit(packet), xErrno_Ok);
  }
  ASSERT_TRUE(endpoint.write_mask);
  std::memset(data.data(), 0, data.len());
  ASSERT_EQ(endpoint.submit(packet), xErrno_Again);
  for (unsigned i = 1; i <= count; ++i) {
    size_t offset = 0;
    while (offset < data.len()) {
      auto n = timeout(1500, receiver.read(data.data() + offset, data.len() - offset)).await();
      ASSERT_TRUE(n && n.unwrap() && n.unwrap().unwrap());
      offset += n.unwrap().unwrap();
    }
    for (auto byte : data)
      ASSERT_EQ(byte, i);
  }
  EXPECT_FALSE(endpoint.failed);
  EXPECT_EQ(endpoint.write_mask, 0);
}

TEST_F(IceLoop, OneDatagramSlotDoesNotRestrictSignaling) {
  Limits limits;
  limits.max_incoming_messages = 1;
  auto config                  = IceTransport::builder().ice(loopback()).limits(limits);
  auto a                       = config.build().unwrap();
  auto b                       = config.build().unwrap();
  auto left                    = a.local_signals();
  auto right                   = b.local_signals();
  ASSERT_NO_FATAL_FAILURE(connect_pair(a, b, left, right, false));
  auto data = b.datagrams();
  ASSERT_TRUE(a.try_send_datagram(Bytes::from("one")));
  auto received = next(data);
  ASSERT_TRUE(received);
  EXPECT_EQ(Bytes::from("one"), received.unwrap());
}

TEST_F(IceLoop, SignalOverflowClosesWithoutDroppingTheFront) {
  Limits limits;
  limits.max_signals = 1;
  auto peer          = IceTransport::builder().ice(loopback()).limits(limits).build().unwrap();
  auto signals       = peer.local_signals();
  ASSERT_TRUE(peer.gather(IceRole::Controlled));
  auto result = timeout(1000, peer.closed()).await();
  ASSERT_TRUE(result && !result.unwrap());
  EXPECT_EQ(result.unwrap().unwrap_err().kind, ErrorKind::QueueFull);
  auto credentials = next(signals);
  ASSERT_TRUE(credentials);
  EXPECT_EQ(credentials.unwrap().kind, IceSignal::Kind::Credentials);
  auto failure = signals.next_result().await();
  ASSERT_FALSE(failure);
  EXPECT_EQ(failure.unwrap_err().kind, ErrorKind::QueueFull);
  EXPECT_FALSE(next(signals));
}

} // namespace
