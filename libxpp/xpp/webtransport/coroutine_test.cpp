/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <xpp/compiler.h>
#include <xpp/webtransport.h>

#if defined(X_HAS_WEBTRANSPORT) && XPP_HAS_COROUTINES

#include <cstdio>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/bytes.h>
#include <xpp/event.h>
#include <xpp/http/server.h>
#include <xpp/http/test/server.h>
#include <xpp/io/utils.h>
#include <xpp/net/tls.h>
#include <xpp/option.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/quic/stream.h>
#include <xpp/result.h>
#include <xpp/string.h>
#include <xpp/tuple.h>

#include <x/quic/test_cert.h>

namespace xpp {
namespace {

struct Echo {
  PromiseResolver<Bytes> received;

  Promise<quic::Result<void>> operator()(wt::Session session) {
    auto bi = co_await session.incoming_bi().next_result();
    if (!bi || !*bi) co_return err(session.error());
    auto &stream = bi->unwrap();
    if (!co_await io::copy(stream, stream)) co_return err(stream.read_error());
    if (auto done = stream.finish(); !done) co_return done;

    auto uni = co_await session.incoming_uni().next_result();
    if (!uni || !*uni) co_return err(session.error());
    XPP_IF_OK(data, co_await io::read_all(uni->unwrap())) {
      // The move-only handler must still own its resolver after both suspensions.
      received.resolve(Bytes::from(std::move(*data)));
      co_return ok;
    }
    co_return err(uni->unwrap().read_error());
  }
};

Promise<bool> exchange(Str url, const wt::Options &options) {
  auto client = co_await wt::connect(url, options);
  if (!client) co_return false;
  auto bi = co_await client->open_bi();
  if (!bi) co_return false;
  if (!co_await io::write_all(*bi, "echo", 4)) co_return false;
  if (!bi->finish()) co_return false;
  auto echoed = co_await io::read_all(*bi);
  if (!echoed || Bytes::from(std::move(*echoed)) != Bytes::from("echo")) co_return false;

  // The handler can finish CONNECT only after the reply and its FIN reached us.
  auto uni = co_await client->open_uni();
  if (!uni) co_return false;
  if (!co_await io::write_all(*uni, "received", 8)) co_return false;
  if (!uni->finish()) co_return false;
  auto end = co_await all(client->incoming_bi().next(), client->incoming_uni().next(),
                          client->datagrams().next());
  co_return !xpp::get<0>(end) && !xpp::get<1>(end) && !xpp::get<2>(end);
}

TEST(WebTransportCoroutineTest, MoveOnlyHandlerEchoesAndClosesAfterUnidirectionalReceipt) {
  EventLoop              loop;
  WaitScope              scope(loop);
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  auto               receipt = async<Bytes>();
  http::test::Server server([&](http::ServerBuilder &builder) {
    builder.http3().tls(net::TlsConfig::server(cert.cert, cert.key));
    builder.route("CONNECT /echo", [&receipt](http::Request req) {
      return wt::accept(std::move(req), Echo{std::move(receipt.second)});
    });
  });
  ASSERT_NE(server.port(), 0);
  char url[64];
  std::snprintf(url, sizeof(url), "https://127.0.0.1:%u/echo",
                static_cast<unsigned>(server.port()));
  wt::Options options;
  options.ca  = PathBuf(cert.cert);
  auto result = timeout(5000, exchange(Str::from_utf8(url).unwrap(), options)).await();
  ASSERT_TRUE(result) << "WebTransport exchange timed out";
  ASSERT_TRUE(result.unwrap());
  XPP_IF_SOME(bytes, timeout(0, std::move(receipt.first)).await()) {
    EXPECT_EQ(*bytes, Bytes::from("received"));
  }
  else {
    FAIL() << "The handler returned before reading the receipt";
  }
}

} // namespace
} // namespace xpp

#endif // X_HAS_WEBTRANSPORT && XPP_HAS_COROUTINES
