/*
 * Copyright 2025 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * file_test.cpp — Tests for xpp::fs::File.
 */
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/promise/combinators.h>
#include <xpp/string.h>
#include <xpp/test.h>
#include <xpp/vec.h>

#include <x/base/event.h>
#include <x/base/task.h>

namespace {

using xpp::fs::File;
using xpp::io::ErrorKind;
using xpp::io::Result;

template <class T> void expect_os_error(const Result<T> &result, ErrorKind kind, int code) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), kind);
  EXPECT_EQ(result.unwrap_err().raw_os_error(), code);
}

/* ── Test fixture: create temp file ────────────────────────────────── */

class FsFileTest : public xpp::test::Fixture {
protected:
  std::string m_path;

  void set_up() override {
    auto scratch = xpp::test::temp_dir();
    REQUIRE(scratch) << scratch.unwrap_err();
    m_path = std::string(scratch->to_c_string().unwrap().c_str()) + "/xpp_fs_test_XXXXXX";
    int fd = mkstemp(&m_path[0]);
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

  template <size_t N> void expect_content(const char (&expected)[N]) {
    // Read one byte past the expected payload to detect an unexpected suffix.
    std::ifstream input(m_path, std::ios::binary);
    char          actual[N];
    input.read(actual, N);
    ASSERT_EQ(input.gcount(), N - 1);
    EXPECT_EQ(std::memcmp(actual, expected, N - 1), 0);
  }
};

// Hold the only worker until the caller has destroyed the inputs to a queued request.
class BlockedFileLoop {
public:
  void start(size_t queue_cap = 0) {
    xTaskGroupConf conf{1, queue_cap};
    m_group = xTaskGroupCreate(&conf);
    ASSERT_NE(m_group, nullptr);
    m_loop = xEventLoopCreateWithGroup(m_group);
    ASSERT_NE(m_loop, nullptr);
    xEventLoopEnter(m_loop);
    auto wait = [](void *arg) -> void * {
      auto *loop = static_cast<BlockedFileLoop *>(arg);
      loop->m_started.set_value();
      loop->m_ready.wait();
      return nullptr;
    };
    ASSERT_NE(xTaskSubmit(m_group, wait, this), nullptr);
    m_started.get_future().wait();
  }

  void release() {
    if (!m_released) m_release.set_value();
    m_released = true;
  }

  ~BlockedFileLoop() {
    release();
    if (m_loop) {
      xEventLoopLeave();
      xEventLoopDestroy(m_loop);
    }
    if (m_group) xTaskGroupDestroy(m_group);
  }

private:
  xTaskGroup         m_group = nullptr;
  xEventLoop         m_loop  = nullptr;
  std::promise<void> m_started;
  std::promise<void> m_release;
  std::future<void>  m_ready    = m_release.get_future();
  bool               m_released = false;
};

TEST_F(FsFileTest, CancellingLosingRequestRetiresItBeforeBufferReuse) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  write_file("abcdef");
  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  char buf[6];
  for (int i = 0; i < 64; ++i) {
    auto read   = file->read(buf, sizeof(buf), 0);
    auto winner = xpp::resolve(Result<size_t>(xpp::ok, sizeof(buf) + 1));
    auto result = xpp::race(std::move(read), std::move(winner)).await();
    ASSERT_TRUE(result.is_ok());
    EXPECT_EQ(*result, sizeof(buf) + 1);
    std::memset(buf, 'x', sizeof(buf));
  }
  loop.run();
  EXPECT_EQ(std::memcmp(buf, "xxxxxx", sizeof(buf)), 0);
}

TEST_F(FsFileTest, UnboundSubmissionFailsWithoutWaiting) {
  ASSERT_EQ(xEventLoopCurrent(), nullptr);
  auto result = xpp::fs::stat(m_path.c_str()).await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().raw_xerrno(), xErrno_InvalidContext);
  EXPECT_EQ(result.unwrap_err().raw_os_error(), 0);
}

TEST_F(FsFileTest, RequestOutlivingLoopObservesCancellation) {
  xpp::Promise<Result<xpp::fs::Stat>> pending;
  {
    xpp::EventLoop loop;
    xpp::WaitScope scope(loop);
    pending = xpp::fs::stat(std::string(m_path).c_str());
  }
  EXPECT_THROW(pending.await(), xpp::TaskCancelled);
}

TEST_F(FsFileTest, RemoteDropCanRaceCompletion) {
  write_file("abc");
  xpp::EventLoop                       loop;
  xpp::WaitScope                       scope(loop);
  xpp::Vec<xpp::Promise<Result<File>>> pending;
  for (int i = 0; i < 64; ++i)
    pending.push(File::open(std::string(m_path).c_str()));
  std::thread drop([&] { pending.clear(); });
  loop.run();
  drop.join();
  EXPECT_TRUE(File::open(m_path.c_str()).await().is_ok());
}

TEST_F(FsFileTest, QueuedWorkerKeepsOriginalFileAfterHandleCloses) {
  write_file("original");
  BlockedFileLoop loop;
  ASSERT_NO_FATAL_FAILURE(loop.start());
  xpp::Promise<Result<xpp::String>> content;
  {
    auto file = File::from_raw_fd(::open(m_path.c_str(), O_RDONLY));
    ASSERT_TRUE(file.is_open());
    content = file.read_to_string();
  }
  loop.release();
  auto result = content.await();
  ASSERT_TRUE(result.is_ok());
  EXPECT_EQ(*result, "original");
}

TEST_F(FsFileTest, DroppingQueuedWritesPreventsUnstartedChanges) {
  write_file("original");
  {
    BlockedFileLoop loop;
    ASSERT_NO_FATAL_FAILURE(loop.start());
    auto file = File::from_raw_fd(::open(m_path.c_str(), O_WRONLY));
    ASSERT_TRUE(file.is_open());
    auto        create = xpp::fs::write(m_path.c_str(), "bad", 3);
    auto        local  = file.write_all("bad", 3);
    auto        remote = file.write_all("bad", 3);
    std::thread drop([&] { remote = {}; });
    drop.join();
  }
  expect_content("original");
}

TEST_F(FsFileTest, RetainedBulkResultSurvivesLoopTeardownWithoutDispatch) {
  write_file("original");
  xpp::Promise<Result<xpp::String>> pending;
  {
    BlockedFileLoop loop;
    ASSERT_NO_FATAL_FAILURE(loop.start());
    auto file = File::from_raw_fd(::open(m_path.c_str(), O_RDONLY));
    ASSERT_TRUE(file.is_open());
    pending = file.read_to_string();
  }
  auto content = pending.await();
  ASSERT_TRUE(content.is_ok());
  EXPECT_EQ(*content, "original");
}

TEST_F(FsFileTest, FullWorkerQueueReportsAnErrorValue) {
  BlockedFileLoop loop;
  ASSERT_NO_FATAL_FAILURE(loop.start(1));
  auto file = File::from_raw_fd(::open(m_path.c_str(), O_RDONLY));
  ASSERT_TRUE(file.is_open());
  auto pending = file.stat();
  auto refused = file.read_all();
  loop.release();
  ASSERT_TRUE(pending.await().is_ok());
  ASSERT_TRUE(refused.await().is_err());
}

TEST_F(FsFileTest, FreeWriteCopiesInputBeforeOpeningFile) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  char           data[300];
  std::memset(data, 'x', sizeof(data));
  auto pending = xpp::fs::write(m_path.c_str(), data, sizeof(data));
  std::memset(data, 'y', sizeof(data));
  ASSERT_TRUE(pending.await().is_ok());
  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto content = file->read_to_string().await();
  ASSERT_TRUE(content.is_ok());
  ASSERT_EQ(content->len(), sizeof(data));
  for (auto byte : content->as_bytes())
    EXPECT_EQ(byte, 'x');
}

TEST_F(FsFileTest, FailedWritesCannotReportSuccess) {
  xpp::EventLoop    loop;
  xpp::WaitScope    scope(loop);
  const std::string invalid = m_path + "/child";
  expect_os_error(xpp::fs::write(invalid.c_str(), "a", 1).await(), ErrorKind::NotDirectory,
                  ENOTDIR);
  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  ASSERT_TRUE(file->is_open());
  expect_os_error(file->write("a", 1, 0).await(), ErrorKind::BadDescriptor, EBADF);
  expect_os_error(file->write_all("a", 1).await(), ErrorKind::BadDescriptor, EBADF);
  auto bad_buffer = file->write_all(nullptr, 1).await();
  ASSERT_TRUE(bad_buffer.is_err());
  EXPECT_EQ(bad_buffer.unwrap_err(), xpp::io::Error(ErrorKind::InvalidInput));
  ASSERT_TRUE(file->close().await().is_ok());
  expect_os_error(file->write_all("a", 1).await(), ErrorKind::BadDescriptor, EBADF);
  expect_os_error(file->sync_all().await(), ErrorKind::BadDescriptor, EBADF);
}

TEST_F(FsFileTest, VoidOperationsReportWorkerFailure) {
  xpp::EventLoop    loop;
  xpp::WaitScope    scope(loop);
  const std::string invalid = m_path + "/child";
  expect_os_error(xpp::fs::create_dir(m_path.c_str()).await(), ErrorKind::AlreadyExists, EEXIST);
  expect_os_error(xpp::fs::remove_dir(m_path.c_str()).await(), ErrorKind::NotDirectory, ENOTDIR);
  expect_os_error(xpp::fs::remove_file(invalid.c_str()).await(), ErrorKind::NotDirectory, ENOTDIR);
  expect_os_error(xpp::fs::rename(m_path.c_str(), invalid.c_str()).await(), ErrorKind::NotDirectory,
                  ENOTDIR);
  auto missing_dst = xpp::fs::rename(m_path.c_str(), nullptr).await();
  auto missing_src = xpp::fs::rename(nullptr, m_path.c_str()).await();
  ASSERT_TRUE(missing_dst.is_err());
  ASSERT_TRUE(missing_src.is_err());
  EXPECT_EQ(missing_dst.unwrap_err(), xpp::io::Error(ErrorKind::InvalidInput));
  EXPECT_EQ(missing_src.unwrap_err(), xpp::io::Error(ErrorKind::InvalidInput));
  auto exists = xpp::fs::exists(m_path.c_str()).await();
  ASSERT_TRUE(exists.is_ok());
  EXPECT_TRUE(*exists);
}

/* ── Open / read ───────────────────────────────────────────────────── */

TEST_F(FsFileTest, OpenAndRead) {
  write_file("hello world");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  ASSERT_TRUE(file->is_open());

  char buf[64] = {};
  auto n       = file->read(buf, sizeof(buf), 0).await();
  ASSERT_TRUE(n.is_ok());
  ASSERT_EQ(*n, 11u);
  EXPECT_STREQ(buf, "hello world");
}

TEST_F(FsFileTest, OpenNonExistent) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  ASSERT_EQ(::unlink(m_path.c_str()), 0);
  expect_os_error(File::open(m_path.c_str()).await(), ErrorKind::NotFound, ENOENT);
  expect_os_error(xpp::fs::stat(m_path.c_str()).await(), ErrorKind::NotFound, ENOENT);
}

TEST_F(FsFileTest, FreeReadDistinguishesEmptyFromMissing) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto empty = xpp::fs::read(m_path.c_str()).await();
  ASSERT_TRUE(empty.is_ok());
  EXPECT_TRUE(empty->empty());

  ASSERT_EQ(::unlink(m_path.c_str()), 0);
  expect_os_error(xpp::fs::read(m_path.c_str()).await(), ErrorKind::NotFound, ENOENT);
}

TEST_F(FsFileTest, ReadAtEOF) {
  write_file("short");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  char buf[64] = {};
  auto n       = file->read(buf, sizeof(buf), 5).await();
  ASSERT_TRUE(n.is_ok());
  EXPECT_EQ(*n, 0u);
}

TEST_F(FsFileTest, DirectoryReadReportsIsDirectoryInsteadOfEOF) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto scratch = xpp::test::temp_dir();
  REQUIRE(scratch) << scratch.unwrap_err();
  const auto dir  = scratch->to_c_string().unwrap();
  auto       file = File::open(dir.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  char byte;
  expect_os_error(file->read(&byte, 1, 0).await(), ErrorKind::IsDirectory, EISDIR);
  expect_os_error(file->read_all().await(), ErrorKind::IsDirectory, EISDIR);
  expect_os_error(file->read_to_string().await(), ErrorKind::IsDirectory, EISDIR);
  expect_os_error(xpp::fs::read(dir.c_str()).await(), ErrorKind::IsDirectory, EISDIR);
}

TEST_F(FsFileTest, WriteOnlyFilePropagatesFailedPread) {
  // A nonzero size forces the bulk readers to call pread after fstat succeeds.
  write_file("data");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str(), O_WRONLY).await();
  ASSERT_TRUE(file.is_ok());
  auto st = file->stat().await();
  ASSERT_TRUE(st.is_ok());
  ASSERT_EQ(st->size, 4);
  char byte;
  expect_os_error(file->read(&byte, 1, 0).await(), ErrorKind::BadDescriptor, EBADF);
  expect_os_error(file->read_all().await(), ErrorKind::BadDescriptor, EBADF);
  expect_os_error(file->read_to_string().await(), ErrorKind::BadDescriptor, EBADF);
}

TEST_F(FsFileTest, EmptyWriteOnlyFileStillRequiresReadAccess) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           file = File::create(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  expect_os_error(file->read_all().await(), ErrorKind::BadDescriptor, EBADF);
}

TEST_F(FsFileTest, ReadWithSpan) {
  write_file("data");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  uint8_t buf[16] = {};
  auto    n       = file->read(xpp::Span<uint8_t>(buf, sizeof(buf)), 0).await();
  ASSERT_TRUE(n.is_ok());
  ASSERT_EQ(*n, 4u);
  EXPECT_EQ(std::memcmp(buf, "data", 4), 0);
}

TEST_F(FsFileTest, DroppingCompletedReadWithoutConsumingItPreservesCursor) {
  write_file("abc");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());

  char byte = 0;
  {
    auto pending = file->read(&byte, 1);
    loop.run();
  }
  ASSERT_EQ(byte, 'a');
  byte      = 0;
  auto next = file->read(&byte, 1).await();
  ASSERT_TRUE(next.is_ok());
  ASSERT_EQ(*next, 1u);
  EXPECT_EQ(byte, 'a');
}

TEST_F(FsFileTest, CursorAdvancesByTransferredBytesOnly) {
  write_file("abcdef");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           file = File::open(m_path.c_str(), O_RDWR).await();
  ASSERT_TRUE(file.is_ok());

  char buf[8] = {};
  auto first  = file->read(buf, 2).await();
  ASSERT_TRUE(first.is_ok());
  ASSERT_EQ(*first, 2u);
  EXPECT_EQ(std::memcmp(buf, "ab", 2), 0);

  auto positional_write = file->write("Z", 1, 5).await();
  ASSERT_TRUE(positional_write.is_ok());
  EXPECT_EQ(*positional_write, 1u);
  auto positional_read = file->read(buf, 1, 4).await();
  ASSERT_TRUE(positional_read.is_ok());
  ASSERT_EQ(*positional_read, 1u);
  EXPECT_EQ(buf[0], 'e');

  auto invalid = file->read(nullptr, 1).await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), ErrorKind::InvalidInput);
  auto written = file->write("XY", 2).await();
  ASSERT_TRUE(written.is_ok());
  EXPECT_EQ(*written, 2u);
  ASSERT_TRUE(file->write_all("A", 1).await().is_ok());
  auto text = file->read_to_string().await();
  ASSERT_TRUE(text.is_ok());
  EXPECT_EQ(*text, "AbXYeZ");

  auto tail = file->read(buf, sizeof(buf)).await();
  ASSERT_TRUE(tail.is_ok());
  ASSERT_EQ(*tail, 2u);
  EXPECT_EQ(std::memcmp(buf, "eZ", 2), 0);
  auto eof = file->read(buf, sizeof(buf)).await();
  ASSERT_TRUE(eof.is_ok());
  EXPECT_EQ(*eof, 0u);

  auto appended = file->write("!", 1).await();
  ASSERT_TRUE(appended.is_ok());
  EXPECT_EQ(*appended, 1u);
  auto contents = file->read_all().await();
  ASSERT_TRUE(contents.is_ok());
  ASSERT_EQ(contents->len(), 7u);
  EXPECT_EQ(std::memcmp(contents->data(), "AbXYeZ!", 7), 0);
}

/* ── Write ─────────────────────────────────────────────────────────── */

TEST_F(FsFileTest, CreateAndWrite) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::create(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  ASSERT_TRUE(file->is_open());

  auto n = file->write("hello", 5, 0).await();
  ASSERT_TRUE(n.is_ok());
  EXPECT_EQ(*n, 5u);

  ASSERT_TRUE(file->close().await().is_ok());
  expect_content("hello");
}

TEST_F(FsFileTest, WriteStringAndSliceAtExplicitOffsets) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::create(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto text = xpp::String::from_utf8("a\0bc", 4);
  ASSERT_TRUE(text.is_ok());
  auto n = file->write(text.unwrap(), 0).await();
  ASSERT_TRUE(n.is_ok());
  ASSERT_EQ(*n, 4u);
  auto patch = file->write(text->as_str().substr(0, 2), 2).await();
  ASSERT_TRUE(patch.is_ok());
  EXPECT_EQ(*patch, 2u);
  expect_content("a\0a\0");
}

TEST_F(FsFileTest, WriteAllCopiesBorrowedSliceBeforeTheWorkerRuns) {
  BlockedFileLoop loop;
  ASSERT_NO_FATAL_FAILURE(loop.start());
  auto file = File::from_raw_fd(::open(m_path.c_str(), O_WRONLY));
  ASSERT_TRUE(file.is_open());
  xpp::Promise<Result<void>> pending;
  {
    auto text = xpp::String::from_utf8("[a\0b]", 5);
    ASSERT_TRUE(text.is_ok());
    pending = file.write_all(text->as_str().substr(1, 3));
  }
  loop.release();
  ASSERT_TRUE(pending.await().is_ok());
  expect_content("a\0b");
}

TEST_F(FsFileTest, WriteAll) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::create(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto invalid = file->write_all(nullptr).await();
  ASSERT_TRUE(invalid.is_err());
  EXPECT_EQ(invalid.unwrap_err().kind(), ErrorKind::InvalidInput);
  ASSERT_TRUE(file->write_all("write all test").await().is_ok());

  expect_content("write all test");
}

/* ── RAII ──────────────────────────────────────────────────────────── */

TEST_F(FsFileTest, RAIIDestructorCloses) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  write_file("content");
  int fd;
  {
    auto file = File::open(m_path.c_str()).await();
    ASSERT_TRUE(file.is_ok());
    ASSERT_TRUE(file->is_open());
    fd = file->raw_fd();
  }
  ASSERT_EQ(::fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
  auto file2 = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file2.is_ok());
  EXPECT_TRUE(file2->is_open());
}

TEST_F(FsFileTest, CloseThenDestroy) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto pending = file->close();
  EXPECT_FALSE(file->is_open());
  EXPECT_TRUE(pending.await().is_ok());
  EXPECT_TRUE(file->close().await().is_ok());
}

TEST_F(FsFileTest, DroppingQueuedCloseStillClosesDescriptor) {
  int fd;
  {
    BlockedFileLoop loop;
    ASSERT_NO_FATAL_FAILURE(loop.start());
    fd = ::open(m_path.c_str(), O_RDONLY);
    ASSERT_GE(fd, 0);
    auto file    = File::from_raw_fd(fd);
    auto pending = file.close();
    EXPECT_FALSE(file.is_open());
    // Drop the close promise before the worker can run.
  }
  ASSERT_EQ(::fcntl(fd, F_GETFD), -1);
  EXPECT_EQ(errno, EBADF);
}

/* ── Stat ──────────────────────────────────────────────────────────── */

TEST_F(FsFileTest, StatOnOpenFile) {
  write_file("12345");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto st = file->stat().await();
  ASSERT_TRUE(st.is_ok());
  EXPECT_EQ(st->size, 5);
}

TEST_F(FsFileTest, StatByPath) {
  write_file("1234567890");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto st = xpp::fs::stat(m_path.c_str()).await();
  ASSERT_TRUE(st.is_ok());
  EXPECT_EQ(st->size, 10);
}

/* ── Sync ──────────────────────────────────────────────────────────── */

TEST_F(FsFileTest, SyncAll) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::create(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto written = file->write("data", 4, 0).await();
  ASSERT_TRUE(written.is_ok());
  ASSERT_EQ(*written, 4u);
  EXPECT_TRUE(file->sync_all().await().is_ok());
}

/* ── Convenience ───────────────────────────────────────────────────── */

TEST_F(FsFileTest, ReadAll) {
  write_file("read all content");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto data = file->read_all().await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), 16u);
  EXPECT_EQ(std::memcmp(data->data(), "read all content", 16), 0);
}

TEST_F(FsFileTest, ReadToString) {
  write_file("text content");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto text = file->read_to_string().await();
  ASSERT_TRUE(text.is_ok());
  EXPECT_EQ(*text, "text content");
}

TEST_F(FsFileTest, InvalidUtf8AfterNulIsReadableAsBytes) {
  const char bytes[] = "a\0\xffz";
  write_file(bytes);
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto file = File::open(m_path.c_str()).await();
  ASSERT_TRUE(file.is_ok());
  auto text = file->read_to_string().await();
  ASSERT_TRUE(text.is_err());
  EXPECT_EQ(text.unwrap_err(), xpp::io::Error(ErrorKind::InvalidData));
  auto data = file->read_all().await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), sizeof(bytes) - 1);
  EXPECT_EQ(std::memcmp(data->data(), bytes, sizeof(bytes) - 1), 0);
  auto by_path = xpp::fs::read(m_path.c_str()).await();
  ASSERT_TRUE(by_path.is_ok());
  ASSERT_EQ(by_path->len(), sizeof(bytes) - 1);
  EXPECT_EQ(std::memcmp(by_path->data(), bytes, sizeof(bytes) - 1), 0);
}

/* ── Free functions ────────────────────────────────────────────────── */

TEST_F(FsFileTest, FreeReadByPath) {
  write_file("free read");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  auto data = xpp::fs::read(m_path.c_str()).await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), 9u);
  EXPECT_EQ(std::memcmp(data->data(), "free read", 9), 0);
}

TEST_F(FsFileTest, FreeWriteByPath) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  ASSERT_TRUE(xpp::fs::write(m_path.c_str(), "free write", 10).await().is_ok());

  expect_content("free write");
}

/* ── Raw fd ────────────────────────────────────────────────────────── */

TEST_F(FsFileTest, FromRawFd) {
  write_file("raw fd test");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  int fd = ::open(m_path.c_str(), O_RDONLY);
  ASSERT_GE(fd, 0);

  auto file = File::from_raw_fd(fd);
  EXPECT_TRUE(file.is_open());
  EXPECT_EQ(file.raw_fd(), fd);

  char buf[64] = {};
  auto n       = file.read(buf, sizeof(buf), 0).await();
  ASSERT_TRUE(n.is_ok());
  ASSERT_EQ(*n, 11u);
  EXPECT_STREQ(buf, "raw fd test");
}

/* ── Directory operations ──────────────────────────────────────────── */

TEST_F(FsFileTest, CreateAndRemoveDir) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  std::string dir = m_path + "_dir";
  ASSERT_TRUE(xpp::fs::create_dir(dir.c_str()).await().is_ok());

  struct stat st;
  ASSERT_EQ(::stat(dir.c_str(), &st), 0);
  EXPECT_TRUE(S_ISDIR(st.st_mode));

  ASSERT_TRUE(xpp::fs::remove_dir(dir.c_str()).await().is_ok());
  EXPECT_NE(::stat(dir.c_str(), &st), 0);
  EXPECT_EQ(errno, ENOENT);
}

TEST_F(FsFileTest, RemoveFile) {
  write_file("temp file");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  ASSERT_TRUE(xpp::fs::remove_file(m_path.c_str()).await().is_ok());

  struct stat st;
  EXPECT_NE(::stat(m_path.c_str(), &st), 0);
  EXPECT_EQ(errno, ENOENT);
}

TEST_F(FsFileTest, RenameFile) {
  write_file("original content");
  BlockedFileLoop loop;
  ASSERT_NO_FATAL_FAILURE(loop.start());

  const std::string          new_path = m_path + "_renamed";
  xpp::Promise<Result<void>> pending;
  {
    std::string src = m_path;
    std::string dst = new_path;
    pending         = xpp::fs::rename(src.c_str(), dst.c_str());
    // Invalidate both temporary paths before the worker can use either one.
    src[0] = '\0';
    dst[0] = '\0';
  }
  loop.release();
  ASSERT_TRUE(pending.await().is_ok());

  struct stat st;
  EXPECT_NE(::stat(m_path.c_str(), &st), 0);
  EXPECT_EQ(errno, ENOENT);
  m_path = new_path;
  ASSERT_EQ(::stat(m_path.c_str(), &st), 0);
  auto data = xpp::fs::read(m_path.c_str()).await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), 16u);
  EXPECT_EQ(std::memcmp(data->data(), "original content", 16), 0);
}

/* ── exists ────────────────────────────────────────────────────────── */

TEST_F(FsFileTest, ExistsOnPresentFile) {
  write_file("exists test");
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  auto           exists = xpp::fs::exists(m_path.c_str()).await();
  ASSERT_TRUE(exists.is_ok());
  EXPECT_TRUE(*exists);
}

TEST_F(FsFileTest, ExistsOnMissingFile) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  ASSERT_EQ(::unlink(m_path.c_str()), 0);
  auto exists = xpp::fs::exists(m_path.c_str()).await();
  ASSERT_TRUE(exists.is_ok());
  EXPECT_FALSE(*exists);
}

TEST_F(FsFileTest, ExistsPropagatesSymlinkLoopError) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);
  ASSERT_EQ(::unlink(m_path.c_str()), 0);
  const auto name = m_path.substr(m_path.rfind('/') + 1);
  ASSERT_EQ(::symlink(name.c_str(), m_path.c_str()), 0);
  expect_os_error(xpp::fs::exists(m_path.c_str()).await(), ErrorKind::Other, ELOOP);
}

TEST_F(FsFileTest, ExistsOnDirectory) {
  xpp::EventLoop loop;
  xpp::WaitScope scope(loop);

  std::string dir = m_path + "_exists_dir";
  ASSERT_TRUE(xpp::fs::create_dir(dir.c_str()).await().is_ok());
  auto present = xpp::fs::exists(dir.c_str()).await();
  ASSERT_TRUE(xpp::fs::remove_dir(dir.c_str()).await().is_ok());
  ASSERT_TRUE(present.is_ok());
  EXPECT_TRUE(*present);
  auto removed = xpp::fs::exists(dir.c_str()).await();
  ASSERT_TRUE(removed.is_ok());
  EXPECT_FALSE(*removed);
}

} // namespace
