#include <xpp/http/dispatch.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>

void routes(xpp::http::Router &router) {
  int n = 0;
  router.route("/health", xpp::http::dispatch(
                            // expect-error: borrowed capture in a migratable task
                            [&n](xpp::http::Request) { return xpp::http::Response::ok("ok"); }));
}
