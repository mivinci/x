/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstring>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/p2p.h>
#include <xpp/promise/combinators.h>
#include <xpp/tuple.h>

namespace xpp {
namespace p2p {
namespace {

TEST(PeerLifetimeTest, CreationRequiresAnEnteredLoopAndCompleteRelayConfiguration) {
  EXPECT_EQ(PeerConnection::create().unwrap_err(), Error::InvalidState);
  EventLoop loop;
  WaitScope scope(loop);
  Options   options;
  options.relay_only = true;
  EXPECT_EQ(PeerConnection::create(options).unwrap_err(), Error::InvalidArgument);
  options.turn_server = "127.0.0.1:3478";
  EXPECT_EQ(PeerConnection::create(options).unwrap_err(), Error::InvalidArgument);
  options.turn_username = "test";
  options.turn_password = "test";
  ASSERT_TRUE(PeerConnection::create(options));
  options.relay_only  = false;
  options.turn_server = nullptr;
  EXPECT_EQ(PeerConnection::create(options).unwrap_err(), Error::InvalidArgument);
  options.turn_server                           = "127.0.0.1:3478";
  char credential[XTURN_MAX_CREDENTIAL_LEN + 2] = {};
  std::memset(credential, 'a', sizeof(credential) - 1);
  options.turn_username = credential;
  EXPECT_EQ(PeerConnection::create(options).unwrap_err(), Error::InvalidArgument);
  options.turn_username = "test";
  options.turn_password = credential;
  EXPECT_EQ(PeerConnection::create(options).unwrap_err(), Error::InvalidArgument);
  credential[XTURN_MAX_CREDENTIAL_LEN] = '\0';
  ASSERT_TRUE(PeerConnection::create(options));
}

TEST(PeerLifetimeTest, CancellingWaitsBeforeNegotiationLeavesThePeerUsable) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      peer       = PeerConnection::create().unwrap();
  auto      candidates = peer.local_candidates();
  EXPECT_FALSE(timeout(0, candidates.next()).await());
  EXPECT_FALSE(timeout(0, peer.connected()).await());
  EXPECT_FALSE(timeout(0, peer.open_channel("cancelled")).await());

  auto moved = std::move(peer);
  EXPECT_EQ(peer.create_offer().unwrap_err(), Error::Closed);
  EXPECT_THROW(peer.local_candidates(), std::logic_error);
  EXPECT_EQ(moved.create_answer().unwrap_err(), Error::InvalidState);
  auto offer = moved.create_offer();
  ASSERT_TRUE(offer);
  EXPECT_TRUE(offer.unwrap().contains("a=fingerprint:sha-256 "));
  auto candidate = timeout(1000, candidates.next_result()).await();
  ASSERT_TRUE(candidate && candidate.unwrap() && candidate.unwrap().unwrap());
  const auto &line = candidate.unwrap().unwrap().unwrap();
  EXPECT_TRUE(line.starts_with("candidate:"));
  EXPECT_TRUE(offer.unwrap().contains(line));
  EXPECT_FALSE(line.contains("\r"));
  EXPECT_FALSE(line.contains("\n"));
  auto drain = timeout(1000, std::move(candidates).for_each([](Result<String> item) {
                 EXPECT_TRUE(item);
                 return xpp::resolve();
               }))
                 .await();
  EXPECT_TRUE(drain);
  EXPECT_FALSE(moved.local_candidates().next().await());
}

TEST(PeerLifetimeTest, BothPeersCanTrickleAllCandidatesAfterTheirDescriptions) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      left  = PeerConnection::create().unwrap();
  auto      right = PeerConnection::create().unwrap();
  auto      offer = left.create_offer().unwrap();
  auto      first = offer.find("a=candidate:");
  ASSERT_TRUE(first);
  ASSERT_TRUE(right.set_remote_description(offer.substr(0, first.unwrap())));
  auto answer = right.create_answer().unwrap();
  first       = answer.find("a=candidate:");
  ASSERT_TRUE(first);
  ASSERT_TRUE(left.set_remote_description(answer.substr(0, first.unwrap())));

  auto forward = [](const PeerConnection &from, const PeerConnection &to) {
    auto candidates = from.local_candidates();
    while (auto item = candidates.next().await()) {
      ASSERT_TRUE(item.unwrap());
      ASSERT_TRUE(to.add_ice_candidate(item.unwrap().unwrap()));
    }
  };
  ASSERT_NO_FATAL_FAILURE(forward(left, right));
  ASSERT_NO_FATAL_FAILURE(forward(right, left));
  auto connected = timeout(3000, all(left.connected(), right.connected())).await();
  ASSERT_TRUE(connected);
  EXPECT_TRUE(xpp::get<0>(connected.unwrap()));
  EXPECT_TRUE(xpp::get<1>(connected.unwrap()));
}

TEST(PeerLifetimeTest, EarlyHostNominationCompletesPendingCandidateStream) {
  EventLoop loop;
  WaitScope scope(loop);
  Options   options;
  // The answerer can accept a host pair while its STUN request is pending.
  options.stun_server = "127.0.0.1:9";
  auto left           = PeerConnection::create().unwrap();
  auto right          = PeerConnection::create(options).unwrap();
  auto candidates     = right.local_candidates();
  ASSERT_TRUE(right.set_remote_description(left.create_offer().unwrap()));
  ASSERT_TRUE(left.set_remote_description(right.create_answer().unwrap()));
  auto connected = timeout(3000, all(left.connected(), right.connected())).await();
  ASSERT_TRUE(connected);
  ASSERT_TRUE(xpp::get<0>(connected.unwrap()));
  ASSERT_TRUE(xpp::get<1>(connected.unwrap()));
  size_t received = 0;
  auto   done     = timeout(1000, std::move(candidates).for_each([&](Result<String> candidate) {
                EXPECT_TRUE(candidate);
                ++received;
                return xpp::resolve();
              }))
                .await();
  EXPECT_TRUE(done);
  EXPECT_GT(received, 0u);
}

TEST(PeerLifetimeTest, InvalidArgumentsFailWithoutConsumingTheDescriptionSlot) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      peer = PeerConnection::create().unwrap();
  EXPECT_EQ(peer.set_remote_description(nullptr).unwrap_err(), Error::InvalidDescription);
  EXPECT_EQ(peer.set_remote_description("v=0\r\n").unwrap_err(), Error::InvalidDescription);
  EXPECT_EQ(peer.add_ice_candidate("candidate:bad").unwrap_err(), Error::InvalidCandidate);
  auto nul = String::from_utf8("abc\0def", 7).unwrap();
  EXPECT_EQ(peer.add_ice_candidate(nul).unwrap_err(), Error::InvalidCandidate);
  EXPECT_EQ(peer.open_channel(nul).await().unwrap_err(), Error::InvalidArgument);
  EXPECT_EQ(peer.open_channel("\xff").await().unwrap_err(), Error::InvalidArgument);
  ChannelOptions options;
  options.max_retransmits         = 2;
  options.max_packet_life_time_ms = 10;
  EXPECT_EQ(peer.open_channel("ambiguous", options).await().unwrap_err(), Error::InvalidArgument);
  char long_label[XDC_MAX_LABEL_LEN + 1];
  std::memset(long_label, 'x', sizeof(long_label) - 1);
  long_label[sizeof(long_label) - 1] = '\0';
  EXPECT_EQ(peer.open_channel(long_label).await().unwrap_err(), Error::InvalidArgument);

  auto other   = PeerConnection::create().unwrap();
  auto offer   = other.create_offer().unwrap();
  auto invalid = offer;
  invalid.push('\0');
  EXPECT_EQ(peer.set_remote_description(invalid).unwrap_err(), Error::InvalidDescription);
  ASSERT_TRUE(peer.set_remote_description(offer));
  EXPECT_EQ(peer.set_remote_description(offer).unwrap_err(), Error::InvalidState);
  ASSERT_TRUE(peer.create_answer());
}

TEST(PeerLifetimeTest, WrongLoopLeavesNegotiationAndPendingWaitReusable) {
  EventLoop owner;
  WaitScope outer(owner);
  auto      left      = PeerConnection::create().unwrap();
  auto      right     = PeerConnection::create().unwrap();
  auto      connected = left.connected();
  {
    EventLoop other;
    WaitScope inner(other);
    EXPECT_EQ(left.create_offer().unwrap_err(), Error::InvalidState);
    EXPECT_EQ(right.set_remote_description("v=0").unwrap_err(), Error::InvalidState);
    EXPECT_EQ(right.add_ice_candidate("candidate:bad").unwrap_err(), Error::InvalidState);
    EXPECT_THROW(connected.await(), BlockingAwaitError);
  }
  ASSERT_TRUE(right.set_remote_description(left.create_offer().unwrap()));
  ASSERT_TRUE(left.set_remote_description(right.create_answer().unwrap()));
  auto result = timeout(10000, std::move(connected)).await();
  ASSERT_TRUE(result && result.unwrap());
}

TEST(PeerLifetimeTest, ExplicitCloseSettlesWaitersAndAllCopies) {
  EventLoop loop;
  WaitScope scope(loop);
  auto      peer       = PeerConnection::create().unwrap();
  auto      copy       = peer;
  auto      candidates = copy.local_candidates();
  auto      channels   = copy.incoming_channels();
  auto      close      = after(1).then([peer] { peer.close(); });
  auto waits = all(copy.connected(), copy.open_channel("test"), channels.next(), candidates.next(),
                   std::move(close));
  auto settled = timeout(3000, std::move(waits)).await();
  ASSERT_TRUE(settled);
  EXPECT_EQ(xpp::get<0>(settled.unwrap()).unwrap_err(), Error::Closed);
  EXPECT_EQ(xpp::get<1>(settled.unwrap()).unwrap_err(), Error::Closed);
  EXPECT_FALSE(xpp::get<2>(settled.unwrap()));
  EXPECT_FALSE(xpp::get<3>(settled.unwrap()));
  EXPECT_FALSE(copy.is_connected());
  EXPECT_EQ(copy.max_message_size(), 0u);
  copy.close();
}

TEST(PeerLifetimeTest, OwnerLoopTeardownCancelsOperationsKeptAliveByTheirPromises) {
  Promise<Result<void>>                connection;
  Promise<Result<DataChannel>>         opening;
  Promise<Option<Result<DataChannel>>> incoming;
  Promise<Option<Result<String>>>      candidates;
  {
    EventLoop loop;
    WaitScope scope(loop);
    auto      peer = PeerConnection::create().unwrap();
    connection     = peer.connected();
    opening        = peer.open_channel("pending");
    incoming       = peer.incoming_channels().next();
    candidates     = peer.local_candidates().next();
  }
  EXPECT_THROW(connection.await(), TaskCancelled);
  EXPECT_THROW(opening.await(), TaskCancelled);
  EXPECT_THROW(incoming.await(), TaskCancelled);
  EXPECT_THROW(candidates.await(), TaskCancelled);
}

} // namespace
} // namespace p2p
} // namespace xpp
