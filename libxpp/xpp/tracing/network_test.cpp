/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING && !defined(_WIN32)

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdint.h>
#include <sys/socket.h>
#include <unistd.h>

#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include <x/base/error.h>
#include <x/base/event.h>
#include <x/base/trace.h>
#include <x/http/server.h>
#include <x/net/tcp.h>
#include <x/trace/tracer.h>

namespace {

struct RecordStore {
  std::mutex                mutex;
  std::vector<xTraceRecord> batch;
  std::vector<xTraceRecord> values;
  std::mutex                flush_mutex;
  std::condition_variable   flushed_changed;
  bool                      flushed     = false;
  int                       flush_error = -1;
};

void collect(void *arg, const xTraceRecord *records, size_t count) {
  auto                       *store = static_cast<RecordStore *>(arg);
  std::lock_guard<std::mutex> lock(store->mutex);
  store->batch.insert(store->batch.end(), records, records + count);
}

void flushed(void *arg, int error) {
  auto                       *store = static_cast<RecordStore *>(arg);
  std::lock_guard<std::mutex> flush_lock(store->flush_mutex);
  {
    std::lock_guard<std::mutex> lock(store->mutex);
    store->values.insert(store->values.end(), store->batch.begin(), store->batch.end());
    store->batch.clear();
  }
  store->flush_error = error;
  store->flushed     = true;
  store->flushed_changed.notify_all();
}

class TraceTracer {
public:
  TraceTracer() {
    EXPECT_EQ(xTracerOpen(1, 1024, 1.0, collect, &m_store, nullptr, &m_tracer), 0);
  }

  ~TraceTracer() {
    if (m_tracer) xTracerDestroy(m_tracer);
  }

  bool valid() const {
    return m_tracer != nullptr;
  }

  xTraceContext bind(xTraceSink sink, uint64_t trace_id, uint64_t span_id, uint64_t task_id) {
    xTraceContext context = {};
    context.sink          = sink;
    context.trace_id      = trace_id;
    context.span_id       = span_id;
    context.task_id       = task_id;
    return xTraceSwap(context);
  }

  xTraceContext bind_tracer(uint64_t trace_id, uint64_t span_id, uint64_t task_id) {
    return bind(xTracerContext(m_tracer).sink, trace_id, span_id, task_id);
  }

  static void restore(xTraceContext previous) {
    xTraceSwap(previous);
  }

  std::vector<xTraceRecord> snapshot() {
    {
      std::lock_guard<std::mutex> lock(m_store.flush_mutex);
      m_store.flushed = false;
    }
    xTracerFlush(m_tracer, flushed, &m_store);
    std::unique_lock<std::mutex> lock(m_store.flush_mutex);
    if (!m_store.flushed_changed.wait_for(lock, std::chrono::seconds(5),
                                          [this]() { return m_store.flushed; })) {
      ADD_FAILURE() << "timed out waiting for tracer flush";
      return {};
    }
    EXPECT_EQ(m_store.flush_error, 0);
    return m_store.values;
  }

private:
  RecordStore m_store;
  xTracer     m_tracer = nullptr;
};

class NetworkTraceTest : public ::testing::Test {
protected:
  xEventLoop loop = nullptr;

  void SetUp() override {
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
  }

  void TearDown() override {
    xEventLoopLeave();
    if (loop) xEventLoopDestroy(loop);
  }
};

struct ConnectState {
  xTcpConn conn  = nullptr;
  xErrno   error = xErrno_Unknown;
  bool     done  = false;
};

void on_connect(xTcpConn conn, xErrno error, void *arg) {
  auto *state  = static_cast<ConnectState *>(arg);
  state->conn  = conn;
  state->error = error;
  state->done  = true;
}

struct AcceptState {
  xTcpConn conn  = nullptr;
  xErrno   error = xErrno_Unknown;
  bool     done  = false;
};

struct UpgradeState {
  xTransport *transport = nullptr;
  xErrno      error     = xErrno_Ok;
  bool        done      = false;
};

void on_accept(xTcpListener, xTcpConn conn, const sockaddr *, socklen_t, void *arg) {
  auto *state  = static_cast<AcceptState *>(arg);
  state->conn  = conn;
  state->error = xErrno_Ok;
  state->done  = true;
}

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
void on_upgrade(xSocket sock, xEventMask, void *arg) {
  auto *state  = static_cast<UpgradeState *>(arg);
  int   result = state->transport->handshake(state->transport->ctx);
  switch (result) {
  case xTransportResult_Done:
    state->done = true;
    xSocketSetMask(sock, 0);
    break;
  case xTransportResult_WantRead:
    xSocketSetMask(sock, xEvent_Read);
    break;
  case xTransportResult_WantWrite:
    xSocketSetMask(sock, xEvent_Write);
    break;
  default:
    state->error = xErrno_SysError;
    state->done  = true;
    xSocketSetMask(sock, 0);
    break;
  }
}
#endif

uint16_t listener_port(xTcpListener listener) {
  sockaddr_in addr{};
  socklen_t   len = sizeof(addr);
  if (getsockname(xSocketFd(xTcpListenerSocket(listener)), reinterpret_cast<sockaddr *>(&addr),
                  &len) != 0)
    return 0;
  return ntohs(addr.sin_port);
}

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
int connect_raw(uint16_t port) {
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = htons(port);
  int fd               = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return -1;
  if (connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    close(fd);
    return -1;
  }
  return fd;
}
#endif

void pump_until(xEventLoop loop, const std::function<bool()> &done, int timeout_ms = 5000) {
  auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
  while (!done() && std::chrono::steady_clock::now() < deadline)
    xEventLoopRun(loop, X_RUN_NOWAIT);
}

std::vector<xTraceRecord> records_of(const std::vector<xTraceRecord> &records, xTraceKind kind) {
  std::vector<xTraceRecord> out;
  for (const auto &r : records)
    if (r.kind == kind) out.push_back(r);
  return out;
}

void wait_readable(xTcpConn conn, int timeout_ms = 5000) {
  pollfd pfd{};
  pfd.fd     = xSocketFd(xTcpConnSocket(conn));
  pfd.events = POLLIN;
  ASSERT_GE(poll(&pfd, 1, timeout_ms), 0);
  ASSERT_TRUE(pfd.revents & (POLLIN | POLLHUP | POLLERR));
}

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
void expect_paired_handshakes(const std::vector<xTraceRecord> &records) {
  auto begins = records_of(records, xTraceKind_TlsHandshakeBegin);
  auto ends   = records_of(records, xTraceKind_TlsHandshakeEnd);
  ASSERT_FALSE(begins.empty());
  ASSERT_EQ(begins.size(), ends.size());

  std::set<uint64_t> subjects;
  for (const auto &record : begins) {
    EXPECT_NE(record.subject, 0u);
    EXPECT_TRUE(subjects.insert(record.subject).second);
  }
  for (const auto &record : ends) {
    EXPECT_NE(record.subject, 0u);
    EXPECT_EQ(subjects.count(record.subject), 1u);
  }
}
#endif

TEST_F(NetworkTraceTest, PlainLoopbackRecordsConnectAcceptIoAndClose) {
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  xTraceContext previous = tracing.bind_tracer(0, 0, 0);
  AcceptState   accepted;
  xTcpListener  listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, on_accept, &accepted);
  ASSERT_NE(listener, nullptr);
  uint16_t port = listener_port(listener);
  ASSERT_NE(port, 0);

  ConnectState connected;
  ASSERT_EQ(xTcpConnect("127.0.0.1", port, nullptr, on_connect, &connected), xErrno_Ok);
  TraceTracer::restore(previous);

  pump_until(loop, [&] { return connected.done && accepted.done; });
  ASSERT_TRUE(connected.done);
  ASSERT_TRUE(accepted.done);
  ASSERT_EQ(connected.error, xErrno_Ok);
  ASSERT_NE(connected.conn, nullptr);
  ASSERT_NE(accepted.conn, nullptr);

  xTraceContext io_ctx = tracing.bind_tracer(0, 0, 0);
  errno                = ERANGE;
  ASSERT_EQ(xTcpConnSend(connected.conn, "hello", 5), 5);
  EXPECT_EQ(errno, ERANGE);
  wait_readable(accepted.conn);
  char    buffer[16] = {};
  xReader server_r   = xTcpConnReader(accepted.conn);
  errno              = ERANGE;
  EXPECT_EQ(xRead(server_r, buffer, sizeof(buffer)), 5);
  EXPECT_EQ(errno, ERANGE);
  EXPECT_STREQ(buffer, "hello");

  xWriter client_w = xTcpConnWriter(connected.conn);
  errno            = ERANGE;
  EXPECT_EQ(xWrite(client_w, "abc", 3), 3);
  EXPECT_EQ(errno, ERANGE);
  wait_readable(accepted.conn);
  memset(buffer, 0, sizeof(buffer));
  errno = ERANGE;
  EXPECT_EQ(xTcpConnRecv(accepted.conn, buffer, sizeof(buffer)), 3);
  EXPECT_EQ(errno, ERANGE);
  EXPECT_STREQ(buffer, "abc");
  TraceTracer::restore(io_ctx);

  xTcpConnClose(connected.conn);
  xTcpConnClose(accepted.conn);
  xTcpListenerDestroy(listener);

  auto records  = tracing.snapshot();
  auto connects = records_of(records, xTraceKind_TcpConnect);
  auto accepts  = records_of(records, xTraceKind_TcpAccept);
  auto reads    = records_of(records, xTraceKind_TcpRead);
  auto writes   = records_of(records, xTraceKind_TcpWrite);
  auto closes   = records_of(records, xTraceKind_TcpClose);
  ASSERT_EQ(connects.size(), 1u);
  ASSERT_EQ(accepts.size(), 1u);
  ASSERT_EQ(reads.size(), 2u);
  ASSERT_EQ(writes.size(), 2u);
  ASSERT_EQ(closes.size(), 2u);
  EXPECT_NE(connects[0].subject, 0u);
  EXPECT_NE(accepts[0].subject, 0u);
  std::set<uint64_t> read_bytes;
  std::set<uint64_t> write_bytes;
  for (const auto &read : reads) {
    EXPECT_EQ(read.subject, accepts[0].subject);
    read_bytes.insert(read.value);
  }
  for (const auto &write : writes) {
    EXPECT_EQ(write.subject, connects[0].subject);
    write_bytes.insert(write.value);
  }
  EXPECT_EQ(read_bytes, (std::set<uint64_t>{3, 5}));
  EXPECT_EQ(write_bytes, (std::set<uint64_t>{3, 5}));
  EXPECT_EQ(closes[0].subject, connects[0].subject);
  EXPECT_EQ(closes[1].subject, accepts[0].subject);
}

TEST_F(NetworkTraceTest, PlainConnectFailureRecordsFailure) {
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  int raw = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(raw, 0);
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  ASSERT_EQ(bind(raw, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), 0);
  socklen_t len = sizeof(addr);
  ASSERT_EQ(getsockname(raw, reinterpret_cast<sockaddr *>(&addr), &len), 0);
  uint16_t port = ntohs(addr.sin_port);
  close(raw);

  xTraceContext   previous = tracing.bind_tracer(0, 0, 0);
  ConnectState    connected;
  xTcpConnectConf conf{};
  conf.timeout_ms = 1000;
  ASSERT_EQ(xTcpConnect("127.0.0.1", port, &conf, on_connect, &connected), xErrno_Ok);
  TraceTracer::restore(previous);
  pump_until(loop, [&] { return connected.done; });
  ASSERT_TRUE(connected.done);
  EXPECT_NE(connected.error, xErrno_Ok);

  auto records  = tracing.snapshot();
  auto connects = records_of(records, xTraceKind_TcpConnect);
  ASSERT_EQ(connects.size(), 1u);
  EXPECT_NE(connects[0].subject, 0u);
  EXPECT_NE(connects[0].value, 0u);
}

TEST_F(NetworkTraceTest, CapturedContextSurvivesEventLoopAndIo) {
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  xTraceContext previous = tracing.bind_tracer(0x101, 0x202, 0x303);
  AcceptState   accepted;
  xTcpListener  listener = xTcpListenerCreate("127.0.0.1", 0, nullptr, on_accept, &accepted);
  ASSERT_NE(listener, nullptr);
  ConnectState connected;
  ASSERT_EQ(xTcpConnect("127.0.0.1", listener_port(listener), nullptr, on_connect, &connected),
            xErrno_Ok);
  TraceTracer::restore(previous);
  ASSERT_EQ(xTraceCurrent().sink, nullptr);

  pump_until(loop, [&] { return connected.done && accepted.done; });
  ASSERT_TRUE(connected.done && accepted.done);
  ASSERT_NE(connected.conn, nullptr);
  ASSERT_NE(accepted.conn, nullptr);

  ASSERT_EQ(xTcpConnSend(connected.conn, "abc", 3), 3);
  wait_readable(accepted.conn);
  char buf[8] = {};
  EXPECT_EQ(xTcpConnRecv(accepted.conn, buf, sizeof(buf)), 3);
  xTcpConnClose(connected.conn);
  xTcpConnClose(accepted.conn);
  xTcpListenerDestroy(listener);

  auto records = tracing.snapshot();
  int  seen    = 0;
  for (const auto &r : records) {
    if (r.kind == xTraceKind_TcpConnect || r.kind == xTraceKind_TcpAccept ||
        r.kind == xTraceKind_TcpRead || r.kind == xTraceKind_TcpWrite ||
        r.kind == xTraceKind_TcpClose) {
      ++seen;
      EXPECT_EQ(r.trace_id, 0x101u);
      EXPECT_EQ(r.span_id, 0x202u);
      EXPECT_EQ(r.task_id, 0x303u);
    }
  }
  EXPECT_EQ(seen, 6);
}

TEST_F(NetworkTraceTest, TlsLoopbackEmitsPairedHandshakes) {
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  GTEST_SKIP() << "no TLS backend";
#else
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  char cfg[] = "/tmp/xpp-net-trace-XXXXXX";
  ASSERT_NE(mkdtemp(cfg), nullptr);
  std::string cert = std::string(cfg) + "/cert.pem";
  std::string key  = std::string(cfg) + "/key.pem";
  std::string cmd  = "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                     "-addext subjectAltName=DNS:localhost -keyout " +
                    key + " -out " + cert + " 2>/dev/null";
  ASSERT_EQ(std::system(cmd.c_str()), 0);
  xTlsConf server_conf{};
  server_conf.cert        = cert.c_str();
  server_conf.key         = key.c_str();
  server_conf.skip_verify = 1;
  xTlsConf client_conf{};
  client_conf.ca          = cert.c_str();
  client_conf.skip_verify = 1;

  xTlsCtx server_ctx = xTlsCtxCreate(&server_conf);
  xTlsCtx client_ctx = xTlsCtxCreate(&client_conf);
  unlink(cert.c_str());
  unlink(key.c_str());
  rmdir(cfg);
  ASSERT_NE(server_ctx, nullptr);
  ASSERT_NE(client_ctx, nullptr);

  xTcpListenerConf lconf{};
  lconf.tls_ctx = server_ctx;
  xTcpConnectConf cconf{};
  cconf.tls_ctx = client_ctx;

  xTraceContext previous = tracing.bind_tracer(0, 0, 0);
  AcceptState   accepted;
  xTcpListener  listener = xTcpListenerCreate("127.0.0.1", 0, &lconf, on_accept, &accepted);
  ASSERT_NE(listener, nullptr);
  ConnectState connected;
  ASSERT_EQ(xTcpConnect("127.0.0.1", listener_port(listener), &cconf, on_connect, &connected),
            xErrno_Ok);
  TraceTracer::restore(previous);
  xTlsCtxDestroy(server_ctx);
  xTlsCtxDestroy(client_ctx);

  pump_until(loop, [&] { return connected.done && accepted.done; }, 10000);
  ASSERT_TRUE(connected.done);
  ASSERT_TRUE(accepted.done);
  ASSERT_EQ(connected.error, xErrno_Ok);
  ASSERT_NE(connected.conn, nullptr);
  ASSERT_NE(accepted.conn, nullptr);

  xTcpConnClose(connected.conn);
  xTcpConnClose(accepted.conn);
  xTcpListenerDestroy(listener);

  auto records = tracing.snapshot();
  expect_paired_handshakes(records);
  auto ends  = records_of(records, xTraceKind_TlsHandshakeEnd);
  auto conns = records_of(records, xTraceKind_TcpConnect);
  auto accs  = records_of(records, xTraceKind_TcpAccept);
  ASSERT_EQ(ends.size(), 2u);
  ASSERT_GE(conns.size(), 1u);
  ASSERT_GE(accs.size(), 1u);
  EXPECT_EQ(ends[0].value, 0u);
  EXPECT_EQ(ends[1].value, 0u);
  std::set<uint64_t> expected = {conns[0].subject, accs[0].subject};
  for (const auto &end : ends)
    EXPECT_EQ(expected.count(end.subject), 1u);
#endif
}

TEST_F(NetworkTraceTest, TlsUpgradeRetainsConnectionSubject) {
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  GTEST_SKIP() << "no TLS backend";
#else
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  char cfg[] = "/tmp/xpp-net-trace-XXXXXX";
  ASSERT_NE(mkdtemp(cfg), nullptr);
  std::string cert = std::string(cfg) + "/cert.pem";
  std::string key  = std::string(cfg) + "/key.pem";
  std::string cmd  = "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                     "-addext subjectAltName=DNS:localhost -keyout " +
                    key + " -out " + cert + " 2>/dev/null";
  ASSERT_EQ(std::system(cmd.c_str()), 0);
  xTlsConf server_conf{};
  server_conf.cert        = cert.c_str();
  server_conf.key         = key.c_str();
  server_conf.skip_verify = 1;
  xTlsConf client_conf{};
  client_conf.ca          = cert.c_str();
  client_conf.skip_verify = 1;

  xTlsCtx server_ctx = xTlsCtxCreate(&server_conf);
  xTlsCtx client_ctx = xTlsCtxCreate(&client_conf);
  unlink(cert.c_str());
  unlink(key.c_str());
  rmdir(cfg);
  ASSERT_NE(server_ctx, nullptr);
  ASSERT_NE(client_ctx, nullptr);

  xTcpListenerConf lconf{};
  lconf.tls_ctx          = server_ctx;
  xTraceContext previous = tracing.bind_tracer(0, 0, 0);
  AcceptState   accepted;
  xTcpListener  listener = xTcpListenerCreate("127.0.0.1", 0, &lconf, on_accept, &accepted);
  ASSERT_NE(listener, nullptr);
  ConnectState connected;
  ASSERT_EQ(xTcpConnect("127.0.0.1", listener_port(listener), nullptr, on_connect, &connected),
            xErrno_Ok);
  TraceTracer::restore(previous);

  pump_until(loop, [&] { return connected.done; }, 10000);
  ASSERT_TRUE(connected.done);
  ASSERT_EQ(connected.error, xErrno_Ok);
  ASSERT_NE(connected.conn, nullptr);
  ASSERT_EQ(xTcpConnStartTls(connected.conn, client_ctx, "localhost"), xErrno_Ok);

  UpgradeState upgrade;
  upgrade.transport = xTcpConnTransport(connected.conn);
  ASSERT_NE(upgrade.transport, nullptr);
  ASSERT_EQ(xSocketSetCallback(xTcpConnSocket(connected.conn), on_upgrade, &upgrade), xErrno_Ok);
  ASSERT_EQ(xSocketSetMask(xTcpConnSocket(connected.conn), xEvent_Read | xEvent_Write), xErrno_Ok);
  on_upgrade(xTcpConnSocket(connected.conn), xEvent_Read | xEvent_Write, &upgrade);

  pump_until(loop, [&] { return upgrade.done && accepted.done; }, 10000);
  ASSERT_TRUE(upgrade.done);
  EXPECT_EQ(upgrade.error, xErrno_Ok);
  ASSERT_TRUE(accepted.done);
  ASSERT_NE(accepted.conn, nullptr);

  xTcpConnClose(connected.conn);
  xTcpConnClose(accepted.conn);
  xTcpListenerDestroy(listener);
  xTlsCtxDestroy(server_ctx);
  xTlsCtxDestroy(client_ctx);

  auto records = tracing.snapshot();
  expect_paired_handshakes(records);
  auto ends     = records_of(records, xTraceKind_TlsHandshakeEnd);
  auto connects = records_of(records, xTraceKind_TcpConnect);
  auto accepts  = records_of(records, xTraceKind_TcpAccept);
  ASSERT_EQ(ends.size(), 2u);
  ASSERT_EQ(connects.size(), 1u);
  ASSERT_EQ(accepts.size(), 1u);
  EXPECT_EQ(ends[0].value, 0u);
  EXPECT_EQ(ends[1].value, 0u);
  std::set<uint64_t> expected = {connects[0].subject, accepts[0].subject};
  for (const auto &end : ends)
    EXPECT_EQ(expected.count(end.subject), 1u);
  EXPECT_EQ(ends[0].subject, connects[0].subject);
  EXPECT_NE(ends[1].subject, connects[0].subject);
#endif
}

TEST_F(NetworkTraceTest, TlsRejectedHandshakeEndsWithFailure) {
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  GTEST_SKIP() << "no TLS backend";
#else
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  char cfg[] = "/tmp/xpp-net-trace-XXXXXX";
  ASSERT_NE(mkdtemp(cfg), nullptr);
  std::string cert = std::string(cfg) + "/cert.pem";
  std::string key  = std::string(cfg) + "/key.pem";
  std::string cmd  = "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                     "-addext subjectAltName=DNS:localhost -keyout " +
                    key + " -out " + cert + " 2>/dev/null";
  ASSERT_EQ(std::system(cmd.c_str()), 0);
  xTlsConf client_conf{};
  client_conf.ca          = cert.c_str();
  client_conf.skip_verify = 1;

  xTlsCtx client_ctx = xTlsCtxCreate(&client_conf);
  unlink(cert.c_str());
  unlink(key.c_str());
  rmdir(cfg);
  ASSERT_NE(client_ctx, nullptr);

  int raw_listener = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(raw_listener, 0);
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = 0;
  ASSERT_EQ(bind(raw_listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(listen(raw_listener, 8), 0);
  socklen_t len = sizeof(addr);
  ASSERT_EQ(getsockname(raw_listener, reinterpret_cast<sockaddr *>(&addr), &len), 0);
  uint16_t port = ntohs(addr.sin_port);

  xTraceContext   previous = tracing.bind_tracer(0, 0, 0);
  xTcpConnectConf cconf{};
  cconf.tls_ctx = client_ctx;
  ConnectState connected;
  ASSERT_EQ(xTcpConnect("127.0.0.1", port, &cconf, on_connect, &connected), xErrno_Ok);
  TraceTracer::restore(previous);
  xTlsCtxDestroy(client_ctx);

  std::thread reject([raw_listener]() {
    int server = accept(raw_listener, nullptr, nullptr);
    if (server >= 0) {
      const char invalid[] = "not a TLS handshake";
      (void)write(server, invalid, sizeof(invalid) - 1);
      close(server);
    }
  });
  pump_until(loop, [&] { return connected.done; }, 10000);
  reject.join();
  close(raw_listener);
  ASSERT_TRUE(connected.done);
  EXPECT_NE(connected.error, xErrno_Ok);

  auto records = tracing.snapshot();
  expect_paired_handshakes(records);
  auto ends = records_of(records, xTraceKind_TlsHandshakeEnd);
  ASSERT_EQ(ends.size(), 1u);
  EXPECT_NE(ends[0].value, 0u);
#endif
}

TEST_F(NetworkTraceTest, TlsListenerDestroyRecordsCancellation) {
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  GTEST_SKIP() << "no TLS backend";
#else
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  char cfg[] = "/tmp/xpp-net-trace-XXXXXX";
  ASSERT_NE(mkdtemp(cfg), nullptr);
  std::string cert = std::string(cfg) + "/cert.pem";
  std::string key  = std::string(cfg) + "/key.pem";
  std::string cmd  = "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                     "-addext subjectAltName=DNS:localhost -keyout " +
                    key + " -out " + cert + " 2>/dev/null";
  ASSERT_EQ(std::system(cmd.c_str()), 0);
  xTlsConf server_conf{};
  server_conf.cert        = cert.c_str();
  server_conf.key         = key.c_str();
  server_conf.skip_verify = 1;
  xTlsCtx server_ctx      = xTlsCtxCreate(&server_conf);
  unlink(cert.c_str());
  unlink(key.c_str());
  rmdir(cfg);
  ASSERT_NE(server_ctx, nullptr);

  xTcpListenerConf lconf{};
  lconf.tls_ctx          = server_ctx;
  xTraceContext previous = tracing.bind_tracer(0, 0, 0);
  AcceptState   accepted;
  xTcpListener  listener = xTcpListenerCreate("127.0.0.1", 0, &lconf, on_accept, &accepted);
  ASSERT_NE(listener, nullptr);
  TraceTracer::restore(previous);
  xTlsCtxDestroy(server_ctx);

  int idle = connect_raw(listener_port(listener));
  ASSERT_GE(idle, 0);
  std::vector<xTraceRecord> records;
  auto                      deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  do {
    records = tracing.snapshot();
    if (records_of(records, xTraceKind_TlsHandshakeBegin).size() >= 1u) break;
    xEventLoopRun(loop, X_RUN_NOWAIT);
  } while (std::chrono::steady_clock::now() < deadline);
  xTcpListenerDestroy(listener);
  close(idle);

  records = tracing.snapshot();
  expect_paired_handshakes(records);
  auto ends = records_of(records, xTraceKind_TlsHandshakeEnd);
  ASSERT_EQ(ends.size(), 1u);
  EXPECT_EQ(ends[0].value, (uint64_t)xErrno_Cancelled);
#endif
}

TEST_F(NetworkTraceTest, HttpServerAcceptFdDirectTlsHandshakeIsTraced) {
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  GTEST_SKIP() << "no TLS backend";
#else
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  char cfg[] = "/tmp/xpp-net-trace-XXXXXX";
  ASSERT_NE(mkdtemp(cfg), nullptr);
  std::string cert = std::string(cfg) + "/cert.pem";
  std::string key  = std::string(cfg) + "/key.pem";
  std::string cmd  = "openssl req -x509 -newkey rsa:2048 -nodes -days 1 -subj /CN=localhost "
                     "-addext subjectAltName=DNS:localhost -keyout " +
                    key + " -out " + cert + " 2>/dev/null";
  ASSERT_EQ(std::system(cmd.c_str()), 0);
  xTlsConf server_conf{};
  server_conf.cert        = cert.c_str();
  server_conf.key         = key.c_str();
  server_conf.skip_verify = 1;
  xTlsConf client_conf{};
  client_conf.ca          = cert.c_str();
  client_conf.skip_verify = 1;

  xHttpServer server = xHttpServerCreate(nullptr);
  ASSERT_NE(server, nullptr);
  ASSERT_EQ(xHttpServerSetTls(server, &server_conf), xErrno_Ok);

  xTlsCtx client_ctx = xTlsCtxCreate(&client_conf);
  unlink(cert.c_str());
  unlink(key.c_str());
  rmdir(cfg);
  ASSERT_NE(client_ctx, nullptr);

  xTraceContext previous = tracing.bind_tracer(0x401, 0x402, 0x403);
  xTcpListener  listener = xTcpListenerCreateFd(
    "127.0.0.1", 0, nullptr,
    [](xTcpListener, int fd, const sockaddr *, socklen_t, void *arg) {
      EXPECT_EQ(xHttpServerAcceptFd(static_cast<xHttpServer>(arg), fd), xErrno_Ok);
    },
    server);
  ASSERT_NE(listener, nullptr);
  ConnectState    connected;
  xTcpConnectConf cconf{};
  cconf.tls_ctx = client_ctx;
  ASSERT_EQ(xTcpConnect("127.0.0.1", listener_port(listener), &cconf, on_connect, &connected),
            xErrno_Ok);
  TraceTracer::restore(previous);
  xTlsCtxDestroy(client_ctx);

  auto deadline  = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  bool completed = false;
  while (std::chrono::steady_clock::now() < deadline) {
    auto records = tracing.snapshot();
    auto ends    = records_of(records, xTraceKind_TlsHandshakeEnd);
    completed    = connected.done && ends.size() >= 2u;
    for (const auto &end : ends)
      completed = completed && end.value == 0u;
    if (completed) break;
    xEventLoopRun(loop, X_RUN_NOWAIT);
  }
  ASSERT_TRUE(completed);
  ASSERT_TRUE(connected.done);
  ASSERT_EQ(connected.error, xErrno_Ok);
  ASSERT_NE(connected.conn, nullptr);

  xTcpConnClose(connected.conn);
  xTcpListenerDestroy(listener);
  xHttpServerDestroy(server);

  auto records = tracing.snapshot();
  expect_paired_handshakes(records);
  auto ends = records_of(records, xTraceKind_TlsHandshakeEnd);
  ASSERT_EQ(ends.size(), 2u);
  for (const auto &end : ends) {
    EXPECT_EQ(end.value, 0u);
    EXPECT_EQ(end.trace_id, 0x401u);
    EXPECT_EQ(end.span_id, 0x402u);
    EXPECT_EQ(end.task_id, 0x403u);
  }
#endif
}

TEST_F(NetworkTraceTest, TlsClientCancelEndsHandshake) {
#if !defined(X_HAS_OPENSSL) && !defined(X_HAS_MBEDTLS)
  GTEST_SKIP() << "no TLS backend";
#else
  TraceTracer tracing;
  ASSERT_TRUE(tracing.valid());

  int raw_listener = socket(AF_INET, SOCK_STREAM, 0);
  ASSERT_GE(raw_listener, 0);
  sockaddr_in addr{};
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = 0;
  ASSERT_EQ(bind(raw_listener, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)), 0);
  ASSERT_EQ(listen(raw_listener, 8), 0);
  socklen_t len = sizeof(addr);
  ASSERT_EQ(getsockname(raw_listener, reinterpret_cast<sockaddr *>(&addr), &len), 0);
  uint16_t port = ntohs(addr.sin_port);

  xTlsConf client_conf{};
  client_conf.skip_verify = 1;
  xTlsCtx client_ctx      = xTlsCtxCreate(&client_conf);
  ASSERT_NE(client_ctx, nullptr);

  xTraceContext   previous = tracing.bind_tracer(0, 0, 0);
  xTcpConnectConf cconf{};
  cconf.tls_ctx = client_ctx;
  ConnectState  connected;
  xTcpConnectOp op = nullptr;
  ASSERT_EQ(xTcpConnectStart("127.0.0.1", port, &cconf, on_connect, nullptr, &connected, &op),
            xErrno_Ok);
  TraceTracer::restore(previous);

  std::thread raw([raw_listener]() {
    int server = accept(raw_listener, nullptr, nullptr);
    if (server >= 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
      close(server);
    }
  });
  auto        deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  while (std::chrono::steady_clock::now() < deadline) {
    auto records = tracing.snapshot();
    if (records_of(records, xTraceKind_TlsHandshakeBegin).size() >= 1u) break;
    xEventLoopRun(loop, X_RUN_NOWAIT);
  }
  raw.join();
  close(raw_listener);
  xTcpConnectCancel(op);
  xTlsCtxDestroy(client_ctx);
  EXPECT_FALSE(connected.done);

  auto records = tracing.snapshot();
  expect_paired_handshakes(records);
  auto ends = records_of(records, xTraceKind_TlsHandshakeEnd);
  ASSERT_EQ(ends.size(), 1u);
  EXPECT_EQ(ends[0].value, (uint64_t)xErrno_Cancelled);
#endif
}

} // namespace

#endif // X_TRACING
