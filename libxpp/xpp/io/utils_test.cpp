/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * utils_test.cpp — Tests for xpp::io::read_all and copy.
 */

#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <string>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/io/utils.h>
#include <xpp/net/tcp.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/test.h>
#include <xpp/vec.h>

namespace xpp {
namespace {

class IoUtilCoroutineTest : public xpp::test::Fixture {
protected:
  EventLoop   loop;
  WaitScope   scope{loop};
  std::string path;

  void make_temp_file() {
    auto scratch = xpp::test::temp_dir();
    REQUIRE(scratch) << scratch.unwrap_err();
    std::string name = std::string(scratch->to_c_string().unwrap().c_str()) + "/xpp_io_XXXXXX";
    int         fd   = ::mkstemp(name.data());
    ASSERT_GE(fd, 0);
    path = std::move(name);
    ASSERT_EQ(::close(fd), 0);
  }

  void tear_down() override {
    if (!path.empty()) EXPECT_EQ(::unlink(path.c_str()), 0);
  }
};

Promise<io::Result<net::TcpStream>> tcp_input() {
  auto listener = co_await net::TcpListener::bind("127.0.0.1:0");
  if (!listener) co_return err(listener.unwrap_err());
  auto addr = listener->local_addr();
  if (!addr) co_return err(io::Error(io::ErrorKind::AddrNotAvailable));
  auto [server, client] = co_await all(listener->accept(), net::TcpStream::connect(addr.unwrap()));
  if (!server) co_return err(server.unwrap_err());
  if (!client) co_return err(client.unwrap_err());
  auto sent = co_await io::write_all(server->first, "hello", 5);
  if (!sent) co_return err(sent.unwrap_err());
  server->first.close();
  co_return std::move(client);
}

Promise<io::Result<Vec<uint8_t>>> read_tcp() {
  auto input = co_await tcp_input();
  if (!input) co_return err(input.unwrap_err());
  co_return co_await io::read_all(*input);
}

TEST_F(IoUtilCoroutineTest, ReadAllTcp) {
  auto data = read_tcp().await();
  ASSERT_TRUE(data.is_ok()) << data.unwrap_err().message();
  ASSERT_EQ(data->len(), 5u);
  EXPECT_EQ(std::memcmp(data->data(), "hello", 5), 0);
}

Promise<io::Result<Vec<uint8_t>>> copy_tcp_to_file(const char *path) {
  auto input = co_await tcp_input();
  if (!input) co_return err(input.unwrap_err());
  auto output = co_await fs::File::create(path);
  if (!output) co_return err(output.unwrap_err());
  auto copied = co_await io::copy(*input, *output);
  if (!copied) co_return err(copied.unwrap_err());
  auto closed = co_await output->close();
  if (!closed) co_return err(closed.unwrap_err());

  auto file = co_await fs::File::open(path);
  if (!file) co_return err(file.unwrap_err());
  co_return co_await file->read_all();
}

TEST_F(IoUtilCoroutineTest, CopyTcpToFile) {
  ASSERT_NO_FATAL_FAILURE(make_temp_file());
  auto data = copy_tcp_to_file(path.c_str()).await();
  ASSERT_TRUE(data.is_ok()) << data.unwrap_err().message();
  ASSERT_EQ(data->len(), 5u);
  EXPECT_EQ(std::memcmp(data->data(), "hello", 5), 0);
}

Promise<io::Result<void>> file_cursor_read(const char *path) {
  auto output = co_await fs::File::create(path);
  if (!output) co_return err(output.unwrap_err());
  auto written = co_await output->write_all("hello", 5);
  if (!written) co_return written;
  auto closed = co_await output->close();
  if (!closed) co_return closed;

  auto file = co_await fs::File::open(path);
  if (!file) co_return err(file.unwrap_err());
  char bytes[3] = {};
  auto first    = co_await file->read(bytes, 3);
  if (!first) co_return err(first.unwrap_err());
  EXPECT_EQ(*first, 3u);
  EXPECT_EQ(std::memcmp(bytes, "hel", 3), 0);

  auto second = co_await file->read(bytes, 3);
  if (!second) co_return err(second.unwrap_err());
  EXPECT_EQ(*second, 2u);
  EXPECT_EQ(std::memcmp(bytes, "lo", 2), 0);

  auto eof = co_await file->read(bytes, 1);
  if (!eof) co_return err(eof.unwrap_err());
  EXPECT_EQ(*eof, 0u);
  co_return co_await file->close();
}

TEST_F(IoUtilCoroutineTest, FileCursorRead) {
  ASSERT_NO_FATAL_FAILURE(make_temp_file());
  auto result = file_cursor_read(path.c_str()).await();
  ASSERT_TRUE(result.is_ok()) << result.unwrap_err().message();
}

} // namespace
} // namespace xpp
