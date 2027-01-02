/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef _WIN32
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdlib>
#include <future>
#include <string>
#include <utility>

#include <xpp/test.h>
#include <libxpp/examples/drop_files.h>
#include <xpp/bytes.h>
#include <xpp/fs/file.h>
#include <xpp/io/error.h>
#include <xpp/promise.h>
#include <xpp/result.h>
#include <xpp/string.h>

#include <x/base/event.h>
#include <x/base/task.h>

namespace {

using CancelResult = example::DropFiles::CancelResult;
using xpp::Bytes;
using xpp::io::ErrorKind;
using xpp::io::Result;

void expect_range(const Result<Bytes> &read, const Bytes &expected) {
  XPP_IF_OK(bytes, read) {
    EXPECT_EQ(*bytes, expected);
    return;
  }
  FAIL() << read.unwrap_err().message();
}

class DropFilesTest : public xpp::test::Fixture {
protected:
  static constexpr size_t kWorkers = 2;

  void set_up() override {
    xTaskGroupConf conf{kWorkers, 0};
    m_group = xTaskGroupCreate(&conf);
    ASSERT_NE(m_group, nullptr);
    m_loop = xEventLoopCreateWithGroup(m_group);
    ASSERT_NE(m_loop, nullptr);
    xEventLoopEnter(m_loop);

    auto scratch = xpp::test::temp_dir();
    REQUIRE(scratch) << scratch.unwrap_err();
    m_dir = std::string(scratch->to_c_string().unwrap().c_str()) + "/xpp-drop-XXXXXX";
    ASSERT_NE(::mkdtemp(&m_dir[0]), nullptr);
    m_source      = m_dir + "/source";
    m_destination = m_dir + "/destination";
    ASSERT_TRUE(xpp::fs::write(m_source.c_str(), "ab\0cdefg", 8).await().is_ok());
    ASSERT_TRUE(m_files.open(m_source.c_str(), m_destination.c_str()).is_ok());
  }

  void tear_down() override {
    m_files.reset();
    if (m_loop) {
      xEventLoopLeave();
      xEventLoopDestroy(m_loop);
    }
    if (m_group) xTaskGroupDestroy(m_group);
    if (m_source.empty()) return;
    ::unlink(m_source.c_str());
    ::unlink(m_destination.c_str());
    EXPECT_EQ(::rmdir(m_dir.c_str()), 0) << "Upload left a temporary file";
  }

  void expect_saved(const Bytes &expected) {
    auto saved = xpp::fs::read(m_destination.c_str()).await();
    ASSERT_TRUE(saved.is_ok());
    EXPECT_EQ(Bytes::from(std::move(*saved)), expected);
  }

  void expect_unpublished() {
    EXPECT_FALSE(m_files.published());
    auto exists = xpp::fs::exists(m_destination.c_str()).await();
    ASSERT_TRUE(exists.is_ok());
    EXPECT_FALSE(*exists);
  }

  // The caller's release promise also unblocks both workers on an early return.
  void hold_workers(xpp::Promise<void> (&workers)[kWorkers], std::promise<void> &release) {
    auto ready = release.get_future().share();
    for (size_t i = 0; i < kWorkers; ++i) {
      auto started = m_started[i].get_future();
      workers[i]   = xpp::work([this, i, ready] {
        m_started[i].set_value();
        ready.wait();
      });
      ASSERT_EQ(started.wait_for(std::chrono::seconds(5)), std::future_status::ready);
    }
  }

  xTaskGroup         m_group = nullptr;
  xEventLoop         m_loop  = nullptr;
  std::string        m_dir;
  std::string        m_source;
  std::string        m_destination;
  example::DropFiles m_files;
  const xpp::String  m_id    = xpp::String::from_utf8("0123456789abcdef0123456789abcdef").unwrap();
  const xpp::String  m_other = xpp::String::from_utf8("fedcba9876543210fedcba9876543210").unwrap();
  std::promise<void> m_started[kWorkers];
};

TEST_F(DropFilesTest, ConcurrentRangesAndResumeAtCommittedOffset) {
  ASSERT_TRUE(m_files.begin(m_id, 6).is_ok());
  auto conflict = m_files.begin(m_other, 6);
  ASSERT_TRUE(conflict.is_err());
  EXPECT_EQ(conflict.unwrap_err().kind(), ErrorKind::InvalidInput);
  auto written = m_files.append(Bytes::from("123")).await();
  ASSERT_TRUE(written.is_ok());
  ASSERT_EQ(*written, 3u);
  auto early = m_files.finish().await();
  ASSERT_TRUE(early.is_err());
  EXPECT_EQ(early.unwrap_err().kind(), ErrorKind::UnexpectedEof);
  expect_unpublished();

  // Hold both workers until the reconnect has superseded the queued write.
  xpp::Promise<void> workers[kWorkers];
  std::promise<void> release;
  ASSERT_NO_FATAL_FAILURE(hold_workers(workers, release));
  auto tail   = m_files.read(3, 5);
  auto stale  = m_files.append(Bytes::from("bad"));
  auto head   = m_files.read(0, 5);
  auto resume = m_files.begin(m_id, 6);
  ASSERT_TRUE(resume.is_ok());
  EXPECT_EQ(*resume, *written);
  auto pending = m_files.append(Bytes::from("456"));
  release.set_value();
  for (auto &worker : workers)
    worker.await();

  auto rejected = stale.await();
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().kind(), ErrorKind::InvalidInput);
  auto last = pending.await();
  ASSERT_TRUE(last.is_ok());
  EXPECT_EQ(*last, 6u);
  expect_unpublished();
  ASSERT_TRUE(m_files.finish().await().is_ok());
  expect_saved(Bytes::from("123456"));
  expect_range(head.await(), Bytes::from("ab\0cd", 5));
  expect_range(tail.await(), Bytes::from("cdefg"));
}

TEST_F(DropFilesTest, LostCancelReplyCannotCancelOrConfirmAnotherUpload) {
  EXPECT_EQ(m_files.cancel(m_id.as_str()), CancelResult::NoMatch);
  ASSERT_TRUE(m_files.begin(m_id, 3).is_ok());
  xpp::Promise<void> workers[kWorkers];
  std::promise<void> release;
  ASSERT_NO_FATAL_FAILURE(hold_workers(workers, release));
  auto old = m_files.append(Bytes::from("old"));
  ASSERT_EQ(m_files.cancel(m_id.as_str()), CancelResult::Cancelled);
  EXPECT_FALSE(m_files.has_upload());
  EXPECT_EQ(m_files.cancel(m_id.as_str()), CancelResult::NoMatch);

  ASSERT_TRUE(m_files.begin(m_other, 3).is_ok());
  auto pending = m_files.append(Bytes::from("new"));
  // Retrying the first cancellation must leave the new writer's epoch intact.
  EXPECT_EQ(m_files.cancel(m_id.as_str()), CancelResult::NoMatch);
  EXPECT_TRUE(m_files.has_upload());
  release.set_value();
  for (auto &worker : workers)
    worker.await();
  auto rejected = old.await();
  ASSERT_TRUE(rejected.is_err());
  EXPECT_EQ(rejected.unwrap_err().kind(), ErrorKind::InvalidInput);
  ASSERT_TRUE(pending.await().is_ok());

  EXPECT_EQ(m_files.cancel(m_id.as_str()), CancelResult::NoMatch);
  auto resume = m_files.begin(m_other, 3);
  ASSERT_TRUE(resume.is_ok());
  EXPECT_EQ(*resume, 3u);
  auto publishing = m_files.finish();
  EXPECT_EQ(m_files.cancel(m_id.as_str()), CancelResult::NoMatch);
  ASSERT_TRUE(publishing.await().is_ok());
  EXPECT_EQ(m_files.cancel(m_id.as_str()), CancelResult::NoMatch);
  EXPECT_EQ(m_files.cancel(m_other.as_str()), CancelResult::Published);
  EXPECT_EQ(m_files.cancel(m_other.as_str()), CancelResult::Published);
  EXPECT_TRUE(m_files.published());
  expect_saved(Bytes::from("new"));
}

TEST_F(DropFilesTest, CancelInvalidatesPendingPublicationAndKeepsSource) {
  ASSERT_TRUE(m_files.begin(m_id, 3).is_ok());
  ASSERT_TRUE(m_files.append(Bytes::from("old")).await().is_ok());
  auto pending = m_files.finish();
  auto range   = m_files.read(1, 4);
  ASSERT_EQ(m_files.cancel(m_id.as_str()), CancelResult::Cancelled);
  auto fresh = m_files.begin(m_id, 3);
  ASSERT_TRUE(fresh.is_ok());
  EXPECT_EQ(*fresh, 0u);
  auto cancelled = pending.await();
  ASSERT_TRUE(cancelled.is_err());
  EXPECT_EQ(cancelled.unwrap_err().kind(), ErrorKind::InvalidInput);
  expect_unpublished();
  expect_range(range.await(), Bytes::from("b\0cd", 4));
  expect_range(m_files.read(3, 2).await(), Bytes::from("cd"));
  ASSERT_TRUE(m_files.append(Bytes::from("new")).await().is_ok());
  ASSERT_TRUE(m_files.finish().await().is_ok());
  expect_saved(Bytes::from("new"));
}

TEST_F(DropFilesTest, FinishPreservesDestinationCreatedDuringUpload) {
  ASSERT_TRUE(m_files.begin(m_id, 3).is_ok());
  ASSERT_TRUE(m_files.append(Bytes::from("new")).await().is_ok());
  auto pending = m_files.finish();
  ASSERT_TRUE(xpp::fs::write(m_destination.c_str(), "existing", 8).await().is_ok());
  auto result = pending.await();
  ASSERT_TRUE(result.is_err());
  EXPECT_EQ(result.unwrap_err().kind(), ErrorKind::AlreadyExists);
  EXPECT_EQ(result.unwrap_err().raw_os_error(), EEXIST);
  EXPECT_FALSE(m_files.published());
  expect_saved(Bytes::from("existing"));
}

} // namespace
#endif // _WIN32
