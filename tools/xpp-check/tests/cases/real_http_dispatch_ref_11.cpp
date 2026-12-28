#include <xpp/http/dispatch.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>

void routes(xpp::http::Router &router) {
  // expect-error: HTTP dispatch handler parameter is a borrowed reference
  router.route("/health", xpp::http::dispatch([](const xpp::http::Request &) {
                 return xpp::http::Response::ok("ok");
               }));
}
