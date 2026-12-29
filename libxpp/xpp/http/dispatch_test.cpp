/*
 * Copyright 2026 The libx++ Authors. All rights reserved.
 * Use of this source code is governed by a MIT license that can be
 * found in the LICENSE file.
 */

#include <utility>

#include <gtest/gtest.h>
#include <xpp/http/client.h>
#include <xpp/http/dispatch.h>
#include <xpp/http/server.h>
#include <xpp/http/service.h>
#include <xpp/http/test/server.h>
#include <xpp/runtime.h>
#include <xpp/sync/cancellation_token.h>
#include <xpp/sync/mpsc.h>
#include <xpp/sync/notify.h>
#include <xpp/task.h>

#include <x/base/time.h>

namespace xpp {
namespace http {
namespace {

class HttpDispatch : public ::testing::Test {
protected:
  EventLoop               loop;
  WaitScope               scope{loop};
  Runtime                 runtime  = Runtime::builder().workers(3).build().expect("runtime setup");
  net::TcpListener        listener = net::TcpListener::bind("127.0.0.1:0").await().unwrap();
  uint16_t                port     = listener.local_addr().unwrap().port();
  sync::CancellationToken stop;
  Client                  client = Client::builder()
                    .proxy("")
                    .max_connections(1)
                    .max_connections_per_origin(1)
                    .http2_prior_knowledge()
                    .error_for_status(false)
                    .timeout(5000)
                    .build()
                    .unwrap();

  Promise<Result<void>> start(Router::HandlerFn handler, bool single_owner = false) {
    ServeOptions options;
    options.shutdown = stop.cancelled();
    auto factory     = [handler] {
      auto owner = Executor::current();
      return Router()
        .layer([owner](Router::HandlerFn next) {
          return [owner, next](Request request) {
            EXPECT_TRUE(owner.is_current());
            return next(std::move(request)).then([owner](Result<Response> response) {
              EXPECT_TRUE(owner.is_current());
              return response;
            });
          };
        })
        .fallback(handler);
    };
    auto workers = runtime.executors();
    if (single_owner) workers.truncate(1);
    return xpp::spawn_local(
             [](Promise<Result<void>> running) { return running; },
             serve(std::move(listener), std::move(workers), factory, std::move(options)))
      .join();
  }

  void drain(Promise<Result<void>> done) {
    stop.cancel();
    auto result = timeout(5000, std::move(done)).await();
    ASSERT_TRUE(result);
    EXPECT_TRUE(result.unwrap());
  }
};

TEST_F(HttpDispatch, MultiplexesOneConnectionWhileAHandlerWaits) {
  auto                    entered = Arc<sync::Notify>::make();
  sync::CancellationToken release;
  auto                    route = dispatch(
    [entered, release](Request request) {
      EXPECT_EQ(request.version(), Version::H2);
      EXPECT_TRUE(xpp::_::TaskContext::current_task()->migratable());
      if (request.url() == "/slow") {
        entered->notify_one();
        return release.cancelled().then([] { return Result<Response>(ok, Response::ok("slow")); });
      }
      return request.into_body().bytes().map_ok(
        [](Bytes bytes) { return Response::ok(std::move(bytes)); });
    },
    Dispatch::Parallel);
  auto done    = start(route);
  auto slow    = client.get(test::url_for(port, "/slow"));
  auto started = timeout(5000, entered->notified()).await();
  auto fast    = client.post(test::url_for(port), "fast").await();
  release.cancel();
  ASSERT_TRUE(started);
  ASSERT_TRUE(fast);
  EXPECT_EQ(fast->text().await().unwrap(), "fast");
  auto last = slow.await();
  ASSERT_TRUE(last);
  EXPECT_EQ(last->text().await().unwrap(), "slow");
  drain(std::move(done));
}

TEST_F(HttpDispatch, PublishesBeforeTheScopedProducerCanFinish) {
  auto done     = start(dispatch(
    [](Request request) {
      auto pipe = sync::mpsc::channel<Bytes>(1);
      pipe.first.try_send(Bytes::from("start")).unwrap();
      request.scope().spawn(
        [](sync::mpsc::Sender<Bytes> tx) {
          return tx.send(Bytes::from("end")).then([tx]() mutable { tx.close(); });
        },
        std::move(pipe.first));
      return Response::ok(Body::from_channel(std::move(pipe.second)));
    },
    Dispatch::Parallel));
  auto response = client.get(test::url_for(port)).await();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->text().await().unwrap(), "startend");
  drain(std::move(done));
}

TEST_F(HttpDispatch, CancellationStopsTheHandlerAndReleasesAdmission) {
  auto          entered = Arc<sync::Notify>::make();
  auto          dropped = Arc<sync::Notify>::make();
  struct Parked final : xpp::_::PromiseNode<Result<Response>> {
    Parked(Arc<sync::Notify> entered, Arc<sync::Notify> dropped)
        : entered(std::move(entered)), dropped(std::move(dropped)) {}
    ~Parked() override {
      dropped->notify_one();
    }
    Option<Result<Response>> poll(const PromiseContext &) override {
      entered->notify_one();
      return none;
    }
    Arc<sync::Notify> entered, dropped;
  };
  auto route = dispatch(
    [entered, dropped](Request request) {
      if (request.url() == "/park")
        return io::_::operation<Result<Response>, Parked>(entered, dropped);
      return resolve(Result<Response>(ok, Response::ok("next")));
    },
    Dispatch::Parallel);
  auto done = start(service_handler(xpp::service(route).concurrency_limit(1).load_shed()));
  {
    auto parked = client.get(test::url_for(port, "/park"));
    ASSERT_TRUE(timeout(5000, entered->notified()).await());
    auto rejected = client.get(test::url_for(port)).await();
    ASSERT_TRUE(rejected);
    EXPECT_EQ(rejected->status_code(), 503);
  }
  ASSERT_TRUE(timeout(5000, dropped->notified()).await());
  auto next = client.get(test::url_for(port)).await();
  ASSERT_TRUE(next);
  EXPECT_EQ(next->text().await().unwrap(), "next");
  drain(std::move(done));
}

TEST_F(HttpDispatch, KeepsLocalModeOnTheServerLoop) {
  auto done  = start(dispatch(
    [](Request request) {
      auto group = request.scope();
      EXPECT_FALSE(xpp::_::TaskContext::current_task()->migratable());
      EXPECT_FALSE(group.is_cancelled());
      return Response::ok("local");
    },
    Dispatch::Local));
  auto reply = client.get(test::url_for(port)).await();
  ASSERT_TRUE(reply);
  EXPECT_EQ(reply->text().await().unwrap(), "local");
  drain(std::move(done));
}

TEST_F(HttpDispatch, Http1KeepsItsConnectionOwnerEvenOnAnOptedInRoute) {
  auto done  = start(dispatch(
    [](Request request) {
      request.scope();
      EXPECT_EQ(request.version(), Version::H1);
      EXPECT_FALSE(xpp::_::TaskContext::current_task()->migratable());
      return Response::ok("one");
    },
    Dispatch::Parallel));
  auto req   = Request::builder().http1_only().url(test::url_for(port)).body().unwrap();
  auto reply = client.send(std::move(req)).await();
  ASSERT_TRUE(reply);
  EXPECT_EQ(reply->text().await().unwrap(), "one");
  drain(std::move(done));
}

TEST_F(HttpDispatch, AdaptiveUsesOnlyTheContendedConnectionAndSamplesLaterPolls) {
  auto                    entered = Arc<sync::Notify>::make();
  sync::CancellationToken release;
  auto                    route = dispatch([entered, release](Request request) {
    request.scope();
    if (request.url() == "/warm") {
      return task::yield_now().then([] {
        // Force one expensive poll after a suspension, independent of how
        // the OS scheduled the first poll or how fast this CPU is.
        const auto start = xMonoNs();
        while (xMonoNs() - start < _::DispatchCost::kHighNs) {}
        return Result<Response>(ok, Response::ok("ready"));
      });
    }
    if (request.url() == "/hold") {
      entered->notify_one();
      return release.cancelled().then([] { return Result<Response>(ok, Response::ok("held")); });
    }
    bool parallel = xpp::_::TaskContext::current_task()->migratable();
    return resolve(Result<Response>(ok, Response::ok(parallel ? "parallel" : "local")));
  });
  auto                    done  = start(route, true);
  auto                    warm  = client.get(test::url_for(port, "/warm")).await().unwrap();
  EXPECT_EQ(warm.text().await().unwrap(), "ready");
  auto held    = client.get(test::url_for(port, "/hold"));
  auto started = timeout(5000, entered->notified()).await();
  auto other   = Client::builder().http2_prior_knowledge().proxy("").timeout(5000).build().unwrap();
  auto independent = other.get(test::url_for(port)).await();
  auto concurrent  = client.get(test::url_for(port)).await();
  release.cancel();
  ASSERT_TRUE(started);
  ASSERT_TRUE(independent);
  ASSERT_TRUE(concurrent);
  EXPECT_EQ(independent->text().await().unwrap(), "local");
  EXPECT_EQ(concurrent->text().await().unwrap(), "parallel");
  EXPECT_EQ(held.await().unwrap().text().await().unwrap(), "held");
  drain(std::move(done));
}

#if XPP_HAS_COROUTINES
TEST(HttpDispatchMode, TemporaryWrapperOwnsItsCoroutineClosureAcrossSuspension) {
  EventLoop loop;
  WaitScope scope(loop);
  String    tag      = String::from_utf8("closure").unwrap();
  auto      pending  = dispatch([tag](Request) -> Promise<Result<Response>> {
    co_await task::yield_now();
    co_return xpp::ok(Response::ok(tag));
  })(Request::builder().url("/").body().unwrap());
  auto      response = pending.await().unwrap();
  EXPECT_EQ(response.text().await().unwrap(), tag);
}
#endif

TEST(HttpDispatchMode, AdaptiveCostIgnoresNoiseAndCoolsDown) {
  _::DispatchCost cost;
  cost.sample(100);
  EXPECT_EQ(cost.hot.load(), 0u);
  cost.sample(_::DispatchCost::kHighNs);
  const unsigned threshold = cost.hot.load();
  ASSERT_GT(threshold, 1u);
  cost.sample(_::DispatchCost::kLowNs);
  EXPECT_EQ(cost.hot.load(), threshold);
  for (unsigned i = 0; i < threshold; ++i)
    cost.sample(100);
  EXPECT_EQ(cost.hot.load(), 0u);
}

TEST(HttpDispatchMode, StandaloneRouterUsesItsCallingLoop) {
  EventLoop loop;
  WaitScope scope(loop);
  Router    router;
  router.fallback(
    dispatch([](Request req) { return Response::ok(req.url()); }, Dispatch::Parallel));
  auto response = router(Request::builder().url("/local").body().unwrap()).await();
  ASSERT_TRUE(response);
  EXPECT_EQ(response->text().await().unwrap(), "/local");
}

} // namespace
} // namespace http
} // namespace xpp
