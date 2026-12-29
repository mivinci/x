/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <utility>

#include <gtest/gtest.h>
#include <xpp/http/client.h>
#include <xpp/http/test/server.h>
#include <xpp/http/trailers.h>
#include <xpp/sync/mpsc.h>

namespace xpp {
namespace http {
namespace {

class HttpTrailers : public ::testing::Test {
protected:
  EventLoop loop;
  WaitScope scope{loop};
  Client    client = Client::builder()
                    .proxy("")
                    .http2_prior_knowledge()
                    .max_connections(1)
                    .timeout(5000)
                    .build()
                    .unwrap();
};

TEST_F(HttpTrailers, EmptyAndFixedBodiesKeepHeadersSeparate) {
  test::Server server([](Request request) {
    HeaderMap fields;
    fields.insert("x-note", "first");
    fields.insert("X-Note", "second");
    return Response::builder()
      .header("X-Note", "initial")
      .trailers(std::move(fields))
      .body(request.url() == "/empty" ? "" : "data");
  });
  for (bool empty : {true, false}) {
    auto received = client.get(test::url_for(server.port(), empty ? "/empty" : "/fixed")).await();
    ASSERT_TRUE(received);
    auto response = std::move(received).unwrap();
    ASSERT_TRUE(response.header("x-note"));
    EXPECT_EQ(response.header("x-note").unwrap(), "initial");
    auto body = response.text().await();
    ASSERT_TRUE(body);
    EXPECT_EQ(body.unwrap(), empty ? "" : "data");
    auto values = response.trailers().get_all("X-note");
    ASSERT_EQ(values.size(), 2u);
    auto it = values.begin();
    EXPECT_EQ(*it, "first");
    ++it;
    EXPECT_EQ(*it, "second");
  }
}

TEST_F(HttpTrailers, ProducerPublishesAfterClientReceivedFirstChunk) {
  auto         pipe = sync::mpsc::channel<Bytes>(1);
  Trailers     final_fields;
  test::Server server([&](Request) {
    return Response::builder()
      .trailers(final_fields)
      .body(Body::from_channel(std::move(pipe.second)));
  });
  ASSERT_TRUE(pipe.first.try_send(Bytes::from("first")));
  auto received = client.get(server.url()).await();
  ASSERT_TRUE(received);
  auto response = std::move(received).unwrap();
  auto stream   = response.into_body().into_stream();
  auto first    = stream.next_result().await();
  ASSERT_TRUE(first && first.unwrap());
  EXPECT_EQ(first.unwrap().unwrap(), Bytes::from("first"));
  EXPECT_TRUE(response.trailers().empty());
  HeaderMap fields;
  fields.insert("x-result", "done");
  ASSERT_TRUE(pipe.first.try_send(Bytes::from("second")));
  ASSERT_TRUE(final_fields.publish(std::move(fields)));
  EXPECT_FALSE(final_fields.publish(HeaderMap{}));
  pipe.first.close();
  auto second = stream.next_result().await();
  ASSERT_TRUE(second && second.unwrap());
  EXPECT_EQ(second.unwrap().unwrap(), Bytes::from("second"));
  auto end = stream.next_result().await();
  ASSERT_TRUE(end) << end.unwrap_err().message();
  ASSERT_FALSE(*end);
  ASSERT_TRUE(response.trailers().get("x-result"));
  EXPECT_EQ(response.trailers().get("x-result").unwrap(), "done");
}

TEST_F(HttpTrailers, InvalidOrUnsupportedTrailersFailBeforePublishingBody) {
  test::Server server([](Request request) {
    HeaderMap fields;
    fields.insert(request.version() == Version::H2 ? "content-length" : "x-note", "5");
    return Response::builder().trailers(std::move(fields)).body("hello");
  });
  auto         h1 = Client::builder().http1_only().proxy("").timeout(5000).build().unwrap();
  for (const auto *sender : {&client, &h1}) {
    auto result = sender->get(server.url()).await();
    ASSERT_FALSE(result);
    ASSERT_TRUE(result.unwrap_err().status());
    EXPECT_EQ(result.unwrap_err().status().unwrap(), StatusCode::InternalServerError);
  }
}

} // namespace
} // namespace http
} // namespace xpp
