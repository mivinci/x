/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#ifndef X_TRACING
#define X_TRACING 0
#endif

#if X_TRACING

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include <xpp/test.h>

#include <x/base/event.h>
#include <x/base/test_helper.h>
#include <x/base/trace.h>
#include <x/http/client.h>
#include <x/http/client_pool.h>
#include <x/http/server.h>
#include <x/trace/tracer.h>

namespace {

struct RecordStore {
  std::mutex                mutex;
  std::vector<xTraceRecord> batch;
  std::condition_variable   flushed_changed;
  bool                      flushed      = false;
  int                       flush_error  = 0;
  int                       flush_serial = 0;
};

void save_batch(void *arg, const xTraceRecord *records, size_t count) {
  auto                       &store = *static_cast<RecordStore *>(arg);
  std::lock_guard<std::mutex> lock(store.mutex);
  store.batch.insert(store.batch.end(), records, records + count);
}

void save_flush(void *arg, int error) {
  auto                       &store = *static_cast<RecordStore *>(arg);
  std::lock_guard<std::mutex> lock(store.mutex);
  store.flush_error = error;
  store.flush_serial++;
  store.flushed = true;
  store.flushed_changed.notify_all();
}

class HttpTraceTracer {
public:
  HttpTraceTracer() {
    EXPECT_EQ(xTracerOpen(1, 256, 1.0, save_batch, &store_, nullptr, &tracer_), 0);
  }

  ~HttpTraceTracer() {
    if (tracer_) xTracerDestroy(tracer_);
  }

  bool valid() const {
    return tracer_ != nullptr;
  }

  xTraceContext bind(uint64_t trace_id, uint64_t span_id, uint64_t task_id) {
    xTraceContext context = xTracerContext(tracer_);
    context.trace_id      = trace_id;
    context.span_id       = span_id;
    context.task_id       = task_id;
    return xTraceSwap(context);
  }

  void restore(xTraceContext context) {
    xTraceSwap(context);
  }

  std::vector<xTraceRecord> snapshot() {
    std::vector<xTraceRecord> result;
    xTraceDoneFunc            done = save_flush;
    void                     *arg  = &store_;
    int                       target;
    {
      std::lock_guard<std::mutex> lock(store_.mutex);
      store_.flushed = false;
      target         = store_.flush_serial + 1;
    }
    xTracerFlush(tracer_, done, arg);
    std::unique_lock<std::mutex> lock(store_.mutex);
    if (!store_.flushed_changed.wait_for(lock, std::chrono::seconds(5), [this, target] {
          return store_.flush_serial >= target && store_.flushed;
        })) {
      ADD_FAILURE() << "timed out waiting for tracer flush";
      return result;
    }
    EXPECT_EQ(store_.flush_error, 0);
    result = store_.batch;
    return result;
  }

  uint64_t dropped() const {
    return xTracerDropped(tracer_);
  }

private:
  RecordStore store_;
  xTracer     tracer_ = nullptr;
};

std::vector<xTraceRecord> http_records(const std::vector<xTraceRecord> &records) {
  std::vector<xTraceRecord> result;
  for (size_t i = 0; i < records.size(); ++i) {
    switch (records[i].kind) {
    case xTraceKind_HttpRequestBegin:
    case xTraceKind_HttpRequestEnd:
    case xTraceKind_HttpResponseBegin:
    case xTraceKind_HttpResponseEnd:
      result.push_back(records[i]);
      break;
    default:
      break;
    }
  }
  return result;
}

void expect_pairs(const std::vector<xTraceRecord> &records, xTraceKind begin_kind,
                  xTraceKind end_kind, uint64_t value, uint64_t trace_id, uint64_t span_id,
                  uint64_t task_id) {
  std::map<uint64_t, std::vector<xTraceRecord>> by_subject;
  for (size_t i = 0; i < records.size(); ++i) {
    if (records[i].kind == begin_kind || records[i].kind == end_kind)
      by_subject[records[i].subject].push_back(records[i]);
  }
  for (std::map<uint64_t, std::vector<xTraceRecord>>::const_iterator it = by_subject.begin();
       it != by_subject.end(); ++it) {
    ASSERT_NE(it->first, 0u);
    ASSERT_EQ(it->second.size(), 2u) << "subject " << it->first;
    EXPECT_EQ(it->second[0].kind, begin_kind);
    EXPECT_EQ(it->second[0].value, 0u);
    EXPECT_EQ(it->second[1].kind, end_kind);
    EXPECT_EQ(it->second[1].value, value);
    EXPECT_GE(it->second[1].timestamp_ns, it->second[0].timestamp_ns);
    for (size_t i = 0; i < 2; ++i) {
      EXPECT_EQ(it->second[i].trace_id, trace_id);
      EXPECT_EQ(it->second[i].span_id, span_id);
      EXPECT_EQ(it->second[i].task_id, task_id);
    }
  }
}

size_t count_kind(const std::vector<xTraceRecord> &records, xTraceKind kind) {
  size_t count = 0;
  for (size_t i = 0; i < records.size(); ++i)
    if (records[i].kind == kind) ++count;
  return count;
}

std::set<uint64_t> subjects(const std::vector<xTraceRecord> &records, xTraceKind kind) {
  std::set<uint64_t> result;
  for (size_t i = 0; i < records.size(); ++i)
    if (records[i].kind == kind) result.insert(records[i].subject);
  return result;
}

uint16_t free_port() {
  int fd = socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0) return 0;
  struct sockaddr_in addr;
  std::memset(&addr, 0, sizeof(addr));
  addr.sin_family      = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  addr.sin_port        = 0;
  if (bind(fd, reinterpret_cast<struct sockaddr *>(&addr), sizeof(addr)) < 0) {
    close(fd);
    return 0;
  }
  socklen_t len = sizeof(addr);
  if (getsockname(fd, reinterpret_cast<struct sockaddr *>(&addr), &len) < 0) {
    close(fd);
    return 0;
  }
  uint16_t port = ntohs(addr.sin_port);
  close(fd);
  return port;
}

struct ClientResponse {
  std::atomic<bool> done{false};
  std::atomic<int>  done_count{0};
  std::atomic<int>  response_count{0};
  long              status_code = 0;
  int               curl_code   = -1;
  xHttpVersion      version     = xHttpVersion_Default;
  std::string       body;
  std::atomic<int>  headers_seen{0};
};

int client_response(xHttpCtx *ctx, void *arg) {
  auto *target        = static_cast<ClientResponse *>(arg);
  target->status_code = ctx->status_code;
  target->curl_code   = ctx->curl_code;
  target->version     = ctx->http_version;
  target->response_count.fetch_add(1, std::memory_order_release);
  return 0;
}

int client_body(const char *data, size_t len, void *arg) {
  static_cast<ClientResponse *>(arg)->body.append(data, len);
  return 0;
}

void client_done(xHttpCtx *ctx, void *arg) {
  auto *target        = static_cast<ClientResponse *>(arg);
  target->status_code = ctx->status_code;
  target->curl_code   = ctx->curl_code;
  target->done_count.fetch_add(1, std::memory_order_release);
  target->done.store(true, std::memory_order_release);
}

int ok_handler(xHttpCtx *ctx, void *arg) {
  const char *body = arg ? static_cast<const char *>(arg) : "ok";
  xHttpCtxSetStatus(ctx, 200);
  xHttpCtxSetHeader(ctx, "Content-Type", "text/plain");
  xHttpCtxSend(ctx, body, std::strlen(body));
  return 0;
}

class TracingHttpTest : public xpp::test::Fixture {
protected:
  xEventLoop      loop = nullptr;
  HttpTraceTracer tracing;
  xTraceContext   previous{};
  bool            bound = false;
  std::string     url;
  xHttpServer     server = nullptr;
  xHttpClient     client = nullptr;
  uint16_t        port   = 0;

  void set_up() override {
    ASSERT_TRUE(tracing.valid());
    loop = xEventLoopCreate();
    ASSERT_NE(loop, nullptr);
    xEventLoopEnter(loop);
    previous = tracing.bind(101, 202, 303);
    bound    = true;
  }

  void tear_down() override {
    if (client) xHttpClientDestroy(client);
    if (server) xHttpServerDestroy(server);
    if (bound) tracing.restore(previous);
    if (loop) {
      xEventLoopLeave();
      xEventLoopDestroy(loop);
    }
    EXPECT_EQ(tracing.dropped(), 0u);
  }

  xHttpServer create_server(xHttpResolveFunc resolver, void *router) {
    xHttpServerConf conf = {};
    conf.resolve         = resolver;
    conf.router          = router;
    conf.idle_timeout_ms = 60000;
    return xHttpServerCreate(&conf);
  }

  void listen_server(xHttpServer target) {
    port = free_port();
    ASSERT_NE(port, 0);
    ASSERT_EQ(xHttpServerListen(target, "127.0.0.1", port), xErrno_Ok);
    xEventLoopRun(loop, X_RUN_ONCE);
    url = "http://127.0.0.1:" + std::to_string(port);
  }

  std::string make_url(const char *path) const {
    return url + path;
  }

  void submit_get(const char *path, ClientResponse *response, xHttpVersion version,
                  xHttpDoneFunc done = client_done) {
    std::string      target = make_url(path);
    xHttpRequestConf conf   = {};
    conf.url                = target.c_str();
    conf.method             = xHttpMethod_GET;
    conf.http_version       = version;
    conf.on_response        = client_response;
    conf.on_data            = client_body;
    conf.on_done            = done;
    ASSERT_EQ(xHttpClientGet(client, &conf, response), xErrno_Ok);
  }

  void flush_and_wait() {
    xEventLoopRun(loop, X_RUN_ONCE);
  }
};

TEST_F(TracingHttpTest, H1LoopbackRecordsOneRequestAndResponsePair) {
  xHttpRouteInfo route = {};
  route.on_request     = ok_handler;
  server               = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo               *{
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);

  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse response;
  submit_get("/one", &response, xHttpVersion_H1);
  run_until(loop, response.done, 5000);
  ASSERT_TRUE(response.done.load());
  EXPECT_EQ(response.curl_code, 0);
  EXPECT_EQ(response.status_code, 200);
  EXPECT_EQ(response.version, xHttpVersion_H1);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 1u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 200, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 200, 101, 202,
               303);
  EXPECT_NE(*subjects(records, xTraceKind_HttpRequestBegin).begin(),
            *subjects(records, xTraceKind_HttpResponseBegin).begin());
}

TEST_F(TracingHttpTest, H1ReusesConnectionWithDistinctRequestSubjects) {
  xHttpRouteInfo route = {};
  route.on_request     = ok_handler;
  server               = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo               *{
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse first;
  submit_get("/first", &first, xHttpVersion_H1);
  run_until(loop, first.done, 5000);
  ASSERT_TRUE(first.done.load());

  xHttpRouteHint hint = {};
  ASSERT_EQ(xHttpClientInspect(client, make_url("/second").c_str(), xHttpVersion_H1, &hint),
            xErrno_Ok);
  uint64_t generation = hint.generation;
  ASSERT_NE(generation, 0u);

  ClientResponse second;
  submit_get("/second", &second, xHttpVersion_H1);
  run_until(loop, second.done, 5000);
  ASSERT_TRUE(second.done.load());

  ASSERT_EQ(xHttpClientInspect(client, make_url("/third").c_str(), xHttpVersion_H1, &hint),
            xErrno_Ok);
  EXPECT_EQ(hint.generation, generation);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 2u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 200, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 200, 101, 202,
               303);
  EXPECT_EQ(subjects(records, xTraceKind_HttpRequestBegin).size(), 2u);
  EXPECT_EQ(subjects(records, xTraceKind_HttpResponseBegin).size(), 2u);
}

TEST_F(TracingHttpTest, H2cMultiplexesDistinctSubjectsAcrossSharedSession) {
  struct H2State {
    std::mutex              mutex;
    std::vector<xHttpCtx *> pending;
    std::atomic<int>        requests{0};
    std::atomic<int>        responses{0};
  } state;
  xHttpRouteInfo route = {};
  route.on_request     = [](xHttpCtx *ctx, void *arg) {
    auto *s = static_cast<H2State *>(arg);
    {
      std::lock_guard<std::mutex> lock(s->mutex);
      s->pending.push_back(ctx);
    }
    s->requests.fetch_add(1, std::memory_order_release);
    return 0;
  };
  route.arg = &state;
  server    = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo    *{
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  xHttpClientConf client_conf = {};
  client_conf.http_version    = xHttpVersion_H2C;
  client                      = xHttpClientCreate(&client_conf);
  ASSERT_NE(client, nullptr);

  ClientResponse first;
  ClientResponse second;
  submit_get("/one", &first, xHttpVersion_H2C);
  submit_get("/two", &second, xHttpVersion_H2C);
  run_until_count(loop, state.requests, 2, 5000);
  ASSERT_EQ(state.requests.load(), 2);

  std::vector<xHttpCtx *> pending;
  {
    std::lock_guard<std::mutex> lock(state.mutex);
    pending = state.pending;
  }
  ASSERT_EQ(pending.size(), 2u);
  for (size_t i = 0; i < pending.size(); ++i) {
    EXPECT_EQ(pending[i]->http_version, xHttpVersion_H2);
    xHttpCtxSetStatus(pending[i], 200);
    EXPECT_EQ(xHttpCtxSend(pending[i], "ok", 2), xErrno_Ok);
    state.responses.fetch_add(1, std::memory_order_release);
  }
  struct Both {
    std::atomic<bool> *first;
    std::atomic<bool> *second;
  } both = {&first.done, &second.done};
  xEventLoopRun(loop, X_RUN_ONCE);
  for (int i = 0; i < 50 && !(both.first->load() && both.second->load()); ++i)
    xEventLoopRun(loop, X_RUN_ONCE);
  ASSERT_TRUE(first.done.load());
  ASSERT_TRUE(second.done.load());
  EXPECT_EQ(first.status_code, 200);
  EXPECT_EQ(second.status_code, 200);
  EXPECT_EQ(first.version, xHttpVersion_H2);
  EXPECT_EQ(second.version, xHttpVersion_H2);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 2u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 200, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 200, 101, 202,
               303);
  EXPECT_EQ(subjects(records, xTraceKind_HttpRequestBegin).size(), 2u);
  EXPECT_EQ(subjects(records, xTraceKind_HttpResponseBegin).size(), 2u);
}

TEST_F(TracingHttpTest, CancelFinishesClientAndServerWithZero) {
  struct Pending {
    std::atomic<bool> arrived{false};
    std::atomic<int>  closed{0};
  } pending;
  xHttpRouteInfo route = {};
  route.on_request     = [](xHttpCtx *, void *arg) {
    static_cast<Pending *>(arg)->arrived.store(true, std::memory_order_release);
    return 0;
  };
  route.on_close = [](xHttpCtx *, void *arg) {
    static_cast<Pending *>(arg)->closed.fetch_add(1, std::memory_order_release);
  };
  route.arg = &pending;
  server    = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo    *{
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse response;
  submit_get("/cancel", &response, xHttpVersion_H1);
  run_until(loop, pending.arrived, 5000);
  ASSERT_TRUE(pending.arrived.load());
  ASSERT_EQ(xHttpClientCancel(client, &response), xErrno_Ok);
  EXPECT_TRUE(response.done.load());
  EXPECT_EQ(response.curl_code, xHttpClientError_Aborted);
  for (int i = 0; i < 100 && pending.closed.load() == 0; ++i)
    xEventLoopRun(loop, X_RUN_ONCE);
  EXPECT_EQ(pending.closed.load(), 1);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 1u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 0, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 0, 101, 202, 303);
}

TEST_F(TracingHttpTest, ConnectFailureFinishesRequestWithZero) {
  port = free_port();
  ASSERT_NE(port, 0);
  url    = "http://127.0.0.1:" + std::to_string(port);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse response;
  submit_get("/unreachable", &response, xHttpVersion_H1);
  run_until(loop, response.done, 5000);
  ASSERT_TRUE(response.done.load());
  EXPECT_NE(response.curl_code, 0);
  EXPECT_EQ(response.status_code, 0);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 0u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 0u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 0, 101, 202, 303);
}

TEST_F(TracingHttpTest, StreamingAbortEndsBothSidesWithZero) {
  xHttpRouteInfo route = {};
  route.on_request     = [](xHttpCtx *ctx, void *) {
    xHttpCtxSetStatus(ctx, 200);
    EXPECT_EQ(xHttpCtxWrite(ctx, "chunk", 5), xErrno_Ok);
    EXPECT_EQ(xHttpCtxAbortStream(ctx), xErrno_Ok);
    return 0;
  };
  server = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo * {
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse response;
  submit_get("/abort", &response, xHttpVersion_H1);
  run_until(loop, response.done, 5000);
  ASSERT_TRUE(response.done.load());
  EXPECT_EQ(response.curl_code, 0);
  EXPECT_EQ(response.status_code, 200);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 1u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 200, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 0, 101, 202, 303);
}

TEST_F(TracingHttpTest, DeferredResponseReentrantDestroyEndsExactlyOnce) {
  struct Deferred {
    xHttpServer      *owner   = nullptr;
    xHttpCtx         *pending = nullptr;
    std::atomic<bool> started{false};
    std::atomic<int>  closed{0};
  } state;
  state.owner          = &server;
  xHttpRouteInfo route = {};
  route.on_request     = [](xHttpCtx *ctx, void *arg) {
    auto *s    = static_cast<Deferred *>(arg);
    s->pending = ctx;
    s->started.store(true, std::memory_order_release);
    return 0;
  };
  route.on_close = [](xHttpCtx *, void *arg) {
    auto *s    = static_cast<Deferred *>(arg);
    s->pending = nullptr;
    if (s->closed.fetch_add(1, std::memory_order_release) == 0) {
      xHttpServerDestroy(*s->owner);
      *s->owner = nullptr;
    }
  };
  route.arg = &state;
  server    = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo    *{
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse response;
  submit_get("/deferred", &response, xHttpVersion_H1);
  run_until(loop, state.started, 5000);
  ASSERT_TRUE(state.started.load());
  ASSERT_NE(state.pending, nullptr);

  std::vector<xTraceRecord> before = http_records(tracing.snapshot());
  EXPECT_EQ(count_kind(before, xTraceKind_HttpResponseBegin), 1u);
  EXPECT_EQ(count_kind(before, xTraceKind_HttpResponseEnd), 0u);

  xHttpCtx *pending = state.pending;
  EXPECT_EQ(xHttpCtxSend(pending, "late", 4), xErrno_Ok);
  EXPECT_EQ(server, nullptr);
  run_until(loop, response.done, 5000);
  ASSERT_TRUE(response.done.load());
  EXPECT_EQ(response.curl_code, 0);
  EXPECT_EQ(response.status_code, 200);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 1u);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 200, 101, 202,
               303);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 200, 101, 202, 303);
}

TEST_F(TracingHttpTest, ServerDestroyFromCloseFinishesOpenResponsesWithZero) {
  struct State {
    xHttpServer     *owner = nullptr;
    std::atomic<int> arrived{0};
    std::atomic<int> closed{0};
  } state;
  state.owner          = &server;
  xHttpRouteInfo route = {};
  route.on_request     = [](xHttpCtx *, void *arg) {
    static_cast<State *>(arg)->arrived.fetch_add(1, std::memory_order_release);
    return 0;
  };
  route.on_close = [](xHttpCtx *, void *arg) {
    auto *s = static_cast<State *>(arg);
    if (s->closed.fetch_add(1, std::memory_order_release) == 0) {
      xHttpServerDestroy(*s->owner);
      *s->owner = nullptr;
    }
  };
  route.arg = &state;
  server    = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo    *{
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  xHttpClientConf client_conf = {};
  client_conf.http_version    = xHttpVersion_H2C;
  client                      = xHttpClientCreate(&client_conf);
  ASSERT_NE(client, nullptr);

  ClientResponse first;
  ClientResponse second;
  submit_get("/hold-one", &first, xHttpVersion_H2C);
  submit_get("/hold-two", &second, xHttpVersion_H2C);
  run_until_count(loop, state.arrived, 2, 5000);
  ASSERT_EQ(state.arrived.load(), 2);
  xHttpServerDestroy(server);
  server = nullptr;
  EXPECT_EQ(server, nullptr);
  run_until(loop, first.done, 5000);
  run_until(loop, second.done, 5000);
  EXPECT_TRUE(first.done.load());
  EXPECT_TRUE(second.done.load());
  EXPECT_NE(first.curl_code, 0);
  EXPECT_NE(second.curl_code, 0);
  EXPECT_EQ(state.closed.load(), 2);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 2u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 2u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 0, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 0, 101, 202, 303);
}

TEST_F(TracingHttpTest, NotFoundResponseEndsWithStatus) {
  server = create_server(nullptr, nullptr);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse response;
  submit_get("/missing", &response, xHttpVersion_H1);
  run_until(loop, response.done, 5000);
  ASSERT_TRUE(response.done.load());
  EXPECT_EQ(response.curl_code, 0);
  EXPECT_EQ(response.status_code, 404);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 1u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 404, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 404, 101, 202,
               303);
}

TEST_F(TracingHttpTest, ClientDestroyEndsInflightRequestWithZero) {
  struct Blocking {
    std::atomic<bool> arrived{false};
    std::atomic<int>  closed{0};
  } blocking;
  xHttpRouteInfo route = {};
  route.on_request     = [](xHttpCtx *, void *arg) {
    static_cast<Blocking *>(arg)->arrived.store(true, std::memory_order_release);
    return 0;
  };
  route.on_close = [](xHttpCtx *, void *arg) {
    static_cast<Blocking *>(arg)->closed.fetch_add(1, std::memory_order_release);
  };
  route.arg = &blocking;
  server    = create_server(
    [](void *router, xHttpCtx *) -> const xHttpRouteInfo    *{
      return static_cast<const xHttpRouteInfo *>(router);
    },
    &route);
  ASSERT_NE(server, nullptr);
  listen_server(server);
  client = xHttpClientCreate(nullptr);
  ASSERT_NE(client, nullptr);

  ClientResponse response;
  submit_get("/destroy", &response, xHttpVersion_H1);
  run_until(loop, blocking.arrived, 5000);
  ASSERT_TRUE(blocking.arrived.load());
  xHttpClientDestroy(client);
  client = nullptr;
  EXPECT_TRUE(response.done.load());
  EXPECT_EQ(response.curl_code, xHttpClientError_Aborted);
  for (int i = 0; i < 100 && blocking.closed.load() == 0; ++i)
    xEventLoopRun(loop, X_RUN_ONCE);
  ASSERT_EQ(blocking.closed.load(), 1);

  std::vector<xTraceRecord> records = http_records(tracing.snapshot());
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpRequestEnd), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseBegin), 1u);
  ASSERT_EQ(count_kind(records, xTraceKind_HttpResponseEnd), 1u);
  expect_pairs(records, xTraceKind_HttpRequestBegin, xTraceKind_HttpRequestEnd, 0, 101, 202, 303);
  expect_pairs(records, xTraceKind_HttpResponseBegin, xTraceKind_HttpResponseEnd, 0, 101, 202, 303);
}

} // namespace

#endif
