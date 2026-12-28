// expect: pass
#include <xpp/http/dispatch.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>

void routes(xpp::http::Router &router) {
  const int tag = 7;
  router.route("/health", xpp::http::dispatch(
                            [tag](xpp::http::Request) { return xpp::http::Response::ok("ok"); }));
}
