// expect: pass
#include <xpp/http/dispatch.h>
#include <xpp/http/router.h>
#include <xpp/task.h>

void routes(xpp::http::Router &router) {
  const int tag     = 7;
  auto      handler = xpp::http::dispatch(
    [tag](xpp::http::Request) -> xpp::Promise<xpp::http::Result<xpp::http::Response>> {
      co_await xpp::task::yield_now();
      co_return xpp::ok(xpp::http::Response::ok(tag == 7 ? "ok" : "other"));
    });
  router.route("/async", std::move(handler));
}
