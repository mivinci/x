#include <cstring>
#include <utility>

#include <gtest/gtest.h>
#include <xpp/io/duplex.h>
#include <xpp/io/split.h>
#include <xpp/net/tcp.h>
#include <xpp/net/test_helpers.h>
#include <xpp/promise.h>
#include <xpp/promise_combinators.h>

using xpp::net::TcpListener;
using xpp::net::TcpStream;

xpp::Promise<void> do_split_concurrent_read_write() {
  uint16_t port = get_free_port();
  auto     lr = co_await xpp::net::TcpListener::bind(("127.0.0.1:" + std::to_string(port)).c_str());
  TcpListener listener = std::move(lr).unwrap();

  auto server = listener.accept();
  auto client = xpp::net::TcpStream::connect(("127.0.0.1:" + std::to_string(port)).c_str());

  auto [sp, cr] = co_await xpp::all(std::move(server), std::move(client));
  EXPECT_TRUE(sp.is_ok());
  EXPECT_TRUE(cr.is_ok());
  if (!sp.is_ok() || !cr.is_ok()) co_return;
  auto      accepted = std::move(sp).unwrap();
  TcpStream sc       = std::move(accepted.first);
  TcpStream cc       = std::move(cr).unwrap();

  auto wrote = co_await sc.write("hello", 5);
  EXPECT_TRUE(wrote.is_ok());

  // Split the client into reader and writer
  auto [reader, writer] = xpp::io::split(std::move(cc));

  // Read from split reader, write from split writer — concurrent
  auto wp     = writer.write("pong", 4);
  char buf[8] = {};
  auto rp     = reader.read(buf, sizeof(buf));

  auto [w, r] = co_await xpp::all(std::move(wp), std::move(rp));
  EXPECT_TRUE(w.is_ok());
  EXPECT_TRUE(r.is_ok());
  if (!w.is_ok() || !r.is_ok()) co_return;
  EXPECT_EQ(*w, 4u);
  EXPECT_EQ(*r, 5u);
  co_return;
}

TEST(SplitTest, ConcurrentReadWrite) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  do_split_concurrent_read_write().await();
}

TEST(SplitTest, EmptyAndMovedFromHalvesReportBadDescriptor) {
  using Stream = xpp::io::DuplexStream;
  xpp::io::ReadHalf<Stream>  reader;
  xpp::io::WriteHalf<Stream> writer;
  char                       byte;
  EXPECT_EQ(reader.read(&byte, 1).await().unwrap_err().kind(), xpp::io::ErrorKind::BadDescriptor);
  EXPECT_EQ(writer.flush().await().unwrap_err().kind(), xpp::io::ErrorKind::BadDescriptor);
  auto pipe   = xpp::io::duplex(8);
  auto halves = xpp::io::split(std::move(pipe.first));
  reader      = std::move(halves.first);
  writer      = std::move(halves.second);
  auto sent   = writer.write("a", 1).await();
  ASSERT_TRUE(sent.is_ok());
  EXPECT_EQ(*sent, 1u);
  auto read  = halves.first.read(&byte, 1).await();
  auto write = halves.second.write("b", 1).await();
  ASSERT_TRUE(read.is_err());
  ASSERT_TRUE(write.is_err());
  EXPECT_EQ(read.unwrap_err().kind(), xpp::io::ErrorKind::BadDescriptor);
  EXPECT_EQ(write.unwrap_err().kind(), xpp::io::ErrorKind::BadDescriptor);
}

TEST(SplitTest, RejectsNullBufferAndFlushes) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto [a, b]           = xpp::io::duplex(32);
  auto [reader, writer] = xpp::io::split(std::move(a));

  auto invalid_read = reader.read(nullptr, 1).await();
  ASSERT_TRUE(invalid_read.is_err());
  EXPECT_EQ(invalid_read.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  auto invalid = writer.write(nullptr, 1).await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), xpp::io::ErrorKind::InvalidInput);

  auto wrote = writer.write("ok", 2).await();
  ASSERT_TRUE(wrote.is_ok());
  ASSERT_TRUE(writer.flush().await().is_ok());

  char buf[2]    = {};
  auto read_to_b = b.read(buf, sizeof(buf)).await();
  ASSERT_TRUE(read_to_b.is_ok());
  EXPECT_EQ(*read_to_b, 2u);
  EXPECT_EQ(std::memcmp(buf, "ok", 2), 0);

  auto wrote_by_b = b.write("in", 2).await();
  ASSERT_TRUE(wrote_by_b.is_ok());
  auto read = reader.read(buf, sizeof(buf)).await();
  ASSERT_TRUE(read.is_ok());
  EXPECT_EQ(*read, 2u);
  EXPECT_EQ(std::memcmp(buf, "in", 2), 0);

  struct BrokenStream {
    xpp::Promise<xpp::io::Result<size_t>> read(void *, size_t) {
      return xpp::resolve(xpp::io::Result<size_t>(xpp::ok, 0));
    }
    xpp::Promise<xpp::io::Result<size_t>> write(const void *, size_t) {
      return xpp::resolve(
        xpp::io::Result<size_t>(xpp::err, xpp::io::Error(xpp::io::ErrorKind::BrokenPipe)));
    }
    xpp::Promise<xpp::io::Result<void>> flush() {
      return xpp::resolve(xpp::io::Result<void>(xpp::ok));
    }
  };
  auto broken = xpp::io::split(BrokenStream{});
  auto closed = broken.second.write("x", 1).await();
  ASSERT_TRUE(closed.is_err());
  EXPECT_EQ(closed.unwrap_err().kind(), xpp::io::ErrorKind::BrokenPipe);
}
