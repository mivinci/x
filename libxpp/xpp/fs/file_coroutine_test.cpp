/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file_coroutine_test.cpp — C++20 coroutine tests for xpp::fs::File.
 */
#include <sys/stat.h>
#include <unistd.h>

#include <cctype>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <string>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/test.h>

namespace {

using xpp::Promise;
using xpp::fs::File;
using xpp::io::ErrorKind;
using xpp::io::Result;

/* ── Test fixture ──────────────────────────────────────────────────── */

class FsCoroutineTest : public xpp::test::Fixture {
protected:
  std::string m_path;

  void set_up() override {
    auto scratch = xpp::test::temp_dir();
    REQUIRE(scratch) << scratch.unwrap_err();
    m_path = std::string(scratch->to_c_string().unwrap().c_str()) + "/xpp_fs_coro_XXXXXX";
    int fd = mkstemp(m_path.data());
    ASSERT_GE(fd, 0);
    close(fd);
  }

  void tear_down() override {
    unlink(m_path.c_str());
  }

  template <size_t N> void write_file(const char (&content)[N]) {
    std::ofstream f(m_path, std::ios::binary | std::ios::trunc);
    f.write(content, N - 1);
    f.close();
    EXPECT_TRUE(f.good());
  }
};

/* ── Coroutine: open + read ────────────────────────────────────────── */

Promise<Result<xpp::String>> coro_read_file(const char *path) {
  auto file = co_await File::open(path);
  if (!file) co_return xpp::err(file.unwrap_err());
  co_return co_await file->read_to_string();
}

TEST_F(FsCoroutineTest, OpenAndRead) {
  write_file("coroutine content");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto content = coro_read_file(m_path.c_str()).await();
  ASSERT_TRUE(content.is_ok());
  EXPECT_EQ(*content, "coroutine content");
}

TEST_F(FsCoroutineTest, EmptyTextAndMissingFile) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto empty = coro_read_file(m_path.c_str()).await();
  ASSERT_TRUE(empty.is_ok());
  EXPECT_TRUE(empty->empty());

  ASSERT_EQ(::unlink(m_path.c_str()), 0);
  auto missing = coro_read_file(m_path.c_str()).await();
  ASSERT_TRUE(missing.is_err());
  EXPECT_EQ(missing.unwrap_err().kind(), ErrorKind::NotFound);
  EXPECT_EQ(missing.unwrap_err().raw_os_error(), ENOENT);
}

TEST_F(FsCoroutineTest, ReadValidatesUtf8BeyondEmbeddedNul) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  const char utf8[] = "a\0\xc3\xa9";
  write_file(utf8);
  auto text = coro_read_file(m_path.c_str()).await();
  ASSERT_TRUE(text.is_ok());
  ASSERT_EQ(text->len(), sizeof(utf8) - 1);
  EXPECT_EQ(text->char_len(), 3u);
  EXPECT_EQ(std::memcmp(text->as_bytes().data(), utf8, sizeof(utf8) - 1), 0);

  write_file("a\0\xc3");
  auto truncated = coro_read_file(m_path.c_str()).await();
  ASSERT_TRUE(truncated.is_err());
  EXPECT_EQ(truncated.unwrap_err().kind(), ErrorKind::InvalidData);
  EXPECT_EQ(truncated.unwrap_err().raw_os_error(), 0);
}

/* ── Coroutine: create + write + close ─────────────────────────────── */

Promise<Result<void>> coro_write_file(const char *path, xpp::String data) {
  auto file = co_await File::create(path);
  if (!file) co_return xpp::err(file.unwrap_err());
  auto written = co_await file->write(data, 0);
  if (!written) co_return xpp::err(written.unwrap_err());
  EXPECT_EQ(*written, data.len());
  co_return co_await file->close();
}

TEST_F(FsCoroutineTest, CreateAndWrite) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::String data;
  data.push_str("written via coroutine");
  auto written = coro_write_file(m_path.c_str(), std::move(data)).await();
  ASSERT_TRUE(written.is_ok());

  const char    expected[] = "written via coroutine";
  std::ifstream input(m_path, std::ios::binary);
  char          content[sizeof(expected)];
  input.read(content, sizeof(content));
  ASSERT_EQ(input.gcount(), sizeof(expected) - 1);
  EXPECT_EQ(std::memcmp(content, expected, sizeof(expected) - 1), 0);
}

/* ── Coroutine: multiple awaits (read → transform → write) ─────────── */

Promise<Result<void>> coro_copy_uppercase(const char *src, const char *dst) {
  auto file = co_await File::open(src);
  if (!file) co_return xpp::err(file.unwrap_err());
  auto data = co_await file->read_all();
  if (!data) co_return xpp::err(data.unwrap_err());
  for (auto &byte : *data)
    byte = static_cast<uint8_t>(std::toupper(byte));

  auto out = co_await File::create(dst);
  if (!out) co_return xpp::err(out.unwrap_err());
  auto written = co_await out->write(data->data(), data->len(), 0);
  if (!written) co_return xpp::err(written.unwrap_err());
  EXPECT_EQ(*written, data->len());
  co_return xpp::ok;
}

TEST_F(FsCoroutineTest, ReadTransformWrite) {
  write_file("hello world");
  std::string out_path = m_path + "_upper";

  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto copied = coro_copy_uppercase(m_path.c_str(), out_path.c_str()).await();
  ASSERT_TRUE(copied.is_ok());

  auto result = xpp::fs::read(out_path.c_str()).await();
  EXPECT_EQ(::unlink(out_path.c_str()), 0);
  ASSERT_TRUE(result.is_ok());
  ASSERT_EQ(result->len(), 11u);
  EXPECT_EQ(std::memcmp(result->data(), "HELLO WORLD", 11), 0);
}

TEST_F(FsCoroutineTest, DirectoryReadFailurePreservesDestination) {
  write_file("keep");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           scratch = xpp::test::temp_dir();
  REQUIRE(scratch) << scratch.unwrap_err();
  const auto     dir    = scratch->to_c_string().unwrap();
  auto           copied = coro_copy_uppercase(dir.c_str(), m_path.c_str()).await();
  ASSERT_TRUE(copied.is_err());
  EXPECT_EQ(copied.unwrap_err().kind(), ErrorKind::IsDirectory);
  EXPECT_EQ(copied.unwrap_err().raw_os_error(), EISDIR);
  auto content = coro_read_file(m_path.c_str()).await();
  ASSERT_TRUE(content.is_ok());
  EXPECT_EQ(*content, "keep");
}

/* ── Coroutine: stat + exists ──────────────────────────────────────── */

Promise<Result<bool>> coro_check_and_stat(const char *path, xpp::fs::Stat *out_stat) {
  auto exists = co_await xpp::fs::exists(path);
  if (!exists || !*exists) co_return exists;
  auto st = co_await xpp::fs::stat(path);
  if (!st) co_return xpp::err(st.unwrap_err());
  *out_stat = *st;
  co_return xpp::ok(true);
}

TEST_F(FsCoroutineTest, StatViaCoroutine) {
  write_file("stat me");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  xpp::fs::Stat st{};
  auto          found = coro_check_and_stat(m_path.c_str(), &st).await();
  ASSERT_TRUE(found.is_ok());
  EXPECT_TRUE(*found);
  EXPECT_EQ(st.size, 7);

  ASSERT_EQ(::unlink(m_path.c_str()), 0);
  auto missing = coro_check_and_stat(m_path.c_str(), &st).await();
  ASSERT_TRUE(missing.is_ok());
  EXPECT_FALSE(*missing);
  EXPECT_EQ(st.size, 7);
}

/* ── Coroutine: directory operations ───────────────────────────────── */

Promise<Result<void>> coro_mkdir_rmdir(const char *path) {
  auto created = co_await xpp::fs::create_dir(path);
  if (!created) co_return created;
  auto exists = co_await xpp::fs::exists(path);
  if (!exists) co_return xpp::err(exists.unwrap_err());
  EXPECT_TRUE(*exists);
  co_return co_await xpp::fs::remove_dir(path);
}

TEST_F(FsCoroutineTest, CreateAndRemoveDir) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  std::string dir = m_path + "_coro_dir";
  ASSERT_TRUE(coro_mkdir_rmdir(dir.c_str()).await().is_ok());

  struct stat st;
  ASSERT_NE(::stat(dir.c_str(), &st), 0);
  EXPECT_EQ(errno, ENOENT);

  auto conflict = coro_mkdir_rmdir(m_path.c_str()).await();
  ASSERT_TRUE(conflict.is_err());
  EXPECT_EQ(conflict.unwrap_err().kind(), ErrorKind::AlreadyExists);
  EXPECT_EQ(conflict.unwrap_err().raw_os_error(), EEXIST);
}

} // namespace
