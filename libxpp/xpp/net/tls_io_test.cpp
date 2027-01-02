/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include "tls_io.h"

#include <cerrno>
#include <cstring>
#include <utility>

#include <xpp/net/tcp.h>
#include <xpp/promise/combinators.h>
#include <xpp/runtime.h>
#include <xpp/test.h>

#include <x/quic/test_cert.h>

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
namespace xpp {
namespace net {
namespace {

class TlsIoTest : public xpp::test::Fixture {
protected:
  void set_up() override {
    quic_test::Certificate cert;
    ASSERT_TRUE(cert.create());
    TlsContext server(TlsConfig::server(cert.cert, cert.key).with_skip_verify(true));
    TlsContext tls(TlsConfig::client().with_ca(cert.cert));
    ASSERT_TRUE(server);
    ASSERT_TRUE(tls);
    xTcpListenerConf conf{};
    conf.tls_ctx  = server.raw();
    auto accepted = async<xTcpConn>();
    auto accept   = [](xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
      static_cast<PromiseResolver<xTcpConn> *>(arg)->resolve(conn);
    };
    auto listener = xTcpListenerCreate("127.0.0.1", 0, &conf, accept, &accepted.second);
    ASSERT_TRUE(listener);
    auto address = sockname(xSocketFd(xTcpListenerSocket(listener))).unwrap();
    auto result  = timeout(5000, TcpStream::connect(address, tls)).await();
    auto conn    = timeout(5000, std::move(accepted.first)).await();
    xTcpListenerDestroy(listener);
    ASSERT_TRUE(conn);
    peer = _::OwnedSocket(conn.unwrap());
    ASSERT_TRUE(result);
    ASSERT_TRUE(result.unwrap());
    client = std::move(result).unwrap().unwrap();
  }

  EventLoop      loop;
  WaitScope      scope{loop};
  TcpStream      client;
  _::OwnedSocket peer;
};

TEST_F(TlsIoTest, OwnerDrivesBothDirectionsForRemoteWorkers) {
  auto    runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  char    out[4]{}, reply[3]{};
  auto    reading = runtime.spawn([&] { return client.read(reply, sizeof(reply)); });
  auto    sending = runtime.spawn([&] { return client.write("ping", 4); });
  auto    write   = peer.tcp_io(xEvent_Write, nullptr, "ack", 3);
  auto    read    = peer.tcp_io(xEvent_Read, out, nullptr, sizeof(out));
  auto    sent    = timeout(5000, sending.join()).await();
  ASSERT_TRUE(sent);
  ASSERT_EQ(sent.unwrap().unwrap(), 4u);
  ASSERT_EQ(timeout(5000, std::move(read)).await().unwrap().unwrap(), 4u);
  ASSERT_EQ(timeout(5000, std::move(write)).await().unwrap().unwrap(), 3u);
  ASSERT_EQ(timeout(5000, reading.join()).await().unwrap().unwrap(), 3u);
  EXPECT_EQ(std::memcmp(out, "ping", 4), 0);
  EXPECT_EQ(std::memcmp(reply, "ack", 3), 0);
  auto check = runtime.spawn([&] {
    EXPECT_EQ(client.try_read(reply, 1), -1);
    EXPECT_EQ(errno, EOPNOTSUPP);
    EXPECT_EQ(client.try_write(out, 1), -1);
    EXPECT_EQ(errno, EOPNOTSUPP);
  });
  check.join().await();
}

TEST_F(TlsIoTest, CancelAfterDecryptionPreservesPartialReadsAndCallerStorage) {
  char discarded[5] = {};
  auto request      = xpp::_::_extract_node(client.read(discarded, sizeof(discarded)));
  auto notified     = async<void>();
  auto wake         = PromiseWaker::create_with_wake_cb(
    [](void *arg) { static_cast<PromiseResolver<void> *>(arg)->resolve(); }, &notified.second);
  PromiseContext cx(wake);
  ASSERT_FALSE(request->poll(cx));
  EXPECT_EQ(client.try_read(discarded, 1), -1);
  EXPECT_EQ(errno, EBUSY);
  ASSERT_EQ(timeout(5000, peer.tcp_io(xEvent_Write, nullptr, "hello", 5)).await().unwrap().unwrap(),
            5u);
  ASSERT_TRUE(timeout(5000, std::move(notified.first)).await());
  request.reset();
  EXPECT_EQ(discarded[0], 0);
  { auto never_polled = client.read(discarded, 1); }
  EXPECT_EQ(discarded[0], 0);
  char received[5]{};
  ASSERT_EQ(client.read(received, 2).await().unwrap(), 2u);
  ASSERT_EQ(client.try_read(received + 2, 3), 3);
  EXPECT_EQ(std::memcmp(received, "hello", 5), 0);
}

TEST_F(TlsIoTest, AbandonBeforeDispatchAndBoundTheAcceptedPrefix) {
  {
    auto dropped = client.write("dropped", 7);
    EXPECT_EQ(client.try_write("x", 1), -1);
    EXPECT_EQ(errno, EBUSY);
  }
  char input[32768];
  std::memset(input, 7, sizeof(input));
  auto pending = client.write(input, sizeof(input));
  std::memset(input, 9, sizeof(input));
  char output[16384]{};
  auto read = peer.tcp_io(xEvent_Read, output, nullptr, sizeof(output));
  auto size = timeout(5000, std::move(pending)).await().unwrap().unwrap();
  ASSERT_GT(size, 0u);
  ASSERT_LE(size, sizeof(output));
  ASSERT_EQ(timeout(5000, std::move(read)).await().unwrap().unwrap(), size);
  EXPECT_EQ(output[0], 7);
  EXPECT_EQ(output[size - 1], 7);
}

TEST_F(TlsIoTest, ClosedBeforeRetrySettlesBothDirections) {
  char buffer[16]{};
  auto read = client.read(buffer, sizeof(buffer));
  loop.run(RunMode::NoWait);
  auto write = client.write("goodbye", 7);
  client.close();
  EXPECT_EQ(read.await().unwrap_err().raw_os_error(), EBADF);
  EXPECT_EQ(write.await().unwrap_err().raw_os_error(), EBADF);
  EXPECT_EQ(buffer[0], 0);
}

} // namespace
} // namespace net
} // namespace xpp
#endif
