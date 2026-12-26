/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/option.h>
#include <xpp/p2p.h>
#include <xpp/promise/combinators.h>
#include <xpp/promise/node.h>
#include <xpp/result.h>
#include <xpp/stream.h>
#include <xpp/timer.h>
#include <xpp/tuple.h>
#include <xpp/vec.h>

namespace xpp {
namespace p2p {
namespace {

template <class T> T finish(Promise<T> promise) {
  auto result = xpp::timeout(10000, std::move(promise)).await();
  if (!result) throw std::runtime_error("P2P operation timed out");
  return std::move(result).unwrap();
}

template <class T> T take(Result<T> result, const char *message) {
  if (!result) throw std::runtime_error(message);
  return std::move(result).unwrap();
}

void take_ok(Result<void> result, const char *message) {
  if (!result) throw std::runtime_error(message);
}

Result<void> exchange(PeerConnection &offerer, PeerConnection &answerer) {
  auto offer = offerer.create_offer();
  if (!offer) return err(offer.unwrap_err());
  auto applied = answerer.set_remote_description(offer.unwrap());
  if (!applied) return applied;
  auto answer = answerer.create_answer();
  if (!answer) return err(answer.unwrap_err());
  return offerer.set_remote_description(answer.unwrap());
}

void expect_invalid_options(const Options &options) {
  auto result = PeerConnection::create(options);
  ASSERT_FALSE(result);
  EXPECT_EQ(result.unwrap_err(), Error::InvalidArgument);
}

struct Pair {
  PeerConnection offerer;
  PeerConnection answerer;

  explicit Pair(const Options &offerer_options = {}, const Options &answerer_options = {})
      : offerer(take(PeerConnection::create(offerer_options), "Could not create offerer")),
        answerer(take(PeerConnection::create(answerer_options), "Could not create answerer")) {
    take_ok(exchange(offerer, answerer), "Could not exchange descriptions");
    take_ok(finish(offerer.connected()), "Offerer did not connect");
    take_ok(finish(answerer.connected()), "Answerer did not connect");
  }

  ~Pair() {
    offerer.close();
    answerer.close();
  }
};

struct OpenedPair {
  Pair                peers;
  Option<DataChannel> local_channel;
  Option<DataChannel> remote_channel;

  explicit OpenedPair(const Options &offerer_options = {}, const Options &answerer_options = {},
                      const char *label = "channel")
      : peers(offerer_options, answerer_options) {
    auto incoming = peers.answerer.incoming_channels();
    local_channel = some(take(finish(peers.offerer.open_channel(label)), "Could not open channel"));
    auto accepted = finish(incoming.next());
    if (!accepted) throw std::runtime_error("Timed out waiting for incoming channel");
    remote_channel = some(take(std::move(accepted).unwrap(), "Incoming channel failed"));
  }

  DataChannel &local() {
    return local_channel.unwrap();
  }
  DataChannel &remote() {
    return remote_channel.unwrap();
  }
};

Result<Message> expect_result(Stream<Result<Message>> &messages) {
  auto next = finish(messages.next());
  if (!next) throw std::runtime_error("Expected a message but received EOF");
  return std::move(next).unwrap();
}

Message expect_ok_message(Stream<Result<Message>> &messages) {
  auto result = expect_result(messages);
  if (result.is_err()) throw std::runtime_error("Expected an Ok message");
  return std::move(result).unwrap();
}

Error expect_error(Stream<Result<Message>> &messages) {
  auto result = expect_result(messages);
  if (result.is_ok()) throw std::runtime_error("Expected an Error");
  return std::move(result).unwrap_err();
}

void expect_eof(Stream<Result<Message>> &messages) {
  auto end = finish(messages.next());
  EXPECT_TRUE(end.is_none()) << "Expected end of stream";
}

Bytes patterned_bytes(size_t size, uint8_t seed) {
  Vec<uint8_t> bytes;
  bytes.reserve(size);
  for (size_t i = 0; i < size; ++i)
    bytes.push(static_cast<uint8_t>((i * 37u + i / 251u + seed) & 0xffu));
  return Bytes::from(std::move(bytes));
}

class ChannelTest : public testing::Test {
protected:
  EventLoop loop;
  WaitScope scope{loop};

  bool wait_for_inbox_close(const DataChannel &receiver) {
    // send() only confirms local SCTP admission. Reading before the receiver
    // handles the last message can free the very slot being tested.
    Timer deadline(10000, 0, [] {});
    while (receiver.is_open() && deadline.is_active())
      loop.run(RunMode::Once);
    return !receiver.is_open();
  }
};

TEST_F(ChannelTest, ZeroTimeoutCancellationPreservesNextMessage) {
  OpenedPair pair;
  auto       messages = pair.remote().messages();
  EXPECT_FALSE(xpp::timeout(0, messages.next()).await());
  ASSERT_TRUE(finish(pair.local().send(Message::text("still queued"))));
  auto message = expect_ok_message(messages);
  EXPECT_TRUE(message.is_text());
  EXPECT_EQ(message.data().to_string().unwrap(), "still queued");
}

TEST_F(ChannelTest, OnlyOneActiveMessageStreamPerChannelOrPeerIncoming) {
  OpenedPair pair;
  auto       copy = pair.remote();
  {
    auto messages = pair.remote().messages();
    EXPECT_THROW(pair.remote().messages(), std::logic_error);
    EXPECT_THROW(copy.messages(), std::logic_error);
  }
  auto recreated = copy.messages();
  auto first     = xpp::_::_extract_node(recreated.next());
  ASSERT_FALSE(first->poll(PromiseContext{}));
  EXPECT_THROW(recreated.next().await(), std::logic_error);
  first.reset();
  EXPECT_FALSE(xpp::timeout(0, recreated.next()).await());

  auto incoming = pair.peers.answerer.incoming_channels();
  EXPECT_THROW(pair.peers.answerer.incoming_channels(), std::logic_error);
  EXPECT_FALSE(xpp::timeout(0, incoming.next()).await());
}

TEST_F(ChannelTest, MultipleConnectionWaitersResolveTogether) {
  PeerConnection offerer        = take(PeerConnection::create(), "Could not create offerer");
  PeerConnection answerer       = take(PeerConnection::create(), "Could not create answerer");
  auto           first_offerer  = offerer.connected();
  auto           second_offerer = offerer.connected();
  auto           answerer_wait  = answerer.connected();
  take_ok(exchange(offerer, answerer), "Could not exchange descriptions");
  auto connected =
    finish(xpp::all(std::move(first_offerer), std::move(second_offerer), std::move(answerer_wait)));
  EXPECT_TRUE(xpp::get<0>(connected).is_ok());
  EXPECT_TRUE(xpp::get<1>(connected).is_ok());
  EXPECT_TRUE(xpp::get<2>(connected).is_ok());
  offerer.close();
  answerer.close();
}

TEST_F(ChannelTest, OutgoingMessageLimitRejectsOnlyOversizedSend) {
  Options options;
  options.max_message_bytes = 4;
  OpenedPair pair(options, {});
  auto       messages = pair.remote().messages();
  ASSERT_TRUE(finish(pair.local().send(Message::binary(Bytes::from("1234")))));
  auto too_large = finish(pair.local().send(Message::binary(Bytes::from("12345"))));
  ASSERT_FALSE(too_large);
  EXPECT_EQ(too_large.unwrap_err(), Error::TooLarge);
  EXPECT_TRUE(pair.local().is_open());
  ASSERT_TRUE(finish(pair.local().send(Message::text("ok"))));
  EXPECT_EQ(expect_ok_message(messages).data(), Bytes::from("1234"));
  EXPECT_EQ(expect_ok_message(messages).data().to_string().unwrap(), "ok");
}

TEST_F(ChannelTest, IncomingMessageLimitReportsOneErrorThenEof) {
  Options options;
  options.max_message_bytes = 4;
  OpenedPair pair({}, options);
  auto       messages = pair.remote().messages();
  ASSERT_TRUE(finish(pair.local().send(Message::binary(Bytes::from("1234")))));
  EXPECT_EQ(expect_ok_message(messages).data(), Bytes::from("1234"));
  ASSERT_TRUE(finish(pair.local().send(Message::binary(Bytes::from("12345")))));
  EXPECT_EQ(expect_error(messages), Error::TooLarge);
  expect_eof(messages);
  expect_eof(messages);
}

TEST_F(ChannelTest, SlowConsumerDrainsBoundedInboxBeforeQueueFullAndEof) {
  Options options;
  options.max_incoming_messages = 2;
  OpenedPair pair({}, options);
  auto       messages = pair.remote().messages();

  ASSERT_TRUE(finish(pair.local().send(Message::text("one"))));
  ASSERT_TRUE(finish(pair.local().send(Message::text("two"))));
  ASSERT_TRUE(finish(pair.local().send(Message::text("three"))));
  ASSERT_TRUE(wait_for_inbox_close(pair.remote()));

  EXPECT_EQ(expect_ok_message(messages).data().to_string().unwrap(), "one");
  EXPECT_EQ(expect_ok_message(messages).data().to_string().unwrap(), "two");
  EXPECT_EQ(expect_error(messages), Error::QueueFull);
  expect_eof(messages);
  expect_eof(messages);
}

TEST_F(ChannelTest, ByteBoundedInboxDrainsAcceptedMessageBeforeOverload) {
  Options options;
  options.max_incoming_bytes = 5;
  OpenedPair pair({}, options);
  auto       messages = pair.remote().messages();

  ASSERT_TRUE(finish(pair.local().send(Message::binary(Bytes::from("abc")))));
  ASSERT_TRUE(finish(pair.local().send(Message::binary(Bytes::from("def")))));
  ASSERT_TRUE(wait_for_inbox_close(pair.remote()));
  EXPECT_EQ(expect_ok_message(messages).data(), Bytes::from("abc"));
  EXPECT_EQ(expect_error(messages), Error::QueueFull);
  expect_eof(messages);
}

TEST_F(ChannelTest, MultipleConcurrentChannelsKeepTheirOwnStreams) {
  Pair        peers;
  auto        first_wait  = peers.offerer.open_channel("first");
  auto        second_wait = peers.offerer.open_channel("second");
  auto        opened      = finish(xpp::all(std::move(first_wait), std::move(second_wait)));
  DataChannel first       = take(std::move(xpp::get<0>(opened)), "Could not open first");
  DataChannel second      = take(std::move(xpp::get<1>(opened)), "Could not open second");

  auto incoming = peers.answerer.incoming_channels();
  auto remote_a = finish(incoming.next());
  if (!remote_a) throw std::runtime_error("Timed out waiting for first incoming channel");
  auto remote_b = finish(incoming.next());
  if (!remote_b) throw std::runtime_error("Timed out waiting for second incoming channel");
  DataChannel a = take(std::move(remote_a).unwrap(), "First incoming channel failed");
  DataChannel b = take(std::move(remote_b).unwrap(), "Second incoming channel failed");

  EXPECT_EQ(first.label(), "first");
  EXPECT_EQ(second.label(), "second");
  EXPECT_NE(first.id(), second.id());
  EXPECT_TRUE((a.label() == "first" && b.label() == "second") ||
              (a.label() == "second" && b.label() == "first"));
  DataChannel &remote_first  = a.label() == "first" ? a : b;
  DataChannel &remote_second = a.label() == "second" ? a : b;
  EXPECT_EQ(remote_first.id(), first.id());
  EXPECT_EQ(remote_second.id(), second.id());

  auto first_messages  = remote_first.messages();
  auto second_messages = remote_second.messages();
  ASSERT_TRUE(finish(first.send(Message::text("alpha"))));
  ASSERT_TRUE(finish(second.send(Message::text("beta"))));
  EXPECT_EQ(expect_ok_message(first_messages).data().to_string().unwrap(), "alpha");
  EXPECT_EQ(expect_ok_message(second_messages).data().to_string().unwrap(), "beta");
}

TEST_F(ChannelTest, BackpressuredWriterCancelsRetriesAndDoesNotDuplicate) {
  Options options;
  options.max_buffered_bytes = 16 * 1024;
  OpenedPair pair(options, {});
  auto       messages = pair.remote().messages();

  const size_t chunk  = 16 * 1024;
  auto         first  = patterned_bytes(chunk, 0);
  auto         second = patterned_bytes(chunk, 1);

  PromiseContext context;
  auto           first_node   = xpp::_::_extract_node(pair.local().send(Message::binary(first)));
  auto           first_result = first_node->poll(context);
  ASSERT_TRUE(first_result);
  ASSERT_TRUE(first_result.unwrap());
  EXPECT_EQ(pair.local().buffered_amount(), chunk);

  auto writer = xpp::_::_extract_node(pair.local().send(Message::binary(second)));
  ASSERT_FALSE(writer->poll(context));

  {
    auto other = pair.local().send(Message::text("busy"));
    auto busy  = finish(std::move(other));
    ASSERT_FALSE(busy);
    EXPECT_EQ(busy.unwrap_err(), Error::Busy);
  }
  EXPECT_TRUE(pair.local().is_open());

  auto canceled = xpp::timeout(0, Promise<Result<void>>(std::move(writer))).await();
  ASSERT_FALSE(canceled);

  auto retried = finish(pair.local().send(Message::binary(second)));
  ASSERT_TRUE(retried);

  auto received_first = expect_ok_message(messages);
  EXPECT_FALSE(received_first.is_text());
  EXPECT_EQ(received_first.data(), first);
  auto received_second = expect_ok_message(messages);
  EXPECT_FALSE(received_second.is_text());
  EXPECT_EQ(received_second.data(), second);

  pair.local().close();
  expect_eof(messages);
}

TEST_F(ChannelTest, ClosingChannelReportsEofAndRejectsNewSends) {
  OpenedPair pair;
  auto       messages = pair.remote().messages();
  auto       copy     = pair.local();
  ASSERT_TRUE(finish(pair.local().send(Message::text("last"))));
  EXPECT_EQ(expect_ok_message(messages).data().to_string().unwrap(), "last");
  pair.local().close();
  EXPECT_FALSE(pair.local().is_open());
  EXPECT_FALSE(copy.is_open());
  expect_eof(messages);

  auto late = finish(copy.send(Message::text("late")));
  ASSERT_FALSE(late);
  EXPECT_EQ(late.unwrap_err(), Error::Closed);
}

TEST_F(ChannelTest, SimultaneousCloseDeliversBothFinalMessagesBeforeEof) {
  OpenedPair pair;
  auto       local  = pair.local().messages();
  auto       remote = pair.remote().messages();
  // Neither endpoint has driven the loop to receive data when it closes.
  ASSERT_TRUE(finish(pair.local().send(Message::text("from offerer"))));
  ASSERT_TRUE(finish(pair.remote().send(Message::text("from answerer"))));
  pair.local().close();
  pair.remote().close();
  EXPECT_FALSE(pair.remote().is_open());
  EXPECT_EQ(finish(pair.local().send(Message::text("late"))).unwrap_err(), Error::Closed);
  EXPECT_EQ(expect_ok_message(local).data().to_string().unwrap(), "from answerer");
  EXPECT_EQ(expect_ok_message(remote).data().to_string().unwrap(), "from offerer");
  expect_eof(local);
  expect_eof(remote);
}

TEST_F(ChannelTest, ConcurrentResetsLeaveAnotherChannelUsableAndIdsReusable) {
  OpenedPair pair;
  auto       incoming = pair.peers.answerer.incoming_channels();
  for (int round = 0; round < 3; ++round) {
    Vec<DataChannel> local;
    Vec<DataChannel> remote;
    for (int i = 0; i < 4; ++i) {
      local.push(take(finish(pair.peers.offerer.open_channel("batch")), "Open failed"));
      auto next = finish(incoming.next());
      ASSERT_TRUE(next);
      remote.push(take(std::move(next).unwrap(), "Accept failed"));
      EXPECT_EQ(local[i].id(), pair.local().id() + 2 * (i + 1));
      EXPECT_EQ(remote[i].id(), local[i].id());
    }
    // Leave a distinct final message in flight in both directions. Vary
    // which peer initiates the reset and close in opposite stream order.
    for (size_t i = 0; i < local.len(); ++i) {
      ASSERT_TRUE(finish(local[i].send(Message::binary(patterned_bytes(32, 2 * i)))));
      ASSERT_TRUE(finish(remote[i].send(Message::binary(patterned_bytes(32, 2 * i + 1)))));
    }
    for (size_t i = 0; i < local.len(); ++i) {
      if (round != 1) local[i].close();
      if (round != 0) remote[remote.len() - 1 - i].close();
    }
    ASSERT_TRUE(finish(pair.local().send(Message::text("still open"))));
    auto messages = pair.remote().messages();
    EXPECT_EQ(expect_ok_message(messages).data().to_string().unwrap(), "still open");
    for (size_t i = 0; i < local.len(); ++i) {
      auto receiver = remote[i].messages();
      auto sender   = local[i].messages();
      EXPECT_EQ(expect_ok_message(receiver).data(), patterned_bytes(32, 2 * i));
      EXPECT_EQ(expect_ok_message(sender).data(), patterned_bytes(32, 2 * i + 1));
      expect_eof(receiver);
      expect_eof(sender);
    }
  }
}

TEST_F(ChannelTest, NegotiatedStreamsCoverEveryChannelAndRejectExcessOpens) {
  Pair             pair;
  auto             incoming = pair.answerer.incoming_channels();
  Vec<DataChannel> channels;
  for (size_t i = 0; i + 1 < XDC_MAX_CHANNELS; ++i) {
    auto opened = finish(pair.offerer.open_channel("many"));
    ASSERT_TRUE(opened) << "channel " << i;
    channels.push(std::move(opened).unwrap());
  }
  // Both peers reserve their last slot before either remote OPEN arrives.
  // Refuse each request without leaving either opener waiting for an ACK.
  auto simultaneous =
    finish(all(pair.offerer.open_channel("left"), pair.answerer.open_channel("right")));
  EXPECT_EQ(xpp::get<0>(simultaneous).unwrap_err(), Error::Closed);
  EXPECT_EQ(xpp::get<1>(simultaneous).unwrap_err(), Error::Closed);
  channels.push(take(finish(pair.offerer.open_channel("last")), "last slot not reclaimed"));
  EXPECT_EQ(finish(pair.offerer.open_channel("excess")).unwrap_err(), Error::Transport);
  for (const auto &channel : channels) {
    auto remote = finish(incoming.next_result());
    ASSERT_TRUE(remote && remote.unwrap());
    EXPECT_EQ(remote.unwrap().unwrap().id(), channel.id());
  }
}

TEST_F(ChannelTest, CreateRejectsZeroLimits) {
  Options message_limit;
  message_limit.max_message_bytes = 0;
  expect_invalid_options(message_limit);
  Options buffered_limit;
  buffered_limit.max_buffered_bytes = 0;
  expect_invalid_options(buffered_limit);
  Options inbox_count;
  inbox_count.max_incoming_messages = 0;
  expect_invalid_options(inbox_count);
  inbox_count.max_incoming_messages = SIZE_MAX;
  expect_invalid_options(inbox_count);
  Options inbox_bytes;
  inbox_bytes.max_incoming_bytes = 0;
  expect_invalid_options(inbox_bytes);
}

} // namespace
} // namespace p2p
} // namespace xpp
