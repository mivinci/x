#include <xpp/http/dispatch.h>
#include <xpp/http/request.h>
#include <xpp/http/response.h>
#include <xpp/http/router.h>
#include <xpp/rc.h>

void routes(xpp::http::Router &router, xpp::Rc<int> shared) {
  // expect-error: capture 'shared' contains thread-bound xpp::Rc
  router.route("/health", xpp::http::dispatch([shared](xpp::http::Request) {
                 return xpp::http::Response::ok("ok");
               }));
}
