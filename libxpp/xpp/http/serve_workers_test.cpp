/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <future>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <vector>

#include <gtest/gtest.h>
#include <xpp/http/client.h>
#include <xpp/http/server.h>
#include <xpp/runtime.h>
#include <xpp/sync/notify.h>
#include <xpp/ws.h>

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
#include <x/quic/test_cert.h>
#endif

#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
#include <x/base/trace.h>
#endif

namespace xpp {
namespace http {
namespace {

template <class T> typename Promise<T>::ValueType wait_for(Promise<T> p) {
  auto value = timeout(5000, std::move(p)).await();
  if (!value) throw std::runtime_error("HTTP worker timeout");
  return std::move(value).unwrap();
}

struct Gate {
  void block(Executor worker) {
    auto entered = xpp::async<void>();
    worker.spawn(
      [](PromiseResolver<void> started, std::future<void> paused) {
        started.resolve();
        EXPECT_EQ(paused.wait_for(std::chrono::seconds(10)), std::future_status::ready);
      },
      std::move(entered.second), resume.get_future());
    wait_for(std::move(entered.first));
  }
  std::promise<void> resume;
};

class ServeWorkersTest : public ::testing::Test {
protected:
  EventLoop               loop;
  WaitScope               scope{loop};
  net::TcpListener        listener = net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  net::SocketAddr         address  = listener.local_addr().unwrap();
  sync::CancellationToken stop;
  Runtime                 runtime = Runtime::builder().workers(2).build().expect("runtime setup");
  Vec<Executor>           workers = runtime.executors();

  Promise<Result<void>> start(std::function<Router()> factory) {
    ServeOptions options;
    options.queue_capacity = 1;
    options.shutdown       = stop.cancelled();
    return xpp::spawn_local(
             [](Promise<Result<void>> service) { return service; },
             serve(std::move(listener), workers, std::move(factory), std::move(options)))
      .join();
  }

  net::TcpStream request() {
    auto       client = wait_for(net::TcpStream::connect(address)).unwrap();
    const char data[] = "GET / HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n";
    EXPECT_TRUE(wait_for(io::write_all(client, data, sizeof(data) - 1)));
    return client;
  }

  char reply(net::TcpStream &client) {
    auto data = wait_for(io::read_all(client)).unwrap();
    if (!data.size()) throw std::runtime_error("empty response");
    return static_cast<char>(data.data()[data.size() - 1]);
  }

  void check_rebind() {
    EXPECT_TRUE(wait_for(net::TcpListener::bind(address)));
  }
};

TEST_F(ServeWorkersTest, PausesBeforeAcceptAndResumesOnAnyAvailableWorker) {
  auto instances = Arc<std::atomic<int>>::make(0);
  auto done      = start([this, instances] {
    ++*instances;
    bool first = workers[0].is_current();
    auto owner = Executor::current();
    return Router().route("/", [first, owner](Request) {
      EXPECT_TRUE(owner.is_current());
      return Response::ok(first ? "A" : "B");
    });
  });
  auto a         = request();
  EXPECT_EQ(reply(a), 'A');
  auto b = request();
  EXPECT_EQ(reply(b), 'B');
  EXPECT_EQ(instances->load(), 2);

  Gate left, right;
  left.block(workers[0]);
  right.block(workers[1]);
  auto first  = request();
  auto second = request();
  auto third  = request();
  // Both queues have one slot. No further connect can trigger a fresh
  // edge. Releasing B must make progress even while A remains blocked.
  right.resume.set_value();
  EXPECT_EQ(reply(second), 'B');
  EXPECT_EQ(reply(third), 'B');
  left.resume.set_value();
  EXPECT_EQ(reply(first), 'A');
  stop.cancel();
  EXPECT_TRUE(wait_for(std::move(done)));
  check_rebind();
}

TEST_F(ServeWorkersTest, ShutdownReleasesThePortThenWaitsForBothResponses) {
  std::atomic<int>        count{0};
  auto                    started = xpp::async<void>();
  sync::CancellationToken release;
  auto                    done = start([&] {
    return Router().route("/", [&](Request) {
      auto response =
        release.cancelled().then([] { return Result<Response>(ok, Response::ok("Y")); });
      if (++count == 2) started.second.resolve();
      return response;
    });
  });
  auto                    a    = request();
  auto                    b    = request();
  wait_for(std::move(started.first));
  stop.cancel();
  xpp::spawn_local([] {}).join().await();
  check_rebind();
  release.cancel();
  EXPECT_EQ(reply(a), 'Y');
  EXPECT_EQ(reply(b), 'Y');
  EXPECT_TRUE(wait_for(std::move(done)));
  EXPECT_EQ(wait_for(runtime.spawn([] { return 42; }).join()), 42);
}

TEST_F(ServeWorkersTest, FactoryDefaultsToAllRuntimeWorkersAndReportsReadyOnce) {
  listener               = net::TcpListener();
  auto             ready = xpp::async<net::SocketAddr>();
  std::atomic<int> factories{0};
  int              notifications = 0;
  auto             done          = workers[0].spawn([&] {
    return net::TcpListener::bind("127.0.0.1:0").then([&](io::Result<net::TcpListener> bound) {
      auto         local = std::move(bound).unwrap();
      auto         addr  = local.local_addr().unwrap();
      ServeOptions options;
      options.queue_capacity = 1;
      options.shutdown       = stop.cancelled();
      options.on_ready       = [&, addr] {
        EXPECT_TRUE(workers[0].is_current());
        EXPECT_EQ(factories.load(), 2);
        ++notifications;
        ready.second.resolve(addr);
      };
      return serve(
        std::move(local),
        [&] {
          ++factories;
          bool first = workers[0].is_current();
          return Router().route("/", [first](Request) { return Response::ok(first ? "A" : "B"); });
        },
        std::move(options));
    });
  });
  address                        = wait_for(std::move(ready.first));
  for (int i = 0; i < 4; ++i) {
    auto client = request();
    EXPECT_EQ(reply(client), i % 2 ? 'B' : 'A');
  }
  stop.cancel();
  EXPECT_TRUE(wait_for(done.join()));
  EXPECT_EQ(notifications, 1);
  check_rebind();
}

TEST_F(ServeWorkersTest, StandaloneFactoryRunsOnceOnTheListenerLoop) {
  auto         owner     = Executor::current();
  int          factories = 0;
  ServeOptions options;
  options.shutdown = stop.cancelled();
  auto done        = xpp::spawn_local([&] {
    return serve(
      std::move(listener),
      [&] {
        ++factories;
        EXPECT_TRUE(owner.is_current());
        return Router().route("/", [owner](Request) {
          EXPECT_TRUE(owner.is_current());
          return Response::ok("L");
        });
      },
      std::move(options));
  });
  for (int i = 0; i < 2; ++i) {
    auto client = request();
    EXPECT_EQ(reply(client), 'L');
  }
  stop.cancel();
  EXPECT_TRUE(wait_for(done.join()));
  EXPECT_EQ(factories, 1);
  check_rebind();
}

TEST_F(ServeWorkersTest, DisconnectCancelsRequestChildrenAndDrainWaitsForCleanup) {
  struct WaitForAbort : xpp::_::PromiseNode<void> {
    explicit WaitForAbort(PromiseResolver<void> dropped) : dropped(std::move(dropped)) {}
    ~WaitForAbort() override {
      dropped.resolve();
    }
    Option<Void> poll(const PromiseContext &) override {
      return none;
    }
    PromiseResolver<void> dropped;
  };
  xpp::_::TaskCleanup cleanup;
  auto                started = xpp::async<void>();
  auto                dropped = xpp::async<void>();
  auto                child   = xpp::async<task::JoinHandle<void>>();
  auto                done =
    start([&] {
      return Router().route("/", [&](Request request) {
        child.second.resolve(request.scope().spawn([&] {
          cleanup.begin();
          started.second.resolve();
          return xpp::_::make_pending<void, WaitForAbort>(nullptr, std::move(dropped.second));
        }));
        return Response::ok("waiting for child");
      });
    }).into_operation();
  auto client = request();
  auto job    = wait_for(std::move(child.first));
  wait_for(std::move(started.first));
  client.close();
  wait_for(std::move(dropped.first));
  stop.cancel();
  EXPECT_FALSE(timeout(0, done.wait()).await());
  EXPECT_FALSE(job.is_finished());
  cleanup.finish();
  EXPECT_THROW(wait_for(job.join()), TaskCancelled);
  EXPECT_TRUE(wait_for(done.wait()));
  check_rebind();
}

TEST_F(ServeWorkersTest, ShutdownAlreadyReadySkipsWorkerInitialization) {
  ServeOptions options;
  options.shutdown = xpp::resolve();
  options.on_ready = [] { ADD_FAILURE() << "service reported ready after shutdown"; };
  auto done        = serve(
    std::move(listener), workers,
    [] {
      ADD_FAILURE() << "factory ran after shutdown";
      return Router();
    },
    std::move(options));
  EXPECT_TRUE(wait_for(std::move(done)));
  check_rebind();
}

TEST_F(ServeWorkersTest, AbortingStartupReleasesThePortAndSkipsQueuedFactories) {
  Gate paused;
  paused.block(workers[1]);
  auto started = xpp::async<void>();
  auto handle  = Executor::current().spawn([&] {
    return serve(std::move(listener), workers, [&] {
      EXPECT_TRUE(workers[0].is_current());
      started.second.resolve();
      return Router();
    });
  });
  wait_for(std::move(started.first));
  handle.abort();
  xpp::spawn_local([] {}).join().await();
  check_rebind();
  paused.resume.set_value();
  EXPECT_THROW(wait_for(handle.join()), TaskCancelled);
}

#if defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS)
TEST_F(ServeWorkersTest, HttpsNegotiatesOnEachWorkerAndKeepsConnectionsOnTheirLoop) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());
  auto         ready = Arc<sync::Notify>::make();
  ServeOptions options;
  options.tls      = net::TlsConfig::server(cert.cert, cert.key).with_skip_verify(true);
  options.on_ready = [ready] { ready->notify_one(); };
  options.shutdown = stop.cancelled();
  auto factory     = [this] {
    bool first = workers[0].is_current();
    auto owner = Executor::current();
    return Router().route("/", [owner, first](Request request) {
      EXPECT_TRUE(owner.is_current());
      EXPECT_EQ(request.version(), first ? Version::H1 : Version::H2);
      return Response::ok(first ? "A" : "B");
    });
  };
  auto done = xpp::spawn_local([&] {
                return serve(std::move(listener), workers, factory, std::move(options));
              }).join();
  // The in-process HTTP client shares the workers' TCP TLS backend.
  // Start it after every server context has been initialized.
  wait_for(ready->notified());
  char url[64];
  std::snprintf(url, sizeof(url), "https://127.0.0.1:%u/", static_cast<unsigned>(address.port()));
  for (auto protocol : {Version::H1, Version::H2}) {
    auto builder = Client::builder();
    builder.tls(String::from_utf8(cert.cert).unwrap()).timeout(4000).no_proxy("*");
    if (protocol == Version::H1)
      builder.http1_only();
    else
      builder.http2_prior_knowledge();
    auto client = builder.build().unwrap();
    for (int i = 0; i < 3; ++i) {
      auto response = wait_for(client.get(url));
      ASSERT_TRUE(response) << response.unwrap_err().message();
      EXPECT_EQ(response.unwrap().version(), protocol);
      EXPECT_EQ(wait_for(response.unwrap().text()).unwrap(), protocol == Version::H1 ? "A" : "B");
    }
  }
  stop.cancel();
  EXPECT_TRUE(wait_for(std::move(done)));
  check_rebind();
}
#endif

#if X_TRACING && (defined(X_HAS_OPENSSL) || defined(X_HAS_MBEDTLS))
TEST_F(ServeWorkersTest, HttpsWorkerTlsRecordsUseConnectionSubjects) {
  quic_test::Certificate cert;
  ASSERT_TRUE(cert.create());

  std::mutex                trace_mutex;
  std::vector<xTraceRecord> records;
  std::vector<uint64_t>     begins;
  std::vector<uint64_t>     ends;
  struct Layer {
    void on_runtime(const xTraceRecord &record) {
      if (record.kind == xTraceKind_TlsHandshakeBegin ||
          record.kind == xTraceKind_TlsHandshakeEnd) {
        std::lock_guard<std::mutex> lock(trace_mutex);
        records.push_back(record);
      }
    }
    std::mutex                &trace_mutex;
    std::vector<xTraceRecord> &records;
  };
  auto built =
    tracing::registry().emplace<Layer>(Layer{trace_mutex, records}).runtime_buffer(1, 2048).build();
  ASSERT_TRUE(built.is_ok());
  tracing::Subscriber subscriber = std::move(built).unwrap();
  auto                traced_runtime =
    Runtime::builder().workers(1).subscriber(subscriber).build().expect("runtime setup");
  Vec<Executor>       traced_workers = traced_runtime.executors();

  auto         ready = Arc<sync::Notify>::make();
  ServeOptions options;
  options.tls      = net::TlsConfig::server(cert.cert, cert.key).with_skip_verify(true);
  options.on_ready = [ready] { ready->notify_one(); };
  options.shutdown = stop.cancelled();
  auto factory = [] { return Router().route("/", [](Request) { return Response::ok("secure"); }); };
  auto done    = xpp::spawn_local([&] {
                return serve(std::move(listener), traced_workers, factory, std::move(options));
              }).join();
  wait_for(ready->notified());

  char url[64];
  std::snprintf(url, sizeof(url), "https://127.0.0.1:%u/", static_cast<unsigned>(address.port()));
  for (int i = 0; i < 2; ++i) {
    auto builder = Client::builder();
    builder.tls(String::from_utf8(cert.cert).unwrap()).timeout(4000).no_proxy("*");
    builder.http1_only();
    auto client = builder.build().unwrap();
    auto request =
      Request::builder().method(Method::Get).url(url).header("Connection", "close").body().unwrap();
    auto response = wait_for(client.send(std::move(request)));
    ASSERT_TRUE(response) << response.unwrap_err().message();
    auto body = wait_for(response.unwrap().text());
    ASSERT_TRUE(body.is_ok()) << body.unwrap_err().message();
    EXPECT_EQ(body.unwrap(), String::from_utf8("secure").unwrap());
  }

  auto flushed = wait_for(subscriber.flush());
  ASSERT_TRUE(flushed.is_ok());
  {
    std::lock_guard<std::mutex> lock(trace_mutex);
    for (const auto &record : records) {
      if (record.kind == xTraceKind_TlsHandshakeBegin) {
        EXPECT_EQ(record.trace_id, 0u);
        EXPECT_EQ(record.task_id, 0u);
        EXPECT_NE(record.subject, 0u);
        begins.push_back(record.subject);
      } else if (record.kind == xTraceKind_TlsHandshakeEnd) {
        EXPECT_EQ(record.trace_id, 0u);
        EXPECT_EQ(record.task_id, 0u);
        EXPECT_NE(record.subject, 0u);
        EXPECT_EQ(record.value, 0u);
        ends.push_back(record.subject);
      }
    }
  }
  ASSERT_EQ(begins.size(), 2u);
  ASSERT_EQ(ends.size(), 2u);
  std::sort(begins.begin(), begins.end());
  std::sort(ends.begin(), ends.end());
  EXPECT_NE(begins[0], begins[1]);
  EXPECT_EQ(begins, ends);

  stop.cancel();
  EXPECT_TRUE(wait_for(std::move(done)));
  traced_runtime.shutdown();
  auto closed = wait_for(subscriber.close());
  ASSERT_TRUE(closed.is_ok());
  check_rebind();
}
#endif

TEST_F(ServeWorkersTest, FactoryFailureJoinsTheOtherWorkerBeforeRethrowing) {
  auto live = Arc<int>::make(1);
  auto done = start([this, live] {
    if (workers[1].is_current()) throw std::runtime_error("router setup failed");
    return Router().route("/", [live](Request) { return Response::ok("ok"); });
  });
  try {
    wait_for(std::move(done));
    FAIL() << "factory error was lost";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "router setup failed");
  }
  EXPECT_EQ(live.strong_count(), 1u);
  check_rebind();
}

TEST_F(ServeWorkersTest, ReadyCallbackFailureStopsEveryInitializedWorker) {
  auto         live = Arc<int>::make(1);
  ServeOptions options;
  options.on_ready = [&] {
    EXPECT_GT(live.strong_count(), 2u);
    throw std::runtime_error("ready callback failed");
  };
  auto done = serve(
    std::move(listener), workers,
    [live] { return Router().route("/", [live](Request) { return Response::ok("ok"); }); },
    std::move(options));
  try {
    wait_for(std::move(done));
    FAIL() << "ready callback error was lost";
  } catch (const std::runtime_error &error) {
    EXPECT_STREQ(error.what(), "ready callback failed");
  }
  EXPECT_EQ(live.strong_count(), 1u);
  check_rebind();
}

TEST_F(ServeWorkersTest, InvalidTlsConfigurationFailsBeforeDispatch) {
  ServeOptions options;
  options.tls      = net::TlsConfig::server(nullptr, nullptr);
  options.on_ready = [] { ADD_FAILURE() << "invalid TLS service reported ready"; };
  auto outcome =
    wait_for(serve(std::move(listener), workers, [] { return Router(); }, std::move(options)));
  ASSERT_TRUE(outcome.is_err());
  EXPECT_EQ(outcome.unwrap_err().kind(), Error::Kind::Tls);
  check_rebind();
}

TEST_F(ServeWorkersTest, RuntimeStopWakesTheOutsideListenerAndClosesIdleClients) {
  auto done = start([] { return Router().route("/", [](Request) { return Response::ok("Y"); }); });
  auto client = request();
  EXPECT_EQ(reply(client), 'Y');
  auto idle = wait_for(net::TcpStream::connect(address)).unwrap();
  runtime.shutdown();
  EXPECT_THROW(wait_for(std::move(done)), TaskCancelled);
  check_rebind();
  char byte;
  auto read = wait_for(idle.read(&byte, 1));
  EXPECT_TRUE(!read || read.unwrap() == 0);
}

TEST_F(ServeWorkersTest, AbortWaitsForPendingRequestCleanupOnAnotherThread) {
  xpp::_::TaskCleanup cleanup;
  auto                started = xpp::async<void>();
  auto                parked  = xpp::async<Result<Response>>();
  auto                handle  = Executor::current().spawn([&] {
    return serve(std::move(listener), workers, [&] {
      return Router().route("/", [&](Request) {
        cleanup.begin();
        started.second.resolve();
        return std::move(parked.first);
      });
    });
  });
  auto                client  = request();
  wait_for(std::move(started.first));
  handle.abort();
  auto result = handle.join().into_operation();
  char byte;
  auto read = wait_for(client.read(&byte, 1));
  EXPECT_TRUE(!read || read.unwrap() == 0);
  // A fence on each worker distinguishes the pending acknowledgement
  // from an abort that simply hasn't reached its job yet.
  for (const auto &worker : workers)
    wait_for(worker.spawn([] {}).join());
  EXPECT_FALSE(parked.second.is_pending());
  check_rebind();
  EXPECT_FALSE(timeout(0, result.wait()).await());
  cleanup.finish();
  EXPECT_THROW(wait_for(result.wait()), TaskCancelled);
}

TEST_F(ServeWorkersTest, WebSocketShutdownJoinsChildrenAndWaitsForCleanup) {
  xpp::_::TaskCleanup cleanup;
  auto                child   = xpp::async<task::JoinHandle<void>>();
  auto                parked  = xpp::async<void>();
  auto                session = xpp::async<void>();
  auto                running =
    start([&] {
      return Router().route("/", [&](Request) {
        return ws::upgrade([&](ws::WebSocket) {
          return task::scope([&](task::Scope group) {
            cleanup.begin();
            child.second.resolve(group.spawn_local([&] { return std::move(parked.first); }));
            return std::move(session.first);
          });
        });
      });
    }).into_operation();
  char url[64];
  std::snprintf(url, sizeof(url), "ws://127.0.0.1:%u/", static_cast<unsigned>(address.port()));
  auto socket = wait_for(ws::connect(url)).unwrap();
  auto task   = wait_for(std::move(child.first));
  stop.cancel();
  EXPECT_FALSE(wait_for(socket.messages().next()));
  EXPECT_EQ(socket.close_code(), 1001);
  EXPECT_THROW(wait_for(task.join()), TaskCancelled);
  // Let both workers process the close and the listener observe their
  // progress before checking that cleanup still holds the drain open.
  for (const auto &worker : workers)
    wait_for(worker.spawn([] {}).join());
  check_rebind();
  EXPECT_FALSE(session.second.is_pending());
  EXPECT_FALSE(timeout(0, running.wait()).await());
  cleanup.finish();
  EXPECT_TRUE(wait_for(running.wait()));
}

TEST_F(ServeWorkersTest, RefusesZeroCapacityAndClosedExecutors) {
  ServeOptions options;
  options.queue_capacity = 0;
  EXPECT_TRUE(wait_for(serve(
                         std::move(listener), workers, [] { return Router(); }, std::move(options)))
                .is_err());
  listener = wait_for(net::TcpListener::bind(address)).unwrap();
  ServeOptions too_large;
  too_large.queue_capacity = SIZE_MAX;
  EXPECT_TRUE(
    wait_for(serve(
               std::move(listener), workers, [] { return Router(); }, std::move(too_large)))
      .is_err());
  listener = wait_for(net::TcpListener::bind(address)).unwrap();
  runtime.shutdown();
  EXPECT_THROW(wait_for(start([] { return Router(); })), ExecutorClosed);
  check_rebind();
}

} // namespace
} // namespace http
} // namespace xpp
