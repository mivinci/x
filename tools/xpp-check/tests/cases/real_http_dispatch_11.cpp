// expect: pass
#include <xpp/http/dispatch.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/runtime.h>

xpp::http::Response health(xpp::http::Request) {
  return xpp::http::Response::ok("ok");
}

void submit(xpp::Runtime &runtime) {
  runtime.spawn(
    [] { xpp::http::dispatch([](xpp::http::Request) { return xpp::http::Response::ok("ok"); }); });
}

void routes(xpp::http::Router &router) {
  router.route("/health", xpp::http::dispatch(
                            [](xpp::http::Request) { return xpp::http::Response::ok("ok"); }));
  router.route("/parallel",
               xpp::http::dispatch([](xpp::http::Request) { return xpp::http::Response::ok("ok"); },
                                   xpp::http::Dispatch::Parallel));
  router.route("/fn", xpp::http::dispatch(health, xpp::http::Dispatch::Local));
}
