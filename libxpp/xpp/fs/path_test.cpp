/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 *
 * path_test.cpp - Native path regressions for xpp::fs.
 */

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#include <process.h>
#include <sys/stat.h>
#else
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <string>
#include <utility>

#include <xpp/fs/file.h>
#include <xpp/io/error.h>
#include <xpp/os_string.h>
#include <xpp/path.h>
#include <xpp/promise.h>
#include <xpp/string.h>
#include <xpp/test.h>

namespace {

using xpp::OsChar;
using xpp::OsStr;
using xpp::OsString;
using xpp::PathBuf;
using xpp::String;
using xpp::fs::File;
using xpp::io::ErrorKind;
using xpp::io::Result;

std::string temp_root(const std::string &name) {
#ifdef _WIN32
  const int pid = ::_getpid();
#else
  const int pid = ::getpid();
#endif
  auto scratch = xpp::test::temp_dir();
  if (!scratch) {
    ADD_FAILURE() << "create scratch directory: " << scratch.unwrap_err();
    return {};
  }
  return std::string(scratch->to_c_string().unwrap().c_str()) + "/xpp_path_" + name + "_" +
         std::to_string(pid);
}

PathBuf make_path(const std::string &text) {
  return PathBuf::from_string(String::from_utf8(text.data(), text.size()).unwrap());
}

template <class T> void expect_invalid(const Result<T> &result) {
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::InvalidInput);
}

TEST(NativePathTest, OwnedPathsSurviveFileOperations) {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  PathBuf        root  = make_path(temp_root("owned"));
  PathBuf        name  = make_path("中文 空格.txt");
  PathBuf        moved = make_path("改名 文件.txt");
  PathBuf        file  = root.join(name.as_path());
  PathBuf        next  = root.join(moved.as_path());
  ASSERT_TRUE(xpp::fs::create_dir(root.as_path()).await().is_ok());

  auto created = File::create(root.join(name.as_path())).await();
  ASSERT_TRUE(created.is_ok());
  ASSERT_TRUE(created->write_all("payload", 7).await().is_ok());
  ASSERT_TRUE(created->close().await().is_ok());
  auto exists = xpp::fs::exists(file.as_path()).await();
  ASSERT_TRUE(exists.is_ok());
  EXPECT_TRUE(*exists);
  auto stat = xpp::fs::stat(file.as_path()).await();
  ASSERT_TRUE(stat.is_ok());
  EXPECT_EQ(stat->size, 7);
  auto data = xpp::fs::read(file.as_path()).await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), 7u);
  EXPECT_EQ(std::memcmp(data->data(), "payload", 7), 0);

  PathBuf src          = file;
  PathBuf dst          = next;
  auto    renamed      = xpp::fs::rename(src.as_path(), dst.as_path());
  auto    source_units = std::move(src).into_os_string().into_native();
  auto    target_units = std::move(dst).into_os_string().into_native();
  for (auto &unit : source_units)
    unit = static_cast<OsChar>(0);
  for (auto &unit : target_units)
    unit = static_cast<OsChar>(0);
  ASSERT_TRUE(renamed.await().is_ok());
  auto moved_data = xpp::fs::read(next.as_path()).await();
  ASSERT_TRUE(moved_data.is_ok());
  ASSERT_EQ(moved_data->len(), 7u);
  EXPECT_EQ(std::memcmp(moved_data->data(), "payload", 7), 0);
  ASSERT_TRUE(xpp::fs::remove_file(next.as_path()).await().is_ok());
  ASSERT_TRUE(xpp::fs::remove_dir(root.as_path()).await().is_ok());
}

TEST(NativePathTest, CursorRejectsOverflowBeforeIoAndPreservesState) {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  char           buffer[8] = {};

  auto invalid     = File::from_raw_fd(-1);
  auto bad_fd_read = invalid.read(buffer, SIZE_MAX).await();
  ASSERT_TRUE(bad_fd_read.is_err());
  EXPECT_EQ(bad_fd_read.unwrap_err().kind(), ErrorKind::BadDescriptor);
  EXPECT_EQ(bad_fd_read.unwrap_err().raw_os_error(), EBADF);
  auto bad_fd_write = invalid.write(buffer, SIZE_MAX).await();
  ASSERT_TRUE(bad_fd_write.is_err());
  EXPECT_EQ(bad_fd_write.unwrap_err().kind(), ErrorKind::BadDescriptor);
  EXPECT_EQ(bad_fd_write.unwrap_err().raw_os_error(), EBADF);

  for (int advance = 0; advance <= 1; ++advance) {
    PathBuf path    = make_path(temp_root(advance == 0 ? "cursor0" : "cursor1"));
    auto    created = File::open(path.as_path(), O_RDWR | O_CREAT | O_TRUNC, 0644).await();
    ASSERT_TRUE(created.is_ok());
    auto file = std::move(created).unwrap();
    ASSERT_TRUE(file.write_all("abcdef", 6).await().is_ok());
    ASSERT_TRUE(file.close().await().is_ok());

    auto opened = File::open(path.as_path(), O_RDWR).await();
    ASSERT_TRUE(opened.is_ok());
    auto probe = std::move(opened).unwrap();
    if (advance == 1) {
      auto first = probe.read(buffer, 1).await();
      ASSERT_TRUE(first.is_ok());
      ASSERT_EQ(*first, 1u);
      EXPECT_EQ(buffer[0], 'a');
    }

    auto invalid_read = probe.read(nullptr, 1).await();
    ASSERT_TRUE(invalid_read.is_err());
    EXPECT_EQ(invalid_read.unwrap_err().kind(), ErrorKind::InvalidInput);
    auto invalid_huge_read = probe.read(nullptr, SIZE_MAX).await();
    ASSERT_TRUE(invalid_huge_read.is_err());
    EXPECT_EQ(invalid_huge_read.unwrap_err().kind(), ErrorKind::InvalidInput);
    auto invalid_huge_write = probe.write(nullptr, SIZE_MAX).await();
    ASSERT_TRUE(invalid_huge_write.is_err());
    EXPECT_EQ(invalid_huge_write.unwrap_err().kind(), ErrorKind::InvalidInput);
    auto negative_read = probe.read(buffer, 1, -1).await();
    ASSERT_TRUE(negative_read.is_err());
    EXPECT_EQ(negative_read.unwrap_err().kind(), ErrorKind::InvalidInput);
    auto negative_write = probe.write("x", 1, -1).await();
    ASSERT_TRUE(negative_write.is_err());
    EXPECT_EQ(negative_write.unwrap_err().kind(), ErrorKind::InvalidInput);

    if (std::numeric_limits<size_t>::digits > std::numeric_limits<off_t>::digits) {
      const size_t huge =
        advance == 0 ? SIZE_MAX : static_cast<size_t>((std::numeric_limits<off_t>::max)());
      auto read_overflow = probe.read(buffer, huge).await();
      ASSERT_TRUE(read_overflow.is_err());
      EXPECT_EQ(read_overflow.unwrap_err().raw_os_error(), EOVERFLOW);
      auto write_overflow = probe.write("!", huge).await();
      ASSERT_TRUE(write_overflow.is_err());
      EXPECT_EQ(write_overflow.unwrap_err().raw_os_error(), EOVERFLOW);
    }
    auto intact = xpp::fs::read(path.as_path()).await();
    ASSERT_TRUE(intact.is_ok());
    ASSERT_EQ(intact->len(), 6u);
    EXPECT_EQ(std::memcmp(intact->data(), "abcdef", 6), 0);

    char next_byte = 0;
    auto next      = probe.read(&next_byte, 1).await();
    ASSERT_TRUE(next.is_ok());
    ASSERT_EQ(*next, 1u);
    EXPECT_EQ(next_byte, advance == 0 ? 'a' : 'b');
    auto written = probe.write("?", 1).await();
    ASSERT_TRUE(written.is_ok());
    ASSERT_EQ(*written, 1u);
    ASSERT_TRUE(probe.close().await().is_ok());

    auto updated = xpp::fs::read(path.as_path()).await();
    ASSERT_TRUE(updated.is_ok());
    ASSERT_EQ(updated->len(), 6u);
    const char *expected = advance == 0 ? "a?cdef" : "ab?def";
    EXPECT_EQ(std::memcmp(updated->data(), expected, 6), 0);
    ASSERT_TRUE(xpp::fs::remove_file(path.as_path()).await().is_ok());
  }
}

TEST(NativePathTest, NarrowLiteralsAreAccepted) {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  auto           present  = xpp::fs::exists(".").await();
  auto           metadata = xpp::fs::stat(".").await();
  ASSERT_TRUE(present.is_ok());
  EXPECT_TRUE(*present);
  ASSERT_TRUE(metadata.is_ok());
}

TEST(NativePathTest, InteriorNulAndNarrowNullAreInvalid) {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  PathBuf        root      = make_path(temp_root("nul"));
  PathBuf        name      = make_path("前缀 文件.txt");
  PathBuf        prefix    = root.join(name.as_path());
  PathBuf        dest_name = make_path("目标 文件.txt");
  PathBuf        target    = root.join(dest_name.as_path());
  ASSERT_TRUE(xpp::fs::create_dir(root.as_path()).await().is_ok());
  ASSERT_TRUE(xpp::fs::write(prefix.as_path(), "whole", 5).await().is_ok());

  OsString     osstring = prefix.as_os_str().to_owned();
  const OsChar units[]  = {static_cast<OsChar>(0)};
  osstring.push(OsStr(units, 1));
  PathBuf bad(std::move(osstring));
  expect_invalid(xpp::fs::stat(bad.as_path()).await());
  expect_invalid(xpp::fs::exists(bad.as_path()).await());
  expect_invalid(xpp::fs::read(bad.as_path()).await());
  expect_invalid(xpp::fs::write(bad.as_path(), "bad", 3).await());
  expect_invalid(File::open(bad.as_path()).await());
  expect_invalid(File::create(bad.as_path()).await());
  expect_invalid(xpp::fs::create_dir(bad.as_path()).await());
  expect_invalid(xpp::fs::remove_file(bad.as_path()).await());
  expect_invalid(xpp::fs::remove_dir(bad.as_path()).await());
  expect_invalid(xpp::fs::rename(bad.as_path(), target.as_path()).await());
  expect_invalid(xpp::fs::rename(prefix.as_path(), bad.as_path()).await());
  auto data = xpp::fs::read(prefix.as_path()).await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), 5u);
  EXPECT_EQ(std::memcmp(data->data(), "whole", 5), 0);
  ASSERT_TRUE(xpp::fs::remove_file(prefix.as_path()).await().is_ok());

  const char *narrow_null = nullptr;
  expect_invalid(File::open(nullptr).await());
  expect_invalid(File::create(nullptr).await());
  expect_invalid(xpp::fs::stat(nullptr).await());
  expect_invalid(xpp::fs::exists(nullptr).await());
  expect_invalid(xpp::fs::read(nullptr).await());
  expect_invalid(xpp::fs::write(nullptr, "x", 1).await());
  expect_invalid(xpp::fs::create_dir(nullptr).await());
  expect_invalid(xpp::fs::remove_file(nullptr).await());
  expect_invalid(xpp::fs::remove_dir(nullptr).await());
  expect_invalid(xpp::fs::rename(nullptr, target.as_path()).await());
  expect_invalid(xpp::fs::rename(target.as_path(), nullptr).await());
  expect_invalid(File::open(narrow_null).await());
  expect_invalid(File::create(narrow_null).await());
  expect_invalid(xpp::fs::stat(narrow_null).await());
  expect_invalid(xpp::fs::exists(narrow_null).await());
  expect_invalid(xpp::fs::read(narrow_null).await());
  expect_invalid(xpp::fs::write(narrow_null, "x", 1).await());
  expect_invalid(xpp::fs::create_dir(narrow_null).await());
  expect_invalid(xpp::fs::remove_file(narrow_null).await());
  expect_invalid(xpp::fs::remove_dir(narrow_null).await());
  expect_invalid(xpp::fs::rename(narrow_null, target.as_path()).await());
  expect_invalid(xpp::fs::rename(target.as_path(), narrow_null).await());
  ASSERT_TRUE(xpp::fs::remove_dir(root.as_path()).await().is_ok());
}

#ifdef __linux__
PathBuf append_byte(const PathBuf &base, OsChar byte) {
  OsString units = base.as_os_str().to_owned();
  units.push(OsStr(&byte, 1));
  return PathBuf(std::move(units));
}

TEST(NativePathTest, LinuxPreservesRawBytesAcrossOperations) {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  PathBuf        root = make_path(temp_root("raw"));
  ASSERT_TRUE(xpp::fs::create_dir(root.as_path()).await().is_ok());
  const OsChar byte        = static_cast<OsChar>(0xff);
  PathBuf      source_name = make_path("source");
  PathBuf      target_name = make_path("target");
  PathBuf      source      = root.join(source_name.as_path());
  PathBuf      target      = root.join(target_name.as_path());
  PathBuf      raw_source  = append_byte(source, byte);
  PathBuf      raw_target  = append_byte(target, byte);
  ASSERT_TRUE(xpp::fs::write(raw_source.as_path(), "raw", 3).await().is_ok());
  auto data = xpp::fs::read(raw_source.as_path()).await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), 3u);
  EXPECT_EQ(std::memcmp(data->data(), "raw", 3), 0);
  ASSERT_TRUE(xpp::fs::rename(raw_source.as_path(), raw_target.as_path()).await().is_ok());
  auto moved = xpp::fs::read(raw_target.as_path()).await();
  ASSERT_TRUE(moved.is_ok());
  ASSERT_EQ(moved->len(), 3u);
  EXPECT_EQ(std::memcmp(moved->data(), "raw", 3), 0);
  ASSERT_TRUE(xpp::fs::remove_file(raw_target.as_path()).await().is_ok());
  ASSERT_TRUE(xpp::fs::remove_dir(root.as_path()).await().is_ok());
}
#endif

#ifdef _WIN32
TEST(NativePathTest, WindowsWidePathsAndMixedRename) {
  xpp::EventLoop loop;
  xpp::WaitScope wait(loop);
  PathBuf        root  = make_path(temp_root("wide"));
  PathBuf        name  = make_path("雪 文件.txt");
  PathBuf        moved = make_path("改名 文件.txt");
  ASSERT_TRUE(xpp::fs::create_dir(root.as_path()).await().is_ok());
  PathBuf wide        = root.join(name.as_path());
  PathBuf destination = root.join(moved.as_path());
  auto    file        = File::create(wide.as_path()).await();
  ASSERT_TRUE(file.is_ok());
  ASSERT_TRUE(file->write_all("wide", 4).await().is_ok());
  ASSERT_TRUE(file->close().await().is_ok());
  auto data = xpp::fs::read(wide.as_path()).await();
  ASSERT_TRUE(data.is_ok());
  ASSERT_EQ(data->len(), 4u);
  EXPECT_EQ(std::memcmp(data->data(), "wide", 4), 0);
  ASSERT_TRUE(xpp::fs::rename(wide.as_path(), destination.as_path()).await().is_ok());
  auto moved_data = xpp::fs::read(destination.as_path()).await();
  ASSERT_TRUE(moved_data.is_ok());
  ASSERT_EQ(moved_data->len(), 4u);
  EXPECT_EQ(std::memcmp(moved_data->data(), "wide", 4), 0);
  auto narrow = destination.to_c_string();
  ASSERT_TRUE(narrow.is_some());
  const char *narrow_ptr = narrow.unwrap().c_str();
  expect_invalid(xpp::fs::rename(destination.as_path(), narrow_ptr).await());
  expect_invalid(xpp::fs::rename(narrow_ptr, destination.as_path()).await());
  ASSERT_TRUE(xpp::fs::remove_file(destination.as_path()).await().is_ok());
  ASSERT_TRUE(xpp::fs::remove_dir(root.as_path()).await().is_ok());
}
#endif

} // namespace
