/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/rtc.h>
#include <xpp/string.h>

#if X_TRACING
#include <x/base/trace_private.h>
#include <x/trace/flight_recorder.h>
#endif

namespace {
using namespace xpp::rtc;
using xpp::Bytes;
using xpp::Option;
using xpp::String;
using xpp::timeout;
using Signals = xpp::Stream<Result<Signal>>;

PeerConnection::Builder builder(SignalingMode mode = SignalingMode::Trickle) {
  IceOptions options;
  options.loopback_only = true;
  options.enable_ipv6   = false;
  return PeerConnection::builder().ice(std::move(options)).signaling(mode);
}

template <class T> Option<T> next(xpp::Stream<Result<T>> &stream) {
  auto item = timeout(2000, stream.next_result()).await();
  if (!item || !item.unwrap()) {
    if (item)
      ADD_FAILURE() << "Stream error: " << static_cast<int>(item.unwrap().unwrap_err().kind);
    else
      ADD_FAILURE() << "Stream timeout";
    return xpp::none;
  }
  return std::move(item).unwrap().unwrap();
}

void forward(Signals &signals, PeerConnection &to, Signal::Kind description,
             bool complete = false) {
  auto first = next(signals);
  ASSERT_TRUE(first);
  ASSERT_EQ(first.unwrap().kind(), description);
  ASSERT_TRUE(to.apply_remote_signal(first.unwrap()));
  if (description == Signal::Kind::Offer) {
    EXPECT_EQ(to.state().signaling, SignalingState::HaveRemoteOffer);
    auto answer = to.create_answer();
    ASSERT_TRUE(answer);
    EXPECT_EQ(answer->negotiation, first.unwrap().negotiation());
    ASSERT_TRUE(to.set_local_description(answer.unwrap()));
  }
  if (complete) {
    EXPECT_TRUE(first.unwrap().sdp().find("a=end-of-candidates"));
    return;
  }
  bool candidate = false;
  for (;;) {
    auto item = next(signals);
    ASSERT_TRUE(item);
    const auto &signal = item.unwrap();
    EXPECT_EQ(signal.negotiation(), first.unwrap().negotiation());
    EXPECT_EQ(signal.username_fragment(), first.unwrap().username_fragment());
    ASSERT_TRUE(to.apply_remote_signal(signal));
    if (signal.kind() == Signal::Kind::EndOfCandidates) break;
    EXPECT_EQ(signal.kind(), Signal::Kind::Candidate);
    EXPECT_TRUE(signal.candidate().starts_with("candidate:"));
    candidate = true;
  }
  EXPECT_TRUE(candidate);
}

void exchange(PeerConnection &a, PeerConnection &b, Signals &left, Signals &right,
              bool complete = false) {
  ASSERT_TRUE(a.set_local_description());
  ASSERT_NO_FATAL_FAILURE(forward(left, b, Signal::Kind::Offer, complete));
  ASSERT_NO_FATAL_FAILURE(forward(right, a, Signal::Kind::Answer, complete));
}

struct PeerLoop : testing::Test {
  xpp::EventLoop loop;
  xpp::WaitScope scope{loop};
};

TEST(PeerConnectionTest, InvalidConfigurationAndEscapedWait) {
  auto outside = PeerConnection::builder().build();
  ASSERT_FALSE(outside);
  EXPECT_EQ(outside.unwrap_err().kind, ErrorKind::WrongLoop);
  Option<PeerConnection> peer;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    Limits         limits;
    limits.max_pending_messages = 0;
    EXPECT_FALSE(builder().limits(limits).build());
    IceOptions options;
    options.policy = IcePolicy::RelayOnly;
    EXPECT_FALSE(PeerConnection::builder().ice(options).build());
    peer = builder().build().unwrap();
    ASSERT_TRUE(peer.unwrap().create_data_channel("pending"));
    ASSERT_TRUE(peer.unwrap().set_local_description());
  }
  EXPECT_FALSE(peer.unwrap().connected().into_result().await());
  EXPECT_FALSE(peer.unwrap().local_signals().next_result().into_result().await());
}

TEST_F(PeerLoop, PortStrategyUsesTheSameIceLimitsForDataChannels) {
  IceOptions options;
  options.loopback_only   = true;
  options.ports.predicted = XRTC_ICE_PREDICTED_PORTS_MAX;
  options.ports.birthday  = XRTC_ICE_BIRTHDAY_MAX;
  EXPECT_TRUE(PeerConnection::builder().ice(options).build());
  ++options.ports.birthday;
  EXPECT_FALSE(PeerConnection::builder().ice(options).build());
  options.ports.birthday = 0;
  ++options.ports.predicted;
  auto invalid = PeerConnection::builder().ice(options).build();
  ASSERT_FALSE(invalid);
  EXPECT_EQ(ErrorKind::InvalidArgument, invalid.unwrap_err().kind);
}

TEST_F(PeerLoop, TrickleFirstMessageCancellationAndLargeEcho) {
  auto a        = builder().build().unwrap();
  auto b        = builder().build().unwrap();
  auto left     = a.local_signals();
  auto right    = b.local_signals();
  auto incoming = b.incoming_channels();
  auto changes  = a.states();
  auto initial  = changes.next().await();
  ASSERT_TRUE(initial);
  EXPECT_EQ(initial.unwrap().connection, ConnectionState::New);
  EXPECT_FALSE(a.set_local_description());
  auto files = a.create_data_channel("files").unwrap();
  EXPECT_TRUE(a.state().negotiation_needed);
  EXPECT_FALSE(files.stream_id());
  EXPECT_FALSE(timeout(0, files.opened()).await());
  EXPECT_FALSE(timeout(0, files.writable(1)).await());
  EXPECT_FALSE(timeout(0, files.send(Message::text("cancelled"))).await());
  EXPECT_EQ(a.stats().pending_send_messages, 0u);
  auto first = Message::text("first");
  EXPECT_EQ(files.try_send(first).unwrap_err().kind, ErrorKind::Again);
  auto offer = a.create_offer().unwrap();
  EXPECT_EQ(offer.sdp, a.create_offer().unwrap().sdp);
  EXPECT_FALSE(b.set_local_description(offer));
  EXPECT_EQ(a.state().generation, 0u);
  ASSERT_TRUE(a.set_local_description(offer));
  ASSERT_NO_FATAL_FAILURE(forward(left, b, Signal::Kind::Offer));
  ASSERT_NO_FATAL_FAILURE(forward(right, a, Signal::Kind::Answer));
  auto connected =
    timeout(3000, xpp::all(files.opened(), files.opened(), a.connected(), b.connected())).await();
  ASSERT_TRUE(connected);
  ASSERT_TRUE(xpp::get<0>(connected.unwrap()));
  ASSERT_TRUE(xpp::get<1>(connected.unwrap()));
  ASSERT_TRUE(xpp::get<2>(connected.unwrap()));
  ASSERT_TRUE(xpp::get<3>(connected.unwrap()));
  ASSERT_TRUE(files.stream_id());
  EXPECT_EQ(files.stream_id().unwrap() % 2, 1);
  ASSERT_TRUE(files.try_send(first));
  ASSERT_TRUE(files.send(Message::text("")).await());
  ASSERT_TRUE(files.send(Message::binary({})).await());
  auto remote = next(incoming);
  ASSERT_TRUE(remote);
  auto other = remote.unwrap();
  EXPECT_EQ(other.label(), "files");
  auto messages = other.messages();
  auto first_in = next(messages);
  ASSERT_TRUE(first_in);
  EXPECT_EQ(first_in.unwrap().data(), first.data());
  EXPECT_TRUE(first_in.unwrap().is_text());
  auto empty  = next(messages);
  auto binary = next(messages);
  ASSERT_TRUE(empty && binary);
  EXPECT_TRUE(empty.unwrap().is_text());
  EXPECT_TRUE(empty.unwrap().data().empty());
  EXPECT_FALSE(binary.unwrap().is_text());
  EXPECT_TRUE(binary.unwrap().data().empty());
  EXPECT_FALSE(timeout(0, messages.next_result()).await());
  auto duplicate = other.messages();
  auto denied    = duplicate.next_result().await();
  ASSERT_FALSE(denied);
  EXPECT_EQ(denied.unwrap_err().kind, ErrorKind::Busy);
  EXPECT_FALSE(next(duplicate));
  auto wake   = xpp::async<void>();
  auto notify = [](void *arg) { static_cast<xpp::PromiseResolver<void> *>(arg)->resolve(); };
  xpp::PromiseContext cx(xpp::PromiseWaker::create_with_wake_cb(notify, &wake.second));
  auto                pending = xpp::_::_extract_node(messages.next_result());
  ASSERT_FALSE(pending->poll(cx));
  std::string payload(256 * 1024, 'x');
  payload[0]     = 0;
  payload[32768] = 42;
  auto large     = Message::binary(Bytes::from(payload.data(), payload.size()));
  ASSERT_TRUE(files.try_send(large));
  ASSERT_TRUE(timeout(3000, std::move(wake.first)).await());
  pending.reset();
  auto received = next(messages);
  ASSERT_TRUE(received);
  EXPECT_EQ(received.unwrap().data(), large.data());
  ASSERT_TRUE(other.send(std::move(received).unwrap()).await());
  auto replies = files.messages();
  auto echo    = next(replies);
  ASSERT_TRUE(echo);
  EXPECT_EQ(echo.unwrap().data(), large.data());
  auto current = changes.next().await();
  ASSERT_TRUE(current);
  EXPECT_GT(current.unwrap().version, initial.unwrap().version);
  EXPECT_EQ(current.unwrap().connection, ConnectionState::Connected);
  ASSERT_TRUE(current.unwrap().selected_path);
  EXPECT_EQ(current.unwrap().selected_path.unwrap().local.address,
            b.state().selected_path.unwrap().remote.address);
  EXPECT_FALSE(timeout(0, changes.next()).await());
  a.close();
  ASSERT_TRUE(a.closed().await());
  auto last = changes.next().await();
  ASSERT_TRUE(last);
  EXPECT_EQ(last.unwrap().connection, ConnectionState::Closed);
  EXPECT_FALSE(changes.next().await());
  EXPECT_FALSE(next(left));
  EXPECT_FALSE(next(replies));
  b.close();
}

TEST_F(PeerLoop, CompleteSdpAndOrderedWakeAfterCancellation) {
  Limits limits;
  limits.max_buffered_bytes    = 4;
  limits.max_pending_messages  = 2;
  limits.max_pending_bytes     = 8;
  limits.max_incoming_messages = 1;
  auto config                  = builder(SignalingMode::Complete).limits(limits);
  auto a                       = config.build().unwrap();
  auto b                       = config.build().unwrap();
  auto left                    = a.local_signals();
  auto right                   = b.local_signals();
  auto local                   = a.create_data_channel("small").unwrap();
  auto incoming                = b.incoming_channels();
  auto first                   = xpp::_::_extract_node(local.send(Message::text("drop")));
  auto second                  = xpp::_::_extract_node(local.send(Message::text("keep")));
  auto wake                    = xpp::async<void>();
  auto notify = [](void *arg) { static_cast<xpp::PromiseResolver<void> *>(arg)->resolve(); };
  xpp::PromiseContext cx(xpp::PromiseWaker::create_with_wake_cb(notify, &wake.second));
  EXPECT_FALSE(first->poll(cx));
  EXPECT_FALSE(second->poll(cx));
  EXPECT_EQ(a.stats().pending_send_bytes, 8u);
  auto full = local.send(Message::text("x")).await();
  ASSERT_FALSE(full);
  EXPECT_EQ(full.unwrap_err().kind, ErrorKind::QueueFull);
  first.reset();
  EXPECT_EQ(a.stats().pending_send_bytes, 4u);
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right, true));
  ASSERT_TRUE(timeout(3000, std::move(wake.first)).await());
  auto remote = next(incoming);
  ASSERT_TRUE(remote);
  auto messages = remote.unwrap().messages();
  auto retry    = Message::text("next");
  ASSERT_EQ(local.try_send(retry).unwrap_err().kind, ErrorKind::Again);
  auto accepted = second->poll(cx);
  ASSERT_TRUE(accepted && accepted.unwrap());
  second.reset();
  EXPECT_EQ(a.stats().pending_send_messages, 0u);
  EXPECT_EQ(local.outstanding_bytes(), 4u);
  EXPECT_EQ(local.try_send(retry).unwrap_err().kind, ErrorKind::Again);
  auto ready = timeout(2000, local.writable(4)).await();
  ASSERT_TRUE(ready && ready.unwrap());
  EXPECT_EQ(local.outstanding_bytes(), 0u);
  ASSERT_TRUE(local.try_send(retry));
  EXPECT_EQ(local.writable(5).await().unwrap_err().kind, ErrorKind::TooLarge);
  auto one = next(messages);
  auto two = next(messages);
  ASSERT_TRUE(one && two);
  EXPECT_EQ(one.unwrap().data(), Bytes::from("keep"));
  EXPECT_EQ(two.unwrap().data(), retry.data());
  local.close();
  ASSERT_TRUE(timeout(2000, local.closed()).await());
  EXPECT_FALSE(next(messages));
  auto reopened = a.create_data_channel("small").unwrap();
  ASSERT_TRUE(timeout(2000, reopened.opened()).await());
  EXPECT_NE(local.id(), reopened.id());
  EXPECT_EQ(local.stream_id().unwrap(), reopened.stream_id().unwrap());
}

TEST_F(PeerLoop, OnlyTheReadableChannelWakesItsConsumer) {
  auto a        = builder().build().unwrap();
  auto b        = builder().build().unwrap();
  auto left     = a.local_signals();
  auto right    = b.local_signals();
  auto incoming = b.incoming_channels();
  auto bulk     = a.create_data_channel("bulk").unwrap();
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  auto bulk_remote = next(incoming);
  ASSERT_TRUE(bulk_remote);
  auto control        = a.create_data_channel("control").unwrap();
  auto control_remote = next(incoming);
  ASSERT_TRUE(control_remote);

  auto bulk_messages    = bulk_remote.unwrap().messages();
  auto control_messages = control_remote.unwrap().messages();
  auto notified         = xpp::async<void>();
  struct Observer {
    xpp::PromiseResolver<void> &ready;
    unsigned                    wakes;
  } observer{notified.second, 0};
  auto wake = [](void *arg) {
    auto &observer = *static_cast<Observer *>(arg);
    ++observer.wakes;
    observer.ready.resolve();
  };
  xpp::PromiseContext cx(xpp::PromiseWaker::create_with_wake_cb(wake, &observer));
  auto                pending = xpp::_::_extract_node(control_messages.next_result());
  ASSERT_FALSE(pending->poll(cx));
  ASSERT_TRUE(bulk.send(Message::text("one")).await());
  auto first = next(bulk_messages);
  ASSERT_TRUE(first);
  EXPECT_EQ(Bytes::from("one"), first.unwrap().data());
  loop.run(xpp::RunMode::NoWait);
  ASSERT_EQ(0u, observer.wakes);
  ASSERT_TRUE(control.send(Message::text("two")).await());
  ASSERT_TRUE(timeout(2000, std::move(notified.first)).await());
  EXPECT_EQ(1u, observer.wakes);
  auto second = pending->poll(cx);
  ASSERT_TRUE(second && second.unwrap() && second.unwrap().unwrap());
  EXPECT_EQ(Bytes::from("two"), second.unwrap().unwrap().unwrap().data());
}

TEST_F(PeerLoop, QueuedHandlesKeepTheirOwnTailsAfterStreamReuse) {
  Limits limits;
  limits.max_incoming_messages = 1;
  auto a                       = builder().build().unwrap();
  auto b                       = builder().limits(limits).build().unwrap();
  auto left                    = a.local_signals();
  auto right                   = b.local_signals();
  auto first                   = a.create_data_channel("first").unwrap();
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  ASSERT_TRUE(first.send(Message::text("one")).await());
  ASSERT_TRUE(first.send(Message::binary({})).await());
  first.close();
  auto closed = timeout(3000, first.closed()).await();
  ASSERT_TRUE(closed && closed.unwrap());
  auto second = a.create_data_channel("second").unwrap();
  ASSERT_TRUE(second.send(Message::text("two")).await());
  ASSERT_TRUE(first.stream_id() && second.stream_id());
  EXPECT_EQ(first.stream_id().unwrap(), second.stream_id().unwrap());

  // Neither incoming handle has been pulled by the application yet.
  auto incoming      = b.incoming_channels();
  auto first_handle  = next(incoming);
  auto second_handle = next(incoming);
  ASSERT_TRUE(first_handle && second_handle);
  const auto &retired = first_handle.unwrap();
  const auto &active  = second_handle.unwrap();
  EXPECT_NE(retired.id(), active.id());
  EXPECT_EQ(retired.label(), "first");
  EXPECT_EQ(active.label(), "second");
  ASSERT_TRUE(retired.stream_id() && active.stream_id());
  EXPECT_EQ(retired.stream_id().unwrap(), active.stream_id().unwrap());
  EXPECT_EQ(ChannelState::Closed, retired.state());
  auto live  = active.messages();
  auto old   = retired.messages();
  auto two   = next(live);
  auto one   = next(old);
  auto empty = next(old);
  ASSERT_TRUE(one && two && empty);
  EXPECT_EQ(Bytes::from("two"), two.unwrap().data());
  EXPECT_EQ(Bytes::from("one"), one.unwrap().data());
  EXPECT_FALSE(empty.unwrap().is_text());
  EXPECT_EQ(0u, empty.unwrap().size());
  EXPECT_FALSE(next(old));
  EXPECT_EQ(ChannelState::Open, active.state());
}

TEST_F(PeerLoop, StaleAnswerIsDistinctFromMalformedSignaling) {
  auto a     = builder(SignalingMode::Complete).build().unwrap();
  auto b     = builder(SignalingMode::Complete).build().unwrap();
  auto left  = a.local_signals();
  auto right = b.local_signals();
  ASSERT_TRUE(a.create_data_channel("offer"));
  ASSERT_TRUE(a.set_local_description());
  ASSERT_NO_FATAL_FAILURE(forward(left, b, Signal::Kind::Offer, true));
  auto answer = next(right);
  ASSERT_TRUE(answer);
  auto stale =
    a.apply_remote_signal(Signal::answer(answer.unwrap().sdp(), answer.unwrap().negotiation() + 1));
  ASSERT_FALSE(stale);
  EXPECT_EQ(ErrorKind::StaleSignal, stale.unwrap_err().kind);
  EXPECT_EQ(Stage::Signaling, stale.unwrap_err().stage);
  EXPECT_EQ(xErrno_NotFound, stale.unwrap_err().cause);
  auto invalid = a.apply_remote_signal(Signal::end_of_candidates({}, 1));
  ASSERT_FALSE(invalid);
  EXPECT_EQ(ErrorKind::InvalidArgument, invalid.unwrap_err().kind);
  EXPECT_EQ(Stage::Signaling, invalid.unwrap_err().stage);
  ASSERT_TRUE(a.apply_remote_signal(answer.unwrap()));
  EXPECT_EQ(SignalingState::Stable, a.state().signaling);
}

TEST_F(PeerLoop, RestartReusesSessionAndSignals) {
  auto           a = builder().build().unwrap();
  auto           b = builder().build().unwrap();
  ChannelOptions options;
  options.ordered     = false;
  options.reliability = Reliability::max_retransmits(0);
  auto channel        = a.create_data_channel("updates", options).unwrap();
  auto left           = a.local_signals();
  auto right          = b.local_signals();
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  ASSERT_TRUE(timeout(3000, channel.opened()).await());
  auto in     = b.incoming_channels();
  auto remote = next(in);
  ASSERT_TRUE(remote);
  EXPECT_FALSE(remote.unwrap().options().ordered);
  EXPECT_EQ(remote.unwrap().options().reliability.kind(), Reliability::Kind::MaxRetransmits);
  EXPECT_EQ(remote.unwrap().options().reliability.value(), 0u);
  auto states = a.states();
  auto old    = states.next().await().unwrap();
  ASSERT_TRUE(a.restart_ice());
  ASSERT_TRUE(a.restart_ice());
  auto first  = a.create_offer().unwrap();
  auto second = a.create_offer().unwrap();
  EXPECT_EQ(first.sdp, second.sdp);
  ASSERT_TRUE(a.set_local_description(second));
  ASSERT_TRUE(a.rollback());
  EXPECT_TRUE(a.state().negotiation_needed);
  EXPECT_FALSE(timeout(0, left.next_result()).await());
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  for (size_t i = 0; i < 12; ++i) {
    auto change = timeout(2000, states.next()).await();
    ASSERT_TRUE(change && change.unwrap());
    auto state = change.unwrap().unwrap();
    ASSERT_TRUE(state.selected_path);
    if (state.selected_path.unwrap().generation != old.selected_path.unwrap().generation) break;
  }
  ASSERT_EQ(3u, a.state().selected_path.unwrap().generation);
  EXPECT_EQ(1u, a.stats().association);
  EXPECT_EQ(ChannelState::Open, channel.state());
  auto messages = remote.unwrap().messages();
  ASSERT_TRUE(channel.send(Message::text("after")).await());
  auto received = next(messages);
  ASSERT_TRUE(received);
  EXPECT_EQ(received.unwrap().data(), Bytes::from("after"));
}

TEST_F(PeerLoop, LiveTurnRelayOnlyInBothDirections) {
  const char *url      = std::getenv("XRTC_TEST_TURN_URL");
  const char *user     = std::getenv("XRTC_TEST_TURN_USERNAME");
  const char *password = std::getenv("XRTC_TEST_TURN_PASSWORD");
  if (!url || !user || !password) GTEST_SKIP() << "Set XRTC_TEST_TURN_URL and test credentials";
  IceServer server;
  server.urls.push(String::from_utf8(url).unwrap());
  server.username = String::from_utf8(user).unwrap();
  server.password = String::from_utf8(password).unwrap();
  if (const char *ca = std::getenv("XRTC_TEST_TURN_CA")) server.ca_file = xpp::CString(ca);
  IceOptions ice;
  ice.policy = IcePolicy::RelayOnly;
  ice.servers.push(std::move(server));
  auto config = PeerConnection::builder().ice(std::move(ice)).signaling(SignalingMode::Complete);
  auto first  = config.build();
  auto second = config.build();
  ASSERT_TRUE(first && second);
  auto a       = std::move(first).unwrap();
  auto b       = std::move(second).unwrap();
  auto left    = a.local_signals();
  auto right   = b.local_signals();
  auto channel = a.create_data_channel("relay").unwrap();
  auto in      = b.incoming_channels();
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right, true));
  auto ready = timeout(4000, channel.opened()).await();
  ASSERT_TRUE(ready && ready.unwrap())
    << "checks " << a.stats().ice.checks_sent << " " << b.stats().ice.checks_sent;
  for (auto peer : {a, b}) {
    auto path = peer.state().selected_path;
    ASSERT_TRUE(path);
    EXPECT_EQ(path.unwrap().local.type, IceCandidateType::Relay);
    EXPECT_EQ(path.unwrap().remote.type, IceCandidateType::Relay);
  }
  auto incoming = next(in);
  ASSERT_TRUE(incoming);
  auto        upload   = channel.messages();
  auto        download = incoming.unwrap().messages();
  std::string payload(16384, 'r');
  auto        data = Message::binary(Bytes::from(payload.data(), payload.size()));
  ASSERT_TRUE(channel.send(data).await());
  auto received = next(download);
  ASSERT_TRUE(received);
  ASSERT_EQ(received.unwrap().data(), data.data());
  ASSERT_TRUE(incoming.unwrap().send(std::move(received).unwrap()).await());
  auto echo = next(upload);
  ASSERT_TRUE(echo);
  EXPECT_EQ(echo.unwrap().data(), data.data());
  a.close();
  b.close();
  ASSERT_TRUE(timeout(2000, a.closed()).await());
  ASSERT_TRUE(timeout(2000, b.closed()).await());
}

TEST_F(PeerLoop, OfferCollisionAndRollbackDiscardUnsentOffer) {
  auto a     = builder().build().unwrap();
  auto b     = builder().build().unwrap();
  auto one   = a.create_data_channel("one").unwrap();
  auto two   = b.create_data_channel("two").unwrap();
  auto left  = a.local_signals();
  auto right = b.local_signals();
  ASSERT_TRUE(a.set_local_description());
  ASSERT_TRUE(b.set_local_description());
  auto offered = next(left);
  ASSERT_TRUE(offered);
  auto collision = b.apply_remote_signal(offered.unwrap());
  ASSERT_FALSE(collision);
  EXPECT_EQ(collision.unwrap_err().kind, ErrorKind::OfferCollision);
  ASSERT_TRUE(b.rollback());
  ASSERT_TRUE(b.apply_remote_signal(offered.unwrap()));
  ASSERT_TRUE(b.set_local_description());
  for (;;) {
    auto item = next(left);
    ASSERT_TRUE(item);
    ASSERT_TRUE(b.apply_remote_signal(item.unwrap()));
    if (item.unwrap().kind() == Signal::Kind::EndOfCandidates) break;
  }
  ASSERT_NO_FATAL_FAILURE(forward(right, a, Signal::Kind::Answer));
  auto opened = timeout(3000, xpp::all(one.opened(), two.opened())).await();
  ASSERT_TRUE(opened);
  EXPECT_TRUE(xpp::get<0>(opened.unwrap()));
  EXPECT_TRUE(xpp::get<1>(opened.unwrap()));
}

TEST_F(PeerLoop, CloseInsideOpenContinuationDeliversTailAndWakesBothEnds) {
  auto a        = builder().build().unwrap();
  auto b        = builder().build().unwrap();
  auto left     = a.local_signals();
  auto right    = b.local_signals();
  auto incoming = b.incoming_channels();
  auto local    = a.create_data_channel("close").unwrap();
  auto observer = local.closed();
  auto closing  = local.opened().then([local](Result<void> ready) {
    if (!ready || !local.try_send(Message::text("last"))) return false;
    local.close();
    local.close();
    return true;
  });
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  auto sent = timeout(3000, std::move(closing)).await();
  ASSERT_TRUE(sent && sent.unwrap());
  auto remote = next(incoming);
  ASSERT_TRUE(remote);
  auto both = timeout(3000, xpp::all(std::move(observer), remote.unwrap().closed())).await();
  ASSERT_TRUE(both && xpp::get<0>(both.unwrap()) && xpp::get<1>(both.unwrap()));
  auto messages = remote.unwrap().messages();
  auto last     = next(messages);
  ASSERT_TRUE(last);
  EXPECT_EQ(last.unwrap().data(), Bytes::from("last"));
  EXPECT_FALSE(next(messages));
  EXPECT_EQ(ChannelState::Closed, local.state());
  EXPECT_EQ(ConnectionState::Connected, a.state().connection);
}

TEST_F(PeerLoop, QueuedChannelCloseSurvivesFailureInSameDriverTurn) {
  Limits limits;
  limits.max_signals = 1;
  auto session       = xpp::Arc<_::PeerSession>::try_make(limits).unwrap();
  ASSERT_EQ(xErrno_Ok, xRtcPeerCreate(nullptr, &session->pc));
  auto lease = _::PeerLease::try_make(session).unwrap();
  ASSERT_TRUE(session->driver.attach(session, IceOptions{}));
  xRtcChannelOptions options = {};
  for (unsigned i = 0; i < 2; ++i) {
    xRtcChannelId id;
    ASSERT_EQ(xErrno_Ok, xRtcPeerCreateDataChannel(session->pc, &options, &id));
    auto channel = session->register_channel(id, {}, {});
    ASSERT_TRUE(channel);
    session->incoming.items.push_back(std::move(channel).unwrap());
  }
  auto finished = session->incoming.items[0];
  auto pending  = session->incoming.items[1];
  auto closed   = _::wait_for(lease, _::WaitKind::ChannelClosed, finished);
  auto failed   = _::wait_for(lease, _::WaitKind::ChannelClosed, pending);

  // Force an error before the driver polls an already committed close. This
  // also happens when a browser sends a stream reset and ABORT in one batch.
  session->signals.items.push_back(Signal::end_of_candidates());
  uint8_t seed[XRTC_PEER_SEED_SIZE] = {1};
  ASSERT_EQ(xErrno_Ok, xRtcPeerSetLocalDescription(session->pc, 0, seed, nullptr));
  ASSERT_EQ(xErrno_Ok, xRtcPeerCloseChannel(session->pc, finished->id));
  session->driver.drive();
  ASSERT_TRUE(session->ended);
  ASSERT_TRUE(session->stats.state.failure);
  EXPECT_EQ(Stage::Signaling, session->stats.state.failure.unwrap().stage);
  EXPECT_EQ(ChannelState::Closed, finished->state);
  EXPECT_TRUE(closed.await());
  EXPECT_EQ(ChannelState::Failed, pending->state);
  auto result = failed.await();
  ASSERT_FALSE(result);
  EXPECT_EQ(ErrorKind::QueueFull, result.unwrap_err().kind);
  EXPECT_EQ(Stage::Signaling, result.unwrap_err().stage);
}

TEST_F(PeerLoop, SendWaitsForItsTerminalEventAcrossDriverBatches) {
  Limits limits;
  limits.max_channels = 130;
  auto session        = xpp::Arc<_::PeerSession>::try_make(limits).unwrap();
  ASSERT_EQ(xErrno_Ok, xRtcPeerCreate(nullptr, &session->pc));
  auto lease = _::PeerLease::try_make(session).unwrap();
  ASSERT_TRUE(session->driver.attach(session, IceOptions{}));
  session->snapshot();
  xRtcChannelOptions options = {};
  for (size_t i = 0; i < limits.max_channels; ++i) {
    xRtcChannelId id;
    ASSERT_EQ(xErrno_Ok, xRtcPeerCreateDataChannel(session->pc, &options, &id));
    auto channel = session->register_channel(id, {}, {});
    ASSERT_TRUE(channel);
    session->incoming.items.push_back(std::move(channel).unwrap());
    if (i + 1 < limits.max_channels) ASSERT_EQ(xErrno_Ok, xRtcPeerCloseChannel(session->pc, id));
  }
  auto last    = session->incoming.items.back();
  auto message = Message::text("x");
  auto sending =
    xpp::_::_extract_node(_::wait_for(lease, _::WaitKind::Send, last, message.size(), message));
  auto notified = xpp::async<void>();
  struct Observer {
    _::Channel                 &channel;
    xpp::PromiseResolver<void> &ready;
    unsigned                    wakes;
  } observer{*last, notified.second, 0};
  auto wake = [](void *arg) {
    auto &observer = *static_cast<Observer *>(arg);
    EXPECT_EQ(ChannelState::Closed, observer.channel.state);
    ++observer.wakes;
    observer.ready.resolve();
  };
  xpp::PromiseContext cx(xpp::PromiseWaker::create_with_wake_cb(wake, &observer));
  ASSERT_FALSE(sending->poll(cx));
  ASSERT_EQ(xErrno_Ok, xRtcPeerCloseChannel(session->pc, last->id));
  session->driver.drive();
  // The last close is beyond the driver's 128-step yield point. It needs
  // another dispatch even though this peer has no sockets or timers.
  ASSERT_FALSE(last->terminal());
  ASSERT_FALSE(sending->poll(cx));
  ASSERT_TRUE(timeout(2000, std::move(notified.first)).await());
  auto result = sending->poll(cx);
  ASSERT_TRUE(result && !result.unwrap());
  EXPECT_EQ(ErrorKind::Closed, result.unwrap().unwrap_err().kind);
  EXPECT_EQ(1u, observer.wakes);
  EXPECT_TRUE(session->channels.empty());
  EXPECT_EQ(0u, session->stats.pending_send_messages);
}

TEST_F(PeerLoop, FingerprintFailureReachesChannelWaitersAndMessagesOnce) {
  auto config   = builder(SignalingMode::Complete);
  auto a        = config.build().unwrap();
  auto b        = config.build().unwrap();
  auto left     = a.local_signals();
  auto right    = b.local_signals();
  auto pending  = b.create_data_channel("pending").unwrap();
  auto messages = pending.messages();
  ASSERT_TRUE(a.create_data_channel("files"));
  ASSERT_TRUE(a.set_local_description());
  auto offer = next(left);
  ASSERT_TRUE(offer);
  constexpr char marker[] = "a=fingerprint:sha-256 ";
  auto           sdp      = offer.unwrap().sdp();
  auto           offset   = sdp.find(marker);
  ASSERT_TRUE(offset);
  auto  bytes = std::move(sdp).into_bytes();
  auto &digit = bytes[offset.unwrap() + sizeof(marker) - 1];
  digit       = digit == '0' ? '1' : '0';
  auto wrong =
    Signal::offer(String::from_utf8(std::move(bytes)).unwrap(), offer.unwrap().negotiation());
  ASSERT_TRUE(b.apply_remote_signal(wrong));
  ASSERT_TRUE(b.set_local_description());
  ASSERT_NO_FATAL_FAILURE(forward(right, a, Signal::Kind::Answer, true));
  auto closed = timeout(3000, b.closed()).await();
  ASSERT_TRUE(closed && !closed.unwrap());
  const auto cause = closed.unwrap().unwrap_err();
  EXPECT_EQ(Stage::Dtls, cause.stage);
  EXPECT_EQ(xErrno_InvalidArg, cause.cause);
  EXPECT_EQ(1u, cause.generation);
  EXPECT_EQ(0u, b.stats().sctp_packets_sent);
  EXPECT_EQ(ChannelState::Failed, pending.state());
  for (auto result : {pending.opened().await(), pending.closed().await()}) {
    ASSERT_FALSE(result);
    EXPECT_EQ(cause.stage, result.unwrap_err().stage);
    EXPECT_EQ(cause.cause, result.unwrap_err().cause);
    EXPECT_EQ(cause.generation, result.unwrap_err().generation);
  }
  auto item = messages.next_result().await();
  ASSERT_FALSE(item);
  EXPECT_EQ(cause.stage, item.unwrap_err().stage);
  EXPECT_FALSE(next(messages));
}

TEST_F(PeerLoop, ShutdownPreservesTailsAcrossChannelsWithAFullReceiveWindow) {
  Limits sender, receiver;
  sender.max_buffered_bytes   = 4;
  receiver.max_incoming_bytes = 4;
  auto a                      = builder().limits(sender).build().unwrap();
  auto b                      = builder().limits(receiver).build().unwrap();
  auto left                   = a.local_signals();
  auto right                  = b.local_signals();
  auto incoming               = b.incoming_channels();
  auto first                  = a.create_data_channel("first").unwrap();
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  auto one = next(incoming);
  ASSERT_TRUE(one);
  auto second = a.create_data_channel("second").unwrap();
  auto two    = next(incoming);
  ASSERT_TRUE(two);
  auto first_in  = one.unwrap().messages();
  auto second_in = two.unwrap().messages();

  // The second channel occupies the entire receive window. The first
  // channel's accepted tail can surface only when the second one drains.
  ASSERT_TRUE(second.send(Message::text("two!")).await());
  auto room = timeout(3000, second.writable(4)).await();
  ASSERT_TRUE(room && room.unwrap());
  ASSERT_TRUE(first.send(Message::text("one!")).await());
  room = timeout(3000, first.writable(4)).await();
  ASSERT_TRUE(room && room.unwrap());
  ASSERT_EQ(4u, b.stats().queued_incoming_bytes);
  ASSERT_EQ(1u, b.stats().queued_incoming_messages);
  b.close();
  ASSERT_TRUE(b.closed().await());
  auto first_tail  = next(first_in);
  auto second_tail = next(second_in);
  ASSERT_TRUE(first_tail && second_tail);
  EXPECT_EQ(Bytes::from("one!"), first_tail.unwrap().data());
  EXPECT_EQ(Bytes::from("two!"), second_tail.unwrap().data());
  EXPECT_FALSE(next(first_in));
  EXPECT_FALSE(next(second_in));
  EXPECT_EQ(2u, b.stats().received_messages);
  EXPECT_EQ(0u, b.stats().queued_incoming_bytes);
}

TEST_F(PeerLoop, PeerCloseCompletesUnopenedAndQueuedOperationsExactlyOnce) {
  auto                a        = builder().build().unwrap();
  auto                local    = a.create_data_channel("pending").unwrap();
  auto                opened   = xpp::_::_extract_node(local.opened());
  auto                writable = xpp::_::_extract_node(local.writable(1));
  auto                sending  = xpp::_::_extract_node(local.send(Message::text("pending")));
  xpp::PromiseContext cx(xpp::PromiseWaker::create());
  ASSERT_FALSE(opened->poll(cx));
  ASSERT_FALSE(writable->poll(cx));
  ASSERT_FALSE(sending->poll(cx));
  EXPECT_EQ(1u, a.stats().pending_send_messages);
  a.close();
  for (auto *operation : {opened.get(), writable.get(), sending.get()}) {
    auto result = operation->poll(cx);
    ASSERT_TRUE(result);
    ASSERT_FALSE(result.unwrap());
    EXPECT_EQ(ErrorKind::Closed, result.unwrap().unwrap_err().kind);
  }
  EXPECT_EQ(0u, a.stats().pending_send_messages);
  EXPECT_EQ(0u, a.stats().sent_messages);
  EXPECT_TRUE(a.closed().await());
}

TEST_F(PeerLoop, ShutdownWakesEveryWaiterAndLastDropRunsOnOwner) {
  Option<PeerConnection> peer     = builder().build().unwrap();
  Option<DataChannel>    channel  = peer.unwrap().create_data_channel("files").unwrap();
  auto                   closed   = peer.unwrap().closed();
  auto                   finished = channel.unwrap().closed();
  {
    xpp::EventLoop other;
    xpp::WaitScope entered(other);
    auto           attempt = channel.unwrap().try_send(Message::text("x"));
    ASSERT_FALSE(attempt);
    EXPECT_EQ(attempt.unwrap_err().kind, ErrorKind::WrongLoop);
    EXPECT_EQ(peer.unwrap().restart_ice().unwrap_err().kind, ErrorKind::WrongLoop);
  }
  peer = xpp::none;
  EXPECT_FALSE(timeout(0, channel.unwrap().opened()).await());
  std::thread last([&] { channel = xpp::none; });
  last.join();
  auto end = timeout(2000, std::move(closed)).await();
  ASSERT_TRUE(end && end.unwrap());
  auto done = timeout(2000, std::move(finished)).await();
  ASSERT_TRUE(done && done.unwrap());
}

#if X_TRACING
TEST_F(PeerLoop, TraceUsesOneSubjectAcrossRestartAndClosesOutsideCaptureScope) {
  struct Capture : xTraceSink_ {
    uint64_t session                  = 0;
    bool     same                     = true;
    size_t   counts[xTraceKind_Count] = {};
  };
  Capture capture = {};
  capture.record  = [](xTraceSink sink, const xTraceRecord *event) {
    auto &log = *static_cast<Capture *>(sink);
    if (event->kind < xTraceKind_RtcGather || event->kind > xTraceKind_RtcClose) return;
    if (!log.session) log.session = event->subject;
    if (log.session != event->subject) log.same = false;
    ++log.counts[event->kind];
  };
  struct Recording {
    xFlightRecorder value = nullptr;
    ~Recording() {
      if (value) xFlightRecorderDestroy(value);
    }
  } recording;
  xFlightOptions options = {};
  options.capacity_bytes = 65536;
  options.shards         = 1;
  options.sample_rate    = 1.0;
  options.encode         = [](FILE *, xFlightSnapshot) { return 0; };
  ASSERT_EQ(0, xFlightRecorderOpen(&options, {&capture, 0, 0, 0}, &recording.value));
  auto previous = xTraceSwap(xFlightRecorderContext(recording.value));
  auto a        = builder().build().unwrap();
  xTraceSwap(previous);
  auto b       = builder().build().unwrap();
  auto channel = a.create_data_channel("traced").unwrap();
  auto left    = a.local_signals();
  auto right   = b.local_signals();
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  ASSERT_TRUE(timeout(3000, channel.opened()).await());
  ASSERT_TRUE(a.restart_ice());
  ASSERT_NO_FATAL_FAILURE(exchange(a, b, left, right));
  auto changes = a.states();
  for (unsigned i = 0; i < 12; ++i) {
    auto state = timeout(2000, changes.next()).await();
    ASSERT_TRUE(state && state.unwrap() && state.unwrap().unwrap().selected_path);
    if (state.unwrap().unwrap().selected_path.unwrap().generation == 2) break;
  }
  a.close();
  ASSERT_TRUE(a.closed().await());
  EXPECT_NE(0u, capture.session);
  EXPECT_TRUE(capture.same);
  EXPECT_EQ(2u, capture.counts[xTraceKind_RtcGather]);
  EXPECT_EQ(1u, capture.counts[xTraceKind_RtcRestart]);
  EXPECT_GE(capture.counts[xTraceKind_RtcCheck], 2u);
  EXPECT_EQ(2u, capture.counts[xTraceKind_RtcSelected]);
  EXPECT_EQ(1u, capture.counts[xTraceKind_RtcDtls]);
  EXPECT_EQ(1u, capture.counts[xTraceKind_RtcSctp]);
  EXPECT_EQ(1u, capture.counts[xTraceKind_RtcChannelOpen]);
  EXPECT_EQ(1u, capture.counts[xTraceKind_RtcChannelClose]);
  EXPECT_EQ(1u, capture.counts[xTraceKind_RtcClose]);
  auto counts = xFlightRecorderGetStats(recording.value);
  EXPECT_GE(counts.recorded, 12u);
  EXPECT_EQ(0u, counts.dropped);
}
#endif

} // namespace
