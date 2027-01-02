/*
 * fs_test.cpp - Async filesystem tests
 */
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <future>
#include <string>
#include <thread>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define XFS_CLOSE(fd) close(fd)
#define XFS_UNLINK(p) unlink(p)
#define XFS_RMDIR(p)  rmdir(p)
#define XFS_TMPDIR    "/tmp"
#else
#include <fcntl.h>
#include <io.h>
#include <sys/stat.h>
#define XFS_CLOSE(fd) _close(fd)
#define XFS_UNLINK(p) _unlink(p)
#define XFS_RMDIR(p)  _rmdir(p)
#define XFS_TMPDIR    "."
#endif

#include <xpp/c_string.h>
#include <xpp/path.h>
#include <xpp/string.h>
#include <xpp/test.h>

#include <x/base/event.h>
#include <x/base/task.h>
#include <x/fs/fs.h>

static xpp::CString scratch_path(const char *name) {
  auto leaf    = xpp::PathBuf::from_string(xpp::String::from_utf8(name).unwrap());
  auto scratch = xpp::test::temp_dir();
  if (!scratch) {
    ADD_FAILURE() << "create scratch directory: " << scratch.unwrap_err();
    return {};
  }
  return scratch->join(leaf).to_c_string().unwrap();
}

class FsTest : public xpp::test::Fixture {
protected:
  xEventLoop loop = nullptr;

  void set_up() override {
    loop = xEventLoopCreate();
    xEventLoopEnter(loop);
  }
  void tear_down() override {
    xEventLoopLeave();
    xEventLoopDestroy(loop);
  }
};

/* ───────────────────── Open / Close ───────────────────── */

TEST_F(FsTest, OpenCloseAsync) {
  const auto path = scratch_path("test_open.tmp");
  xFsReq     r    = {};
  r.op            = xFsOpOpen;
  r.path          = path.c_str();
  r.flags         = O_CREAT | O_RDWR | O_TRUNC;
  r.mode          = 0644;
  r.cb            = [](xFsReq *r) {
    EXPECT_EQ(r->result, xErrno_Ok);
    EXPECT_NE(r->out_file, nullptr);
    XFS_CLOSE(xFsFileFd(r->out_file));
    XFS_UNLINK(r->path);
    xEventLoopStop(xEventLoopCurrent());
  };
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Pending);
  xEventLoopRun(loop, X_RUN_DEFAULT);
}

TEST_F(FsTest, CancelReleasesRequestAndBuffersBeforeDispatch) {
  for (int i = 0; i < 128; ++i) {
    auto        req  = new xFsReq{};
    std::string path = XFS_TMPDIR;
    req->op          = xFsOpStat;
    req->path        = path.c_str();
    req->cb          = [](xFsReq *) { ADD_FAILURE() << "cancelled request completed"; };
    ASSERT_EQ(xFsReqSubmit(req), xErrno_Pending);
    EXPECT_EQ(xFsReqCancel(req), xErrno_Ok);
    EXPECT_EQ(xFsReqCancel(req), xErrno_InvalidState);
    delete req;
  }
  xEventLoopRun(loop, X_RUN_DEFAULT);
}

TEST_F(FsTest, CompletionRetiresHandleBeforeCallbackAndReuse) {
  xFsReq req{};
  req.op    = xFsOpStat;
  req.path  = XFS_TMPDIR;
  int count = 0;
  req.arg   = &count;
  req.cb    = [](xFsReq *r) {
    EXPECT_EQ(xFsReqCancel(r), xErrno_InvalidState);
    if (++*static_cast<int *>(r->arg) == 1) EXPECT_EQ(xFsReqSubmit(r), xErrno_Pending);
  };
  ASSERT_EQ(xFsReqSubmit(&req), xErrno_Pending);
  xEventLoopRun(loop, X_RUN_DEFAULT);
  EXPECT_EQ(count, 2);
}

TEST(FsLifecycleTest, ManagedCleanupOnlyRunsForUndeliveredRequests) {
  auto loop = xEventLoopCreate();
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  int  cleaned = 0;
  auto cleanup = [](xFsReq *req) {
    EXPECT_EQ(xFsReqCancel(req), xErrno_InvalidState);
    ++*static_cast<int *>(req->arg);
  };
  xFsReq request{};
  request.op   = xFsOpStat;
  request.path = XFS_TMPDIR;
  request.cb   = [](xFsReq *) { ADD_FAILURE() << "unexpected completion"; };
  request.arg  = &cleaned;
  EXPECT_EQ(xFsReqSubmitManaged(&request, cleanup), xErrno_Pending);
  EXPECT_EQ(xFsReqCancel(&request), xErrno_Ok);
  EXPECT_EQ(xFsReqSubmitManaged(&request, cleanup), xErrno_Pending);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  EXPECT_EQ(cleaned, 1);
}

TEST(FsLifecycleTest, CancellingQueuedRequestSkipsWorkerAndCanRunOnAnotherThread) {
  xTaskGroupConf config = {1, 0};
  auto           group  = xTaskGroupCreate(&config);
  ASSERT_NE(group, nullptr);
  auto loop = xEventLoopCreateWithGroup(group);
  ASSERT_NE(loop, nullptr);
  xEventLoopEnter(loop);
  std::promise<void> release;
  auto               blocker = xTaskSubmit(
    group,
    [](void *arg) -> void               *{
      static_cast<std::promise<void> *>(arg)->get_future().wait();
      return nullptr;
    },
    &release);
  ASSERT_NE(blocker, nullptr);
  {
    xFsReq req{};
    req.op   = xFsOpStat;
    req.path = XFS_TMPDIR;
    req.cb   = [](xFsReq *) { ADD_FAILURE() << "cancelled request completed"; };
    EXPECT_EQ(xFsReqSubmit(&req), xErrno_Pending);
    std::thread cancel([&] { EXPECT_EQ(xFsReqCancel(&req), xErrno_Ok); });
    cancel.join();
  }
  release.set_value();
  xEventLoopRun(loop, X_RUN_DEFAULT);
  xEventLoopLeave();
  xEventLoopDestroy(loop);
  xTaskGroupDestroy(group);
}

TEST_F(FsTest, OpenCloseSync) {
  const auto path = scratch_path("test_sync.tmp");
  xFsReq     r    = {};
  r.op            = xFsOpOpen;
  r.path          = path.c_str();
  r.flags         = O_CREAT | O_RDWR | O_TRUNC;
  r.mode          = 0644;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  ASSERT_NE(r.out_file, nullptr);
  XFS_CLOSE(xFsFileFd(r.out_file));
  XFS_UNLINK(path.c_str());
}

/* ───────────────────── Read / Write ───────────────────── */

TEST_F(FsTest, WriteRead) {
  const auto  path    = scratch_path("test_rw.tmp");
  const char *msg     = "hello async fs!";
  char        buf[64] = {0};

  xFsReq r = {};
  r.op     = xFsOpOpen;
  r.path   = path.c_str();
  r.flags  = O_CREAT | O_RDWR | O_TRUNC;
  r.mode   = 0644;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  ASSERT_NE(r.out_file, nullptr);

  r.op   = xFsOpWrite;
  r.file = r.out_file;
  r.buf  = const_cast<char *>(msg);
  r.len  = strlen(msg);
  r.cb   = [](xFsReq *r) {
    EXPECT_EQ(r->result, xErrno_Ok);
    xEventLoopStop(xEventLoopCurrent());
  };
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Pending);
  xEventLoopRun(loop, X_RUN_DEFAULT);

  xFile f  = r.file;
  r.op     = xFsOpRead;
  r.buf    = buf;
  r.len    = sizeof(buf);
  r.offset = 0;
  r.cb     = [](xFsReq *r) {
    EXPECT_EQ(r->result, xErrno_Ok);
    EXPECT_EQ(memcmp(r->buf, "hello async fs!", r->retval), 0);
    XFS_CLOSE(xFsFileFd(r->file));
    XFS_UNLINK(r->path);
    xEventLoopStop(xEventLoopCurrent());
  };
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Pending);
  xEventLoopRun(loop, X_RUN_DEFAULT);
}

/* ───────────────────── Stat ───────────────────── */

TEST_F(FsTest, Stat) {
  xFsReq r = {};
  r.op     = xFsOpStat;
#if !defined(_WIN32)
  r.path = "/tmp";
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_TRUE(r.stat.mode & S_IFDIR);
#else
  r.path = ".";
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_TRUE(r.stat.mode & _S_IFDIR);
#endif
}

/* ───────────────────── Mkdir / Unlink ───────────────────── */

TEST_F(FsTest, MkdirAndCleanup) {
  const auto path = scratch_path("test_dir");
  xFsReq     r    = {};
  r.op            = xFsOpMkdir;
  r.path          = path.c_str();
  r.mode          = 0755;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_EQ(XFS_RMDIR(path.c_str()), 0);
}

TEST_F(FsTest, UnlinkFile) {
  const auto path = scratch_path("test_rm.tmp");
  xFsReq     r    = {};
  r.op            = xFsOpOpen;
  r.path          = path.c_str();
  r.flags         = O_CREAT | O_RDWR;
  r.mode          = 0644;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  XFS_CLOSE(xFsFileFd(r.out_file));

  r.op = xFsOpUnlink;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
}

/* ───────────────────── Error paths ───────────────────── */

TEST_F(FsTest, NullReqReturnsInvalidArg) {
  EXPECT_EQ(xFsReqSubmit(nullptr), xErrno_InvalidArg);
}

TEST_F(FsTest, FileDescriptorZeroIsDistinctFromAbsentHandle) {
  EXPECT_EQ(xFsFileFd(nullptr), -1);
  EXPECT_EQ(xFsFileFromFd(-1), nullptr);
  EXPECT_NE(xFsFileFromFd(0), nullptr);
  EXPECT_EQ(xFsFileFd(xFsFileFromFd(0)), 0);
  EXPECT_EQ(xFsFileFd(xFsFileFromFd(123)), 123);
}

#ifdef _WIN32
TEST_F(FsTest, WidePathRelativeRoundTrip) {
  wchar_t     source[] = L".\\__xfs_test_wide_\u00e4.tmp";
  wchar_t     target[] = L".\\__xfs_test_wide_\u00f6.tmp";
  const char *msg      = "hello wide fs!";
  char        buf[32]  = {0};

  xFsReq r    = {};
  r.op        = xFsOpOpen;
  r.wide_path = source;
  r.flags     = O_CREAT | O_RDWR | O_TRUNC;
  r.mode      = 0644;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_EQ(r.result, xErrno_Ok);
  ASSERT_NE(r.out_file, nullptr);
  xFile file = r.out_file;

  r        = {};
  r.op     = xFsOpWrite;
  r.file   = file;
  r.buf    = const_cast<char *>(msg);
  r.len    = strlen(msg);
  r.offset = 4;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_EQ(r.retval, static_cast<ssize_t>(strlen(msg)));

  r        = {};
  r.op     = xFsOpRead;
  r.file   = file;
  r.buf    = buf;
  r.len    = sizeof(buf);
  r.offset = 4;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  ASSERT_EQ(r.retval, static_cast<ssize_t>(strlen(msg)));
  EXPECT_EQ(memcmp(buf, msg, r.retval), 0);

  r           = {};
  r.op        = xFsOpRename;
  r.wide_path = source;
  r.buf       = target;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_EQ(r.result, xErrno_Ok);

  r      = {};
  r.op   = xFsOpClose;
  r.file = file;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_EQ(r.result, xErrno_Ok);

  r           = {};
  r.op        = xFsOpUnlink;
  r.wide_path = target;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  EXPECT_EQ(r.result, xErrno_Ok);
}
#endif

TEST_F(FsTest, WorkerErrnoIsDeliveredAndClearedOnReuse) {
  xFsReq req = {};
  req.op     = xFsOpStat;
  req.path   = "";
  req.cb     = [](xFsReq *r) {
    EXPECT_EQ(r->result, xErrno_SysError);
    EXPECT_EQ(r->os_error, ENOENT);
    xEventLoopStop(xEventLoopCurrent());
  };
  ASSERT_EQ(xFsReqSubmit(&req), xErrno_Pending);
  xEventLoopRun(loop, X_RUN_DEFAULT);
  req.cb   = nullptr;
  req.path = ".";
  ASSERT_EQ(xFsReqSubmit(&req), xErrno_Ok);
  EXPECT_EQ(req.os_error, 0);
}

TEST_F(FsTest, OpenNonexistent) {
  const auto path = scratch_path("nonexistent_XXXXXX");
  xFsReq     r    = {};
  r.op            = xFsOpOpen;
  r.path          = path.c_str();
  r.flags         = O_RDONLY;
  ASSERT_NE(xFsReqSubmit(&r), xErrno_Ok);
}

/* ───────────────────── Rmdir ───────────────────── */

TEST_F(FsTest, RmdirEmptyDir) {
  const auto path = scratch_path("test_rmdir");
  xFsReq     r    = {};

  /* Create a dir first */
  r.op   = xFsOpMkdir;
  r.path = path.c_str();
  r.mode = 0755;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);

  /* Remove it */
  r      = {};
  r.op   = xFsOpRmdir;
  r.path = path.c_str();
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);

  /* Verify it's gone */
  struct stat st;
  EXPECT_NE(stat(path.c_str(), &st), 0);
}

TEST_F(FsTest, RmdirNonEmptyDirFails) {
  const auto path  = scratch_path("test_rmdir_ne");
  const auto child = scratch_path("test_rmdir_ne/child.tmp");
  xFsReq     r     = {};

  /* Create a dir */
  r.op   = xFsOpMkdir;
  r.path = path.c_str();
  r.mode = 0755;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);

  /* Create a file inside it */
  r       = {};
  r.op    = xFsOpOpen;
  r.path  = child.c_str();
  r.flags = O_CREAT | O_RDWR;
  r.mode  = 0644;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  XFS_CLOSE(xFsFileFd(r.out_file));

  /* Rmdir should fail — directory not empty */
  r      = {};
  r.op   = xFsOpRmdir;
  r.path = path.c_str();
  ASSERT_NE(xFsReqSubmit(&r), xErrno_Ok);

  /* Cleanup: remove child then dir */
  r      = {};
  r.op   = xFsOpUnlink;
  r.path = child.c_str();
  xFsReqSubmit(&r);

  r      = {};
  r.op   = xFsOpRmdir;
  r.path = path.c_str();
  xFsReqSubmit(&r);
}

TEST_F(FsTest, RmdirNonexistentFails) {
  const auto path = scratch_path("no_such_dir_XXXXXX");
  xFsReq     r    = {};
  r.op            = xFsOpRmdir;
  r.path          = path.c_str();
  ASSERT_NE(xFsReqSubmit(&r), xErrno_Ok);
}

TEST_F(FsTest, RmdirOnFileFails) {
  const auto path = scratch_path("test_rmdir_file.tmp");
  xFsReq     r    = {};

  /* Create a regular file */
  r.op    = xFsOpOpen;
  r.path  = path.c_str();
  r.flags = O_CREAT | O_RDWR;
  r.mode  = 0644;
  ASSERT_EQ(xFsReqSubmit(&r), xErrno_Ok);
  XFS_CLOSE(xFsFileFd(r.out_file));

  /* Rmdir on a file should fail */
  r      = {};
  r.op   = xFsOpRmdir;
  r.path = path.c_str();
  ASSERT_NE(xFsReqSubmit(&r), xErrno_Ok);

  /* Cleanup */
  r      = {};
  r.op   = xFsOpUnlink;
  r.path = path.c_str();
  xFsReqSubmit(&r);
}
