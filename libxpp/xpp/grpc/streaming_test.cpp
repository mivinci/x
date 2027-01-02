/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <utility>

#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/grpc.h>
#include <xpp/grpc/test/message.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/net/tcp.h>
#include <xpp/option.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/service.h>
#include <xpp/stream.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sync/notify.h>
#include <xpp/task/scope.h>
#include <xpp/test.h>

namespace xpp {
namespace grpc {
namespace {

using test::Message;
using Reply = Result<Message>;

Promise<void> expect_message(Messages<Message> &replies, const char *data) {
  return replies.next().then([data](Option<Reply> item) {
    ASSERT_TRUE(item && item.unwrap());
    EXPECT_EQ(item.unwrap()->data, Bytes::from(data));
  });
}

Promise<void> expect_end(Messages<Message> &replies) {
  return replies.next().then([](Option<Reply> item) { EXPECT_FALSE(item); });
}

class GrpcStreaming : public xpp::test::Fixture {
protected:
  EventLoop        loop;
  WaitScope        wait{loop};
  net::TcpListener listener;
  Server           server;
  Option<Channel>  client;

  void set_up() override {
    auto bound = net::TcpListener::bind("127.0.0.1:0").await();
    ASSERT_TRUE(bound);
    listener  = std::move(bound).unwrap();
    auto addr = listener.local_addr();
    ASSERT_TRUE(addr);
    auto builder = http::Client::builder();
    builder.proxy("").max_connections_per_origin(1);
    auto connected =
      Channel::connect(http::test::url_for(addr.unwrap().port(), ""), std::move(builder));
    ASSERT_TRUE(connected);
    client = std::move(connected).unwrap();
  }

  Messages<Message> chat(sync::mpsc::Receiver<Message> input, CallOptions options = {}) {
    server.method<Message, Message, true, true>(
      "/pkg.Echo/Chat", [](Messages<Message> requests) { return requests; });
    return client.unwrap().streaming<Message>(
      "/pkg.Echo/Chat", stream::from_receiver(std::move(input)), std::move(options));
  }

  void run(Promise<void> check) {
    sync::Notify            ready;
    sync::CancellationToken stop;
    http::ServeOptions      options;
    options.on_ready = [&] { ready.notify_one(); };
    options.shutdown = stop.cancelled();
    auto exchange =
      ready.notified().then([&] { return std::move(check); }).then([&] { stop.cancel(); });
    auto root = task::scope_for(5000, [&](task::Scope group) {
      group.spawn_local([&] { return std::move(exchange); }).detach();
      return grpc::serve(std::move(listener), std::move(server), std::move(options));
    });
    auto done = root.await();
    ASSERT_TRUE(done);
    EXPECT_TRUE(done.unwrap());
  }
};

TEST_F(GrpcStreaming, ServerStreamReportsLateFailureOnceAfterBothMessages) {
  auto output = sync::mpsc::channel<Reply>(2);
  server.method<Message, Message, false, true>("/pkg.Echo/Watch", [&](Message request) {
    EXPECT_TRUE(output.first.try_send(ok(std::move(request))));
    EXPECT_TRUE(output.first.try_send(ok(Message{})));
    return stream::from_receiver(std::move(output.second));
  });
  auto replies = client.unwrap().streaming<Message>("/pkg.Echo/Watch", Message{Bytes::from("one")});
  run(expect_message(replies, "one")
        .then([&] { return expect_message(replies, ""); })
        .then([&] {
          EXPECT_TRUE(output.first.try_send(err(Status(Code::DataLoss, "lost 50%"))));
          return replies.next_result();
        })
        .then([](Result<Option<Message>> last) {
          ASSERT_TRUE(last.is_err());
          EXPECT_EQ(last.unwrap_err().code(), Code::DataLoss);
          EXPECT_EQ(last.unwrap_err().message(), "lost 50%");
        })
        .then([&] { return expect_end(replies); }));
}

TEST_F(GrpcStreaming, ClientStreamConsumesTheFirstMessageBeforeHalfClose) {
  sync::Notify received;
  server.method<Message, Message, true, false>("/pkg.Echo/Collect", [&](Messages<Message> input) {
    return std::move(input)
      .fold(0,
            [&](int count, Reply item) {
              EXPECT_TRUE(item && item->data == Bytes::from(count ? "last" : "first"));
              if (!count) received.notify_one();
              return count + 1;
            })
      .then([](int count) {
        EXPECT_EQ(count, 2);
        return Message{Bytes::from("done")};
      });
  });
  auto upload = sync::mpsc::channel<Message>(1);
  ASSERT_TRUE(upload.first.try_send(Message{Bytes::from("first")}));
  auto finish = received.notified().then([&] {
    EXPECT_TRUE(upload.first.try_send(Message{Bytes::from("last")}));
    upload.first.close();
  });
  auto call   = client.unwrap().unary<Message>("/pkg.Echo/Collect",
                                               stream::from_receiver(std::move(upload.second)));
  run(all(std::move(finish), call.then([](Reply reply) {
    ASSERT_TRUE(reply);
    EXPECT_EQ(reply->data, Bytes::from("done"));
  })));
}

TEST_F(GrpcStreaming, DuplexResumesAfterDroppingAPendingReadAndDrainsAfterHalfClose) {
  auto upload = sync::mpsc::channel<Message>(1);
  ASSERT_TRUE(upload.first.try_send(Message{Bytes::from("first")}));
  auto replies = chat(std::move(upload.second));
  run(expect_message(replies, "first")
        .then([&] { return timeout(0, replies.next()); })
        .then([&](Option<Option<Reply>> read) {
          EXPECT_FALSE(read);
          EXPECT_TRUE(upload.first.try_send(Message{Bytes::from("last")}));
          upload.first.close();
          return expect_message(replies, "last");
        })
        .then([&] { return expect_end(replies); }));
}

TEST_F(GrpcStreaming, CancellingAWaitingStreamReleasesTheServerPermitForUnary) {
  ServicePolicy policy;
  policy.concurrency_limit(1);
  // Wait on the same permit without racing the server's processing of RST_STREAM.
  auto released = policy.wrap([] {});
  server.policy(policy.load_shed());
  server.method<Message, Message, false, false>("/pkg.Echo/Ping", [](Message m) { return m; });
  auto upload = sync::mpsc::channel<Message>(1);
  ASSERT_TRUE(upload.first.try_send(Message{Bytes::from("ready")}));
  sync::CancellationToken cancel;
  CallOptions             options;
  options.cancellation = cancel;
  auto &channel        = client.unwrap();
  auto  replies        = chat(std::move(upload.second), std::move(options));
  run(expect_message(replies, "ready")
        .then([&] {
          auto pending = replies.next_result().then([](Result<Option<Message>> item) {
            ASSERT_TRUE(item.is_err());
            EXPECT_EQ(item.unwrap_err().code(), Code::Cancelled);
          });
          auto probe   = channel.unary<Message>("/pkg.Echo/Ping", Message{}).then([&](Reply reply) {
            EXPECT_TRUE(reply.is_err() && reply.unwrap_err().code() == Code::ResourceExhausted);
            cancel.cancel();
          });
          return all(std::move(pending), std::move(probe));
        })
        .then([&] { return expect_end(replies); })
        .then([&] { return released(); })
        .then([&](ServiceResult<void> result) {
          EXPECT_TRUE(result);
          return channel.unary<Message>("/pkg.Echo/Ping", Message{Bytes::from("after")});
        })
        .then([&](Reply reply) {
          ASSERT_TRUE(reply);
          EXPECT_EQ(reply->data, Bytes::from("after"));
          auto late = upload.first.try_send(Message{});
          ASSERT_TRUE(late.is_err());
          EXPECT_EQ(late.unwrap_err().kind, sync::mpsc::TrySendError<Message>::Closed);
        }));
}

} // namespace
} // namespace grpc
} // namespace xpp
