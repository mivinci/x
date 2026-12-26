/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/event.h>
#include <xpp/p2p.h>
#include <xpp/pair.h>
#include <xpp/promise/combinators.h>

namespace xpp {
namespace p2p {
namespace {

Promise<xpp::Pair<DataChannel, DataChannel>> connect_channels() {
  auto a     = PeerConnection::create().unwrap();
  auto b     = PeerConnection::create().unwrap();
  auto offer = a.create_offer();
  if (!offer || !b.set_remote_description(offer.unwrap()))
    throw std::runtime_error("Could not exchange the offer");
  auto answer = b.create_answer();
  if (!answer || !a.set_remote_description(answer.unwrap()))
    throw std::runtime_error("Could not exchange the answer");

  auto opened   = co_await a.open_channel("files");
  auto incoming = co_await b.incoming_channels().next_result();
  if (!opened || !incoming || !incoming.unwrap())
    throw std::runtime_error("Channel negotiation failed");
  co_return xpp::make_pair(std::move(opened).unwrap(), std::move(incoming).unwrap().unwrap());
}

Promise<void> exchange() {
  auto  channels = co_await connect_channels();
  auto &sender   = channels.first;
  auto &receiver = channels.second;
  EXPECT_EQ(receiver.label(), "files");
  EXPECT_EQ(receiver.id(), sender.id());
  auto messages = receiver.messages();
  EXPECT_FALSE(co_await timeout(0, messages.next()));

  EXPECT_TRUE(co_await sender.send(Message::text(String::from_utf8("a\0b", 3).unwrap())));
  auto first = co_await messages.next_result();
  if (!first || !first.unwrap()) throw std::runtime_error("Expected text");
  EXPECT_TRUE(first.unwrap().unwrap().is_text());
  EXPECT_EQ(first.unwrap().unwrap().data(), Bytes::from("a\0b", 3));
  EXPECT_TRUE(co_await receiver.send(Message::binary(Bytes{})));
  auto reply = co_await sender.messages().next_result();
  if (!reply || !reply.unwrap()) throw std::runtime_error("Expected binary data");
  EXPECT_FALSE(reply.unwrap().unwrap().is_text());
  EXPECT_EQ(reply.unwrap().unwrap().data().size(), 0u);

  sender.close();
  EXPECT_FALSE(co_await messages.next());
}

TEST(PeerCoroutineTest, ChannelsOutliveNegotiationAndCarryDistinctMessageTypes) {
  EventLoop loop;
  WaitScope scope(loop);
  EXPECT_TRUE(timeout(10000, exchange()).await());
}

} // namespace
} // namespace p2p
} // namespace xpp
