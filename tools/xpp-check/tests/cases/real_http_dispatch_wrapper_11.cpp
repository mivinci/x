#include <xpp/http/dispatch.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>

void routes(xpp::http::Router &router) {
  auto handler = [](xpp::http::Request) { return xpp::http::Response::ok("ok"); };
  // expect-error: cannot verify the HTTP dispatch handler
  router.route("/health", xpp::http::dispatch(handler));
}
